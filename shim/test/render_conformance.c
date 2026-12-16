/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Chameleon's render node against the real kernel's.
 *
 * The same checks run twice and print the same transcript:
 *  - on the host (default build) against Chameleon's /dev/dri/renderD128,
 *    the shared buffer from Chameleon's gbm (run with libchameleon.so
 *    preloaded);
 *  - in a real kernel (built with -DREF_KERNEL, run in the reference VM
 *    with REFVM_DRM=virtio) against virtio-gpu's, the buffer a dumb buffer
 *    of its primary node.
 * Only device-independent outcomes are printed: which ioctls a render file
 * may use (DRM_RENDER_ALLOW), its node, and PRIME sharing between files.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <linux/dma-buf.h>

/* The syncobj handle calls as Linux 7.3 has them, with a timeline point (the
 * build machine's headers may be older). */
struct handle_point {
    uint32_t handle, flags;
    int32_t fd;
    uint32_t pad;
    uint64_t point;
};
#define HANDLE_TO_FD_POINT DRM_IOWR(0xC1, struct handle_point)
#define FD_TO_HANDLE_POINT DRM_IOWR(0xC2, struct handle_point)

static void result(const char *what, int ret)
{
    printf("%-60s %s\n", what, ret == 0 ? "ok" : strerror(errno));
}

static const char *yes(int c)
{
    return c ? "yes" : "no";
}

/* A buffer of the primary node, as a dmabuf. */
#ifdef REF_KERNEL
static int shared_buffer(int card)
{
    struct drm_mode_create_dumb d = {.width = 64, .height = 64, .bpp = 32};
    struct drm_prime_handle p = {.flags = DRM_CLOEXEC, .fd = -1};
    if (ioctl(card, DRM_IOCTL_MODE_CREATE_DUMB, &d))
        return -1;
    p.handle = d.handle;
    ioctl(card, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p);
    struct drm_gem_close c = {.handle = d.handle};
    ioctl(card, DRM_IOCTL_GEM_CLOSE, &c); /* the dmabuf keeps the buffer */
    return p.fd;
}
#else
#include <gbm.h>
static int shared_buffer(int card)
{
    struct gbm_device *gbm = gbm_create_device(card);
    struct gbm_bo *bo = gbm ? gbm_bo_create(gbm, 64, 64, DRM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING) : NULL;
    return bo ? gbm_bo_get_fd(bo) : -1; /* bo and device stay: the process's */
}
#endif

static int send_fd(int s, int fd)
{
    char c = 0, buf[CMSG_SPACE(sizeof(int))];
    struct iovec io = {&c, 1};
    struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = buf, .msg_controllen = sizeof buf};
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(h), &fd, sizeof fd);
    return sendmsg(s, &m, 0) == 1 ? 0 : -1;
}

static int recv_fd(int s)
{
    char c, buf[CMSG_SPACE(sizeof(int))];
    struct iovec io = {&c, 1};
    struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = buf, .msg_controllen = sizeof buf};
    int fd = -1;
    if (recvmsg(s, &m, 0) == 1 && CMSG_FIRSTHDR(&m))
        memcpy(&fd, CMSG_DATA(CMSG_FIRSTHDR(&m)), sizeof fd);
    return fd;
}

static int import(int fd, int dmabuf, uint32_t *handle)
{
    struct drm_prime_handle p = {.fd = dmabuf};
    int ret = ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &p);
    *handle = p.handle;
    return ret;
}

int main(void)
{
    const char *path = getenv("CHAMELEON_DRM_PATH");
    int card = open(path ? path : "/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (card < 0) {
        perror("open the card");
        return 1;
    }

    printf("== node\n");
    struct stat st;
    result("stat /dev/dri/renderD128", stat("/dev/dri/renderD128", &st));
    printf("%-60s %s, %u:%u\n", "  character device / number", yes(S_ISCHR(st.st_mode)), major(st.st_rdev),
           minor(st.st_rdev));
    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    result("open", fd < 0 ? -1 : 0);
    result("fstat", fstat(fd, &st));
    printf("%-60s %s, %u:%u\n", "  character device / number", yes(S_ISCHR(st.st_mode)), major(st.st_rdev),
           minor(st.st_rdev));

    printf("== render ioctls\n");
    char name[64] = "";
    struct drm_version v = {.name = name, .name_len = sizeof name - 1};
    result("VERSION", ioctl(fd, DRM_IOCTL_VERSION, &v));
    struct drm_get_cap cap = {.capability = DRM_CAP_PRIME};
    result("GET_CAP PRIME", ioctl(fd, DRM_IOCTL_GET_CAP, &cap));
    printf("%-60s %llu\n", "  value", (unsigned long long)cap.value);
    cap = (struct drm_get_cap){.capability = DRM_CAP_TIMESTAMP_MONOTONIC};
    result("GET_CAP TIMESTAMP_MONOTONIC", ioctl(fd, DRM_IOCTL_GET_CAP, &cap));
    struct drm_gem_close gc = {.handle = 12345};
    result("GEM_CLOSE of no handle", ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc));

    printf("== ioctls render files may not use\n");
    struct drm_set_client_cap ccap = {DRM_CLIENT_CAP_ATOMIC, 1};
    result("SET_CLIENT_CAP", ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &ccap));
    struct drm_auth auth = {0};
    result("GET_MAGIC", ioctl(fd, DRM_IOCTL_GET_MAGIC, &auth));
    result("AUTH_MAGIC", ioctl(fd, DRM_IOCTL_AUTH_MAGIC, &auth));
    result("SET_MASTER", ioctl(fd, DRM_IOCTL_SET_MASTER, 0));
    result("DROP_MASTER", ioctl(fd, DRM_IOCTL_DROP_MASTER, 0));
    struct drm_unique u = {0};
    result("GET_UNIQUE", ioctl(fd, DRM_IOCTL_GET_UNIQUE, &u));
    struct drm_client client = {0};
    result("GET_CLIENT", ioctl(fd, DRM_IOCTL_GET_CLIENT, &client));
    result("GETRESOURCES", ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &(struct drm_mode_card_res){0}));
    result("GETPLANERESOURCES", ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &(struct drm_mode_get_plane_res){0}));
    result("ATOMIC", ioctl(fd, DRM_IOCTL_MODE_ATOMIC, &(struct drm_mode_atomic){0}));
    result("CREATE_DUMB", ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &(struct drm_mode_create_dumb){.width = 64, .height = 64, .bpp = 32}));
    uint32_t data = 0;
    struct drm_mode_create_blob blob = {.data = (uintptr_t)&data, .length = sizeof data};
    result("CREATEPROPBLOB", ioctl(fd, DRM_IOCTL_MODE_CREATEPROPBLOB, &blob));
    result("ADDFB2", ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &(struct drm_mode_fb_cmd2){0}));
    struct drm_gem_flink flink = {.handle = 1};
    result("GEM_FLINK", ioctl(fd, DRM_IOCTL_GEM_FLINK, &flink));
    struct drm_gem_open gopen = {.name = 1};
    result("GEM_OPEN", ioctl(fd, DRM_IOCTL_GEM_OPEN, &gopen));
    union drm_wait_vblank vbl = {.request = {.type = _DRM_VBLANK_RELATIVE}};
    result("WAIT_VBLANK", ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &vbl));

    printf("== events\n");
    struct pollfd p = {fd, POLLIN, 0};
    int polled = poll(&p, 1, 0);
    printf("%-60s %d, 0x%x\n", "poll: ready / revents", polled, p.revents);
    char buf[64];
    result("read (non-blocking)", read(fd, buf, sizeof buf) < 0 ? -1 : 0);

    printf("== sharing\n");
    int dmabuf = shared_buffer(card);
    printf("%-60s %s\n", "a buffer of the primary node as a dmabuf", yes(dmabuf >= 0));
    uint32_t h = 0, h2 = 0, h3 = 0;
    result("PRIME_FD_TO_HANDLE", import(fd, dmabuf, &h));
    result("...again", import(fd, dmabuf, &h2));
    printf("%-60s %s\n", "  the same handle", yes(h && h == h2));
    struct drm_prime_handle ex = {.handle = h, .flags = DRM_CLOEXEC | DRM_RDWR, .fd = -1};
    result("PRIME_HANDLE_TO_FD", ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ex));
    printf("%-60s %s\n", "  close-on-exec", yes(fcntl(ex.fd, F_GETFD) == FD_CLOEXEC));
    result("the export imports", import(fd, ex.fd, &h3));
    printf("%-60s %s\n", "  as the same handle", yes(h3 == h));
    struct drm_prime_handle bad_flags = {.handle = h, .flags = 0x1234, .fd = -1};
    result("PRIME_HANDLE_TO_FD with unknown flags", ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &bad_flags));
    struct drm_prime_handle no_handle = {.handle = 999, .flags = DRM_CLOEXEC, .fd = -1};
    result("PRIME_HANDLE_TO_FD of no handle", ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &no_handle));
    gc.handle = h;
    result("GEM_CLOSE", ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc));
    result("GEM_CLOSE again", ioctl(fd, DRM_IOCTL_GEM_CLOSE, &gc));
    close(fd);
    close(dmabuf);
    int fd2 = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    result("a new render file imports the export once the rest is gone", import(fd2, ex.fd, &h));
    close(ex.fd);
    int pipefd[2];
    if (pipe(pipefd) != 0)
        return 1;
    result("PRIME_FD_TO_HANDLE of a pipe", import(fd2, pipefd[0], &h));
    result("PRIME_FD_TO_HANDLE of a closed fd", import(fd2, 999, &h));
    close(fd2);

    printf("== another process's buffer\n");
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return 1;
    pid_t pid = fork();
    if (pid == 0) { /* makes a buffer on the primary node, sends its dmabuf, exits */
        int c = open(path ? path : "/dev/dri/card0", O_RDWR | O_CLOEXEC);
        int d = shared_buffer(c);
        _exit(d >= 0 && send_fd(pair[1], d) == 0 ? 0 : 1);
    }
    int theirs = recv_fd(pair[0]);
    int status = -1;
    waitpid(pid, &status, 0);
    printf("%-60s %s\n", "its dmabuf arrived, the process exited", yes(theirs >= 0 && WIFEXITED(status)));
    int fd3 = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    result("PRIME_FD_TO_HANDLE on the render node", import(fd3, theirs, &h));
    struct drm_prime_handle again = {.handle = h, .flags = DRM_CLOEXEC, .fd = -1};
    result("PRIME_HANDLE_TO_FD", ioctl(fd3, DRM_IOCTL_PRIME_HANDLE_TO_FD, &again));
    struct stat a, b;
    printf("%-60s %s\n", "  the same dmabuf",
           yes(fstat(theirs, &a) == 0 && fstat(again.fd, &b) == 0 && a.st_ino == b.st_ino));
    close(again.fd);

    /* The buffer is idle: what its dmabuf says of the work pending on it. */
    printf("== the buffer's fences\n");
    struct pollfd bp = {theirs, POLLIN | POLLOUT, 0};
    polled = poll(&bp, 1, 0);
    printf("%-60s %d, 0x%x\n", "poll of the dmabuf: ready / revents", polled, bp.revents);
    struct dma_buf_export_sync_file exs = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
    result("EXPORT_SYNC_FILE for a reader", ioctl(theirs, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exs));
    struct pollfd sf = {exs.fd, POLLIN, 0};
    printf("%-60s %s\n", "  the fence has signalled", yes(poll(&sf, 1, 0) == 1));
    printf("%-60s %s\n", "  close-on-exec", yes(fcntl(exs.fd, F_GETFD) == FD_CLOEXEC));
    int done = exs.fd;
    exs.flags = DMA_BUF_SYNC_WRITE;
    result("...for a writer", ioctl(theirs, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exs));
    close(exs.fd);
    exs.flags = DMA_BUF_SYNC_RW;
    result("...for both", ioctl(theirs, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exs));
    close(exs.fd);
    exs.flags = 0;
    result("...with no flags", ioctl(theirs, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exs));
    exs.flags = 8;
    result("...with unknown flags", ioctl(theirs, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exs));
    struct dma_buf_import_sync_file ims = {.flags = DMA_BUF_SYNC_WRITE, .fd = done};
    result("IMPORT_SYNC_FILE of that fence as a writer's", ioctl(theirs, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &ims));
    ims.flags = DMA_BUF_SYNC_READ;
    result("...as a reader's", ioctl(theirs, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &ims));
    ims.flags = 0;
    result("...with no flags", ioctl(theirs, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &ims));
    ims.flags = 8;
    result("...with unknown flags", ioctl(theirs, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &ims));
    ims.flags = DMA_BUF_SYNC_WRITE;
    ims.fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    result("IMPORT_SYNC_FILE of a file that is no fence", ioctl(theirs, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &ims));
    close(ims.fd);
    ims.fd = 999;
    result("...of a closed fd", ioctl(theirs, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &ims));
    bp.revents = 0;
    polled = poll(&bp, 1, 100);
    printf("%-60s %d, 0x%x\n", "poll again, with a timeout: ready / revents", polled, bp.revents);
    close(done);
    close(theirs);
    close(fd3);

    /* Binary syncobjs (DRIVER_SYNCOBJ); the timeline calls are left out:
     * virtio-gpu has them, Chameleon's card doesn't. */
    printf("== syncobjs\n");
    fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    result("open the render node again", fd < 0 ? -1 : 0);
    cap = (struct drm_get_cap){.capability = DRM_CAP_SYNCOBJ};
    result("GET_CAP SYNCOBJ", ioctl(fd, DRM_IOCTL_GET_CAP, &cap));
    printf("%-60s %llu\n", "  value", (unsigned long long)cap.value);
    struct drm_syncobj_create c1 = {0}, c2 = {.flags = DRM_SYNCOBJ_CREATE_SIGNALED}, cbad = {.flags = 2};
    result("CREATE", ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &c1));
    result("CREATE signalled", ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &c2));
    printf("%-60s %u, %u\n", "  handles", c1.handle, c2.handle);
    result("CREATE with an unknown flag", ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &cbad));
    uint32_t hs[3] = {c1.handle, c2.handle, 99};
    struct drm_syncobj_wait w = {.handles = (uintptr_t)hs, .count_handles = 1};
    result("WAIT for one without a fence", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)&hs[1], .count_handles = 1, .first_signaled = 77};
    result("WAIT for the signalled one", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    printf("%-60s %u\n", "  first signalled", w.first_signaled);
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)hs, .count_handles = 2,
                                  .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT};
    result("WAIT for either, for submit too", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    printf("%-60s %u\n", "  first signalled", w.first_signaled);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t soon = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec + 50000000;
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)hs, .count_handles = 2, .timeout_nsec = soon,
                                  .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL};
    result("WAIT for both, for submit, 50 ms", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)hs, .count_handles = 2, .flags = 0x10};
    result("WAIT with an unknown flag", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)hs, .count_handles = 0};
    result("WAIT for none", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)hs, .count_handles = 3};
    result("WAIT naming an unknown handle", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    w = (struct drm_syncobj_wait){.handles = 16, .count_handles = 1};
    result("WAIT with a bad pointer", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));

    struct drm_syncobj_handle sh = {.handle = c2.handle, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1};
    result("HANDLE_TO_FD of the signalled one as a sync file", ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sh));
    int sync = sh.fd;
    struct pollfd sp = {sync, POLLIN, 0};
    printf("%-60s %s\n", "  the fence has signalled", yes(poll(&sp, 1, 0) == 1));
    printf("%-60s %s\n", "  close-on-exec", yes(fcntl(sync, F_GETFD) == FD_CLOEXEC));
    sh = (struct drm_syncobj_handle){.handle = c1.handle, .flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE, .fd = -1};
    result("...of one without a fence", ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sh));
    sh.handle = 99;
    result("...of an unknown handle", ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sh));
    sh.flags = 0;
    result("HANDLE_TO_FD of an unknown handle", ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sh));
    sh = (struct drm_syncobj_handle){.handle = c2.handle, .flags = 5};
    result("...with unknown flags", ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sh));
    sh = (struct drm_syncobj_handle){.handle = c2.handle, .flags = 3, .fd = -1};
    result("...as a sync file of a timeline, by the older, shorter call", ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sh));
    close(sh.fd);
    struct handle_point hp = {.handle = c2.handle, .flags = 3, .fd = -1};
    result("...as a sync file of a timeline's point 0", ioctl(fd, HANDLE_TO_FD_POINT, &hp));
    close(hp.fd);
    hp = (struct handle_point){.handle = c2.handle, .flags = 3, .fd = -1, .point = 5};
    result("...of point 5, which it has not", ioctl(fd, HANDLE_TO_FD_POINT, &hp));
    hp = (struct handle_point){.handle = c2.handle, .flags = 1, .fd = -1, .point = 5};
    result("...with a point but not the timeline flag", ioctl(fd, HANDLE_TO_FD_POINT, &hp));
    close(hp.fd);
    hp = (struct handle_point){.handle = c2.handle, .fd = -1, .point = 5};
    result("HANDLE_TO_FD with a point", ioctl(fd, HANDLE_TO_FD_POINT, &hp));
    hp = (struct handle_point){.handle = c2.handle, .flags = 2, .fd = -1, .point = 5};
    result("...with a point and the timeline flag", ioctl(fd, HANDLE_TO_FD_POINT, &hp));
    sh = (struct drm_syncobj_handle){.handle = c2.handle, .pad = 1};
    result("...with padding set", ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sh));

    sh = (struct drm_syncobj_handle){.handle = c1.handle, .flags = DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE, .fd = sync};
    result("FD_TO_HANDLE: that sync file into the other", ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &sh));
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)hs, .count_handles = 2, .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL};
    result("  WAIT for both now", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    sh.handle = 99;
    result("...into an unknown handle", ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &sh));
    sh.handle = c1.handle;
    sh.fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    result("...of a file that is no fence", ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &sh));
    sh.flags = 0;
    result("FD_TO_HANDLE of a file that is no syncobj", ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &sh));
    close(sh.fd);
    sh.fd = 999;
    result("...of a closed fd", ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &sh));
    sh.flags = 4;
    result("...with unknown flags", ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &sh));
    hp = (struct handle_point){.handle = c1.handle, .flags = 3, .fd = sync, .point = 5};
    result("FD_TO_HANDLE: the sync file in as a timeline's point 5", ioctl(fd, FD_TO_HANDLE_POINT, &hp));
    hp = (struct handle_point){.handle = c1.handle, .flags = 3, .fd = -1, .point = 5};
    result("  point 5 out as a sync file", ioctl(fd, HANDLE_TO_FD_POINT, &hp));
    close(hp.fd);
    hp = (struct handle_point){.handle = c1.handle, .flags = 3, .fd = -1, .point = 3};
    result("  point 3", ioctl(fd, HANDLE_TO_FD_POINT, &hp));
    close(hp.fd);
    hp = (struct handle_point){.handle = c1.handle, .flags = 3, .fd = -1, .point = 6};
    result("  point 6", ioctl(fd, HANDLE_TO_FD_POINT, &hp));
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)hs, .count_handles = 2, .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL};
    result("  WAIT for both", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    hp = (struct handle_point){.handle = c1.handle, .flags = 3, .fd = sync, .point = 2};
    result("...in again as point 2, an earlier one", ioctl(fd, FD_TO_HANDLE_POINT, &hp));
    hp = (struct handle_point){.handle = c1.handle, .flags = 3, .fd = -1, .point = 5};
    result("  point 5 out", ioctl(fd, HANDLE_TO_FD_POINT, &hp));
    close(hp.fd);
    hp = (struct handle_point){.handle = c1.handle, .flags = 1, .fd = sync};
    result("...in again with no point", ioctl(fd, FD_TO_HANDLE_POINT, &hp));
    hp = (struct handle_point){.handle = c1.handle, .flags = 3, .fd = -1, .point = 5};
    result("  point 5 out", ioctl(fd, HANDLE_TO_FD_POINT, &hp));
    hp = (struct handle_point){.handle = c1.handle, .flags = 1, .fd = sync, .point = 5};
    result("...in with a point but not the timeline flag", ioctl(fd, FD_TO_HANDLE_POINT, &hp));
    hp = (struct handle_point){.fd = sync, .point = 5};
    result("FD_TO_HANDLE with a point", ioctl(fd, FD_TO_HANDLE_POINT, &hp));
    close(sync);

    sh = (struct drm_syncobj_handle){.handle = c2.handle, .fd = -1};
    result("HANDLE_TO_FD of the signalled one", ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sh));
    int sofile = sh.fd;
    printf("%-60s %s\n", "  close-on-exec", yes(fcntl(sofile, F_GETFD) == FD_CLOEXEC));
    struct drm_syncobj_destroy de = {.handle = c2.handle};
    result("DESTROY it", ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &de));
    result("DESTROY it again", ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &de));
    sh = (struct drm_syncobj_handle){.fd = sofile};
    result("FD_TO_HANDLE of its file", ioctl(fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &sh));
    printf("%-60s %u\n", "  handle (the lowest free)", sh.handle);
    uint32_t back = sh.handle;
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)&back, .count_handles = 1};
    result("  WAIT for it: still signalled", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    de = (struct drm_syncobj_destroy){.handle = back, .pad = 1};
    result("DESTROY with padding set", ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &de));

    struct drm_syncobj_array ar = {.handles = (uintptr_t)hs, .count_handles = 1};
    result("RESET", ioctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &ar));
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)hs, .count_handles = 1};
    result("  WAIT for it: no fence", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    result("SIGNAL", ioctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &ar));
    result("  WAIT for it", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    ar.count_handles = 0;
    result("RESET of none", ioctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &ar));
    result("SIGNAL of none", ioctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &ar));
    ar = (struct drm_syncobj_array){.handles = (uintptr_t)hs, .count_handles = 3};
    result("RESET naming an unknown handle", ioctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &ar));
    ar = (struct drm_syncobj_array){.handles = (uintptr_t)hs, .count_handles = 1, .pad = 1};
    result("SIGNAL with padding set", ioctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &ar));

    /* Another process takes the syncobj by its file and signals it while
     * this one waits for a fence to be submitted. */
    ar = (struct drm_syncobj_array){.handles = (uintptr_t)hs, .count_handles = 1};
    ioctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &ar);
    sh = (struct drm_syncobj_handle){.handle = c1.handle, .fd = -1};
    ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &sh);
    int shared = sh.fd;
    pid_t kid = fork();
    if (kid == 0) {
        usleep(100000);
        int other = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        struct drm_syncobj_handle k = {.fd = shared};
        int ok = other >= 0 && ioctl(other, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &k) == 0;
        struct drm_syncobj_array ka = {.handles = (uintptr_t)&k.handle, .count_handles = 1};
        _exit(ok && ioctl(other, DRM_IOCTL_SYNCOBJ_SIGNAL, &ka) == 0 ? 0 : 1);
    }
    clock_gettime(CLOCK_MONOTONIC, &now);
    w = (struct drm_syncobj_wait){.handles = (uintptr_t)hs, .count_handles = 1,
                                  .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT,
                                  .timeout_nsec = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec + 3000000000};
    result("WAIT for submit while another process signals it", ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w));
    status = 1;
    waitpid(kid, &status, 0);
    printf("%-60s %s\n", "  the other process took it and signalled it", yes(WIFEXITED(status) && WEXITSTATUS(status) == 0));
    close(shared);
    return 0;
}
