/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Wayland and X11 windows for the Vulkan driver: VK_KHR_wayland_surface,
 * VK_KHR_xcb_surface, VK_KHR_xlib_surface and VK_KHR_swapchain on Android's
 * own window system.
 *
 * Android's Vulkan draws into ANativeWindows. A Wayland surface here is a
 * window of vendor/window.c - an AImageReader - with an Android surface
 * (vkCreateAndroidSurfaceKHR) on its ANativeWindow, and the program's
 * swapchain is Android's swapchain on that surface: its images, their
 * acquiring and the waiting for the GPU are Android's. A presented image
 * arrives in the reader and is committed on the program's wl_surface, shared
 * with the session like an EGL window's buffer, without a copy. An X11
 * surface's frames go to the X server instead, as DRI3 pixmaps shown with
 * Present (vendor/window.c), the way Mesa's drivers show theirs.
 *
 * Surfaces and swapchains keep Android's handles, so every function that
 * only passes one on is a generated forwarder. What is written here is what
 * a Wayland window answers differently:
 *  - its size: a Wayland window's is the swapchain's (no current extent),
 *    an X11 window's is the window's own (the swapchain must match it, and
 *    a present after the window changed size says it's suboptimal); never
 *    rotated;
 *  - its alpha: opaque or pre-multiplied, which Android leaves to its
 *    compositor ("inherit") and which the wl_buffer's format tells ours;
 *  - its formats: 8-bit RGBA, plain or sRGB, the buffers the session shows,
 *    and on a Wayland window 10-bit RGBA where the phone makes such buffers
 *    (only a swapchain of the driver's own images shows those: see below);
 *  - its pace: FIFO waits for the compositor's frame callback before the
 *    next frame, mailbox doesn't. Android's swapchain itself never waits
 *    for a display here (the reader takes every frame at once).
 *
 * A swapchain of the driver's own images instead, where Android's driver
 * can bring Android's buffers in (VK_ANDROID_external_memory_android_
 * hardware_buffer) and hand out sync files: what a Linux driver's swapchain
 * is. Its images are buffers allocated here, shown on the window as they
 * are (vendor/window.c), with no Android swapchain and no reader between:
 *  - acquiring takes an image the compositor has given back (its
 *    wl_buffer.release, or the X server's IdleNotify) and the program
 *    doesn't hold; its semaphore and fence are signalled at once (a sync
 *    file of -1, which is a finished one);
 *  - presenting submits nothing but the program's semaphores to wait for
 *    and a semaphore to signal, whose sync file goes with the buffer as its
 *    fence (core/dmabuf.c: the GPU isn't waited for here when the
 *    compositor asks for the fence), and shows the buffer.
 * Android's buffers are plain 8-bit RGBA, which Android's drivers don't
 * bring in as sRGB. An sRGB swapchain's images are those plain images made
 * to be viewed as sRGB too (a mutable format), so what the program draws
 * through its views is encoded as it expects; what acts on an image itself
 * sees plain RGBA, so a clear is given its colour encoded, and a blit or
 * resolve into or out of one goes through an sRGB image of the swapchain's,
 * copied to or from (copies move bits, as they do between sRGB images). A
 * driver that can't view the buffers as sRGB, or a swapchain used in ways a
 * buffer can't be, draws into images of the program's format, and
 * presenting copies each into its buffer on the GPU first. CHAMELEON_VULKAN_WSI=android keeps
 * to Android's swapchain; so does anything this can't set up, for 8-bit
 * RGBA (the window's reader takes nothing else: any other format is
 * refused, with the reason said, rather than shown as nothing).
 *
 * A swapchain of a mutable format (VK_KHR_swapchain_mutable_format) is the
 * same thing asked for by the program: its buffers' images are made to be
 * viewed as both plain and sRGB, or, for other views or uses, it draws into
 * images of its own with a copy. Presents with a number (VK_KHR_present_id)
 * are waited for (VK_KHR_present_wait) by what the compositor or the X
 * server says of each frame (vendor/window.c).
 */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "vulkan.h"

struct ANativeWindow;
struct AHardwareBuffer;
#include <vulkan/vulkan_android.h>

#include "../core/cham_shim.h"
#include "../vendor/window.h"

struct surface {
    VkSurfaceKHR real; /* Android's, which the program holds too */
    struct cham_window *w;
    int x11;
    pthread_mutex_t lock; /* serializes the window */
    struct surface *next;
};

#define OWN_IMAGES_MAX 16

struct image {
    void *ahb;                    /* the buffer shown: ours */
    VkImage shown;                /* it, brought into the driver */
    VkDeviceMemory shown_memory;
    VkImage drawn;                /* copying: the program's image, copied into `shown` */
    VkDeviceMemory drawn_memory;
    VkCommandBuffer copy;         /* copying: the copy, for the queue family of the pool */
    VkFence done;                 /* the image's last present has been submitted... */
    int submitted;                /* ...and `done` is to be waited for */
    int acquired;                 /* the program holds it */
};

struct swapchain {
    VkSwapchainKHR real; /* Android's, which the program holds too; or this structure (own) */
    struct surface *surface;
    int fifo;
    /* A swapchain of the driver's own images: */
    int own, copy, deep; /* deep: 10-bit buffers */
    int bgra;            /* BGRA buffers (a BGRA swapchain) */
    int srgb_view;       /* sRGB: plain images viewed as sRGB, no copy */
    int both;            /* the buffers' images may be viewed as plain and as sRGB */
    struct cham_presents *presents; /* which numbered frame was shown; NULL if not asked for */
    VkImage temp[2];     /* sRGB images for blits and resolves (srgb_view), made when needed */
    VkDeviceMemory temp_memory[2];
    VkFormat format;
    uint32_t width, height, count, turn; /* turn: the image to try first */
    struct image images[OWN_IMAGES_MAX];
    VkSemaphore ready;    /* signalled by each present's submit, exported as its sync file */
    VkCommandPool pool;   /* copying: the copies' */
    uint32_t pool_family;
    struct swapchain *next;
};

static int own_wanted(void);
static int own_linear_ok(struct physical *physical, VkFormat format, VkImageUsageFlags usage, int srgb_view);

static int is_bgra(VkFormat f)
{
    return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB;
}

/* Whether a window's swapchain may be BGRA: the phone makes BGRA buffers
 * and the driver draws into them as plain rows (asked as for the swapchain's
 * images, with the views an sRGB one would have). Android's own swapchain
 * offers no BGRA; Linux drivers do, and programs often ask for it. */
static int bgra_ok(struct physical *physical)
{
    return own_wanted() && cham_window_makes(CHAM_BUFFER_BGRA) &&
           own_linear_ok(physical, VK_FORMAT_B8G8R8A8_UNORM,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 1);
}

int cham_wsi_available(void)
{
    return cham_window_available();
}

int cham_wsi_xcb_available(void)
{
    return cham_window_x11_available();
}

int cham_wsi_xlib_available(void)
{
    return cham_window_xlib_available();
}

static struct surface *surface_for(struct instance *inst, VkSurfaceKHR real, int unlink)
{
    pthread_mutex_lock(&inst->lock);
    struct surface **at = &inst->surfaces;
    while (*at && (*at)->real != real)
        at = &(*at)->next;
    struct surface *s = *at;
    if (s && unlink)
        *at = s->next;
    pthread_mutex_unlock(&inst->lock);
    return s;
}

static struct swapchain *swapchain_for(struct device *dev, VkSwapchainKHR real, int unlink)
{
    pthread_mutex_lock(&dev->lock);
    struct swapchain **at = &dev->swapchains;
    while (*at && (*at)->real != real)
        at = &(*at)->next;
    struct swapchain *sc = *at;
    if (sc && unlink)
        *at = sc->next;
    pthread_mutex_unlock(&dev->lock);
    return sc;
}

/* ---- surfaces ---- */

/* A surface on window `w` (taken over): Android's surface on its reader. */
static VkResult make_surface(struct instance *inst, struct cham_window *w, int x11,
                             const VkAllocationCallbacks *pAllocator, VkSurfaceKHR *pSurface)
{
    PFN_vkCreateAndroidSurfaceKHR create = (PFN_vkCreateAndroidSurfaceKHR)inst->android_surface;
    struct surface *s = w && create ? calloc(1, sizeof *s) : NULL;
    if (!s) {
        if (w)
            cham_window_destroy(w);
        return w && create ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_ERROR_INITIALIZATION_FAILED;
    }
    s->w = w;
    s->x11 = x11;
    VkAndroidSurfaceCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
                                          .window = cham_window_native(s->w)};
    VkResult result = create(inst->o.real, &info, pAllocator, &s->real);
    if (result != VK_SUCCESS) {
        cham_window_destroy(s->w);
        free(s);
        return result;
    }
    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_lock(&inst->lock);
    s->next = inst->surfaces;
    inst->surfaces = s;
    pthread_mutex_unlock(&inst->lock);
    *pSurface = s->real;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateWaylandSurfaceKHR(VkInstance instance,
                                                             const VkWaylandSurfaceCreateInfoKHR *pCreateInfo,
                                                             const VkAllocationCallbacks *pAllocator,
                                                             VkSurfaceKHR *pSurface)
{
    struct instance *inst = (struct instance *)instance;
    /* The reader's size is the swapchain's later; with alpha, which the
     * swapchain may ask to have ignored. */
    struct cham_window *w =
        inst->android_surface ? cham_window_create(pCreateInfo->display, pCreateInfo->surface, 1, 1, 0) : NULL;
    return make_surface(inst, w, 0, pAllocator, pSurface);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateXcbSurfaceKHR(VkInstance instance,
                                                         const VkXcbSurfaceCreateInfoKHR *pCreateInfo,
                                                         const VkAllocationCallbacks *pAllocator,
                                                         VkSurfaceKHR *pSurface)
{
    struct instance *inst = (struct instance *)instance;
    struct cham_window *w =
        inst->android_surface ? cham_window_create_x11(pCreateInfo->connection, pCreateInfo->window) : NULL;
    return make_surface(inst, w, 1, pAllocator, pSurface);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateXlibSurfaceKHR(VkInstance instance,
                                                          const VkXlibSurfaceCreateInfoKHR *pCreateInfo,
                                                          const VkAllocationCallbacks *pAllocator,
                                                          VkSurfaceKHR *pSurface)
{
    struct instance *inst = (struct instance *)instance;
    void *c = cham_window_xlib_connection(pCreateInfo->dpy);
    struct cham_window *w =
        inst->android_surface && c ? cham_window_create_x11(c, (uint32_t)pCreateInfo->window) : NULL;
    return make_surface(inst, w, 1, pAllocator, pSurface);
}

static void surface_free(struct surface *s)
{
    cham_window_destroy(s->w);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

VKAPI_ATTR void VKAPI_CALL cham_vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                                   const VkAllocationCallbacks *pAllocator)
{
    struct instance *inst = (struct instance *)instance;
    struct surface *s = surface_for(inst, surface, 1);
    /* Android's surface holds the window: it goes first. */
    INST_FN(&inst->o, vkDestroySurfaceKHR)(inst->o.real, surface, pAllocator);
    if (s)
        surface_free(s);
}

void cham_wsi_instance_gone(struct instance *inst)
{
    while (inst->surfaces) {
        struct surface *s = inst->surfaces;
        inst->surfaces = s->next;
        INST_FN(&inst->o, vkDestroySurfaceKHR)(inst->o.real, s->real, NULL);
        surface_free(s);
    }
}

/* Any queue of the driver can present: presenting is handing a buffer to
 * the compositor that takes them. */
VKAPI_ATTR VkBool32 VKAPI_CALL cham_vkGetPhysicalDeviceWaylandPresentationSupportKHR(VkPhysicalDevice physicalDevice,
                                                                                    uint32_t queueFamilyIndex,
                                                                                    struct wl_display *display)
{
    (void)physicalDevice, (void)queueFamilyIndex;
    return cham_window_connect(display) == 0;
}

/* An X server that takes its clients' buffers (DRI3) and shows them
 * (Present). Which visual doesn't matter here: the surface takes windows of
 * 24 and 32 bits. */
VKAPI_ATTR VkBool32 VKAPI_CALL cham_vkGetPhysicalDeviceXcbPresentationSupportKHR(VkPhysicalDevice physicalDevice,
                                                                                uint32_t queueFamilyIndex,
                                                                                xcb_connection_t *connection,
                                                                                xcb_visualid_t visual_id)
{
    (void)physicalDevice, (void)queueFamilyIndex, (void)visual_id;
    return cham_window_x11_connect(connection) == 0;
}

VKAPI_ATTR VkBool32 VKAPI_CALL cham_vkGetPhysicalDeviceXlibPresentationSupportKHR(VkPhysicalDevice physicalDevice,
                                                                                 uint32_t queueFamilyIndex,
                                                                                 Display *dpy, VisualID visualID)
{
    (void)physicalDevice, (void)queueFamilyIndex, (void)visualID;
    return cham_window_x11_connect(cham_window_xlib_connection(dpy)) == 0;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice physicalDevice, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR *pSurfaceCapabilities)
{
    struct inst_obj *p = (struct inst_obj *)physicalDevice;
    VkResult result =
        INST_FN(p, vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(p->real, surface, pSurfaceCapabilities);
    if (result != VK_SUCCESS)
        return result;
    pSurfaceCapabilities->currentExtent = (VkExtent2D){UINT32_MAX, UINT32_MAX};
    pSurfaceCapabilities->minImageExtent = (VkExtent2D){1, 1};
    pSurfaceCapabilities->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    pSurfaceCapabilities->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    pSurfaceCapabilities->supportedCompositeAlpha =
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    struct surface *s = surface_for(((struct physical *)physicalDevice)->instance, surface, 0);
    if (s && s->x11) {
        /* The window's own size is the swapchain's; alpha only where the
         * window has it (32 bits). */
        int width, height, depth;
        pthread_mutex_lock(&s->lock);
        int lost = cham_window_x11_size(s->w, 1, &width, &height, &depth) != 0;
        pthread_mutex_unlock(&s->lock);
        if (lost)
            return VK_ERROR_SURFACE_LOST_KHR;
        pSurfaceCapabilities->currentExtent = (VkExtent2D){(uint32_t)width, (uint32_t)height};
        pSurfaceCapabilities->minImageExtent = pSurfaceCapabilities->currentExtent;
        pSurfaceCapabilities->maxImageExtent = pSurfaceCapabilities->currentExtent;
        if (depth != 32)
            pSurfaceCapabilities->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    }
    return VK_SUCCESS;
}

/* Gives the caller `kept` items of `size` bytes, the way Vulkan's
 * two-call lists do. Frees `all`. */
static VkResult give(void *all, uint32_t kept, size_t size, uint32_t *count, void *out)
{
    VkResult result = VK_SUCCESS;
    if (out) {
        if (*count < kept) {
            kept = *count;
            result = VK_INCOMPLETE;
        }
        memcpy(out, all, kept * size);
    }
    *count = kept;
    free(all);
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkGetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice,
                                                                        VkSurfaceKHR surface,
                                                                        uint32_t *pSurfaceFormatCount,
                                                                        VkSurfaceFormatKHR *pSurfaceFormats)
{
    struct inst_obj *p = (struct inst_obj *)physicalDevice;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR real = INST_FN(p, vkGetPhysicalDeviceSurfaceFormatsKHR);
    uint32_t n = 0, kept = 0;
    VkResult result = real(p->real, surface, &n, NULL);
    if (result != VK_SUCCESS)
        return result;
    VkSurfaceFormatKHR *all = malloc((n + 2) * sizeof *all);
    if (!all)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    result = real(p->real, surface, &n, all);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        free(all);
        return result;
    }
    struct surface *s = surface_for(((struct physical *)physicalDevice)->instance, surface, 0);
    int deep = s && !s->x11 && own_wanted() && cham_window_makes(CHAM_BUFFER_DEEP);
    int bgra = s && bgra_ok((struct physical *)physicalDevice);
    /* An X11 window's pixels are BGRA, and Linux drivers offer only BGRA
     * for it (Mesa's X11 code): RGBA only where the driver can't draw
     * into BGRA buffers. Programs that assume BGRA there (Proton's
     * fullscreen scaler reads the program's images as BGRA) then get it. */
    int rgba = !(s && s->x11 && bgra);
    for (uint32_t i = 0; i < n; i++)
        if (((rgba && (all[i].format == VK_FORMAT_R8G8B8A8_UNORM || all[i].format == VK_FORMAT_R8G8B8A8_SRGB)) ||
             (deep && all[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)) &&
            all[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            all[kept++] = all[i];
    if (bgra) {
        all[kept++] = (VkSurfaceFormatKHR){VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
        all[kept++] = (VkSurfaceFormatKHR){VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    }
    return give(all, kept, sizeof *all, pSurfaceFormatCount, pSurfaceFormats);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkGetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice physicalDevice,
                                                                             VkSurfaceKHR surface,
                                                                             uint32_t *pPresentModeCount,
                                                                             VkPresentModeKHR *pPresentModes)
{
    (void)physicalDevice, (void)surface;
    VkPresentModeKHR *all = malloc(2 * sizeof *all);
    if (!all)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    all[0] = VK_PRESENT_MODE_FIFO_KHR;
    all[1] = VK_PRESENT_MODE_MAILBOX_KHR;
    return give(all, 2, sizeof *all, pPresentModeCount, pPresentModes);
}

/* ---- swapchains of the driver's own images ---- */

#define OWN_SEMAPHORE_FD "VK_KHR_external_semaphore_fd"
#define OWN_FENCE_FD "VK_KHR_external_fence_fd"
#define OWN_AHB "VK_ANDROID_external_memory_android_hardware_buffer"
#define OWN_FOREIGN "VK_EXT_queue_family_foreign"

/* What a buffer brought into the driver may be used for directly. */
#define OWN_DIRECT_USAGE                                                                                         \
    (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |           \
     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)
#define OWN_SHOWN_USAGE (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)

static int own_wanted(void)
{
    const char *v = getenv("CHAMELEON_VULKAN_WSI");
    return !(v && strcmp(v, "android") == 0) && cham_wsi_available();
}

static int listed(const VkExtensionProperties *have, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (strcmp(have[i].extensionName, name) == 0)
            return 1;
    return 0;
}

uint32_t cham_wsi_device_extensions(const VkExtensionProperties *have, uint32_t n, const char **names,
                                    uint32_t count)
{
    if (!own_wanted() || !listed(have, n, OWN_AHB) || !listed(have, n, OWN_SEMAPHORE_FD) ||
        !listed(have, n, OWN_FENCE_FD))
        return count;
    static const char *const k_wanted[] = {OWN_AHB, OWN_SEMAPHORE_FD, OWN_FENCE_FD, OWN_FOREIGN};
    for (size_t k = 0; k < sizeof k_wanted / sizeof *k_wanted; k++) {
        int there = !listed(have, n, k_wanted[k]); /* the driver hasn't it: nothing to add */
        for (uint32_t i = 0; i < count && !there; i++)
            there = strcmp(names[i], k_wanted[k]) == 0;
        if (!there)
            names[count++] = k_wanted[k];
    }
    return count;
}

void cham_wsi_device_made(struct device *dev, uint32_t api_version)
{
    if (VK_API_VERSION_MINOR(api_version) < 1 && VK_API_VERSION_MAJOR(api_version) == 1)
        return; /* external memory and sync files are Vulkan 1.1's */
    PFN_vkGetDeviceProcAddr proc = dev->physical->instance->device_proc;
    VkDevice d = dev->o.real;
    dev->own.ahb_properties = proc(d, "vkGetAndroidHardwareBufferPropertiesANDROID");
    dev->own.get_semaphore_fd = (PFN_vkGetSemaphoreFdKHR)proc(d, "vkGetSemaphoreFdKHR");
    dev->own.import_semaphore_fd = (PFN_vkImportSemaphoreFdKHR)proc(d, "vkImportSemaphoreFdKHR");
    dev->own.import_fence_fd = (PFN_vkImportFenceFdKHR)proc(d, "vkImportFenceFdKHR");
    dev->own.ok = dev->own.ahb_properties && dev->own.get_semaphore_fd && dev->own.import_semaphore_fd &&
                  dev->own.import_fence_fd;
}

/* The first memory type of `bits`, preferring device-local ones. */
static uint32_t memory_type(const VkPhysicalDeviceMemoryProperties *mem, uint32_t bits)
{
    for (uint32_t t = 0; t < mem->memoryTypeCount; t++)
        if ((bits & 1u << t) && (mem->memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            return t;
    for (uint32_t t = 0; t < 32; t++)
        if (bits & 1u << t)
            return t;
    return 0;
}

static void own_free(struct device *dev, struct swapchain *sc)
{
    VkDevice d = dev->o.real;
    for (uint32_t i = 0; i < sc->count; i++) {
        struct image *im = &sc->images[i];
        if (im->submitted)
            DEV_FN(&dev->o, vkWaitForFences)(d, 1, &im->done, VK_TRUE, UINT64_MAX);
    }
    for (uint32_t i = 0; i < sc->count; i++) {
        struct image *im = &sc->images[i];
        if (im->copy)
            DEV_FN(&dev->o, vkFreeCommandBuffers)(d, sc->pool, 1, &im->copy);
        if (im->done)
            DEV_FN(&dev->o, vkDestroyFence)(d, im->done, NULL);
        if (im->drawn)
            DEV_FN(&dev->o, vkDestroyImage)(d, im->drawn, NULL);
        if (im->drawn_memory)
            DEV_FN(&dev->o, vkFreeMemory)(d, im->drawn_memory, NULL);
        if (im->shown)
            DEV_FN(&dev->o, vkDestroyImage)(d, im->shown, NULL);
        if (im->shown_memory)
            DEV_FN(&dev->o, vkFreeMemory)(d, im->shown_memory, NULL);
        /* The window keeps its own reference while the compositor holds it. */
        cham_window_put_buffer(im->ahb);
    }
    for (int t = 0; t < 2; t++) {
        if (sc->temp[t])
            DEV_FN(&dev->o, vkDestroyImage)(d, sc->temp[t], NULL);
        if (sc->temp_memory[t])
            DEV_FN(&dev->o, vkFreeMemory)(d, sc->temp_memory[t], NULL);
        sc->temp[t] = VK_NULL_HANDLE;
        sc->temp_memory[t] = VK_NULL_HANDLE;
    }
    if (sc->pool)
        DEV_FN(&dev->o, vkDestroyCommandPool)(d, sc->pool, NULL);
    if (sc->ready)
        DEV_FN(&dev->o, vkDestroySemaphore)(d, sc->ready, NULL);
    sc->count = 0;
    sc->pool = VK_NULL_HANDLE;
    sc->ready = VK_NULL_HANDLE;
}

/* The format of the images on the buffers: 8-bit RGBA or BGRA (also under
 * an sRGB swapchain), or 10-bit. */
static VkFormat shown_format(const struct swapchain *sc)
{
    return sc->deep ? VK_FORMAT_A2B10G10R10_UNORM_PACK32
                    : sc->bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
}

/* The formats an sRGB swapchain's plain images are viewed as. */
static const VkFormat k_rgba_both[2] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
static const VkFormat k_bgra_both[2] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};

static const VkFormat *both_of(VkFormat unorm)
{
    return is_bgra(unorm) ? k_bgra_both : k_rgba_both;
}

/* The formats a program says it views a mutable swapchain's images as. */
static const VkImageFormatListCreateInfo *view_formats(const VkSwapchainCreateInfoKHR *info)
{
    for (const VkBaseInStructure *s = info->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
            return (const VkImageFormatListCreateInfo *)s;
    return NULL;
}

/* One image: its buffer, brought into the driver, and when copying, an
 * image of the program's own to draw into. */
static VkResult own_image(struct device *dev, struct swapchain *sc, const VkSwapchainCreateInfoKHR *info,
                          const VkPhysicalDeviceMemoryProperties *mem, struct image *im)
{
    VkDevice d = dev->o.real;
    im->ahb = cham_window_new_buffer((int)sc->width, (int)sc->height,
                                     sc->deep ? CHAM_BUFFER_DEEP : sc->bgra ? CHAM_BUFFER_BGRA : CHAM_BUFFER_RGBA, 0);
    if (!im->ahb)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkExternalMemoryImageCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                                .handleTypes =
                                                    VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
    VkImageFormatListCreateInfo list = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
                                        .viewFormatCount = 2, .pViewFormats = both_of(shown_format(sc))};
    if (sc->both)
        external.pNext = &list;
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &external,
                             .flags = sc->both ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                             .imageType = VK_IMAGE_TYPE_2D, .format = shown_format(sc),
                             .extent = {sc->width, sc->height, 1}, .mipLevels = 1, .arrayLayers = 1,
                             .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
                             .usage = sc->copy ? OWN_SHOWN_USAGE
                                               : info->imageUsage,
                             .sharingMode = sc->copy ? VK_SHARING_MODE_EXCLUSIVE : info->imageSharingMode,
                             .queueFamilyIndexCount = sc->copy ? 0 : info->queueFamilyIndexCount,
                             .pQueueFamilyIndices = sc->copy ? NULL : info->pQueueFamilyIndices,
                             .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkResult r = DEV_FN(&dev->o, vkCreateImage)(d, &ici, NULL, &im->shown);
    if (r != VK_SUCCESS)
        return r;
    VkAndroidHardwareBufferPropertiesANDROID props = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    r = ((PFN_vkGetAndroidHardwareBufferPropertiesANDROID)dev->own.ahb_properties)(d, im->ahb, &props);
    if (r != VK_SUCCESS)
        return r;
    VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                                               .image = im->shown};
    VkImportAndroidHardwareBufferInfoANDROID import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, .pNext = &dedicated,
        .buffer = im->ahb};
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &import,
                                .allocationSize = props.allocationSize,
                                .memoryTypeIndex = memory_type(mem, props.memoryTypeBits)};
    r = DEV_FN(&dev->o, vkAllocateMemory)(d, &mai, NULL, &im->shown_memory);
    if (r == VK_SUCCESS)
        r = DEV_FN(&dev->o, vkBindImageMemory)(d, im->shown, im->shown_memory, 0);
    if (r != VK_SUCCESS || !sc->copy)
        return r;

    VkImageCreateInfo drawn = ici;
    drawn.pNext = NULL;
    drawn.format = info->imageFormat;
    /* What the extension says such a swapchain's images are made with. */
    const VkImageFormatListCreateInfo *views = view_formats(info);
    VkImageFormatListCreateInfo theirs;
    drawn.flags = 0;
    if (info->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) {
        drawn.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        if (views) {
            theirs = *views;
            theirs.pNext = NULL;
            drawn.pNext = &theirs;
        }
    }
    drawn.usage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    drawn.sharingMode = info->imageSharingMode;
    drawn.queueFamilyIndexCount = info->queueFamilyIndexCount;
    drawn.pQueueFamilyIndices = info->pQueueFamilyIndices;
    r = DEV_FN(&dev->o, vkCreateImage)(d, &drawn, NULL, &im->drawn);
    if (r != VK_SUCCESS)
        return r;
    VkMemoryRequirements need;
    DEV_FN(&dev->o, vkGetImageMemoryRequirements)(d, im->drawn, &need);
    VkMemoryAllocateInfo plain = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
                                  .memoryTypeIndex = memory_type(mem, need.memoryTypeBits)};
    r = DEV_FN(&dev->o, vkAllocateMemory)(d, &plain, NULL, &im->drawn_memory);
    if (r == VK_SUCCESS)
        r = DEV_FN(&dev->o, vkBindImageMemory)(d, im->drawn, im->drawn_memory, 0);
    return r;
}

/* Why not, or NULL: the swapchain is made of the driver's own images. */
/* The buffers are plain rows of pixels (see cham_window_new_buffer), so the
 * images on them are linear; ask the driver whether it draws into those. */
static int own_linear_ok(struct physical *physical, VkFormat format, VkImageUsageFlags usage, int srgb_view)
{
    PFN_vkGetPhysicalDeviceImageFormatProperties2 query =
        INST_FN(&physical->o, vkGetPhysicalDeviceImageFormatProperties2);
    if (!query)
        return 0;
    VkImageFormatListCreateInfo list = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
                                        .viewFormatCount = 2, .pViewFormats = both_of(format)};
    VkPhysicalDeviceExternalImageFormatInfo external = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .pNext = srgb_view ? &list : NULL,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID};
    VkPhysicalDeviceImageFormatInfo2 fi = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                                           .pNext = &external, .format = format,
                                           .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_LINEAR,
                                           .usage = usage,
                                           .flags = srgb_view ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0};
    VkExternalImageFormatProperties ext_props = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 props = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &ext_props};
    if (query(physical->o.real, &fi, &props) != VK_SUCCESS)
        return 0;
    return (ext_props.externalMemoryProperties.externalMemoryFeatures &
            VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
}

static const char *own_create(struct device *dev, struct swapchain *sc, const VkSwapchainCreateInfoKHR *info)
{
    if (!own_wanted())
        return "CHAMELEON_VULKAN_WSI=android";
    if (!dev->own.ok)
        return "Android's driver can't bring its buffers in or give sync files";
    int mutable = info->flags == VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
    if (info->imageArrayLayers != 1 || (info->flags && !mutable))
        return "layered or special images";
    sc->deep = info->imageFormat == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    if (sc->deep && (sc->surface->x11 || !cham_window_makes(CHAM_BUFFER_DEEP)))
        return sc->surface->x11 ? "an X11 window shows no 10-bit buffers" : "the phone makes no 10-bit buffers";
    sc->bgra = is_bgra(info->imageFormat);
    if (sc->bgra && !cham_window_makes(CHAM_BUFFER_BGRA))
        return "the phone makes no BGRA buffers";
    if (!sc->deep && !sc->bgra && info->imageFormat != VK_FORMAT_R8G8B8A8_UNORM &&
        info->imageFormat != VK_FORMAT_R8G8B8A8_SRGB)
        return "another format";
    sc->format = info->imageFormat;
    sc->width = info->imageExtent.width;
    sc->height = info->imageExtent.height;
    /* sRGB on the plain images themselves, viewed as sRGB (see the top). */
    int srgb = info->imageFormat == VK_FORMAT_R8G8B8A8_SRGB || info->imageFormat == VK_FORMAT_B8G8R8A8_SRGB;
    int direct = !(info->imageUsage & ~OWN_DIRECT_USAGE);
    /* A mutable one's views on them too, if they are those two formats. */
    const VkImageFormatListCreateInfo *views = mutable ? view_formats(info) : NULL;
    int two = 0;
    if (mutable && (!views || !views->viewFormatCount))
        direct = 0;
    for (uint32_t i = 0; views && i < views->viewFormatCount; i++) {
        VkFormat f = views->pViewFormats[i];
        if (f == shown_format(sc))
            continue;
        two = 1;
        if (sc->deep || f != both_of(shown_format(sc))[1])
            direct = 0;
    }
    sc->srgb_view = srgb && direct;
    sc->both = direct && (srgb || two);
    sc->copy = !direct;
    /* Enough for a program that draws faster than the compositor takes
     * frames never to wait for one (mailbox), as a Linux driver has. */
    uint32_t count = sc->fifo ? 3 : 5;
    if (info->minImageCount > count)
        count = info->minImageCount;
    if (count > OWN_IMAGES_MAX)
        return "too many images";

    if (sc->both && !own_linear_ok(dev->physical, shown_format(sc), info->imageUsage, 1)) {
        sc->srgb_view = sc->both = 0; /* the driver can't view them as sRGB: copied */
        sc->copy = 1;
    }
    if (!own_linear_ok(dev->physical, shown_format(sc), sc->copy ? OWN_SHOWN_USAGE : info->imageUsage, 0))
        return sc->bgra ? "Android's driver can't draw into BGRA buffers"
                        : "Android's driver can't draw into plain buffers";

    VkDevice d = dev->o.real;
    VkExportSemaphoreCreateInfo exportable = {.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
                                              .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &exportable};
    if (DEV_FN(&dev->o, vkCreateSemaphore)(d, &sci, NULL, &sc->ready) != VK_SUCCESS) {
        sc->ready = VK_NULL_HANDLE;
        return "no semaphore to export";
    }
    VkPhysicalDeviceMemoryProperties mem;
    INST_FN(&dev->physical->o, vkGetPhysicalDeviceMemoryProperties)(dev->physical->o.real, &mem);
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (sc->count = 0; sc->count < count; sc->count++) {
        struct image *im = &sc->images[sc->count];
        VkResult r = own_image(dev, sc, info, &mem, im);
        if (r == VK_SUCCESS)
            r = DEV_FN(&dev->o, vkCreateFence)(d, &fci, NULL, &im->done);
        if (r != VK_SUCCESS) {
            int allocated = im->ahb != NULL;
            sc->count++; /* its parts are freed too */
            own_free(dev, sc);
            return allocated ? "Android's driver takes no such buffer" : "no Android buffer of that size";
        }
    }
    return NULL;
}

/* Copies are recorded for the family of the queue presenting. */
static VkResult own_copies(struct device *dev, struct swapchain *sc, uint32_t family)
{
    VkDevice d = dev->o.real;
    if (sc->pool && sc->pool_family == family)
        return VK_SUCCESS;
    if (sc->pool) {
        for (uint32_t i = 0; i < sc->count; i++) {
            if (sc->images[i].submitted)
                DEV_FN(&dev->o, vkWaitForFences)(d, 1, &sc->images[i].done, VK_TRUE, UINT64_MAX);
            DEV_FN(&dev->o, vkFreeCommandBuffers)(d, sc->pool, 1, &sc->images[i].copy);
            sc->images[i].copy = VK_NULL_HANDLE;
        }
        DEV_FN(&dev->o, vkDestroyCommandPool)(d, sc->pool, NULL);
        sc->pool = VK_NULL_HANDLE;
    }
    VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .queueFamilyIndex = family};
    VkResult r = DEV_FN(&dev->o, vkCreateCommandPool)(d, &cpci, NULL, &sc->pool);
    if (r != VK_SUCCESS) {
        sc->pool = VK_NULL_HANDLE;
        return r;
    }
    sc->pool_family = family;
    const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    const VkImageSubresourceLayers layers = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    for (uint32_t i = 0; i < sc->count; i++) {
        struct image *im = &sc->images[i];
        VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                            .commandPool = sc->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                            .commandBufferCount = 1};
        r = DEV_FN(&dev->o, vkAllocateCommandBuffers)(d, &cbai, &im->copy);
        if (r != VK_SUCCESS) {
            im->copy = VK_NULL_HANDLE;
            return r;
        }
        VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                          .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT};
        DEV_FN(&dev->o, vkBeginCommandBuffer)(im->copy, &begin);
        VkImageMemoryBarrier before[2] = {
            {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
             .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
             .image = im->drawn, .subresourceRange = all},
            {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
             .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
             .image = im->shown, .subresourceRange = all}};
        DEV_FN(&dev->o, vkCmdPipelineBarrier)(im->copy, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, before);
        VkImageCopy region = {.srcSubresource = layers, .dstSubresource = layers,
                              .extent = {sc->width, sc->height, 1}};
        DEV_FN(&dev->o, vkCmdCopyImage)(im->copy, im->drawn, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, im->shown,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        VkImageMemoryBarrier after[2] = {before[0], before[1]};
        after[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        after[0].dstAccessMask = 0;
        after[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        after[0].newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        after[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        after[1].dstAccessMask = 0;
        after[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        after[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        DEV_FN(&dev->o, vkCmdPipelineBarrier)(im->copy, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                              VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 2, after);
        r = DEV_FN(&dev->o, vkEndCommandBuffer)(im->copy);
        if (r != VK_SUCCESS)
            return r;
    }
    return VK_SUCCESS;
}

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static VkResult own_acquire(struct device *dev, struct swapchain *sc, uint64_t timeout, VkSemaphore semaphore,
                            VkFence fence, uint32_t *index)
{
    uint64_t deadline = timeout == UINT64_MAX ? UINT64_MAX : now_ns() + timeout;
    uint32_t held_by_program = 0;
    for (uint32_t i = 0; i < sc->count; i++)
        held_by_program += sc->images[i].acquired;
    if (held_by_program == sc->count)
        return timeout ? VK_TIMEOUT : VK_NOT_READY;
    struct surface *s = sc->surface;
    pthread_mutex_lock(&s->lock);
    for (;;) {
        for (uint32_t k = 0; k < sc->count; k++) {
            uint32_t i = (sc->turn + k) % sc->count;
            struct image *im = &sc->images[i];
            if (im->acquired || cham_window_held(s->w, im->ahb))
                continue;
            pthread_mutex_unlock(&s->lock);
            /* Nothing to wait for on the GPU: a sync file of -1 is one
             * that has signalled. */
            if (semaphore) {
                VkImportSemaphoreFdInfoKHR is = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
                                                 .semaphore = semaphore,
                                                 .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT,
                                                 .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                                                 .fd = -1};
                VkResult r = dev->own.import_semaphore_fd(dev->o.real, &is);
                if (r != VK_SUCCESS)
                    return r;
            }
            if (fence) {
                VkImportFenceFdInfoKHR is = {.sType = VK_STRUCTURE_TYPE_IMPORT_FENCE_FD_INFO_KHR, .fence = fence,
                                             .flags = VK_FENCE_IMPORT_TEMPORARY_BIT,
                                             .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT, .fd = -1};
                VkResult r = dev->own.import_fence_fd(dev->o.real, &is);
                if (r != VK_SUCCESS)
                    return r;
            }
            im->acquired = 1;
            sc->turn = (i + 1) % sc->count;
            *index = i;
            return VK_SUCCESS;
        }
        /* The compositor holds the rest: wait for it to give one back. */
        uint64_t now = now_ns();
        if (timeout == 0 || now >= deadline) {
            pthread_mutex_unlock(&s->lock);
            return timeout ? VK_TIMEOUT : VK_NOT_READY;
        }
        int ms = deadline == UINT64_MAX ? -1 : (int)((deadline - now + 999999) / 1000000);
        int lost = cham_window_events(s->w, ms) != 0;
        if (cham_frame_timed()) {
            cham_frame_time(CHAM_FT_WAIT_ACQUIRE, now_ns() - now);
            cham_frame_images((int)sc->count);
            cham_frame_why(CHAM_FW_WAIT_HELD);
        }
        if (lost) {
            pthread_mutex_unlock(&s->lock);
            return VK_ERROR_SURFACE_LOST_KHR;
        }
    }
}

/* The submit of one presented image: the program's semaphores waited for
 * (by the first of a present's), its copy, the semaphore whose sync file
 * goes with the buffer. Gives the sync file, or -1. */
static VkResult own_submit(struct queue *q, struct swapchain *sc, uint32_t index, const VkPresentInfoKHR *info,
                           int waits, int *sync_file)
{
    struct device *dev = q->device;
    struct image *im = &sc->images[index];
    VkDevice d = dev->o.real;
    *sync_file = -1;
    if (sc->copy && own_copies(dev, sc, q->family) != VK_SUCCESS)
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (im->submitted) {
        DEV_FN(&dev->o, vkWaitForFences)(d, 1, &im->done, VK_TRUE, UINT64_MAX);
        DEV_FN(&dev->o, vkResetFences)(d, 1, &im->done);
        im->submitted = 0;
    }
    VkPipelineStageFlags stages[16], *stage = stages;
    uint32_t n = waits ? info->waitSemaphoreCount : 0;
    if (n > 16 && !(stage = malloc(n * sizeof *stage)))
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < n; i++)
        stage[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = n,
                           .pWaitSemaphores = info->pWaitSemaphores, .pWaitDstStageMask = stage,
                           .commandBufferCount = sc->copy ? 1 : 0, .pCommandBuffers = &im->copy,
                           .signalSemaphoreCount = 1, .pSignalSemaphores = &sc->ready};
    VkResult r = DEV_FN(&q->o, vkQueueSubmit)(q->o.real, 1, &submit, im->done);
    if (stage != stages)
        free(stage);
    if (r != VK_SUCCESS)
        return r;
    im->submitted = 1;
    VkSemaphoreGetFdInfoKHR get = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, .semaphore = sc->ready,
                                   .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
    if (dev->own.get_semaphore_fd(d, &get, sync_file) != VK_SUCCESS) {
        /* No sync file: the semaphore is waited for on the queue (so it can
         * be signalled again), and the frame on the CPU. */
        VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo drain = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
                              .pWaitSemaphores = &sc->ready, .pWaitDstStageMask = &all};
        DEV_FN(&q->o, vkQueueSubmit)(q->o.real, 1, &drain, VK_NULL_HANDLE);
        DEV_FN(&dev->o, vkWaitForFences)(d, 1, &im->done, VK_TRUE, UINT64_MAX);
        *sync_file = -1;
    }
    return VK_SUCCESS;
}

/* ---- swapchains ---- */

VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *pCreateInfo,
                                                        const VkAllocationCallbacks *pAllocator,
                                                        VkSwapchainKHR *pSwapchain)
{
    struct device *dev = (struct device *)device;
    struct inst_obj *p = &dev->physical->o;
    struct surface *s = surface_for(dev->physical->instance, pCreateInfo->surface, 0);
    struct swapchain *sc = calloc(1, sizeof *sc);
    if (!sc)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    sc->surface = s;
    sc->fifo = pCreateInfo->presentMode != VK_PRESENT_MODE_MAILBOX_KHR;
    struct swapchain *old = pCreateInfo->oldSwapchain ? swapchain_for(dev, pCreateInfo->oldSwapchain, 0) : NULL;

    const char *why = s ? own_create(dev, sc, pCreateInfo) : "not a window of this driver";
    if (!why) {
        static int said;
        if (!said++)
            cham_info("vulkan: windows get this driver's own swapchains (%u images%s)", sc->count,
                      sc->copy ? ", each copied into its buffer" : sc->srgb_view ? ", sRGB through views" : "");
        static int told;
        if ((pCreateInfo->imageFormat == VK_FORMAT_R8G8B8A8_SRGB ||
             pCreateInfo->imageFormat == VK_FORMAT_B8G8R8A8_SRGB) && !told++)
            cham_info("vulkan: an sRGB swapchain (image use 0x%x): %s", (unsigned)pCreateInfo->imageUsage,
                      sc->srgb_view ? "drawn without a copy" : "each frame copied");
        sc->own = 1;
        sc->real = (VkSwapchainKHR)(uintptr_t)sc;
    } else if (s && (pCreateInfo->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)) {
        cham_log("vulkan: refusing a window's swapchain of a mutable format: %s", why);
        free(sc);
        return VK_ERROR_INITIALIZATION_FAILED;
    } else if (s && pCreateInfo->imageFormat != VK_FORMAT_R8G8B8A8_UNORM &&
               pCreateInfo->imageFormat != VK_FORMAT_R8G8B8A8_SRGB) {
        /* Android's swapchain would make buffers of that format, which the
         * window's reader (8-bit RGBA) doesn't take: nothing would show. */
        cham_log("vulkan: refusing a window's swapchain of format %d: %s", (int)pCreateInfo->imageFormat, why);
        free(sc);
        return VK_ERROR_INITIALIZATION_FAILED;
    } else {
        static int said;
        if (s && dev->own.ok && !said++)
            cham_log("vulkan: a window gets Android's swapchain: %s", why);
        VkSwapchainCreateInfoKHR info = *pCreateInfo;
        if (old && old->own) /* not Android's to retire */
            info.oldSwapchain = VK_NULL_HANDLE;
        /* The reader takes each frame as it is presented: Android's own mode
         * only decides how its queue behaves, and FIFO loses no frame. */
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        /* Alpha is the compositor's to honour: Android passes it on as it is. */
        VkSurfaceCapabilitiesKHR caps;
        if (INST_FN(p, vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(p->real, info.surface, &caps) == VK_SUCCESS &&
            !(caps.supportedCompositeAlpha & info.compositeAlpha))
            info.compositeAlpha = caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
                                      ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
                                      : (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha &
                                                                      -caps.supportedCompositeAlpha);
        VkResult result = DEV_FN(&dev->o, vkCreateSwapchainKHR)(dev->o.real, &info, pAllocator, &sc->real);
        if (result != VK_SUCCESS) {
            free(sc);
            return result;
        }
    }
    if (s) {
        pthread_mutex_lock(&s->lock);
        cham_window_renew(s->w, pCreateInfo->compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR);
        if (dev->present_wait && !(sc->presents = cham_presents_new(s->w)))
            cham_log("vulkan: a window's frames can't be kept track of; waiting for one won't work");
        pthread_mutex_unlock(&s->lock);
    }
    pthread_mutex_lock(&dev->lock);
    sc->next = dev->swapchains;
    dev->swapchains = sc;
    pthread_mutex_unlock(&dev->lock);
    *pSwapchain = sc->real;
    return VK_SUCCESS;
}

static void presents_free(struct swapchain *sc)
{
    if (!sc->presents)
        return;
    pthread_mutex_lock(&sc->surface->lock);
    cham_presents_free(sc->presents);
    pthread_mutex_unlock(&sc->surface->lock);
    sc->presents = NULL;
}

VKAPI_ATTR void VKAPI_CALL cham_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                     const VkAllocationCallbacks *pAllocator)
{
    struct device *dev = (struct device *)device;
    struct swapchain *sc = swapchain_for(dev, swapchain, 1);
    if (sc)
        presents_free(sc);
    if (sc && sc->own)
        own_free(dev, sc);
    else if (swapchain)
        DEV_FN(&dev->o, vkDestroySwapchainKHR)(dev->o.real, swapchain, pAllocator);
    free(sc);
}

void cham_wsi_device_gone(struct device *dev)
{
    while (dev->swapchains) {
        struct swapchain *sc = dev->swapchains;
        dev->swapchains = sc->next;
        presents_free(sc);
        if (sc->own)
            own_free(dev, sc);
        free(sc);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                           uint32_t *pSwapchainImageCount, VkImage *pSwapchainImages)
{
    struct device *dev = (struct device *)device;
    struct swapchain *sc = swapchain_for(dev, swapchain, 0);
    if (!sc || !sc->own)
        return DEV_FN(&dev->o, vkGetSwapchainImagesKHR)(dev->o.real, swapchain, pSwapchainImageCount,
                                                        pSwapchainImages);
    VkImage *all = malloc(sc->count * sizeof *all);
    if (!all)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < sc->count; i++)
        all[i] = sc->copy ? sc->images[i].drawn : sc->images[i].shown;
    return give(all, sc->count, sizeof *all, pSwapchainImageCount, pSwapchainImages);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain,
                                                         uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                                                         uint32_t *pImageIndex)
{
    struct device *dev = (struct device *)device;
    struct swapchain *sc = swapchain_for(dev, swapchain, 0);
    uint64_t t = cham_frame_timed() ? now_ns() : 0;
    VkResult r = sc && sc->own
                     ? own_acquire(dev, sc, timeout, semaphore, fence, pImageIndex)
                     : DEV_FN(&dev->o, vkAcquireNextImageKHR)(dev->o.real, swapchain, timeout, semaphore, fence,
                                                             pImageIndex);
    if (t)
        cham_frame_time(CHAM_FT_ACQUIRE, now_ns() - t);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkAcquireNextImage2KHR(VkDevice device,
                                                          const VkAcquireNextImageInfoKHR *pAcquireInfo,
                                                          uint32_t *pImageIndex)
{
    struct device *dev = (struct device *)device;
    struct swapchain *sc = swapchain_for(dev, pAcquireInfo->swapchain, 0);
    uint64_t t = cham_frame_timed() ? now_ns() : 0;
    VkResult r = sc && sc->own /* one device: its one device mask */
                     ? own_acquire(dev, sc, pAcquireInfo->timeout, pAcquireInfo->semaphore, pAcquireInfo->fence,
                                   pImageIndex)
                     : DEV_FN(&dev->o, vkAcquireNextImage2KHR)(dev->o.real, pAcquireInfo, pImageIndex);
    if (t)
        cham_frame_time(CHAM_FT_ACQUIRE, now_ns() - t);
    return r;
}

int cham_wsi_present_wait_offered(void)
{
    /* Off unless asked for: on a phone KWin showed a Wayland window's frame two
     * refreshes after its present, so a program that waits for each frame
     * before the next would draw at half the display's rate. */
    const char *v = getenv("CHAMELEON_PRESENT_WAIT");
    return v && strcmp(v, "1") == 0 && (cham_wsi_available() || cham_wsi_xcb_available());
}

int cham_wsi_mutable_offered(struct physical *p, const VkExtensionProperties *have, uint32_t n)
{
    VkPhysicalDeviceProperties props;
    INST_FN(&p->o, vkGetPhysicalDeviceProperties)(p->o.real, &props);
    /* Only on swapchains of the driver's own images; its view formats are
     * named with VK_KHR_image_format_list, part of Vulkan 1.2. */
    return own_wanted() && props.apiVersion >= VK_API_VERSION_1_1 && listed(have, n, OWN_AHB) &&
           listed(have, n, OWN_SEMAPHORE_FD) && listed(have, n, OWN_FENCE_FD) &&
           (props.apiVersion >= VK_API_VERSION_1_2 || listed(have, n, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME)) &&
           own_linear_ok(p, VK_FORMAT_R8G8B8A8_UNORM,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0);
}

/* Not under the surface's lock: the program presents and acquires in another
 * thread meanwhile. */
VKAPI_ATTR VkResult VKAPI_CALL cham_vkWaitForPresentKHR(VkDevice device, VkSwapchainKHR swapchain, uint64_t presentId,
                                                       uint64_t timeout)
{
    struct swapchain *sc = swapchain_for((struct device *)device, swapchain, 0);
    if (!sc || !sc->presents)
        return VK_ERROR_SURFACE_LOST_KHR;
    int r = cham_presents_wait(sc->presents, presentId, timeout);
    return r == 0 ? VK_SUCCESS : r > 0 ? VK_TIMEOUT : VK_ERROR_SURFACE_LOST_KHR;
}

/* Each swapchain's frame: Android's swapchains queue theirs into the
 * window's reader, from where it goes to the compositor; the driver's own
 * submit theirs and show the buffer. */
VKAPI_ATTR VkResult VKAPI_CALL cham_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *pPresentInfo)
{
    struct queue *q = (struct queue *)queue;
    uint32_t n = pPresentInfo->swapchainCount;
    struct swapchain *list[16], **scs = list;
    VkSwapchainKHR android_list[16], *android = android_list;
    uint32_t android_index_list[16], *android_index = android_index_list;
    VkResult android_result_list[16], *android_results = android_result_list;
    if (n > 16) {
        scs = malloc(n * sizeof *scs);
        android = malloc(n * sizeof *android);
        android_index = malloc(n * sizeof *android_index);
        android_results = malloc(n * sizeof *android_results);
        if (!scs || !android || !android_index || !android_results) {
            free(scs), free(android), free(android_index), free(android_results);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }
    /* Where the frames' time goes, in a recorded session (vendor/window.h). */
    uint64_t begin = cham_frame_begin(), t;
    const char *kind = NULL;
    int kind_w = 0, kind_h = 0;
    /* FIFO: at most one frame ahead of the compositor. */
    uint32_t android_count = 0;
    int waits_left = 1; /* the program's semaphores: for the first submit */
    VkResult result = VK_SUCCESS;
    for (uint32_t i = 0; i < n; i++) {
        struct swapchain *sc = scs[i] = swapchain_for(q->device, pPresentInfo->pSwapchains[i], 0);
        if (sc && sc->surface && sc->fifo) {
            t = begin ? now_ns() : 0;
            pthread_mutex_lock(&sc->surface->lock);
            int lost = cham_window_wait_frame(sc->surface->w) != 0;
            pthread_mutex_unlock(&sc->surface->lock);
            if (begin)
                cham_frame_time(CHAM_FT_PACE, now_ns() - t), cham_frame_why(CHAM_FW_PACE);
            if (lost) {
                result = VK_ERROR_SURFACE_LOST_KHR;
                goto done;
            }
        }
        if (!sc || !sc->own) {
            android[android_count] = pPresentInfo->pSwapchains[i];
            android_index[android_count++] = pPresentInfo->pImageIndices[i];
        }
    }

    const VkPresentIdKHR *ids = NULL; /* the frames' numbers, if they have any */
    for (const VkBaseInStructure *s = pPresentInfo->pNext; s; s = s->pNext)
        if (s->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR)
            ids = (const VkPresentIdKHR *)s;

    VkResult android_result = VK_SUCCESS;
    if (android_count) {
        VkPresentInfoKHR info = *pPresentInfo;
        static const VkStructureType k_id = VK_STRUCTURE_TYPE_PRESENT_ID_KHR;
        struct taken own;
        cham_chain_take(&info, &k_id, 1, &own);
        info.swapchainCount = android_count;
        info.pSwapchains = android;
        info.pImageIndices = android_index;
        info.pResults = android_results;
        if (android_count < n) { /* the program's semaphores go to the submits below */
            info.waitSemaphoreCount = 0;
            info.pWaitSemaphores = NULL;
        } else {
            waits_left = 0;
        }
        t = begin ? now_ns() : 0;
        android_result = DEV_FN(&q->o, vkQueuePresentKHR)(q->o.real, &info);
        cham_chain_put_back(&own);
        if (begin)
            cham_frame_time(CHAM_FT_DRIVER, now_ns() - t);
    }

    for (uint32_t i = 0, a = 0; i < n; i++) {
        struct swapchain *sc = scs[i];
        VkResult one;
        int width = 0, height = 0, now_w = 0, now_h = 0, lost;
        uint64_t number = ids && ids->pPresentIds ? ids->pPresentIds[i] : 0;
        if (!sc || !sc->own) {
            one = android_count ? android_results[a++] : android_result;
            if (!sc || !sc->surface || (one != VK_SUCCESS && one != VK_SUBOPTIMAL_KHR))
                goto result;
            pthread_mutex_lock(&sc->surface->lock);
            if (sc->presents)
                cham_window_track(sc->surface->w, sc->presents, number);
            lost = cham_window_commit(sc->surface->w, sc->fifo, 0, 0, NULL, 0, 0, &width, &height) != 0;
            kind = sc->surface->x11 ? "a Vulkan X11 window on Android's swapchain"
                                    : "a Vulkan window on Android's swapchain";
        } else {
            int sync_file = -1;
            uint32_t index = pPresentInfo->pImageIndices[i];
            t = begin ? now_ns() : 0;
            one = index < sc->count ? own_submit(q, sc, index, pPresentInfo, waits_left, &sync_file)
                                    : VK_ERROR_OUT_OF_DATE_KHR;
            if (begin)
                cham_frame_time(CHAM_FT_DRIVER, now_ns() - t);
            waits_left = 0;
            if (one != VK_SUCCESS)
                goto result;
            sc->images[index].acquired = 0;
            pthread_mutex_lock(&sc->surface->lock);
            if (sc->presents)
                cham_window_track(sc->surface->w, sc->presents, number);
            lost = cham_window_show(sc->surface->w, sc->images[index].ahb, sync_file, sc->fifo, &width, &height) != 0;
            kind = sc->surface->x11 ? (sc->copy ? "a Vulkan X11 window on this driver's swapchain with a copy"
                                                : "a Vulkan X11 window on this driver's swapchain")
                                    : (sc->copy ? "a Vulkan window on this driver's swapchain with a copy"
                                                : "a Vulkan window on this driver's swapchain");
        }
        if (lost)
            kind = NULL;
        else
            kind_w = width, kind_h = height;
        /* An X11 window that has changed size: the program should make a
         * swapchain of its new size. */
        int resized = !lost && sc->surface->x11 &&
                      cham_window_x11_size(sc->surface->w, 0, &now_w, &now_h, NULL) == 0 &&
                      (now_w != width || now_h != height);
        pthread_mutex_unlock(&sc->surface->lock);
        if (lost)
            one = VK_ERROR_SURFACE_LOST_KHR;
        else if (resized && one == VK_SUCCESS)
            one = VK_SUBOPTIMAL_KHR;
    result:
        if (one < 0 && sc && sc->presents)
            cham_presents_lost(sc->presents);
        if (pPresentInfo->pResults)
            pPresentInfo->pResults[i] = one;
        /* The call's result: the first error, else suboptimal if any is. */
        if (one < 0 && result >= 0)
            result = one;
        else if (one == VK_SUBOPTIMAL_KHR && result == VK_SUCCESS)
            result = one;
    }
done:
    cham_frame_end(begin, kind, kind_w, kind_h);
    if (scs != list) {
        free(scs), free(android), free(android_index), free(android_results);
    }
    return result;
}

/* ---- the commands that act on an sRGB swapchain's plain images ----
 *
 * Drawing through views is sRGB already. What acts on an image itself sees
 * plain RGBA: a clear would store its colour unencoded, a blit or resolve
 * would neither decode the image as a source nor encode it as a target.
 * Copies move bits, which is what they do with sRGB images too. */

/* The sRGB swapchain whose plain image `image` is, or NULL. */
static struct swapchain *srgb_owner(struct device *dev, VkImage image)
{
    struct swapchain *found = NULL;
    pthread_mutex_lock(&dev->lock);
    for (struct swapchain *sc = dev->swapchains; sc && !found; sc = sc->next)
        if (sc->own && sc->srgb_view)
            for (uint32_t i = 0; i < sc->count && !found; i++)
                if (sc->images[i].shown == image)
                    found = sc;
    pthread_mutex_unlock(&dev->lock);
    return found;
}

static float srgb_encode(float linear)
{
    if (!(linear > 0)) /* also NaN */
        return 0;
    if (linear >= 1)
        return 1;
    return linear <= 0.0031308f ? 12.92f * linear : 1.055f * powf(linear, 1 / 2.4f) - 0.055f;
}

/* The swapchain's sRGB image number `t` (0 for a source, 1 for a target),
 * the size of its images, made the first time. */
static VkImage srgb_temp(struct device *dev, struct swapchain *sc, int t)
{
    pthread_mutex_lock(&dev->lock);
    VkImage image = sc->temp[t];
    if (!image) {
        VkDevice d = dev->o.real;
        VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                 .format = sc->bgra ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB,
                                 .extent = {sc->width, sc->height, 1},
                                 .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                 .tiling = VK_IMAGE_TILING_OPTIMAL,
                                 .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                                 .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VkPhysicalDeviceMemoryProperties mem;
        INST_FN(&dev->physical->o, vkGetPhysicalDeviceMemoryProperties)(dev->physical->o.real, &mem);
        VkMemoryRequirements need;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (DEV_FN(&dev->o, vkCreateImage)(d, &ici, NULL, &image) == VK_SUCCESS) {
            DEV_FN(&dev->o, vkGetImageMemoryRequirements)(d, image, &need);
            VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                        .allocationSize = need.size,
                                        .memoryTypeIndex = memory_type(&mem, need.memoryTypeBits)};
            if (DEV_FN(&dev->o, vkAllocateMemory)(d, &mai, NULL, &memory) != VK_SUCCESS ||
                DEV_FN(&dev->o, vkBindImageMemory)(d, image, memory, 0) != VK_SUCCESS) {
                if (memory)
                    DEV_FN(&dev->o, vkFreeMemory)(d, memory, NULL);
                DEV_FN(&dev->o, vkDestroyImage)(d, image, NULL);
                image = VK_NULL_HANDLE;
                memory = VK_NULL_HANDLE;
            }
        } else {
            image = VK_NULL_HANDLE;
        }
        sc->temp[t] = image;
        sc->temp_memory[t] = memory;
        if (!image)
            cham_log("vulkan: no sRGB image for a blit on an sRGB window: its colours come out wrong");
    }
    pthread_mutex_unlock(&dev->lock);
    return image;
}

/* A sRGB image of ours, its earlier use done, becomes a transfer target
 * (its contents dropped), or the target it was becomes a source. */
static void temp_barrier(struct cmd *c, VkImage image, int to_source)
{
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                              .srcAccessMask = to_source ? VK_ACCESS_TRANSFER_WRITE_BIT
                                                         : VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                              .dstAccessMask = to_source ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT,
                              .oldLayout = to_source ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                              .newLayout = to_source ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                                     : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
                              .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    DEV_FN(&c->o, vkCmdPipelineBarrier)(c->o.real, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                        0, NULL, 0, NULL, 1, &b);
}

/* The rectangle two corners of a blit span, as a copy region between the
 * same place of two images of one size. */
static VkImageCopy rect_copy(const VkOffset3D corner[2], VkImageSubresourceLayers layers)
{
    int32_t x0 = corner[0].x < corner[1].x ? corner[0].x : corner[1].x;
    int32_t x1 = corner[0].x < corner[1].x ? corner[1].x : corner[0].x;
    int32_t y0 = corner[0].y < corner[1].y ? corner[0].y : corner[1].y;
    int32_t y1 = corner[0].y < corner[1].y ? corner[1].y : corner[0].y;
    layers.mipLevel = 0;
    VkImageCopy copy = {.srcSubresource = layers, .srcOffset = {x0, y0, 0}, .dstSubresource = layers,
                        .dstOffset = {x0, y0, 0}, .extent = {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 1}};
    return copy;
}

VKAPI_ATTR void VKAPI_CALL cham_vkCmdClearColorImage(VkCommandBuffer commandBuffer, VkImage image,
                                                    VkImageLayout imageLayout, const VkClearColorValue *pColor,
                                                    uint32_t rangeCount, const VkImageSubresourceRange *pRanges)
{
    struct cmd *c = (struct cmd *)commandBuffer;
    VkClearColorValue encoded;
    if (pColor && srgb_owner(c->device, image)) {
        encoded = *pColor;
        for (int k = 0; k < 3; k++)
            encoded.float32[k] = srgb_encode(pColor->float32[k]);
        pColor = &encoded;
    }
    DEV_FN(&c->o, vkCmdClearColorImage)(c->o.real, image, imageLayout, pColor, rangeCount, pRanges);
}

/* A blit (resolve: filter < 0, regions are VkImageResolve) with sRGB images
 * of ours standing in for the swapchain's plain ones: a source is copied
 * into one first, a target is blitted into one and copied out of it. */
static void blit(struct cmd *c, VkImage src, VkImageLayout src_layout, VkImage dst, VkImageLayout dst_layout,
                 uint32_t n, const VkImageBlit *blits, const VkImageResolve *resolves, int filter)
{
    struct device *dev = c->device;
    struct swapchain *from = filter >= 0 ? srgb_owner(dev, src) : NULL; /* a resolve's source is multisampled */
    struct swapchain *to = srgb_owner(dev, dst);
    VkImage src_temp = from ? srgb_temp(dev, from, 0) : VK_NULL_HANDLE;
    VkImage dst_temp = to ? srgb_temp(dev, to, 1) : VK_NULL_HANDLE;
    VkImage s = src_temp ? src_temp : src, t = dst_temp ? dst_temp : dst;
    VkImageLayout sl = src_temp ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : src_layout;
    VkImageLayout tl = dst_temp ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : dst_layout;
    VkImageSubresourceLayers one = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};

    if (src_temp) {
        temp_barrier(c, src_temp, 0);
        for (uint32_t i = 0; i < n; i++) {
            VkImageCopy copy = rect_copy(blits[i].srcOffsets, one);
            if (copy.extent.width && copy.extent.height)
                DEV_FN(&c->o, vkCmdCopyImage)(c->o.real, src, src_layout, src_temp,
                                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        }
        temp_barrier(c, src_temp, 1);
    }
    if (dst_temp)
        temp_barrier(c, dst_temp, 0);
    if (filter >= 0) {
        VkImageBlit *b = malloc(n * sizeof *b);
        if (!b)
            return;
        for (uint32_t i = 0; i < n; i++) {
            b[i] = blits[i];
            if (src_temp)
                b[i].srcSubresource = one;
            if (dst_temp)
                b[i].dstSubresource = one;
        }
        DEV_FN(&c->o, vkCmdBlitImage)(c->o.real, s, sl, t, tl, n, b, (VkFilter)filter);
        free(b);
    } else {
        VkImageResolve *r = malloc(n * sizeof *r);
        if (!r)
            return;
        for (uint32_t i = 0; i < n; i++) {
            r[i] = resolves[i];
            if (dst_temp)
                r[i].dstSubresource = one;
        }
        DEV_FN(&c->o, vkCmdResolveImage)(c->o.real, s, sl, t, tl, n, r);
        free(r);
    }
    if (dst_temp) {
        temp_barrier(c, dst_temp, 1);
        for (uint32_t i = 0; i < n; i++) {
            VkOffset3D corner[2];
            if (filter >= 0) {
                corner[0] = blits[i].dstOffsets[0];
                corner[1] = blits[i].dstOffsets[1];
            } else {
                corner[0] = resolves[i].dstOffset;
                corner[1] = (VkOffset3D){resolves[i].dstOffset.x + (int32_t)resolves[i].extent.width,
                                         resolves[i].dstOffset.y + (int32_t)resolves[i].extent.height, 1};
            }
            VkImageCopy copy = rect_copy(corner, one);
            copy.dstSubresource = filter >= 0 ? blits[i].dstSubresource : resolves[i].dstSubresource;
            if (copy.extent.width && copy.extent.height)
                DEV_FN(&c->o, vkCmdCopyImage)(c->o.real, dst_temp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                                              dst_layout, 1, &copy);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL cham_vkCmdBlitImage(VkCommandBuffer commandBuffer, VkImage srcImage,
                                              VkImageLayout srcImageLayout, VkImage dstImage,
                                              VkImageLayout dstImageLayout, uint32_t regionCount,
                                              const VkImageBlit *pRegions, VkFilter filter)
{
    struct cmd *c = (struct cmd *)commandBuffer;
    if (!srgb_owner(c->device, srcImage) && !srgb_owner(c->device, dstImage)) {
        DEV_FN(&c->o, vkCmdBlitImage)(c->o.real, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount,
                                      pRegions, filter);
        return;
    }
    blit(c, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, pRegions, NULL, (int)filter);
}

VKAPI_ATTR void VKAPI_CALL cham_vkCmdResolveImage(VkCommandBuffer commandBuffer, VkImage srcImage,
                                                 VkImageLayout srcImageLayout, VkImage dstImage,
                                                 VkImageLayout dstImageLayout, uint32_t regionCount,
                                                 const VkImageResolve *pRegions)
{
    struct cmd *c = (struct cmd *)commandBuffer;
    if (!srgb_owner(c->device, dstImage)) {
        DEV_FN(&c->o, vkCmdResolveImage)(c->o.real, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount,
                                         pRegions);
        return;
    }
    blit(c, srcImage, srcImageLayout, dstImage, dstImageLayout, regionCount, NULL, pRegions, -1);
}

/* The same in Vulkan 1.3's form: put into 1.0's when it concerns ours. */
static void blit2(VkCommandBuffer commandBuffer, const VkBlitImageInfo2 *info, PFN_vkCmdBlitImage2 real)
{
    struct cmd *c = (struct cmd *)commandBuffer;
    if (!srgb_owner(c->device, info->srcImage) && !srgb_owner(c->device, info->dstImage)) {
        real(c->o.real, info);
        return;
    }
    VkImageBlit *b = malloc(info->regionCount * sizeof *b);
    if (!b)
        return;
    for (uint32_t i = 0; i < info->regionCount; i++) {
        const VkImageBlit2 *r = &info->pRegions[i];
        b[i] = (VkImageBlit){r->srcSubresource, {r->srcOffsets[0], r->srcOffsets[1]}, r->dstSubresource,
                             {r->dstOffsets[0], r->dstOffsets[1]}};
    }
    blit(c, info->srcImage, info->srcImageLayout, info->dstImage, info->dstImageLayout, info->regionCount, b, NULL,
         (int)info->filter);
    free(b);
}

static void resolve2(VkCommandBuffer commandBuffer, const VkResolveImageInfo2 *info, PFN_vkCmdResolveImage2 real)
{
    struct cmd *c = (struct cmd *)commandBuffer;
    if (!srgb_owner(c->device, info->dstImage)) {
        real(c->o.real, info);
        return;
    }
    VkImageResolve *r = malloc(info->regionCount * sizeof *r);
    if (!r)
        return;
    for (uint32_t i = 0; i < info->regionCount; i++) {
        const VkImageResolve2 *q = &info->pRegions[i];
        r[i] = (VkImageResolve){q->srcSubresource, q->srcOffset, q->dstSubresource, q->dstOffset, q->extent};
    }
    blit(c, info->srcImage, info->srcImageLayout, info->dstImage, info->dstImageLayout, info->regionCount, NULL, r,
         -1);
    free(r);
}

VKAPI_ATTR void VKAPI_CALL cham_vkCmdBlitImage2(VkCommandBuffer commandBuffer, const VkBlitImageInfo2 *pBlitImageInfo)
{
    blit2(commandBuffer, pBlitImageInfo, DEV_FN(&((struct cmd *)commandBuffer)->o, vkCmdBlitImage2));
}

VKAPI_ATTR void VKAPI_CALL cham_vkCmdBlitImage2KHR(VkCommandBuffer commandBuffer,
                                                  const VkBlitImageInfo2 *pBlitImageInfo)
{
    blit2(commandBuffer, pBlitImageInfo, DEV_FN(&((struct cmd *)commandBuffer)->o, vkCmdBlitImage2KHR));
}

VKAPI_ATTR void VKAPI_CALL cham_vkCmdResolveImage2(VkCommandBuffer commandBuffer,
                                                  const VkResolveImageInfo2 *pResolveImageInfo)
{
    resolve2(commandBuffer, pResolveImageInfo, DEV_FN(&((struct cmd *)commandBuffer)->o, vkCmdResolveImage2));
}

VKAPI_ATTR void VKAPI_CALL cham_vkCmdResolveImage2KHR(VkCommandBuffer commandBuffer,
                                                     const VkResolveImageInfo2 *pResolveImageInfo)
{
    resolve2(commandBuffer, pResolveImageInfo, DEV_FN(&((struct cmd *)commandBuffer)->o, vkCmdResolveImage2KHR));
}
