/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Private to libchameleon.so and chameleon-kernel. */
#ifndef CHAM_INTERNAL_H
#define CHAM_INTERNAL_H

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cham_shim.h"

/* One lock for all shim state: buffers, fake KMS objects, presenter link. */
extern pthread_mutex_t g_lock;

uint64_t now_ns(void);

/* ---- ahb.c ---- */
void bo_ref_locked(struct cham_bo *bo);
void bo_unref_locked(struct cham_bo *bo);
/* Takes every pending presenter release fence (up to max) for the caller
 * to wait on and close. */
int bo_take_release_fences_locked(int *fences, int max);
/* An AHardwareBuffer sent by another process (card.c). */
AHardwareBuffer *ahb_recv(int sock);
/* The bo for a buffer another process sent (card.c), one per buffer however
 * often it arrives (matched by dmabuf). Takes over `b`'s reference; returns
 * the bo with a reference for the caller, or NULL. It stays while its
 * dmabuf is held anywhere, as a GEM object. */
/* `file` (not taken over; -1 none) is the file the buffer goes by where the
 * kernel's dmabufs can't be told apart (see ahb.c). */
struct cham_bo *ahb_import(AHardwareBuffer *b, uint32_t format, int file);
/* The known bo whose dmabuf `fd` is, with a reference for the caller, or NULL. */
struct cham_bo *ahb_bo_for_fd(int fd);
struct cham_bo *ahb_bo_for_dmabuf(dev_t dev, ino_t ino); /* the same, by the dmabuf's identity */
/* The device number every dmabuf's stat() gives (they share a filesystem);
 * 0 until this process has had a buffer. */
extern dev_t g_dmabuf_dev;
#ifdef CHAM_HOST_TEST
/* The tests' stand-in for a kernel before 5.3, whose dmabufs all share one
 * inode: with CHAM_TEST_SHARED_INO set, the stand-in buffers' files do. */
static inline void ahb_test_shared_ino(int fd, struct stat *st)
{
    char path[64], link[64];
    if (!getenv("CHAM_TEST_SHARED_INO"))
        return;
    snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(path, link, sizeof link - 1);
    if (n > 0 && (link[n] = 0, strncmp(link, "/memfd:fake-ahb", 15) == 0)) {
        st->st_dev = 0xd;
        st->st_ino = 4242;
    }
}
#endif
int ahb_is_dmabuf(int fd); /* a dmabuf at all (as /proc names it) */
void ahb_acquire(AHardwareBuffer *b);
void ahb_release(AHardwareBuffer *b);
uint32_t ahb_drm_format(const AHardwareBuffer *b); /* 0 if gbm couldn't have made it */
int ahb_dmabuf_identity(const AHardwareBuffer *b, dev_t *dev, ino_t *ino);
/* AHardwareBuffer_sendHandleToUnixSocket (the presenter link). */
int ahb_send(const AHardwareBuffer *b, int sock);
/* The bo's AHardwareBuffer, as ahb_send (to chameleon-kernel). */
int bo_send(const struct cham_bo *bo, int sock);
/* A dumb buffer (kms.c): zeroed shared memory the program maps through the
 * card (its `offset` there) and draws into. A GEM object without an
 * AHardwareBuffer: what goes on screen is a framebuffer's copy of it. */
struct cham_dumb {
    int fd;
    uint8_t *mem;
    uint64_t size, offset;
};
/* With one reference; NULL if there is no memory for it. Called with g_lock held. */
struct cham_bo *bo_new_dumb(uint64_t size);
/* The dumb buffer whose memory `fd` is (what PRIME handed out), with a
 * reference; NULL if none. Such a buffer is kept while its file is open in
 * any process, also with no handle left. Takes g_lock itself. */
struct cham_bo *bo_dumb_for_fd(int fd);
/* How many fds of the file (dev, ino) are open in the processes that can be looked into. */
int fd_holders(dev_t dev, ino_t ino);

/* ---- link.c: connection to the presenter app ---- */
void link_start(void);
/* Blocks until the presenter reported a surface size, or the timeout; the
 * window's size is 0x0 from an app that doesn't report it. */
int link_wait_config(uint32_t *width, uint32_t *height, uint32_t *refresh_mhz, uint32_t *win_width,
                     uint32_t *win_height, int timeout_ms);
/* Shows `bo` (acquire fence borrowed, may be -1); NULL leaves the frame on
 * screen as it is (only the cursor changed). Returns 1 if the presenter will
 * answer with FRAME_DONE for `frame`, 0 if nothing is on screen. */
int link_present_locked(struct cham_bo *bo, int in_fence, uint64_t frame);
/* The app shows a cursor plane (it said so in its first CONFIG), unless
 * CHAMELEON_CURSOR_PLANE=0/1 says otherwise. */
int link_app_cursor(void);
/* The cursor plane as committed, shown with the next present: bo NULL hides
 * it; new_image: its FB_ID was set (copy it again). Takes over fence. */
struct link_cursor {
    struct cham_bo *bo;
    int new_image;
    int32_t x, y;               /* top left on the screen */
    uint32_t src_x, src_y, w, h; /* the part of the buffer shown, pixels */
    int fence;
};
void link_cursor_locked(const struct link_cursor *c);
/* The primary plane as committed, for the next presents: plain if its whole
 * buffer is the whole screen; else the part of the buffer shown (pixels) and
 * where it goes on the screen, clipped to it (w or h 0: nothing), the rest
 * black. */
struct link_plane {
    int plain;
    uint32_t crtc_w, crtc_h;
    uint32_t src_x, src_y, src_w, src_h;
    uint32_t dst_x, dst_y, dst_w, dst_h;
};
void link_plane_locked(const struct link_plane *p);
/* The app shows a plane that isn't the whole screen (CHAM_CONFIG_PLANE). */
int link_shows_planes_locked(void);
void link_forget_bo_locked(struct cham_bo *bo);
/* Tells the presenter the compositor turned its screen off (1) or on (0). */
void link_screen_off_locked(int off);
/* Page-flip event bookkeeping (one pending flip, like KMS). */
int link_flip_pending_locked(void);
/* The pending flip's event would go to a file being closed: drop it. */
void link_cancel_flip_locked(int event_fd);
/* event_fd -1: a flip nobody is told of (a legacy flip without an event). */
void link_queue_flip_locked(uint64_t user_data, uint32_t crtc_id, int event_fd, uint64_t frame, int presented,
                            uint32_t refresh_mhz);
/* The CRTC's vblank counter: the last vblank's number and time (of a mode
 * of refresh_mhz, while nothing has flipped yet). */
void link_vblank_locked(uint32_t refresh_mhz, uint32_t *seq, uint64_t *ns);
/* An event (DRM_EVENT_VBLANK or DRM_EVENT_CRTC_SEQUENCE) for event_fd at
 * vblank `seq`, at once if that has been; -ENOMEM if too many wait. */
int link_vblank_event_locked(uint32_t seq, uint32_t type, uint64_t user_data, uint32_t crtc_id, int event_fd);
/* Sleeps (without g_lock) until vblank `seq` is due or something happens;
 * -EBUSY once give_up_ns has passed. */
int link_vblank_sleep_locked(uint32_t seq, uint64_t give_up_ns);
/* CHAM_CLIPBOARD_DATA/REQUEST with a duplicate of fd; dropped without a presenter. */
void link_clipboard(uint32_t type, uint64_t a, int fd);

/* ---- input.c: the app's input, window size and clipboard (one thread) ---- */
struct cham_msg;
/* CHAM_INPUT, CHAM_CONFIG (the connector's mode) and CHAM_CLIPBOARD_OFFER
 * for clipboard.c; handled on the input thread. */
void input_post(const struct cham_msg *m);
/* How long the compositor has left the input thread's question (a
 * wl_display.sync per CHAM_PING) unanswered, in ms; 0: it answers. Any thread. */
uint32_t input_compositor_wait_ms(void);

/* ---- wlpath.c: the compositor's Wayland socket ---- */
/* A process bound a Wayland socket (card.c). */
void input_note_socket(pid_t pid, const char *path);
/* The compositor's socket ($CHAMELEON_WAYLAND_SOCKET, or the one bound by
 * the DRM master's process or an ancestor); "" if none yet. */
void input_socket_path(char *out, size_t size);

/* ---- evdev.c: the app's input as evdev devices for libchameleon_udev.so ---- */
void evdev_start(void);
/* A uevent (struct cham_uevent's what) to every udev monitor. */
void evdev_uevent(uint32_t what);
/* Takes an input message for a device (input thread); 0 if none. */
int evdev_input(const struct cham_msg *m);
void evdev_app_gone(void); /* input thread: the app went away, release what it held */
/* The app's whole window (CHAM_WINDOW, input thread): the touchpad spans it. */
void evdev_window(uint32_t width, uint32_t height);
/* The part of it that shows the desktop (CHAM_CONFIG, input thread). */
void evdev_surface(uint32_t width, uint32_t height);
/* Whether the keyboard device has this Linux key code. */
int evdev_keyboard_has(unsigned code);

/* ---- clipboard.c: the desktop's clipboard <-> Android's (input thread) ---- */
struct wl_proxy;
struct wl_display;
void clipboard_global(struct wl_proxy *registry, uint32_t name, const char *iface, uint32_t version);
void clipboard_connected(struct wl_display *display);
void clipboard_disconnected(void);
void clipboard_offer(int secret); /* Android's clipboard has new text; kept until connected */

/* ---- keymap.c: typed text as keys of the desktop's layout (input thread) ---- */
void keymap_global(struct wl_proxy *registry, uint32_t name, const char *iface);
void keymap_disconnected(void);
/* Presses or releases the keys typing `sym` on the evdev keyboard; 0 if the
 * layout has no key for it. */
int keymap_type(uint32_t sym, int down);

/* ---- text.c: the Android keyboard's text (input thread) ---- */
int text_input(const struct cham_msg *m); /* takes CHAM_INPUT_TEXT_* */
void text_ime_attach(int fd);             /* chameleon-ime connected (input.c's message) */
int text_ime_fd(void);                    /* -1 = none */
void text_ime_readable(void);
/* input.c: a keysym typed on the evdev keyboard (dropped if the layout lacks it). */
void input_keysym(uint32_t sym, int down);
/* evdev.c's server: chameleon-ime connected (any thread). */
void input_ime_connected(int fd);
void input_app_gone(void);

/* ---- kms.c: the fake KMS device ---- */
struct gem_handle {
    uint32_t handle;
    struct cham_bo *bo; /* holds a ref */
};
/* One open file of the card (struct drm_file): dups, fork and fd passing
 * share it. */
struct syncobj_handle {
    uint32_t handle;
    struct syncobj *so;
};
struct fake_fd {
    uint32_t id;      /* card.c's name for it in requests */
    int refs;         /* card.c: the file list's, and each call in progress */
    dev_t dev;
    ino_t ino;        /* the read end the program holds */
    int event_wfd;    /* write end of the pipe the program reads DRM events from */
    pid_t pid;        /* the opener, for SET_MASTER's permission check */
    int render;       /* opened as the render node: never master, render ioctls only */
    int master, was_master;
    int authenticated; /* root at open, the first master, or AUTH_MAGIC (DRM_AUTH ioctls) */
    uint32_t magic;   /* 0 until GET_MAGIC */
    int magic_used;   /* AUTH_MAGIC took it */
    int universal_planes, atomic, writeback;
    /* A lessee (DRM_IOCTL_MODE_CREATE_LEASE): it sees only the objects of
     * its lease (none once revoked) and is master while its lessor is. */
    int lessee;
    uint32_t lessee_id;      /* in its lessor's numbering, from 1 */
    struct fake_fd *lessor;  /* NULL once the lessor's file is closed */
    uint32_t lease[8];       /* object ids, ascending */
    int nlease;
    struct gem_handle *handles; /* under g_lock */
    int nhandles;
    struct syncobj_handle *syncobjs; /* under g_lock (syncobj.c) */
    int nsyncobjs;
    struct fake_fd *next;     /* card.c's list */
    struct fake_fd *kms_next; /* kms.c's list, under g_lock */
};
void kms_init_once(void);
/* A file was opened (it may become master) / every copy of it is closed:
 * its master, handles, framebuffers, blobs and pending event go. */
void kms_file_open(struct fake_fd *f);
void kms_file_close(struct fake_fd *f);
/* The app's screen when the compositor started, in pixels and as the
 * connector reports its physical size. */
void kms_screen_size(uint32_t *width, uint32_t *height, uint32_t *mm_width, uint32_t *mm_height);
/* The process that opened the file that is DRM master, 0 if none. */
pid_t kms_master_pid(void);
/* Size of the mode the compositor has set, 0x0 before the first modeset. */
void kms_mode_size(uint32_t *width, uint32_t *height);
/* The app's surface as the connector's mode; 1 if that changed it. */
int kms_panel(uint32_t width, uint32_t height, uint32_t refresh_mhz);
/* The buffer on the compositor's screen, or NULL if the screen shows none. */
struct cham_bo *kms_screen_bo_locked(void);
/* The compositor turned its screen off (it wakes on input). */
int kms_screen_off_locked(void);
/* `arg` is an address in the calling process. 0 / >=0 or -errno. */
int kms_ioctl(struct fake_fd *f, unsigned int request, void *arg);
/* mmap() of the card: the memory of the file's dumb buffer at `offset`
 * (MAP_DUMB's), as a new fd; -EACCES for another file's, -EINVAL for none
 * or more than it has. */
int kms_mmap(struct fake_fd *f, uint64_t offset, uint64_t length, int *fd);
/* A GEM handle in `f` for a buffer its process sent (card.c); 0 if none. */
uint32_t kms_gem_import(struct fake_fd *f, struct cham_bo *bo);

/* ---- card.c: the card's files, served to every process ---- */
#define CHAM_CARD_SOCKET_NAME "chameleon-card" /* in $XDG_RUNTIME_DIR, SOCK_SEQPACKET */
/* Requests (struct cham_msg type), one at a time per connection, each
 * answered by CARD_DONE (a = the result, or -errno): */
enum {
    CARD_OPEN = 1, /* a = 1 for the render node: -> a = a file (CARD_FILE_*), and
                    * the read end of its event pipe */
    CARD_ATTACH,   /* + an fd: -> a = the file it is (CARD_FILE_*), or -EBADF */
    CARD_IOCTL,    /* id = file, a = request (+ the number of an fd sent with it << 32,
                    * plus one), b = the argument's address */
    CARD_IMPORT,   /* id = file, a = DRM format (+ the file the buffer goes by, where that isn't its
                    * dmabuf), then the AHardwareBuffer: -> a = GEM handle */
    CARD_WAYLAND,  /* then a packet with a Wayland socket path a process bound; no answer */
    CARD_BUFFER_AHB, /* + a dmabuf fd: -> a = 1 and then the AHardwareBuffer of the
                      * session's buffer behind it (any process's gbm buffer, an
                      * app's registered one), or -ENOENT */
    CARD_SEND_FD,  /* + an fd, a = its number in the caller: a second fd the next
                    * CARD_IOCTL names (a commit's other fence); no answer */
    CARD_MMAP,     /* id = file, a = offset, b = length: mmap() of the card. -> 0 and
                    * the memory to map from its start, or -errno */
    CARD_DMABUF,   /* id = DMABUF_* | argument << 8, a and b = st_dev and st_ino of a
                    * dmabuf, maybe + a fence: see dmabuf.c. -ENOENT if it isn't
                    * one of the session's buffers */
    CARD_MAILBOX,  /* -> 0 and a socket that takes CARD_DMABUF requests of DMABUF_WRITE
                    * without an answer (dmabuf.c), or -errno */
    CARD_REPORT,   /* -> 0 and a file with the session's report (report.c), to read */
    CARD_DONE = 100,
    /* While an ioctl runs the service may ask its caller, as the kernel's
     * fget and fd_install use the caller's fd table: */
    CARD_GET_FD,   /* a = the caller's fd number: CARD_FD with a dup of it (a = 0) or a = -EBADF */
    CARD_PUT_FD,   /* + an fd, a = 1 for close-on-exec: CARD_FD, a = its number in the caller */
    CARD_FD,
};
/* A file in OPEN's and ATTACH's answers: its id, and whether it is the render node's. */
#define CARD_FILE_ID(a) ((uint32_t)(a))
#define CARD_FILE_RENDER(a) ((int)(((uint64_t)(a) >> 32) & 1))
#define CARD_FILE(id, render) ((int64_t)(id) | (int64_t)((render) != 0) << 32)
int card_start(void); /* 0 once it listens */
/* The process whose ioctl is running on this thread. */
pid_t card_caller_pid(void);
uid_t card_caller_uid(void);
/* copy_from_user / copy_to_user on its memory: 0 or -EFAULT. */
int card_copy_from(void *to, uint64_t from, size_t n);
int card_copy_to(uint64_t to, const void *from, size_t n);
/* fget: our own copy of its fd `n` (the caller closes it), or -EBADF. */
int card_fd_get(int n);
/* fd_install: `fd` (still ours) as a new fd of the caller; its number, or -errno. */
int card_fd_install(int fd, int cloexec);
/* A new file of the card for the caller (a lease's), not yet known to
 * kms.c (the caller adds it): *read_end is the program's end of it, to hand
 * over with card_fd_install and then close. NULL if none could be made. */
struct fake_fd *card_file_new(int *read_end);
/* The session's buffer whose dmabuf `fd` is (any process's gbm buffer, an
 * app's registered one), with a reference for the caller, or NULL. */
struct cham_bo *card_session_buffer(int fd);

/* ---- dmabuf.c: the fences of the session's buffers ---- */
enum {
    DMABUF_POLL,   /* argument = poll events. -> those that are ready; if not all, + a fence to wait for */
    DMABUF_EXPORT, /* argument = DMA_BUF_SYNC_* flags. -> 0 + the fence */
    DMABUF_IMPORT, /* argument = flags, + the fence to add. -> 0 */
    DMABUF_WRITE,  /* + the fence of what was just drawn into it. -> 1 if who reads it asks for fences */
};
/* Takes over `fence` (-1 if none came); *out gets an fd for the caller, or -1. */
int64_t dmabuf_sync(dev_t dev, ino_t ino, int op, unsigned arg, int fence, int *out);
int dmabuf_mailbox(void); /* the end programs write to (ours still), or -1 */
void dmabuf_report(FILE *out);
int is_sync_file(int fd); /* kms.c */
/* Under g_lock: a new fd of a fence that has signalled (-1 if none has
 * been seen yet), and handing back one we are done with (kept as that).
 * fence_first_locked() has one made if none was seen; 1: it let g_lock go. */
int fence_stub_locked(void);
int fence_first_locked(void);
int fence_first_main(void); /* first_fence.c: chameleon-kernel --first-fence */
void fence_retire_locked(int fd);
/* One new fence that signals when both have, or -1; neither is taken over. */
int fence_merge(int a, int b);

/* ---- syncobj.c: the card's sync objects (binary ones), under g_lock ---- */
int syncobj_create(struct fake_fd *f, void *d);
int syncobj_destroy(struct fake_fd *f, void *d);
int syncobj_handle_to_fd(struct fake_fd *f, void *d);
int syncobj_fd_to_handle(struct fake_fd *f, void *d);
int syncobj_wait(struct fake_fd *f, void *d);
int syncobj_reset(struct fake_fd *f, void *d);
int syncobj_signal(struct fake_fd *f, void *d);
void syncobj_file_close_locked(struct fake_fd *f);

/* ---- report.c: what the card was asked and answered, for `chameleon --report` ---- */
void report_start(void);
int report_debug(void); /* the session records a debug log (chameleon --debug-log) */
/* A card request `nr` (name NULL: not one of the card's) answered `ret` after
 * ns; waits: its caller asked to wait, the time says nothing. */
void report_request(unsigned nr, const char *name, int waits, int ret, uint64_t ns);
enum { REPORT_COMMIT, REPORT_TEST, REPORT_LEGACY, REPORT_FRAMEBUFFER };
/* Why a commit or framebuffer (REPORT_*) was refused with err; 1 the first
 * time this reason is seen. */
int report_refusal(int kind, int err, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
/* The program name of pid, for the lines above ("?" if unknown). */
void report_comm(pid_t pid, char *out, size_t size);
enum { REPORT_INPUT_DROPPED, REPORT_COUNTS };
void report_count(int what);
void report_write(FILE *out);
void link_report(FILE *out); /* link.c's part: the frames */
void ahb_report(FILE *out);  /* ahb.c's part: the buffers */

/* ---- interpose.c (libchameleon.so), main.c (chameleon-kernel) ---- */
/* A card file's event pipe holds one page, as the kernel gives a DRM file
 * 4 KiB of event space; ordinary pipes hold more, so only a one-page pipe
 * can be a card file. */
#define CHAM_CARD_PIPE_SIZE ((int)sysconf(_SC_PAGESIZE))
int real_fstat(int fd, struct stat *st);
/* wlsync.c: waits for this thread's GPU work (the EGL vendor's wait). */
void cham_present_wait_now(void);

#endif
