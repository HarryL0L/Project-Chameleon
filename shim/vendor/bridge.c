/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The vendor library's link to libchameleon.so, resolved at run time.
 *
 * libEGL_chameleon.so is loaded into every EGL program that glvnd routes to
 * it, while libchameleon.so (the card node, gbm buffers, crash reporter) is
 * LD_PRELOADed only into the programs of a Chameleon session. So the vendor
 * does not link against it: the few core functions the EGL code uses are
 * looked up with dlsym(RTLD_DEFAULT) and simply absent elsewhere (no dmabuf
 * import, which only makes sense for Chameleon's own gbm buffers anyway).
 *
 * The crash breadcrumbs (last GL/EGL calls) live here and are handed to
 * libchameleon's crash reporter once the process renders with Android's
 * driver.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "../../common/chameleon_drm.h"
#include "../core/cham_shim.h"
#include "vendor.h"
#include "window.h"

const char *volatile cham_last_gl;
const char *volatile cham_call_ring[CHAM_CALL_RING];
volatile unsigned cham_call_pos;
static char g_note[256];

/* ---- what the GL and EGL calls took, in a recorded session ----
 *
 * Every 5 s one "call time:" line of the calls that took the most, and a
 * "slow call:" line for each call of 5 ms or more (300 a program at most);
 * straight to the recorder, as the frame times go (window.c). */
int cham_calls_timed;
__attribute__((constructor)) static void calls_timed_init(void)
{
    cham_calls_timed = getenv("CHAMELEON_DEBUG_LOG") != NULL;
}

uint64_t cham_call_begin(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#define CALL_NAMES 96
static struct {
    const char *name;
    unsigned n, slow;
    uint64_t total, max;
} g_calls[CALL_NAMES];
static pthread_mutex_t g_calls_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_calls_since;
static unsigned g_calls_lines;

static const char *calls_prog(void)
{
    static char comm[32];
    if (!comm[0]) {
        FILE *f = fopen("/proc/self/comm", "re");
        if (!f || !fgets(comm, sizeof comm, f))
            strcpy(comm, "?");
        if (f)
            fclose(f);
        comm[strcspn(comm, "\n")] = 0;
    }
    return comm;
}

static void calls_say_locked(uint64_t now, int last)
{
    char line[1500];
    uint64_t sum = 0;
    for (int i = 0; i < CALL_NAMES && g_calls[i].name; i++)
        sum += g_calls[i].total;
    int off = snprintf(line, sizeof line, "chameleon: call time: %s[%d]: GL and EGL calls took %.1f ms of %.1f s:",
                       calls_prog(), (int)getpid(), (double)sum / 1e6, (double)(now - g_calls_since) / 1e9);
    int said = 0;
    for (int k = 0; k < 8 && off < (int)sizeof line - 2; k++) { /* the eight that took the most */
        int best = -1;
        for (int i = 0; i < CALL_NAMES && g_calls[i].name; i++)
            if (g_calls[i].total && (best < 0 || g_calls[i].total > g_calls[best].total))
                best = i;
        if (best < 0 || g_calls[best].total < 1000000)
            break;
        off += snprintf(line + off, sizeof line - 2 - (size_t)off, "%s %s %.1f ms in %u (at most %.1f, %u of 5 ms or more)",
                        said++ ? ";" : "", g_calls[best].name, (double)g_calls[best].total / 1e6, g_calls[best].n,
                        (double)g_calls[best].max / 1e6, g_calls[best].slow);
        g_calls[best].total = 0;
    }
    if (off > (int)sizeof line - 2)
        off = (int)sizeof line - 2;
    line[off++] = '\n';
    if (said && (last || sum >= 50000000)) /* under 1% of the time: not worth a line, but a program's last */
        cham_frame_say(line, off);
    memset(g_calls, 0, sizeof g_calls);
    g_calls_since = now;
}

void cham_call_end(struct cham_call_timer *c)
{
    if (!c->t0)
        return;
    uint64_t now = cham_call_begin(), d = now - c->t0;
    if (d < 20000 && now - g_calls_since < 5000000000ull)
        return; /* under 0.02 ms: not counted, to keep this cheap */
    pthread_mutex_lock(&g_calls_lock);
    if (!g_calls_since)
        g_calls_since = now;
    for (int i = 0; i < CALL_NAMES; i++) {
        if (g_calls[i].name && g_calls[i].name != c->name && strcmp(g_calls[i].name, c->name) != 0)
            continue;
        g_calls[i].name = c->name;
        g_calls[i].n++;
        g_calls[i].total += d;
        if (d > g_calls[i].max)
            g_calls[i].max = d;
        if (d >= 5000000)
            g_calls[i].slow++;
        break;
    }
    if (d >= 5000000 && g_calls_lines < 300) {
        char line[200];
        g_calls_lines++;
        int n = snprintf(line, sizeof line, "chameleon: slow call: %s[%d] (thread %ld): %s took %.1f ms\n", calls_prog(),
                         (int)getpid(), (long)syscall(SYS_gettid), c->name, (double)d / 1e6);
        cham_frame_say(line, n < (int)sizeof line ? n : (int)sizeof line - 1);
    }
    if (now - g_calls_since >= 5000000000ull)
        calls_say_locked(now, 0);
    pthread_mutex_unlock(&g_calls_lock);
}

/* A program that ends in the usual way says its last calls too. */
__attribute__((destructor)) static void calls_last(void)
{
    if (!cham_calls_timed || !g_calls_since)
        return;
    pthread_mutex_lock(&g_calls_lock);
    calls_say_locked(cham_call_begin(), 1);
    pthread_mutex_unlock(&g_calls_lock);
}

void cham_crash_note(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_note, sizeof g_note, fmt, ap);
    va_end(ap);
}

void cham_log(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "chameleon: %s\n", buf);
}

static struct {
    struct cham_bo *(*bo_from_fd)(int);
    AHardwareBuffer *(*bo_ahb)(struct cham_bo *);
    const uint32_t *(*formats)(int *);
    AHardwareBuffer *(*buffer_ahb_acquire)(int);
    void (*buffer_ahb_release)(AHardwareBuffer *);
    void *(*gbm_window_get)(void *, uint32_t *);
    AHardwareBuffer *(*gbm_bo_ahb_acquire)(void *, uint32_t *);
    /* for EGL_MESA_image_dma_buf_export */
    struct cham_bo *(*bo_create)(uint32_t, uint32_t, uint32_t, uint32_t);
    void (*bo_unref)(struct cham_bo *);
    int (*bo_export_fd)(struct cham_bo *);
    uint32_t (*bo_handle_open)(struct cham_bo *, int);
    void (*bo_handle_close)(int, uint32_t);
    /* for Wayland windows' buffers */
    struct cham_bo *(*bo_wrap)(AHardwareBuffer *, const void *, uint32_t, uint32_t, uint32_t, uint32_t,
                               void (*)(AHardwareBuffer *));
    int (*dmabuf_write_fence)(int, int);
    int (*dmabuf_write_fence_why)(int, int, int *);
} core;

static void resolve(void)
{
    *(void **)&core.bo_from_fd = dlsym(RTLD_DEFAULT, "cham_bo_from_fd");
    *(void **)&core.bo_ahb = dlsym(RTLD_DEFAULT, "cham_bo_ahb");
    *(void **)&core.formats = dlsym(RTLD_DEFAULT, "cham_formats");
    *(void **)&core.buffer_ahb_acquire = dlsym(RTLD_DEFAULT, "cham_buffer_ahb_acquire");
    *(void **)&core.buffer_ahb_release = dlsym(RTLD_DEFAULT, "cham_buffer_ahb_release");
    *(void **)&core.gbm_window_get = dlsym(RTLD_DEFAULT, "cham_gbm_window_get");
    *(void **)&core.gbm_bo_ahb_acquire = dlsym(RTLD_DEFAULT, "cham_gbm_bo_ahb_acquire");
    *(void **)&core.bo_create = dlsym(RTLD_DEFAULT, "cham_bo_create");
    *(void **)&core.bo_unref = dlsym(RTLD_DEFAULT, "cham_bo_unref");
    *(void **)&core.bo_export_fd = dlsym(RTLD_DEFAULT, "cham_bo_export_fd");
    *(void **)&core.bo_handle_open = dlsym(RTLD_DEFAULT, "cham_bo_handle_open");
    *(void **)&core.bo_handle_close = dlsym(RTLD_DEFAULT, "cham_bo_handle_close");
    *(void **)&core.bo_wrap = dlsym(RTLD_DEFAULT, "cham_bo_wrap");
    *(void **)&core.dmabuf_write_fence = dlsym(RTLD_DEFAULT, "cham_dmabuf_write_fence");
    *(void **)&core.dmabuf_write_fence_why = dlsym(RTLD_DEFAULT, "cham_dmabuf_write_fence_why");
    if (!core.bo_create || !core.bo_unref || !core.bo_export_fd || !core.bo_handle_open || !core.bo_handle_close)
        core.bo_create = NULL; /* no texture export (cham_bo_create() answers NULL) */
    if (!core.bo_from_fd || !core.bo_ahb || !core.formats || !core.buffer_ahb_acquire || !core.buffer_ahb_release)
        memset(&core, 0, sizeof core);
}

static void arm(void)
{
    void (*attach)(const struct cham_crash_breadcrumbs *);
    *(void **)&attach = dlsym(RTLD_DEFAULT, "cham_crash_attach");
    if (attach) {
        static const struct cham_crash_breadcrumbs crumbs = {
            .last_call = &cham_last_gl,
            .ring = cham_call_ring,
            .pos = &cham_call_pos,
            .note = g_note,
        };
        attach(&crumbs);
    }
}

void cham_crash_arm(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, arm);
}

static void ensure_resolved(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, resolve);
}

int cham_core_present(void)
{
    ensure_resolved();
    return core.bo_from_fd != NULL;
}

struct cham_bo *cham_bo_from_fd(int fd)
{
    return cham_core_present() ? core.bo_from_fd(fd) : NULL;
}

AHardwareBuffer *cham_bo_ahb(struct cham_bo *bo)
{
    return cham_core_present() ? core.bo_ahb(bo) : NULL;
}

AHardwareBuffer *cham_buffer_ahb_acquire(int fd)
{
    return cham_core_present() ? core.buffer_ahb_acquire(fd) : NULL;
}

void cham_buffer_ahb_release(AHardwareBuffer *b)
{
    if (b && cham_core_present())
        core.buffer_ahb_release(b);
}

void *cham_gbm_window(void *native, uint32_t *format)
{
    return cham_core_present() && core.gbm_window_get ? core.gbm_window_get(native, format) : NULL;
}

AHardwareBuffer *cham_gbm_bo_ahb(void *native, uint32_t *format)
{
    return cham_core_present() && core.gbm_bo_ahb_acquire ? core.gbm_bo_ahb_acquire(native, format) : NULL;
}

const uint32_t *cham_formats(int *count)
{
    if (cham_core_present())
        return core.formats(count);
    *count = 0;
    return NULL;
}

struct cham_bo *cham_bo_create(uint32_t width, uint32_t height, uint32_t format, uint32_t usage)
{
    return cham_core_present() && core.bo_create ? core.bo_create(width, height, format, usage) : NULL;
}

int cham_bo_sharing(void)
{
    return cham_core_present() && core.bo_wrap && core.bo_unref && core.bo_handle_open && core.bo_handle_close;
}

struct cham_bo *cham_bo_wrap(AHardwareBuffer *ahb, const void *native_handle, uint32_t width, uint32_t height,
                             uint32_t stride, uint32_t format, void (*release)(AHardwareBuffer *))
{
    return cham_bo_sharing() ? core.bo_wrap(ahb, native_handle, width, height, stride, format, release) : NULL;
}

/* The rest only for buffers cham_bo_create() or cham_bo_wrap() made. */
void cham_bo_unref(struct cham_bo *bo)
{
    core.bo_unref(bo);
}

int cham_bo_export_fd(struct cham_bo *bo)
{
    return core.bo_export_fd(bo);
}

uint32_t cham_bo_handle_open(struct cham_bo *bo, int fd)
{
    return core.bo_handle_open(bo, fd);
}

void cham_bo_handle_close(int fd, uint32_t handle)
{
    core.bo_handle_close(fd, handle);
}

int cham_dmabuf_write_fence(int dmabuf, int fence)
{
    return cham_core_present() && core.dmabuf_write_fence ? core.dmabuf_write_fence(dmabuf, fence) : 0;
}

int cham_dmabuf_write_fence_why(int dmabuf, int fence, int *why)
{
    *why = 3;
    return cham_core_present() && core.dmabuf_write_fence_why ? core.dmabuf_write_fence_why(dmabuf, fence, why) : 0;
}

static int g_render_fd = -1;

static void open_render_node(void)
{
    g_render_fd = open(CHAM_RENDER_PATH, O_RDWR | O_CLOEXEC);
}

int cham_render_fd(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, open_render_node);
    return g_render_fd;
}
