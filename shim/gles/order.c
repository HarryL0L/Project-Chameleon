/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The order of GPU work on the session's buffers, as a Linux GPU driver
 * keeps it with a dmabuf's reservation object (dma-resv.c).
 *
 * On Linux each job that writes or reads a shared buffer leaves a fence on
 * it, and the next job of any process that touches the buffer waits for the
 * fences it must: a reader for the writers, a writer for everyone. A
 * compositor never sees half of a client's drawing, and a client never draws
 * over what the compositor is still reading. Android's drivers do none of
 * it. chameleon-kernel keeps the fences (core/dmabuf.c); here the GL side of
 * a program takes part, through the dmabuf calls the kernel has for it
 * (DMA_BUF_IOCTL_EXPORT_SYNC_FILE and _IMPORT_SYNC_FILE, which libchameleon
 * answers for the session's buffers):
 *
 * - a texture made from a session buffer's EGLImage is read when it is
 *   bound; a framebuffer with it as colour attachment is written while bound
 *   for drawing (read when bound for reading); an upload writes it;
 * - before a context first touches such a buffer after its last submit, its
 *   GPU waits (eglWaitSyncKHR on the fence; the thread goes on) for the
 *   writers, or for everyone when it writes;
 * - at a submit (glFlush, glFinish, eglSwapBuffers, a fence file asked for,
 *   another context made current) one fence of the context's work is given
 *   to each buffer it wrote or read.
 *
 * A kernel decides what a job waits for when the job is submitted; here it
 * is decided at the first touch, when another program may have touched the
 * buffer too and not yet submitted. So the first touch also says the job is
 * coming (a mark, core/dmabuf.c), and waits on the CPU while a job another
 * program began earlier and must come first hasn't been submitted (100 ms at
 * most). The framebuffer still bound after a submit is touched again without
 * a mark until the program binds it again.
 *
 * The driver's own windows (a program's EGL window surface) are not covered
 * here; their buffers get their fence when they are handed over
 * (vendor/window.c, core/wlsync.c), as before. CHAMELEON_ORDER=0 turns this
 * off.
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <linux/dma-buf.h>

#include "../core/cham_shim.h"
#include "../vendor/vendor.h"
#include "gles_internal.h"

#ifndef DMA_BUF_IOCTL_EXPORT_SYNC_FILE
struct dma_buf_export_sync_file {
    uint32_t flags;
    int32_t fd;
};
struct dma_buf_import_sync_file {
    uint32_t flags;
    int32_t fd;
};
#define DMA_BUF_IOCTL_EXPORT_SYNC_FILE _IOWR(DMA_BUF_BASE, 2, struct dma_buf_export_sync_file)
#define DMA_BUF_IOCTL_IMPORT_SYNC_FILE _IOW(DMA_BUF_BASE, 3, struct dma_buf_import_sync_file)
#endif
#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES 0x8D65
#define GL_TEXTURE_BINDING_EXTERNAL_OES 0x8D67
#endif

/* A session buffer this process has an EGLImage of. Its own dmabuf fd is
 * kept while an image of it exists (the image keeps the buffer anyway), so a
 * GL name left behind (a context gone without deleting its textures) doesn't
 * keep the buffer alive. */
struct buf {
    int fd;
    dev_t dev;
    ino_t ino;
    int refs, images;
    struct buf *next;
};

/* GL names (textures, framebuffers) known to show a session buffer. Names
 * belong to a context's share group; one table for the process may take a
 * name of another group for ours: that only costs a needless wait. */
struct name {
    GLuint name;
    struct buf *buf;
};
#define NAMES 1024

/* What a context touched since its last submit. A job it marked as coming
 * (core/dmabuf.c) has its mark; one only re-armed after a submit (`soft`)
 * has none yet. */
#define TOUCHED 64
struct touch {
    struct buf *buf;
    unsigned mark;
    int written, soft;
};
struct context {
    EGLContext ctx;
    struct touch t[TOUCHED];
    int n;
    int busy, gone; /* a wait in progress without g_lock; eglDestroyContext came */
    struct context *next;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct buf *g_bufs;
static struct image {
    EGLImageKHR image;
    struct buf *buf;
    struct image *next;
} *g_images;
static struct name g_textures[NAMES], g_framebuffers[NAMES];
static int g_ntextures, g_nframebuffers;
static struct context *g_contexts;

static int g_state; /* 0 not decided, 1 on, -1 off */
static struct {
    EGLDisplay (*get_display)(void);
    EGLContext (*get_context)(void);
    EGLSyncKHR (*create_sync)(EGLDisplay, EGLenum, const EGLint *);
    EGLBoolean (*destroy_sync)(EGLDisplay, EGLSyncKHR);
    EGLint (*wait_sync)(EGLDisplay, EGLSyncKHR, EGLint);
    EGLint (*dup_fence)(EGLDisplay, EGLSyncKHR);
    const char *(*query)(EGLDisplay, EGLint);
    void (*flush)(void);
    void (*get_integer)(GLenum, GLint *);
    int (*begin)(int, unsigned, unsigned *, int *); /* libchameleon's; NULL in an older one */
    int (*end)(int, unsigned, unsigned, int);
} R;

/* Numbers for the debug log. */
static struct {
    unsigned waits, gpu_waits, cpu_waits, submits, fences, failed, marks, after, gave_up;
    uint64_t ask_ns, ask_max_ns, last_ns, after_ns, after_max_ns;
} g_stats;

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int on(void)
{
    if (g_state)
        return g_state > 0;
    int ok = 0;
    const char *env = getenv("CHAMELEON_ORDER");
    if (!(env && strcmp(env, "0") == 0) && cham_core_present()) {
        *(void **)&R.get_display = cham_egl_real("eglGetCurrentDisplay");
        *(void **)&R.get_context = cham_egl_real("eglGetCurrentContext");
        *(void **)&R.create_sync = cham_egl_real("eglCreateSyncKHR");
        *(void **)&R.destroy_sync = cham_egl_real("eglDestroySyncKHR");
        *(void **)&R.wait_sync = cham_egl_real("eglWaitSyncKHR");
        *(void **)&R.dup_fence = cham_egl_real("eglDupNativeFenceFDANDROID");
        *(void **)&R.query = cham_egl_real("eglQueryString");
        *(void **)&R.flush = cham_gl_real("glFlush");
        *(void **)&R.get_integer = cham_gl_real("glGetIntegerv");
        *(void **)&R.begin = dlsym(RTLD_DEFAULT, "cham_dmabuf_begin");
        *(void **)&R.end = dlsym(RTLD_DEFAULT, "cham_dmabuf_end");
        ok = R.get_display && R.get_context && R.create_sync && R.destroy_sync && R.wait_sync && R.dup_fence &&
             R.query && R.flush && R.get_integer;
        if (!ok)
            cham_log("GPU work on shared buffers is not ordered: the driver lacks fence functions");
    }
    g_state = ok ? 1 : -1;
    return ok;
}

/* The driver gives fence files (EGL_ANDROID_native_fence_sync) on this display. */
static int fence_files(EGLDisplay dpy)
{
    static int known = -1;
    if (known < 0 && dpy != EGL_NO_DISPLAY) {
        const char *e = R.query(dpy, EGL_EXTENSIONS);
        known = e && strstr(e, "EGL_ANDROID_native_fence_sync") != NULL;
        if (!known)
            cham_log("GPU work on shared buffers is not ordered: the driver has no fence files");
    }
    return known > 0;
}

static void buf_unref_locked(struct buf *b)
{
    if (!b || --b->refs > 0)
        return;
    for (struct buf **p = &g_bufs; *p; p = &(*p)->next)
        if (*p == b) {
            *p = b->next;
            break;
        }
    if (b->fd >= 0)
        close(b->fd);
    free(b);
}

/* ---- names ---- */

static struct buf *name_find_locked(struct name *t, int n, GLuint name)
{
    for (int i = 0; i < n; i++)
        if (t[i].name == name)
            return t[i].buf;
    return NULL;
}

static void name_drop_locked(struct name *t, int *n, GLuint name)
{
    for (int i = 0; i < *n; i++)
        if (t[i].name == name) {
            buf_unref_locked(t[i].buf);
            t[i] = t[--*n];
            return;
        }
}

static void name_set_locked(struct name *t, int *n, GLuint name, struct buf *b)
{
    name_drop_locked(t, n, name);
    if (!b || !name)
        return;
    if (*n == NAMES) {
        static int said;
        if (!said++)
            cham_log("more than %d GL objects show shared buffers; the newest are not ordered", NAMES);
        return;
    }
    b->refs++;
    t[*n].name = name;
    t[*n].buf = b;
    ++*n;
}

/* ---- waiting and fences ---- */

/* The context's GPU waits for `fence` (taken over); the thread does if the
 * GPU can't, as a driver without fences would make the job wait. */
static void wait_fence(int fence, int *gpu, int *cpu)
{
    if (fence < 0)
        return;
    struct pollfd p = {.fd = fence, .events = POLLIN};
    if (poll(&p, 1, 0) > 0) { /* done already */
        close(fence);
        return;
    }
    EGLDisplay dpy = R.get_display();
    const EGLint attribs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence, EGL_NONE};
    EGLSyncKHR sync = fence_files(dpy) ? R.create_sync(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs)
                                       : EGL_NO_SYNC_KHR;
    if (sync != EGL_NO_SYNC_KHR) { /* the sync owns the fd now */
        R.wait_sync(dpy, sync, 0);
        R.destroy_sync(dpy, sync);
        ++*gpu;
        return;
    }
    while (poll(&p, 1, 1000) < 0 && errno == EINTR)
        ;
    close(fence);
    ++*cpu;
}

static struct context *context_locked(void)
{
    EGLContext ctx = R.get_context();
    if (ctx == EGL_NO_CONTEXT)
        return NULL;
    struct context *c;
    for (c = g_contexts; c; c = c->next)
        if (c->ctx == ctx)
            return c;
    c = calloc(1, sizeof *c);
    if (!c)
        return NULL;
    c->ctx = ctx;
    c->next = g_contexts;
    g_contexts = c;
    return c;
}

static struct touch *touched(struct context *c, struct buf *b)
{
    for (int i = 0; i < c->n; i++)
        if (c->t[i].buf == b)
            return &c->t[i];
    return NULL;
}

/* Its jobs end without a fence, and what it touched is let go. */
static void context_clear_locked(struct context *c, int fence)
{
    for (int i = 0; i < c->n; i++) {
        struct touch *e = &c->t[i];
        unsigned flags = e->written ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ;
        if (e->buf->fd >= 0) {
            int r = e->mark ? R.end(e->buf->fd, flags, e->mark, fence)
                  : fence >= 0 ? ioctl(e->buf->fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE,
                                       &(struct dma_buf_import_sync_file){.flags = flags, .fd = fence})
                               : 0;
            if (r == 0 && fence >= 0)
                g_stats.fences++;
            else if (r != 0)
                g_stats.failed++;
        }
        buf_unref_locked(e->buf);
    }
    c->n = 0;
}

/* The current context touches `b`. A job not yet marked as coming is marked
 * (unless `soft`), and waits for what it must, with g_lock let go meanwhile
 * (the job it waits for may be another context's of this process). */
static void touch_locked(struct buf *b, int write, int soft)
{
    struct context *c = b && b->fd >= 0 ? context_locked() : NULL;
    if (!c)
        return;
    struct touch *e = touched(c, b);
    int mark = !soft && R.begin && R.end && (!e || e->soft || (write && !e->written));
    if (e && !mark && (!write || e->written))
        return; /* waited for this one already since the last submit */
    if (!e) {
        if (c->n == TOUCHED)
            return; /* not ordered; the next submit makes room */
        e = &c->t[c->n++];
        *e = (struct touch){.buf = b};
        b->refs++;
    }
    int i = (int)(e - c->t), was_written = e->written;
    unsigned id = e->mark;
    e->written |= write;
    e->soft = soft && (e->soft || !id);
    int fd = fcntl(b->fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return;
    c->busy++;
    pthread_mutex_unlock(&g_lock);

    uint64_t t = now_ns();
    int fence = -1, r = -1;
    unsigned flags = write || was_written ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ;
    if (mark)
        r = R.begin(fd, flags, &id, &fence);
    if (r < 0) { /* not marked: what EXPORT_SYNC_FILE gives */
        struct dma_buf_export_sync_file x = {.flags = flags, .fd = -1};
        if (ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &x) == 0)
            fence = x.fd;
        else
            r = -2;
    }
    t = now_ns() - t;
    int gpu = 0, cpu = 0;
    wait_fence(fence, &gpu, &cpu);
    close(fd);

    pthread_mutex_lock(&g_lock);
    c->busy--;
    g_stats.waits++;
    g_stats.gpu_waits += (unsigned)gpu;
    g_stats.cpu_waits += (unsigned)cpu;
    if (r == -2)
        g_stats.failed++;
    if (r >= 0) {
        g_stats.marks++;
        c->t[i].mark = id;
    }
    if (r >= 1) {
        g_stats.after++;
        g_stats.after_ns += t;
        if (t > g_stats.after_max_ns)
            g_stats.after_max_ns = t;
        if (r == 2 && !g_stats.gave_up++) {
            static int said;
            if (!said++)
                cham_log("another program began a job on a shared buffer and gave no fence within 100 ms; "
                         "this one goes on without it");
        }
    } else {
        g_stats.ask_ns += t;
        if (t > g_stats.ask_max_ns)
            g_stats.ask_max_ns = t;
    }
    if (c->gone && !c->busy) {
        context_clear_locked(c, -1);
        free(c);
    }
}

static void stats_locked(void)
{
    uint64_t now = now_ns();
    if (!getenv("CHAMELEON_DEBUG_LOG") || now - g_stats.last_ns < 5000000000ull)
        return;
    if (g_stats.last_ns && (g_stats.waits || g_stats.submits))
        cham_log("debug: shared buffers in the last 5 s: %u checks (%.3f ms avg, %.3f max), %u jobs marked, "
                 "%u waited for another's job (%.3f ms avg, %.3f max, %u gave up), %u GPU waits, %u CPU waits, "
                 "%u submits, %u fences given, %u calls failed",
                 g_stats.waits, g_stats.waits > g_stats.after ? g_stats.ask_ns / 1e6 / (g_stats.waits - g_stats.after) : 0.0,
                 g_stats.ask_max_ns / 1e6, g_stats.marks, g_stats.after,
                 g_stats.after ? g_stats.after_ns / 1e6 / g_stats.after : 0.0, g_stats.after_max_ns / 1e6,
                 g_stats.gave_up, g_stats.gpu_waits, g_stats.cpu_waits, g_stats.submits, g_stats.fences,
                 g_stats.failed);
    memset(&g_stats, 0, sizeof g_stats);
    g_stats.last_ns = now;
}

/* The buffer a framebuffer bound at `target` draws into. */
static struct buf *bound_framebuffer_locked(GLenum binding)
{
    GLint fb = 0;
    R.get_integer(binding, &fb);
    return fb ? name_find_locked(g_framebuffers, g_nframebuffers, (GLuint)fb) : NULL;
}

void cham_order_submit(void)
{
    if (g_state <= 0)
        return;
    pthread_mutex_lock(&g_lock);
    struct context *c = context_locked();
    if (c && c->n) {
        EGLDisplay dpy = R.get_display();
        EGLSyncKHR sync =
            fence_files(dpy) ? R.create_sync(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL) : EGL_NO_SYNC_KHR;
        int fence = -1;
        if (sync != EGL_NO_SYNC_KHR) {
            R.flush(); /* the fence file exists from then */
            fence = R.dup_fence(dpy, sync);
            R.destroy_sync(dpy, sync);
        }
        g_stats.submits++;
        context_clear_locked(c, fence); /* each job ends with the fence: a writer's or a reader's */
        if (fence >= 0)
            close(fence);
        /* Drawing goes on into the framebuffer still bound: as the next job
         * on Linux, it waits for everyone first. */
        touch_locked(bound_framebuffer_locked(GL_DRAW_FRAMEBUFFER_BINDING), 1, 1);
    }
    stats_locked();
    pthread_mutex_unlock(&g_lock);
}

/* ---- what the program does ---- */

void cham_order_image(EGLImageKHR image, int dmabuf)
{
    struct stat st;
    if (image == EGL_NO_IMAGE_KHR || !on() || fstat(dmabuf, &st) != 0)
        return;
    struct image *im = calloc(1, sizeof *im);
    if (!im)
        return;
    pthread_mutex_lock(&g_lock);
    struct buf *b;
    for (b = g_bufs; b; b = b->next)
        if (b->dev == st.st_dev && b->ino == st.st_ino)
            break;
    if (b && b->fd < 0) /* an image of it again */
        b->fd = fcntl(dmabuf, F_DUPFD_CLOEXEC, 0);
    if (!b && (b = calloc(1, sizeof *b)) != NULL) {
        b->fd = fcntl(dmabuf, F_DUPFD_CLOEXEC, 0);
        b->dev = st.st_dev;
        b->ino = st.st_ino;
        if (b->fd < 0) {
            free(b);
            b = NULL;
        } else {
            b->next = g_bufs;
            g_bufs = b;
        }
    }
    if (b) {
        b->refs++;
        b->images++;
        im->image = image;
        im->buf = b;
        im->next = g_images;
        g_images = im;
    } else {
        free(im);
    }
    pthread_mutex_unlock(&g_lock);
}

void cham_order_image_gone(EGLImageKHR image)
{
    if (g_state <= 0)
        return;
    pthread_mutex_lock(&g_lock);
    for (struct image **p = &g_images; *p; p = &(*p)->next)
        if ((*p)->image == image) {
            struct image *im = *p;
            *p = im->next;
            if (--im->buf->images == 0 && im->buf->fd >= 0) {
                close(im->buf->fd);
                im->buf->fd = -1;
            }
            buf_unref_locked(im->buf);
            free(im);
            break;
        }
    pthread_mutex_unlock(&g_lock);
}

/* glEGLImageTargetTexture2DOES(target, image) was done: the texture bound
 * at `target` shows the image's buffer from now. */
void cham_order_target(GLenum target, EGLImageKHR image)
{
    if (g_state <= 0)
        return;
    GLint tex = 0;
    R.get_integer(target == GL_TEXTURE_EXTERNAL_OES ? GL_TEXTURE_BINDING_EXTERNAL_OES : GL_TEXTURE_BINDING_2D, &tex);
    pthread_mutex_lock(&g_lock);
    struct buf *b = NULL;
    for (struct image *im = g_images; im; im = im->next)
        if (im->image == image)
            b = im->buf;
    if (tex)
        name_set_locked(g_textures, &g_ntextures, (GLuint)tex, b);
    pthread_mutex_unlock(&g_lock);
}

void cham_order_bind_texture(GLuint tex)
{
    if (g_state <= 0 || !g_ntextures || !tex)
        return;
    pthread_mutex_lock(&g_lock);
    touch_locked(name_find_locked(g_textures, g_ntextures, tex), 0, 0);
    pthread_mutex_unlock(&g_lock);
}

/* An upload into the texture bound at `target`. */
void cham_order_upload(GLenum target)
{
    if (g_state <= 0 || !g_ntextures)
        return;
    GLint tex = 0;
    R.get_integer(target == GL_TEXTURE_EXTERNAL_OES ? GL_TEXTURE_BINDING_EXTERNAL_OES : GL_TEXTURE_BINDING_2D, &tex);
    pthread_mutex_lock(&g_lock);
    touch_locked(tex ? name_find_locked(g_textures, g_ntextures, (GLuint)tex) : NULL, 1, 0);
    pthread_mutex_unlock(&g_lock);
}

void cham_order_delete_textures(GLsizei n, const GLuint *names)
{
    if (g_state <= 0 || !g_ntextures || !names)
        return;
    pthread_mutex_lock(&g_lock);
    for (GLsizei i = 0; i < n; i++)
        name_drop_locked(g_textures, &g_ntextures, names[i]);
    pthread_mutex_unlock(&g_lock);
}

void cham_order_bind_framebuffer(GLenum target, GLuint fb)
{
    if (g_state <= 0 || !g_nframebuffers || !fb)
        return;
    pthread_mutex_lock(&g_lock);
    touch_locked(name_find_locked(g_framebuffers, g_nframebuffers, fb), target != GL_READ_FRAMEBUFFER, 0);
    pthread_mutex_unlock(&g_lock);
}

/* glFramebufferTexture2D(target, attachment, ..., tex) was done. */
void cham_order_attach(GLenum target, GLenum attachment, GLuint tex)
{
    if (g_state <= 0 || attachment != GL_COLOR_ATTACHMENT0)
        return;
    int read = target == GL_READ_FRAMEBUFFER;
    GLint fb = 0;
    R.get_integer(read ? GL_READ_FRAMEBUFFER_BINDING : GL_DRAW_FRAMEBUFFER_BINDING, &fb);
    if (!fb)
        return;
    pthread_mutex_lock(&g_lock);
    struct buf *b = tex ? name_find_locked(g_textures, g_ntextures, tex) : NULL;
    if (b || g_nframebuffers)
        name_set_locked(g_framebuffers, &g_nframebuffers, (GLuint)fb, b);
    touch_locked(b, !read, 0);
    pthread_mutex_unlock(&g_lock);
}

void cham_order_delete_framebuffers(GLsizei n, const GLuint *names)
{
    if (g_state <= 0 || !g_nframebuffers || !names)
        return;
    pthread_mutex_lock(&g_lock);
    for (GLsizei i = 0; i < n; i++)
        name_drop_locked(g_framebuffers, &g_nframebuffers, names[i]);
    pthread_mutex_unlock(&g_lock);
}

/* eglDestroyContext: what it touched is not waited for by anyone any more. */
void cham_order_context_gone(EGLContext ctx)
{
    if (g_state <= 0)
        return;
    pthread_mutex_lock(&g_lock);
    for (struct context **p = &g_contexts; *p; p = &(*p)->next)
        if ((*p)->ctx == ctx) {
            struct context *c = *p;
            *p = c->next;
            c->gone = 1;
            if (!c->busy) { /* else the wait in progress finishes it */
                context_clear_locked(c, -1);
                free(c);
            }
            break;
        }
    pthread_mutex_unlock(&g_lock);
}
