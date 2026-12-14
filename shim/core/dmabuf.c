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
 * A kernel decides what a job waits for when the job is submitted. A program
 * here asks when it first touches the buffer and gives its fence only when it
 * submits, so two programs could both touch the buffer before either has
 * submitted, and their work would run at once. So each job says it is coming
 * (DMABUF_BEGIN, a mark) and goes (DMABUF_END, with its fence): a job that
 * conflicts with an earlier mark still open (a writer with anyone, a reader
 * with a writer) waits until that one is ended, which puts the jobs in the
 * order the kernel's submission would. Only earlier marks count, so two jobs
 * never wait for each other; a mark left open for MARK_LIFE_NS is dropped.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <time.h>

#include "cham_shim.h"
#include "internal.h"

/* A fence that has signalled, for a buffer with nothing pending
 * (dma_fence_get_stub()): the first one seen to signal is kept. */
static int g_stub = -1;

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
#ifdef CHAM_HOST_TEST
    if (g_stub < 0)
        g_stub = eventfd(1, EFD_CLOEXEC); /* the host tests' kind of fence: readable = signalled */
#endif
    return g_stub >= 0 ? fcntl(g_stub, F_DUPFD_CLOEXEC, 0) : -1;
}

int fence_stub_locked(void) { return stub_locked(); }
void fence_retire_locked(int fd) { retire_locked(fd); }

/* One fence for both (sync_file_merge), or -1. */
static int merge(int a, int b)
{
    struct sync_merge_data m = {.name = "chameleon", .fd2 = b};
    return ioctl(a, SYNC_IOC_MERGE, &m) == 0 ? m.fence : -1;
}

/* ---- marks: jobs that have touched a buffer and not yet submitted ---- */

#define MARK_LIFE_NS 250000000ull
#define MARK_IDS 0x1fffffu /* what fits in a request's argument */

struct mark {
    unsigned id;
    uint64_t seq, born;
    dev_t dev;
    ino_t ino;
    int write;
    pid_t pid;
    int efd; /* signalled when the mark ends, made when someone waits; -1 */
    struct mark *next;
};
static struct mark *g_marks;
static uint64_t g_seq;
static unsigned g_marks_expired;

static void mark_end_locked(struct mark **p)
{
    struct mark *m = *p;
    *p = m->next;
    if (m->efd >= 0) {
        uint64_t one = 1;
        ssize_t n = write(m->efd, &one, sizeof one); /* readable now: the waiters ask again */
        (void)n;
        close(m->efd);
    }
    free(m);
}

static void marks_expire_locked(uint64_t now)
{
    for (struct mark **p = &g_marks; *p;) {
        if (now - (*p)->born > MARK_LIFE_NS) {
            if (!g_marks_expired++)
                cham_log("dmabuf: a program touched a shared buffer and gave no fence for %llu ms; "
                         "its job is no longer waited for",
                         (unsigned long long)(MARK_LIFE_NS / 1000000));
            mark_end_locked(p);
        } else {
            p = &(*p)->next;
        }
    }
}

static struct mark **mark_find_locked(unsigned id)
{
    struct mark **p;
    for (p = &g_marks; *p; p = &(*p)->next)
        if ((*p)->id == id)
            return p;
    return NULL;
}

void dmabuf_caller_gone(pid_t pid)
{
    pthread_mutex_lock(&g_lock);
    for (struct mark **p = &g_marks; *p;)
        if ((*p)->pid == pid)
            mark_end_locked(p);
        else
            p = &(*p)->next;
    pthread_mutex_unlock(&g_lock);
}

/* DMABUF_BEGIN: the mark `id` (0: a new one) of a job that reads or writes the
 * buffer. If an earlier open mark conflicts, *out = an fd that becomes
 * readable when that one ends, and the answer has bit 32 set; else *out =
 * the fence to wait for, as EXPORT_SYNC_FILE gives it (-1: none). */
static int64_t begin_locked(dev_t dev, ino_t ino, unsigned arg, int w, int r, int *out)
{
    unsigned flags = arg & DMA_BUF_SYNC_RW, id = arg >> 3;
    int write_ = (flags & DMA_BUF_SYNC_WRITE) != 0;
    if (!flags)
        return -EINVAL;
    marks_expire_locked(now_ns());
    struct mark **p = id ? mark_find_locked(id) : NULL, *m = p ? *p : NULL;
    if (m && (m->dev != dev || m->ino != ino))
        return -EINVAL;
    if (!m) {
        if (!(m = calloc(1, sizeof *m)))
            return -ENOMEM;
        m->seq = ++g_seq;
        m->id = (unsigned)(m->seq % MARK_IDS) + 1;
        m->born = now_ns();
        m->dev = dev;
        m->ino = ino;
        m->pid = card_caller_pid();
        m->efd = -1;
        m->next = g_marks;
        g_marks = m;
    }
    m->write |= write_;
    if (!(arg & 4)) /* not given up waiting */
        for (struct mark *n = g_marks; n; n = n->next) {
            if (n == m || n->dev != dev || n->ino != ino || n->seq > m->seq || !(m->write || n->write))
                continue;
            if (n->efd < 0)
                n->efd = eventfd(0, EFD_CLOEXEC);
            *out = n->efd >= 0 ? fcntl(n->efd, F_DUPFD_CLOEXEC, 0) : -1;
            if (*out >= 0)
                return (int64_t)m->id | (int64_t)1 << 32;
        }
    if (!m->write)
        r = -1;
    if (w >= 0 && r >= 0 && (*out = merge(w, r)) >= 0)
        ;
    else if (w >= 0 || r >= 0)
        *out = fcntl(w >= 0 ? w : r, F_DUPFD_CLOEXEC, 0);
    return m->id;
}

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

int64_t dmabuf_sync(dev_t dev, ino_t ino, int op, unsigned arg, int fence, int *out)
{
    *out = -1;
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
        else
            *out = stub_locked();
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
    case DMABUF_BEGIN:
        ret = begin_locked(dev, ino, arg, w, r, out);
        bo->watched = 1;
        break;
    case DMABUF_END: {
        /* the job's fence (if any), then its mark goes */
        unsigned flags = arg & DMA_BUF_SYNC_RW;
        struct mark **p = mark_find_locked(arg >> 3);
        if (!flags || (fence >= 0 && !is_sync_file(fence))) {
            ret = -EINVAL;
            break;
        }
        if (fence >= 0) {
            add_locked(&bo->fence[flags & DMA_BUF_SYNC_WRITE ? 0 : 1], fence);
            fence = -1;
        }
        if (p && (*p)->dev == dev && (*p)->ino == ino)
            mark_end_locked(p);
        break;
    }
    case DMABUF_WRITE:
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
