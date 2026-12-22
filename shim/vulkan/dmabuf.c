/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dma-bufs in the card's Vulkan driver (VK_EXT_external_memory_dma_buf):
 * memory imported from a dmabuf of the session - a gbm buffer, a window's
 * buffer, an image another program exported - is the Android buffer behind
 * it, handed to Android's driver as such
 * (VK_ANDROID_external_memory_android_hardware_buffer). Every Android GPU
 * driver takes those; few take dmabufs, and none would know the session's.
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
 */
#define _GNU_SOURCE
#include <errno.h>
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

/* An image the program made for dmabuf memory, until it is bound. */
struct dmabuf_image {
    VkImage image;
    VkFormat format;
    VkExtent3D extent;
    int bound;
    struct dmabuf_image *next;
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

/* A structure of a create call's chain taken out and `mine` put in its
 * place for the driver's call: the copy of the first structure (`first`, a
 * pointer to its pNext) points to it, or the structure before it, which may
 * be the program's, until splice_out(). */
struct splice {
    VkBaseInStructure *before;
    const VkBaseInStructure *theirs;
};

static void splice_in(const void **first, const void *old, void *mine, struct splice *s)
{
    ((VkBaseInStructure *)mine)->pNext = ((const VkBaseInStructure *)old)->pNext;
    s->before = NULL;
    s->theirs = old;
    if (*first == old) {
        *first = mine;
        return;
    }
    for (const VkBaseInStructure *b = *first; b; b = b->pNext) {
        if (b->pNext == old) {
            s->before = (VkBaseInStructure *)b;
            s->before->pNext = mine;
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
    free(all);
    __atomic_store_n(&p->dmabuf, ok ? 1 : -1, __ATOMIC_RELEASE);
    return ok;
}

uint32_t cham_dmabuf_device_extensions(struct physical *p, const char **names, uint32_t count)
{
    int asked = 0;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(names[i], DMABUF_EXTENSION) == 0)
            asked = 1; /* this driver's own, never Android's driver's */
        else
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

void cham_dmabuf_device_gone(struct device *dev)
{
    while (dev->dmabuf.images) {
        struct dmabuf_image *im = dev->dmabuf.images;
        dev->dmabuf.images = im->next;
        free(im);
    }
}

/* ---- physical devices' answers ---- */

static VkResult format_properties2(struct physical *p, PFN_vkGetPhysicalDeviceImageFormatProperties2 real,
                                   const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *props)
{
    const VkPhysicalDeviceExternalImageFormatInfo *external =
        in_chain(info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
    if (!external || external->handleType != DMABUF)
        return real(p->o.real, info, props);
    if (!cham_dmabuf_offered(p) || info->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    /* What Android's driver says of its own buffers is what holds. */
    VkPhysicalDeviceImageFormatInfo2 mine = *info;
    VkPhysicalDeviceExternalImageFormatInfo ahb = *external;
    ahb.handleType = AHB;
    struct splice s;
    splice_in(&mine.pNext, external, &ahb, &s);
    VkResult result = real(p->o.real, &mine, props);
    splice_out(&s);
    VkExternalImageFormatProperties *ext = out_chain(props->pNext, VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
    if (result == VK_SUCCESS && ext) {
        VkExternalMemoryFeatureFlags features = ext->externalMemoryProperties.externalMemoryFeatures;
        if (!(features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
            return VK_ERROR_FORMAT_NOT_SUPPORTED;
        ext->externalMemoryProperties = (VkExternalMemoryProperties){
            .externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT |
                                      VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT,
            .exportFromImportedHandleTypes = DMABUF,
            .compatibleHandleTypes = DMABUF};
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

VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateImage(VkDevice device, const VkImageCreateInfo *pCreateInfo,
                                                 const VkAllocationCallbacks *pAllocator, VkImage *pImage)
{
    struct device *dev = (struct device *)device;
    const VkExternalMemoryImageCreateInfo *external =
        in_chain(pCreateInfo->pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
    if (!external || !(external->handleTypes & DMABUF) || !dev->dmabuf.ok)
        return DEV_FN(&dev->o, vkCreateImage)(dev->o.real, pCreateInfo, pAllocator, pImage);
    struct dmabuf_image *im = calloc(1, sizeof *im);
    if (!im)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkImageCreateInfo mine = *pCreateInfo;
    VkExternalMemoryImageCreateInfo ahb = *external;
    ahb.handleTypes = AHB;
    struct splice s;
    splice_in(&mine.pNext, external, &ahb, &s);
    VkResult result = DEV_FN(&dev->o, vkCreateImage)(dev->o.real, &mine, pAllocator, pImage);
    splice_out(&s);
    if (result != VK_SUCCESS) {
        free(im);
        return result;
    }
    im->image = *pImage;
    im->format = pCreateInfo->format;
    im->extent = pCreateInfo->extent;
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
    const VkImageCreateInfo *image = info->pCreateInfo;
    const VkExternalMemoryImageCreateInfo *external =
        image ? in_chain(image->pNext, VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO) : NULL;
    if (external && (external->handleTypes & DMABUF) && dev->dmabuf.ok) {
        needs(dev, image->format, image->extent, &out->memoryRequirements);
        dedicated_only(out);
        return;
    }
    real(dev->o.real, info, out);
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

/* Said once a program for each reason. */
#define refused_once(why) \
    do { \
        static int said_; \
        if (!__atomic_exchange_n(&said_, 1, __ATOMIC_RELAXED)) \
            cham_log("vulkan: a dma-buf import is refused: %s", why); \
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

/* The first memory type of `bits`, preferring device-local ones. */
static uint32_t first_type(struct device *dev, uint32_t bits)
{
    VkPhysicalDeviceMemoryProperties mem;
    INST_FN(&dev->physical->o, vkGetPhysicalDeviceMemoryProperties)(dev->physical->o.real, &mem);
    for (uint32_t t = 0; t < mem.memoryTypeCount; t++)
        if ((bits & 1u << t) && (mem.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            return t;
    return bits ? (uint32_t)__builtin_ctz(bits) : 0;
}

static VkResult import_dmabuf(struct device *dev, const VkMemoryAllocateInfo *info,
                              const VkImportMemoryFdInfoKHR *import, const VkAllocationCallbacks *allocator,
                              VkDeviceMemory *memory)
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
    if (!image.image) {
        refused_once("it names no image made for dma-buf memory (a dma-buf is taken in only for its image)");
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    AHardwareBuffer *held = NULL;
    AHardwareBuffer *ahb = buffer_of(import->fd, &held);
    if (!ahb) {
        refused_once("the dma-buf is no buffer of the session's");
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    uint32_t width = 0, height = 0;
    if (cham_window_buffer_size(ahb, &width, &height) != 0 || width != image.extent.width ||
        height != image.extent.height) {
        cham_buffer_ahb_release(held);
        refused_once("the image's size isn't the buffer's");
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    VkAndroidHardwareBufferPropertiesANDROID props = {VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID};
    VkResult result =
        ((PFN_vkGetAndroidHardwareBufferPropertiesANDROID)dev->dmabuf.ahb_properties)(dev->o.real, ahb, &props);
    if (result != VK_SUCCESS || !props.memoryTypeBits) {
        cham_buffer_ahb_release(held);
        refused_once("Android's driver takes no such buffer");
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    /* The memory is the Android buffer, for the image: what else the
     * program's chain asks for, of what an import may carry, goes along. */
    VkImportAndroidHardwareBufferInfoANDROID buffer = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, .buffer = ahb};
    VkMemoryDedicatedAllocateInfo mine_dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
                                                    .pNext = &buffer, .image = image.image};
    const VkMemoryAllocateFlagsInfo *flags = in_chain(info->pNext, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    VkMemoryAllocateFlagsInfo mine_flags;
    if (flags) {
        mine_flags = *flags;
        mine_flags.pNext = NULL;
        buffer.pNext = &mine_flags;
    }
    VkMemoryAllocateInfo mine = *info;
    mine.pNext = &mine_dedicated;
    mine.allocationSize = props.allocationSize;
    if (!(props.memoryTypeBits & 1u << info->memoryTypeIndex))
        mine.memoryTypeIndex = first_type(dev, props.memoryTypeBits);
    result = DEV_FN(&dev->o, vkAllocateMemory)(dev->o.real, &mine, allocator, memory);
    cham_buffer_ahb_release(held); /* the memory holds its own */
    if (result == VK_SUCCESS)
        close(import->fd); /* an import owns the file it took */
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *pAllocateInfo,
                                                    const VkAllocationCallbacks *pAllocator, VkDeviceMemory *pMemory)
{
    struct device *dev = (struct device *)device;
    const VkImportMemoryFdInfoKHR *import = in_chain(pAllocateInfo->pNext, VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR);
    if (import && import->handleType == DMABUF) {
        if (!dev->dmabuf.ok)
            return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        return import_dmabuf(dev, pAllocateInfo, import, pAllocator, pMemory);
    }
    return DEV_FN(&dev->o, vkAllocateMemory)(dev->o.real, pAllocateInfo, pAllocator, pMemory);
}
