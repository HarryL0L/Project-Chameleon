/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The fences of the session's buffers: what the kernel keeps in a dmabuf's
 * reservation object (dma-buf.c, dma-resv.c).
 *
 * On Linux a GPU driver attaches a fence to a buffer for each job that
 * writes or reads it, and whoever gets the buffer's dmabuf can wait for
 * them: poll() on the dmabuf, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, and
 * DMA_BUF_IOCTL_IMPORT_SYNC_FILE to add one. Android's drivers attach none,
 * and its older kernels lack the two calls, so they are kept here, per
 * buffer, and libchameleon answers the three calls from them
 * (interpose.c).
 *
 * Who draws into a buffer and hands it on gives the fence of that work
 * (DMABUF_WRITE: the session's app windows, a program handing a compositor
 * dmabufs of its own). A driver would also make the next job that reads the
 * buffer wait; nothing does that here, so the answer tells whether the
 * buffer's reader has ever asked for its fences. If not, the writer waits
 * for its work itself before it hands the buffer on, as it always did.
 *
 * A writer that has been told so once for a buffer needs no more answers: it
 * leaves its next fences in the mailbox, a socket every program writes to,
 * and goes on. Every call below empties the mailbox before it looks at a
 * buffer. A message is in the socket when its send returns, so whoever asks
 * about a frame after hearing of it finds its fence, as on Linux, where the
 * driver attaches it before the program's submit returns.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <linux/dma-buf.h>
#include <linux/sync_file.h>

#include "../../common/cham_io.h"
#include "cham_shim.h"
#include "internal.h"

/* A fence that has signalled, for a buffer with nothing pending
 * (dma_fence_get_stub()): the first one seen to signal is kept. */
static int g_stub = -1;
#define FIRST_FENCE_MS 3000

static int signalled(int fd)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    return poll(&p, 1, 0) > 0;
}

/* Done with `fd` (ours). */
static void retire_locked(int fd)
{
    if (fd < 0)
        return;
    if (g_stub < 0 && signalled(fd))
        g_stub = fd;
    else
        close(fd);
}

/* A new fd of a signalled fence, or -1 when none has been seen yet. */
static int stub_locked(void)
{
    return g_stub >= 0 ? fcntl(g_stub, F_DUPFD_CLOEXEC, 0) : -1;
}

/* The kernel makes such a fence out of nothing; here only the GPU driver can
 * make one. A program that asks before the session has drawn anything has it
 * made once, by a short-lived copy of this program (fence_first_main()), so
 * the driver isn't loaded into the service. Its fence, or -1. */
static int first_fence(void)
{
    int sv[2], fd = -1, status;
    pid_t pid;
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
        return -1;
    char *argv[] = {"chameleon-kernel", "--first-fence", NULL};
    posix_spawn_file_actions_t act;
    posix_spawn_file_actions_init(&act);
    posix_spawn_file_actions_adddup2(&act, sv[1], 0);
    int failed = posix_spawn(&pid, "/proc/self/exe", &act, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&act);
    close(sv[1]);
    if (!failed) {
        struct cham_msg m;
        struct pollfd p = {.fd = sv[0], .events = POLLIN};
        if (poll(&p, 1, FIRST_FENCE_MS) > 0 && cham_recv(sv[0], &m, &fd) != 1)
            fd = -1;
        kill(pid, SIGKILL); /* sent, given up, or stuck in the driver */
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            ;
    }
    close(sv[0]);
    if (fd >= 0 && !signalled(fd)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

/* Sees to it that there is a signalled fence, if there can be one. Returns 1
 * if it let g_lock go: what was looked up under it must be looked up again. */
int fence_first_locked(void)
{
    static pthread_mutex_t making = PTHREAD_MUTEX_INITIALIZER; /* taken before g_lock */
    static int none; /* under g_lock: the driver gives none */
    if (g_stub >= 0 || none)
        return 0;
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_lock(&making);
    pthread_mutex_lock(&g_lock);
    int needed = g_stub < 0 && !none; /* not made while we waited */
    pthread_mutex_unlock(&g_lock);
    int fd = needed ? first_fence() : -1;
    pthread_mutex_lock(&g_lock);
    retire_locked(fd);
    if (g_stub < 0 && !none) {
        none = 1;
        cham_log("fences: the GPU driver gives no fence as a file, so none can be handed out that has "
                 "signalled already, until one is seen");
    }
    pthread_mutex_unlock(&making);
    return 1;
}

int fence_stub_locked(void) { return stub_locked(); }
void fence_retire_locked(int fd) { retire_locked(fd); }

/* One fence for both (sync_file_merge), or -1. */
static int merge(int a, int b)
{
    struct sync_merge_data m = {.name = "chameleon", .fd2 = b};
    return ioctl(a, SYNC_IOC_MERGE, &m) == 0 ? m.fence : -1;
}

int fence_merge(int a, int b) { return merge(a, b); }

/* What is still pending in a slot, or -1. */
static int pending_locked(int *slot)
{
    if (*slot >= 0 && signalled(*slot)) {
        retire_locked(*slot);
        *slot = -1;
    }
    return *slot;
}

/* Adds `fence` (taken over) to what the slot waits for. */
static void add_locked(int *slot, int fence)
{
    if (pending_locked(slot) >= 0) {
        int both = merge(*slot, fence);
        if (both >= 0) {
            close(*slot);
            close(fence);
            *slot = both;
            return;
        }
        close(*slot); /* can't be merged (not sync files): the newer one stands */
    }
    *slot = fence;
}

/* ---- the mailbox ---- */

/* Held from taking a message out until its fence is with its buffer: a call
 * that finds the mailbox empty must also find what was in it. Taken before
 * g_lock. */
static pthread_mutex_t g_mail_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_mail[2] = {-1, -1}; /* read, write */
static uint64_t g_left, g_answered;

int dmabuf_mailbox(void)
{
    pthread_mutex_lock(&g_mail_lock);
    if (g_mail[0] < 0 && socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, g_mail) != 0)
        g_mail[0] = g_mail[1] = -1;
    int fd = g_mail[1];
    pthread_mutex_unlock(&g_mail_lock);
    return fd;
}

static void write_fence(struct cham_bo *bo, int fence)
{
    pthread_mutex_lock(&g_lock);
    add_locked(&bo->fence[0], fence);
    pthread_mutex_unlock(&g_lock);
}

static void empty_mailbox(void)
{
    struct cham_msg m;
    int fence, r;
    pthread_mutex_lock(&g_mail_lock);
    /* What came before this call is far less than the limit, which only keeps
     * a program that never stops writing from holding the others up. */
    for (int i = 0; g_mail[0] >= 0 && i < 4096; i++) {
        r = cham_recv(g_mail[0], &m, &fence);
        if (r != 1 && r != -EPROTO)
            break;
        if (r != 1 || fence < 0)
            continue;
        struct cham_bo *bo = ahb_bo_for_dmabuf((dev_t)m.a, (ino_t)m.b);
        if (bo) {
            write_fence(bo, fence);
            cham_bo_unref(bo);
            g_left++;
        } else {
            close(fence); /* the buffer has gone */
        }
    }
    pthread_mutex_unlock(&g_mail_lock);
}

void dmabuf_report(FILE *out)
{
    pthread_mutex_lock(&g_mail_lock);
    fprintf(out, "fences of finished frames: %llu left in the mailbox, %llu given in a call that was waited for\n",
            (unsigned long long)g_left, (unsigned long long)__atomic_load_n(&g_answered, __ATOMIC_RELAXED));
    pthread_mutex_unlock(&g_mail_lock);
}

int64_t dmabuf_sync(dev_t dev, ino_t ino, int op, unsigned arg, int fence, int *out)
{
    *out = -1;
    empty_mailbox();
    struct cham_bo *bo = ahb_bo_for_dmabuf(dev, ino);
    if (!bo) {
        if (fence >= 0)
            close(fence);
        return -ENOENT;
    }
    int64_t ret = 0;
    pthread_mutex_lock(&g_lock);
    int w = pending_locked(&bo->fence[0]), r = pending_locked(&bo->fence[1]);
    switch (op) {
    case DMABUF_POLL: {
        /* dma_buf_poll: reading waits for the writers, writing for everyone. */
        unsigned ev = arg & (POLLIN | POLLOUT);
        ret = (w < 0 ? ev & POLLIN : 0) | (w < 0 && r < 0 ? ev & POLLOUT : 0);
        if ((unsigned)ret != ev)
            *out = fcntl(w >= 0 ? w : r, F_DUPFD_CLOEXEC, 0);
        bo->watched = 1;
        break;
    }
    case DMABUF_EXPORT: {
        /* dma_buf_export_sync_file: the fences a reader (DMA_BUF_SYNC_READ)
         * or a writer must wait for, as one. */
        if (!(arg & DMA_BUF_SYNC_RW) || (arg & ~(unsigned)DMA_BUF_SYNC_RW)) {
            ret = -EINVAL;
            break;
        }
        if (!(arg & DMA_BUF_SYNC_WRITE))
            r = -1;
        if (w >= 0 && r >= 0 && (*out = merge(w, r)) >= 0)
            ;
        else if (w >= 0 || r >= 0)
            *out = fcntl(w >= 0 ? w : r, F_DUPFD_CLOEXEC, 0);
        else {
            fence_first_locked(); /* `bo` is held */
            *out = stub_locked();
        }
        if (*out < 0)
            ret = -ENOTTY; /* nothing to give: as a kernel without the call */
        bo->watched = 1;
        break;
    }
    case DMABUF_IMPORT:
        /* dma_buf_import_sync_file */
        if (!(arg & DMA_BUF_SYNC_RW) || (arg & ~(unsigned)DMA_BUF_SYNC_RW) || fence < 0 || !is_sync_file(fence)) {
            ret = -EINVAL;
            break;
        }
        add_locked(&bo->fence[arg & DMA_BUF_SYNC_WRITE ? 0 : 1], fence);
        fence = -1;
        break;
    case DMABUF_WRITE:
        __atomic_add_fetch(&g_answered, 1, __ATOMIC_RELAXED);
        if (fence >= 0)
            add_locked(&bo->fence[0], fence);
        fence = -1;
        ret = bo->watched;
        break;
    default:
        ret = -EINVAL;
    }
    pthread_mutex_unlock(&g_lock);
    if (fence >= 0)
        close(fence);
    cham_bo_unref(bo);
    return ret;
}
