/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Desktop test for the fake KMS device, using the *real* libdrm the way
 * KWin 6.7's DRM backend does. Run through shim/test/run-host-test.sh, which
 * builds chameleon-kernel and libchameleon.so with CHAM_HOST_TEST (memfd
 * instead of AHardwareBuffer), starts the one and LD_PRELOADs the other.
 *
 * A stub presenter thread plays the Chameleon app: it reports a
 * 1080x1800 @ 120 Hz surface and answers each PRESENT with RELEASE and a
 * FRAME_DONE 8.3 ms later.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#ifndef DRM_CLIENT_CAP_PLANE_COLOR_PIPELINE
#define DRM_CLIENT_CAP_PLANE_COLOR_PIPELINE 7
#endif

#include <linux/dma-buf.h>

#include "../../common/cham_io.h"

static int failures;
#define CHECK(cond, ...)                                           \
    do {                                                           \
        if (cond) {                                                \
            printf("  ok   " __VA_ARGS__);                         \
        } else {                                                   \
            printf("  FAIL " __VA_ARGS__);                         \
            printf("       (%s, errno %s)\n", #cond, strerror(errno)); \
            failures++;                                            \
        }                                                          \
        printf("\n");                                              \
    } while (0)

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- stub presenter ---- */

static const char *g_sock_path;
static int g_presents, g_buffers_added, g_copy_mode, g_accepts;
/* The first pixel of every frame the app got, in the order it got them. */
#define STUB_SEEN 16384
static uint32_t g_seen[STUB_SEEN];
static int g_seen_n;
static volatile int g_stop_presenter;
/* Set by the test: Android holds the frames it got (no FRAME_DONE until
 * cleared), the app is frozen (presents get no answer), the app's connection
 * drops, the app sends a CONFIG with these flags (-1: none). */
static volatile int g_hold_latch, g_frozen, g_drop, g_send_flags = -1;
static volatile int g_no_surface; /* ...that CONFIG is 0x0: the app's surface is gone */
static volatile int g_slow_copy_ms; /* the "blit" fence of a RELEASE signals this late (one frame) */
/* The test asks the app to send a PING (g_sync_asked); the service answers
 * with a PONG after the messages it sent before, so once the app has read
 * the PONG it has read and handled everything sent until then. */
static int g_sync_asked, g_sync_answered;
static volatile int g_no_latch; /* FRAME_DONE says -1: Android latched nothing (nothing changed) */
/* A display with its own vsync (VSYNC_PERIOD from g_vsync0): Android latches
 * a frame VSYNC_LATCH before a vsync, late by up to 3 ms (its load), shows it
 * on that vsync and sends its present fence (CHAM_PRESENTED). */
#define VSYNC_SLOWER 8400000ull /* the display's real rate: nearly 1% off the mode's 120.00 Hz */
#define VSYNC_FASTER 8265000ull
static volatile uint64_t g_vsync_period = VSYNC_SLOWER;
#define VSYNC_PERIOD g_vsync_period
static volatile int g_late_latch; /* a frame still makes a refresh whose latch is late */
#define VSYNC_LATCH 3000000ull
static volatile uint64_t g_vsync0;
/* The cursor plane as the app last heard it (CHAM_CURSOR), and how often. */
static volatile uint32_t g_cursor_id;
static volatile uint64_t g_cursor_a, g_cursor_b;
static volatile int g_cursor_msgs, g_unchanged_presents;
/* The primary plane's place as the app last heard it (CHAM_PLANE), how
 * often, and whether the last PRESENT came right after one. */
static volatile uint32_t g_plane_id;
static volatile uint64_t g_plane_a, g_plane_b;
static volatile int g_plane_msgs, g_present_placed;

/* A present fence: {socket, vsync time}; the stand-in reads the time once it
 * is there (a socket: the reader may have closed it, no SIGPIPE). */
static void *signal_vsync(void *arg)
{
    uint64_t *a = arg, t = a[1];
    int fd = (int)a[0];
    free(arg);
    struct timespec at = {(time_t)(t / 1000000000ull), (long)(t % 1000000000ull)};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL);
    send(fd, &t, sizeof t, MSG_NOSIGNAL);
    close(fd);
    return NULL;
}

static void sleep_until(uint64_t t)
{
    struct timespec at = {(time_t)(t / 1000000000ull), (long)(t % 1000000000ull)};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &at, NULL);
}

/* A frame copied now on the display of g_vsync0: latched before the next
 * vsync it can make, shown on it. */
static void stub_vsync_frame(int c, uint64_t frame, uint32_t id)
{
    static uint32_t rnd = 1;
    uint64_t v0 = g_vsync0, t = now_ns() + 500000; /* the copy */
    uint64_t k = (t + VSYNC_LATCH - v0 - (g_late_latch ? 2500000 : 0)) / VSYNC_PERIOD + 1;
    uint64_t vsync = v0 + k * VSYNC_PERIOD;
    rnd = rnd * 1103515245u + 12345u;
    uint64_t latch = vsync - VSYNC_LATCH + (rnd >> 8) % 3000000;
    if (latch < t)
        latch = t;
    sleep_until(latch);
    struct cham_msg rel = {CHAM_RELEASE, id, 0, 0};
    cham_send(c, &rel, -1);
    struct cham_msg done = {CHAM_FRAME_DONE, 0, frame, latch};
    cham_send(c, &done, -1);
    int fence[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fence) != 0)
        return;
    uint64_t *arg = malloc(2 * sizeof *arg);
    arg[0] = (uint64_t)fence[1];
    arg[1] = vsync;
    pthread_t th;
    pthread_create(&th, NULL, signal_vsync, arg);
    pthread_detach(th);
    struct cham_msg presented = {CHAM_PRESENTED, 0, frame, 0};
    cham_send(c, &presented, fence[0]);
    close(fence[0]);
}

static void *signal_later(void *arg) /* a GPU copy finishing: {eventfd, after ms} */
{
    int efd = ((int *)arg)[0], ms = ((int *)arg)[1];
    free(arg);
    usleep((useconds_t)ms * 1000);
    uint64_t one = 1;
    if (write(efd, &one, sizeof one) != sizeof one)
        perror("eventfd");
    close(efd);
    return NULL;
}
/* Like the app, the stub holds each buffer it was sent until BUFFER_REMOVE
 * or the connection ends: g_held of them now. */
#define STUB_SLOTS 64
static int g_held_fd[STUB_SLOTS];
static volatile int g_held;

static volatile uint32_t g_present_slot; /* the buffer of the last frame to show */

/* A pixel of a buffer the app holds (the test build's buffers are files of
 * `width` pixels a row); 0xdeadbeef if it holds none there. */
static uint32_t stub_pixel(uint32_t slot, uint32_t width, uint32_t x, uint32_t y)
{
    uint32_t v = 0xdeadbeef;
    if (slot < STUB_SLOTS && g_held_fd[slot] >= 0)
        pread(g_held_fd[slot], &v, sizeof v, ((off_t)y * width + x) * 4);
    return v;
}

static void stub_drop_all(void)
{
    for (int i = 0; i < STUB_SLOTS; i++) {
        if (g_held_fd[i] >= 0) {
            close(g_held_fd[i]);
            g_held_fd[i] = -1;
            g_held--;
        }
    }
}

static void stub_add(int c, uint32_t id)
{
    char packet[64];
    union {
        struct cmsghdr align;
        char buf[CMSG_SPACE(sizeof(int))];
    } control;
    struct iovec iov = {.iov_base = packet, .iov_len = sizeof packet};
    struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.buf,
                        .msg_controllen = sizeof control.buf};
    int fd = -1;
    if (recvmsg(c, &mh, MSG_CMSG_CLOEXEC) > 0) { /* the (fake) AHardwareBuffer */
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        if (cm && cm->cmsg_type == SCM_RIGHTS)
            memcpy(&fd, CMSG_DATA(cm), sizeof fd);
    }
    if (id >= STUB_SLOTS || fd < 0) {
        if (fd >= 0)
            close(fd);
        return;
    }
    if (g_held_fd[id] >= 0)
        close(g_held_fd[id]);
    else
        g_held++;
    g_held_fd[id] = fd;
}

static void *presenter_main(void *arg)
{
    (void)arg;
    int l = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strncpy(addr.sun_path, g_sock_path, sizeof addr.sun_path - 1);
    unlink(g_sock_path);
    bind(l, (struct sockaddr *)&addr, sizeof addr);
    listen(l, 1);
    int c = accept(l, NULL, NULL);
    g_accepts++;
    for (int i = 0; i < STUB_SLOTS; i++)
        g_held_fd[i] = -1;
    struct cham_msg cfg = {CHAM_CONFIG, CHAM_CONFIG_CURSOR | CHAM_CONFIG_PLANE, 1080ull | (1800ull << 32),
                           120000}; /* as the app */
    cham_send(c, &cfg, -1);
    int64_t displayed = -1;
    uint64_t held = 0; /* the newest frame Android holds, 0 for none */
    int placed = 0;    /* a CHAM_PLANE came for the next PRESENT */
    int sync_sent = 0; /* the newest PING sent on this connection */
    while (!g_stop_presenter) {
        if (g_send_flags >= 0) {
            struct cham_msg flags = cfg;
            flags.id = (uint32_t)g_send_flags;
            if (g_no_surface)
                flags.a = 0;
            cham_send(c, &flags, -1);
            g_send_flags = -1;
        }
        int ask = __atomic_load_n(&g_sync_asked, __ATOMIC_SEQ_CST);
        if (ask != sync_sent) {
            struct cham_msg ping = {CHAM_PING, 0, (uint64_t)ask, 0};
            cham_send(c, &ping, -1);
            sync_sent = ask;
        }
        if (held && !g_hold_latch) {
            struct cham_msg done = {CHAM_FRAME_DONE, 0, held, now_ns()};
            cham_send(c, &done, -1);
            held = 0;
        }
        if (g_drop) {
            stub_drop_all();
            close(c);
            c = accept(l, NULL, NULL);
            g_accepts++;
            cham_send(c, &cfg, -1);
            g_drop = 0;
            sync_sent = -1;
            continue;
        }
        struct pollfd p[2] = {{c, POLLIN, 0}, {l, POLLIN, 0}};
        if (poll(p, 2, 50) <= 0)
            continue;
        if (p[1].revents & POLLIN) {
            /* like the app: the newest producer wins, the old one is told */
            struct cham_msg bye = {CHAM_BYE, 0, CHAM_BYE_REPLACED, 0};
            cham_send(c, &bye, -1);
            stub_drop_all();
            close(c);
            c = accept(l, NULL, NULL);
            g_accepts++;
            sync_sent = -1;
            continue;
        }
        if (!(p[0].revents & POLLIN))
            continue;
        struct cham_msg m;
        int fd;
        if (cham_recv(c, &m, &fd) <= 0)
            break;
        if (fd >= 0)
            close(fd);
        if (m.type == CHAM_PONG) {
            __atomic_store_n(&g_sync_answered, (int)m.a, __ATOMIC_SEQ_CST);
        } else if (m.type == CHAM_HELLO) {
            g_copy_mode = (m.b & CHAM_HELLO_COPY) != 0;
        } else if (m.type == CHAM_BUFFER_ADD) {
            stub_add(c, m.id);
            g_buffers_added++;
        } else if (m.type == CHAM_BUFFER_REMOVE) {
            if (m.id < STUB_SLOTS && g_held_fd[m.id] >= 0) {
                close(g_held_fd[m.id]);
                g_held_fd[m.id] = -1;
                g_held--;
            }
        } else if (m.type == CHAM_CURSOR) {
            g_cursor_id = m.id;
            g_cursor_a = m.a;
            g_cursor_b = m.b;
            g_cursor_msgs++;
            if (m.id != CHAM_CURSOR_HIDE && (m.id & CHAM_CURSOR_NEW)) { /* copied: the app is done with it */
                struct cham_msg rel = {CHAM_RELEASE, m.id & ~CHAM_CURSOR_NEW, 0, 0};
                cham_send(c, &rel, -1);
            }
        } else if (m.type == CHAM_PLANE) {
            g_plane_id = m.id;
            g_plane_a = m.a;
            g_plane_b = m.b;
            g_plane_msgs++;
            placed = 1;
        } else if (m.type == CHAM_PRESENT && !g_frozen) {
            g_present_placed = placed;
            placed = 0;
            if (m.id != CHAM_PRESENT_UNCHANGED) {
                g_present_slot = m.id;
                int n = __atomic_load_n(&g_seen_n, __ATOMIC_SEQ_CST);
                if (n < STUB_SEEN && m.id < STUB_SLOTS && g_held_fd[m.id] >= 0 &&
                    pread(g_held_fd[m.id], &g_seen[n], sizeof g_seen[n], 0) == sizeof g_seen[n])
                    __atomic_store_n(&g_seen_n, n + 1, __ATOMIC_SEQ_CST);
            }
            g_presents++;
            g_unchanged_presents += m.id == CHAM_PRESENT_UNCHANGED;
            int slow_copy_ms = __atomic_exchange_n(&g_slow_copy_ms, 0, __ATOMIC_SEQ_CST);
            struct cham_msg queued = {CHAM_FRAME_QUEUED, 0, m.a, now_ns()};
            cham_send(c, &queued, -1); /* "copied": the flip may complete on the next tick */
            if (g_vsync0) {
                stub_vsync_frame(c, m.a, m.id);
                continue;
            }
            if (g_no_latch) { /* answered before that tick */
                struct cham_msg done = {CHAM_FRAME_DONE, 0, m.a, UINT64_MAX};
                cham_send(c, &done, -1);
            }
            usleep(8333);
            struct cham_msg rel = {CHAM_RELEASE, (uint32_t)m.id, 0, 0};
            int fence = -1;
            if (slow_copy_ms) { /* with the blit's fence, still running */
                fence = eventfd(0, EFD_CLOEXEC);
                int *arg = malloc(2 * sizeof *arg);
                arg[0] = dup(fence);
                arg[1] = slow_copy_ms;
                pthread_t t;
                pthread_create(&t, NULL, signal_later, arg);
                pthread_detach(t);
            }
            cham_send(c, &rel, fence); /* copy mode: released right after the "blit" */
            if (fence >= 0)
                close(fence);
            (void)displayed;
            displayed = m.id;
            if (g_hold_latch) {
                held = m.a;
                continue;
            }
            if (g_no_latch)
                continue; /* answered already */
            struct cham_msg done = {CHAM_FRAME_DONE, 0, m.a, now_ns()};
            cham_send(c, &done, -1);
        }
    }
    stub_drop_all();
    close(c);
    close(l);
    return NULL;
}

/* ---- helpers ---- */

static uint32_t prop_id(int fd, uint32_t obj, uint32_t type, const char *name, uint64_t *value)
{
    drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj, type);
    uint32_t id = 0;
    for (uint32_t i = 0; props && i < props->count_props; i++) {
        drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
        if (p && strcmp(p->name, name) == 0) {
            id = p->prop_id;
            if (value)
                *value = props->prop_values[i];
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

static volatile int g_stop_calls;

static void *calls_main(void *arg) /* a thread in card calls while another forks */
{
    int fd = (int)(intptr_t)arg;
    while (!g_stop_calls)
        drmModeFreeResources(drmModeGetResources(fd));
    return NULL;
}

static volatile int g_stop_probe;
static double g_probe_max_ms;

static void *probe_main(void *arg) /* card requests while a flip waits: how long each takes */
{
    int fd = (int)(intptr_t)arg;
    while (!g_stop_probe) {
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        drmModeFreeResources(drmModeGetResources(fd));
        clock_gettime(CLOCK_MONOTONIC, &b);
        double ms = (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
        if (ms > g_probe_max_ms)
            g_probe_max_ms = ms;
        usleep(2000);
    }
    return NULL;
}

static int g_flips;
static uint64_t g_last_flip_ns, g_max_gap_ns;
#define FLIP_TIMES 200
static uint64_t g_flip_times[FLIP_TIMES]; /* the first page-flip events' times, while g_record */
static int g_record, g_recorded;
static void on_flip(int fd, unsigned seq, unsigned sec, unsigned usec, unsigned crtc, void *data)
{
    (void)fd, (void)seq, (void)crtc, (void)data;
    uint64_t t = (uint64_t)sec * 1000000000ull + (uint64_t)usec * 1000ull;
    if (g_last_flip_ns && t - g_last_flip_ns > g_max_gap_ns)
        g_max_gap_ns = t - g_last_flip_ns;
    g_last_flip_ns = t;
    g_flips++;
    if (g_record && g_recorded < FLIP_TIMES)
        g_flip_times[g_recorded++] = t;
}

/* This process's fds of the file with inode `ino`. */
/* Fds of the file in every process: the test's and chameleon-kernel's,
 * which keeps a buffer while its dmabuf is held, as the kernel. */
static int fds_anywhere(dev_t dev, ino_t ino)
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

/* A commit as the ioctl takes it (libdrm drops an empty one and a property set twice). */
static int raw_commit(int fd, uint32_t flags, uint32_t obj, uint32_t nprops, const uint32_t *props, const uint64_t *values)
{
    struct drm_mode_atomic a = {.flags = flags,
                                .count_objs = obj ? 1 : 0,
                                .objs_ptr = (uintptr_t)&obj,
                                .count_props_ptr = (uintptr_t)&nprops,
                                .props_ptr = (uintptr_t)props,
                                .prop_values_ptr = (uintptr_t)values};
    return drmIoctl(fd, DRM_IOCTL_MODE_ATOMIC, &a);
}

static void flip_to(int fd, uint32_t plane_id, uint32_t p_fb, uint32_t fb)
{
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, plane_id, p_fb, fb);
    if (drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, NULL) != 0)
        printf("       (flip commit: %s)\n", strerror(errno));
    drmModeAtomicFree(req);
}

static double ms_since(uint64_t t)
{
    return (now_ns() - t) / 1e6;
}

/* Waits until the app has read every message the service sent so far (2 s
 * at most); 0 if it never says so. */
static int stub_sync(void)
{
    int n = __atomic_add_fetch(&g_sync_asked, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 2000; i++) {
        if (__atomic_load_n(&g_sync_answered, __ATOMIC_SEQ_CST) == n)
            return 1;
        usleep(1000);
    }
    return 0;
}

/* The app sends a CONFIG with these flags, and the service has taken it
 * (and everything it sent back has been read) once this returns 1. */
static int stub_config(int flags)
{
    g_send_flags = flags;
    for (int i = 0; i < 2000 && g_send_flags >= 0; i++)
        usleep(1000);
    return g_send_flags < 0 && stub_sync();
}

/* Where the app got a frame whose first pixel is v, from position `from` of
 * its list on (waiting up to 1 s for it: the app reads a frame when its
 * thread runs, which may be after the frame's flip completed); -1 if never. */
static int seen_at(uint32_t v, int from)
{
    for (int t = 0; t <= 1000; t++) {
        int n = __atomic_load_n(&g_seen_n, __ATOMIC_SEQ_CST);
        for (int i = from; i < n; i++)
            if (g_seen[i] == v)
                return i;
        if (t < 1000)
            usleep(1000);
    }
    return -1;
}

/* How often the app got a frame whose first pixel is v. */
static int seen_count(uint32_t v)
{
    int n = __atomic_load_n(&g_seen_n, __ATOMIC_SEQ_CST), c = 0;
    for (int i = 0; i < n; i++)
        c += g_seen[i] == v;
    return c;
}

/* Gives a framebuffer's buffer a first pixel of its own. */
static int mark(struct gbm_bo *bo, uint32_t v)
{
    return bo && gbm_bo_write(bo, &v, sizeof v) == 0;
}

static int wait_flip(int fd, int timeout_ms)
{
    int before = g_flips;
    struct pollfd p = {fd, POLLIN, 0};
    if (poll(&p, 1, timeout_ms) <= 0)
        return 0;
    drmEventContext ctx = {.version = 3, .page_flip_handler2 = on_flip};
    drmHandleEvent(fd, &ctx);
    return g_flips > before;
}

/* Run again by exec, with libchameleon.so preloaded as in every program of
 * a session: a card fd it inherited is still the card. */
static int exec_card(int fd)
{
    struct stat st;
    drmModeRes *r = drmModeGetResources(fd);
    return fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 226 && r && r->count_crtcs == 1 ? 0 : 1;
}

/* ...and an inherited render-node fd is still the render node (the service
 * tells which node a file is when it meets an unknown copy). */
static int exec_render(int fd)
{
    struct stat st;
    drmVersionPtr v = drmGetVersion(fd);
    int ok = fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == makedev(226, 128) && v;
    drmFreeVersion(v);
    errno = 0;
    return ok && drmModeGetResources(fd) == NULL && errno == EACCES ? 0 : 1;
}

static int count_sockets(void)
{
    int sockets = 0;
    char link[64], path[64];
    for (int fd = 0; fd < 256; fd++) {
        snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
        ssize_t n = readlink(path, link, sizeof link - 1);
        sockets += n > 0 && strncmp(link, "socket:", 7) == 0;
    }
    return sockets;
}

/* ...and a program using only ordinary pipes never talks to chameleon-kernel
 * (no socket appears). */
static int pipes_only(void)
{
    int before = count_sockets(); /* inherited ones */
    for (int i = 0; i < 50; i++) {
        int p[2];
        struct stat st;
        if (pipe(p) != 0 || fstat(p[0], &st) != 0 || fstat(p[1], &st) != 0 || !S_ISFIFO(st.st_mode))
            return 1;
        drmVersion *v = drmGetVersion(p[0]); /* a DRM ioctl on a pipe: ENOTTY, from the pipe */
        if (v)
            return 1;
    }
    return count_sockets() == before ? 0 : 1;
}

/* Runs this program again with `mode` (and `arg`) and returns its exit code. */
static int run_self(const char *mode, const char *arg)
{
    pid_t pid = fork();
    if (pid == 0) {
        execl("/proc/self/exe", "kms_test", mode, arg, (char *)NULL);
        _exit(127);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* 120 flips on the display of VSYNC_PERIOD, whose refreshes the mode takes
 * `every` of: whole refreshes of the mode apart, though Android's latch
 * times wander. */
static void vsync_flips(int fd, uint32_t plane_id, uint32_t p_fb, const uint32_t *fbs, unsigned every)
{
    const uint64_t period = VSYNC_PERIOD * every;
    g_recorded = 0;
    static uint64_t v0; /* one display: its vsync goes on between calls */
    if (!v0)
        v0 = now_ns();
    g_vsync0 = v0;
    int ok = 1;
    for (int i = 0; i < 160 && ok; i++) {
        g_record = i >= 40; /* the grid is known by then */
        flip_to(fd, plane_id, p_fb, fbs[i % 3]);
        ok = wait_flip(fd, 200);
    }
    g_record = 0;
    usleep(30000);
    g_vsync0 = 0;
    int whole = 0, phase_ok = 0;
    double worst = 0, worst_phase = 0;
    for (int i = 0; i < g_recorded; i++) {
        if (i) {
            uint64_t d = g_flip_times[i] - g_flip_times[i - 1];
            uint64_t n = (d + period / 2) / period;
            double off = ((double)d - (double)(n * period)) / 1e6;
            off = off < 0 ? -off : off;
            whole += n >= 1 && off < 0.25;
            if (off > worst)
                worst = off;
        }
        /* at the start of the stretch Android latches in */
        double ph = (double)((g_flip_times[i] + VSYNC_LATCH - v0) % VSYNC_PERIOD) / 1e6;
        if (ph > VSYNC_PERIOD / 2e6)
            ph -= VSYNC_PERIOD / 1e6;
        phase_ok += ph > -0.3 && ph < 0.8;
        if ((ph < 0 ? -ph : ph) > (worst_phase < 0 ? -worst_phase : worst_phase))
            worst_phase = ph;
    }
    CHECK(ok && g_recorded == 120, "120 flips while Android's latch times wander by 3 ms");
    CHECK(whole == g_recorded - 1, "...all whole refreshes apart (%d of %d; worst %.2f ms off)", whole,
          g_recorded - 1, worst);
    CHECK(phase_ok == g_recorded, "...at the point Android latches in (%d of %d; worst %.2f ms off)", phase_ok,
          g_recorded, worst_phase);
}

/* A compositor that draws again after a pause asks for the last vblank and
 * then flips (Weston): the flip's time is never before that vblank's. The
 * display is faster than its mode says, so in a pause the vblanks, counted
 * at the mode's rate, come later than its real ones. */
static void vblank_then_flip(int fd, uint32_t plane_id, uint32_t p_fb, const uint32_t *fbs)
{
    int ok = 1, flips = 0, back = 0;
    uint64_t told = 0, worst = 0;
    g_vsync_period = VSYNC_FASTER;
    g_vsync0 = now_ns();
    g_late_latch = 1;
    for (int i = 0; i < 40 && ok; i++) { /* the display's own rate gets known */
        flip_to(fd, plane_id, p_fb, fbs[i % 3]);
        ok = wait_flip(fd, 200);
    }
    for (int i = 0; i < 100 && ok; i++) {
        usleep(i % 3 ? 3000 + i * 131 % 9000 : 100000 + i * 777 % 9000);
        drmVBlank v = {.request = {.type = DRM_VBLANK_RELATIVE}};
        ok = drmWaitVBlank(fd, &v) == 0;
        uint64_t t = (uint64_t)v.reply.tval_sec * 1000000 + (uint64_t)v.reply.tval_usec;
        back += t < told;
        told = t;
        usleep(i * 53 % 1500);
        g_recorded = 0;
        g_record = 1;
        flip_to(fd, plane_id, p_fb, fbs[i % 3]);
        ok &= wait_flip(fd, 300);
        g_record = 0;
        t = g_flip_times[0] / 1000;
        flips += ok;
        if (t < told) {
            back++;
            worst = told - t > worst ? told - t : worst;
        }
        told = t;
    }
    usleep(30000);
    g_vsync0 = 0;
    g_late_latch = 0;
    g_vsync_period = VSYNC_SLOWER;
    CHECK(ok && flips == 100 && !back, "no time told is before the last one (%d flips, %d back, by %.2f ms at most)",
          flips, back, (double)worst / 1e3);
}

/* Exports a syncobj made signalled as a sync file: 0, or the errno. */
static void *first_fence(void *dev_path)
{
    int fd = open(dev_path, O_RDWR | O_CLOEXEC);
    struct drm_syncobj_create c = {.flags = DRM_SYNCOBJ_CREATE_SIGNALED};
    long ret = ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &c) == 0 ? 0 : errno;
    struct drm_syncobj_handle h = {.handle = c.handle, .fd = -1,
                                   .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE};
    if (!ret && ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &h) != 0)
        ret = errno;
    struct pollfd p = {.fd = h.fd, .events = POLLIN};
    if (!ret && poll(&p, 1, 0) != 1)
        ret = -1; /* not signalled */
    if (h.fd >= 0)
        close(h.fd);
    close(fd);
    return (void *)ret;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "exec-card") == 0)
        return exec_card(atoi(argv[2]));
    if (argc == 3 && strcmp(argv[1], "exec-render") == 0)
        return exec_render(atoi(argv[2]));
    if (argc >= 2 && strcmp(argv[1], "pipes") == 0)
        return pipes_only();
    const char *dev_path = getenv("CHAMELEON_DRM_PATH");
    g_sock_path = getenv("CHAMELEON_SOCKET");
    if (!dev_path || !g_sock_path) {
        fprintf(stderr, "run via run-host-test.sh\n");
        return 2;
    }
    pthread_t presenter;
    pthread_create(&presenter, NULL, presenter_main, NULL);

    printf("device\n");
    struct stat st;
    char num_r[16];
    CHECK(stat(dev_path, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 226, "stat: DRM char device");
    int fd = open(dev_path, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0, "open fake path");
    CHECK(fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 226, "fstat: DRM char device");
    CHECK(drmIsKMS(fd), "drmIsKMS");
    {
        /* Before anything was drawn: compositors ask while they start, two
         * programs at once here. Where the driver gives none: refused. */
        int none = getenv("CHAM_TEST_NO_FENCE") != NULL;
        pthread_t other;
        void *a, *b = (void *)-2;
        pthread_create(&other, NULL, first_fence, (void *)dev_path);
        a = first_fence((void *)dev_path);
        pthread_join(other, &b);
        long want = none ? ENOMEM : 0;
        CHECK((long)a == want && (long)b == want, "a signalled syncobj as a sync file, before any fence was seen: %s",
              none ? "ENOMEM without one from the driver" : "a signalled fence");
        CHECK((long)first_fence((void *)dev_path) == want, "...and again");
    }
    drmVersion *ver = drmGetVersion(fd);
    CHECK(ver && strcmp(ver->name, "chameleon") == 0, "drmGetVersion name '%s'", ver ? ver->name : "?");
    drmFreeVersion(ver);
    uint64_t cap = 0;
    CHECK(drmGetCap(fd, DRM_CAP_TIMESTAMP_MONOTONIC, &cap) == 0 && cap == 1, "monotonic timestamps");
    CHECK(drmGetCap(fd, DRM_CAP_ADDFB2_MODIFIERS, &cap) == 0 && cap == 0, "implicit modifiers only");
    CHECK(drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0, "atomic client cap");
    CHECK(drmSetClientCap(fd, DRM_CLIENT_CAP_PLANE_COLOR_PIPELINE, 1) != 0, "color pipeline refused");
    drm_magic_t magic;
    CHECK(drmGetMagic(fd, &magic) == 0 && drmAuthMagic(fd, magic) == 0, "magic / auth (RenderDevice::open)");
    CHECK(drmIsMaster(fd), "drmIsMaster");

    printf("objects\n");
    drmModePlaneRes *pres = drmModeGetPlaneResources(fd);
    CHECK(pres && pres->count_planes == 2, "two planes (the app shows a cursor plane)");
    uint32_t plane_id = pres ? pres->planes[0] : 0, cursor_id = pres && pres->count_planes > 1 ? pres->planes[1] : 0;
    drmModeFreePlaneResources(pres);
    drmModePlane *plane = drmModeGetPlane(fd, plane_id);
    CHECK(plane && plane->count_formats == 4 && plane->formats[0] == DRM_FORMAT_XRGB8888 &&
              plane->possible_crtcs == 1,
          "plane: XRGB8888 first of 4 formats, crtc mask 1");
    drmModeFreePlane(plane);
    uint64_t type = 99;
    uint32_t p_type = prop_id(fd, plane_id, DRM_MODE_OBJECT_PLANE, "type", &type);
    drmModePropertyRes *tp = drmModeGetProperty(fd, p_type);
    CHECK(tp && tp->count_enums == 3 && strcmp(tp->enums[type].name, "Primary") == 0, "plane type enum = Primary");
    drmModeFreeProperty(tp);

    drmModeRes *res = drmModeGetResources(fd);
    CHECK(res && res->count_crtcs == 1 && res->count_connectors == 1 && res->count_encoders == 1,
          "resources: 1 crtc / connector / encoder");
    if (!res || !res->count_crtcs || !res->count_connectors) {
        printf("\nFAILED: no card objects to test\n");
        return 1;
    }
    uint32_t crtc_id = res->crtcs[0], conn_id = res->connectors[0];
    drmModeConnector *conn = drmModeGetConnector(fd, conn_id);
    CHECK(conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes >= 1, "connector connected");
    if (!conn || !conn->count_modes) {
        printf("\nFAILED: no connector mode to test\n");
        return 1;
    }
    drmModeModeInfo mode = conn->modes[0];
    CHECK(mode.hdisplay == 1080 && mode.vdisplay == 1800 && mode.vrefresh == 120, "mode %s @ %u Hz (from the app)",
          mode.name, mode.vrefresh);
    double hz = mode.clock * 1000.0 / (mode.htotal * mode.vtotal);
    CHECK(hz > 119.9 && hz < 120.1, "mode timings give %.3f Hz", hz);
    CHECK(conn->mmWidth > 50 && conn->mmWidth < 100, "physical size %ux%u mm", conn->mmWidth, conn->mmHeight);
    CHECK(drmModeConnectorGetPossibleCrtcs(fd, conn) == 1, "possible crtcs via encoder");
    CHECK(drmModeGetConnectorTypeName(conn->connector_type) &&
              strcmp(drmModeGetConnectorTypeName(conn->connector_type), "DSI") == 0,
          "connector name DSI-%u", conn->connector_type_id);
    /* An EDID block a compositor can parse: header, checksum, name, timing. */
    uint32_t p_edid = prop_id(fd, conn_id, DRM_MODE_OBJECT_CONNECTOR, "EDID", NULL);
    drmModeObjectProperties *cprops = drmModeObjectGetProperties(fd, conn_id, DRM_MODE_OBJECT_CONNECTOR);
    uint64_t edid_id = 0;
    for (uint32_t i = 0; cprops && i < cprops->count_props; i++)
        if (cprops->props[i] == p_edid)
            edid_id = cprops->prop_values[i];
    drmModeFreeObjectProperties(cprops);
    drmModePropertyBlobRes *edid = edid_id ? drmModeGetPropertyBlob(fd, (uint32_t)edid_id) : NULL;
    const uint8_t *eb = edid ? edid->data : NULL;
    uint8_t sum = 0;
    for (int i = 0; eb && i < 128; i++)
        sum = (uint8_t)(sum + eb[i]);
    CHECK(edid && edid->length == 128 && eb[0] == 0 && eb[1] == 0xff && eb[7] == 0 && sum == 0,
          "EDID: a valid 128-byte block");
    CHECK(eb && eb[75] == 0xfc && memcmp(eb + 77, "Chameleon\n", 10) == 0, "EDID: named Chameleon");
    CHECK(eb && (eb[56] | (eb[58] >> 4) << 8) == mode.hdisplay && (eb[59] | (eb[61] >> 4) << 8) == mode.vdisplay &&
              (uint32_t)(eb[54] | eb[55] << 8) == mode.clock / 10,
          "EDID: the mode is its preferred timing");
    drmModeFreePropertyBlob(edid);
    drmModeFreeConnector(conn);
    drmModeCrtc *crtc = drmModeGetCrtc(fd, crtc_id);
    CHECK(crtc && !crtc->mode_valid, "crtc initially off");
    drmModeFreeCrtc(crtc);
    drmModeFreeResources(res);

    uint32_t p_fb = prop_id(fd, plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL);
    uint32_t p_pcrtc = prop_id(fd, plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL);
    uint32_t p_fence = prop_id(fd, plane_id, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD", NULL);
    uint32_t p_src[4], p_dst[4];
    const char *src_names[] = {"SRC_X", "SRC_Y", "SRC_W", "SRC_H"}, *dst_names[] = {"CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"};
    for (int i = 0; i < 4; i++) {
        p_src[i] = prop_id(fd, plane_id, DRM_MODE_OBJECT_PLANE, src_names[i], NULL);
        p_dst[i] = prop_id(fd, plane_id, DRM_MODE_OBJECT_PLANE, dst_names[i], NULL);
    }
    uint32_t p_active = prop_id(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL);
    uint32_t p_mode = prop_id(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID", NULL);
    uint32_t p_conn_crtc = prop_id(fd, conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", NULL);
    CHECK(p_fb && p_pcrtc && p_fence && p_src[3] && p_dst[3] && p_active && p_mode && p_conn_crtc,
          "all properties KWin needs exist");

    printf("buffers\n");
    struct gbm_device *gbm = gbm_create_device(fd);
    struct gbm_bo *bos[3];
    uint32_t fbs[3];
    for (int i = 0; i < 3; i++) {
        bos[i] = gbm_bo_create(gbm, 1080, 1800, DRM_FORMAT_XBGR8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
        int dmabuf = gbm_bo_get_fd(bos[i]);
        uint32_t handle = 0;
        int ok = drmPrimeFDToHandle(fd, dmabuf, &handle) == 0 && handle == gbm_bo_get_handle(bos[i]).u32;
        close(dmabuf);
        uint32_t handles[4] = {handle}, pitches[4] = {gbm_bo_get_stride(bos[i])}, offsets[4] = {0};
        ok = ok && drmModeAddFB2(fd, 1080, 1800, DRM_FORMAT_XBGR8888, handles, pitches, offsets, &fbs[i], 0) == 0;
        drmCloseBufferHandle(fd, handle);
        CHECK(ok, "bo %d: gbm -> dmabuf -> prime handle -> fb %u", i, fbs[i]);
    }
    {
        uint32_t handles[4] = {gbm_bo_get_handle(bos[0]).u32}, pitches[4] = {gbm_bo_get_stride(bos[0])},
                 offsets[4] = {0}, fb = 0;
        CHECK(drmModeAddFB2(fd, 1080, 1800, DRM_FORMAT_RGB565, handles, pitches, offsets, &fb, 0) != 0 &&
                  errno == EINVAL,
              "a framebuffer in a format no plane shows is refused (EINVAL)");
        pitches[0] = 1000;
        CHECK(drmModeAddFB2(fd, 1080, 1800, DRM_FORMAT_XBGR8888, handles, pitches, offsets, &fb, 0) != 0 &&
                  errno == EINVAL,
              "a framebuffer whose rows are shorter than its width is refused (EINVAL)");
        struct gbm_bo *xrgb = gbm_bo_create(gbm, 640, 480, DRM_FORMAT_XRGB8888, GBM_BO_USE_SCANOUT);
        handles[0] = xrgb ? gbm_bo_get_handle(xrgb).u32 : 0;
        pitches[0] = xrgb ? gbm_bo_get_stride(xrgb) : 0;
        CHECK(xrgb && drmModeAddFB2(fd, 640, 480, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &fb, 0) == 0 &&
                  drmModeRmFB(fd, fb) == 0,
              "an XRGB8888 framebuffer is accepted");
        CHECK(xrgb && drmModeAddFB2(fd, 640, 500, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &fb, 0) != 0 &&
                  errno == EINVAL,
              "a framebuffer bigger than its buffer is refused (EINVAL)");
        if (xrgb)
            gbm_bo_destroy(xrgb);
    }
    /* The deep formats (10 bits a channel, 16-bit floats): buffers for the
     * GPU where the phone's allocator makes them, never framebuffers. */
    if (getenv("FAKE_AHB_NO_DEEP")) {
        CHECK(!gbm_device_is_format_supported(gbm, DRM_FORMAT_ABGR16161616F, GBM_BO_USE_RENDERING) &&
                  !gbm_device_is_format_supported(gbm, DRM_FORMAT_ABGR2101010, GBM_BO_USE_RENDERING) &&
                  !gbm_bo_create(gbm, 64, 64, DRM_FORMAT_ABGR16161616F, GBM_BO_USE_RENDERING) &&
                  gbm_device_is_format_supported(gbm, DRM_FORMAT_ABGR8888, GBM_BO_USE_RENDERING),
              "an allocator without the deep formats: gbm has none of them");
    } else {
        struct gbm_bo *f16 = gbm_bo_create(gbm, 640, 480, DRM_FORMAT_ABGR16161616F,
                                           GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
        struct gbm_bo *b30 = gbm_bo_create(gbm, 640, 480, DRM_FORMAT_ABGR2101010, GBM_BO_USE_RENDERING);
        CHECK(gbm_device_is_format_supported(gbm, DRM_FORMAT_ABGR16161616F, GBM_BO_USE_RENDERING) && f16 &&
                  gbm_bo_get_format(f16) == DRM_FORMAT_ABGR16161616F && gbm_bo_get_bpp(f16) == 64 &&
                  gbm_bo_get_stride(f16) >= 640 * 8,
              "a 16-bit float buffer: 8 bytes a pixel (stride %u)", f16 ? gbm_bo_get_stride(f16) : 0);
        CHECK(gbm_device_is_format_supported(gbm, DRM_FORMAT_ABGR2101010, GBM_BO_USE_RENDERING) && b30 &&
                  gbm_bo_get_format(b30) == DRM_FORMAT_ABGR2101010 && gbm_bo_get_bpp(b30) == 32 &&
                  gbm_bo_get_stride(b30) >= 640 * 4,
              "a 10-bit buffer: 4 bytes a pixel");
        CHECK(!gbm_device_is_format_supported(gbm, DRM_FORMAT_XBGR16161616F, GBM_BO_USE_RENDERING),
              "a format the allocator has no buffers for stays unsupported");
        if (f16) {
            uint32_t stride = 0, handle = 0, fb = 0;
            void *data = NULL;
            uint64_t *m = gbm_bo_map(f16, 639, 479, 1, 1, GBM_BO_TRANSFER_WRITE, &stride, &data);
            if (m) {
                *m = 0x3c003c003c003c00ull; /* the last pixel: past the buffer's end if rows held 4 bytes a pixel */
                gbm_bo_unmap(f16, data);
            }
            uint64_t *r = gbm_bo_map(f16, 0, 0, 640, 480, GBM_BO_TRANSFER_READ, &stride, &data);
            CHECK(m && r && stride == gbm_bo_get_stride(f16) &&
                      *(uint64_t *)(void *)((char *)r + 479 * (size_t)stride + 639 * 8) == 0x3c003c003c003c00ull,
                  "its last pixel is written and read back through gbm_bo_map");
            if (r)
                gbm_bo_unmap(f16, data);
            int dmabuf = gbm_bo_get_fd(f16);
            int imported = drmPrimeFDToHandle(fd, dmabuf, &handle) == 0 && handle == gbm_bo_get_handle(f16).u32;
            close(dmabuf);
            uint32_t handles[4] = {handle}, pitches[4] = {gbm_bo_get_stride(f16)}, offsets[4] = {0};
            CHECK(imported && drmModeAddFB2(fd, 640, 480, DRM_FORMAT_ABGR16161616F, handles, pitches, offsets, &fb,
                                            0) != 0 && errno == EINVAL,
                  "the card knows it by its dmabuf, and no plane shows it (EINVAL)");
            if (imported)
                drmCloseBufferHandle(fd, handle);
            gbm_bo_destroy(f16);
        }
        if (b30)
            gbm_bo_destroy(b30);
    }
    int foreign = memfd_create("not-ours", 0);
    uint32_t h;
    CHECK(drmPrimeFDToHandle(fd, foreign, &h) != 0, "foreign dmabuf rejected (no direct scanout)");
    close(foreign);
    /* As in the kernel, a dmabuf keeps its buffer after gbm_bo_destroy
     * (KWin 6.8 keeps only the fd), until nothing holds it any more. */
    {
        struct gbm_bo *bo = gbm_bo_create(gbm, 256, 256, DRM_FORMAT_XBGR8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
        uint32_t stride = bo ? gbm_bo_get_stride(bo) : 0, kept = 0;
        int dmabuf = bo ? gbm_bo_get_fd(bo) : -1;
        struct stat st = {0};
        fstat(dmabuf, &st);
        if (bo)
            gbm_bo_destroy(bo);
        uint32_t handles[4] = {0}, pitches[4] = {stride}, offsets[4] = {0}, fb = 0;
        int ok = drmPrimeFDToHandle(fd, dmabuf, &handles[0]) == 0 && handles[0];
        ok = ok && drmModeAddFB2(fd, 256, 256, DRM_FORMAT_XBGR8888, handles, pitches, offsets, &fb, 0) == 0 &&
             drmModeRmFB(fd, fb) == 0;
        CHECK(ok, "after gbm_bo_destroy, its dmabuf still gives a handle and a framebuffer");
        uint32_t again = 0;
        CHECK(drmPrimeFDToHandle(fd, dmabuf, &again) == 0 && again == handles[0], "...the same handle again (%u, %u)",
              handles[0], again);
        int exported = -1;
        struct stat est = {0};
        CHECK(drmPrimeHandleToFD(fd, handles[0], DRM_CLOEXEC, &exported) == 0 && fstat(exported, &est) == 0 &&
                  est.st_ino == st.st_ino,
              "...exported again through the card, the same dmabuf");
        if (exported >= 0)
            close(exported);
        drmCloseBufferHandle(fd, handles[0]);
        kept = (uint32_t)fds_anywhere(st.st_dev, st.st_ino);
        close(dmabuf);
        struct gbm_bo *next = gbm_bo_create(gbm, 64, 64, DRM_FORMAT_XBGR8888, GBM_BO_USE_RENDERING); /* frees the rest */
        if (next)
            gbm_bo_destroy(next);
        CHECK(kept > 1 && fds_anywhere(st.st_dev, st.st_ino) == 0,
              "freed everywhere once its last fd is closed (%u fds while held, %d after)", kept,
              fds_anywhere(st.st_dev, st.st_ino));
    }

    printf("modeset\n");
    uint32_t blob = 0;
    CHECK(drmModeCreatePropertyBlob(fd, &mode, sizeof mode, &blob) == 0, "mode blob %u", blob);
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, conn_id, p_conn_crtc, crtc_id);
    drmModeAtomicAddProperty(req, crtc_id, p_active, 1);
    drmModeAtomicAddProperty(req, crtc_id, p_mode, blob);
    drmModeAtomicAddProperty(req, plane_id, p_fb, fbs[0]);
    drmModeAtomicAddProperty(req, plane_id, p_pcrtc, crtc_id);
    uint64_t src[4] = {0, 0, 1080ull << 16, 1800ull << 16}, dst[4] = {0, 0, 1080, 1800};
    for (int i = 0; i < 4; i++) {
        drmModeAtomicAddProperty(req, plane_id, p_src[i], src[i]);
        drmModeAtomicAddProperty(req, plane_id, p_dst[i], dst[i]);
    }
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_NONBLOCK, NULL) != 0,
          "modeset without ALLOW_MODESET refused");
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0,
          "test modeset");
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0, "blocking modeset commit");
    drmModeAtomicFree(req);
    crtc = drmModeGetCrtc(fd, crtc_id);
    CHECK(crtc && crtc->mode_valid && crtc->mode.hdisplay == 1080, "crtc on with our mode");
    drmModeFreeCrtc(crtc);

    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, plane_id, p_dst[0], 100);
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY, NULL) == 0,
          "smaller plane (KWin's cursor alone on an empty screen) accepted");
    drmModeAtomicFree(req);

    /* KWin's custom modes (the screen following a rotated window). */
    drmModeModeInfo rotated = mode;
    rotated.hdisplay = 1800;
    rotated.vdisplay = 1080;
    uint32_t rotated_blob = 0;
    drmModeCreatePropertyBlob(fd, &rotated, sizeof rotated, &rotated_blob);
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, crtc_id, p_mode, rotated_blob);
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0,
          "other mode with the old plane size accepted (clipped / not shown)");
    drmModeAtomicAddProperty(req, plane_id, p_dst[2], 1800);
    drmModeAtomicAddProperty(req, plane_id, p_dst[3], 1080);
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0,
          "any other mode size accepted (1800x1080)");
    drmModeAtomicFree(req);
    /* Right after a mode change KWin may still commit the old frame size. */
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, plane_id, p_dst[2], 1800);
    drmModeAtomicAddProperty(req, plane_id, p_dst[3], 1800);
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY, NULL) == 0,
          "plane bigger than the mode accepted (clipped, as real drivers do)");
    drmModeAtomicFree(req);
    drmModeDestroyPropertyBlob(fd, rotated_blob);

    /* A mode blob the CRTC uses outlives its destruction, as in the kernel:
     * after a hotplug KWin destroys the old mode's blob, then still commits
     * a frame on it before its modeset. */
    uint32_t used_blob = 0;
    drmModeCreatePropertyBlob(fd, &mode, sizeof mode, &used_blob);
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, crtc_id, p_mode, used_blob);
    int used = drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0;
    drmModeAtomicFree(req);
    used = used && drmModeDestroyPropertyBlob(fd, used_blob) == 0;
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, plane_id, p_dst[0], 0);
    CHECK(used && drmModeAtomicCommit(fd, req, 0, NULL) == 0,
          "the CRTC's mode blob, destroyed, still holds the mode for the next commit");
    drmModeAtomicFree(req);
    crtc = drmModeGetCrtc(fd, crtc_id);
    CHECK(crtc && crtc->mode_valid && crtc->mode.hdisplay == mode.hdisplay, "...and GETCRTC still shows it");
    drmModeFreeCrtc(crtc);
    CHECK(drmModeDestroyPropertyBlob(fd, used_blob) != 0, "destroying it twice fails");
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, crtc_id, p_mode, blob);
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0, "back to the first mode blob");
    drmModeAtomicFree(req);
    int fence_pipe[2];
    if (pipe(fence_pipe) != 0)
        return 1;
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, plane_id, p_fb, fbs[0]);
    drmModeAtomicAddProperty(req, plane_id, p_fence, (uint64_t)fence_pipe[0]);
    CHECK(drmModeAtomicCommit(fd, req, 0, NULL) == 0, "a commit with an IN_FENCE_FD (sent along with it)");
    drmModeAtomicFree(req);
    CHECK(fcntl(fence_pipe[0], F_GETFD) >= 0, "...which stays the caller's");
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, plane_id, p_fb, fbs[0]);
    drmModeAtomicAddProperty(req, plane_id, p_fence, 9999);
    CHECK(drmModeAtomicCommit(fd, req, 0, NULL) != 0 && errno == EINVAL, "IN_FENCE_FD that isn't an open file: EINVAL");
    drmModeAtomicFree(req);
    close(fence_pipe[0]);
    close(fence_pipe[1]);

    printf("page flips (presenter at 120 Hz)\n");
    int ok = 1, busy_checked = 0;
    uint64_t t0 = now_ns();
    for (int i = 1; i <= 60; i++) {
        req = drmModeAtomicAlloc();
        drmModeAtomicAddProperty(req, plane_id, p_fb, fbs[i % 3]);
        drmModeAtomicAddProperty(req, plane_id, p_fence, (uint64_t)-1);
        if (drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, NULL) != 0)
            ok = 0;
        if (!busy_checked && i == 3) { /* the first flip after a modeset may complete at once */
            busy_checked = 1;
            CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, NULL) != 0 &&
                      errno == EBUSY,
                  "second flip while one is pending -> EBUSY");
        }
        drmModeAtomicFree(req);
        if (!wait_flip(fd, 500))
            ok = 0;
    }
    double secs = (now_ns() - t0) / 1e9;
    CHECK(ok && g_flips == 60, "60 flips completed via FRAME_DONE (%.1f fps)", 60 / secs);
    CHECK(g_presents >= 61 && g_buffers_added == 3, "presenter saw %d presents of %d buffers", g_presents,
          g_buffers_added);
    CHECK(g_copy_mode, "shim asked for copy mode");

    /* A flip completes once Android latched the frames it must have by then:
     * the one before (one frame may wait in Android), or with back pressure
     * the one before that (two may), else the watchdog completes it. */
    printf("frames waiting in Android\n");
    usleep(50000); /* the last flip completed when its frame was copied; Android shows it now */
    g_hold_latch = 1;
    flip_to(fd, plane_id, p_fb, fbs[0]);
    CHECK(wait_flip(fd, 100), "a frame copied, not shown yet: its flip completes");
    flip_to(fd, plane_id, p_fb, fbs[1]);
    uint64_t t = now_ns();
    int early = wait_flip(fd, 120), late = !early && wait_flip(fd, 500);
    double ms = ms_since(t);
    CHECK(!early, "the next one waits for Android to show the first");
    CHECK(late && ms > 200 && ms < 400, "...until the watchdog completes it (%.0f ms)", ms);
    g_hold_latch = 0;
    usleep(150000);
    stub_config(CHAM_CONFIG_BACK_PRESSURE | CHAM_CONFIG_CURSOR | CHAM_CONFIG_PLANE);
    flip_to(fd, plane_id, p_fb, fbs[2]);
    wait_flip(fd, 100);
    usleep(50000);
    g_hold_latch = 1;
    flip_to(fd, plane_id, p_fb, fbs[2]);
    int first = wait_flip(fd, 100);
    flip_to(fd, plane_id, p_fb, fbs[0]);
    CHECK(first && wait_flip(fd, 60), "with back pressure, a second frame may wait in Android");
    flip_to(fd, plane_id, p_fb, fbs[1]);
    t = now_ns();
    early = wait_flip(fd, 120);
    late = !early && wait_flip(fd, 500);
    CHECK(!early && late, "...a third waits (%.0f ms)", ms_since(t));
    g_hold_latch = 0;
    usleep(150000);
    stub_config(CHAM_CONFIG_CURSOR | CHAM_CONFIG_PLANE);

    /* A flip needs the frame before it copied, not its own: the first one
     * after the app froze still completes, the next waits for the watchdog. */
    printf("app frozen\n");
    g_frozen = 1;
    flip_to(fd, plane_id, p_fb, fbs[2]);
    first = wait_flip(fd, 100);
    flip_to(fd, plane_id, p_fb, fbs[1]);
    t = now_ns();
    ok = wait_flip(fd, 500);
    ms = ms_since(t);
    CHECK(first && ok && ms > 200 && ms < 400, "the watchdog completes the next flip (%.0f ms)", ms);
    g_frozen = 0;
    flip_to(fd, plane_id, p_fb, fbs[0]);
    CHECK(wait_flip(fd, 100), "the app answers again: flips complete at once");

    /* The flip waits for the copy's fence, as a display engine completes a
     * flip only when scanout is done with the old buffer; the compositor's
     * other requests don't wait with it. */
    printf("a slow copy\n");
    pthread_t probe;
    g_probe_max_ms = 0;
    g_stop_probe = 0;
    pthread_create(&probe, NULL, probe_main, (void *)(intptr_t)fd);
    g_slow_copy_ms = 80; /* taken by the app with the next frame */
    t = now_ns();
    flip_to(fd, plane_id, p_fb, fbs[2]); /* its copy is still running when the app releases it */
    ok = wait_flip(fd, 300);
    if (ok && ms_since(t) < 70) { /* completed before the release came: the next flip waits */
        flip_to(fd, plane_id, p_fb, fbs[0]);
        ok = wait_flip(fd, 300);
    }
    ms = ms_since(t);
    g_stop_probe = 1;
    pthread_join(probe, NULL);
    CHECK(ok && ms > 75, "a flip after the release completes once that copy is done (%.0f ms)", ms);
    CHECK(g_probe_max_ms < 20, "other card requests meanwhile don't wait for it (longest %.1f ms)", g_probe_max_ms);
    flip_to(fd, plane_id, p_fb, fbs[1]);
    CHECK(wait_flip(fd, 100), "copies done at once again: flips complete at once");

    /* A commit that changes nothing Android shows (e.g. the cursor plane set
     * to where it already is) latches nothing; Android's latch time is -1. */
    printf("nothing latched\n");
    g_no_latch = 1;
    flip_to(fd, plane_id, p_fb, fbs[2]);
    ok = wait_flip(fd, 100);
    g_no_latch = 0;
    CHECK(ok, "a flip whose frame latched nothing (latch time -1) completes at once");
    flip_to(fd, plane_id, p_fb, fbs[0]);
    CHECK(wait_flip(fd, 100), "...and the next one too");

    /* Page-flip events come on the display's vsync, whole refreshes apart,
     * though Android's latch times wander. */
    printf("flips on the display's vsync\n");
    vsync_flips(fd, plane_id, p_fb, fbs, 1);

    /* A 60 Hz mode while the panel runs at 120 Hz, as a compositor picks one
     * from the list: each of its frames is two of the panel's refreshes. */
    printf("a 60 Hz mode on the 120 Hz panel\n");
    drmModeModeInfo half = mode;
    half.clock = mode.clock / 2;
    half.vrefresh = 60;
    uint32_t half_blob = 0;
    drmModeCreatePropertyBlob(fd, &half, sizeof half, &half_blob);
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, crtc_id, p_mode, half_blob);
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0, "the mode is set");
    drmModeAtomicFree(req);
    vsync_flips(fd, plane_id, p_fb, fbs, 2);
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, crtc_id, p_mode, blob);
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0, "back to 120 Hz");
    drmModeAtomicFree(req);
    printf("a vblank asked for, then a flip\n");
    vblank_then_flip(fd, plane_id, p_fb, fbs);

    printf("app reconnects\n");
    int added = g_buffers_added, accepts = g_accepts;
    g_drop = 1;
    for (int i = 0; i < 30 && g_accepts == accepts; i++)
        usleep(100000);
    CHECK(g_accepts == accepts + 1, "the shim reconnects after the app's connection dropped");
    usleep(100000);
    ok = 1;
    t = now_ns();
    for (int i = 1; i <= 10; i++) {
        flip_to(fd, plane_id, p_fb, fbs[i % 3]);
        if (!wait_flip(fd, 100))
            ok = 0;
    }
    CHECK(ok, "10 flips completed by the app again (%.0f ms)", ms_since(t));
    CHECK(g_buffers_added == added + 3, "its 3 buffers sent again (%d)", g_buffers_added - added);

    /* Each mode change gives KWin a new set of buffers and it drops the old
     * one. The app must drop them too once nothing shows them any more (no
     * framebuffer, not on the plane), like a display engine, or its table
     * fills up and the screen freezes. */
    printf("buffer sets replaced (mode changes)\n");
    struct stat last = {0};
    ok = 1;
    for (int round = 0; round < 30; round++) {
        struct gbm_bo *set[3];
        uint32_t set_fbs[3];
        for (int i = 0; i < 3; i++) {
            set[i] = gbm_bo_create(gbm, 1080, 1800, DRM_FORMAT_XBGR8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
            int dmabuf = set[i] ? gbm_bo_get_fd(set[i]) : -1;
            uint32_t handle = 0;
            if (dmabuf < 0 || drmPrimeFDToHandle(fd, dmabuf, &handle) != 0)
                ok = 0;
            if (round == 29 && i == 2)
                fstat(dmabuf, &last);
            close(dmabuf);
            uint32_t handles[4] = {handle}, pitches[4] = {set[i] ? gbm_bo_get_stride(set[i]) : 0}, offsets[4] = {0};
            if (drmModeAddFB2(fd, 1080, 1800, DRM_FORMAT_XBGR8888, handles, pitches, offsets, &set_fbs[i], 0) != 0)
                ok = 0;
            drmCloseBufferHandle(fd, handle);
        }
        for (int i = 0; i < 3; i++) {
            flip_to(fd, plane_id, p_fb, set_fbs[i]);
            if (!wait_flip(fd, 100))
                ok = 0;
        }
        flip_to(fd, plane_id, p_fb, fbs[0]);
        if (!wait_flip(fd, 100))
            ok = 0;
        for (int i = 0; i < 3; i++) {
            drmModeRmFB(fd, set_fbs[i]);
            gbm_bo_destroy(set[i]);
        }
    }
    usleep(100000);
    CHECK(ok, "30 sets of 3 buffers shown and dropped");
    CHECK(g_held <= 4, "the app holds only what can still be shown (%d buffers)", g_held);
    {
        struct gbm_bo *next = gbm_bo_create(gbm, 64, 64, DRM_FORMAT_XBGR8888, GBM_BO_USE_RENDERING); /* frees the rest */
        if (next)
            gbm_bo_destroy(next);
    }
    CHECK(last.st_ino && fds_anywhere(last.st_dev, last.st_ino) == 0, "a dropped buffer is freed everywhere (%d fds)",
          fds_anywhere(last.st_dev, last.st_ino));

    /* A cursor plane as vkms has one (shim/test/refvm.sh): the app shows it
     * over the frame, and a commit of the cursor alone leaves the frame as
     * it is. */
    printf("cursor plane\n");
    {
        uint64_t ctype = 0, cap_w = 0, cap_h = 0;
        prop_id(fd, cursor_id, DRM_MODE_OBJECT_PLANE, "type", &ctype);
        drmModePlane *cpl = drmModeGetPlane(fd, cursor_id);
        int argb = 0;
        for (uint32_t i = 0; cpl && i < cpl->count_formats; i++)
            argb |= cpl->formats[i] == DRM_FORMAT_ARGB8888;
        CHECK(ctype == 2 && cpl && cpl->possible_crtcs == 1 && argb, "the second is a Cursor plane, ARGB8888, crtc mask 1");
        drmModeFreePlane(cpl);
        CHECK(drmGetCap(fd, DRM_CAP_CURSOR_WIDTH, &cap_w) == 0 && drmGetCap(fd, DRM_CAP_CURSOR_HEIGHT, &cap_h) == 0 &&
                  cap_w == 512 && cap_h == 512,
              "cursor size 512x512, as vkms");
        const char *names[] = {"FB_ID", "CRTC_ID", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H", "SRC_X", "SRC_Y", "SRC_W", "SRC_H"};
        uint32_t cp[10];
        for (int i = 0; i < 10; i++)
            cp[i] = prop_id(fd, cursor_id, DRM_MODE_OBJECT_PLANE, names[i], NULL);
        struct gbm_bo *cbo = gbm_bo_create(gbm, 64, 64, DRM_FORMAT_ARGB8888, GBM_BO_USE_CURSOR | GBM_BO_USE_RENDERING);
        int dmabuf = cbo ? gbm_bo_get_fd(cbo) : -1;
        uint32_t ch = 0, cfb = 0;
        drmPrimeFDToHandle(fd, dmabuf, &ch);
        close(dmabuf);
        uint32_t handles[4] = {ch}, pitches[4] = {cbo ? gbm_bo_get_stride(cbo) : 0}, offsets[4] = {0};
        CHECK(drmModeAddFB2(fd, 64, 64, DRM_FORMAT_ARGB8888, handles, pitches, offsets, &cfb, 0) == 0, "a 64x64 ARGB cursor");
        drmCloseBufferHandle(fd, ch);
#define CURSOR(req, fb, x, y, w, h, sw, sh)                                                              \
    do {                                                                                                 \
        uint64_t v[10] = {(fb), (fb) ? crtc_id : 0, (uint64_t)(int64_t)(x), (uint64_t)(int64_t)(y), (w), (h), \
                          0, 0, (uint64_t)(sw) << 16, (uint64_t)(sh) << 16};                          \
        for (int i_ = 0; i_ < 10; i_++)                                                                  \
            drmModeAtomicAddProperty((req), cursor_id, cp[i_], v[i_]);                                  \
    } while (0)
        const uint32_t flip = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, test = DRM_MODE_ATOMIC_TEST_ONLY;
        stub_sync();
        int msgs = g_cursor_msgs, unchanged = g_unchanged_presents;
        req = drmModeAtomicAlloc();
        drmModeAtomicAddProperty(req, plane_id, p_fb, fbs[1]);
        CURSOR(req, cfb, 100, 120, 64, 64, 64, 64);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && g_cursor_msgs == msgs + 1 && (g_cursor_id & CHAM_CURSOR_NEW) && CHAM_INPUT_DX(g_cursor_a) == 100 &&
                  CHAM_INPUT_DY(g_cursor_a) == 120 && CHAM_CURSOR_RECT_W(g_cursor_b) == 64 &&
                  CHAM_CURSOR_RECT_H(g_cursor_b) == 64 && g_unchanged_presents == unchanged,
              "with a frame: the app gets the new cursor image at 100,120, then the frame");
        msgs = g_cursor_msgs;
        req = drmModeAtomicAlloc();
        CURSOR(req, cfb, -20, 300, 64, 64, 64, 64);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && g_cursor_msgs == msgs + 1 && !(g_cursor_id & CHAM_CURSOR_NEW) && CHAM_INPUT_DX(g_cursor_a) == -20 &&
                  CHAM_INPUT_DY(g_cursor_a) == 300 && g_unchanged_presents == unchanged + 1,
              "the cursor alone moved (partly off the screen): no new image, the frame stays, the flip completes");
        msgs = g_cursor_msgs;
        req = drmModeAtomicAlloc();
        drmModeAtomicAddProperty(req, cursor_id, cp[2], (uint64_t)-20);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0;
        errno = 0;
        int busy = drmModeAtomicCommit(fd, req, flip, NULL) != 0 && errno == EBUSY;
        ok = ok && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && busy && g_cursor_msgs == msgs && g_unchanged_presents == unchanged + 2,
              "a commit that changes nothing: no message, flip completes; another while it's pending: EBUSY");
        req = drmModeAtomicAlloc();
        CURSOR(req, cfb, 1060, 1790, 64, 64, 64, 64);
        CHECK(drmModeAtomicCommit(fd, req, test, NULL) == 0, "past the screen's corner: ok");
        drmModeAtomicFree(req);
        req = drmModeAtomicAlloc();
        CURSOR(req, cfb, 10, 10, 32, 32, 64, 64);
        errno = 0;
        CHECK(drmModeAtomicCommit(fd, req, test, NULL) != 0 && errno == ERANGE, "scaled: ERANGE (no scaling, as vkms)");
        drmModeAtomicFree(req);
        req = drmModeAtomicAlloc();
        CURSOR(req, cfb, 10, 10, 32, 32, 32, 32);
        CHECK(drmModeAtomicCommit(fd, req, test, NULL) == 0, "part of the buffer: ok");
        drmModeAtomicAddProperty(req, cursor_id, cp[6], 48ull << 16);
        errno = 0;
        CHECK(drmModeAtomicCommit(fd, req, test, NULL) != 0 && errno == ENOSPC, "...past its edge: ENOSPC");
        drmModeAtomicFree(req);
        req = drmModeAtomicAlloc();
        drmModeAtomicAddProperty(req, cursor_id, cp[1], 0);
        errno = 0;
        CHECK(drmModeAtomicCommit(fd, req, test, NULL) != 0 && errno == EINVAL, "a framebuffer without a CRTC: EINVAL");
        drmModeAtomicFree(req);
        /* A fence for each plane, as KWin's commits have while the pointer
         * is on the cursor plane; one plane takes one. */
        uint32_t cp_fence = prop_id(fd, cursor_id, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD", NULL);
        int fa[2], fb2[2];
        if (pipe(fa) != 0 || pipe(fb2) != 0)
            return 1;
        req = drmModeAtomicAlloc();
        drmModeAtomicAddProperty(req, plane_id, p_fb, fbs[1]);
        drmModeAtomicAddProperty(req, plane_id, p_fence, (uint64_t)fa[0]);
        drmModeAtomicAddProperty(req, cursor_id, cp[2], (uint64_t)-21);
        drmModeAtomicAddProperty(req, cursor_id, cp_fence, (uint64_t)fb2[0]);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        CHECK(ok && fcntl(fa[0], F_GETFD) >= 0 && fcntl(fb2[0], F_GETFD) >= 0,
              "a commit with a fence for each plane; both stay the caller's");
        uint32_t twice[2] = {p_fence, p_fence};
        uint64_t two_fences[2] = {(uint64_t)fa[0], (uint64_t)fb2[0]};
        errno = 0;
        CHECK(raw_commit(fd, test, plane_id, 2, twice, two_fences) != 0 && errno == EINVAL, "two fences for one plane: EINVAL");
        close(fa[0]), close(fa[1]), close(fb2[0]), close(fb2[1]);
        errno = 0;
        CHECK(raw_commit(fd, flip, 0, 0, NULL, NULL) != 0 && errno == EINVAL,
              "a page-flip event for a commit of nothing: EINVAL (no CRTC in it)");
        /* The app without a surface (in the background, maybe frozen) gets
         * no cursor messages; it gets the cursor when its surface is back. */
        g_no_surface = 1;
        ok = stub_config(CHAM_CONFIG_CURSOR | CHAM_CONFIG_PLANE);
        msgs = g_cursor_msgs;
        for (int i = 0; i < 5 && ok; i++) {
            req = drmModeAtomicAlloc();
            drmModeAtomicAddProperty(req, cursor_id, cp[2], (uint64_t)(30 + i));
            ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 500);
            drmModeAtomicFree(req);
        }
        stub_sync();
        CHECK(ok && g_cursor_msgs == msgs, "no surface: the cursor's moves aren't sent (%d messages)", g_cursor_msgs - msgs);
        g_no_surface = 0;
        ok = stub_config(CHAM_CONFIG_CURSOR | CHAM_CONFIG_PLANE);
        CHECK(ok && g_cursor_msgs > msgs && (g_cursor_id & CHAM_CURSOR_NEW) && g_cursor_id != CHAM_CURSOR_HIDE &&
                  CHAM_INPUT_DX(g_cursor_a) == 34,
              "the surface is back: the cursor where it is now, its image again");
        ok = 1;
        for (int i = 0; i < 3 && ok; i++) {
            flip_to(fd, plane_id, p_fb, fbs[i % 3]);
            ok = wait_flip(fd, 200);
        }
        CHECK(ok, "...and flips complete by the app again");
        unchanged = g_unchanged_presents;
        req = drmModeAtomicAlloc();
        CURSOR(req, 0, 0, 0, 0, 0, 0, 0);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && g_cursor_id == CHAM_CURSOR_HIDE, "cursor off: the app hides it");
        /* A framebuffer closed while it is on the plane, its buffer destroyed,
         * lives until the plane lets go; the app must still hear that the
         * cursor is off. */
        {
            struct gbm_bo *cbo2 = gbm_bo_create(gbm, 64, 64, DRM_FORMAT_ARGB8888, GBM_BO_USE_CURSOR | GBM_BO_USE_RENDERING);
            uint32_t ch2 = 0, cfb2 = 0;
            int dmabuf2 = cbo2 ? gbm_bo_get_fd(cbo2) : -1;
            drmPrimeFDToHandle(fd, dmabuf2, &ch2);
            close(dmabuf2);
            uint32_t h2[4] = {ch2}, pitches2[4] = {cbo2 ? gbm_bo_get_stride(cbo2) : 0};
            ok = drmModeAddFB2(fd, 64, 64, DRM_FORMAT_ARGB8888, h2, pitches2, offsets, &cfb2, 0) == 0;
            drmCloseBufferHandle(fd, ch2);
            req = drmModeAtomicAlloc();
            CURSOR(req, cfb2, 7, 7, 64, 64, 64, 64);
            ok = ok && drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
            drmModeAtomicFree(req);
            stub_sync();
            ok = ok && g_cursor_id != CHAM_CURSOR_HIDE && drmModeCloseFB(fd, cfb2) == 0;
            if (cbo2)
                gbm_bo_destroy(cbo2);
            req = drmModeAtomicAlloc();
            CURSOR(req, 0, 0, 0, 0, 0, 0, 0);
            ok = ok && drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
            drmModeAtomicFree(req);
            stub_sync();
            CHECK(ok && g_cursor_id == CHAM_CURSOR_HIDE, "a closed framebuffer's cursor off: the app hides it too");
        }
        req = drmModeAtomicAlloc();
        CURSOR(req, cfb, 5, 5, 64, 64, 64, 64);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        ok = ok && (g_cursor_id & CHAM_CURSOR_NEW) && g_cursor_id != CHAM_CURSOR_HIDE;
        msgs = g_cursor_msgs;
        unchanged = g_unchanged_presents;
        drmModeRmFB(fd, cfb);
        stub_sync();
        uint64_t cfb_now = 9;
        prop_id(fd, cursor_id, DRM_MODE_OBJECT_PLANE, "FB_ID", &cfb_now);
        CHECK(ok && g_cursor_id == CHAM_CURSOR_HIDE && g_cursor_msgs == msgs + 1 && g_unchanged_presents == unchanged + 1 &&
                  cfb_now == 0,
              "RMFB of the cursor's framebuffer takes it off the plane: the app hides it at once");
#undef CURSOR
        gbm_bo_destroy(cbo);
    }


    /* The primary plane anywhere, as vkms's (KWin scans a window out on it,
     * or puts something alone on an empty screen): the app hears where its
     * buffer goes, clipped to the screen, and shows the rest black. */
    printf("a primary plane not covering the screen\n");
    {
#define PLANE(req, fb, sx, sy, sw, sh, dx, dy, dw, dh)                                                         \
    do {                                                                                                     \
        uint64_t s_[4] = {(uint64_t)(sx) << 16, (uint64_t)(sy) << 16, (uint64_t)(sw) << 16, (uint64_t)(sh) << 16}; \
        uint64_t d_[4] = {(uint64_t)(int64_t)(dx), (uint64_t)(int64_t)(dy), (dw), (dh)};                    \
        drmModeAtomicAddProperty((req), plane_id, p_fb, (fb));                                               \
        for (int i_ = 0; i_ < 4; i_++) {                                                                     \
            drmModeAtomicAddProperty((req), plane_id, p_src[i_], s_[i_]);                                    \
            drmModeAtomicAddProperty((req), plane_id, p_dst[i_], d_[i_]);                                    \
        }                                                                                                    \
    } while (0)
#define RECT_IS(v, x, y, w, h) \
    (CHAM_CURSOR_RECT_X(v) == (x) && CHAM_CURSOR_RECT_Y(v) == (y) && CHAM_CURSOR_RECT_W(v) == (w) && CHAM_CURSOR_RECT_H(v) == (h))
        const uint32_t flip = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, test = DRM_MODE_ATOMIC_TEST_ONLY;
        stub_sync();
        int msgs = g_plane_msgs, presents = g_presents;
        req = drmModeAtomicAlloc();
        PLANE(req, fbs[1], 0, 0, 400, 300, 100, 200, 400, 300);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && g_plane_msgs == msgs + 1 && g_present_placed && g_presents == presents + 1 &&
                  g_plane_id == (1080u | 1800u << 16) && RECT_IS(g_plane_a, 0, 0, 400, 300) &&
                  RECT_IS(g_plane_b, 100, 200, 400, 300),
              "400x300 of the buffer at 100,200: the app hears where it goes on the 1080x1800 screen, then the frame");
        msgs = g_plane_msgs;
        req = drmModeAtomicAlloc();
        PLANE(req, fbs[2], 0, 0, 200, 100, -100, -50, 400, 200);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && g_plane_msgs == msgs + 1 && g_present_placed && RECT_IS(g_plane_a, 50, 25, 150, 75) &&
                  RECT_IS(g_plane_b, 0, 0, 300, 150),
              "scaled 2x, hanging off the top left: clipped, the source with it (50,25 150x75 -> 0,0 300x150)");
        msgs = g_plane_msgs;
        req = drmModeAtomicAlloc();
        PLANE(req, fbs[0], 0, 0, 1080, 1800, 0, 0, 1200, 1900);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && g_plane_msgs == msgs + 1 && RECT_IS(g_plane_a, 0, 0, 972, 1705) && RECT_IS(g_plane_b, 0, 0, 1080, 1800),
              "bigger than the screen: the part on it (972x1705 of the buffer, scaled)");
        msgs = g_plane_msgs;
        req = drmModeAtomicAlloc();
        PLANE(req, fbs[1], 0, 0, 100, 100, 2000, 10, 100, 100);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && g_plane_msgs == msgs + 1 && CHAM_CURSOR_RECT_W(g_plane_b) == 0,
              "off the screen: nothing of it on the frame (black)");
        req = drmModeAtomicAlloc();
        PLANE(req, fbs[1], 1000, 0, 200, 100, 0, 0, 200, 100);
        errno = 0;
        CHECK(drmModeAtomicCommit(fd, req, test, NULL) != 0 && errno == ENOSPC, "a source past the framebuffer: ENOSPC");
        drmModeAtomicFree(req);
        req = drmModeAtomicAlloc();
        PLANE(req, fbs[1], 0, 0, 100, 100, INT32_MAX - 10, 0, 100, 100);
        errno = 0;
        CHECK(drmModeAtomicCommit(fd, req, test, NULL) != 0 && errno == ERANGE, "a target that would overflow: ERANGE");
        drmModeAtomicFree(req);
        msgs = g_plane_msgs;
        presents = g_presents;
        req = drmModeAtomicAlloc();
        PLANE(req, fbs[2], 0, 0, 1080, 1800, 0, 0, 1080, 1800);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && g_plane_msgs == msgs && !g_present_placed && g_presents == presents + 1,
              "the whole screen again: a plain frame");
        /* An app that doesn't show such frames keeps what it shows. */
        ok = stub_config(CHAM_CONFIG_CURSOR);
        msgs = g_plane_msgs;
        presents = g_presents;
        req = drmModeAtomicAlloc();
        PLANE(req, fbs[1], 0, 0, 400, 300, 100, 200, 400, 300);
        ok = ok && drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && g_plane_msgs == msgs && g_presents == presents,
              "an older app: not shown (its flip still completes), no message it doesn't know");
        req = drmModeAtomicAlloc();
        PLANE(req, fbs[2], 0, 0, 1080, 1800, 0, 0, 1080, 1800);
        ok = drmModeAtomicCommit(fd, req, flip, NULL) == 0 && wait_flip(fd, 200);
        drmModeAtomicFree(req);
        stub_sync();
        CHECK(ok && g_presents == presents + 1, "...and a whole frame again is");
        stub_config(CHAM_CONFIG_CURSOR | CHAM_CONFIG_PLANE);
#undef PLANE
#undef RECT_IS
    }

    printf("the legacy calls\n");
    /* The legacy calls, as a program that sets a mode and flips the old way
     * (their answers are compared with the kernel's by kms_conformance.c;
     * here: what the app gets to show). */
    {
        drmModeRes *res = drmModeGetResources(fd);
        drmModeConnector *lc = res ? drmModeGetConnector(fd, res->connectors[0]) : NULL;
        uint32_t lcrtc = res ? res->crtcs[0] : 0, lconn = res ? res->connectors[0] : 0;
        drmModeModeInfo lmode = lc ? lc->modes[0] : (drmModeModeInfo){0};
        struct gbm_bo *lb[2] = {0}, *lcur = gbm_bo_create(gbm, 64, 64, DRM_FORMAT_ARGB8888, GBM_BO_USE_CURSOR);
        uint32_t lfb[2] = {0};
        int ok = lc != NULL;
        for (int i = 0; i < 2; i++) {
            lb[i] = gbm_bo_create(gbm, lmode.hdisplay, lmode.vdisplay, GBM_FORMAT_XRGB8888,
                                  GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR);
            ok = ok && lb[i] && drmModeAddFB(fd, lmode.hdisplay, lmode.vdisplay, 24, 32, gbm_bo_get_stride(lb[i]),
                                              gbm_bo_get_handle(lb[i]).u32, &lfb[i]) == 0;
        }
        stub_sync();
        int presents = g_presents;
        ok = ok && drmModeSetCrtc(fd, lcrtc, lfb[0], 0, 0, &lconn, 1, &lmode) == 0;
        stub_sync();
        CHECK(ok && g_presents == presents + 1, "legacy: SETCRTC shows its framebuffer (%d presents)",
              g_presents - presents);
        /* Drawn into while shown (Xorg's front buffer): the card is told
         * with DIRTYFB and shows it again, as a card that must be told does. */
        {
            int from0 = __atomic_load_n(&g_seen_n, __ATOMIC_SEQ_CST);
            int told = mark(lb[0], 0x10000003) && drmModeDirtyFB(fd, lfb[0], NULL, 0) == 0;
            stub_sync();
            CHECK(told && seen_at(0x10000003, from0) >= 0,
                  "legacy: DIRTYFB of a GPU buffer's framebuffer shows what was drawn since");
        }
        /* The first flips after a modeset may complete at once: the busy
         * check wants the card in step with its vblanks. */
        for (int i = 0; i < 3; i++)
            ok = ok && drmModePageFlip(fd, lcrtc, lfb[i & 1], DRM_MODE_PAGE_FLIP_EVENT, NULL) == 0 && wait_flip(fd, 1000);
        usleep(50000);
        /* A flip stays pending while Android hasn't shown the frame before
         * it (the app holds its frames): the busy checks don't depend on how
         * soon this thread runs again. The first flip below completes (the
         * frame before it was shown); the second waits until the app lets go.
         * Each frame is known by a first pixel of its own, so what the app
         * got is checked by order, not by counts taken at two moments. */
        int from = __atomic_load_n(&g_seen_n, __ATOMIC_SEQ_CST);
        ok = ok && mark(lb[1], 0x10000001) && mark(lb[0], 0x10000002);
        g_hold_latch = 1;
        ok = ok && drmModePageFlip(fd, lcrtc, lfb[1], DRM_MODE_PAGE_FLIP_EVENT, NULL) == 0 && wait_flip(fd, 1000);
        ok = ok && drmModePageFlip(fd, lcrtc, lfb[0], DRM_MODE_PAGE_FLIP_EVENT, NULL) == 0;
        int busy = drmModePageFlip(fd, lcrtc, lfb[1], DRM_MODE_PAGE_FLIP_EVENT, NULL) != 0 && errno == EBUSY;
        g_hold_latch = 0;
        ok = ok && wait_flip(fd, 1000);
        int f1 = seen_at(0x10000001, from), f2 = f1 >= 0 ? seen_at(0x10000002, f1 + 1) : -1;
        CHECK(ok && busy && f1 >= 0 && f2 > f1 && seen_count(0x10000001) == 1 && seen_count(0x10000002) == 1,
              "...PAGE_FLIP shows the next, one at a time, and its event comes (frames got: %d then %d)", f1 - from,
              f2 - from);
        usleep(50000);
        /* lb[1] gets a new first pixel only once the app has got its last
         * frame of lb[1]'s old one (that frame was read in order before). */
        from = __atomic_load_n(&g_seen_n, __ATOMIC_SEQ_CST);
        ok = ok && mark(lb[1], 0x20000001) && mark(lb[0], 0x20000002);
        g_hold_latch = 1;
        ok = ok && drmModePageFlip(fd, lcrtc, lfb[1], 0, NULL) == 0;
        usleep(100000);
        ok = ok && drmModePageFlip(fd, lcrtc, lfb[0], 0, NULL) == 0;
        busy = drmModePageFlip(fd, lcrtc, lfb[1], 0, NULL) != 0 && errno == EBUSY;
        g_hold_latch = 0;
        usleep(100000);
        struct pollfd lp = {fd, POLLIN, 0};
        int e1 = seen_at(0x20000001, from), e2 = e1 >= 0 ? seen_at(0x20000002, e1 + 1) : -1;
        ok = ok && e2 > e1 && mark(lb[1], 0x20000003);
        ok = ok && poll(&lp, 1, 0) == 0 && drmModePageFlip(fd, lcrtc, lfb[1], 0, NULL) == 0;
        int e3 = e2 >= 0 ? seen_at(0x20000003, e2 + 1) : -1;
        CHECK(ok && busy && e1 >= 0 && e2 > e1 && e3 > e2 && seen_count(0x20000001) == 1 &&
                  seen_count(0x20000002) == 1 && seen_count(0x20000003) == 1,
              "...a flip without an event completes too: busy until then, nothing to read (frames got: %d, %d, %d)",
              e1 - from, e2 - from, e3 - from);

        /* The vblank counter runs at the mode's rate. */
        drmVBlank vb = {.request = {.type = DRM_VBLANK_RELATIVE, .sequence = 1}};
        ok = drmWaitVBlank(fd, &vb) == 0;
        uint32_t seq1 = vb.reply.sequence;
        uint64_t t1 = now_ns();
        vb = (drmVBlank){.request = {.type = DRM_VBLANK_RELATIVE, .sequence = 6}};
        ok = ok && drmWaitVBlank(fd, &vb) == 0;
        double took = ms_since(t1), period = 1000.0 / lmode.vrefresh;
        CHECK(ok && vb.reply.sequence - seq1 >= 6 && vb.reply.sequence - seq1 <= 7 && took > 4.5 * period &&
                  took < 9 * period,
              "...WAIT_VBLANK for 6 vblanks takes 6 refresh periods (%.1f ms at %u Hz, sequence +%u)", took,
              lmode.vrefresh, vb.reply.sequence - seq1);

        /* The cursor, the old way: an image, moves, off. */
        stub_sync();
        int msgs = g_cursor_msgs;
        presents = g_presents;
        ok = lcur && drmModeSetCursor(fd, lcrtc, gbm_bo_get_handle(lcur).u32, 64, 64) == 0;
        stub_sync();
        CHECK(ok && g_cursor_msgs == msgs + 1 && (g_cursor_id & CHAM_CURSOR_NEW) && g_cursor_id != CHAM_CURSOR_HIDE &&
                  g_presents == presents + 1,
              "...SetCursor: the app gets the image");
        msgs = g_cursor_msgs;
        ok = drmModeMoveCursor(fd, lcrtc, 30, 40) == 0;
        stub_sync();
        CHECK(ok && g_cursor_msgs == msgs + 1 && !(g_cursor_id & CHAM_CURSOR_NEW) && CHAM_INPUT_DX(g_cursor_a) == 30 &&
                  CHAM_INPUT_DY(g_cursor_a) == 40,
              "...MoveCursor: the same image at 30,40");
        ok = drmModeSetCursor(fd, lcrtc, 0, 0, 0) == 0;
        stub_sync();
        CHECK(ok && g_cursor_id == CHAM_CURSOR_HIDE, "...SetCursor without an image: hidden");

        /* DPMS: the screen off and on again with what it showed. */
        uint32_t p_dpms = prop_id(fd, lconn, DRM_MODE_OBJECT_CONNECTOR, "DPMS", NULL);
        stub_sync();
        presents = g_presents;
        ok = p_dpms && drmModeConnectorSetProperty(fd, lconn, p_dpms, DRM_MODE_DPMS_OFF) == 0;
        int refused = drmModePageFlip(fd, lcrtc, lfb[0], 0, NULL) != 0 && errno == EINVAL;
        ok = ok && drmModeConnectorSetProperty(fd, lconn, p_dpms, DRM_MODE_DPMS_ON) == 0;
        stub_sync();
        CHECK(ok && refused && g_presents == presents + 1,
              "...DPMS off and on: no flips while off, the frame shown again after (%d presents)",
              g_presents - presents);

        ok = drmModeSetCrtc(fd, lcrtc, 0, 0, 0, NULL, 0, NULL) == 0;
        drmModeCrtc *off = drmModeGetCrtc(fd, lcrtc);
        CHECK(ok && off && !off->mode_valid && !off->buffer_id, "...SETCRTC without a mode: the CRTC off");
        drmModeFreeCrtc(off);
        /* on again, for what follows */
        ok = drmModeSetCrtc(fd, lcrtc, fbs[0], 0, 0, &lconn, 1, &lmode) == 0;
        CHECK(ok, "...and on again");
        stub_sync(); /* the app reads that frame's message before the next test closes its connection */
        for (int i = 0; i < 2; i++) {
            drmModeRmFB(fd, lfb[i]);
            if (lb[i])
                gbm_bo_destroy(lb[i]);
        }
        if (lcur)
            gbm_bo_destroy(lcur);
        drmModeFreeConnector(lc);
        drmModeFreeResources(res);
    }

    printf("dumb buffers\n");
    /* Memory the program draws into itself (the calls' answers are compared
     * with the kernel's by kms_conformance.c; here: what the app gets). */
    {
        drmModeRes *res = drmModeGetResources(fd);
        drmModeConnector *dc = res ? drmModeGetConnector(fd, res->connectors[0]) : NULL;
        uint32_t dcrtc = res ? res->crtcs[0] : 0, dconn = res ? res->connectors[0] : 0;
        drmModeModeInfo dmode = dc ? dc->modes[0] : (drmModeModeInfo){0};
        uint32_t w = dmode.hdisplay, h = dmode.vdisplay, handle = 0, pitch = 0, dfb = 0;
        uint64_t size = 0, offset = 0;
        int ok = dc && drmModeCreateDumbBuffer(fd, w, h, 32, 0, &handle, &pitch, &size) == 0 &&
                 drmModeMapDumbBuffer(fd, handle, &offset) == 0;
        uint32_t *px = ok ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)offset) : MAP_FAILED;
        ok = ok && px != MAP_FAILED;
        CHECK(ok && pitch == w * 4 && size >= (uint64_t)pitch * h, "a dumb buffer is made and mapped through the card");
        if (!ok)
            px = calloc(w * h, 4);
        for (uint32_t i = 0; i < w * h; i++)
            px[i] = 0x00112233; /* XRGB with nothing in X */
        stub_sync();
        int presents = g_presents;
        ok = drmModeAddFB(fd, w, h, 24, 32, pitch, handle, &dfb) == 0 &&
             drmModeSetCrtc(fd, dcrtc, dfb, 0, 0, &dconn, 1, &dmode) == 0;
        stub_sync();
        uint32_t slot = g_present_slot;
        CHECK(ok && g_presents == presents + 1 && stub_pixel(slot, w, 0, 0) == 0xff112233 &&
                  stub_pixel(slot, w, w - 1, h - 1) == 0xff112233,
              "...SETCRTC shows what was drawn, opaque (0x%08x)", stub_pixel(slot, w, 0, 0));

        /* Drawing more shows once the card is told. */
        for (uint32_t y = 10; y < 20; y++)
            for (uint32_t x = 0; x < w; x++)
                px[y * w + x] = 0x00445566;
        px[30 * w] = 0x00778899;
        stub_sync();
        CHECK(g_presents == presents + 1 && stub_pixel(slot, w, 5, 10) == 0xff112233,
              "...drawing into it alone changes nothing on screen");
        drmModeClip clip = {0, 10, (unsigned short)w, 20};
        ok = drmModeDirtyFB(fd, dfb, &clip, 1) == 0;
        stub_sync();
        CHECK(ok && g_presents == presents + 2 && g_present_slot == slot && stub_pixel(slot, w, 5, 10) == 0xff445566 &&
                  stub_pixel(slot, w, w - 1, 19) == 0xff445566 && stub_pixel(slot, w, 0, 30) == 0xff112233 &&
                  stub_pixel(slot, w, 0, 9) == 0xff112233,
              "...DIRTYFB shows the rows it names, at once");
        ok = drmModeDirtyFB(fd, dfb, NULL, 0) == 0;
        stub_sync();
        CHECK(ok && g_presents == presents + 3 && stub_pixel(slot, w, 0, 30) == 0xff778899,
              "...DIRTYFB without rectangles shows all of it");
        px[0] = 0x00abcdef;
        ok = drmModePageFlip(fd, dcrtc, dfb, DRM_MODE_PAGE_FLIP_EVENT, NULL) == 0 && wait_flip(fd, 1000);
        stub_sync();
        CHECK(ok && stub_pixel(slot, w, 0, 0) == 0xffabcdef, "...a page flip shows it as it is then");

        /* A cursor image from a dumb buffer, as programs without GBM make it. */
        uint32_t chandle = 0, cpitch = 0;
        uint64_t csize = 0, coffset = 0;
        ok = drmModeCreateDumbBuffer(fd, 64, 64, 32, 0, &chandle, &cpitch, &csize) == 0 &&
             drmModeMapDumbBuffer(fd, chandle, &coffset) == 0;
        uint32_t *cpx = ok ? mmap(NULL, csize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)coffset) : MAP_FAILED;
        ok = ok && cpx != MAP_FAILED;
        for (uint32_t i = 0; ok && i < 64 * 64; i++)
            cpx[i] = 0x80ff0000;
        stub_sync();
        int msgs = g_cursor_msgs;
        ok = ok && drmModeSetCursor(fd, dcrtc, chandle, 64, 64) == 0;
        stub_sync();
        uint32_t cslot = g_cursor_id & ~(uint32_t)CHAM_CURSOR_NEW;
        CHECK(ok && g_cursor_msgs == msgs + 1 && (g_cursor_id & CHAM_CURSOR_NEW) &&
                  stub_pixel(cslot, 64, 63, 63) == 0x80ff0000,
              "...a cursor image from one reaches the app with its alpha (0x%08x)", stub_pixel(cslot, 64, 63, 63));
        drmModeSetCursor(fd, dcrtc, 0, 0, 0);

        /* PRIME hands its memory out, as programs without a GPU share it. */
        int prime = -1;
        uint32_t back = 0;
        uint32_t *pm = drmPrimeHandleToFD(fd, handle, DRM_CLOEXEC, &prime) == 0
                           ? mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, prime, 0) : MAP_FAILED;
        CHECK(pm != MAP_FAILED && pm[0] == px[0] && drmPrimeFDToHandle(fd, prime, &back) == 0 && back == handle,
              "...PRIME exports its memory, which imports as the same handle");
        if (pm != MAP_FAILED)
            munmap(pm, (size_t)size);
        if (prime >= 0)
            close(prime);
        /* The handle goes, the file stays and imports again (Mesa's
         * software driver); once the file is closed too, the memory goes. */
        uint32_t kh = 0, kh2 = 0, kpitch = 0;
        uint64_t ksize = 0;
        int kfd = -1, kfd2 = -1;
        struct stat kst = {0}, kst2 = {0};
        ok = drmModeCreateDumbBuffer(fd, 32, 32, 32, 0, &kh, &kpitch, &ksize) == 0 &&
             drmPrimeHandleToFD(fd, kh, DRM_CLOEXEC, &kfd) == 0 && fstat(kfd, &kst) == 0 &&
             drmModeDestroyDumbBuffer(fd, kh) == 0;
        CHECK(ok && drmPrimeFDToHandle(fd, kfd, &kh2) == 0 && kh2 &&
                  drmPrimeHandleToFD(fd, kh2, DRM_CLOEXEC, &kfd2) == 0 && fstat(kfd2, &kst2) == 0 &&
                  kst2.st_ino == kst.st_ino,
              "...an exported one outlives its handle: its file imports again, as the same memory");
        drmCloseBufferHandle(fd, kh2);
        if (kfd >= 0)
            close(kfd);
        if (kfd2 >= 0)
            close(kfd2);
        int held = fds_anywhere(kst.st_dev, kst.st_ino);
        if (drmModeCreateDumbBuffer(fd, 8, 8, 32, 0, &kh, &kpitch, &ksize) == 0) /* the card looks again */
            drmModeDestroyDumbBuffer(fd, kh);
        CHECK(held == 1 && fds_anywhere(kst.st_dev, kst.st_ino) == 0,
              "...and is freed once its file is closed everywhere (%d, then %d)", held, fds_anywhere(kst.st_dev, kst.st_ino));
        /* The handle goes; the framebuffer and the mapping keep the memory. */
        ok = drmModeDestroyDumbBuffer(fd, handle) == 0;
        px[1] = 0x00010203;
        ok = ok && drmModeDirtyFB(fd, dfb, NULL, 0) == 0;
        usleep(100000);
        CHECK(ok && stub_pixel(slot, w, 1, 0) == 0xff010203, "...destroyed, its framebuffer still shows the memory");
        if (cpx != MAP_FAILED)
            munmap(cpx, csize);
        drmModeDestroyDumbBuffer(fd, chandle);
        ok = drmModeSetCrtc(fd, dcrtc, fbs[0], 0, 0, &dconn, 1, &dmode) == 0;
        drmModeRmFB(fd, dfb);
        if (px != MAP_FAILED)
            munmap(px, size);
        CHECK(ok && mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, (off_t)offset) == MAP_FAILED && errno == EINVAL,
              "...and once that is gone too, nothing is at its offset");
        stub_sync(); /* the app reads that frame's message before the next test closes its connection */
        drmModeFreeConnector(dc);
        drmModeFreeResources(res);
    }

    printf("the buffers' fences\n");
    {
        /* The host tests' fences are files that become readable: here pipes. */
        struct gbm_bo *sbo = gbm_bo_create(gbm, 64, 64, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING);
        int sfd = sbo ? gbm_bo_get_fd(sbo) : -1;
        struct pollfd sp = {.fd = sfd, .events = POLLIN | POLLOUT};
        int w[2] = {-1, -1}, r[2] = {-1, -1}, w2[2] = {-1, -1};
        int (*cham_dmabuf_write_fence)(int, int) = dlsym(RTLD_DEFAULT, "cham_dmabuf_write_fence"); /* libchameleon's */
        ok = pipe(w) == 0 && pipe(r) == 0 && pipe(w2) == 0;
        CHECK(ok && sfd >= 0 && cham_dmabuf_write_fence && cham_dmabuf_write_fence(sfd, w[0]) == 0,
              "a writer's fence for a buffer nobody has asked about: the writer is told to wait itself");
        CHECK(poll(&sp, 1, 0) == 0, "poll() of the buffer: not ready while that work is pending");
        struct dma_buf_export_sync_file ex = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
        struct pollfd fp = {.events = POLLIN};
        ok = ioctl(sfd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) == 0 && ex.fd >= 0;
        fp.fd = ex.fd;
        CHECK(ok && fcntl(ex.fd, F_GETFD) == FD_CLOEXEC && poll(&fp, 1, 0) == 0,
              "EXPORT_SYNC_FILE gives its fence, close-on-exec, not signalled yet");
        uint64_t t0 = now_ns();
        CHECK(poll(&sp, 1, 60) == 0 && now_ns() - t0 >= 55000000ull, "poll() with a timeout waits that long");
        CHECK(cham_dmabuf_write_fence && cham_dmabuf_write_fence(sfd, w2[0]) == 1, "the next writer is told its fence is asked for");
        ok = write(w[1], "x", 1) == 1;
        CHECK(ok && poll(&sp, 1, 0) == 0, "the first work done: still not ready, the second is pending");
        {
            /* From here the writer's fences go into the mailbox. Another
             * process is the writer: whoever hears from it that a frame is
             * there must find that frame's fence. */
            struct gbm_bo *mbo[2];
            int mfd[2], say[2], ack[2], missed = 0, late = 0;
            ok = pipe(say) == 0 && pipe(ack) == 0;
            for (int i = 0; i < 2; i++) {
                mbo[i] = gbm_bo_create(gbm, 64, 64, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING);
                mfd[i] = gbm_bo_get_fd(mbo[i]);
                struct pollfd ask = {.fd = mfd[i], .events = POLLIN};
                poll(&ask, 1, 0); /* a reader asks for this buffer's fences */
            }
            int work[2][2], frames = 2000;
            ok = ok && pipe(work[0]) == 0 && pipe(work[1]) == 0;
            pid_t writer = fork();
            if (writer == 0) {
                char c;
                int good = 1;
                for (int i = 0; i < frames && good; i++) {
                    good = cham_dmabuf_write_fence(mfd[i % 2], work[i % 2][0]) == 1 && write(say[1], "x", 1) == 1 &&
                           read(ack[0], &c, 1) == 1;
                }
                _exit(!good);
            }
            pid_t other = fork();
            for (int i = 1; other == 0; i++) { /* a third one asks all the time: it empties the mailbox too */
                struct pollfd ask = {.fd = mfd[i % 2], .events = POLLIN};
                poll(&ask, 1, 0);
            }
            for (int i = 0; i < frames; i++) {
                char c;
                struct pollfd heard = {.fd = say[0], .events = POLLIN}, ask = {.fd = mfd[i % 2], .events = POLLIN};
                if (poll(&heard, 1, 5000) != 1 || read(say[0], &c, 1) != 1) {
                    ok = 0;
                    break;
                }
                missed += poll(&ask, 1, 0) != 0; /* its work isn't done */
                if (write(work[i % 2][1], "x", 1) != 1 || poll(&ask, 1, 1000) != 1)
                    late++;
                if (read(work[i % 2][0], &c, 1) != 1 || write(ack[1], "x", 1) != 1)
                    ok = 0;
            }
            int mst = -1;
            waitpid(writer, &mst, 0);
            kill(other, SIGKILL);
            waitpid(other, NULL, 0);
            CHECK(ok && mst == 0 && !missed && !late,
                  "%d frames of another process: the reader finds each one's fence (%d missed), and its end (%d late)",
                  frames, missed, late);
            /* Nobody asks for a while: more fences than the mailbox holds. */
            int full = 1;
            for (int i = 0; i < 3000; i++)
                full = full && cham_dmabuf_write_fence(mfd[0], work[0][0]) == 1;
            struct pollfd ask = {.fd = mfd[0], .events = POLLIN};
            CHECK(full && poll(&ask, 1, 0) == 0 && write(work[0][1], "x", 1) == 1 && poll(&ask, 1, 1000) == 1,
                  "a full mailbox: every fence is still taken");
            for (int i = 0; i < 2; i++) {
                close(say[i]), close(ack[i]), close(work[0][i]), close(work[1][i]), close(mfd[i]);
                gbm_bo_destroy(mbo[i]);
            }
        }
        pid_t waiter = fork();
        if (waiter == 0) { /* another program with the buffer waits for it */
            struct pollfd cp = {.fd = sfd, .events = POLLIN};
            _exit(poll(&cp, 1, 2000) == 1 && cp.revents == POLLIN ? 0 : 1);
        }
        usleep(50000);
        ok = write(w2[1], "x", 1) == 1;
        int wst = -1;
        waitpid(waiter, &wst, 0);
        CHECK(ok && WIFEXITED(wst) && WEXITSTATUS(wst) == 0, "another process's poll() returns when the work is done");
        CHECK(poll(&sp, 1, 0) == 1 && sp.revents == (POLLIN | POLLOUT) && poll(&fp, 1, 0) == 1,
              "then the buffer is readable and writable, and the exported fence has signalled");
        close(ex.fd);
        struct dma_buf_import_sync_file im = {.flags = DMA_BUF_SYNC_READ, .fd = r[0]};
        CHECK(ioctl(sfd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &im) == 0 && poll(&sp, 1, 0) == 1 && sp.revents == POLLIN,
              "IMPORT_SYNC_FILE of a reader's fence: readable, not writable");
        ex.flags = DMA_BUF_SYNC_READ;
        ex.fd = -1;
        ok = ioctl(sfd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) == 0;
        fp.fd = ex.fd;
        ok = ok && poll(&fp, 1, 0) == 1;
        close(ex.fd);
        ex.flags = DMA_BUF_SYNC_WRITE;
        ex.fd = -1;
        ok = ok && ioctl(sfd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) == 0;
        fp.fd = ex.fd;
        CHECK(ok && poll(&fp, 1, 0) == 0, "a reader has nothing to wait for (a signalled fence), a writer has");
        ok = write(r[1], "x", 1) == 1;
        CHECK(ok && poll(&fp, 1, 100) == 1 && poll(&sp, 1, 0) == 1 && sp.revents == (POLLIN | POLLOUT),
              "the reader done: writable again");
        close(ex.fd);
        struct pollfd two[2] = {{.fd = sfd, .events = POLLIN}, {.fd = w[0], .events = POLLIN}};
        int mem = memfd_create("not-a-buffer", MFD_CLOEXEC);
        ex.flags = DMA_BUF_SYNC_READ;
        CHECK(poll(two, 2, 0) == 2 && ioctl(mem, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ex) != 0 && errno == ENOTTY,
              "polled with other files, and files that are no buffers: the kernel's own answers");
        close(mem);
        for (int i = 0; i < 2; i++) {
            close(w[i]);
            close(r[i]);
            close(w2[i]);
        }
        close(sfd);
        if (sbo)
            gbm_bo_destroy(sbo);
    }

    printf("second producer takes over\n");
    accepts = g_accepts;
    int intruder = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strncpy(addr.sun_path, g_sock_path, sizeof addr.sun_path - 1);
    connect(intruder, (struct sockaddr *)&addr, sizeof addr);
    usleep(2500000);
    CHECK(g_accepts == accepts + 1, "replaced shim does not reconnect (%d connections, want %d)", g_accepts,
          accepts + 1);
    close(intruder);

    printf("presenter gone -> simulated vblank\n");
    g_stop_presenter = 1;
    pthread_join(presenter, NULL);
    usleep(100000);
    g_flips = 0;
    t0 = now_ns();
    ok = 1;
    for (int i = 0; i < 12; i++) {
        req = drmModeAtomicAlloc();
        drmModeAtomicAddProperty(req, plane_id, p_fb, fbs[i % 3]);
        if (drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, NULL) != 0)
            ok = 0;
        drmModeAtomicFree(req);
        if (!wait_flip(fd, 500))
            ok = 0;
    }
    secs = (now_ns() - t0) / 1e9;
    CHECK(ok && g_flips == 12, "12 flips without an app (%.1f fps, KWin keeps running)", 12 / secs);

    /* As Linux 7.3 with vkms answers for a normal user (shim/test/refvm.sh). */
    printf("files: master, client caps, handles, ownership\n");
    int root = geteuid() == 0; /* CAP_SYS_ADMIN may take master */
    int fd2 = open(dev_path, O_RDWR | O_CLOEXEC);
    CHECK(fd2 >= 0 && !drmIsMaster(fd2), "a second open is not master");
    errno = 0;
    CHECK(drmSetMaster(fd2) != 0 && errno == (root ? EBUSY : EACCES), "...SET_MASTER: %s",
          root ? "EBUSY while another is master" : "EACCES (never was master)");
    pres = drmModeGetPlaneResources(fd2);
    CHECK(pres && pres->count_planes == 0, "no planes listed without the universal-planes cap");
    drmModeFreePlaneResources(pres);
    drmModeObjectProperties *op = drmModeObjectGetProperties(fd2, crtc_id, DRM_MODE_OBJECT_CRTC);
    CHECK(op && op->count_props == 0, "atomic properties hidden without the atomic cap");
    drmModeFreeObjectProperties(op);
    CHECK(drmSetClientCap(fd2, DRM_CLIENT_CAP_WRITEBACK_CONNECTORS, 1) != 0 && errno == EINVAL,
          "writeback cap needs the atomic cap first");
    CHECK(drmSetClientCap(fd2, DRM_CLIENT_CAP_ATOMIC, 3) != 0 && errno == EINVAL, "atomic cap 3: EINVAL");
    CHECK(drmSetClientCap(fd2, DRM_CLIENT_CAP_ATOMIC, 1) == 0, "atomic cap on the second file");
    pres = drmModeGetPlaneResources(fd2);
    CHECK(pres && pres->count_planes == 2, "...which lists the planes");
    drmModeFreePlaneResources(pres);
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, plane_id, p_fb, fbs[0]);
    CHECK(drmModeAtomicCommit(fd2, req, DRM_MODE_ATOMIC_TEST_ONLY, NULL) != 0 && errno == EACCES,
          "a commit from a non-master file: EACCES");
    drmModeAtomicFree(req);
    uint32_t h1 = gbm_bo_get_handle(bos[1]).u32, fb2 = 0;
    uint32_t handles2[4] = {h1}, pitches2[4] = {gbm_bo_get_stride(bos[1])}, offsets2[4] = {0};
    CHECK(drmModeAddFB2(fd2, 1080, 1800, DRM_FORMAT_XBGR8888, handles2, pitches2, offsets2, &fb2, 0) != 0 &&
              errno == ENOENT,
          "another file's handle number means nothing here (ENOENT)");
    int dmabuf = gbm_bo_get_fd(bos[1]);
    uint32_t h2 = 0, h2again = 0;
    CHECK(drmPrimeFDToHandle(fd2, dmabuf, &h2) == 0 && drmPrimeFDToHandle(fd2, dmabuf, &h2again) == 0 &&
              h2 && h2 == h2again,
          "importing the same buffer twice gives the same handle");
    close(dmabuf);
    handles2[0] = h2;
    CHECK(drmModeAddFB2(fd2, 1080, 1800, DRM_FORMAT_XBGR8888, handles2, pitches2, offsets2, &fb2, 0) == 0,
          "a non-master file adds a framebuffer");
    CHECK(drmCloseBufferHandle(fd2, h2) == 0 && drmCloseBufferHandle(fd2, h2) != 0 && errno == EINVAL,
          "GEM_CLOSE twice: EINVAL the second time");
    CHECK(drmModeRmFB(fd, fb2) != 0 && errno == ENOENT, "RMFB of another file's framebuffer: ENOENT");
    uint32_t blob2 = 0;
    CHECK(drmModeCreatePropertyBlob(fd2, "abcd", 4, &blob2) == 0 && drmModeDestroyPropertyBlob(fd, blob2) != 0 &&
              errno == EPERM,
          "a non-master file creates a blob; another file can't destroy it (EPERM)");
    drm_magic_t magic2 = 0;
    CHECK(drmGetMagic(fd2, &magic2) == 0 && drmAuthMagic(fd2, magic2) != 0 && errno == EACCES,
          "AUTH_MAGIC from a non-master: EACCES");
    CHECK(drmAuthMagic(fd, magic2) == 0 && drmAuthMagic(fd, magic2) != 0 && errno == EINVAL,
          "the master authenticates the magic once");
    int dup2fd = dup(fd2);
    close(fd2);
    drmModePropertyBlobRes *pb = drmModeGetPropertyBlob(fd, blob2);
    CHECK(pb != NULL, "a dup keeps the file open");
    drmModeFreePropertyBlob(pb);
    close(dup2fd);
    pb = drmModeGetPropertyBlob(fd, blob2);
    CHECK(pb == NULL, "closing the last copy releases the file's blobs");
    drmModeFreePropertyBlob(pb);
    CHECK(drmModeRmFB(fd2, fb2) != 0, "...and framebuffers");
    CHECK(drmDropMaster(fd) == 0 && !drmIsMaster(fd), "the master drops master");
    int fd3 = open(dev_path, O_RDWR | O_CLOEXEC);
    CHECK(fd3 >= 0 && drmIsMaster(fd3), "the next open while there is none becomes master");
    close(fd3);
    CHECK(drmSetMaster(fd) == 0 && drmIsMaster(fd), "...and once it closed, the old master takes it back");

    printf("teardown\n");
    uint64_t on_plane = 0;
    prop_id(fd, plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID", &on_plane);
    struct drm_mode_closefb cfb = {.fb_id = (uint32_t)on_plane};
    CHECK(on_plane && drmIoctl(fd, DRM_IOCTL_MODE_CLOSEFB, &cfb) == 0, "CLOSEFB of the fb on screen");
    uint64_t still = 0;
    prop_id(fd, plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID", &still);
    CHECK(still == on_plane, "...leaves it on the plane");
    uint32_t rm = 0;
    for (int i = 0; i < 3; i++)
        if (fbs[i] != on_plane)
            rm = fbs[i];
    req = drmModeAtomicAlloc();
    drmModeAtomicAddProperty(req, plane_id, p_fb, rm);
    CHECK(drmModeAtomicCommit(fd, req, 0, NULL) == 0, "show another framebuffer");
    drmModeAtomicFree(req);
    uint64_t active = 0;
    CHECK(drmModeRmFB(fd, rm) == 0 && prop_id(fd, plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID", &still) &&
              prop_id(fd, crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE", &active) && still == 0 && active == 1,
          "RMFB of the fb on screen takes it off the plane, the CRTC stays on");
    for (int i = 0; i < 3; i++)
        if (fbs[i] != on_plane && fbs[i] != rm)
            drmModeRmFB(fd, fbs[i]);
    for (int i = 0; i < 3; i++)
        gbm_bo_destroy(bos[i]);
    gbm_device_destroy(gbm);
    CHECK(drmModeDestroyPropertyBlob(fd, blob) == 0, "destroy mode blob");
    close(fd);
    int fd4 = open(dev_path, O_RDWR | O_CLOEXEC);
    CHECK(fd4 >= 0 && drmIsMaster(fd4), "after the master closed, a new open becomes master");
    close(fd4);

    /* As Linux 7.3 with virtio-gpu answers on its render node (shim/test/refvm.sh). */
    printf("render node\n");
    CHECK(stat("/dev/dri/renderD128", &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == makedev(226, 128),
          "stat: /dev/dri/renderD128 is 226:128");
    int master = open(dev_path, O_RDWR | O_CLOEXEC);
    int rfd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    drmVersionPtr rv = rfd >= 0 ? drmGetVersion(rfd) : NULL;
    CHECK(rv && strcmp(rv->name, "chameleon") == 0, "it opens; VERSION names the same driver");
    drmFreeVersion(rv);
    cap = 0;
    CHECK(drmGetCap(rfd, DRM_CAP_PRIME, &cap) == 0 && (cap & DRM_PRIME_CAP_IMPORT) && (cap & DRM_PRIME_CAP_EXPORT),
          "GET_CAP: PRIME import and export");
    CHECK(fstat(rfd, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == makedev(226, 128), "fstat: 226:128");
    CHECK(master >= 0 && drmIsMaster(master) && !drmIsMaster(rfd), "a render file is never master");
    errno = 0;
    CHECK(drmSetMaster(rfd) != 0 && errno == EACCES, "SET_MASTER: EACCES");
    errno = 0;
    CHECK(drmSetClientCap(rfd, DRM_CLIENT_CAP_ATOMIC, 1) != 0 && errno == EACCES, "SET_CLIENT_CAP: EACCES");
    drm_magic_t rmagic;
    errno = 0;
    CHECK(drmGetMagic(rfd, &rmagic) != 0 && errno == EACCES, "GET_MAGIC: EACCES");
    errno = 0;
    CHECK(drmModeGetResources(rfd) == NULL && errno == EACCES, "mode setting ioctls: EACCES");
    struct drm_mode_create_dumb dumb = {.width = 64, .height = 64, .bpp = 32};
    errno = 0;
    CHECK(drmIoctl(rfd, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) != 0 && errno == EACCES, "CREATE_DUMB: EACCES");
    errno = 0;
    CHECK(drmIoctl(master, DRM_IOCTL_MODE_CREATE_DUMB, &dumb) == 0 &&
              drmModeDestroyDumbBuffer(master, dumb.handle) == 0,
          "...and made on the primary node");
    struct drm_gem_flink flink = {.handle = 1};
    errno = 0;
    CHECK(drmIoctl(rfd, DRM_IOCTL_GEM_FLINK, &flink) != 0 && errno == EACCES, "GEM_FLINK: EACCES");
    struct drm_gem_close gclose = {.handle = 12345};
    errno = 0;
    CHECK(drmIoctl(rfd, DRM_IOCTL_GEM_CLOSE, &gclose) != 0 && errno == EINVAL, "GEM_CLOSE of no handle: EINVAL");
    struct pollfd rp = {rfd, POLLIN, 0};
    CHECK(poll(&rp, 1, 0) == 0, "no events to read");

    struct gbm_device *rgbm = gbm_create_device(rfd);
    struct gbm_bo *rbo = rgbm ? gbm_bo_create(rgbm, 64, 64, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING) : NULL;
    uint32_t rh = rbo ? gbm_bo_get_handle(rbo).u32 : 0;
    CHECK(rh, "gbm on the render node: a buffer with a handle");
    int rdmabuf = -1;
    uint32_t rh2 = 0, mh = 0, rfb = 0;
    CHECK(drmPrimeHandleToFD(rfd, rh, DRM_CLOEXEC, &rdmabuf) == 0 && rdmabuf >= 0 &&
              drmPrimeFDToHandle(rfd, rdmabuf, &rh2) == 0 && rh2 == rh,
          "PRIME export, and the export imports as the same handle");
    uint32_t rhandles[4] = {0}, rpitches[4] = {rbo ? gbm_bo_get_stride(rbo) : 0}, roffsets[4] = {0};
    CHECK(drmPrimeFDToHandle(master, rdmabuf, &mh) == 0 && mh && (rhandles[0] = mh) &&
              drmModeAddFB2(master, 64, 64, DRM_FORMAT_XRGB8888, rhandles, rpitches, roffsets, &rfb, 0) == 0,
          "the primary node imports the render node's buffer and makes a framebuffer of it");
    drmModeRmFB(master, rfb);
    if (rdmabuf >= 0)
        close(rdmabuf);
    gbm_bo_destroy(rbo);
    gbm_device_destroy(rgbm);

    /* Firefox's dmabuf device: gbm and libdrm loaded by their standard
     * names, buffers on the render node, each plane exported by PRIME. */
    void *gbm_lib = dlopen("libgbm.so.1", RTLD_LAZY | RTLD_LOCAL);
    void *drm_lib = dlopen("libdrm.so.2", RTLD_LAZY | RTLD_LOCAL);
    CHECK(gbm_lib && dlsym(gbm_lib, "gbm_create_device") == (void *)gbm_create_device,
          "libgbm.so.1 is this gbm (%s)", gbm_lib ? "loaded" : dlerror());
    int (*prime_to_fd)(int, uint32_t, uint32_t, int *) = drm_lib ? dlsym(drm_lib, "drmPrimeHandleToFD") : NULL;
    CHECK(prime_to_fd, "libdrm.so.2 has drmPrimeHandleToFD");
    struct gbm_device *(*create_device)(int) = gbm_lib ? dlsym(gbm_lib, "gbm_create_device") : NULL;
    struct gbm_device *fgbm = create_device ? create_device(rfd) : NULL;
    struct gbm_bo *fbo = fgbm ? gbm_bo_create(fgbm, 256, 128, GBM_FORMAT_ABGR8888, GBM_BO_USE_RENDERING) : NULL;
    int fplane = -1, fwhole = fbo ? gbm_bo_get_fd(fbo) : -1;
    struct stat pst = {0}, wst = {0};
    CHECK(fbo && gbm_bo_get_plane_count(fbo) == 1 && prime_to_fd &&
              prime_to_fd(rfd, gbm_bo_get_handle_for_plane(fbo, 0).u32, DRM_CLOEXEC, &fplane) == 0 &&
              fstat(fplane, &pst) == 0 && fstat(fwhole, &wst) == 0 && pst.st_ino == wst.st_ino,
          "a buffer on the render node: its plane's handle exports the buffer's dmabuf");
    if (fplane >= 0)
        close(fplane);
    if (fwhole >= 0)
        close(fwhole);
    if (fbo)
        gbm_bo_destroy(fbo);
    if (fgbm)
        gbm_device_destroy(fgbm);

    struct drm_client client = {.idx = 0};
    CHECK(drmIoctl(master, DRM_IOCTL_GET_CLIENT, &client) == 0 && client.pid == (unsigned long)getpid() &&
              client.auth == 1,
          "GET_CLIENT 0: this process, authenticated");
    client.idx = 1;
    errno = 0;
    CHECK(drmIoctl(master, DRM_IOCTL_GET_CLIENT, &client) != 0 && errno == EINVAL, "GET_CLIENT 1: EINVAL");
    int plain = open(dev_path, O_RDWR | O_CLOEXEC);
    flink.handle = 12345;
    errno = 0;
    CHECK(drmIoctl(plain, DRM_IOCTL_GEM_FLINK, &flink) != 0 && errno == (root ? ENOENT : EACCES),
          "GEM_FLINK from a file not authenticated: %s", root ? "ENOENT (root is)" : "EACCES");
    drm_magic_t pmagic = 0;
    errno = 0;
    CHECK(drmGetMagic(plain, &pmagic) == 0 && drmAuthMagic(master, pmagic) == 0 &&
              drmIoctl(plain, DRM_IOCTL_GEM_FLINK, &flink) != 0 && errno == ENOENT,
          "...once authenticated, ENOENT for no handle");
    close(plain);
    char *busid = drmGetBusid(master);
    CHECK(busid && strcmp(busid, "") == 0, "GET_UNIQUE: empty before SET_VERSION 1.1");
    drmFreeBusid(busid);
    drmSetVersion sv = {1, 4, -1, -1};
    busid = drmSetInterfaceVersion(master, &sv) == 0 ? drmGetBusid(master) : NULL;
    CHECK(busid && strcmp(busid, "chameleon") == 0 && sv.drm_di_major == 1 && sv.drm_di_minor == 4,
          "SET_VERSION 1.4 names the master 'chameleon' (%s)", busid ? busid : "none");
    drmFreeBusid(busid);

    /* Another process's buffer, after that process destroyed it and exited:
     * its dmabuf keeps it, as a GEM object, for PRIME and for EGL. */
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
        return 1;
    pid_t creator = fork();
    if (creator == 0) {
        int c = open(dev_path, O_RDWR | O_CLOEXEC);
        struct gbm_device *g = gbm_create_device(c);
        struct gbm_bo *b = g ? gbm_bo_create(g, 64, 64, GBM_FORMAT_XBGR8888, GBM_BO_USE_RENDERING) : NULL;
        int d = b ? gbm_bo_get_fd(b) : -1;
        struct cham_msg m = {0};
        m.a = b ? gbm_bo_get_stride(b) : 0;
        int sent = d >= 0 && cham_send(pair[1], &m, d) == 0;
        gbm_bo_destroy(b);
        gbm_device_destroy(g);
        _exit(sent ? 0 : 1);
    }
    struct cham_msg cm;
    int theirs = -1;
    int got_fd = cham_recv(pair[0], &cm, &theirs) == 1 && theirs >= 0;
    waitpid(creator, NULL, 0);
    close(pair[0]);
    close(pair[1]);
    uint32_t th = 0;
    CHECK(got_fd && drmPrimeFDToHandle(rfd, theirs, &th) == 0 && th,
          "a buffer of a process that destroyed it and exited imports on the render node");
    void *(*ahb_acquire)(int) = (void *(*)(int))dlsym(RTLD_DEFAULT, "cham_buffer_ahb_acquire");
    void (*ahb_release)(void *) = (void (*)(void *))dlsym(RTLD_DEFAULT, "cham_buffer_ahb_release");
    void *their_ahb = ahb_acquire && got_fd ? ahb_acquire(theirs) : NULL;
    CHECK(their_ahb != NULL, "...and its AHardwareBuffer comes from chameleon-kernel (EGL import)");
    if (their_ahb)
        ahb_release(their_ahb);
    /* ...and as a gbm buffer (Xwayland's DRI3 pixmaps): the buffer's own
     * format, whichever 32-bit one the importer names. */
    {
        int g_fd = open(dev_path, O_RDWR | O_CLOEXEC);
        struct gbm_device *g = gbm_create_device(g_fd);
        uint32_t their_stride = (uint32_t)cm.a;
        struct gbm_import_fd_data fdd = {theirs, 64, 64, their_stride, GBM_FORMAT_ARGB8888};
        struct gbm_bo *imp = got_fd ? gbm_bo_import(g, GBM_BO_IMPORT_FD, &fdd, GBM_BO_USE_RENDERING) : NULL;
        int pfd = imp ? gbm_bo_get_fd(imp) : -1;
        struct stat a, b;
        int same = pfd >= 0 && fstat(pfd, &a) == 0 && fstat(theirs, &b) == 0 && a.st_ino == b.st_ino &&
                   a.st_dev == b.st_dev;
        CHECK(imp && gbm_bo_get_format(imp) == GBM_FORMAT_XBGR8888 && gbm_bo_get_width(imp) == 64 &&
                  gbm_bo_get_stride(imp) == their_stride && gbm_bo_get_modifier(imp) == DRM_FORMAT_MOD_INVALID &&
                  gbm_bo_get_handle(imp).u32 != 0 && same,
              "gbm_bo_import of it: its own format and layout, a handle, the same dmabuf");
        if (pfd >= 0)
            close(pfd);
        struct gbm_import_fd_modifier_data md = {64, 64, GBM_FORMAT_XRGB8888, 1, {theirs}, {their_stride}, {0},
                                                 DRM_FORMAT_MOD_INVALID};
        struct gbm_bo *imp2 = gbm_bo_import(g, GBM_BO_IMPORT_FD_MODIFIER, &md, GBM_BO_USE_RENDERING);
        CHECK(imp2 && imp && gbm_bo_get_handle(imp2).u32 == gbm_bo_get_handle(imp).u32,
              "...with a modifier list naming the implicit layout too (the same handle)");
        if (imp2)
            gbm_bo_destroy(imp2);
        md.modifier = DRM_FORMAT_MOD_LINEAR;
        errno = 0;
        CHECK(!gbm_bo_import(g, GBM_BO_IMPORT_FD_MODIFIER, &md, 0) && errno == EINVAL,
              "...but not as a linear one: EINVAL");
        fdd.stride = their_stride + 64;
        errno = 0;
        CHECK(!gbm_bo_import(g, GBM_BO_IMPORT_FD, &fdd, 0) && errno == EINVAL, "another stride: EINVAL");
        fdd.stride = their_stride;
        fdd.width = 32;
        errno = 0;
        CHECK(!gbm_bo_import(g, GBM_BO_IMPORT_FD, &fdd, 0) && errno == EINVAL, "another size: EINVAL");
        fdd.width = 64;
        fdd.fd = memfd_create("not-a-dmabuf", MFD_CLOEXEC);
        errno = 0;
        CHECK(!gbm_bo_import(g, GBM_BO_IMPORT_FD, &fdd, 0) && errno == EINVAL, "an fd that is no dmabuf: EINVAL");
        close(fdd.fd);
        if (imp)
            gbm_bo_destroy(imp);
        struct gbm_bo *own = gbm_bo_create(g, 32, 32, GBM_FORMAT_ABGR8888, GBM_BO_USE_RENDERING);
        int ofd = own ? gbm_bo_get_fd(own) : -1;
        struct gbm_import_fd_data od = {ofd, 32, 32, own ? gbm_bo_get_stride(own) : 0, GBM_FORMAT_ABGR8888};
        struct gbm_bo *again = ofd >= 0 ? gbm_bo_import(g, GBM_BO_IMPORT_FD, &od, 0) : NULL;
        CHECK(again && gbm_bo_get_handle(again).u32 == gbm_bo_get_handle(own).u32,
              "this process's own buffer imports as itself");
        /* Written by the CPU: only a buffer made for it; anywhere else the
         * GPU may never see what was written. */
        uint32_t px = 0x11223344, map_stride = 0;
        void *map_data = NULL, *w, *r;
        errno = 0;
        w = own ? gbm_bo_map(own, 0, 0, 32, 32, GBM_BO_TRANSFER_WRITE, &map_stride, &map_data) : NULL;
        CHECK(own && !w && errno == EINVAL, "a buffer for the GPU only isn't mapped for writing: EINVAL");
        errno = 0;
        CHECK(own && gbm_bo_write(own, &px, sizeof px) != 0 && errno == EINVAL, "...nor written to: EINVAL");
        r = own ? gbm_bo_map(own, 0, 0, 32, 32, GBM_BO_TRANSFER_READ, &map_stride, &map_data) : NULL;
        CHECK(r != NULL, "...but mapped for reading");
        if (r)
            gbm_bo_unmap(own, map_data);
        /* A linear one, handed over by its layout's name (Weston's screen
         * buffers with its Vulkan renderer). */
        struct gbm_bo *lin = gbm_bo_create(g, 32, 32, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
        int lfd = lin ? gbm_bo_get_fd(lin) : -1;
        struct gbm_import_fd_modifier_data lm = {32, 32, GBM_FORMAT_XRGB8888, 1, {lfd},
                                                 {lin ? (int)gbm_bo_get_stride(lin) : 0}, {0}, DRM_FORMAT_MOD_LINEAR};
        struct gbm_bo *lin2 = lfd >= 0 ? gbm_bo_import(g, GBM_BO_IMPORT_FD_MODIFIER, &lm, GBM_BO_USE_SCANOUT) : NULL;
        CHECK(lin2 && gbm_bo_get_modifier(lin2) == DRM_FORMAT_MOD_LINEAR &&
                  gbm_bo_get_handle(lin2).u32 == gbm_bo_get_handle(lin).u32,
              "a linear buffer imports as a linear one");
        CHECK(lin && gbm_bo_write(lin, &px, sizeof px) == 0, "...and the CPU may write to it");
        lm.modifier = DRM_FORMAT_MOD_LINEAR + 1;
        errno = 0;
        CHECK(lfd >= 0 && !gbm_bo_import(g, GBM_BO_IMPORT_FD_MODIFIER, &lm, 0) && errno == EINVAL,
              "...but not under another layout's name: EINVAL");
        /* A phone whose allocator pads the rows: an image in rows of just the
         * width (Weston's cursor) and one in the buffer's own both land right. */
        setenv("FAKE_AHB_LONG_ROWS", "1", 1);
        struct gbm_bo *cur = gbm_bo_create(g, 32, 32, GBM_FORMAT_ARGB8888, GBM_BO_USE_CURSOR | GBM_BO_USE_WRITE);
        unsetenv("FAKE_AHB_LONG_ROWS");
        uint32_t row = cur ? gbm_bo_get_stride(cur) / 4 : 0;
        CHECK(row == 48, "a buffer with padded rows (%u pixels for 32)", row);
        for (int own_rows = 0; row == 48 && own_rows < 2; own_rows++) {
            uint32_t img[48 * 32] = {0}, from = own_rows ? row : 32;
            for (uint32_t i = 0; i < 32 * 32; i++)
                img[i / 32 * from + i % 32] = 0xff000000u + i + (uint32_t)own_rows * 0x10000;
            int wrote = gbm_bo_write(cur, img, (size_t)from * 32 * 4), bad = 0;
            char *m = gbm_bo_map(cur, 0, 0, 32, 32, GBM_BO_TRANSFER_READ, &map_stride, &map_data);
            for (uint32_t i = 0; m && i < 32 * 32; i++)
                bad += ((uint32_t *)(m + i / 32 * map_stride))[i % 32] != img[i / 32 * from + i % 32];
            CHECK(wrote == 0 && m && !bad, "...takes an image in rows of %s (%d pixels wrong)",
                  own_rows ? "its own length" : "just the width", bad);
            if (m)
                gbm_bo_unmap(cur, map_data);
        }
        if (cur)
            gbm_bo_destroy(cur);
        if (lin2)
            gbm_bo_destroy(lin2);
        if (lfd >= 0)
            close(lfd);
        if (lin)
            gbm_bo_destroy(lin);
        if (again)
            gbm_bo_destroy(again);
        if (ofd >= 0)
            close(ofd);
        if (own)
            gbm_bo_destroy(own);
        gbm_device_destroy(g);
        close(g_fd);
    }
    if (theirs >= 0)
        close(theirs);
    int not_dmabuf = memfd_create("not-a-dmabuf", MFD_CLOEXEC);
    errno = 0;
    CHECK(drmPrimeFDToHandle(rfd, not_dmabuf, &th) != 0 && errno == EINVAL, "an fd that is no dmabuf: EINVAL");
    close(not_dmabuf);

    int rinherited = fcntl(rfd, F_DUPFD, 10); /* not close-on-exec */
    snprintf(num_r, sizeof num_r, "%d", rinherited);
    CHECK(rinherited >= 0 && run_self("exec-render", num_r) == 0,
          "a render fd passed across exec is still the render node, not master");
    close(rinherited);
    close(rfd);
    close(master);

    printf("other processes (chameleon-kernel)\n");
    int fda = open(dev_path, O_RDWR | O_CLOEXEC);
    struct gbm_device *gbm2 = gbm_create_device(fda);
    struct gbm_bo *bo2 = gbm2 ? gbm_bo_create(gbm2, 64, 64, GBM_FORMAT_XRGB8888, GBM_BO_USE_SCANOUT) : NULL;
    int dmabuf2 = bo2 ? gbm_bo_get_fd(bo2) : -1;
    uint32_t pitch = bo2 ? gbm_bo_get_stride(bo2) : 0;
    pid_t pid = fork();
    if (pid == 0) { /* the file and the dmabuf, inherited */
        uint32_t h = 0, fb = 0, handles[4] = {0}, pitches[4] = {pitch}, offsets[4] = {0};
        int ok = drmPrimeFDToHandle(fda, dmabuf2, &h) == 0 && h;
        handles[0] = h;
        ok = ok && drmModeAddFB2(fda, 64, 64, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &fb, 0) == 0;
        _exit(ok ? 0 : 1);
    }
    int status = -1;
    waitpid(pid, &status, 0);
    CHECK(dmabuf2 >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "a child imports a dmabuf on the card file it inherited and adds a framebuffer");
    struct drm_mode_card_res bad = {.count_crtcs = 1, .crtc_id_ptr = 16};
    CHECK(drmIoctl(fda, DRM_IOCTL_MODE_GETRESOURCES, &bad) != 0 && errno == EFAULT,
          "a bad pointer gets EFAULT, as from the kernel");

    CHECK(drmDropMaster(fda) == 0, "drop master for a child to take");
    int ready[2];
    if (pipe(ready) != 0)
        return 1;
    pid = fork();
    if (pid == 0) {
        int c = open(dev_path, O_RDWR | O_CLOEXEC);
        char m = c >= 0 && drmIsMaster(c) ? 'm' : '-';
        if (write(ready[1], &m, 1) != 1)
            _exit(1);
        for (;;)
            pause();
    }
    char m = 0;
    if (read(ready[0], &m, 1) != 1)
        m = 0;
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    CHECK(m == 'm' && drmSetMaster(fda) == 0 && drmIsMaster(fda),
          "a child became master; once it is killed the master is free at once");
    close(ready[0]);
    close(ready[1]);

    pthread_t calls;
    pthread_create(&calls, NULL, calls_main, (void *)(intptr_t)fda);
    int forks_ok = 0;
    for (int i = 0; i < 100; i++) {
        pid = fork();
        if (pid == 0) {
            alarm(5); /* a deadlock ends as SIGALRM */
            drmModeRes *r = drmModeGetResources(fda);
            _exit(r && r->count_crtcs == 1 ? 0 : 1);
        }
        status = -1;
        waitpid(pid, &status, 0);
        forks_ok += WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    g_stop_calls = 1;
    pthread_join(calls, NULL);
    CHECK(forks_ok == 100, "fork while another thread is in card calls: the child's calls work (%d of 100)", forks_ok);

    CHECK(fcntl(fda, F_GETPIPE_SZ) == (int)sysconf(_SC_PAGESIZE),
          "a card file's event pipe holds one page, the kernel's 4 KiB of event space");
    int inherited = fcntl(fda, F_DUPFD, 10); /* not close-on-exec */
    char num[16];
    snprintf(num, sizeof num, "%d", inherited);
    CHECK(inherited >= 0 && run_self("exec-card", num) == 0, "a card fd passed across exec is still the card");
    close(inherited);
    CHECK(run_self("pipes", NULL) == 0, "a program using only ordinary pipes never contacts chameleon-kernel");

    /* What the service counted of all this, for run-host-test.sh to look at
     * (`chameleon --report`), and one request no card has, for its list. */
    drmIoctl(fda, DRM_IOWR(0xe0, struct drm_get_cap), &(struct drm_get_cap){0});
    if (getenv("KMS_TEST_REPORT") && system(getenv("KMS_TEST_REPORT")) != 0)
        CHECK(0, "the session's report can be asked for");

    /* Last: chameleon-kernel goes away (its pid from the card socket). */
    struct sockaddr_un kaddr = {.sun_family = AF_UNIX};
    snprintf(kaddr.sun_path, sizeof kaddr.sun_path, "%s/chameleon-card", getenv("XDG_RUNTIME_DIR"));
    int ks = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    struct ucred cred = {0};
    socklen_t clen = sizeof cred;
    int got = connect(ks, (struct sockaddr *)&kaddr, sizeof kaddr) == 0 &&
              getsockopt(ks, SOL_SOCKET, SO_PEERCRED, &cred, &clen) == 0 && cred.pid > 0;
    close(ks);
    if (got)
        kill(cred.pid, SIGKILL);
    usleep(100000);
    struct pollfd pfd = {fda, POLLIN, 0};
    CHECK(got && drmModeGetResources(fda) == NULL && errno == ENODEV,
          "chameleon-kernel gone: the card answers ENODEV, as an unplugged device");
    CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLHUP), "...and its event pipe hangs up");
    close(dmabuf2);
    gbm_bo_destroy(bo2);
    gbm_device_destroy(gbm2);
    close(fda);

    printf("\n%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
