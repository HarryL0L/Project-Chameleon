/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The card's sync objects (drm_syncobj.c, a DRIVER_SYNCOBJ driver's).
 *
 * A syncobj holds at most one fence; a file names it by a handle, and it
 * travels between processes as a file (HANDLE_TO_FD / FD_TO_HANDLE) or
 * gives and takes its fence as a sync file. Compositors check
 * DRM_CAP_SYNCOBJ before they hand their render fence to the card
 * (IN_FENCE_FD) instead of waiting for it themselves.
 *
 * The fence is an Android sync file the service keeps a copy of. A
 * syncobj signalled by CREATE_SIGNALED or SIGNAL gets a fence seen to have
 * signalled (dmabuf.c keeps one); until the session has seen one it is
 * marked signalled without a fence, which a wait takes as signalled and
 * an export can't hand out. The file a syncobj travels as is a memfd
 * that stands for the kernel's syncobj file; a syncobj lives while a
 * handle names it or such a file is open anywhere.
 *
 * Timeline syncobjs (points, TRANSFER, TIMELINE_WAIT/SIGNAL, QUERY,
 * EVENTFD) are not served: DRM_CAP_SYNCOBJ_TIMELINE stays 0 and those
 * calls answer as a driver without DRIVER_SYNCOBJ_TIMELINE (kms.c).
 *
 * Everything here runs under g_lock (a card request's); it is let go
 * while a caller's fd is fetched or given and while WAIT waits.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <drm.h>

#include "cham_shim.h"
#include "internal.h"

struct syncobj {
    struct syncobj *next;
    int refs;      /* handles naming it, and waits in progress */
    int fence;     /* ours, or -1 */
    int signalled; /* signalled, with no fence to show for it (fence -1) */
    uint64_t point; /* the fence came in as this point of a timeline; 0: it did not */
    int file;      /* the memfd it travels as, -1 until HANDLE_TO_FD */
    dev_t dev;
    ino_t ino;
};
static struct syncobj *g_syncobjs;

static int fence_signalled(int fd)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    return poll(&p, 1, 0) > 0;
}

static void set_fence(struct syncobj *s, int fence)
{
    if (s->fence >= 0)
        fence_retire_locked(s->fence);
    s->fence = fence;
    s->signalled = 0;
    s->point = 0;
}

/* drm_syncobj_assign_null_handle: an already signalled fence. */
static void signal_now(struct syncobj *s)
{
    set_fence(s, fence_stub_locked());
    s->signalled = s->fence < 0;
}

static void free_it(struct syncobj *s)
{
    for (struct syncobj **p = &g_syncobjs; *p; p = &(*p)->next) {
        if (*p == s) {
            *p = s->next;
            break;
        }
    }
    set_fence(s, -1);
    if (s->file >= 0)
        close(s->file);
    free(s);
}

/* Frees a syncobj nothing names any more: no handle, no wait, and its file
 * (if it was handed out) open nowhere but here. */
static void maybe_free(struct syncobj *s)
{
    if (s->refs == 0 && (s->file < 0 || fd_holders(s->dev, s->ino) <= 1))
        free_it(s);
}

static void reap_locked(void)
{
    for (struct syncobj *s = g_syncobjs, *next; s; s = next) {
        next = s->next;
        if (s->refs == 0)
            maybe_free(s);
    }
}

static struct syncobj *find(const struct fake_fd *f, uint32_t handle)
{
    for (int i = 0; handle && i < f->nsyncobjs; i++)
        if (f->syncobjs[i].handle == handle)
            return f->syncobjs[i].so;
    return NULL;
}

/* A new handle for `s` in the file: the lowest free number from 1, as the
 * kernel's idr. 0 if there is no memory. */
static uint32_t new_handle(struct fake_fd *f, struct syncobj *s)
{
    uint32_t h = 1;
    for (int i = 0; i < f->nsyncobjs; i++)
        if (f->syncobjs[i].handle == h)
            h++, i = -1;
    struct syncobj_handle *t = realloc(f->syncobjs, sizeof *t * (size_t)(f->nsyncobjs + 1));
    if (!t)
        return 0;
    f->syncobjs = t;
    f->syncobjs[f->nsyncobjs++] = (struct syncobj_handle){h, s};
    s->refs++;
    return h;
}

static struct syncobj *create(void)
{
    struct syncobj *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    s->fence = s->file = -1;
    s->next = g_syncobjs;
    g_syncobjs = s;
    return s;
}

int syncobj_create(struct fake_fd *f, void *d)
{
    struct drm_syncobj_create *a = d;
    if (a->flags & ~(uint32_t)DRM_SYNCOBJ_CREATE_SIGNALED)
        return -EINVAL;
    reap_locked();
    struct syncobj *s = create();
    if (!s)
        return -ENOMEM;
    if (a->flags & DRM_SYNCOBJ_CREATE_SIGNALED)
        signal_now(s);
    a->handle = new_handle(f, s);
    if (!a->handle) {
        free_it(s);
        return -ENOMEM;
    }
    return 0;
}

static int drop_handle(struct fake_fd *f, uint32_t handle)
{
    for (int i = 0; handle && i < f->nsyncobjs; i++) {
        if (f->syncobjs[i].handle == handle) {
            struct syncobj *s = f->syncobjs[i].so;
            f->syncobjs[i] = f->syncobjs[--f->nsyncobjs];
            s->refs--;
            maybe_free(s);
            return 0;
        }
    }
    return -EINVAL;
}

int syncobj_destroy(struct fake_fd *f, void *d)
{
    struct drm_syncobj_destroy *a = d;
    if (a->pad)
        return -EINVAL;
    return drop_handle(f, a->handle);
}

void syncobj_file_close_locked(struct fake_fd *f)
{
    while (f->nsyncobjs)
        drop_handle(f, f->syncobjs[0].handle);
    free(f->syncobjs);
    f->syncobjs = NULL;
}

/* Gives `fd` (ours; closed here) to the caller, close-on-exec as the
 * kernel's get_unused_fd_flags(O_CLOEXEC). */
static int give(int fd, int32_t *out)
{
    pthread_mutex_unlock(&g_lock);
    int ret = card_fd_install(fd, 1);
    pthread_mutex_lock(&g_lock);
    close(fd);
    if (ret < 0)
        return ret;
    *out = ret;
    return 0;
}

static int export_sync_file(struct fake_fd *f, struct drm_syncobj_handle *a)
{
    struct syncobj *s = find(f, a->handle);
    if (!s)
        return -ENOENT; /* drm_syncobj_find_fence */
    if (s->fence < 0 && !s->signalled)
        return -EINVAL; /* no fence */
    uint64_t point = a->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE ? a->point : 0;
    if (point > s->point)
        return -EINVAL; /* dma_fence_chain_find_seqno: no chain, or one that ends before the point */
    int fd = s->fence >= 0 ? fcntl(s->fence, F_DUPFD_CLOEXEC, 0) : fence_stub_locked();
    if (fd < 0) {
        static int logged;
        if (!logged++)
            cham_log("syncobj: no fence that has signalled has been seen yet, so a signalled syncobj "
                     "can't be exported as a sync file (ENOMEM)");
        return -ENOMEM;
    }
    return give(fd, &a->fd);
}

static int handle_to_file(struct fake_fd *f, struct drm_syncobj_handle *a)
{
    struct syncobj *s = find(f, a->handle);
    if (!s)
        return -EINVAL;
    if (s->file < 0) {
        int fd = (int)syscall(SYS_memfd_create, "syncobj_file", MFD_CLOEXEC);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) != 0) {
            if (fd >= 0)
                close(fd);
            return -ENOMEM;
        }
        s->file = fd;
        s->dev = st.st_dev;
        s->ino = st.st_ino;
    }
    int fd = fcntl(s->file, F_DUPFD_CLOEXEC, 0);
    if (fd < 0)
        return -EMFILE;
    s->refs++; /* not freed while its file is on the way */
    int ret = give(fd, &a->fd);
    s->refs--;
    maybe_free(s);
    return ret;
}

int syncobj_handle_to_fd(struct fake_fd *f, void *d)
{
    struct drm_syncobj_handle *a = d;
    if (a->pad)
        return -EINVAL;
    if (a->flags & ~(DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE | DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE))
        return -EINVAL;
    if (a->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE)
        return export_sync_file(f, a);
    if (a->point)
        return -EINVAL;
    return handle_to_file(f, a);
}

/* fget of the caller's fd `n`: ours, or -1. */
static int fetch(int n)
{
    pthread_mutex_unlock(&g_lock);
    int fd = card_fd_get(n);
    pthread_mutex_lock(&g_lock);
    return fd;
}

int syncobj_fd_to_handle(struct fake_fd *f, void *d)
{
    struct drm_syncobj_handle *a = d;
    if (a->pad)
        return -EINVAL;
    if (a->flags & ~(DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE | DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE))
        return -EINVAL;
    uint64_t point = a->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE ? a->point : 0;
    if (!(a->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE) && a->point)
        return -EINVAL;
    int fd = fetch(a->fd);
    if (a->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE) { /* drm_syncobj_import_sync_file_fence */
        if (fd < 0 || !is_sync_file(fd)) {
            if (fd >= 0)
                close(fd);
            return -EINVAL;
        }
        struct syncobj *s = find(f, a->handle);
        if (!s) {
            close(fd);
            return -ENOENT;
        }
        if (point) { /* drm_syncobj_add_point: the fence goes behind what is there */
            uint64_t was = s->point;
            int both = s->fence >= 0 && !fence_signalled(s->fence) ? fence_merge(s->fence, fd) : -1;
            if (both >= 0) {
                close(fd);
                fd = both;
            }
            set_fence(s, fd);
            s->point = point > was ? point : was; /* dma_fence_chain_init */
        } else {
            set_fence(s, fd);
        }
        return 0;
    }
    struct stat st;
    struct syncobj *s = NULL;
    if (fd >= 0 && fstat(fd, &st) == 0)
        for (s = g_syncobjs; s && !(s->file >= 0 && s->dev == st.st_dev && s->ino == st.st_ino);)
            s = s->next;
    if (fd >= 0)
        close(fd);
    if (!s)
        return -EINVAL; /* not a syncobj's file */
    a->handle = new_handle(f, s);
    reap_locked();
    return a->handle ? 0 : -ENOMEM;
}

/* drm_syncobj_array_find: the syncobjs, each with a reference. */
static int find_array(struct fake_fd *f, uint64_t user_handles, uint32_t count, struct syncobj ***out)
{
    if ((uint64_t)count * sizeof(void *) > 4u << 20)
        return -ENOMEM; /* more than kmalloc_array gives */
    uint32_t *h = malloc(sizeof *h * count);
    struct syncobj **s = malloc(sizeof *s * count);
    int ret = h && s ? 0 : -ENOMEM;
    if (!ret && card_copy_from(h, user_handles, sizeof *h * count))
        ret = -EFAULT;
    for (uint32_t i = 0; !ret && i < count; i++)
        if (!(s[i] = find(f, h[i])))
            ret = -ENOENT;
    free(h);
    if (ret) {
        free(s);
        return ret;
    }
    for (uint32_t i = 0; i < count; i++)
        s[i]->refs++;
    *out = s;
    return 0;
}

static void free_array(struct syncobj **s, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        s[i]->refs--;
        maybe_free(s[i]);
    }
    free(s);
}

static int64_t mono_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* drm_syncobj_array_wait_timeout: 0, -EINVAL (a syncobj without a fence,
 * unless WAIT_FOR_SUBMIT) or -ETIME. Each syncobj's fence is taken when
 * the wait starts; with WAIT_FOR_SUBMIT one that gets its fence meanwhile
 * is seen within 5 ms. *first: the first signalled, as the kernel sets it. */
static int wait_array(struct syncobj **s, uint32_t count, uint32_t flags, int64_t deadline_ns, uint32_t *first)
{
    int all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
    int submit = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) != 0;
    struct pollfd *p = calloc(count, sizeof *p);
    char *state = calloc(count, 1); /* 0 no fence yet, 1 waiting, 2 signalled */
    int ret = p && state ? 0 : -ENOMEM;
    uint32_t signalled = 0;
    for (uint32_t i = 0; !ret && i < count; i++) {
        p[i] = (struct pollfd){.fd = -1, .events = POLLIN};
        if (s[i]->fence < 0 && !s[i]->signalled) {
            if (!submit)
                ret = -EINVAL;
            continue;
        }
        if (s[i]->signalled || fence_signalled(s[i]->fence)) {
            state[i] = 2;
            if (signalled++ == 0)
                *first = i;
        } else {
            state[i] = 1;
            p[i].fd = fcntl(s[i]->fence, F_DUPFD_CLOEXEC, 0);
        }
    }
    while (!ret && signalled < count && !(signalled && !all)) {
        int64_t left = deadline_ns - mono_ns();
        if (deadline_ns == 0 || left <= 0) {
            ret = -ETIME;
            break;
        }
        int ms = left / 1000000 + 1 > 1000 ? 1000 : (int)(left / 1000000 + 1);
        for (uint32_t i = 0; i < count; i++)
            if (state[i] == 0 && ms > 5)
                ms = 5; /* look again for a fence submitted meanwhile */
        pthread_mutex_unlock(&g_lock);
        poll(p, count, ms);
        pthread_mutex_lock(&g_lock);
        for (uint32_t i = 0; i < count && !(signalled && !all); i++) {
            if (state[i] == 0 && (s[i]->fence >= 0 || s[i]->signalled)) {
                state[i] = 1;
                if (s[i]->fence >= 0)
                    p[i].fd = fcntl(s[i]->fence, F_DUPFD_CLOEXEC, 0);
            }
            if (state[i] == 1 && (p[i].fd < 0 || fence_signalled(p[i].fd))) {
                state[i] = 2;
                signalled++;
                if (!all)
                    *first = i;
            }
        }
    }
    for (uint32_t i = 0; p && i < count; i++)
        if (p[i].fd >= 0)
            close(p[i].fd);
    free(p);
    free(state);
    return ret;
}

int syncobj_wait(struct fake_fd *f, void *d)
{
    struct drm_syncobj_wait *a = d;
    if (a->flags & ~(uint32_t)(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE))
        return -EINVAL;
    if (a->count_handles == 0)
        return 0;
    struct syncobj **s;
    int ret = find_array(f, a->handles, a->count_handles, &s);
    if (ret)
        return ret;
    uint32_t first = ~0u;
    ret = wait_array(s, a->count_handles, a->flags, a->timeout_nsec, &first);
    if (!ret)
        a->first_signaled = first;
    free_array(s, a->count_handles);
    return ret;
}

static int each(struct fake_fd *f, void *d, int signal)
{
    struct drm_syncobj_array *a = d;
    if (a->pad || a->count_handles == 0)
        return -EINVAL;
    struct syncobj **s;
    int ret = find_array(f, a->handles, a->count_handles, &s);
    if (ret)
        return ret;
    for (uint32_t i = 0; i < a->count_handles; i++) {
        if (signal)
            signal_now(s[i]);
        else
            set_fence(s[i], -1);
    }
    free_array(s, a->count_handles);
    return 0;
}

int syncobj_reset(struct fake_fd *f, void *d) { return each(f, d, 0); }
int syncobj_signal(struct fake_fd *f, void *d) { return each(f, d, 1); }
