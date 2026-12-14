/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Private to libEGL_chameleon.so (bridge.c and window.c are built into
 * libvulkan_chameleon.so too). */
#ifndef CHAM_VENDOR_H
#define CHAM_VENDOR_H

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdint.h>

/* egl/egl.c */
void *cham_egl_get_proc(const char *name);
EGLDisplay cham_egl_android_display(void);
int cham_egl_available(void); /* Android's libEGL.so loads (no driver yet) */
void *cham_egl_device(void);  /* the card's EGLDeviceEXT (eglQueryDevicesEXT) */

void *cham_egl_real(const char *name);      /* Android's entry point */
void cham_setEGLError(EGLint error);         /* reported by eglGetError */

/* wayland.c: EGL_PLATFORM_WAYLAND_KHR */
int cham_wl_platform_available(void);
const char *cham_wl_vendor_string(void); /* EGL_VENDOR override, or NULL */
EGLDisplay cham_wl_get_display(void *wl_display);
EGLSurface cham_wl_create_window_surface(EGLDisplay dpy, EGLConfig config, void *native, int *handled);
int cham_wl_is_surface(EGLSurface surface);
EGLSurface cham_wl_android_surface(EGLSurface surface);
void cham_wl_before_make_current(EGLSurface draw);
void cham_wl_after_make_current(EGLDisplay dpy, EGLSurface draw);
int cham_wl_swap_interval(EGLint interval);
EGLBoolean cham_wl_swap(EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n,
                        EGLBoolean (*swap)(EGLDisplay, EGLSurface, const EGLint *, EGLint));
EGLBoolean cham_wl_destroy_surface(EGLDisplay dpy, EGLSurface surface);

/* gles/gles.c */
void *cham_gl_get_proc(const char *name);
void *cham_gl_real(const char *name); /* Android's GLES function */
void *cham_gl_alias(const char *name); /* core function of an OES name we add */
void cham_egl_present_wait(int dmabuf); /* see core/wlsync.c */
void *cham_gl_stamp_proc(const char *name); /* GL_EXT_disjoint_timer_query's entry points */

/* gles/order.c: GPU work on the session's buffers in the order a Linux
 * driver keeps (see there). */
void cham_order_image(EGLImageKHR image, int dmabuf);
void cham_order_image_gone(EGLImageKHR image);
void cham_order_target(unsigned target, EGLImageKHR image);
void cham_order_bind_texture(unsigned tex);
void cham_order_upload(unsigned target);
void cham_order_delete_textures(int n, const unsigned *names);
void cham_order_bind_framebuffer(unsigned target, unsigned fb);
void cham_order_attach(unsigned target, unsigned attachment, unsigned tex);
void cham_order_delete_framebuffers(int n, const unsigned *names);
void cham_order_submit(void);
void cham_order_context_gone(EGLContext ctx);

/* bridge.c: is libchameleon.so (the card node, gbm's buffers) in this
 * process? It is in every program of a Chameleon session. */
int cham_core_present(void);
/* bridge.c: buffers can be shared with the session (cham_bo_wrap() and GEM
 * handles on a render node file). */
int cham_bo_sharing(void);
/* bridge.c: this process's render node file for the buffers it shares, -1 if
 * none. */
int cham_render_fd(void);
/* bridge.c: this process renders with Android's driver: hand libchameleon's
 * crash reporter the breadcrumbs (it installs itself then). */
void cham_crash_arm(void);
/* bridge.c: the Android window behind one of Chameleon's gbm surfaces (and
 * its DRM format), NULL for any other native window. */
void *cham_gbm_window(void *native, uint32_t *format);

#endif
