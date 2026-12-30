/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Private to libvulkan_chameleon.so: what vulkan.c and wsi.c share. */
#ifndef CHAM_VULKAN_H
#define CHAM_VULKAN_H

#include <pthread.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>

/* What a program holds for Android's object `real`. The loader owns the
 * first word. */
struct instance_table;
struct device_table;
struct inst_obj { /* an instance or a physical device */
    uintptr_t loader;
    void *real;
    const struct instance_table *t;
};
struct dev_obj { /* a device, a queue or a command buffer */
    uintptr_t loader;
    void *real;
    const struct device_table *t;
};

/* VK_KHR_wayland_surface: this driver's own functions (wsi.c), which
 * vk_forward.h's name table lists. */
struct wl_display;
struct wl_surface;
#ifndef VK_KHR_wayland_surface /* vulkan_wayland.h, which the NDK doesn't have */
#define VK_KHR_wayland_surface 1
#define VK_KHR_WAYLAND_SURFACE_SPEC_VERSION 6
#define VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME "VK_KHR_wayland_surface"
typedef VkFlags VkWaylandSurfaceCreateFlagsKHR;
typedef struct VkWaylandSurfaceCreateInfoKHR {
    VkStructureType sType;
    const void *pNext;
    VkWaylandSurfaceCreateFlagsKHR flags;
    struct wl_display *display;
    struct wl_surface *surface;
} VkWaylandSurfaceCreateInfoKHR;
#endif

VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateWaylandSurfaceKHR(VkInstance instance,
                                                             const VkWaylandSurfaceCreateInfoKHR *pCreateInfo,
                                                             const VkAllocationCallbacks *pAllocator,
                                                             VkSurfaceKHR *pSurface);
VKAPI_ATTR VkBool32 VKAPI_CALL cham_vkGetPhysicalDeviceWaylandPresentationSupportKHR(VkPhysicalDevice physicalDevice,
                                                                                    uint32_t queueFamilyIndex,
                                                                                    struct wl_display *display);

/* VK_KHR_xcb_surface and VK_KHR_xlib_surface: this driver's own functions
 * too (wsi.c). Their structures as vulkan_xcb.h and vulkan_xlib.h define
 * them; X11's own headers aren't part of the build. */
typedef struct xcb_connection_t xcb_connection_t;
typedef uint32_t xcb_window_t;
typedef uint32_t xcb_visualid_t;
typedef struct _XDisplay Display;
typedef unsigned long Window;
typedef unsigned long VisualID;
#ifndef VK_KHR_xcb_surface
#define VK_KHR_xcb_surface 1
#define VK_KHR_XCB_SURFACE_SPEC_VERSION 6
#define VK_KHR_XCB_SURFACE_EXTENSION_NAME "VK_KHR_xcb_surface"
typedef VkFlags VkXcbSurfaceCreateFlagsKHR;
typedef struct VkXcbSurfaceCreateInfoKHR {
    VkStructureType sType;
    const void *pNext;
    VkXcbSurfaceCreateFlagsKHR flags;
    xcb_connection_t *connection;
    xcb_window_t window;
} VkXcbSurfaceCreateInfoKHR;
#endif
#ifndef VK_KHR_xlib_surface
#define VK_KHR_xlib_surface 1
#define VK_KHR_XLIB_SURFACE_SPEC_VERSION 6
#define VK_KHR_XLIB_SURFACE_EXTENSION_NAME "VK_KHR_xlib_surface"
typedef VkFlags VkXlibSurfaceCreateFlagsKHR;
typedef struct VkXlibSurfaceCreateInfoKHR {
    VkStructureType sType;
    const void *pNext;
    VkXlibSurfaceCreateFlagsKHR flags;
    Display *dpy;
    Window window;
} VkXlibSurfaceCreateInfoKHR;
#endif

VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateXcbSurfaceKHR(VkInstance instance,
                                                         const VkXcbSurfaceCreateInfoKHR *pCreateInfo,
                                                         const VkAllocationCallbacks *pAllocator,
                                                         VkSurfaceKHR *pSurface);
VKAPI_ATTR VkBool32 VKAPI_CALL cham_vkGetPhysicalDeviceXcbPresentationSupportKHR(VkPhysicalDevice physicalDevice,
                                                                                uint32_t queueFamilyIndex,
                                                                                xcb_connection_t *connection,
                                                                                xcb_visualid_t visual_id);
VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateXlibSurfaceKHR(VkInstance instance,
                                                          const VkXlibSurfaceCreateInfoKHR *pCreateInfo,
                                                          const VkAllocationCallbacks *pAllocator,
                                                          VkSurfaceKHR *pSurface);
VKAPI_ATTR VkBool32 VKAPI_CALL cham_vkGetPhysicalDeviceXlibPresentationSupportKHR(VkPhysicalDevice physicalDevice,
                                                                                 uint32_t queueFamilyIndex,
                                                                                 Display *dpy, VisualID visualID);

/* ...and one of VK_EXT_image_drm_format_modifier, answered here (dmabuf.c). */
VKAPI_ATTR VkResult VKAPI_CALL cham_vkGetImageDrmFormatModifierPropertiesEXT(
    VkDevice device, VkImage image, VkImageDrmFormatModifierPropertiesEXT *pProperties);

/* ...and VK_KHR_present_wait's (wsi.c). */
VKAPI_ATTR VkResult VKAPI_CALL cham_vkWaitForPresentKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t presentId,
                                                       uint64_t timeout);

#include "vk_forward.h"

#define INST_FN(obj, name) ((PFN_##name)(obj)->t->fn[I_##name])
#define DEV_FN(obj, name) ((PFN_##name)(obj)->t->fn[D_##name])

struct surface;
struct swapchain;
struct dmabuf_image;
struct dmabuf_memory;

struct instance {
    struct inst_obj o;
    struct instance_table table;
    PFN_vkGetDeviceProcAddr device_proc;
    /* Windows: asked for with VK_KHR_wayland_surface, VK_KHR_xcb_surface or
     * VK_KHR_xlib_surface, made on Android's kind of surface
     * (vkCreateAndroidSurfaceKHR). */
    int windows;
    PFN_vkVoidFunction android_surface;
    pthread_mutex_t lock; /* guards the lists */
    struct physical **physical;
    uint32_t physical_count;
    struct surface *surfaces;
};

struct physical {
    struct inst_obj o;
    struct instance *instance;
    int dmabuf; /* dma-bufs can be taken in: 0 not known yet, 1 yes, 2 and with modifiers, -1 no (dmabuf.c) */
};

struct queue {
    struct dev_obj o;
    struct device *device;
    uint32_t family;
    struct queue *next;
};

struct cmd {
    struct dev_obj o;
    struct device *device;
    VkCommandPool pool;
    struct cmd *prev, *next;
};

struct device {
    struct dev_obj o;
    struct device_table table;
    struct physical *physical;
    pthread_mutex_t lock; /* guards the lists */
    struct queue *queues;
    struct cmd *cmds; /* every command buffer: a pool's go with the pool */
    struct swapchain *swapchains;
    int present_wait; /* VK_KHR_present_wait was asked for: frames shown are kept track of */
    /* Swapchains of this driver's own images (wsi.c): Android's buffers
     * brought into the driver, and sync files for their fences. Set when
     * the driver has what that takes and a swapchain was asked for. */
    struct {
        int ok;
        PFN_vkVoidFunction ahb_properties; /* vkGetAndroidHardwareBufferPropertiesANDROID */
        PFN_vkGetSemaphoreFdKHR get_semaphore_fd;
        PFN_vkImportSemaphoreFdKHR import_semaphore_fd;
        PFN_vkImportFenceFdKHR import_fence_fd;
    } own;
    /* dma-bufs taken in and handed out as the Android buffers behind them
     * (dmabuf.c): set when the program asked for
     * VK_EXT_external_memory_dma_buf. */
    struct {
        int ok;
        PFN_vkVoidFunction ahb_properties; /* vkGetAndroidHardwareBufferPropertiesANDROID */
        struct dmabuf_image *images;       /* made for dma-buf memory, under lock */
        struct dmabuf_memory *memories;    /* made to be handed out, under lock */
        int modifiers;                     /* VK_EXT_image_drm_format_modifier was asked for */
    } dmabuf;
};

/* Structures of a pNext chain that are this driver's to answer, taken out of
 * it for Android's call and put back after. */
struct taken {
    VkBaseOutStructure *before[4], *it[4];
    int n;
};
void cham_chain_take(void *first, const VkStructureType *types, int count, struct taken *out);
void cham_chain_put_back(struct taken *taken);

/* ---- wsi.c: Wayland and X11 windows ---- */

/* Windows can be shown from here: a Chameleon session. */
int cham_wsi_available(void);
/* ...X11 ones too (libxcb with DRI3 and Present; Xlib's with libX11-xcb). */
int cham_wsi_xcb_available(void);
int cham_wsi_xlib_available(void);
/* VK_KHR_present_id and VK_KHR_present_wait are offered (only with
 * CHAMELEON_PRESENT_WAIT=1). */
int cham_wsi_present_wait_offered(void);
/* VK_KHR_swapchain_mutable_format is, on a GPU whose driver lists `have`. */
int cham_wsi_mutable_offered(struct physical *p, const VkExtensionProperties *have, uint32_t n);
/* What a program left behind of an instance's surfaces, a device's swapchains. */
void cham_wsi_instance_gone(struct instance *inst);
void cham_wsi_device_gone(struct device *dev);
/* The device extensions Android's driver needs for swapchains of this
 * driver's own images, among the `n` it lists (`have`): added to `names`
 * (room for 6 more) unless there already. Gives the new count. */
uint32_t cham_wsi_device_extensions(const VkExtensionProperties *have, uint32_t n, const char **names,
                                    uint32_t count);
/* After the device is made with them. */
void cham_wsi_device_made(struct device *dev, uint32_t api_version);

/* ---- dmabuf.c: dma-bufs taken in and handed out ---- */

/* VK_EXT_external_memory_dma_buf is offered on this GPU. */
int cham_dmabuf_offered(struct physical *p);
/* ...and VK_EXT_image_drm_format_modifier too. */
int cham_modifiers_offered(struct physical *p);
/* The device's extensions: VK_EXT_external_memory_dma_buf and
 * VK_EXT_image_drm_format_modifier taken out (they are this driver's), and, if the first was asked for, what Android's driver needs for
 * it added (room for 2 more). Gives the new count. */
uint32_t cham_dmabuf_device_extensions(struct physical *p, const char **names, uint32_t count);
/* After the device is made with them; `asked`: the program asked for it. */
void cham_dmabuf_device_made(struct device *dev, const char *const *names, uint32_t count, int asked);
void cham_dmabuf_device_gone(struct device *dev);

#endif
