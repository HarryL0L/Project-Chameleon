/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dma-bufs in the card's Vulkan driver (VK_EXT_external_memory_dma_buf):
 * memory imported from a dmabuf of the session - a gbm buffer, a window's
 * buffer, an image another program exported - is the Android buffer behind
 * it, handed to Android's driver as such
 * (VK_ANDROID_external_memory_android_hardware_buffer). Every Android GPU
 * driver takes those; few take dmabufs, and none would know the session's.
 * Memory made to be exported is such a buffer from the start: allocated here,
 * shared with the session like a window's, and brought into the driver the
 * same way, so its dmabuf is one the whole session knows.
 *
 * Android's rules for such memory decide how a dmabuf program is answered:
 *   - an image for it is made with the Android buffer's handle type;
 *   - the memory is imported only for its image (dedicated only), so the
 *     import names its image, as Android's drivers report for their own
 *     buffers too (a driver may fail an import that names none: panvk
 *     crashes later);
 *   - before the image is bound, Android's drivers can't tell what memory
 *     it needs (they answer 0 bytes): this file answers instead, and the
 *     import then takes the Android buffer's own size and memory type.
 *
 * A dmabuf's pixels are found by its DRM format modifier
 * (VK_EXT_image_drm_format_modifier), of which LINEAR is known here.
 */
#define _GNU_SOURCE
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "vulkan.h"

struct ANativeWindow;
struct AHardwareBuffer;
#include <vulkan/vulkan_android.h>

#include "../core/cham_shim.h"
#include "../vendor/vendor.h"
#include "../vendor/window.h"

#define DMABUF VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
#define AHB VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID
#define AHB_EXTENSION "VK_ANDROID_external_memory_android_hardware_buffer"
#define FOREIGN_EXTENSION "VK_EXT_queue_family_foreign"
#define DMABUF_EXTENSION "VK_EXT_external_memory_dma_buf"
#define MODIFIER_EXTENSION "VK_EXT_image_drm_format_modifier"

/* An image the program made for dmabuf memory. */
struct dmabuf_image {
    VkImage image;
    VkFormat format;
    VkExtent3D extent;
    VkImageUsageFlags usage;
    int plain; /* 2D, one level, one layer, one sample: what a session buffer holds */
    int bound;
    int modifier;       /* made with a DRM format modifier, so a program may ask its row length: */
    VkDeviceSize pitch; /* in bytes; 0: not known yet */
    struct dmabuf_image *next;
};

/* Memory whose dmabuf the program may ask for. */
struct dmabuf_memory {
    VkDeviceMemory memory;
    struct cham_bo *bo; /* the session buffer made for it... */
    uint32_t handle;    /* ...as this GEM handle on the render node */
    int fd;             /* or the dmabuf it was imported from (bo NULL) */
    struct dmabuf_memory *next;
};

static const void *in_chain(const void *chain, VkStructureType type)
{
    for (const VkBaseInStructure *s = chain; s; s = s->pNext)
        if (s->sType == type)
            return s;
    return NULL;
}

static void *out_chain(void *chain, VkStructureType type)
{
    for (VkBaseOutStructure *s = chain; s; s = s->pNext)
        if (s->sType == type)
            return s;
    return NULL;
}

/* A structure of a create call's chain taken out and `mine` (NULL: nothing)
 * put in its place for the driver's call: the copy of the first structure (`first`, a
 * pointer to its pNext) points to it, or the structure before it, which may
 * be the program's, until splice_out(). */
struct splice {
    VkBaseInStructure *before;
    const VkBaseInStructure *theirs;
};

static void splice_in(const void **first, const void *old, void *mine, struct splice *s)
{
    const void *instead = ((const VkBaseInStructure *)old)->pNext;
    if (mine) {
        ((VkBaseInStructure *)mine)->pNext = instead;
        instead = mine;
    }
    s->before = NULL;
    s->theirs = old;
    if (*first == old) {
        *first = instead;
        return;
    }
    for (const VkBaseInStructure *b = *first; b; b = b->pNext) {
        if (b->pNext == old) {
            s->before = (VkBaseInStructure *)b;
            s->before->pNext = instead;
            return;
        }
    }
}

static void splice_out(struct splice *s)
{
    if (s->before)
        s->before->pNext = s->theirs;
}

/* ---- what is offered ---- */

static int listed(const VkExtensionProperties *all, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (strcmp(all[i].extensionName, name) == 0)
            return 1;
    return 0;
}

/* dma-bufs can be taken in on this GPU: Android's driver takes its buffers,
 * and the session's buffers can be found by their dmabufs. */
int cham_dmabuf_offered(struct physical *p)
{
    int state = __atomic_load_n(&p->dmabuf, __ATOMIC_ACQUIRE);
    if (state)
        return state > 0;
    VkPhysicalDeviceProperties props;
    INST_FN(&p->o, vkGetPhysicalDeviceProperties)(p->o.real, &props);
    uint32_t n = 0;
    VkExtensionProperties *all = NULL;
    int ok = cham_core_present() && VK_API_VERSION_MINOR(props.apiVersion) >= 1 &&
             INST_FN(&p->o, vkGetPhysicalDeviceImageFormatProperties2) &&
             INST_FN(&p->o, vkEnumerateDeviceExtensionProperties)(p->o.real, NULL, &n, NULL) == VK_SUCCESS &&
             (all = malloc((n + 1) * sizeof *all)) &&
             INST_FN(&p->o, vkEnumerateDeviceExtensionProperties)(p->o.real, NULL, &n, all) == VK_SUCCESS &&
             listed(all, n, AHB_EXTENSION) && listed(all, n, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
    /* The modifiers' extension builds on this one, part of Vulkan 1.2. */
    int lists = ok && (VK_API_VERSION_MINOR(props.apiVersion) >= 2 ||
                       listed(all, n, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME));
    free(all);
    __atomic_store_n(&p->dmabuf, lists ? 2 : ok ? 1 : -1, __ATOMIC_RELEASE);
    return ok;
}

int cham_modifiers_offered(struct physical *p)
{
    return cham_dmabuf_offered(p) && __atomic_load_n(&p->dmabuf, __ATOMIC_RELAXED) == 2;
}

uint32_t cham_dmabuf_device_extensions(struct physical *p, const char **names, uint32_t count)
{
    int asked = 0;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(names[i], DMABUF_EXTENSION) == 0)
            asked = 1; /* this driver's own, never Android's driver's */
        else if (strcmp(names[i], MODIFIER_EXTENSION) != 0) /* so is this one */
            names[kept++] = names[i];
    }
    if (!asked || !cham_dmabuf_offered(p))
        return kept;
    uint32_t n = 0;
    VkExtensionProperties *have = NULL;
    if (INST_FN(&p->o, vkEnumerateDeviceExtensionProperties)(p->o.real, NULL, &n, NULL) == VK_SUCCESS &&
        (have = malloc((n + 1) * sizeof *have)) &&
        INST_FN(&p->o, vkEnumerateDeviceExtensionProperties)(p->o.real, NULL, &n, have) == VK_SUCCESS) {
        static const char *const k_wanted[] = {AHB_EXTENSION, FOREIGN_EXTENSION};
        for (size_t k = 0; k < sizeof k_wanted / sizeof *k_wanted; k++) {
            int there = !listed(have, n, k_wanted[k]);
            for (uint32_t i = 0; i < kept && !there; i++)
                there = strcmp(names[i], k_wanted[k]) == 0;
            if (!there)
                names[kept++] = k_wanted[k];
        }
    }
    free(have);
    return kept;
}

void cham_dmabuf_device_made(struct device *dev, const char *const *names, uint32_t count, int asked)
{
    if (!asked)
        return;
    int ahb = 0;
    for (uint32_t i = 0; i < count; i++)
        ahb |= strcmp(names[i], AHB_EXTENSION) == 0;
    if (!ahb)
        return;
    PFN_vkGetDeviceProcAddr proc = dev->physical->instance->device_proc;
    dev->dmabuf.ahb_properties = proc(dev->o.real, "vkGetAndroidHardwareBufferPropertiesANDROID");
    dev->dmabuf.ok = dev->dmabuf.ahb_properties != NULL;
}

static void memory_forget(struct dmabuf_memory *m)
{
    if (m->bo) {
        cham_bo_handle_close(cham_render_fd(), m->handle);
        cham_bo_unref(m->bo);
    }
    if (m->fd >= 0)
        close(m->fd);
    free(m);
}

void cham_dmabuf_device_gone(struct device *dev)
{
    while (dev->dmabuf.memories) {
        struct dmabuf_memory *m = dev->dmabuf.memories;
        dev->dmabuf.memories = m->next;
        memory_forget(m);
    }
    while (dev->dmabuf.images) {
        struct dmabuf_image *im = dev->dmabuf.images;
        dev->dmabuf.images = im->next;
        free(im);
    }
}

/* ---- physical devices' answers ---- */

/* The kind of buffer an image of `format` is exported as: 1, or 0 if none is
 * made here for it. */
static int kind_of(VkFormat format, enum cham_buffer_kind *kind)
{
    switch (format) {
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
        *kind = CHAM_BUFFER_RGBA;
        return 1;
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        *kind = CHAM_BUFFER_BGRA;
        return 1;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        *kind = CHAM_BUFFER_DEEP;
        return 1;
    default:
        return 0;
    }
}

/* DRM format modifiers name a layout of pixels that programs and devices agree
 * on. The one offered is LINEAR, plain rows: an Android buffer's other
 * layouts have no name a program could know. A dmabuf's image with it is
 * made as Android's own (optimal tiling): the driver takes the layout from
 * the buffer then, also for a buffer handed over without naming one, which
 * programs take for plain rows. Any other image with it is a linear one. */
static VkImageTiling tiling_for(VkImageTiling tiling, int dmabuf)
{
    if (tiling != VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)
        return tiling;
    return dmabuf ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR;
}

/* What an image of plain rows can be used for (0: the format has none):
 * both kinds of image above can, and the driver takes buffers of it. */
static VkFormatFeatureFlags linear_features(struct physical *p, VkFormat format, const VkFormatProperties *props)
{
    VkFormatFeatureFlags features = props->linearTilingFeatures & props->optimalTilingFeatures;
    if (!(features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
        return 0;
    VkPhysicalDeviceExternalImageFormatInfo ahb = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .handleType = AHB};
    VkPhysicalDeviceImageFormatInfo2 info = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                                             .pNext = &ahb, .format = format, .type = VK_IMAGE_TYPE_2D,
                                             .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT};
    VkExternalImageFormatProperties ext = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 out = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &ext};
    if (INST_FN(&p->o, vkGetPhysicalDeviceImageFormatProperties2)(p->o.real, &info, &out) != VK_SUCCESS ||
        !(ext.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
        return 0;
    return features;
}

static void format_properties(struct physical *p, PFN_vkGetPhysicalDeviceFormatProperties2 real, VkFormat format,
                              VkFormatProperties2 *props)
{
    VkDrmFormatModifierPropertiesListEXT *list =
        out_chain(props->pNext, VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT);
    VkDrmFormatModifierPropertiesList2EXT *list2 =
        out_chain(props->pNext, VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT);
    if ((!list && !list2) || !cham_modifiers_offered(p)) {
        real(p->o.real, format, props);
        return;
    }
    /* Answered here: Android's driver, which may know the extension, would
     * name layouts of its own. */
    const void *chain = props->pNext;
    struct splice s, s2;
    if (list)
        splice_in(&chain, list, NULL, &s);
    if (list2)
        splice_in(&chain, list2, NULL, &s2);
    void *theirs = props->pNext;
    props->pNext = (void *)chain;
    real(p->o.real, format, props);
    props->pNext = theirs;
    if (list2)
        splice_out(&s2);
    if (list)
        splice_out(&s);
    VkFormatFeatureFlags features = linear_features(p, format, &props->formatProperties);
    uint32_t n = features ? 1 : 0;
    if (list) {
        if (list->pDrmFormatModifierProperties) {
            list->drmFormatModifierCount = list->drmFormatModifierCount < n ? list->drmFormatModifierCount : n;
            if (list->drmFormatModifierCount)
                list->pDrmFormatModifierProperties[0] =
                    (VkDrmFormatModifierPropertiesEXT){DRM_FORMAT_MOD_LINEAR, 1, features};
        } else {
            list->drmFormatModifierCount = n;
        }
    }
    if (list2) {
        if (list2->pDrmFormatModifierProperties) {
            list2->drmFormatModifierCount = list2->drmFormatModifierCount < n ? list2->drmFormatModifierCount : n;
            if (list2->drmFormatModifierCount)
                list2->pDrmFormatModifierProperties[0] =
                    (VkDrmFormatModifierProperties2EXT){DRM_FORMAT_MOD_LINEAR, 1, features};
        } else {
            list2->drmFormatModifierCount = n;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPhysicalDeviceFormatProperties2(VkPhysicalDevice physicalDevice, VkFormat format,
                                                                    VkFormatProperties2 *pFormatProperties)
{
    struct physical *p = (struct physical *)physicalDevice;
    format_properties(p, INST_FN(&p->o, vkGetPhysicalDeviceFormatProperties2), format, pFormatProperties);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPhysicalDeviceFormatProperties2KHR(VkPhysicalDevice physicalDevice,
                                                                       VkFormat format,
                                                                       VkFormatProperties2 *pFormatProperties)
{
    struct physical *p = (struct physical *)physicalDevice;
    format_properties(p, INST_FN(&p->o, vkGetPhysicalDeviceFormatProperties2KHR), format, pFormatProperties);
}

static VkResult format_properties2(struct physical *p, PFN_vkGetPhysicalDeviceImageFormatProperties2 real,
                                   const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *props)
{
    const VkPhysicalDeviceExternalImageFormatInfo *external =
        in_chain(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
    int dmabuf = external && external->handleType == DMABUF;
    VkPhysicalDeviceImageFormatInfo2 mine = *info;
    struct splice named;
    const VkPhysicalDeviceImageDrmFormatModifierInfoEXT *modifier = NULL;
    if (info->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
        modifier = in_chain(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT);
        VkFormatProperties plain;
        INST_FN(&p->o, vkGetPhysicalDeviceFormatProperties)(p->o.real, info->format, &plain);
        /* A question that names none (Khronos's validation layer asks so) is
         * of the only one there is. */
        if (!cham_modifiers_offered(p) || (modifier && modifier->drmFormatModifier != DRM_FORMAT_MOD_LINEAR) ||
            info->type != VK_IMAGE_TYPE_2D || !linear_features(p, info->format, &plain))
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        mine.tiling = tiling_for(info->tiling, dmabuf);
    }
    if (!dmabuf) {
        if (modifier)
            splice_in(&mine.pNext, modifier, NULL, &named);
        VkResult result = real(p->o.real, &mine, props);
        if (modifier)
            splice_out(&named);
        return result;
    }
    if (!cham_dmabuf_offered(p) || info->type != VK_IMAGE_TYPE_2D)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    /* What Android's driver says of its own buffers is what holds. */
    VkPhysicalDeviceExternalImageFormatInfo ahb = *external;
    ahb.handleType = AHB;
    struct splice s;
    splice_in(&mine.pNext, external, &ahb, &s);
    if (modifier)
        splice_in(&mine.pNext, modifier, NULL, &named);
    VkResult result = real(p->o.real, &mine, props);
    if (modifier)
        splice_out(&named);
    splice_out(&s);
    VkExternalImageFormatProperties *ext = out_chain(props->pNext, VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
    if (result == VK_SUCCESS && ext) {
        VkExternalMemoryFeatureFlags features = ext->externalMemoryProperties.externalMemoryFeatures;
        if (!(features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        enum cham_buffer_kind kind;
        int made = kind_of(info->format, &kind) && cham_window_makes(kind);
        ext->externalMemoryProperties = (VkExternalMemoryProperties){
            .externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT |
                                      VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT |
                                      (made ? VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT : 0),
            .exportFromImportedHandleTypes = DMABUF,
            .compatibleHandleTypes = DMABUF};
    }
    if (result == VK_SUCCESS) { /* a session buffer is one plain image */
        props->imageFormatProperties.maxMipLevels = 1;
        props->imageFormatProperties.maxArrayLayers = 1;
        props->imageFormatProperties.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkGetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice physicalDevice, const VkPhysicalDeviceImageFormatInfo2 *pImageFormatInfo,
    VkImageFormatProperties2 *pImageFormatProperties)
{
    struct physical *p = (struct physical *)physicalDevice;
    return format_properties2(p, INST_FN(&p->o, vkGetPhysicalDeviceImageFormatProperties2), pImageFormatInfo,
                              pImageFormatProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkGetPhysicalDeviceImageFormatProperties2KHR(
    VkPhysicalDevice physicalDevice, const VkPhysicalDeviceImageFormatInfo2 *pImageFormatInfo,
    VkImageFormatProperties2 *pImageFormatProperties)
{
    struct physical *p = (struct physical *)physicalDevice;
    return format_properties2(p, INST_FN(&p->o, vkGetPhysicalDeviceImageFormatProperties2KHR), pImageFormatInfo,
                              pImageFormatProperties);
}

/* Buffers aren't made of dmabufs here: only images are. */
static void buffer_properties(struct physical *p, PFN_vkGetPhysicalDeviceExternalBufferProperties real,
                              const VkPhysicalDeviceExternalBufferInfo *info, VkExternalBufferProperties *props)
{
    if (info->handleType == DMABUF) {
        props->externalMemoryProperties = (VkExternalMemoryProperties){0};
        return;
    }
    real(p->o.real, info, props);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPhysicalDeviceExternalBufferProperties(
    VkPhysicalDevice physicalDevice, const VkPhysicalDeviceExternalBufferInfo *pExternalBufferInfo,
    VkExternalBufferProperties *pExternalBufferProperties)
{
    struct physical *p = (struct physical *)physicalDevice;
    buffer_properties(p, INST_FN(&p->o, vkGetPhysicalDeviceExternalBufferProperties), pExternalBufferInfo,
                      pExternalBufferProperties);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPhysicalDeviceExternalBufferPropertiesKHR(
    VkPhysicalDevice physicalDevice, const VkPhysicalDeviceExternalBufferInfo *pExternalBufferInfo,
    VkExternalBufferProperties *pExternalBufferProperties)
{
    struct physical *p = (struct physical *)physicalDevice;
    buffer_properties(p, INST_FN(&p->o, vkGetPhysicalDeviceExternalBufferPropertiesKHR), pExternalBufferInfo,
                      pExternalBufferProperties);
}

/* ---- images ---- */

static struct dmabuf_image *image_find_locked(struct device *dev, VkImage image)
{
    struct dmabuf_image *im = dev->dmabuf.images;
    while (im && im->image != image)
        im = im->next;
    return im;
}

/* An image to be made, as Android's driver is asked for it: a dmabuf's with
 * the Android buffer's handle type, one with a modifier without it (above).
 * The program's own chain is as it was after translate_done(). */
struct translated {
    VkImageCreateInfo info;
    int dmabuf, modifier;
    VkDeviceSize pitch; /* the row length the program names, or 0 */
    VkExternalMemoryImageCreateInfo ahb;
    struct splice external, named;
    int named_one;
};

static VkResult translate(struct device *dev, const VkImageCreateInfo *info, struct translated *t)
{
    *t = (struct translated){.info = *info, .modifier = info->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT};
    const VkExternalMemoryImageCreateInfo *external =
        in_chain(info->pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
    t->dmabuf = external && (external->handleTypes & DMABUF) && dev->dmabuf.ok;
    const void *named = NULL;
    if (t->modifier) {
        const VkImageDrmFormatModifierListCreateInfoEXT *list =
            in_chain(info->pNext, VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT);
        const VkImageDrmFormatModifierExplicitCreateInfoEXT *one =
            in_chain(info->pNext, VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT);
        int linear = one && one->drmFormatModifier == DRM_FORMAT_MOD_LINEAR;
        for (uint32_t i = 0; list && !one && i < list->drmFormatModifierCount; i++)
            linear |= list->pDrmFormatModifiers[i] == DRM_FORMAT_MOD_LINEAR;
        if (!linear)
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        if (one) {
            if (one->drmFormatModifierPlaneCount != 1 || one->pPlaneLayouts[0].offset != 0)
                return VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT;
            t->pitch = one->pPlaneLayouts[0].rowPitch;
        }
        named = one ? (const void *)one : list;
    }
    t->info.tiling = tiling_for(info->tiling, t->dmabuf);
    if (t->dmabuf) {
        t->ahb = *external;
        t->ahb.handleTypes = AHB;
        splice_in(&t->info.pNext, external, &t->ahb, &t->external);
    }
    if (named) {
        splice_in(&t->info.pNext, named, NULL, &t->named);
        t->named_one = 1;
    }
    return VK_SUCCESS;
}

static void translate_done(struct translated *t)
{
    if (t->named_one)
        splice_out(&t->named);
    if (t->dmabuf)
        splice_out(&t->external);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateImage(VkDevice device, const VkImageCreateInfo *pCreateInfo,
                                                 const VkAllocationCallbacks *pAllocator, VkImage *pImage)
{
    struct device *dev = (struct device *)device;
    struct translated t;
    VkResult result = translate(dev, pCreateInfo, &t);
    if (result != VK_SUCCESS)
        return result;
    struct dmabuf_image *im = t.dmabuf ? calloc(1, sizeof *im) : NULL;
    result = t.dmabuf && !im ? VK_ERROR_OUT_OF_HOST_MEMORY
                             : DEV_FN(&dev->o, vkCreateImage)(dev->o.real, &t.info, pAllocator, pImage);
    translate_done(&t);
    if (result != VK_SUCCESS) {
        free(im);
        return result;
    }
    if (!t.dmabuf) {
        /* A linear image has the driver's row length, or it isn't made. */
        if (t.pitch) {
            VkImageSubresource whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
            VkSubresourceLayout layout;
            DEV_FN(&dev->o, vkGetImageSubresourceLayout)(dev->o.real, *pImage, &whole, &layout);
            if (layout.rowPitch != t.pitch) {
                DEV_FN(&dev->o, vkDestroyImage)(dev->o.real, *pImage, pAllocator);
                *pImage = VK_NULL_HANDLE;
                return VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT;
            }
        }
        return VK_SUCCESS;
    }
    im->modifier = t.modifier;
    im->pitch = t.pitch;
    im->image = *pImage;
    im->format = pCreateInfo->format;
    im->extent = pCreateInfo->extent;
    im->usage = pCreateInfo->usage;
    im->plain = pCreateInfo->imageType == VK_IMAGE_TYPE_2D && pCreateInfo->mipLevels == 1 &&
                pCreateInfo->arrayLayers == 1 && pCreateInfo->samples == VK_SAMPLE_COUNT_1_BIT;
    pthread_mutex_lock(&dev->lock);
    im->next = dev->dmabuf.images;
    dev->dmabuf.images = im;
    pthread_mutex_unlock(&dev->lock);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL cham_vkDestroyImage(VkDevice device, VkImage image,
                                              const VkAllocationCallbacks *pAllocator)
{
    struct device *dev = (struct device *)device;
    if (image && __atomic_load_n(&dev->dmabuf.images, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&dev->lock);
        for (struct dmabuf_image **at = &dev->dmabuf.images; *at; at = &(*at)->next) {
            if ((*at)->image == image) {
                struct dmabuf_image *im = *at;
                *at = im->next;
                free(im);
                break;
            }
        }
        pthread_mutex_unlock(&dev->lock);
    }
    DEV_FN(&dev->o, vkDestroyImage)(dev->o.real, image, pAllocator);
}

static uint32_t bytes_per_pixel(VkFormat format)
{
    switch (format) {
    case VK_FORMAT_R8_UNORM:
        return 1;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16:
        return 2;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UNORM:
        return 8;
    default:
        return 4;
    }
}

/* What an unbound dmabuf image needs, as this driver answers: room for its
 * pixels, and any memory type (the import takes the buffer's own). */
static void needs(struct device *dev, VkFormat format, VkExtent3D extent, VkMemoryRequirements *out)
{
    VkPhysicalDeviceMemoryProperties mem;
    INST_FN(&dev->physical->o, vkGetPhysicalDeviceMemoryProperties)(dev->physical->o.real, &mem);
    VkDeviceSize row = ((VkDeviceSize)extent.width * bytes_per_pixel(format) + 255) & ~(VkDeviceSize)255;
    VkDeviceSize size = (row * (extent.height ? extent.height : 1) + 4095) & ~(VkDeviceSize)4095;
    out->size = size ? size : 4096;
    out->alignment = 4096;
    out->memoryTypeBits = mem.memoryTypeCount >= 32 ? ~0u : (1u << mem.memoryTypeCount) - 1;
}

/* An unbound dmabuf image's needs into *out: 1, or 0 for any other image. */
static int unbound_needs(struct device *dev, VkImage image, VkMemoryRequirements *out)
{
    if (!__atomic_load_n(&dev->dmabuf.images, __ATOMIC_RELAXED))
        return 0;
    pthread_mutex_lock(&dev->lock);
    struct dmabuf_image *im = image_find_locked(dev, image);
    struct dmabuf_image copy = im && !im->bound ? *im : (struct dmabuf_image){0};
    pthread_mutex_unlock(&dev->lock);
    if (!copy.image)
        return 0;
    needs(dev, copy.format, copy.extent, out);
    return 1;
}

static void dedicated_only(VkMemoryRequirements2 *out)
{
    VkMemoryDedicatedRequirements *d = out_chain(out->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
    if (d)
        d->prefersDedicatedAllocation = d->requiresDedicatedAllocation = VK_TRUE;
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetImageMemoryRequirements(VkDevice device, VkImage image,
                                                            VkMemoryRequirements *pMemoryRequirements)
{
    struct device *dev = (struct device *)device;
    if (!unbound_needs(dev, image, pMemoryRequirements))
        DEV_FN(&dev->o, vkGetImageMemoryRequirements)(dev->o.real, image, pMemoryRequirements);
}

static void needs2(struct device *dev, PFN_vkGetImageMemoryRequirements2 real,
                   const VkImageMemoryRequirementsInfo2 *info, VkMemoryRequirements2 *out)
{
    if (unbound_needs(dev, info->image, &out->memoryRequirements)) {
        dedicated_only(out);
        return;
    }
    real(dev->o.real, info, out);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetImageMemoryRequirements2(VkDevice device,
                                                             const VkImageMemoryRequirementsInfo2 *pInfo,
                                                             VkMemoryRequirements2 *pMemoryRequirements)
{
    struct device *dev = (struct device *)device;
    needs2(dev, DEV_FN(&dev->o, vkGetImageMemoryRequirements2), pInfo, pMemoryRequirements);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetImageMemoryRequirements2KHR(VkDevice device,
                                                                const VkImageMemoryRequirementsInfo2 *pInfo,
                                                                VkMemoryRequirements2 *pMemoryRequirements)
{
    struct device *dev = (struct device *)device;
    needs2(dev, DEV_FN(&dev->o, vkGetImageMemoryRequirements2KHR), pInfo, pMemoryRequirements);
}

/* The same, asked of an image not made yet. */
static void device_needs(struct device *dev, PFN_vkGetDeviceImageMemoryRequirements real,
                         const VkDeviceImageMemoryRequirements *info, VkMemoryRequirements2 *out)
{
    struct translated t;
    if (translate(dev, info->pCreateInfo, &t) != VK_SUCCESS) { /* no such image can be made */
        out->memoryRequirements = (VkMemoryRequirements){0};
        return;
    }
    if (t.dmabuf) {
        needs(dev, t.info.format, t.info.extent, &out->memoryRequirements);
        dedicated_only(out);
    } else {
        VkDeviceImageMemoryRequirements mine = *info;
        mine.pCreateInfo = &t.info;
        real(dev->o.real, &mine, out);
    }
    translate_done(&t);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetDeviceImageMemoryRequirements(VkDevice device,
                                                                  const VkDeviceImageMemoryRequirements *pInfo,
                                                                  VkMemoryRequirements2 *pMemoryRequirements)
{
    struct device *dev = (struct device *)device;
    device_needs(dev, DEV_FN(&dev->o, vkGetDeviceImageMemoryRequirements), pInfo, pMemoryRequirements);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetDeviceImageMemoryRequirementsKHR(VkDevice device,
                                                                     const VkDeviceImageMemoryRequirements *pInfo,
                                                                     VkMemoryRequirements2 *pMemoryRequirements)
{
    struct device *dev = (struct device *)device;
    device_needs(dev, DEV_FN(&dev->o, vkGetDeviceImageMemoryRequirementsKHR), pInfo, pMemoryRequirements);
}

static void mark_bound(struct device *dev, VkImage image)
{
    if (!__atomic_load_n(&dev->dmabuf.images, __ATOMIC_RELAXED))
        return;
    pthread_mutex_lock(&dev->lock);
    struct dmabuf_image *im = image_find_locked(dev, image);
    if (im)
        im->bound = 1;
    pthread_mutex_unlock(&dev->lock);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkBindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory,
                                                     VkDeviceSize memoryOffset)
{
    struct device *dev = (struct device *)device;
    VkResult result = DEV_FN(&dev->o, vkBindImageMemory)(dev->o.real, image, memory, memoryOffset);
    if (result == VK_SUCCESS)
        mark_bound(dev, image);
    return result;
}

static VkResult bind2(struct device *dev, PFN_vkBindImageMemory2 real, uint32_t count,
                      const VkBindImageMemoryInfo *infos)
{
    VkResult result = real(dev->o.real, count, infos);
    if (result == VK_SUCCESS)
        for (uint32_t i = 0; i < count; i++)
            mark_bound(dev, infos[i].image);
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkBindImageMemory2(VkDevice device, uint32_t bindInfoCount,
                                                      const VkBindImageMemoryInfo *pBindInfos)
{
    struct device *dev = (struct device *)device;
    return bind2(dev, DEV_FN(&dev->o, vkBindImageMemory2), bindInfoCount, pBindInfos);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkBindImageMemory2KHR(VkDevice device, uint32_t bindInfoCount,
                                                         const VkBindImageMemoryInfo *pBindInfos)
{
    struct device *dev = (struct device *)device;
    return bind2(dev, DEV_FN(&dev->o, vkBindImageMemory2KHR), bindInfoCount, pBindInfos);
}

/* ---- where an image's pixels lie ---- */

VKAPI_ATTR VkResult VKAPI_CALL cham_vkGetImageDrmFormatModifierPropertiesEXT(
    VkDevice device, VkImage image, VkImageDrmFormatModifierPropertiesEXT *pProperties)
{
    (void)device;
    (void)image; /* made with a modifier, or it may not be asked */
    pProperties->drmFormatModifier = DRM_FORMAT_MOD_LINEAR;
    return VK_SUCCESS;
}

/* The row length of a buffer made for such an image: Android's allocator
 * decides it, so one is made to see. */
static VkDeviceSize usual_pitch(VkFormat format, VkExtent3D extent)
{
    enum cham_buffer_kind kind;
    uint32_t width, height, pitch = extent.width * bytes_per_pixel(format);
    void *ahb = kind_of(format, &kind) ? cham_window_new_buffer((int)extent.width, (int)extent.height, kind, 0) : NULL;
    if (ahb)
        cham_window_buffer_size(ahb, &width, &height, &pitch);
    cham_window_put_buffer(ahb);
    return pitch;
}

/* A dmabuf image's layout into *out if it was made with a modifier (its
 * driver's image is Android's own, of which the driver doesn't say): 1, or 0
 * for any other image. */
static int modifier_layout(struct device *dev, VkImage image, VkSubresourceLayout *out)
{
    if (!__atomic_load_n(&dev->dmabuf.images, __ATOMIC_RELAXED))
        return 0;
    pthread_mutex_lock(&dev->lock);
    struct dmabuf_image *im = image_find_locked(dev, image);
    struct dmabuf_image copy = im ? *im : (struct dmabuf_image){0};
    pthread_mutex_unlock(&dev->lock);
    if (!copy.modifier)
        return 0;
    if (!copy.pitch) { /* asked before there is a buffer */
        copy.pitch = usual_pitch(copy.format, copy.extent);
        pthread_mutex_lock(&dev->lock);
        if ((im = image_find_locked(dev, image)) && !im->pitch)
            im->pitch = copy.pitch;
        pthread_mutex_unlock(&dev->lock);
    }
    *out = (VkSubresourceLayout){.size = copy.pitch * copy.extent.height, .rowPitch = copy.pitch};
    return 1;
}

/* An image with a modifier is asked by its memory plane, which the linear
 * image of the driver has as its colour. */
static VkImageAspectFlags aspect_for(VkImageAspectFlags aspect)
{
    return aspect == VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT ? VK_IMAGE_ASPECT_COLOR_BIT : aspect;
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetImageSubresourceLayout(VkDevice device, VkImage image,
                                                           const VkImageSubresource *pSubresource,
                                                           VkSubresourceLayout *pLayout)
{
    struct device *dev = (struct device *)device;
    if (modifier_layout(dev, image, pLayout))
        return;
    VkImageSubresource mine = *pSubresource;
    mine.aspectMask = aspect_for(mine.aspectMask);
    DEV_FN(&dev->o, vkGetImageSubresourceLayout)(dev->o.real, image, &mine, pLayout);
}

static void layout2(struct device *dev, PFN_vkGetImageSubresourceLayout2 real, VkImage image,
                    const VkImageSubresource2 *subresource, VkSubresourceLayout2 *layout)
{
    if (modifier_layout(dev, image, &layout->subresourceLayout))
        return;
    VkImageSubresource2 mine = *subresource;
    mine.imageSubresource.aspectMask = aspect_for(mine.imageSubresource.aspectMask);
    real(dev->o.real, image, &mine, layout);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetImageSubresourceLayout2(VkDevice device, VkImage image,
                                                            const VkImageSubresource2 *pSubresource,
                                                            VkSubresourceLayout2 *pLayout)
{
    struct device *dev = (struct device *)device;
    layout2(dev, DEV_FN(&dev->o, vkGetImageSubresourceLayout2), image, pSubresource, pLayout);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetImageSubresourceLayout2KHR(VkDevice device, VkImage image,
                                                               const VkImageSubresource2 *pSubresource,
                                                               VkSubresourceLayout2 *pLayout)
{
    struct device *dev = (struct device *)device;
    layout2(dev, DEV_FN(&dev->o, vkGetImageSubresourceLayout2KHR), image, pSubresource, pLayout);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetImageSubresourceLayout2EXT(VkDevice device, VkImage image,
                                                               const VkImageSubresource2 *pSubresource,
                                                               VkSubresourceLayout2 *pLayout)
{
    struct device *dev = (struct device *)device;
    layout2(dev, DEV_FN(&dev->o, vkGetImageSubresourceLayout2EXT), image, pSubresource, pLayout);
}

/* The same, asked of an image not made yet. */
static void device_layout(struct device *dev, PFN_vkGetDeviceImageSubresourceLayout real,
                          const VkDeviceImageSubresourceInfo *info, VkSubresourceLayout2 *layout)
{
    struct translated t;
    if (translate(dev, info->pCreateInfo, &t) != VK_SUCCESS) {
        layout->subresourceLayout = (VkSubresourceLayout){0};
        return;
    }
    if (t.dmabuf && t.modifier) {
        VkDeviceSize pitch = t.pitch ? t.pitch : usual_pitch(t.info.format, t.info.extent);
        layout->subresourceLayout = (VkSubresourceLayout){.size = pitch * t.info.extent.height, .rowPitch = pitch};
    } else {
        VkImageSubresource2 subresource = *info->pSubresource;
        subresource.imageSubresource.aspectMask = aspect_for(subresource.imageSubresource.aspectMask);
        VkDeviceImageSubresourceInfo mine = *info;
        mine.pCreateInfo = &t.info;
        mine.pSubresource = &subresource;
        real(dev->o.real, &mine, layout);
    }
    translate_done(&t);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetDeviceImageSubresourceLayout(VkDevice device,
                                                                 const VkDeviceImageSubresourceInfo *pInfo,
                                                                 VkSubresourceLayout2 *pLayout)
{
    struct device *dev = (struct device *)device;
    device_layout(dev, DEV_FN(&dev->o, vkGetDeviceImageSubresourceLayout), pInfo, pLayout);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetDeviceImageSubresourceLayoutKHR(VkDevice device,
                                                                    const VkDeviceImageSubresourceInfo *pInfo,
                                                                    VkSubresourceLayout2 *pLayout)
{
    struct device *dev = (struct device *)device;
    device_layout(dev, DEV_FN(&dev->o, vkGetDeviceImageSubresourceLayoutKHR), pInfo, pLayout);
}

/* ---- memory ---- */

/* The Android buffer behind a dmabuf of the session, or NULL if the dmabuf
 * is no buffer of the session's. *held: a reference the caller gives back
 * with cham_buffer_ahb_release() (none for this process's own gbm buffers,
 * which keep theirs while the program holds the dmabuf). */
static AHardwareBuffer *buffer_of(int fd, AHardwareBuffer **held)
{
    struct cham_bo *bo = cham_bo_from_fd(fd);
    *held = bo ? NULL : cham_buffer_ahb_acquire(fd);
    return bo ? cham_bo_ahb(bo) : *held;
}

/* Said once a program for each reason. what: "import" or "export". */
#define refused_once(what, why) \
    do { \
        static int said_; \
        if (!__atomic_exchange_n(&said_, 1, __ATOMIC_RELAXED)) \
            cham_log("vulkan: a dma-buf " what " is refused: %s", why); \
    } while (0)

VKAPI_ATTR VkResult VKAPI_CALL cham_vkGetMemoryFdPropertiesKHR(VkDevice device,
                                                              VkExternalMemoryHandleTypeFlagBits handleType, int fd,
                                                              VkMemoryFdPropertiesKHR *pMemoryFdProperties)
{
    struct device *dev = (struct device *)device;
    if (handleType != DMABUF)
        return DEV_FN(&dev->o, vkGetMemoryFdPropertiesKHR)(dev->o.real, handleType, fd, pMemoryFdProperties);
    AHardwareBuffer *held = NULL;
    AHardwareBuffer *ahb = dev->dmabuf.ok ? buffer_of(fd, &held) : NULL;
    if (!ahb)
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    VkAndroidHardwareBufferPropertiesANDROID props = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    VkResult result =
        ((PFN_vkGetAndroidHardwareBufferPropertiesANDROID)dev->dmabuf.ahb_properties)(dev->o.real, ahb, &props);
    cham_buffer_ahb_release(held);
    if (result != VK_SUCCESS)
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    pMemoryFdProperties->memoryTypeBits = props.memoryTypeBits;
    return VK_SUCCESS;
}

/* The memory type of `bits` to use for a program that asked for `asked`:
 * the first with all that one has, else the first device-local one. */
static uint32_t type_for(struct device *dev, uint32_t bits, uint32_t asked)
{
    if (asked < 32 && (bits & 1u << asked))
        return asked;
    VkPhysicalDeviceMemoryProperties mem;
    INST_FN(&dev->physical->o, vkGetPhysicalDeviceMemoryProperties)(dev->physical->o.real, &mem);
    VkMemoryPropertyFlags wanted[] = {asked < mem.memoryTypeCount ? mem.memoryTypes[asked].propertyFlags
                                                                  : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT};
    for (int i = 0; i < 2; i++)
        for (uint32_t t = 0; t < mem.memoryTypeCount; t++)
            if ((bits & 1u << t) && (mem.memoryTypes[t].propertyFlags & wanted[i]) == wanted[i])
                return t;
    return (uint32_t)__builtin_ctz(bits);
}

/* The dmabuf image an allocation names as its own (.image 0: none). */
static struct dmabuf_image image_named(struct device *dev, const VkMemoryAllocateInfo *info)
{
    const VkMemoryDedicatedAllocateInfo *dedicated =
        in_chain(info->pNext, VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
    struct dmabuf_image image = {0};
    if (dedicated && dedicated->image) {
        pthread_mutex_lock(&dev->lock);
        struct dmabuf_image *im = image_find_locked(dev, dedicated->image);
        if (im)
            image = *im;
        pthread_mutex_unlock(&dev->lock);
    }
    return image;
}

/* The memory is the Android buffer, for the image: what else the program's
 * chain asks for, of what an import may carry, goes along. */
static VkResult bring_in(struct device *dev, const VkMemoryAllocateInfo *info, VkImage image, AHardwareBuffer *ahb,
                         const VkAllocationCallbacks *allocator, VkDeviceMemory *memory)
{
    VkAndroidHardwareBufferPropertiesANDROID props = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    VkResult result =
        ((PFN_vkGetAndroidHardwareBufferPropertiesANDROID)dev->dmabuf.ahb_properties)(dev->o.real, ahb, &props);
    if (result != VK_SUCCESS || !props.memoryTypeBits)
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    VkImportAndroidHardwareBufferInfoANDROID buffer = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, .buffer = ahb};
    VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                                               .pNext = &buffer, .image = image};
    const VkMemoryAllocateFlagsInfo *flags = in_chain(info->pNext, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    VkMemoryAllocateFlagsInfo mine_flags;
    if (flags) {
        mine_flags = *flags;
        mine_flags.pNext = NULL;
        buffer.pNext = &mine_flags;
    }
    VkMemoryAllocateInfo mine = *info;
    mine.pNext = &dedicated;
    mine.allocationSize = props.allocationSize;
    mine.memoryTypeIndex = type_for(dev, props.memoryTypeBits, info->memoryTypeIndex);
    return DEV_FN(&dev->o, vkAllocateMemory)(dev->o.real, &mine, allocator, memory);
}

/* The buffer an image got has rows of `pitch` bytes: 1 if they are as long as
 * the program named, or was told. */
static int pitch_is(struct device *dev, const struct dmabuf_image *image, uint32_t pitch)
{
    if (!image->modifier || image->pitch == pitch)
        return 1;
    if (image->pitch)
        return 0;
    pthread_mutex_lock(&dev->lock);
    struct dmabuf_image *im = image_find_locked(dev, image->image);
    if (im)
        im->pitch = pitch;
    pthread_mutex_unlock(&dev->lock);
    return 1;
}

static void memory_add(struct device *dev, struct dmabuf_memory *m, VkDeviceMemory memory)
{
    m->memory = memory;
    pthread_mutex_lock(&dev->lock);
    m->next = dev->dmabuf.memories;
    dev->dmabuf.memories = m;
    pthread_mutex_unlock(&dev->lock);
}

static VkResult import_dmabuf(struct device *dev, const VkMemoryAllocateInfo *info,
                              const VkImportMemoryFdInfoKHR *import, int exported,
                              const VkAllocationCallbacks *allocator, VkDeviceMemory *memory)
{
    struct dmabuf_image image = image_named(dev, info);
    if (!image.image) {
        refused_once("import", "it names no image made for dma-buf memory (a dma-buf is taken in only for its image)");
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    AHardwareBuffer *held = NULL;
    AHardwareBuffer *ahb = buffer_of(import->fd, &held);
    if (!ahb) {
        refused_once("import", "the dma-buf is no buffer of the session's");
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    uint32_t width = 0, height = 0, pitch = 0;
    if (cham_window_buffer_size(ahb, &width, &height, &pitch) != 0 || width != image.extent.width ||
        height != image.extent.height) {
        cham_buffer_ahb_release(held);
        refused_once("import", "the image's size isn't the buffer's");
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    if (!pitch_is(dev, &image, pitch)) {
        cham_buffer_ahb_release(held);
        refused_once("import", "the row length named for the image isn't the buffer's");
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    struct dmabuf_memory *m = NULL;
    if (exported) { /* handed out again: the same dmabuf */
        m = calloc(1, sizeof *m);
        if (!m || (m->fd = fcntl(import->fd, F_DUPFD_CLOEXEC, 0)) < 0) {
            free(m);
            cham_buffer_ahb_release(held);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }
    VkResult result = bring_in(dev, info, image.image, ahb, allocator, memory);
    cham_buffer_ahb_release(held); /* the memory holds its own */
    if (result == VK_ERROR_INVALID_EXTERNAL_HANDLE)
        refused_once("import", "Android's driver takes no such buffer");
    if (result != VK_SUCCESS) {
        if (m)
            memory_forget(m);
        return result;
    }
    if (m)
        memory_add(dev, m, *memory);
    close(import->fd); /* an import owns the file it took */
    return VK_SUCCESS;
}

/* Memory to be exported: a buffer made for its image and shared with the
 * session. chameleon-kernel keeps it as long as its dmabuf is held anywhere,
 * so it outlives this memory as a kernel's would. */
static VkResult export_dmabuf(struct device *dev, const VkMemoryAllocateInfo *info,
                              const VkAllocationCallbacks *allocator, VkDeviceMemory *memory)
{
    struct dmabuf_image image = image_named(dev, info);
    if (!image.image) {
        refused_once("export", "the memory names no image made for dma-buf memory (a dma-buf is made only for its image)");
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    enum cham_buffer_kind kind;
    if (!image.plain || !kind_of(image.format, &kind)) {
        refused_once("export", "no buffer is made for an image of that format or with levels, layers or samples");
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    struct dmabuf_memory *m = calloc(1, sizeof *m);
    if (!m)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    m->fd = -1;
    void *ahb = cham_window_new_buffer((int)image.extent.width, (int)image.extent.height, kind,
                                       (image.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0);
    m->bo = ahb ? cham_window_share_buffer(ahb, &m->handle) : NULL;
    if (!m->bo) {
        cham_window_put_buffer(ahb);
        free(m);
        refused_once("export", "no buffer could be made and shared with the session");
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    uint32_t width, height, pitch = 0;
    if (cham_window_buffer_size(ahb, &width, &height, &pitch) != 0 || !pitch_is(dev, &image, pitch)) {
        cham_window_put_buffer(ahb);
        memory_forget(m);
        refused_once("export", "the phone's allocator makes rows of another length than the image was given");
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    VkResult result = bring_in(dev, info, image.image, ahb, allocator, memory);
    cham_window_put_buffer(ahb); /* the bo and the memory hold their own */
    if (result != VK_SUCCESS) {
        refused_once("export", "Android's driver takes no buffer made for the image");
        memory_forget(m);
        return result == VK_ERROR_INVALID_EXTERNAL_HANDLE ? VK_ERROR_OUT_OF_DEVICE_MEMORY : result;
    }
    memory_add(dev, m, *memory);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *pAllocateInfo,
                                                    const VkAllocationCallbacks *pAllocator, VkDeviceMemory *pMemory)
{
    struct device *dev = (struct device *)device;
    const VkImportMemoryFdInfoKHR *import = in_chain(pAllocateInfo->pNext, VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR);
    const VkExportMemoryAllocateInfo *export =
        in_chain(pAllocateInfo->pNext, VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
    int exported = export && (export->handleTypes & DMABUF);
    if (import && import->handleType == DMABUF) {
        if (!dev->dmabuf.ok)
            return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        return import_dmabuf(dev, pAllocateInfo, import, exported, pAllocator, pMemory);
    }
    if (exported && dev->dmabuf.ok)
        return export_dmabuf(dev, pAllocateInfo, pAllocator, pMemory);
    return DEV_FN(&dev->o, vkAllocateMemory)(dev->o.real, pAllocateInfo, pAllocator, pMemory);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkGetMemoryFdKHR(VkDevice device, const VkMemoryGetFdInfoKHR *pGetFdInfo,
                                                    int *pFd)
{
    struct device *dev = (struct device *)device;
    if (pGetFdInfo->handleType != DMABUF)
        return DEV_FN(&dev->o, vkGetMemoryFdKHR)(dev->o.real, pGetFdInfo, pFd);
    int found = 0, fd = -1;
    pthread_mutex_lock(&dev->lock);
    for (struct dmabuf_memory *m = dev->dmabuf.memories; m && !found; m = m->next) {
        if (m->memory == pGetFdInfo->memory) {
            found = 1;
            fd = m->bo ? cham_bo_export_fd(m->bo) : fcntl(m->fd, F_DUPFD_CLOEXEC, 0);
        }
    }
    pthread_mutex_unlock(&dev->lock);
    if (!found)
        refused_once("export", "the memory was not made to be exported as a dma-buf");
    if (fd < 0)
        return found ? VK_ERROR_TOO_MANY_OBJECTS : VK_ERROR_OUT_OF_HOST_MEMORY;
    *pFd = fd; /* the program's */
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL cham_vkFreeMemory(VkDevice device, VkDeviceMemory memory,
                                            const VkAllocationCallbacks *pAllocator)
{
    struct device *dev = (struct device *)device;
    struct dmabuf_memory *found = NULL;
    if (memory && __atomic_load_n(&dev->dmabuf.memories, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(&dev->lock);
        for (struct dmabuf_memory **at = &dev->dmabuf.memories; *at; at = &(*at)->next) {
            if ((*at)->memory == memory) {
                found = *at;
                *at = found->next;
                break;
            }
        }
        pthread_mutex_unlock(&dev->lock);
    }
    DEV_FN(&dev->o, vkFreeMemory)(dev->o.real, memory, pAllocator);
    if (found)
        memory_forget(found);
}
