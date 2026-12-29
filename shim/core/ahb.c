/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GBM buffer objects backed by AHardwareBuffers.
 *
 * The pixel memory is the dmabuf inside the gralloc native handle. Vendors
 * order the handle's fds differently (MediaTek puts a gralloc_extra metadata
 * fd first), so the dmabuf is found by what /proc says it is, not by index.
 * Any dup of that dmabuf identifies the buffer through (st_dev, st_ino).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <drm_fourcc.h>

#include "internal.h"

typedef struct {
    uint32_t width, height, layers, format;
    uint64_t usage;
    uint32_t stride, rfu0;
    uint64_t rfu1;
} ahb_desc;

typedef struct {
    int version, numFds, numInts;
    int data[];
} native_handle;

#define AHB_FORMAT_R8G8B8A8 1
#define AHB_FORMAT_R8G8B8X8 2
#define HAL_FORMAT_BGRA_8888 5 /* not in the NDK enum, but gralloc takes it */
#define AHB_FORMAT_R16G16B16A16_FLOAT 0x16
#define AHB_FORMAT_R10G10B10A2 0x2b
#define AHB_USAGE_CPU_READ_OFTEN 3ULL
#define AHB_USAGE_CPU_WRITE_OFTEN (3ULL << 4)
#define AHB_USAGE_CPU_WRITE_MASK (15ULL << 4)
#define AHB_USAGE_GPU_SAMPLED_IMAGE (1ULL << 8)
#define AHB_USAGE_GPU_COLOR_OUTPUT (1ULL << 9)

static struct {
    int (*allocate)(const ahb_desc *, AHardwareBuffer **);
    void (*acquire)(AHardwareBuffer *);
    void (*release)(AHardwareBuffer *);
    void (*describe)(const AHardwareBuffer *, ahb_desc *);
    int (*lock)(AHardwareBuffer *, uint64_t, int32_t, const void *, void **);
    int (*unlock)(AHardwareBuffer *, int32_t *);
    const native_handle *(*get_native_handle)(const AHardwareBuffer *);
    int (*recv_handle)(int, AHardwareBuffer **);
    int (*send_handle)(const AHardwareBuffer *, int);
    int (*is_supported)(const ahb_desc *); /* Android 10; asked only for the deep formats */
} ahb;

pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct cham_bo *g_bos;
static struct cham_bo *g_dumbs; /* chameleon-kernel: the dumb buffers, found by the file of their memory */

void cham_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "chameleon: %s\n", buf);
}

uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#ifdef CHAM_HOST_TEST
/* Desktop test build: memfd-backed stand-ins, so the fake KMS device can be
 * exercised with the real libdrm (shim/test/kms_test.c). */
#include <sys/mman.h>
struct AHardwareBuffer {
    ahb_desc desc;
    native_handle *nh;
    void *map;
    int refs;
};
static size_t host_cpp(uint32_t format) { return format == AHB_FORMAT_R16G16B16A16_FLOAT ? 8 : 4; }
/* A phone whose allocator has no deep formats: FAKE_AHB_NO_DEEP=1. */
static int host_supported(const ahb_desc *d)
{
    return d->format < AHB_FORMAT_R16G16B16A16_FLOAT || !getenv("FAKE_AHB_NO_DEEP");
}
/* The file's size: the rows as described (a 0 stands for the width). */
static size_t host_size(const ahb_desc *d)
{
    return (size_t)(d->stride ? d->stride : d->width) * d->height * host_cpp(d->format);
}
static int host_allocate(const ahb_desc *d, AHardwareBuffer **out)
{
    AHardwareBuffer *b = calloc(1, sizeof *b);
    b->desc = *d;
    b->desc.stride = getenv("FAKE_AHB_NO_STRIDE") ? 0 : d->width; /* as some phones' allocators answer */
    if (getenv("FAKE_AHB_LONG_ROWS")) /* rows padded, as others' */
        b->desc.stride = d->width + d->width / 2;
    b->refs = 1;
    b->nh = calloc(1, sizeof(native_handle) + sizeof(int));
    b->nh->numFds = 1;
    b->nh->data[0] = memfd_create("fake-ahb", MFD_CLOEXEC);
    if (ftruncate(b->nh->data[0], (off_t)host_size(&b->desc)) != 0)
        return -1;
    *out = b;
    return 0;
}
static void host_acquire(AHardwareBuffer *b) { b->refs++; }
static void host_release(AHardwareBuffer *b)
{
    if (--b->refs > 0)
        return;
    if (b->map)
        munmap(b->map, host_size(&b->desc));
    close(b->nh->data[0]);
    free(b->nh);
    free(b);
}
/* The tests' compositors read a buffer's pixels through this. */
int ahb_host_pixels_fd(const AHardwareBuffer *b) { return fcntl(b->nh->data[0], F_DUPFD_CLOEXEC, 0); }
static void host_describe(const AHardwareBuffer *b, ahb_desc *d) { *d = b->desc; }
static const native_handle *host_handle(const AHardwareBuffer *b) { return b->nh; }
/* Stand-in for AHardwareBuffer_recvHandleFromUnixSocket: one packet holding
 * the description and the buffer's (memfd) fd, as the tests' fake
 * AHardwareBuffer_sendHandleToUnixSocket writes it. */
#include <sys/socket.h>
static int host_recv(int sock, AHardwareBuffer **out)
{
    ahb_desc d;
    struct iovec iov = {.iov_base = &d, .iov_len = sizeof d};
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } control;
    struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.buf,
                        .msg_controllen = sizeof control.buf};
    if (recvmsg(sock, &mh, MSG_CMSG_CLOEXEC) != (ssize_t)sizeof d)
        return -1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    if (!c || c->cmsg_type != SCM_RIGHTS)
        return -1;
    AHardwareBuffer *b = calloc(1, sizeof *b);
    b->desc = d;
    b->refs = 1;
    b->nh = calloc(1, sizeof(native_handle) + sizeof(int));
    b->nh->numFds = 1;
    memcpy(&b->nh->data[0], CMSG_DATA(c), sizeof(int));
    *out = b;
    return 0;
}
/* ...and its sending side: the description and the memfd. */
static int host_send_desc(const ahb_desc *d, int fd, int sock)
{
    struct iovec iov = {.iov_base = (void *)d, .iov_len = sizeof *d};
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } control;
    memset(&control, 0, sizeof control);
    struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.buf,
                        .msg_controllen = sizeof control.buf};
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(int));
    return sendmsg(sock, &mh, MSG_NOSIGNAL) == (ssize_t)sizeof *d ? 0 : -1;
}
static int host_send(const AHardwareBuffer *b, int sock)
{
    return host_send_desc(&b->desc, b->nh->data[0], sock);
}
/* CPU access: the file's pages, mapped once for the buffer's life. */
static int host_lock(AHardwareBuffer *b, uint64_t usage, int32_t fence, const void *rect, void **out)
{
    (void)usage, (void)fence, (void)rect;
    size_t size = host_size(&b->desc);
    if (!b->map && (b->map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, b->nh->data[0], 0)) == MAP_FAILED)
        b->map = NULL;
    *out = b->map;
    return b->map ? 0 : -1;
}
static int host_unlock(AHardwareBuffer *b, int32_t *fence)
{
    (void)b, (void)fence;
    return 0;
}
static int ahb_load(void)
{
    ahb.lock = host_lock;
    ahb.unlock = host_unlock;
    ahb.send_handle = host_send;
    ahb.allocate = host_allocate;
    ahb.acquire = host_acquire;
    ahb.release = host_release;
    ahb.describe = host_describe;
    ahb.get_native_handle = host_handle;
    ahb.recv_handle = host_recv;
    ahb.is_supported = host_supported;
    return 1;
}
#else
static int ahb_load(void)
{
    static int loaded = -1;
    if (loaded >= 0)
        return loaded;
    void *lib = cham_android_dlopen(sizeof(void *) == 8 ? "/system/lib64/libnativewindow.so"
                                                        : "/system/lib/libnativewindow.so");
    if (lib) {
        *(void **)&ahb.allocate = dlsym(lib, "AHardwareBuffer_allocate");
        *(void **)&ahb.acquire = dlsym(lib, "AHardwareBuffer_acquire");
        *(void **)&ahb.release = dlsym(lib, "AHardwareBuffer_release");
        *(void **)&ahb.describe = dlsym(lib, "AHardwareBuffer_describe");
        *(void **)&ahb.lock = dlsym(lib, "AHardwareBuffer_lock");
        *(void **)&ahb.unlock = dlsym(lib, "AHardwareBuffer_unlock");
        *(void **)&ahb.get_native_handle = dlsym(lib, "AHardwareBuffer_getNativeHandle");
        *(void **)&ahb.recv_handle = dlsym(lib, "AHardwareBuffer_recvHandleFromUnixSocket");
        *(void **)&ahb.send_handle = dlsym(lib, "AHardwareBuffer_sendHandleToUnixSocket");
        *(void **)&ahb.is_supported = dlsym(lib, "AHardwareBuffer_isSupported");
    }
    loaded = lib && ahb.allocate && ahb.acquire && ahb.release && ahb.describe && ahb.get_native_handle;
    if (!loaded)
        cham_log("cannot use AHardwareBuffer from libnativewindow: %s", lib ? "missing symbols" : dlerror());
    return loaded;
}
#endif

/* Every format gbm allocates (ahb_format below); EGL imports them all, as a
 * real driver imports what its gbm allocates. The first four every phone
 * has. The two deep ones (10 bits a channel, 16-bit floats) are listed where
 * the phone's allocator says it makes them for the GPU to draw into and
 * sample; the card's planes don't take them, like a display engine that
 * scans out 8 bits only. */
static uint32_t g_formats[] = {DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888, DRM_FORMAT_XRGB8888,
                               DRM_FORMAT_ARGB8888, 0, 0, 0};
static int g_format_count;
static pthread_once_t g_formats_once = PTHREAD_ONCE_INIT;

static uint32_t deep_format(uint32_t drm_format)
{
    return drm_format == DRM_FORMAT_ABGR2101010 || drm_format == DRM_FORMAT_XBGR2101010 ? AHB_FORMAT_R10G10B10A2
           : drm_format == DRM_FORMAT_ABGR16161616F ? AHB_FORMAT_R16G16B16A16_FLOAT : 0;
}

static void find_formats(void)
{
    static const uint32_t k_deep[] = {DRM_FORMAT_ABGR2101010, DRM_FORMAT_ABGR16161616F};
    int n = 4;
    if (ahb_load() && ahb.is_supported)
        for (size_t i = 0; i < sizeof k_deep / sizeof k_deep[0]; i++) {
            ahb_desc d = {.width = 64, .height = 64, .layers = 1, .format = deep_format(k_deep[i]),
                          .usage = AHB_USAGE_GPU_SAMPLED_IMAGE | AHB_USAGE_GPU_COLOR_OUTPUT};
            if (ahb.is_supported(&d)) {
                g_formats[n++] = k_deep[i];
                /* Without alpha: the same buffers, whose alpha EGL's
                 * images of them read as 1 (as XRGB8888's, on Android's
                 * BGRA buffers). */
                if (k_deep[i] == DRM_FORMAT_ABGR2101010)
                    g_formats[n++] = DRM_FORMAT_XBGR2101010;
            }
        }
    g_format_count = n;
}

const uint32_t *cham_formats(int *count)
{
    pthread_once(&g_formats_once, find_formats);
    *count = g_format_count;
    return g_formats;
}

static uint32_t ahb_format(uint32_t drm_format)
{
    switch (drm_format) {
    case DRM_FORMAT_ABGR8888:
        return AHB_FORMAT_R8G8B8A8;
    case DRM_FORMAT_XBGR8888:
        return AHB_FORMAT_R8G8B8X8;
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XRGB8888:
        return HAL_FORMAT_BGRA_8888;
    default:
        return deep_format(drm_format);
    }
}

int cham_format_supported(uint32_t format)
{
    int n;
    const uint32_t *f = cham_formats(&n);
    for (int i = 0; i < n; i++)
        if (f[i] == format)
            return 1;
    return 0;
}

/* Bytes a pixel of a format takes. */
uint32_t cham_format_cpp(uint32_t format)
{
    return format == DRM_FORMAT_ABGR16161616F ? 8 : 4;
}

/* The DRM format of a buffer gbm could have allocated, from its AHB
 * format; 0 for any other. */
static uint32_t drm_format(uint32_t ahb_fmt)
{
    switch (ahb_fmt) {
    case AHB_FORMAT_R8G8B8A8:
        return DRM_FORMAT_ABGR8888;
    case AHB_FORMAT_R8G8B8X8:
        return DRM_FORMAT_XBGR8888;
    case HAL_FORMAT_BGRA_8888:
        return DRM_FORMAT_ARGB8888;
    case AHB_FORMAT_R10G10B10A2:
        return DRM_FORMAT_ABGR2101010;
    case AHB_FORMAT_R16G16B16A16_FLOAT:
        return DRM_FORMAT_ABGR16161616F;
    default:
        return 0;
    }
}

/* The handle fd that /proc calls a dmabuf, else the first one. */
static int find_dmabuf_fd(const native_handle *nh)
{
    for (int i = 0; i < nh->numFds; i++) {
        char path[64], link[128];
        snprintf(path, sizeof path, "/proc/self/fd/%d", nh->data[i]);
        ssize_t n = readlink(path, link, sizeof link - 1);
        if (n > 0) {
            link[n] = '\0';
            if (strstr(link, "dmabuf"))
                return nh->data[i];
        }
    }
    return nh->numFds > 0 ? nh->data[0] : -1;
}

/* ---- buffers from other processes (card.c) ---- */

int ahb_send(const AHardwareBuffer *b, int sock)
{
    return ahb_load() && ahb.send_handle ? ahb.send_handle(b, sock) : -1;
}

int bo_send(const struct cham_bo *bo, int sock)
{
#ifdef CHAM_HOST_TEST
    /* Also the test driver's buffers (gbm surfaces), which aren't ours. */
    ahb_desc d = {.width = bo->width, .height = bo->height, .layers = 1, .format = ahb_format(bo->format),
                  .stride = bo->stride / cham_format_cpp(bo->format)};
    return host_send_desc(&d, bo->pixels_fd, sock);
#else
    return ahb_send(bo->ahb, sock);
#endif
}

AHardwareBuffer *ahb_recv(int sock)
{
    AHardwareBuffer *b = NULL;
    if (!ahb_load() || !ahb.recv_handle || ahb.recv_handle(sock, &b) != 0)
        return NULL;
    return b;
}

void ahb_release(AHardwareBuffer *b)
{
    if (b)
        ahb.release(b);
}

void ahb_acquire(AHardwareBuffer *b)
{
    ahb.acquire(b);
}

uint32_t ahb_drm_format(const AHardwareBuffer *b)
{
    ahb_desc d;
    ahb.describe(b, &d);
    return drm_format(d.format);
}

/* ---- kernels whose dmabufs can't be told apart ----
 * Buffers are known everywhere by their dmabuf's file (device and inode), as
 * the kernel knows its own. Before Linux 5.3 (and its backports) every
 * dmabuf shares one anonymous inode, so there a buffer goes by a small file
 * of its own instead, handed out wherever its dmabuf would be: both ends of
 * every hand-over are this code, and the pixels travel as the
 * AHardwareBuffer. The file is no memory: a program that maps it, or gives
 * it to a driver that isn't ours, gets nothing of the buffer. */
#define STAND_IN_NAME "chameleon-buffer"

static int shared_inodes(int dmabuf)
{
#ifdef CHAM_HOST_TEST
    (void)dmabuf;
    return getenv("CHAM_TEST_SHARED_INO") != NULL;
#else
    char path[64], link[64];
    snprintf(path, sizeof path, "/proc/self/fd/%d", dmabuf);
    ssize_t n = readlink(path, link, sizeof link - 1);
    return n > 0 && (link[n] = 0, strcmp(link, "anon_inode:dmabuf") == 0);
#endif
}

int ahb_dmabuf_identity(const AHardwareBuffer *b, dev_t *dev, ino_t *ino)
{
    const native_handle *nh = ahb.get_native_handle(b);
    int fd = nh ? find_dmabuf_fd(nh) : -1;
    struct stat st;
    if (fd < 0 || real_fstat(fd, &st) != 0)
        return -1;
    *dev = st.st_dev;
    *ino = st.st_ino;
    return 0;
}

static struct cham_bo *bo_new(AHardwareBuffer *buffer, const native_handle *nh, uint32_t width, uint32_t height,
                              uint32_t stride, uint32_t format, int file);

/* ---- buffers whose dmabuf outlives them ----
 * As in the kernel, a dmabuf someone still holds keeps its buffer: KWin 6.8
 * destroys each gbm_bo right after taking its fd, then imports the fd. The
 * AHardwareBuffer can't be rebuilt from a dmabuf, so a buffer stays (refs 0)
 * while its dmabuf has more references than the buffer holds itself: the
 * kernel's own count (fdinfo "count:", every process, mapping and driver
 * import), or where there is none (a file standing in for the dmabuf, below),
 * its fds in every process of the session. That is
 * chameleon-kernel's job for every buffer it knows, as the kernel's for its
 * GEM objects; a process keeps its own buffer so only while chameleon-kernel
 * doesn't have it (two keepers would keep each other alive). */

/* The kernel's reference count of the dmabuf `fd` is, or -1. */
static int fdinfo_count(int fd)
{
    char path[64], buf[512];
    snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
    int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0)
        return -1;
    ssize_t n = read(f, buf, sizeof buf - 1);
    close(f);
    if (n <= 0)
        return -1;
    buf[n] = 0;
    const char *c = strstr(buf, "\ncount:");
    return c ? atoi(c + 7) : -1;
}

/* The fds of the file (dev, ino) in every process that can be looked into.
 * A memfd has no count in fdinfo, so this stands in for the kernel's count
 * of a dmabuf: for the test build's buffers, and for a dumb buffer's
 * memory that PRIME handed out. */
static int fds_everywhere(dev_t dev, ino_t ino)
{
    DIR *procs = opendir("/proc");
    int n = 0;
    for (struct dirent *p; procs && (p = readdir(procs));) {
        char dir[300];
        if (p->d_name[0] < '1' || p->d_name[0] > '9')
            continue;
        snprintf(dir, sizeof dir, "/proc/%s/fd", p->d_name);
        DIR *fds = opendir(dir);
        for (struct dirent *e; fds && (e = readdir(fds));) {
            char path[600];
            struct stat st;
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            if (e->d_name[0] != '.' && stat(path, &st) == 0 && st.st_dev == dev && st.st_ino == ino)
                n++;
        }
        if (fds)
            closedir(fds);
    }
    if (procs)
        closedir(procs);
    return n;
}

int fd_holders(dev_t dev, ino_t ino) { return fds_everywhere(dev, ino); }

static int dmabuf_refs(const struct cham_bo *bo)
{
#ifdef CHAM_HOST_TEST
    return fds_everywhere(bo->dmabuf_dev, bo->dmabuf_ino);
#endif
    int n = bo->stand_in ? -1 : fdinfo_count(bo->dmabuf_fd);
    return n >= 0 ? n : fds_everywhere(bo->dmabuf_dev, bo->dmabuf_ino);
}

/* The references the buffer holds itself: our dup and the handle's fds of
 * the same dmabuf. Counted, not measured: right after allocating, Android's
 * allocator may still hold one more for a moment. */
static int own_refs(const struct cham_bo *bo)
{
    const native_handle *nh = ahb.get_native_handle(bo->ahb);
    int n = 1;
    struct stat st;
    for (int i = 0; nh && i < nh->numFds; i++)
        if (real_fstat(nh->data[i], &st) == 0 && st.st_dev == bo->dmabuf_dev && st.st_ino == bo->dmabuf_ino)
            n++;
    return n;
}

static void bo_free_locked(struct cham_bo *bo)
{
    link_forget_bo_locked(bo);
    if (bo->dumb) { /* plain memory: no AHardwareBuffer */
        for (struct cham_bo **p = &g_dumbs; *p; p = &(*p)->next) {
            if (*p == bo) {
                *p = bo->next;
                break;
            }
        }
        munmap(bo->dumb->mem, bo->dumb->size);
        close(bo->dumb->fd);
        free(bo->dumb);
        free(bo);
        return;
    }
    if (bo->release_fence >= 0)
        close(bo->release_fence);
    for (int i = 0; i < 2; i++)
        if (bo->fence[i] >= 0)
            close(bo->fence[i]);
    close(bo->dmabuf_fd);
    if (bo->release)
        bo->release(bo->ahb);
    else
        ahb.release(bo->ahb);
    free(bo);
}

/* Frees the buffers nobody holds any more. Each buffer without a handle
 * costs a look at its dmabuf's count (a file under /proc), so only a call
 * that makes or takes in a buffer always looks (`now`); the lookups, which
 * come several times a frame, look ten times a second at most. A buffer
 * kept a moment longer can't be taken for another: it holds its own dmabuf,
 * so no other buffer comes by its identity meanwhile. */
static struct {
    uint64_t last, runs, skipped, looked, freed, ns, max;
} g_reap;

static void reap_locked(int now)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t t0 = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    if (!now && g_reap.last && t0 - g_reap.last < 100000000u) {
        g_reap.skipped++;
        return;
    }
    for (struct cham_bo **p = &g_bos; *p;) {
        struct cham_bo *bo = *p;
        if (bo->refs == 0)
            g_reap.looked++;
        if (bo->refs == 0 && dmabuf_refs(bo) <= bo->base_refs) {
            *p = bo->next;
            bo_free_locked(bo);
            g_reap.freed++;
        } else {
            p = &bo->next;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t t1 = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
    g_reap.last = t1;
    g_reap.runs++;
    g_reap.ns += t1 - t0;
    if (t1 - t0 > g_reap.max)
        g_reap.max = t1 - t0;
}

void ahb_report(FILE *out)
{
    pthread_mutex_lock(&g_lock);
    unsigned kept = 0, all = 0;
    for (struct cham_bo *bo = g_bos; bo; bo = bo->next)
        all++, kept += bo->refs == 0;
    fprintf(out,
            "buffers: %u known, %u of them kept only by a dmabuf someone holds; looked for buffers to free %llu "
            "times (%.3f ms each, %.1f at most, %.1f dmabuf counts read each), %llu freed; %llu lookups did not "
            "look\n",
            all, kept, (unsigned long long)g_reap.runs, g_reap.runs ? (double)g_reap.ns / 1e6 / (double)g_reap.runs : 0,
            (double)g_reap.max / 1e6, g_reap.runs ? (double)g_reap.looked / (double)g_reap.runs : 0,
            (unsigned long long)g_reap.freed, (unsigned long long)g_reap.skipped);
    pthread_mutex_unlock(&g_lock);
}

dev_t g_dmabuf_dev;

struct cham_bo *ahb_import(AHardwareBuffer *b, uint32_t format, int file)
{
    dev_t dev;
    ino_t ino;
    const native_handle *h = ahb_load() ? ahb.get_native_handle(b) : NULL;
    struct stat fst;
    if (!h || file < 0 || !shared_inodes(find_dmabuf_fd(h)) || real_fstat(file, &fst) != 0)
        file = -1; /* the dmabuf itself tells the buffer */
    if (file >= 0) {
        dev = fst.st_dev;
        ino = fst.st_ino;
    }
    if (!cham_format_supported(format) || (file < 0 && ahb_dmabuf_identity(b, &dev, &ino) != 0)) {
        ahb.release(b);
        return NULL;
    }
    pthread_mutex_lock(&g_lock);
    reap_locked(1);
    for (struct cham_bo *bo = g_bos; bo; bo = bo->next) {
        if (bo->dmabuf_dev == dev && bo->dmabuf_ino == ino) {
            bo_ref_locked(bo);
            pthread_mutex_unlock(&g_lock);
            ahb.release(b); /* already known */
            return bo;
        }
    }
    pthread_mutex_unlock(&g_lock);
    ahb_desc d;
    ahb.describe(b, &d);
    struct cham_bo *bo = bo_new(b, ahb.get_native_handle(b), d.width, d.height, d.stride * cham_format_cpp(format),
                                format, file);
    if (!bo) {
        ahb.release(b);
        return NULL;
    }
    /* Kept while its dmabuf is held anywhere (another process, a driver),
     * not only while handles hold it: the kernel's GEM object lifetime. */
    bo->base_refs = own_refs(bo);
    __atomic_store_n(&bo->exported, 1, __ATOMIC_RELAXED);
    return bo;
}

struct cham_bo *ahb_bo_for_dmabuf(dev_t dev, ino_t ino)
{
    struct cham_bo *found = NULL;
    pthread_mutex_lock(&g_lock);
    reap_locked(0);
    for (struct cham_bo *bo = g_bos; bo && !found; bo = bo->next) {
        if (bo->dmabuf_dev == dev && bo->dmabuf_ino == ino) {
            bo_ref_locked(bo);
            found = bo;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

struct cham_bo *ahb_bo_for_fd(int fd)
{
    struct stat st;
    if (fd < 0 || real_fstat(fd, &st) != 0)
        return NULL;
    return ahb_bo_for_dmabuf(st.st_dev, st.st_ino);
}

int ahb_is_dmabuf(int fd)
{
    char path[64], link[128];
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(path, link, sizeof link - 1);
    if (n <= 0)
        return 0;
    link[n] = 0;
    /* The kernel's names for a dmabuf: its own filesystem's (5.3+, and
     * backported), or the anonymous inode's before. */
    return strncmp(link, "/dmabuf:", 8) == 0 || strcmp(link, "anon_inode:dmabuf") == 0 ||
           strncmp(link, "/memfd:" STAND_IN_NAME, 7 + sizeof STAND_IN_NAME - 1) == 0;
}

/* A bo for `buffer` (whose reference it takes over on success). */
static struct cham_bo *bo_new(AHardwareBuffer *buffer, const native_handle *nh, uint32_t width, uint32_t height,
                              uint32_t stride, uint32_t format, int file)
{
    int src = nh ? find_dmabuf_fd(nh) : -1;
    int stand_in = src >= 0 && shared_inodes(src);
    int fd = -1;
    if (!stand_in) {
        fd = src >= 0 ? fcntl(src, F_DUPFD_CLOEXEC, 0) : -1;
    } else if (file >= 0) { /* the one it already goes by */
        fd = fcntl(file, F_DUPFD_CLOEXEC, 0);
    } else {
        static int said;
        if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
            cham_info("buffers: this kernel's dmabufs can't be told apart (before Linux 5.3); "
                      "each buffer goes by a file of its own instead");
        fd = (int)syscall(__NR_memfd_create, STAND_IN_NAME, 1u /* MFD_CLOEXEC */);
        /* as long as the buffer, for who asks a dmabuf its size */
        if (fd >= 0 && ftruncate(fd, (off_t)(stride ? stride : width * cham_format_cpp(format)) * height) != 0) {
            close(fd);
            fd = -1;
        }
    }
    struct stat st;
    if (fd < 0 || real_fstat(fd, &st) != 0) {
        cham_log("gralloc handle has no usable dmabuf fd");
        if (fd >= 0)
            close(fd);
        errno = ENODEV;
        return NULL;
    }

    if (!stride) {
        /* Some allocators (Samsung's) give no row length for a buffer only
         * the GPU touches; its rows hold the width, as the kernel's checks
         * need a framebuffer's pitch to say. */
        static int said;
        if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
            cham_info("buffers: the phone's allocator gives no row length for a %ux%u buffer; "
                      "%u bytes (the width) are reported", width, height, width * cham_format_cpp(format));
        stride = width * cham_format_cpp(format);
    }
    struct cham_bo *bo = calloc(1, sizeof *bo);
    bo->width = width;
    bo->height = height;
    bo->format = format;
    bo->stride = stride;
    bo->ahb = buffer;
    bo->dmabuf_fd = fd;
    bo->stand_in = stand_in;
    bo->pixels_fd = src;
    bo->dmabuf_dev = st.st_dev;
    bo->dmabuf_ino = st.st_ino;
    __atomic_store_n(&g_dmabuf_dev, st.st_dev, __ATOMIC_RELAXED);
    bo->refs = 1;
    bo->slot = -1;
    bo->release_fence = -1;
    bo->fence[0] = bo->fence[1] = -1;

    pthread_mutex_lock(&g_lock);
    bo->next = g_bos;
    g_bos = bo;
    pthread_mutex_unlock(&g_lock);
    return bo;
}

struct cham_bo *cham_bo_wrap(AHardwareBuffer *ahb, const void *native_handle, uint32_t width, uint32_t height,
                             uint32_t stride, uint32_t format, void (*release)(AHardwareBuffer *))
{
    struct cham_bo *bo = bo_new(ahb, native_handle, width, height, stride, format, -1);
    if (bo)
        bo->release = release;
    return bo;
}

#define MAX_GBM_WINDOWS 16
static struct {
    void *surface, *window;
    uint32_t format;
} g_gbm_windows[MAX_GBM_WINDOWS]; /* under g_lock */

void cham_gbm_window_set(void *surface, void *window, uint32_t format)
{
    pthread_mutex_lock(&g_lock);
    int i = 0;
    while (i < MAX_GBM_WINDOWS && g_gbm_windows[i].surface != surface)
        i++;
    if (i == MAX_GBM_WINDOWS && window) { /* new: a free entry */
        i = 0;
        while (i < MAX_GBM_WINDOWS && g_gbm_windows[i].surface)
            i++;
    }
    if (i < MAX_GBM_WINDOWS) {
        g_gbm_windows[i].surface = window ? surface : NULL;
        g_gbm_windows[i].window = window;
        g_gbm_windows[i].format = format;
    }
    pthread_mutex_unlock(&g_lock);
}

void *cham_gbm_window_get(void *surface, uint32_t *format)
{
    void *window = NULL;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; surface && i < MAX_GBM_WINDOWS; i++) {
        if (g_gbm_windows[i].surface == surface) {
            window = g_gbm_windows[i].window;
            *format = g_gbm_windows[i].format;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return window;
}

struct gbm_bo_entry {
    void *gbm_bo;
    struct cham_bo *cb;
    struct gbm_bo_entry *next;
};
static struct gbm_bo_entry *g_gbm_bos; /* under g_lock */

void cham_gbm_bo_set(void *gbm_bo, struct cham_bo *cb)
{
    pthread_mutex_lock(&g_lock);
    struct gbm_bo_entry **e = &g_gbm_bos;
    while (*e && (*e)->gbm_bo != gbm_bo)
        e = &(*e)->next;
    if (*e && !cb) {
        struct gbm_bo_entry *gone = *e;
        *e = gone->next;
        free(gone);
    } else if (*e) {
        (*e)->cb = cb;
    } else if (cb) {
        struct gbm_bo_entry *n = malloc(sizeof *n);
        if (n) {
            *n = (struct gbm_bo_entry){gbm_bo, cb, g_gbm_bos};
            g_gbm_bos = n;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

AHardwareBuffer *cham_gbm_bo_ahb_acquire(void *gbm_bo, uint32_t *format)
{
    AHardwareBuffer *b = NULL;
    pthread_mutex_lock(&g_lock);
    for (struct gbm_bo_entry *e = g_gbm_bos; gbm_bo && e; e = e->next) {
        if (e->gbm_bo == gbm_bo && e->cb->ahb) {
            b = e->cb->ahb;
            *format = e->cb->format;
            ahb_acquire(b);
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return b;
}

struct cham_bo *cham_bo_create(uint32_t width, uint32_t height, uint32_t format, uint32_t usage)
{
    uint32_t afmt = cham_format_supported(format) ? ahb_format(format) : 0;
    if (!afmt || !width || !height || !ahb_load()) {
        errno = EINVAL;
        return NULL;
    }
    ahb_desc desc = {.width = width, .height = height, .layers = 1, .format = afmt,
                     .usage = AHB_USAGE_GPU_SAMPLED_IMAGE | AHB_USAGE_GPU_COLOR_OUTPUT};
    if (usage & (CHAM_USE_LINEAR | CHAM_USE_WRITE | CHAM_USE_CURSOR))
        desc.usage |= AHB_USAGE_CPU_READ_OFTEN | AHB_USAGE_CPU_WRITE_OFTEN;

    pthread_mutex_lock(&g_lock);
    reap_locked(1);
    pthread_mutex_unlock(&g_lock);
    AHardwareBuffer *buffer = NULL;
    if (ahb.allocate(&desc, &buffer) != 0 || !buffer) {
        cham_log("AHardwareBuffer_allocate %ux%u format 0x%x failed", width, height, format);
        errno = ENOMEM;
        return NULL;
    }
    ahb.describe(buffer, &desc);

    struct cham_bo *bo = bo_new(buffer, ahb.get_native_handle(buffer), width, height, desc.stride * cham_format_cpp(format), format, -1);
    if (!bo)
        ahb.release(buffer);
    else
        bo->base_refs = own_refs(bo);
    return bo;
}

/* Frees the handed-out dumb buffers whose file nobody else has open now. */
static void reap_dumbs_locked(void)
{
    for (struct cham_bo *bo = g_dumbs, *next; bo; bo = next) {
        next = bo->next;
        if (bo->refs == 0 && fds_everywhere(bo->dmabuf_dev, bo->dmabuf_ino) <= 1)
            bo_free_locked(bo);
    }
}

struct cham_bo *bo_new_dumb(uint64_t size)
{
    reap_dumbs_locked();
    static uint64_t next_offset = 0x100000000ull; /* as the kernel's: past any file offset */
    struct cham_bo *bo = calloc(1, sizeof *bo);
    struct cham_dumb *d = calloc(1, sizeof *d);
    int fd = (int)syscall(__NR_memfd_create, "chameleon-dumb", 1u /* MFD_CLOEXEC */);
    struct stat st;
    void *mem = fd >= 0 && ftruncate(fd, (off_t)size) == 0 && real_fstat(fd, &st) == 0
                    ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (!bo || !d || mem == MAP_FAILED) {
        if (mem != MAP_FAILED)
            munmap(mem, size);
        if (fd >= 0)
            close(fd);
        free(d);
        free(bo);
        return NULL;
    }
    d->offset = __atomic_fetch_add(&next_offset, size, __ATOMIC_RELAXED);
    d->fd = fd;
    d->mem = mem;
    d->size = size;
    bo->dumb = d;
    bo->refs = 1;
    bo->slot = -1;
    bo->release_fence = -1;
    bo->fence[0] = bo->fence[1] = -1;
    bo->dmabuf_fd = -1;
    bo->dmabuf_dev = st.st_dev; /* what PRIME hands out of it is this file */
    bo->dmabuf_ino = st.st_ino;
    bo->next = g_dumbs;
    g_dumbs = bo;
    return bo;
}

struct cham_bo *bo_dumb_for_fd(int fd)
{
    struct stat st;
    struct cham_bo *found = NULL;
    if (real_fstat(fd, &st) != 0)
        return NULL;
    pthread_mutex_lock(&g_lock);
    reap_dumbs_locked();
    for (struct cham_bo *bo = g_dumbs; bo && !found; bo = bo->next) {
        if (bo->dmabuf_dev == st.st_dev && bo->dmabuf_ino == st.st_ino) {
            bo_ref_locked(bo);
            found = bo;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

void bo_ref_locked(struct cham_bo *bo)
{
    bo->refs++;
}

void bo_unref_locked(struct cham_bo *bo)
{
    if (--bo->refs > 0)
        return;
    /* No handle, framebuffer or plane shows it any more: the app lets go of
     * it, as a display engine would, so its reference doesn't keep it. */
    link_forget_bo_locked(bo);
    /* A dumb buffer PRIME handed out lives while its file is open anywhere
     * besides here, as the kernel's object does: Mesa's software driver
     * exports one, closes the handle and imports the file again later. */
    if (bo->dumb && bo->exported && fds_everywhere(bo->dmabuf_dev, bo->dmabuf_ino) > 1)
        return; /* freed by reap_dumbs_locked() */
    if (__atomic_load_n(&bo->exported, __ATOMIC_RELAXED) && !bo->in_service && bo->base_refs > 0 &&
        dmabuf_refs(bo) > bo->base_refs)
        return; /* its dmabuf is still held: kept, freed by reap_locked() */
    for (struct cham_bo **p = &g_bos; *p; p = &(*p)->next) {
        if (*p == bo) {
            *p = bo->next;
            break;
        }
    }
    bo_free_locked(bo);
}

void cham_bo_unref(struct cham_bo *bo)
{
    if (!bo)
        return;
    pthread_mutex_lock(&g_lock);
    bo_unref_locked(bo);
    pthread_mutex_unlock(&g_lock);
}

struct cham_bo *cham_bo_from_fd(int fd)
{
    struct stat st;
    if (fd < 0 || real_fstat(fd, &st) != 0)
        return NULL;
    struct cham_bo *found = NULL;
    pthread_mutex_lock(&g_lock);
    for (struct cham_bo *bo = g_bos; bo; bo = bo->next) {
        if (bo->dmabuf_dev == st.st_dev && bo->dmabuf_ino == st.st_ino) {
            found = bo;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

int cham_bo_export_fd(struct cham_bo *bo)
{
    __atomic_store_n(&bo->exported, 1, __ATOMIC_RELAXED); /* callers may hold g_lock (PRIME) */
    return fcntl(bo->dmabuf_fd, F_DUPFD_CLOEXEC, 0);
}

AHardwareBuffer *cham_bo_ahb(struct cham_bo *bo)
{
    return bo->ahb;
}

int cham_bo_cpu(const struct cham_bo *bo)
{
    ahb_desc d;
    ahb.describe(bo->ahb, &d);
    return (d.usage & AHB_USAGE_CPU_WRITE_MASK) != 0;
}

void *cham_bo_lock(struct cham_bo *bo)
{
    void *ptr = NULL;
    if (!ahb.lock || ahb.lock(bo->ahb, AHB_USAGE_CPU_READ_OFTEN | AHB_USAGE_CPU_WRITE_OFTEN, -1, NULL, &ptr) != 0)
        return NULL;
    return ptr;
}

void cham_bo_unlock(struct cham_bo *bo)
{
    if (ahb.unlock)
        ahb.unlock(bo->ahb, NULL);
}

int bo_take_release_fences_locked(int *fences, int max)
{
    int n = 0;
    for (struct cham_bo *bo = g_bos; bo && n < max; bo = bo->next) {
        if (bo->release_fence >= 0) {
            fences[n++] = bo->release_fence;
            bo->release_fence = -1;
        }
    }
    return n;
}
