/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The card's open files, served to every process of the session by
 * chameleon-kernel, as the kernel serves /dev/dri/card0.
 *
 * libchameleon.so (interpose.c) answers open/fstat/ioctl on the card node
 * by asking here, over $XDG_RUNTIME_DIR/chameleon-card: one SOCK_SEQPACKET
 * connection per process, one request at a time (the protocol is in
 * internal.h). OPEN makes a file of the card's primary node or of its
 * render node with kms.c's per-file state, and a pipe:
 * the program gets the read end and reads DRM events from it, the service
 * keeps the write end. Once every copy of the read end is closed (in any
 * process, even a dead one) the write end reports POLLERR and the file is
 * released, as the kernel releases a file on its last close.
 *
 * An ioctl travels as the system call does: the file, the request number
 * and the argument's address. kms.c reads and writes the caller's memory
 * with process_vm_readv/writev, the kernel's copy_from_user/copy_to_user,
 * and asks the caller for an fd it names (IN_FENCE_FD, PRIME import) or to
 * take a new one (PRIME export), the kernel's fget and fd_install. A process
 * that made itself non-dumpable can't be read; its calls get EFAULT.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include "../../common/cham_io.h"
#include "internal.h"

#define CALLBACK_TIMEOUT_MS 1000 /* the caller waits in its ioctl; only a stopped process is slower */

struct caller {
    int sock;
    pid_t pid;
    uid_t uid;
    int broken; /* a callback went unanswered: the connection is out of step */
    int sent_fd[2], sent_num[2]; /* fds that came with the request (the second ahead of it,
                                  * CARD_SEND_FD), and their numbers in the caller */
};
/* The caller of the call running on a thread. A pthread key, not __thread:
 * bionic refuses executables whose TLS segment is aligned below 64 bytes,
 * which an NDK build for API levels below 29 gives. */
static pthread_key_t g_caller_key;
static pthread_once_t g_caller_once = PTHREAD_ONCE_INIT;
static void caller_key(void) { pthread_key_create(&g_caller_key, NULL); }
static struct caller *current(void) { return pthread_getspecific(g_caller_key); }

static pthread_mutex_t g_card_lock = PTHREAD_MUTEX_INITIALIZER;
/* Held while closed files are released, so a request that checks for them
 * waits until a release another thread started is done (a closed master
 * must not still hold the master when the next request runs). */
static pthread_mutex_t g_reap_lock = PTHREAD_MUTEX_INITIALIZER;
static struct fake_fd *g_card_files; /* open files (next), each holding one ref */
static uint32_t g_next_file_id;
static int g_wake[2] = {-1, -1};     /* a file was opened: the server thread watches it too */

/* ---- the caller ---- */

pid_t card_caller_pid(void)
{
    struct caller *c = current();
    return c ? c->pid : getpid();
}

uid_t card_caller_uid(void)
{
    struct caller *c = current();
    return c ? c->uid : geteuid();
}

int card_copy_from(void *to, uint64_t from, size_t n)
{
    struct iovec local = {to, n}, remote = {(void *)(uintptr_t)from, n};
    struct caller *c = current();
    return c && process_vm_readv(c->pid, &local, 1, &remote, 1, 0) == (ssize_t)n ? 0 : -EFAULT;
}

int card_copy_to(uint64_t to, const void *from, size_t n)
{
    struct iovec local = {(void *)from, n}, remote = {(void *)(uintptr_t)to, n};
    struct caller *c = current();
    return c && process_vm_writev(c->pid, &local, 1, &remote, 1, 0) == (ssize_t)n ? 0 : -EFAULT;
}

/* The caller's answer to a callback, CARD_FD; fd_out gets a passed fd. */
static int callback_answer(struct caller *c, struct cham_msg *m, int *fd_out)
{
    struct pollfd pfd = {c->sock, POLLIN, 0};
    if (poll(&pfd, 1, CALLBACK_TIMEOUT_MS) != 1 || cham_recv(c->sock, m, fd_out) != 1 || m->type != CARD_FD) {
        c->broken = 1;
        return -1;
    }
    return 0;
}

int card_fd_get(int n)
{
    struct caller *c = current();
    for (int i = 0; c && i < 2; i++)
        if (c->sent_fd[i] >= 0 && n == c->sent_num[i])
            return fcntl(c->sent_fd[i], F_DUPFD_CLOEXEC, 0); /* came with the request */
    struct cham_msg m = {CARD_GET_FD, 0, (uint64_t)(int64_t)n, 0};
    int fd = -1;
    if (!c || c->broken || cham_send(c->sock, &m, -1) != 0 || callback_answer(c, &m, &fd) != 0 ||
        (int64_t)m.a < 0 || fd < 0) {
        if (fd >= 0)
            close(fd);
        return -EBADF;
    }
    return fd;
}

int card_fd_install(int fd, int cloexec)
{
    struct caller *c = current();
    struct cham_msg m = {CARD_PUT_FD, 0, (uint64_t)(cloexec != 0), 0};
    int unused = -1;
    int failed = !c || c->broken || cham_send(c->sock, &m, fd) != 0 || callback_answer(c, &m, &unused) != 0;
    if (unused >= 0)
        close(unused);
    return failed ? -EMFILE : (int)(int64_t)m.a;
}

/* ---- files ---- */

static struct fake_fd *file_get(uint32_t id)
{
    pthread_mutex_lock(&g_card_lock);
    struct fake_fd *f = g_card_files;
    while (f && f->id != id)
        f = f->next;
    if (f)
        f->refs++;
    pthread_mutex_unlock(&g_card_lock);
    return f;
}

static void file_put(struct fake_fd *f)
{
    pthread_mutex_lock(&g_card_lock);
    int last = --f->refs == 0;
    pthread_mutex_unlock(&g_card_lock);
    if (!last)
        return;
    kms_file_close(f);
    close(f->event_wfd);
    free(f);
}

/* Releases the files whose read ends are all closed. Run before every
 * request too, so a program's close() comes before its next call here, as
 * with the kernel's last close. */
static void reap_closed(void)
{
    struct fake_fd *dead = NULL;
    pthread_mutex_lock(&g_reap_lock);
    pthread_mutex_lock(&g_card_lock);
    for (struct fake_fd **q = &g_card_files; *q;) {
        struct pollfd p[64]; /* asked about in one go: this runs before every request */
        nfds_t n = 0;
        for (struct fake_fd *f = *q; f && n < sizeof p / sizeof p[0]; f = f->next)
            p[n++] = (struct pollfd){f->event_wfd, 0, 0};
        int any = poll(p, n, 0) > 0;
        for (nfds_t i = 0; i < n; i++) {
            if (any && (p[i].revents & POLLERR)) {
                struct fake_fd *f = *q;
                *q = f->next;
                f->next = dead;
                dead = f;
            } else {
                q = &(*q)->next;
            }
        }
    }
    pthread_mutex_unlock(&g_card_lock);
    while (dead) {
        struct fake_fd *f = dead;
        dead = f->next;
        file_put(f); /* now, or when the call in progress ends, as the kernel's last fput */
    }
    pthread_mutex_unlock(&g_reap_lock);
}

/* A file's pipe and record, in the list; kms.c doesn't know it yet. */
static struct fake_fd *file_make(pid_t pid, int render, int *read_end)
{
    int p[2];
    struct stat st;
    if (pipe2(p, O_CLOEXEC | O_NONBLOCK) != 0)
        return NULL;
    if (fcntl(p[0], F_SETPIPE_SZ, CHAM_CARD_PIPE_SIZE) != CHAM_CARD_PIPE_SIZE)
        cham_log("card: cannot make the event pipe one page: passed copies won't be recognised");
    struct fake_fd *f = calloc(1, sizeof *f);
    if (!f || fstat(p[0], &st) != 0) {
        free(f);
        close(p[0]);
        close(p[1]);
        return NULL;
    }
    f->dev = st.st_dev;
    f->ino = st.st_ino;
    f->event_wfd = p[1];
    f->pid = pid;
    f->render = render;
    f->refs = 1;
    pthread_mutex_lock(&g_card_lock);
    f->id = ++g_next_file_id;
    f->next = g_card_files;
    g_card_files = f;
    pthread_mutex_unlock(&g_card_lock);
    if (write(g_wake[1], "", 1) < 0 && errno != EAGAIN)
        cham_log("card: cannot wake the server thread: %s", strerror(errno));
    *read_end = p[0];
    return f;
}

struct fake_fd *card_file_new(int *read_end)
{
    struct caller *c = current();
    return file_make(c ? c->pid : 0, 0, read_end);
}

static int64_t file_open(struct caller *c, int render, int *read_end)
{
    kms_init_once(); /* the first open waits for the app, as the card's driver probing a panel */
    struct fake_fd *f = file_make(c->pid, render, read_end);
    if (!f)
        return -ENOMEM;
    kms_file_open(f);

    char comm[32] = "?", path[64];
    snprintf(path, sizeof path, "/proc/%d/comm", (int)c->pid);
    FILE *fp = fopen(path, "re");
    if (fp) {
        if (fgets(comm, sizeof comm, fp))
            comm[strcspn(comm, "\n")] = 0;
        fclose(fp);
    }
    cham_info("%s (pid %d) opened the %s%s", comm, (int)c->pid, render ? "render node" : "card",
              f->master ? ", DRM master" : "");
    return CARD_FILE(f->id, render);
}

/* Which open file `fd` (a copy of a read end) is. */
static int64_t file_attach(int fd)
{
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode))
        return -EBADF;
    int64_t ret = -EBADF;
    pthread_mutex_lock(&g_card_lock);
    for (struct fake_fd *f = g_card_files; f; f = f->next)
        if (f->dev == st.st_dev && f->ino == st.st_ino)
            ret = CARD_FILE(f->id, f->render);
    pthread_mutex_unlock(&g_card_lock);
    return ret;
}

/* ---- connections ---- */

static int answer(struct caller *c, int64_t ret, int fd)
{
    struct cham_msg m = {CARD_DONE, 0, (uint64_t)ret, 0};
    return cham_send(c->sock, &m, fd);
}

struct cham_bo *card_session_buffer(int fd)
{
    return ahb_bo_for_fd(fd);
}

static void handle(struct caller *c, const struct cham_msg *m, int fd)
{
    switch (m->type) {
    case CARD_OPEN: {
        int read_end = -1;
        int64_t ret = file_open(c, m->a == 1, &read_end);
        answer(c, ret, read_end);
        if (read_end >= 0)
            close(read_end); /* the program's from now on */
        break;
    }
    case CARD_ATTACH:
        answer(c, file_attach(fd), -1);
        break;
    case CARD_IOCTL: {
        struct fake_fd *f = file_get(m->id);
        int ret = -EBADF;
        if (f) {
            c->sent_fd[0] = fd; /* an fd of the caller's this call names (IN_FENCE_FD) */
            c->sent_num[0] = (int)(m->a >> 32) - 1;
            ret = kms_ioctl(f, (unsigned int)m->a, (void *)(uintptr_t)m->b);
            c->sent_fd[0] = -1;
            file_put(f);
        }
        answer(c, ret, -1);
        break;
    }
    case CARD_IMPORT: {
        AHardwareBuffer *b = ahb_recv(c->sock); /* read it whatever happens next */
        struct fake_fd *f = file_get(m->id);
        struct cham_bo *bo = f && b ? ahb_import(b, (uint32_t)m->a, fd) : NULL;
        if (!bo && b && !f)
            ahb_release(b);
        uint32_t handle = bo ? kms_gem_import(f, bo) : 0;
        if (bo)
            cham_bo_unref(bo); /* the handle holds it */
        if (f)
            file_put(f);
        answer(c, handle ? (int64_t)handle : !f ? -EBADF : -EINVAL, -1);
        break;
    }
    case CARD_BUFFER_AHB: {
        struct cham_bo *bo = card_session_buffer(fd);
        if (!bo)
            answer(c, -ENOENT, -1);
        else if (answer(c, 1, -1) != 0 || bo_send(bo, c->sock) != 0)
            c->broken = 1;
        if (bo)
            cham_bo_unref(bo);
        break;
    }
    case CARD_WAYLAND: {
        char path[sizeof(((struct sockaddr_un *)0)->sun_path) + 1];
        ssize_t n = recv(c->sock, path, sizeof path - 1, 0);
        path[n > 0 ? n : 0] = 0;
        if (path[0] == '/')
            input_note_socket(c->pid, path);
        break;
    }
    case CARD_MMAP: {
        struct fake_fd *f = file_get(m->id);
        int mem = -1;
        int ret = f ? kms_mmap(f, m->a, m->b, &mem) : -EBADF;
        if (f)
            file_put(f);
        answer(c, ret, mem);
        if (mem >= 0)
            close(mem);
        break;
    }
    case CARD_DMABUF: {
        int out = -1;
        int fence = fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1; /* ours to keep */
        int64_t ret = dmabuf_sync((dev_t)m->a, (ino_t)m->b, (int)(m->id & 0xff), m->id >> 8, fence, &out);
        answer(c, ret, out);
        if (out >= 0)
            close(out);
        break;
    }
    case CARD_MAILBOX: {
        int box = dmabuf_mailbox();
        answer(c, box >= 0 ? 0 : -EMFILE, box);
        break;
    }
    case CARD_REPORT: {
        /* a file, not a pipe: the report is longer than a pipe holds */
        int mem = (int)syscall(__NR_memfd_create, "chameleon-report", 1u /* MFD_CLOEXEC */);
        FILE *out = mem >= 0 ? fdopen(dup(mem), "w") : NULL;
        if (out) {
            report_write(out);
            fclose(out);
            lseek(mem, 0, SEEK_SET);
        }
        answer(c, out ? 0 : -ENOMEM, out ? mem : -1);
        if (mem >= 0)
            close(mem);
        break;
    }
    case CARD_SEND_FD:
        if (c->sent_fd[1] >= 0)
            close(c->sent_fd[1]);
        c->sent_fd[1] = fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1;
        c->sent_num[1] = (int)(int64_t)m->a;
        return; /* for the next request */
    default:
        c->broken = 1;
    }
    if (c->sent_fd[1] >= 0)
        close(c->sent_fd[1]);
    c->sent_fd[1] = -1;
}

static void *conn_main(void *arg)
{
    struct caller c = {.sock = (int)(intptr_t)arg, .sent_fd = {-1, -1}};
    struct ucred cred;
    socklen_t len = sizeof cred;
    if (getsockopt(c.sock, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0) {
        c.pid = cred.pid;
        c.uid = cred.uid;
        pthread_setspecific(g_caller_key, &c);
        struct cham_msg m;
        int fd;
        while (!c.broken && cham_recv(c.sock, &m, &fd) == 1) {
            reap_closed();
            handle(&c, &m, fd);
            if (fd >= 0)
                close(fd);
        }
    }
    if (c.sent_fd[1] >= 0)
        close(c.sent_fd[1]);
    close(c.sock);
    return NULL;
}

/* Accepts connections and releases the files whose read ends are all closed. */
static void *server_main(void *arg)
{
    int l = (int)(intptr_t)arg;
    for (;;) {
        pthread_mutex_lock(&g_card_lock);
        int n = 2;
        for (struct fake_fd *f = g_card_files; f; f = f->next)
            n++;
        struct pollfd *p = calloc((size_t)n, sizeof *p);
        if (!p) {
            pthread_mutex_unlock(&g_card_lock);
            sleep(1);
            continue;
        }
        p[0] = (struct pollfd){l, POLLIN, 0};
        p[1] = (struct pollfd){g_wake[0], POLLIN, 0};
        int k = 2;
        for (struct fake_fd *f = g_card_files; f; f = f->next, k++)
            p[k] = (struct pollfd){f->event_wfd, 0, 0}; /* POLLERR: no reader left */
        pthread_mutex_unlock(&g_card_lock);

        if (poll(p, (nfds_t)n, -1) > 0) {
            if (p[1].revents & POLLIN) {
                char buf[64];
                while (read(g_wake[0], buf, sizeof buf) > 0) {
                }
            }
            if (p[0].revents & POLLIN) {
                int c = accept4(l, NULL, NULL, SOCK_CLOEXEC);
                pthread_t t;
                if (c >= 0 && pthread_create(&t, NULL, conn_main, (void *)(intptr_t)c) == 0)
                    pthread_detach(t);
                else if (c >= 0)
                    close(c);
            }
            for (k = 2; k < n; k++)
                if (p[k].revents & POLLERR)
                    k = n, reap_closed();
        }
        free(p);
    }
    return NULL;
}

int card_start(void)
{
    const char *dir = getenv("XDG_RUNTIME_DIR");
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (!dir || snprintf(addr.sun_path, sizeof addr.sun_path, "%s/%s", dir, CHAM_CARD_SOCKET_NAME) >=
                    (int)sizeof addr.sun_path) {
        cham_log("card: XDG_RUNTIME_DIR is missing or too long");
        return -1;
    }
    pthread_once(&g_caller_once, caller_key);
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s >= 0 && connect(s, (struct sockaddr *)&addr, sizeof addr) == 0) {
        /* One session at a time: taking the path over would leave that
         * session's programs with a card nobody new can open. */
        cham_log("card: another chameleon-kernel already serves %s", addr.sun_path);
        close(s);
        return -1;
    }
    if (s >= 0) { /* a socket can't connect twice */
        close(s);
        s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    }
    unlink(addr.sun_path); /* left by a service that is gone */
    if (s < 0 || pipe2(g_wake, O_CLOEXEC | O_NONBLOCK) != 0 ||
        bind(s, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(s, 16) != 0) {
        cham_log("card: cannot serve the card at %s: %s", addr.sun_path, strerror(errno));
        if (s >= 0)
            close(s);
        return -1;
    }
    chmod(addr.sun_path, 0600);
    pthread_t t;
    if (pthread_create(&t, NULL, server_main, (void *)(intptr_t)s) != 0)
        return -1;
    pthread_detach(t);
    return 0;
}
