/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * chameleon-kernel --first-fence: started by the service (dmabuf.c) to get a
 * fence that has signalled from Android's GPU driver. Sends it on the socket
 * that is its standard input, and exits; nothing is sent when the driver
 * gives none.
 */
#include <poll.h>
#include <stdlib.h>
#include <unistd.h>

#include "../../common/cham_io.h"
#include "cham_shim.h"
#include "internal.h"

#ifdef __ANDROID__
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

static int make_fence(void)
{
    int wide = sizeof(void *) == 8;
    void *egl = cham_android_dlopen(wide ? "/system/lib64/libEGL.so" : "/system/lib/libEGL.so");
    void *gles = cham_android_dlopen(wide ? "/system/lib64/libGLESv2.so" : "/system/lib/libGLESv2.so");
    if (!egl || !gles)
        return -1;
#define FN(lib, name) __typeof__(name) *p_##name = (__typeof__(name) *)dlsym(lib, #name)
    FN(egl, eglGetDisplay);
    FN(egl, eglInitialize);
    FN(egl, eglChooseConfig);
    FN(egl, eglCreateContext);
    FN(egl, eglCreatePbufferSurface);
    FN(egl, eglMakeCurrent);
    FN(egl, eglGetProcAddress);
    FN(gles, glClear);
    FN(gles, glFlush);
    if (!p_eglGetDisplay || !p_eglInitialize || !p_eglChooseConfig || !p_eglCreateContext ||
        !p_eglCreatePbufferSurface || !p_eglMakeCurrent || !p_eglGetProcAddress || !p_glClear || !p_glFlush)
        return -1;
    static const EGLint k_config[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                      EGL_NONE};
    static const EGLint k_context[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    static const EGLint k_surface[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    EGLDisplay dpy = p_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLConfig config;
    EGLint n = 0;
    if (!p_eglInitialize(dpy, NULL, NULL) || !p_eglChooseConfig(dpy, k_config, &config, 1, &n) || n < 1)
        return -1;
    EGLContext ctx = p_eglCreateContext(dpy, config, EGL_NO_CONTEXT, k_context);
    EGLSurface surface = p_eglCreatePbufferSurface(dpy, config, k_surface);
    if (ctx == EGL_NO_CONTEXT || surface == EGL_NO_SURFACE || !p_eglMakeCurrent(dpy, surface, surface, ctx))
        return -1;
    PFNEGLCREATESYNCKHRPROC create = (PFNEGLCREATESYNCKHRPROC)p_eglGetProcAddress("eglCreateSyncKHR");
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence =
        (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)p_eglGetProcAddress("eglDupNativeFenceFDANDROID");
    if (!create || !dup_fence)
        return -1;
    p_glClear(GL_COLOR_BUFFER_BIT); /* some work for it to be the end of */
    EGLSyncKHR sync = create(dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
    if (sync == EGL_NO_SYNC_KHR)
        return -1;
    p_glFlush(); /* the fence has its file from here on */
    return dup_fence(dpy, sync);
}
#else
#include <sys/eventfd.h>

/* The host tests' kind of fence: readable = signalled. */
static int make_fence(void) { return getenv("CHAM_TEST_NO_FENCE") ? -1 : eventfd(1, EFD_CLOEXEC); }
#endif

int fence_first_main(void)
{
    struct cham_msg m = {0};
    struct pollfd p = {.fd = make_fence(), .events = POLLIN};
    if (p.fd < 0 || poll(&p, 1, 2000) != 1)
        return 1;
    cham_send(0, &m, p.fd);
    _exit(0); /* not through the driver's own clean-up */
}
