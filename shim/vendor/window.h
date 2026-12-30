/* SPDX-License-Identifier: GPL-2.0-or-later */
/* window.c: a Wayland or X11 window fed by Android's GPU driver through an
 * AImageReader (or with buffers of the caller's own), for EGL's Wayland
 * platform and Vulkan's surfaces.
 * The caller serializes the calls on one window. */
#ifndef CHAM_WINDOW_H
#define CHAM_WINDOW_H

#include <stdint.h>

struct cham_window;

/* A Chameleon session (windows' buffers are shared through its render node)
 * with AImageReader and libwayland-client at hand. */
int cham_window_available(void);
/* 0 if the compositor behind this wl_display takes the windows' buffers. */
int cham_window_connect(void *wl_display);
/* The default Wayland display (WAYLAND_DISPLAY), connected once; NULL if none. */
void *cham_window_default_display(void);
/* A window on a wl_surface (wl_display NULL: the surface's own connection).
 * opaque: its buffers have no alpha. NULL on failure. */
struct cham_window *cham_window_create(void *wl_display, void *wl_surface, int width, int height, int opaque);
/* The ANativeWindow the driver draws on. */
void *cham_window_native(struct cham_window *w);
/* Buffers of this size from the next one on. 0 or -1. */
int cham_window_resize(struct cham_window *w, int width, int height);
/* The driver starts another set of buffers on the window (a new swapchain),
 * with or without alpha for the compositor. */
void cham_window_renew(struct cham_window *w, int opaque);
/* Waits until the compositor has asked for the frame after the last one
 * committed with `callback`. 0, or -1 when the connection is lost. */
int cham_window_wait_frame(struct cham_window *w);
/* Takes the frame the driver just finished and commits it on the wl_surface:
 * n damage rectangles of x, y, width, height (none: all of it), from the
 * bottom-left corner with bottom_left; with a frame callback if asked.
 * Gives the buffer's size. 0 or -1. */
int cham_window_commit(struct cham_window *w, int callback, int dx, int dy, const int *rects, int n, int bottom_left,
                       int *width, int *height);
/* After the driver's surface on it is gone. */
void cham_window_destroy(struct cham_window *w);

/* Buffers of the caller's own instead of the reader's, as a Linux driver's
 * swapchain allocates its images: an AHardwareBuffer the GPU draws into and
 * samples (NULL on failure), and the caller's reference to it given back.
 * Its pixels: 8-bit RGBA, 10-bit RGBA with 2 bits of alpha (only Wayland
 * windows show those), or 8-bit BGRA; storage: shaders write into it too. */
enum cham_buffer_kind { CHAM_BUFFER_RGBA, CHAM_BUFFER_DEEP, CHAM_BUFFER_BGRA };
void *cham_window_new_buffer(int width, int height, enum cham_buffer_kind kind, int storage);
/* 1 if the phone's allocator makes buffers of that kind. */
int cham_window_makes(enum cham_buffer_kind kind);
void cham_window_put_buffer(void *ahb);
/* Shares one with the session, its dmabuf to be handed out
 * (cham_bo_export_fd()): a bo with a reference of its own to the buffer, and
 * its GEM handle on this process's render node file. Given back with
 * cham_bo_handle_close() and cham_bo_unref(); NULL on failure. */
struct cham_bo;
struct cham_bo *cham_window_share_buffer(void *ahb, uint32_t *handle);
/* An Android buffer's size in pixels and its rows' length in bytes: 0, or -1
 * without Android's buffers. */
int cham_window_buffer_size(void *ahb, uint32_t *width, uint32_t *height, uint32_t *pitch);
/* Shows one as the window's next frame. fence: the end of the GPU's work on
 * it (taken over), or -1; callback, width, height as for commit. 0 or -1. */
int cham_window_show(struct cham_window *w, void *ahb, int fence, int callback, int *width, int *height);
/* 1 while the compositor (or X server) still holds a buffer shown. */
int cham_window_held(struct cham_window *w, void *ahb);
/* Handles the window's events, waiting up to timeout_ms (-1: as long as it
 * takes) for one if none is here. 0, or -1 when the connection is lost. */
int cham_window_events(struct cham_window *w, int timeout_ms);

/* Which of a window's frames has been shown, by numbers the caller gives them
 * (rising; VK_KHR_present_wait). NULL on failure. Freed before the window,
 * under the lock of its calls, as it is made. */
struct cham_presents;
struct cham_presents *cham_presents_new(struct cham_window *w);
void cham_presents_free(struct cham_presents *p);
/* The next frame committed or shown is number `id` (0: has none). */
void cham_window_track(struct cham_window *w, struct cham_presents *p, uint64_t id);
/* A frame could not be shown: those waiting are told. */
void cham_presents_lost(struct cham_presents *p);
/* Waits until frame `id` or a later one has been shown (or replaced by a
 * newer one before it was): 0; 1 when the time is up; -1 when the window is
 * lost. From any thread, whatever the window's other calls are doing. */
int cham_presents_wait(struct cham_presents *p, uint64_t id, uint64_t timeout_ns);

/* X11 windows: libxcb with DRI3 and Present at hand. */
int cham_window_x11_available(void);
/* 0 if the X server behind this xcb connection shows its clients' buffers
 * (DRI3 and Present). */
int cham_window_x11_connect(void *xcb_connection);
/* A window on an X11 window of 24 or 32 bits. NULL on failure. The other
 * calls above work on it alike (wait_frame: until the server has shown the
 * last frame; commit: the damage and offset arguments are not used). */
struct cham_window *cham_window_create_x11(void *xcb_connection, uint32_t window);
/* The X11 window's size (asked of the server, or as it last told) and depth.
 * 0 or -1. */
int cham_window_x11_size(struct cham_window *w, int ask, int *width, int *height, int *depth);
/* Xlib's displays: libX11-xcb at hand, and a display's xcb connection. */
int cham_window_xlib_available(void);
void *cham_window_xlib_connection(void *display);


/* Where a window's frames spend their time, said in a recorded session
 * (chameleon --debug-log) only: every 5 s one "frame time:" line per
 * process, which the recorder (shim/log/log.c) sums up at the session's end.
 * The parts don't overlap, so they add up to a frame. */
enum {
    CHAM_FT_ACQUIRE,     /* a whole vkAcquireNextImageKHR */
    CHAM_FT_WAIT_ACQUIRE, /* of it: waiting for the compositor to give a buffer back */
    CHAM_FT_WAIT,        /* the same wait, inside the present */
    CHAM_FT_PACE,        /* waiting for the compositor's frame callback */
    CHAM_FT_DRIVER,      /* the driver's swap, present or submit */
    CHAM_FT_READER,      /* taking the frame out of the AImageReader */
    CHAM_FT_BUFFER,      /* finding the buffer, or sharing a new one with the session */
    CHAM_FT_FENCE,       /* giving the frame's fence to chameleon-kernel */
    CHAM_FT_GPU,         /* waiting here for the GPU to finish the frame */
    CHAM_FT_COMMIT,      /* the requests to the compositor or X server */
    CHAM_FT_PARTS
};
/* 1 in a recorded session. */
/* Why a frame's time went where it did: each counted, and said with the
 * times ("frame whys" lines). */
enum {
    CHAM_FW_FENCE_LEFT,   /* the compositor waits for the GPU itself */
    CHAM_FW_GPU_NOT_ASKED, /* waited here: the compositor has not asked for the buffer's fence */
    CHAM_FW_GPU_SWITCH,   /* waited here: CHAMELEON_SYNC_WAIT=1 */
    CHAM_FW_GPU_X11,      /* waited here: an X server's window */
    CHAM_FW_GPU_REFUSED,  /* waited here: chameleon-kernel did not take the fence */
    CHAM_FW_NO_FENCE,     /* the frame came without a fence */
    CHAM_FW_BUFFER_NEW,   /* the buffer was new to the session and the compositor */
    CHAM_FW_BUFFER_AGAIN, /* a known buffer told again: the window's format changed */
    CHAM_FW_WAIT_HELD,    /* waited for a buffer: the compositor held all the swapchain's others */
    CHAM_FW_WAIT_QUEUE,   /* waited for a buffer: Android's queue gives out no more */
    CHAM_FW_PACE,         /* waited for the frame callback: one frame a refresh asked for */
    CHAM_FW_WHYS
};
void cham_frame_why(int why);
/* A whole line of a recorded session, to its recorder. */
void cham_frame_say(const char *line, int len);
/* How many images the window's swapchain has (said with CHAM_FW_WAIT_HELD). */
void cham_frame_images(int count);
int cham_frame_timed(void);
/* The clock the parts are measured on (ns). */
uint64_t cham_frame_now(void);
void cham_frame_time(int part, uint64_t ns);
/* Around a whole present or swap: begin gives its start (0: not timed) and
 * counts the time since the last one ended as the program's; end counts the
 * frame. kind: what shows the frame, in words. */
uint64_t cham_frame_begin(void);
void cham_frame_end(uint64_t begin, const char *kind, int width, int height);

#endif
