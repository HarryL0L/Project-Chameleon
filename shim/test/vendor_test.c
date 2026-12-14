/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of libEGL_chameleon.so as a real glvnd vendor: this program uses
 * the system's glvnd libEGL/libGLESv2 exactly as a Termux app would, with
 * __EGL_VENDOR_LIBRARY_FILENAMES pointing at the Chameleon vendor, and the
 * vendor's "Android" driver replaced by fake_android_gl.c.
 */
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl31.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "check.h"

struct fake_state {
    int robust_attrib_seen, client_version;
    char shader[512];
    int tex_uploads;
    int create_image_target;
    int query_counter_calls;
    int swaps, swap_interval_calls, last_swap_interval;
    int readers, geometry_calls;
    void *current_draw;
    int native_images, images_destroyed, copies, finishes;
    GLuint copy_source;
    GLuint swizzle_a_one;
    int fence_waits, fence_waits_flushed;
    GLuint vao_bound;
    int gpu_ms, fence_files;
    int fences_created, fences_destroyed, flushes, gpu_hold, query_deletes;
    int gpu_waits;
    long gpu_waited_ino;
};

#define TIMESTAMP 0x8E28    /* GL_TIMESTAMP_EXT */
#define GPU_DISJOINT 0x8FBB /* GL_GPU_DISJOINT_EXT */

static uint64_t monotonic_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* GL_EXT_disjoint_timer_query as KWin uses it: GL_TIMESTAMP when a frame
 * starts, a timestamp query when its commands end, the result read later. The
 * stand-in driver's own timestamps are Mali r32p1's (raw 13 MHz ticks). */
static void timestamp_checks(struct fake_state *st, void *fake, int fences_tell_time)
{
    printf("GPU timestamps\n");
    void (*counter)(GLuint, GLenum) = (void (*)(GLuint, GLenum))eglGetProcAddress("glQueryCounterEXT");
    void (*result)(GLuint, GLenum, GLuint64 *) =
        (void (*)(GLuint, GLenum, GLuint64 *))eglGetProcAddress("glGetQueryObjectui64vEXT");
    void (*release)(void) = (void (*)(void))dlsym(fake, "fake_gpu_release");
    CHECK(counter && result && release, "glQueryCounterEXT and glGetQueryObjectui64vEXT through glvnd");
    if (!counter || !result || !release)
        return;
    GLint64 now = 0, by_name = 0;
    glGetInteger64v(TIMESTAMP, &now);
    /* the extension's own name for it, which the driver here doesn't have
     * (OpenGL ES 3 drivers needn't): the same clock all the same */
    void (*stamp_ext)(GLenum, GLint64 *) = (void (*)(GLenum, GLint64 *))eglGetProcAddress("glGetInteger64vEXT");
    if (stamp_ext)
        stamp_ext(TIMESTAMP, &by_name);
    CHECK(by_name >= now && by_name - now < 1000000000,
          "glGetInteger64vEXT, which the driver lacks, is glGetInteger64v's clock (%lld after it)",
          (long long)(by_name - now));
    if (!fences_tell_time) {
        CHECK(now == 761072096440, "fences without times: GL_TIMESTAMP stays the driver's (%lld)", (long long)now);
        counter(1, TIMESTAMP);
        CHECK(st->query_counter_calls == 1, "...and so does glQueryCounterEXT");
        return;
    }
    uint64_t cpu = monotonic_ns();
    CHECK(now > 0 && (uint64_t)now <= cpu && cpu - (uint64_t)now < 50000000,
          "GL_TIMESTAMP is CLOCK_MONOTONIC, not the driver's ticks (%lld)", (long long)now);
    GLint disjoint = -1;
    glGetIntegerv(GPU_DISJOINT, &disjoint);
    CHECK(disjoint == 0, "GL_GPU_DISJOINT_EXT is 0");

    int created = st->fences_created, flushes = st->flushes;
    st->gpu_hold = 1;
    counter(5, TIMESTAMP);
    CHECK(st->fences_created == created + 1 && st->query_counter_calls == 0,
          "a timestamp query is a native fence, not the driver's counter");
    GLuint64 available = 7;
    result(5, GL_QUERY_RESULT_AVAILABLE, &available);
    GLuint available32 = 7;
    glGetQueryObjectuiv(5, GL_QUERY_RESULT_AVAILABLE, &available32);
    CHECK(available == 0 && available32 == 0 && st->flushes == flushes + 1,
          "not available before the GPU passed it (flushed, so its fence exists)");
    uint64_t before = monotonic_ns();
    release();
    GLuint64 t = 0;
    result(5, GL_QUERY_RESULT_AVAILABLE, &available);
    result(5, GL_QUERY_RESULT, &t);
    CHECK(available == 1 && t >= before && t <= monotonic_ns(),
          "available once passed, the result is the fence's signal time (%llu)", (unsigned long long)t);
    st->gpu_hold = 0;

    GLint64 start = 0;
    glGetInteger64v(TIMESTAMP, &start);
    counter(6, TIMESTAMP);
    result(6, GL_QUERY_RESULT, &t);
    CHECK(t >= (GLuint64)start && t - (GLuint64)start < 50000000,
          "end minus start is the GPU time, not hours (%.3f ms)", (double)(t - (GLuint64)start) / 1e6);
    GLuint64 other = 0;
    result(9, GL_QUERY_RESULT, &other);
    CHECK(other == 1234, "another query's result (GL_TIME_ELAPSED) is the driver's");

    int destroyed = st->fences_destroyed;
    st->gpu_hold = 1;
    counter(7, TIMESTAMP);
    glDeleteQueries(1, (const GLuint[]){7});
    CHECK(st->fences_destroyed == destroyed + 1 && st->query_deletes == 1,
          "glDeleteQueries frees an unsignalled fence and reaches the driver");
    st->gpu_hold = 0;
    release();
}

/* A texture as Firefox makes one for WebGL (bound, level 0 only). */
static GLuint texture(GLenum internal, GLenum format, int width, int height)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)internal, width, height, 0, format, GL_UNSIGNED_BYTE, NULL);
    return t;
}

/* EGL_MESA_image_dma_buf_export the way Firefox (WebGL) and GTK 4 use it:
 * an EGLImage of a texture, queried and exported as a dmabuf for another
 * process, which imports it. */
static void export_checks(EGLDisplay dpy, EGLContext ctx, struct fake_state *st)
{
    printf("texture export\n");
    PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC query =
        (PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC)eglGetProcAddress("eglExportDMABUFImageQueryMESA");
    PFNEGLEXPORTDMABUFIMAGEMESAPROC export =
        (PFNEGLEXPORTDMABUFIMAGEMESAPROC)eglGetProcAddress("eglExportDMABUFImageMESA");
    PFNEGLCREATEIMAGEKHRPROC create_khr = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    CHECK(query && export && create_khr, "eglExportDMABUFImage(Query)MESA via the vendor's dispatch stubs");
    if (!query || !export || !create_khr)
        return;

    /* Firefox: glTexImage2D(NULL), eglCreateImage without attributes. */
    GLuint tex = texture(GL_RGBA, GL_RGBA, 64, 32);
    glBindTexture(GL_TEXTURE_2D, 0);
    int images = st->native_images;
    EGLImage image = eglCreateImage(dpy, ctx, EGL_GL_TEXTURE_2D, (EGLClientBuffer)(uintptr_t)tex, NULL);
    GLint bound = -1;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    CHECK(image != EGL_NO_IMAGE && image != (EGLImage)0x42 && st->native_images == images + 1 && st->copies == 0,
          "an RGBA texture's image is a session buffer's (AHardwareBuffer), contents not copied unless preserved");
    CHECK(bound == 0 && glGetError() == GL_NO_ERROR, "the app's texture binding is left as it was, no GL error");
    int fourcc = 0, planes = 0;
    EGLuint64KHR modifier = 0;
    CHECK(query(dpy, image, &fourcc, &planes, &modifier) && fourcc == 0x34324241 && planes == 1 &&
              modifier == 0x00ffffffffffffffULL,
          "query: ABGR8888, 1 plane, implicit modifier (0x%x, %d)", fourcc, planes);
    CHECK(query(dpy, image, NULL, NULL, NULL), "query with every output NULL");
    int fd = -1;
    EGLint stride = 0, offset = -1;
    CHECK(export(dpy, image, &fd, &stride, &offset) && fd >= 0 && stride == 64 * 4 && offset == 0,
          "export: a dmabuf fd, stride %d, offset %d", stride, offset);
    int fd2 = -1;
    CHECK(export(dpy, image, &fd2, NULL, NULL) && fd2 >= 0 && fd2 != fd, "each export a new fd for the caller");
    if (fd2 >= 0)
        close(fd2);
    CHECK(!query(dpy, (EGLImageKHR)0x42, &fourcc, &planes, &modifier) && eglGetError() == EGL_BAD_PARAMETER,
          "the driver's own images aren't exportable: EGL_BAD_PARAMETER");

    /* Gone from this process, the buffer stays chameleon-kernel's as long as
     * its dmabuf is held: what another process (the compositor) imports. */
    int destroyed = st->images_destroyed;
    CHECK(eglDestroyImage(dpy, image) && st->images_destroyed == destroyed + 1, "eglDestroyImage reaches the driver");
    CHECK(!query(dpy, image, &fourcc, &planes, &modifier), "...and the image is no longer exportable");
    const EGLint import[] = {EGL_WIDTH, 64, EGL_HEIGHT, 32, EGL_LINUX_DRM_FOURCC_EXT, 0x34324241,
                             EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                             EGL_DMA_BUF_PLANE0_PITCH_EXT, 256, EGL_NONE};
    void *(*own_bo)(int) = (void *(*)(int))dlsym(RTLD_DEFAULT, "cham_bo_from_fd");
    CHECK(own_bo && fd >= 0 && !own_bo(fd), "this process let go of the buffer (chameleon-kernel has it)");
    EGLImageKHR imported = fd >= 0 ? create_khr(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, import) : NULL;
    CHECK(imported != EGL_NO_IMAGE_KHR, "...and the exported dmabuf imports from there");
    /* Declared XBGR: an opaque Vulkan window's buffers are stored as RGBA,
     * alpha as the program left it; a texture of it reads alpha as 1, as on
     * a driver that imports the dmabuf as XBGR. */
    const EGLint import_x[] = {EGL_WIDTH, 64, EGL_HEIGHT, 32, EGL_LINUX_DRM_FOURCC_EXT, 0x34324258 /* XB24 */,
                               EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                               EGL_DMA_BUF_PLANE0_PITCH_EXT, 256, EGL_NONE};
    EGLImageKHR opaque = fd >= 0 ? create_khr(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, import_x) : NULL;
    void (*target_texture)(GLenum, void *) =
        (void (*)(GLenum, void *))eglGetProcAddress("glEGLImageTargetTexture2DOES");
    GLuint with_alpha = texture(GL_RGBA, GL_RGBA, 8, 8), without = texture(GL_RGBA, GL_RGBA, 8, 8);
    st->swizzle_a_one = 0;
    glBindTexture(GL_TEXTURE_2D, with_alpha);
    target_texture(GL_TEXTURE_2D, imported);
    CHECK(opaque != EGL_NO_IMAGE_KHR && st->swizzle_a_one == 0, "a texture of an ABGR dmabuf keeps its alpha");
    glBindTexture(GL_TEXTURE_2D, without);
    target_texture(GL_TEXTURE_2D, opaque);
    CHECK(st->swizzle_a_one == without, "a texture of an XBGR dmabuf reads alpha as 1 (texture %u)",
          st->swizzle_a_one);
    /* The same for 10 bits a channel (an opaque 10-bit Vulkan window). */
    const EGLint import_x30[] = {EGL_WIDTH, 64, EGL_HEIGHT, 32, EGL_LINUX_DRM_FOURCC_EXT, 0x30334258 /* XB30 */,
                                 EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                                 EGL_DMA_BUF_PLANE0_PITCH_EXT, 256, EGL_NONE};
    EGLImageKHR opaque30 = fd >= 0 ? create_khr(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, import_x30) : NULL;
    GLuint without30 = texture(GL_RGBA, GL_RGBA, 8, 8);
    glBindTexture(GL_TEXTURE_2D, without30);
    target_texture(GL_TEXTURE_2D, opaque30);
    CHECK(opaque30 != EGL_NO_IMAGE_KHR && st->swizzle_a_one == without30,
          "a texture of an XBGR2101010 dmabuf reads alpha as 1 too (texture %u)", st->swizzle_a_one);
    if (opaque30)
        eglDestroyImage(dpy, opaque30);
    if (opaque)
        eglDestroyImage(dpy, opaque);
    if (imported)
        eglDestroyImage(dpy, imported);
    if (fd >= 0)
        close(fd);

    /* GTK 4: a finished texture, EGL_IMAGE_PRESERVED_KHR. */
    GLuint rgb = texture(GL_RGB8, GL_RGB, 16, 16);
    const EGLint preserved[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    image = create_khr(dpy, ctx, EGL_GL_TEXTURE_2D_KHR, (EGLClientBuffer)(uintptr_t)rgb, preserved);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    CHECK(image != EGL_NO_IMAGE_KHR && image != (EGLImageKHR)0x42 && st->copies == 1 && st->copy_source == rgb &&
              st->finishes == 1 && query(dpy, image, &fourcc, NULL, NULL) && fourcc == 0x34324258,
          "preserved: the contents copied (GPU finished), an RGB texture is XBGR8888 (0x%x)", fourcc);
    CHECK(bound == (GLint)rgb && glGetError() == GL_NO_ERROR, "binding kept, no GL error");
    eglDestroyImage(dpy, image);

    /* Anything else stays the driver's. */
    GLuint immutable;
    glGenTextures(1, &immutable);
    glBindTexture(GL_TEXTURE_2D, immutable);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 8, 8);
    image = create_khr(dpy, ctx, EGL_GL_TEXTURE_2D_KHR, (EGLClientBuffer)(uintptr_t)immutable, NULL);
    CHECK(image == (EGLImageKHR)0x42 && !query(dpy, image, NULL, NULL, NULL),
          "an immutable texture (glTexStorage2D) is the driver's, not exportable");
    GLuint mipmapped = texture(GL_RGBA, GL_RGBA, 8, 8);
    glTexImage2D(GL_TEXTURE_2D, 1, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    image = create_khr(dpy, ctx, EGL_GL_TEXTURE_2D_KHR, (EGLClientBuffer)(uintptr_t)mipmapped, NULL);
    CHECK(image == (EGLImageKHR)0x42, "...as is one with mipmap levels");
    GLuint plain = texture(GL_RGBA, GL_RGBA, 8, 8);
    const EGLint level1[] = {EGL_GL_TEXTURE_LEVEL_KHR, 1, EGL_NONE};
    image = create_khr(dpy, ctx, EGL_GL_TEXTURE_2D_KHR, (EGLClientBuffer)(uintptr_t)plain, level1);
    CHECK(image == (EGLImageKHR)0x42, "...and an image of another level");
    image = create_khr(dpy, ctx, EGL_GL_TEXTURE_2D_KHR, (EGLClientBuffer)(uintptr_t)999, NULL);
    CHECK(image == (EGLImageKHR)0x42 && glGetError() == GL_NO_ERROR, "...and a name that isn't a texture, no GL error");
    CHECK(st->native_images == st->images_destroyed, "every session buffer image destroyed (%d made, %d destroyed)",
          st->native_images, st->images_destroyed);
}

#ifndef DMA_BUF_IOCTL_IMPORT_SYNC_FILE
struct dma_buf_import_sync_file {
    uint32_t flags;
    int32_t fd;
};
#define DMA_BUF_IOCTL_IMPORT_SYNC_FILE _IOW(DMA_BUF_BASE, 3, struct dma_buf_import_sync_file)
#endif

static long ino_of(int fd)
{
    struct stat st;
    return fstat(fd, &st) == 0 ? (long)st.st_ino : -1;
}

/* What poll() says of the buffer: POLLIN once its writers are done, POLLOUT
 * once everyone is. */
static int ready(int dmabuf)
{
    struct pollfd p = {.fd = dmabuf, .events = POLLIN | POLLOUT};
    return poll(&p, 1, 0) > 0 ? p.revents & (POLLIN | POLLOUT) : 0;
}

/* GPU work on a shared buffer in the order a Linux driver keeps (order.c):
 * a texture of another process's buffer, read and then drawn into. */
static void order_checks(EGLDisplay dpy, struct fake_state *st, void *fake)
{
    printf("the order of GPU work on shared buffers\n");
    void *lib = dlopen(getenv("VENDOR_TEST_GBM"), RTLD_NOW | RTLD_LOCAL);
    void *(*create_device)(int) = lib ? (void *(*)(int))dlsym(lib, "gbm_create_device") : NULL;
    void *(*bo_create)(void *, uint32_t, uint32_t, uint32_t, uint32_t) =
        lib ? (void *(*)(void *, uint32_t, uint32_t, uint32_t, uint32_t))dlsym(lib, "gbm_bo_create") : NULL;
    int (*bo_fd)(void *) = lib ? (int (*)(void *))dlsym(lib, "gbm_bo_get_fd") : NULL;
    uint32_t (*bo_stride)(void *) = lib ? (uint32_t(*)(void *))dlsym(lib, "gbm_bo_get_stride") : NULL;
    void (*release)(void) = (void (*)(void))dlsym(fake, "fake_gpu_release");
    PFNEGLCREATEIMAGEKHRPROC create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    CHECK(create_device && bo_create && bo_fd && bo_stride && release && create_image && target, "what it takes");
    if (!create_device || !bo_create || !bo_fd || !bo_stride || !release || !create_image || !target)
        return;
    const char *path = getenv("CHAMELEON_DRM_PATH");
    int card = open(path ? path : "/dev/dri/card0", O_RDWR | O_CLOEXEC);
    void *bo = bo_create(create_device(card), 64, 32, 0x34324241 /* AB24 */, 4 /* RENDERING */);
    int fd = bo ? bo_fd(bo) : -1;
    const EGLint attribs[] = {EGL_WIDTH, 64, EGL_HEIGHT, 32, EGL_LINUX_DRM_FOURCC_EXT, 0x34324241,
                              EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, 0,
                              EGL_DMA_BUF_PLANE0_PITCH_EXT, bo ? (EGLint)bo_stride(bo) : 0, EGL_NONE};
    EGLImageKHR image = create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
    CHECK(fd >= 0 && image != EGL_NO_IMAGE_KHR, "an EGLImage of a session buffer");
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    target(GL_TEXTURE_2D, image);
    glBindTexture(GL_TEXTURE_2D, 0);

    /* Another process is still drawing into it. */
    int other[2];
    if (pipe(other) != 0)
        return;
    struct dma_buf_import_sync_file in = {.flags = DMA_BUF_SYNC_WRITE, .fd = other[0]};
    CHECK(ioctl(fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &in) == 0 && ready(fd) == 0, "another writer's unfinished fence");
    long other_ino = ino_of(other[0]);
    close(other[0]);
    int waits = st->gpu_waits;
    glBindTexture(GL_TEXTURE_2D, tex);
    CHECK(st->gpu_waits == waits + 1 && st->gpu_waited_ino == other_ino,
          "reading it: the GPU waits for that writer first (%d waits)", st->gpu_waits - waits);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindTexture(GL_TEXTURE_2D, tex);
    CHECK(st->gpu_waits == waits + 1, "and only once until the next submit");
    if (write(other[1], "x", 1) != 1)
        return; /* the writer is done */
    CHECK(ready(fd) == (POLLIN | POLLOUT), "the writer is done");

    st->gpu_hold = 1; /* the fences made from now on are this GPU's, unfinished */
    glFlush();
    CHECK(ready(fd) == POLLIN, "the submit leaves a reader's fence: readers may go on, writers wait");

    /* Drawn into, as a compositor draws into its own buffer or Xwayland
     * into a window's: everyone before is waited for. */
    GLuint fb;
    waits = st->gpu_waits;
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    CHECK(st->gpu_waits == waits + 1, "drawing into it: the GPU waits for the reader first");
    glFlush();
    CHECK(ready(fd) == 0, "the submit leaves a writer's fence: readers wait too");
    release();
    CHECK(ready(fd) == (POLLIN | POLLOUT), "...until the GPU is done");
    waits = st->gpu_waits;
    glFlush(); /* still bound: the drawing that goes on is the next job */
    CHECK(ready(fd) == 0, "drawing goes on into the bound framebuffer: a new writer's fence at the next submit");
    release();
    st->gpu_hold = 0;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glFlush();
    CHECK(ready(fd) == (POLLIN | POLLOUT), "unbound and done: nothing pending");

    /* Another program began drawing into it and hasn't submitted yet (it has
     * given no fence): reading waits until it has, then for its fence. */
    int (*begin)(int, unsigned, unsigned *, int *) = (int (*)(int, unsigned, unsigned *, int *))dlsym(RTLD_DEFAULT, "cham_dmabuf_begin");
    int (*end)(int, unsigned, unsigned, int) = (int (*)(int, unsigned, unsigned, int))dlsym(RTLD_DEFAULT, "cham_dmabuf_end");
    int said[2], job[2];
    if (begin && end && pipe(said) == 0 && pipe(job) == 0) {
        pid_t kid = fork();
        if (kid == 0) {
            unsigned m = 0;
            int f = -1;
            int r = begin(fd, DMA_BUF_SYNC_WRITE, &m, &f);
            char ch = 'b';
            if (write(said[1], &ch, 1) != 1)
                _exit(2);
            usleep(60000);
            _exit(r == 0 && end(fd, DMA_BUF_SYNC_WRITE, m, job[0]) == 0 ? 0 : 1);
        }
        char ch;
        int ok = kid > 0 && read(said[0], &ch, 1) == 1;
        long job_ino = ino_of(job[0]);
        waits = st->gpu_waits;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        glBindTexture(GL_TEXTURE_2D, tex);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
        int kst = -1;
        if (kid > 0)
            waitpid(kid, &kst, 0);
        CHECK(ok && ms >= 50 && st->gpu_waits == waits + 1 && st->gpu_waited_ino == job_ino && WIFEXITED(kst) &&
                  WEXITSTATUS(kst) == 0,
              "another program began drawing and hadn't submitted: reading waited for it (%.1f ms), then for its fence",
              ms);
        glBindTexture(GL_TEXTURE_2D, 0);
        glFlush();
        if (write(job[1], "x", 1) != 1)
            return;
        CHECK(ready(fd) == (POLLIN | POLLOUT), "both done: nothing pending");
        close(said[0]);
        close(said[1]);
        close(job[0]);
        close(job[1]);
    } else {
        CHECK(0, "libchameleon's job calls");
    }

    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &tex);
    waits = st->gpu_waits;
    if (pipe(other) == 0) {
        in.fd = other[0];
        ioctl(fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &in);
        close(other[0]);
        glBindTexture(GL_TEXTURE_2D, tex); /* the name, without the texture */
        CHECK(st->gpu_waits == waits, "a deleted texture's name isn't the buffer's any more");
        if (write(other[1], "x", 1) != 1)
            return;
        close(other[1]);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    eglDestroyImage(dpy, image);
    close(fd);
    close(card);
}

/* Chameleon's libgbm (VENDOR_TEST_GBM), by hand: no gbm.h here. */
static struct {
    void *(*create_device)(int);
    void *(*surface_create)(void *, uint32_t, uint32_t, uint32_t, uint32_t);
    void *(*lock)(void *);
    void (*release)(void *, void *);
    int (*has_free)(void *);
    void (*surface_destroy)(void *);
    uint32_t (*bo_width)(void *), (*bo_format)(void *);
    union { uint32_t u32; uint64_t u64; } (*bo_handle)(void *);
} gbm;

/* EGL on the GBM platform the way Weston's GL renderer uses it: a window
 * surface on a gbm_surface, swaps, and the swapped buffer locked for KMS. */
static void gbm_surface_checks(EGLDisplay dpy, EGLConfig config)
{
    printf("gbm surface\n");
    void *lib = dlopen(getenv("VENDOR_TEST_GBM"), RTLD_NOW | RTLD_LOCAL); /* as Weston's drm-backend.so brings it */
#define G(field, name) (*(void **)&gbm.field = lib ? dlsym(lib, name) : NULL)
    G(create_device, "gbm_create_device");
    G(surface_create, "gbm_surface_create");
    G(lock, "gbm_surface_lock_front_buffer");
    G(release, "gbm_surface_release_buffer");
    G(has_free, "gbm_surface_has_free_buffers");
    G(surface_destroy, "gbm_surface_destroy");
    G(bo_width, "gbm_bo_get_width");
    G(bo_format, "gbm_bo_get_format");
    G(bo_handle, "gbm_bo_get_handle");
#undef G
    CHECK(gbm.create_device && gbm.bo_handle, "Chameleon's libgbm");
    if (!gbm.create_device || !gbm.bo_handle)
        return;
    const char *path = getenv("CHAMELEON_DRM_PATH");
    int card = open(path ? path : "/dev/dri/card0", O_RDWR | O_CLOEXEC); /* gbm's GEM handles live in the card file */
    void *dev = gbm.create_device(card);
    void *surface = gbm.surface_create(dev, 64, 32, 0x34324241 /* AB24 */, 5 /* SCANOUT | RENDERING */);
    void *other = gbm.surface_create(dev, 64, 32, 0x34324258 /* XB24 */, 5);
    CHECK(surface && other, "gbm_surface_create");
    EGLSurface es = eglCreatePlatformWindowSurface(dpy, config, surface, NULL);
    CHECK(es != EGL_NO_SURFACE, "window surface on a gbm surface of the config's format");
    CHECK(eglCreatePlatformWindowSurface(dpy, config, other, NULL) == EGL_NO_SURFACE && eglGetError() == EGL_BAD_MATCH,
          "...EGL_BAD_MATCH for one of another format");
    CHECK(gbm.lock(surface) == NULL, "nothing to lock before a swap");

    eglSwapBuffers(dpy, es);
    void *first = gbm.lock(surface);
    CHECK(first && gbm.bo_width(first) == 64 && gbm.bo_format(first) == 0x34324241 && gbm.bo_handle(first).u32,
          "the swapped buffer locked as a gbm_bo with a GEM handle");
    eglSwapBuffers(dpy, es);
    void *second = gbm.lock(surface);
    CHECK(second && second != first, "the next swap, another buffer");
    CHECK(gbm.has_free(surface), "free buffers left while two are locked");
    gbm.release(surface, first);
    gbm.release(surface, second);
    int same = 0;
    for (int i = 0; i < 8; i++) {
        eglSwapBuffers(dpy, es);
        void *bo = gbm.lock(surface);
        same |= bo == first;
        if (bo)
            gbm.release(surface, bo);
    }
    CHECK(same, "a buffer coming round again is the same gbm_bo");
    eglDestroySurface(dpy, es);
    gbm.surface_destroy(surface);
    gbm.surface_destroy(other);
}

int main(void)
{
    const char *fake_path = getenv("CHAMELEON_ANDROID_EGL");
    if (!fake_path || !getenv("__EGL_VENDOR_LIBRARY_FILENAMES")) {
        fprintf(stderr, "run via run-host-test.sh\n");
        return 2;
    }

    /* VENDOR_TEST_SESSION=1: libchameleon.so is preloaded, as in every
     * program of a Chameleon session */
    int session = getenv("VENDOR_TEST_SESSION") != NULL;
    printf("glvnd vendor (%s)\n",
           session ? "in a Chameleon session, with libchameleon.so" : "without libchameleon.so");
    const char *client = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    CHECK(client && strstr(client, "EGL_MESA_platform_surfaceless"), "client extensions: surfaceless platform");
    if (session) {
        CHECK(client && strstr(client, "EGL_KHR_platform_gbm"), "GBM platform in a session");
        /* libchameleon.so is in every program of a session: the default
         * display stays Mesa's (X11 apps) unless asked for. */
        CHECK(eglGetDisplay(EGL_DEFAULT_DISPLAY) == EGL_NO_DISPLAY, "default display left to other vendors");
        setenv("CHAMELEON_EGL_DEFAULT", "1", 1);
        CHECK(eglGetDisplay(EGL_DEFAULT_DISPLAY) != EGL_NO_DISPLAY, "...taken with CHAMELEON_EGL_DEFAULT=1");
        unsetenv("CHAMELEON_EGL_DEFAULT");
        EGLDisplay gbm_dpy = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, (void *)1, NULL);
        CHECK(gbm_dpy != EGL_NO_DISPLAY, "GBM display for the compositor");
        /* The card as an EGLDevice, as Mesa describes a DRM device with a render node. */
        PFNEGLQUERYDISPLAYATTRIBEXTPROC display_attrib =
            (PFNEGLQUERYDISPLAYATTRIBEXTPROC)eglGetProcAddress("eglQueryDisplayAttribEXT");
        PFNEGLQUERYDEVICESTRINGEXTPROC device_string =
            (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");
        PFNEGLQUERYDEVICESEXTPROC query_devices = (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
        EGLAttrib device = 0;
        EGLint gmajor, gminor;
        CHECK(client && strstr(client, "EGL_EXT_device_query") && strstr(client, "EGL_EXT_device_enumeration") &&
                  strstr(client, "EGL_EXT_platform_device"),
              "EGL_EXT_device_base and EGL_EXT_platform_device in a session");
        CHECK(display_attrib && eglInitialize(gbm_dpy, &gmajor, &gminor) &&
                  display_attrib(gbm_dpy, EGL_DEVICE_EXT, &device) && device,
              "the GBM display's EGLDevice");
        const char *dev_exts = device ? device_string((EGLDeviceEXT)device, EGL_EXTENSIONS) : NULL;
        const char *file = device ? device_string((EGLDeviceEXT)device, EGL_DRM_DEVICE_FILE_EXT) : NULL;
        const char *render = device ? device_string((EGLDeviceEXT)device, EGL_DRM_RENDER_NODE_FILE_EXT) : NULL;
        CHECK(dev_exts && strstr(dev_exts, "EGL_EXT_device_drm") && strstr(dev_exts, "EGL_EXT_device_drm_render_node") &&
                  file && strcmp(file, "/dev/dri/card0") == 0 && render && strcmp(render, "/dev/dri/renderD128") == 0,
              "it is the card, /dev/dri/card0 with /dev/dri/renderD128 (%s, %s)", file ? file : "none",
              render ? render : "none");
        EGLDeviceEXT devices[8];
        EGLint count = 0, ours = 0;
        if (query_devices && query_devices(8, devices, &count))
            for (EGLint i = 0; i < count; i++)
                ours += devices[i] == (EGLDeviceEXT)device;
        CHECK(ours == 1, "enumerated, as Mesa lists a DRM device with a render node");
        EGLDisplay dev_dpy = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, (void *)device, NULL);
        CHECK(dev_dpy != EGL_NO_DISPLAY && eglInitialize(dev_dpy, &gmajor, &gminor),
              "a display on the device itself (EGL_PLATFORM_DEVICE_EXT, as wlroots opens one)");
    } else {
        CHECK(client && !strstr(client, "platform_gbm"), "no GBM platform without libchameleon.so");
        CHECK(eglGetDisplay(EGL_DEFAULT_DISPLAY) == EGL_NO_DISPLAY,
              "default display left to other vendors without libchameleon.so");
    }

    EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    CHECK(dpy != EGL_NO_DISPLAY, "surfaceless display");
    EGLint major = 0, minor = 0;
    CHECK(eglInitialize(dpy, &major, &minor) && major == 1 && minor == 5,
          "eglInitialize: EGL %d.%d over the driver's 1.4 (Android's libEGL has the 1.5 functions)", major, minor);
    const char *version = eglQueryString(dpy, EGL_VERSION);
    CHECK(version && strncmp(version, "1.5 ", 4) == 0, "EGL_VERSION '%s'", version ? version : "?");
    CHECK(eglWaitSync(dpy, (EGLSync)1, 0) == EGL_TRUE, "eglWaitSync reaches the driver");
    const char *vendor = eglQueryString(dpy, EGL_VENDOR);
    CHECK(vendor && strcmp(vendor, "fake Android") == 0, "display belongs to the Android driver");
    const char *exts = eglQueryString(dpy, EGL_EXTENSIONS);
    /* Android's own extensions are listed only with their functions */
    CHECK(exts && !strstr(exts, "EGL_ANDROID_get_frame_timestamps") && !strstr(exts, "EGL_KHR_lock_surface3") &&
              !eglGetProcAddress("eglGetCompositorTimingSupportedANDROID"),
          "extensions whose functions aren't handed out aren't listed");
    CHECK(exts && strstr(exts, "EGL_KHR_image_base EGL_ANDROID_native_fence_sync EGL_KHR_no_config_context") &&
              strstr(exts, "EGL_KHR_surfaceless_context") && !strstr(exts, "  ") && exts[0] != ' ',
          "the driver's other extensions are, in its order");
    CHECK(strstr(exts, "EGL_KHR_reusable_sync") && eglGetProcAddress("eglSignalSyncKHR"),
          "EGL_KHR_reusable_sync comes with eglSignalSyncKHR");
    if (session) {
        CHECK(exts && strstr(exts, "EGL_EXT_image_dma_buf_import"), "dmabuf import for the compositor");
        /* Everything gbm allocates is importable, or KWin takes those formats
         * for external-only and can't render into them. */
        PFNEGLQUERYDMABUFFORMATSEXTPROC query_formats =
            (PFNEGLQUERYDMABUFFORMATSEXTPROC)eglGetProcAddress("eglQueryDmaBufFormatsEXT");
        EGLint formats[16], n = 0;
        int listed = 0, deep = 0;
        if (query_formats && query_formats(dpy, 16, formats, &n))
            for (EGLint i = 0; i < n; i++) {
                deep += formats[i] == 0x30334241 || formats[i] == 0x30334258 || formats[i] == 0x48344241; /* AB30 XB30 AB4H */
                listed += formats[i] == 0x34324258 || formats[i] == 0x34324241 || formats[i] == 0x34325258 ||
                          formats[i] == 0x34325241; /* XB24 AB24 XR24 AR24 */
            }
        CHECK(listed == 4, "dmabuf import of XBGR/ABGR/XRGB/ARGB8888, gbm's formats (%d of 4)", listed);
        CHECK(deep == 3 && n == 7,
              "and of the deep formats the allocator has, ABGR2101010 (and XBGR2101010) and ABGR16161616F");
        CHECK(exts && strstr(exts, "EGL_MESA_image_dma_buf_export"), "dmabuf export of textures (Firefox WebGL)");
    } else
        CHECK(exts && !strstr(exts, "dma_buf_import") && !strstr(exts, "dma_buf_export"),
              "no dmabuf import or export without libchameleon.so");
    /* EGL_KHR_platform_gbm: a config's native visual is its GBM format (the
     * stand-in's config is Android's RGBA_8888 with alpha). */
    EGLConfig config;
    EGLint nconfigs = 0, visual = 0;
    eglChooseConfig(dpy, (const EGLint[]){EGL_NONE}, &config, 1, &nconfigs);
    eglGetConfigAttrib(dpy, config, EGL_NATIVE_VISUAL_ID, &visual);
    if (session)
        CHECK(visual == 0x34324241, "native visual of an RGBA_8888 config: ABGR8888 for GBM (0x%x)", visual);
    else
        CHECK(visual == 1, "native visual left Android's without libchameleon.so (0x%x)", visual);
    /* Window configs are those of the window buffers' formats: the driver's
     * 10-bit config, which sorts first, is for off-screen use only. */
    EGLConfig two[2] = {0};
    EGLint type = 0, count = 0;
    eglChooseConfig(dpy, (const EGLint[]){EGL_RED_SIZE, 1, EGL_NONE}, NULL, 0, &count);
    CHECK(nconfigs == 1 && count == 1 && config == (EGLConfig)0x77,
          "a window config for 1 bit per colour is the 8-bit one (%d of them)", count);
    eglChooseConfig(dpy, (const EGLint[]){EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE}, two, 2, &count);
    eglGetConfigAttrib(dpy, (EGLConfig)0x76, EGL_SURFACE_TYPE, &type);
    CHECK(count == 2 && two[0] == (EGLConfig)0x76 && type == EGL_PBUFFER_BIT,
          "the 10-bit config stays for pbuffers, without EGL_WINDOW_BIT (0x%x)", type);
    CHECK(eglCreateWindowSurface(dpy, (EGLConfig)0x76, (EGLNativeWindowType)0, NULL) == EGL_NO_SURFACE &&
              eglGetError() == EGL_BAD_MATCH,
          "a window surface with it: EGL_BAD_MATCH");

    CHECK(eglBindAPI(EGL_OPENGL_ES_API), "eglBindAPI(GLES)");
    const EGLint attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_CONTEXT_OPENGL_ROBUST_ACCESS_EXT, EGL_TRUE, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, (EGLConfig)0, EGL_NO_CONTEXT, attribs);
    CHECK(ctx != EGL_NO_CONTEXT, "eglCreateContext");
    CHECK(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx), "eglMakeCurrent (surfaceless)");

    void *fake = dlopen(fake_path, RTLD_NOW | RTLD_NOLOAD);
    struct fake_state *st = fake ? dlsym(fake, "fake_state") : NULL;
    CHECK(st != NULL, "driver stand-in loaded by the vendor");
    if (!st)
        return 1;
    CHECK(!st->robust_attrib_seen && st->client_version == 2, "robust-access attribute dropped, version kept");

    const char *glexts = (const char *)glGetString(GL_EXTENSIONS);
    int fences_tell_time = !getenv("FAKE_FENCE_NO_TIME");
    CHECK(glexts && strstr(glexts, "GL_OES_a") && strstr(glexts, "GL_OES_b") &&
              strstr(glexts, "GL_EXT_texture_format_BGRA8888") &&
              !strstr(glexts, "disjoint_timer_query") == !fences_tell_time,
          "glGetString through glvnd: the timer query %s: '%s'",
          fences_tell_time ? "listed (fences tell the time)" : "hidden (fences tell no time)",
          glexts ? glexts : "(null)");
    CHECK(glexts && strstr(glexts, "GL_EXT_unpack_subimage"),
          "GL_EXT_unpack_subimage added on OpenGL ES 3 (KWin asks for it by name)");
    CHECK(glexts && strstr(glexts, "GL_OES_texture_border_clamp") && strstr(glexts, "GL_OES_vertex_array_object"),
          "GL_OES_texture_border_clamp and GL_OES_vertex_array_object added on OpenGL ES 3.2 (glamor asks for them)");
    void (*bind_vao)(GLuint) = (void (*)(GLuint))eglGetProcAddress("glBindVertexArrayOES");
    if (bind_vao)
        bind_vao(5);
    CHECK(bind_vao && st->vao_bound == 5, "glBindVertexArrayOES is the core glBindVertexArray");
    const char *src = "#if GL_FOO\nx\n#endif\n";
    glShaderSource(1, 1, &src, NULL);
    CHECK(strstr(st->shader, "defined(GL_FOO)") != NULL, "glShaderSource through glvnd gets the GLSL fix");
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, "\1\2\3\4");
    CHECK(st->tex_uploads == 1, "glTexImage2D reaches the driver");

    PFNEGLCREATEIMAGEKHRPROC create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    CHECK(create_image && create_image(dpy, ctx, EGL_GL_TEXTURE_2D_KHR, (EGLClientBuffer)1, NULL) ==
                              (EGLImageKHR)0x42 && st->create_image_target == EGL_GL_TEXTURE_2D_KHR,
          "eglCreateImageKHR via the vendor's dispatch stub");
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence =
        (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");
    CHECK(dup_fence && dup_fence(dpy, (EGLSyncKHR)1) == 42, "eglDupNativeFenceFDANDROID via dispatch stub");
    timestamp_checks(st, fake, fences_tell_time);

    GLenum (*reset_arb)(void) = (GLenum(*)(void))eglGetProcAddress("glGetGraphicsResetStatusARB");
    CHECK(reset_arb && reset_arb() == GL_NO_ERROR, "glGetGraphicsResetStatusARB (Qt) answers GL_NO_ERROR");

    if (session) {
        export_checks(dpy, ctx, st);
        gbm_surface_checks(dpy, config);
        order_checks(dpy, st, fake);
    } else {
        GLuint tex = texture(GL_RGBA, GL_RGBA, 8, 8);
        CHECK(eglCreateImage(dpy, ctx, EGL_GL_TEXTURE_2D, (EGLClientBuffer)(uintptr_t)tex, NULL) == (EGLImage)0x42,
              "a texture's image is the driver's without libchameleon.so");
    }

    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures != 0;
}
