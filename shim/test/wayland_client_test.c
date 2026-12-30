/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of GPU rendering for Wayland apps (vendor/wayland.c, whose
 * buffers reach chameleon-kernel as GEM handles on the render node), end to
 * end:
 *
 *  - a compositor thread (real libwayland-server) with wl_compositor and a
 *    zwp_linux_dmabuf_v1 that, like KWin's EGL import, only accepts a dmabuf
 *    that chameleon-kernel knows as a session buffer (asked through
 *    libchameleon.so, which also tells it the socket from our bind()), and
 *    that imports each one on the render node too, as wlroots does;
 *  - the app: real libwayland-client + libwayland-egl, EGL through the
 *    system's glvnd -> libEGL_chameleon.so -> fake Android driver whose
 *    window surfaces render into (fake) AImageReaders;
 *  - or, with VULKAN_WINDOW_TEST, a Vulkan app: the system's Vulkan loader
 *    -> libvulkan_chameleon.so -> fake_android_vulkan.c, whose swapchain
 *    presents into the same kind of reader. Its frames are drawn by a real
 *    driver, and the compositor looks at their pixels.
 */
#define _GNU_SOURCE
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include <wayland-egl.h>
#include <wayland-server.h>

#include <drm.h>
#include <drm_fourcc.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <vulkan/vulkan.h>
#include <vulkan/vulkan_wayland.h>

#include "check.h"

/* ---- compositor ---- */

static const struct wl_interface *k_null[8];
static const struct wl_interface k_params_iface;
static const struct wl_interface *k_create_params_types[] = {&k_params_iface};
static const struct wl_message k_dmabuf_requests[] = {
    {"destroy", "", k_null},
    {"create_params", "n", k_create_params_types},
};
static const struct wl_message k_dmabuf_events[] = {
    {"format", "u", k_null},
    {"modifier", "3uuu", k_null},
};
static const struct wl_interface k_dmabuf_iface = {"zwp_linux_dmabuf_v1", 3, 2, k_dmabuf_requests, 2,
                                                   k_dmabuf_events};
static const struct wl_interface *k_create_immed_types[] = {&wl_buffer_interface, NULL, NULL, NULL, NULL};
static const struct wl_interface *k_created_types[] = {&wl_buffer_interface};
static const struct wl_message k_params_requests[] = {
    {"destroy", "", k_null},
    {"add", "huuuuu", k_null},
    {"create", "iiuu", k_null},
    {"create_immed", "2niiuu", k_create_immed_types},
};
static const struct wl_message k_params_events[] = {
    {"created", "n", k_created_types},
    {"failed", "", k_null},
};
static const struct wl_interface k_params_iface = {"zwp_linux_buffer_params_v1", 3, 4, k_params_requests, 2,
                                                   k_params_events};

/* wp_presentation: when a commit is on screen. */
static const struct wl_interface k_feedback_iface;
static const struct wl_interface *k_feedback_types[] = {&wl_surface_interface, &k_feedback_iface};
static const struct wl_message k_presentation_requests[] = {
    {"destroy", "", k_null},
    {"feedback", "on", k_feedback_types},
};
static const struct wl_message k_presentation_events[] = {{"clock_id", "u", k_null}};
static const struct wl_interface k_presentation_iface = {"wp_presentation", 1, 2, k_presentation_requests, 1,
                                                         k_presentation_events};
static const struct wl_interface *k_sync_types[] = {&wl_output_interface};
static const struct wl_message k_feedback_events[] = {
    {"sync_output", "o", k_sync_types},
    {"presented", "uuuuuuu", k_null},
    {"discarded", "", k_null},
};
static const struct wl_interface k_feedback_iface = {"wp_presentation_feedback", 1, 0, NULL, 3, k_feedback_events};

static int g_render = -1; /* the compositor's render node */
static struct {
    int buffers_created, buffers_known_to_kwin, buffers_unknown, buffers_prime;
    int buffers_rows; /* those named LINEAR */
    int commits, releases, frames_done;
    int last_width, last_height, last_stride;
    uint8_t shown[4]; /* the first pixel of the buffer on screen */
    uint32_t last_format;
    uint64_t last_modifier;
    int last_fd, last_ready; /* the buffer of the last commit, and whether poll() called it readable then */
    volatile int stop;
    volatile int hold; /* a compositor still using every buffer it was given: none released */
    struct wl_resource *held[16];
    int held_count;
    volatile int silent; /* a window that isn't on screen: nothing said of its frames */
    int feedbacks, discarded;
} srv;

static void *(*buffer_ahb_acquire)(int); /* libchameleon: AHardwareBuffer * or NULL */
static void (*buffer_ahb_release)(void *);

struct surface {
    struct wl_resource *pending, *current;
    struct wl_list frames;
    struct wl_resource *asked, *waiting; /* feedback for the next commit, and of the one not on screen yet */
};

struct buffer {
    struct wl_resource *resource;
    int width, height;
    int fd;
    struct surface *on; /* shown there */
};

struct params {
    int fd;
    uint32_t stride;
    uint64_t modifier;
};

static void buffer_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    wl_resource_destroy(r);
}
static const struct wl_buffer_interface k_buffer_impl = {.destroy = buffer_destroy};
static void buffer_free(struct wl_resource *r)
{
    struct buffer *b = wl_resource_get_user_data(r);
    if (b->on)
        b->on->current = NULL;
    close(b->fd);
    free(b);
}

static void params_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    wl_resource_destroy(r);
}
static void params_add(struct wl_client *c, struct wl_resource *r, int32_t fd, uint32_t plane, uint32_t offset,
                       uint32_t stride, uint32_t mod_hi, uint32_t mod_lo)
{
    (void)c, (void)plane, (void)offset;
    struct params *p = wl_resource_get_user_data(r);
    if (p->fd >= 0)
        close(p->fd);
    p->fd = fd;
    p->stride = stride;
    p->modifier = (uint64_t)mod_hi << 32 | mod_lo;
}
static void params_create(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h, uint32_t f, uint32_t fl)
{
    (void)c, (void)r, (void)w, (void)h, (void)f, (void)fl;
}
static void params_create_immed(struct wl_client *client, struct wl_resource *r, uint32_t id, int32_t w, int32_t h,
                                uint32_t format, uint32_t flags)
{
    (void)flags;
    struct params *p = wl_resource_get_user_data(r);
    /* What KWin's EGL import does through the vendor: find the AHB. */
    void *ahb = p->fd >= 0 && buffer_ahb_acquire ? buffer_ahb_acquire(p->fd) : NULL;
    if (ahb)
        srv.buffers_known_to_kwin++;
    else
        srv.buffers_unknown++;
    if (ahb)
        buffer_ahb_release(ahb);
    struct drm_prime_handle prime = {.fd = p->fd};
    if (p->fd >= 0 && ioctl(g_render, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) == 0 && prime.handle) {
        srv.buffers_prime++;
        struct drm_gem_close close_handle = {.handle = prime.handle};
        ioctl(g_render, DRM_IOCTL_GEM_CLOSE, &close_handle);
    }
    srv.buffers_created++;
    srv.last_width = w;
    srv.last_height = h;
    srv.last_stride = (int)p->stride;
    srv.last_format = format;
    srv.last_modifier = p->modifier;
    srv.buffers_rows += p->modifier == DRM_FORMAT_MOD_LINEAR;
    struct buffer *b = calloc(1, sizeof *b);
    b->width = w;
    b->height = h;
    b->fd = dup(p->fd);
    b->resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
    wl_resource_set_implementation(b->resource, &k_buffer_impl, b, buffer_free);
}
static const struct {
    void *fns[4];
} k_params_impl = {{params_destroy, params_add, params_create, params_create_immed}};
static void params_free(struct wl_resource *r)
{
    struct params *p = wl_resource_get_user_data(r);
    if (p->fd >= 0)
        close(p->fd);
    free(p);
}

static void dmabuf_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    wl_resource_destroy(r);
}
static void dmabuf_create_params(struct wl_client *client, struct wl_resource *r, uint32_t id)
{
    struct params *p = calloc(1, sizeof *p);
    p->fd = -1;
    struct wl_resource *res = wl_resource_create(client, &k_params_iface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(res, &k_params_impl, p, params_free);
}
static const struct {
    void *fns[2];
} k_dmabuf_impl = {{dmabuf_destroy, dmabuf_create_params}};
static void bind_dmabuf(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &k_dmabuf_iface, (int)version, id);
    wl_resource_set_implementation(r, &k_dmabuf_impl, NULL, NULL);
    /* As KWin: plain rows, and the driver's own layout unnamed; or as
     * Weston's Vulkan renderer: plain rows and nothing else. */
    static const uint32_t formats[] = {DRM_FORMAT_ABGR8888,    DRM_FORMAT_XBGR8888,    DRM_FORMAT_ARGB8888,
                                       DRM_FORMAT_XRGB8888,    DRM_FORMAT_ABGR2101010, DRM_FORMAT_XBGR2101010};
    for (unsigned i = 0; i < sizeof formats / sizeof formats[0]; i++) {
        wl_resource_post_event(r, 0 /* format */, formats[i]);
        if (!getenv("COMPOSITOR_ROWS_ONLY"))
            wl_resource_post_event(r, 1 /* modifier */, formats[i], (uint32_t)(DRM_FORMAT_MOD_INVALID >> 32),
                                   (uint32_t)DRM_FORMAT_MOD_INVALID);
        wl_resource_post_event(r, 1 /* modifier */, formats[i], 0u, 0u);
    }
}

/* Every window buffer so far came with the layout this compositor takes. */
static int layouts_right(void)
{
    return srv.buffers_created > 0 && srv.buffers_rows == (getenv("COMPOSITOR_ROWS_ONLY") ? srv.buffers_created : 0);
}
static const char *layout_name(void)
{
    return getenv("COMPOSITOR_ROWS_ONLY") ? "named as plain rows" : "implicit modifier";
}

static void surface_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    wl_resource_destroy(r);
}
static void surface_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *buffer, int32_t x,
                           int32_t y)
{
    (void)c, (void)x, (void)y;
    struct surface *s = wl_resource_get_user_data(r);
    s->pending = buffer;
}
static void surface_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)c, (void)r, (void)x, (void)y, (void)w, (void)h;
}
static void surface_frame(struct wl_client *client, struct wl_resource *r, uint32_t id)
{
    struct surface *s = wl_resource_get_user_data(r);
    struct wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, id);
    wl_resource_set_implementation(cb, NULL, NULL, NULL);
    wl_list_insert(s->frames.prev, wl_resource_get_link(cb));
}
static void feedback_say(struct wl_resource **feedback, int event)
{
    if (event == 1)
        wl_resource_post_event(*feedback, 1 /* presented */, 0u, 1u, 0u, 16666666u, 0u, 1u, 0u);
    else
        wl_resource_post_event(*feedback, 2 /* discarded */);
    wl_resource_destroy(*feedback);
    *feedback = NULL;
}
static void presentation_destroy(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    wl_resource_destroy(r);
}
static void presentation_feedback(struct wl_client *client, struct wl_resource *r, struct wl_resource *surface,
                                  uint32_t id)
{
    (void)r;
    struct surface *s = wl_resource_get_user_data(surface);
    s->asked = wl_resource_create(client, &k_feedback_iface, 1, id);
    srv.feedbacks++;
}
static const struct {
    void *fns[2];
} k_presentation_impl = {{presentation_destroy, presentation_feedback}};
static void bind_presentation(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &k_presentation_iface, (int)version, id);
    wl_resource_set_implementation(r, &k_presentation_impl, NULL, NULL);
    wl_resource_post_event(r, 0 /* clock_id */, 1u);
}

static void surface_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *region)
{
    (void)c, (void)r, (void)region;
}
/* The buffer's first pixel as who is handed its file sees it: through the
 * session's buffer of that file, as a compositor's import does (the file
 * itself is the memory only where the kernel's dmabufs can be told apart). */
static int first_pixel(int fd, uint8_t out[4])
{
    int (*pixels_fd)(int) = dlsym(RTLD_DEFAULT, "cham_test_pixels_fd");
    int mem = pixels_fd ? pixels_fd(fd) : -1;
    uint8_t *pixels = mem >= 0 ? mmap(NULL, 4, PROT_READ, MAP_SHARED, mem, 0) : MAP_FAILED;
    if (pixels != MAP_FAILED) {
        memcpy(out, pixels, 4);
        munmap(pixels, 4);
    }
    if (mem >= 0)
        close(mem);
    return pixels != MAP_FAILED;
}

static void surface_commit(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (s->pending && s->pending != s->current) {
        if (s->current && srv.hold && srv.held_count < 16) {
            srv.held[srv.held_count++] = s->current;
        } else if (s->current) {
            wl_resource_post_event(s->current, 0 /* release */);
            srv.releases++;
        }
        if (s->current)
            ((struct buffer *)wl_resource_get_user_data(s->current))->on = NULL;
        s->current = s->pending;
        ((struct buffer *)wl_resource_get_user_data(s->current))->on = s;
    }
    s->pending = NULL;
    if (s->current) { /* what a compositor would sample */
        struct buffer *b = wl_resource_get_user_data(s->current);
        first_pixel(b->fd, srv.shown);
        /* ...after asking whether it is finished, as KWin does */
        struct pollfd ready = {.fd = b->fd, .events = POLLIN};
        srv.last_ready = poll(&ready, 1, 0);
        srv.last_fd = b->fd;
    }
    srv.commits++;
    if (s->waiting) { /* a newer frame before that one was shown */
        feedback_say(&s->waiting, 2);
        srv.discarded++;
    }
    s->waiting = s->asked;
    s->asked = NULL;
    if (s->waiting && !srv.silent)
        feedback_say(&s->waiting, 1);
    struct wl_resource *cb, *tmp;
    wl_resource_for_each_safe(cb, tmp, &s->frames) {
        wl_resource_post_event(cb, 0 /* done */, 0u);
        wl_list_remove(wl_resource_get_link(cb));
        wl_resource_destroy(cb);
        srv.frames_done++;
    }
}
static void surface_int(struct wl_client *c, struct wl_resource *r, int32_t v)
{
    (void)c, (void)r, (void)v;
}
static void surface_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y)
{
    (void)c, (void)r, (void)x, (void)y;
}
static const struct wl_surface_interface k_surface_impl = {
    .destroy = surface_destroy,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_region,
    .set_input_region = surface_region,
    .commit = surface_commit,
    .set_buffer_transform = surface_int,
    .set_buffer_scale = surface_int,
    .damage_buffer = surface_damage,
    .offset = surface_offset,
};
static void surface_free(struct wl_resource *r)
{
    struct surface *s = wl_resource_get_user_data(r);
    if (s->current)
        ((struct buffer *)wl_resource_get_user_data(s->current))->on = NULL;
    free(s);
}
static void compositor_create_surface(struct wl_client *client, struct wl_resource *r, uint32_t id)
{
    struct surface *s = calloc(1, sizeof *s);
    wl_list_init(&s->frames);
    struct wl_resource *res = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(res, &k_surface_impl, s, surface_free);
}
static void compositor_create_region(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    (void)c, (void)r, (void)id;
}
static const struct wl_compositor_interface k_compositor_impl = {
    .create_surface = compositor_create_surface,
    .create_region = compositor_create_region,
};
static void bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    struct wl_resource *r = wl_resource_create(client, &wl_compositor_interface, (int)version, id);
    wl_resource_set_implementation(r, &k_compositor_impl, NULL, NULL);
}

static void *server_main(void *arg)
{
    struct wl_display *display = arg;
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    while (!srv.stop) {
        wl_event_loop_dispatch(loop, 10);
        while (!srv.hold && srv.held_count > 0) { /* done with them now */
            wl_resource_post_event(srv.held[--srv.held_count], 0 /* release */);
            srv.releases++;
        }
        wl_display_flush_clients(display);
    }
    return NULL;
}

/* ---- the app ---- */

static struct wl_compositor *g_compositor;
static struct wl_proxy *g_dmabuf;
static void global(void *data, struct wl_registry *registry, uint32_t name, const char *iface, uint32_t version)
{
    (void)data, (void)version;
    if (strcmp(iface, "wl_compositor") == 0)
        g_compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
    else if (strcmp(iface, "zwp_linux_dmabuf_v1") == 0)
        g_dmabuf = wl_registry_bind(registry, name, &k_dmabuf_iface, 3);
}
static void global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data, (void)registry, (void)name;
}
static const struct wl_registry_listener k_registry_listener = {global, global_remove};

/* ---- the Vulkan app ---- */

static VkDevice vk_dev;
static VkQueue vk_queue;
static VkCommandBuffer vk_cmd;
static VkSemaphore vk_acquired, vk_drawn;

static uint64_t vk_number; /* of vk_frame()'s next frame, if not 0 */

/* One frame: the next image, filled with a colour, presented. */
static VkResult vk_frame(VkSwapchainKHR swapchain, VkImage *images, float r, float g, float b)
{
    uint32_t i = 0;
    VkResult result = vkAcquireNextImageKHR(vk_dev, swapchain, UINT64_MAX, vk_acquired, VK_NULL_HANDLE, &i);
    if (result != VK_SUCCESS)
        return result;
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(vk_cmd, &begin);
    VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier to_clear = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                     .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                     .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                     .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = images[i],
                                     .subresourceRange = whole};
    vkCmdPipelineBarrier(vk_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0,
                         NULL, 1, &to_clear);
    VkClearColorValue colour = {.float32 = {r, g, b, 1}};
    vkCmdClearColorImage(vk_cmd, images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &whole);
    VkImageMemoryBarrier to_present = to_clear;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_present.dstAccessMask = 0;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(vk_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL,
                         0, NULL, 1, &to_present);
    vkEndCommandBuffer(vk_cmd);
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &vk_acquired, .pWaitDstStageMask = &stage, .commandBufferCount = 1,
                           .pCommandBuffers = &vk_cmd, .signalSemaphoreCount = 1, .pSignalSemaphores = &vk_drawn};
    result = vkQueueSubmit(vk_queue, 1, &submit, VK_NULL_HANDLE);
    if (result != VK_SUCCESS)
        return result;
    VkPresentIdKHR number = {.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1,
                             .pPresentIds = &vk_number};
    VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                                .pWaitSemaphores = &vk_drawn, .swapchainCount = 1, .pSwapchains = &swapchain,
                                .pImageIndices = &i, .pNext = vk_number ? &number : NULL};
    result = vkQueuePresentKHR(vk_queue, &present);
    vkQueueWaitIdle(vk_queue); /* the one command buffer is free again */
    return result;
}

/* One frame drawn the way most programs do: a render pass on a view of the
 * image in the swapchain's format, cleared to one grey. */
static VkResult vk_frame_view(VkSwapchainKHR swapchain, VkImage *images, VkFormat format, uint32_t w, uint32_t h,
                              float grey)
{
    uint32_t i = 0;
    VkResult result = vkAcquireNextImageKHR(vk_dev, swapchain, UINT64_MAX, vk_acquired, VK_NULL_HANDLE, &i);
    if (result != VK_SUCCESS)
        return result;
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = images[i],
                                 .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                 .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView view;
    if ((result = vkCreateImageView(vk_dev, &vci, NULL, &view)) != VK_SUCCESS)
        return result;
    VkAttachmentDescription att = {.format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
                                   .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                   .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                   .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                   .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                   .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                .pColorAttachments = &ref};
    VkRenderPassCreateInfo rpci = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
                                   .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sub};
    VkRenderPass pass;
    vkCreateRenderPass(vk_dev, &rpci, NULL, &pass);
    VkFramebufferCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass,
                                   .attachmentCount = 1, .pAttachments = &view, .width = w, .height = h,
                                   .layers = 1};
    VkFramebuffer fb;
    vkCreateFramebuffer(vk_dev, &fci, NULL, &fb);
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(vk_cmd, &begin);
    VkClearValue clear = {.color.float32 = {grey, grey, grey, 1}};
    VkRenderPassBeginInfo rpbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass,
                                  .framebuffer = fb, .renderArea = {{0, 0}, {w, h}}, .clearValueCount = 1,
                                  .pClearValues = &clear};
    vkCmdBeginRenderPass(vk_cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdEndRenderPass(vk_cmd);
    vkEndCommandBuffer(vk_cmd);
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &vk_acquired, .pWaitDstStageMask = &stage, .commandBufferCount = 1,
                           .pCommandBuffers = &vk_cmd, .signalSemaphoreCount = 1, .pSignalSemaphores = &vk_drawn};
    result = vkQueueSubmit(vk_queue, 1, &submit, VK_NULL_HANDLE);
    if (result == VK_SUCCESS) {
        VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                                    .pWaitSemaphores = &vk_drawn, .swapchainCount = 1, .pSwapchains = &swapchain,
                                    .pImageIndices = &i};
        result = vkQueuePresentKHR(vk_queue, &present);
    }
    vkQueueWaitIdle(vk_queue);
    vkDestroyFramebuffer(vk_dev, fb, NULL);
    vkDestroyRenderPass(vk_dev, pass, NULL);
    vkDestroyImageView(vk_dev, view, NULL);
    return result;
}

/* A program's own image or buffer, in memory of `want` properties. */
static VkDeviceMemory vk_memory(VkPhysicalDevice phys, VkMemoryRequirements need, VkMemoryPropertyFlags want)
{
    VkPhysicalDeviceMemoryProperties mem;
    vkGetPhysicalDeviceMemoryProperties(phys, &mem);
    uint32_t type = 0;
    for (uint32_t t = 0; t < mem.memoryTypeCount; t++)
        if ((need.memoryTypeBits & 1u << t) && (mem.memoryTypes[t].propertyFlags & want) == want) {
            type = t;
            break;
        }
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = need.size,
                                .memoryTypeIndex = type};
    VkDeviceMemory memory = VK_NULL_HANDLE;
    vkAllocateMemory(vk_dev, &mai, NULL, &memory);
    return memory;
}

static VkImage vk_image(VkPhysicalDevice phys, VkFormat format, uint32_t w, uint32_t h,
                        VkSampleCountFlagBits samples, VkImageUsageFlags usage, VkDeviceMemory *memory)
{
    VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                             .format = format, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                             .samples = samples, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                             .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage image;
    vkCreateImage(vk_dev, &ici, NULL, &image);
    VkMemoryRequirements need;
    vkGetImageMemoryRequirements(vk_dev, image, &need);
    *memory = vk_memory(phys, need, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    vkBindImageMemory(vk_dev, image, *memory, 0);
    return image;
}

static void vk_layout(VkImage image, VkImageLayout from, VkImageLayout to)
{
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                              .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                              .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
                              .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(vk_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                         1, &b);
}

/* A frame whose commands on the acquired image `record` writes; the image
 * is in TRANSFER_DST_OPTIMAL for them and is left there. */
static VkResult vk_frame_with(VkSwapchainKHR swapchain, VkImage *images, void (*record)(VkImage, void *), void *ctx)
{
    uint32_t i = 0;
    VkResult result = vkAcquireNextImageKHR(vk_dev, swapchain, UINT64_MAX, vk_acquired, VK_NULL_HANDLE, &i);
    if (result != VK_SUCCESS)
        return result;
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(vk_cmd, &begin);
    vk_layout(images[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    record(images[i], ctx);
    vk_layout(images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    vkEndCommandBuffer(vk_cmd);
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &vk_acquired, .pWaitDstStageMask = &stage, .commandBufferCount = 1,
                           .pCommandBuffers = &vk_cmd, .signalSemaphoreCount = 1, .pSignalSemaphores = &vk_drawn};
    result = vkQueueSubmit(vk_queue, 1, &submit, VK_NULL_HANDLE);
    if (result == VK_SUCCESS) {
        VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                                    .pWaitSemaphores = &vk_drawn, .swapchainCount = 1, .pSwapchains = &swapchain,
                                    .pImageIndices = &i};
        result = vkQueuePresentKHR(vk_queue, &present);
    }
    vkQueueWaitIdle(vk_queue);
    return result;
}

/* What the sRGB checks below do with an acquired image. */
struct srgb_case {
    uint32_t w, h;
    VkImage other;   /* a program's image: blit source, blit target or resolve source */
    VkBuffer readback;
    int kind;        /* 0 clear, 1 blit in, 2 clear + blit out, 3 resolve in */
};

static void srgb_record(VkImage image, void *ctx)
{
    struct srgb_case *k = ctx;
    VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageSubresourceLayers layer = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    VkClearColorValue grey = {.float32 = {0.5f, 0.5f, 0.5f, 1}};
    VkImageBlit all = {layer, {{0, 0, 0}, {(int32_t)k->w, (int32_t)k->h, 1}}, layer,
                       {{0, 0, 0}, {(int32_t)k->w, (int32_t)k->h, 1}}};
    if (k->kind == 0 || k->kind == 2)
        vkCmdClearColorImage(vk_cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &grey, 1, &whole);
    if (k->kind == 1)
        vkCmdBlitImage(vk_cmd, k->other, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &all, VK_FILTER_NEAREST);
    if (k->kind == 2) {
        vk_layout(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        vk_layout(k->other, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdBlitImage(vk_cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, k->other,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &all, VK_FILTER_NEAREST);
        vk_layout(k->other, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy back = {.imageSubresource = layer, .imageExtent = {k->w, k->h, 1}};
        vkCmdCopyImageToBuffer(vk_cmd, k->other, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, k->readback, 1, &back);
        vk_layout(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    if (k->kind == 3) {
        VkImageResolve r = {layer, {0, 0, 0}, layer, {0, 0, 0}, {k->w, k->h, 1}};
        vkCmdResolveImage(vk_cmd, k->other, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    }
}

/* A program's image cleared to 0.5 grey and made a transfer source. */
static void vk_grey_source(VkImage image)
{
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(vk_cmd, &begin);
    vk_layout(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue grey = {.float32 = {0.5f, 0.5f, 0.5f, 1}};
    VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(vk_cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &grey, 1, &whole);
    vk_layout(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkEndCommandBuffer(vk_cmd);
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
                           .pCommandBuffers = &vk_cmd};
    vkQueueSubmit(vk_queue, 1, &submit, VK_NULL_HANDLE);
    vkQueueWaitIdle(vk_queue);
}

/* 0.5 sRGB-encoded is 0.735: 187 or 188 by rounding */
static int shown_encoded_grey(void)
{
    return (srv.shown[0] == 187 || srv.shown[0] == 188) && srv.shown[1] == srv.shown[0] &&
           srv.shown[2] == srv.shown[0];
}

static int shown(int r, int g, int b)
{
    return srv.shown[0] == r && srv.shown[1] == g && srv.shown[2] == b;
}

static int has_extension(const VkExtensionProperties *list, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (strcmp(list[i].extensionName, name) == 0)
            return 1;
    return 0;
}

/* The first and last pixel of the 48x16 session buffer behind a dmabuf. */
static int dmabuf_pixels(int dmabuf, uint8_t first[4], uint8_t last[4])
{
    int (*pixels_fd)(int) = dlsym(RTLD_DEFAULT, "cham_test_pixels_fd");
    int fd = pixels_fd ? pixels_fd(dmabuf) : -1;
    off_t size = lseek(fd, 0, SEEK_END);
    const uint8_t *px = size > 0 ? mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (fd >= 0)
        close(fd);
    if (px == MAP_FAILED)
        return 0;
    memcpy(first, px, 4);
    memcpy(last, px + 15 * (size / 16) + 47 * 4, 4);
    munmap((void *)px, size);
    return 1;
}

static int open_files(void)
{
    int n = 0;
    for (int fd = 0; fd < 1024; fd++)
        n += fcntl(fd, F_GETFD) >= 0;
    return n;
}

/* Memory made to be handed out: an image cleared by the driver, seen through
 * its dmabuf as the rest of the session sees it (chameleon-kernel's buffer),
 * also once the memory is gone; the dmabuf taken in again. */
static void vulkan_dmabuf_export(VkDevice dev, VkQueue q, VkCommandPool pool)
{
    printf("an image's memory handed out as a dmabuf\n");
    PFN_vkGetMemoryFdKHR get_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdKHR");
    PFN_vkGetSemaphoreFdKHR get_semaphore = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(dev, "vkGetSemaphoreFdKHR");
    static const struct {
        VkFormat format;
        const char *name;
        uint8_t pixel[4]; /* of the colour f03090 */
    } k_kinds[] = {{VK_FORMAT_R8G8B8A8_UNORM, "RGBA", {0xf0, 0x30, 0x90, 0xff}},
                   {VK_FORMAT_B8G8R8A8_UNORM, "BGRA", {0x90, 0x30, 0xf0, 0xff}}};
    for (int k = 0; k < 2; k++) {
        if (k == 1 && getenv("FAKE_NO_BGRA"))
            break;
        int files = open_files();
        VkExternalMemoryImageCreateInfo ext_image = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                                     .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ext_image,
                                .imageType = VK_IMAGE_TYPE_2D, .format = k_kinds[k].format,
                                .extent = {48, 16, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
                                .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VkImage image;
        VkResult r = vkCreateImage(dev, &ii, NULL, &image);
        VkMemoryRequirements need;
        vkGetImageMemoryRequirements(dev, image, &need);
        VkExportMemoryAllocateInfo export = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
                                             .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &export,
                                    .allocationSize = need.size,
                                    .memoryTypeIndex = (uint32_t)__builtin_ctz(need.memoryTypeBits)};
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (k == 0) {
            r = vkAllocateMemory(dev, &mai, NULL, &memory);
            CHECK(r == VK_ERROR_OUT_OF_DEVICE_MEMORY, "memory to hand out that names no image: refused (%d)", r);
        }
        VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = image};
        export.pNext = &ded;
        r = vkAllocateMemory(dev, &mai, NULL, &memory);
        CHECK(r == VK_SUCCESS, "%s: memory made to be handed out (%d)", k_kinds[k].name, r);
        if (r != VK_SUCCESS)
            return;
        vkBindImageMemory(dev, image, memory, 0);

        VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkCommandBuffer cb;
        vkAllocateCommandBuffers(dev, &cai, &cb);
        VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cb, &cbi);
        VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
                                   .subresourceRange = whole};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                             1, &in);
        VkClearColorValue colour = {.float32 = {0xf0 / 255.f, 0x30 / 255.f, 0x90 / 255.f, 1}};
        vkCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_GENERAL, &colour, 1, &whole);
        vkEndCommandBuffer(cb);
        /* The program's fence for who reads the dmabuf: a sync file. */
        VkExportSemaphoreCreateInfo es = {.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
                                          .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &es};
        VkSemaphore done;
        vkCreateSemaphore(dev, &sci, NULL, &done);
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb,
                           .signalSemaphoreCount = 1, .pSignalSemaphores = &done};
        vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
        VkSemaphoreGetFdInfoKHR sg = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, .semaphore = done,
                                      .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT};
        int sync = -1;
        get_semaphore(dev, &sg, &sync);
        if (sync >= 0)
            close(sync);
        vkQueueWaitIdle(q);

        VkMemoryGetFdInfoKHR gi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = memory,
                                   .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        int fd = -1;
        r = get_fd(dev, &gi, &fd);
        uint8_t first[4] = {0}, last[4] = {0};
        dmabuf_pixels(fd, first, last);
        CHECK(r == VK_SUCCESS && (fcntl(fd, F_GETFD) & FD_CLOEXEC) && memcmp(first, k_kinds[k].pixel, 4) == 0 &&
                  memcmp(last, k_kinds[k].pixel, 4) == 0,
              "%s: its dmabuf shows the session what was drawn (%d, %02x%02x%02x)", k_kinds[k].name, r, first[0],
              first[1], first[2]);

        /* Taken in again, to be handed out again: the same file. */
        VkImage again;
        vkCreateImage(dev, &ii, NULL, &again);
        VkImportMemoryFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .pNext = &export,
                                       .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = dup(fd)};
        ded.image = again;
        mai.pNext = &imp;
        VkDeviceMemory memory2 = VK_NULL_HANDLE;
        r = vkAllocateMemory(dev, &mai, NULL, &memory2);
        gi.memory = memory2;
        int fd2 = -1;
        struct stat a = {0}, b = {0};
        if (r == VK_SUCCESS)
            r = get_fd(dev, &gi, &fd2);
        CHECK(r == VK_SUCCESS && fstat(fd, &a) == 0 && fstat(fd2, &b) == 0 && a.st_ino == b.st_ino,
              "%s: taken in again and handed out again, the same dmabuf (%d)", k_kinds[k].name, r);
        close(fd2);
        vkDestroyImage(dev, again, NULL);
        vkFreeMemory(dev, memory2, NULL);

        vkFreeCommandBuffers(dev, pool, 1, &cb);
        vkDestroySemaphore(dev, done, NULL);
        vkDestroyImage(dev, image, NULL);
        vkFreeMemory(dev, memory, NULL);
        memset(first, 0, 4);
        dmabuf_pixels(fd, first, last);
        CHECK(memcmp(first, k_kinds[k].pixel, 4) == 0, "%s: the memory is gone, the dmabuf keeps the buffer",
              k_kinds[k].name);
        close(fd);
        CHECK(open_files() == files, "%s: no file left behind (%d, %d before)", k_kinds[k].name, open_files(), files);
    }
}

/* The layout of a dmabuf by its DRM format modifier, as ANGLE, KWin and Mesa's
 * zink ask for it: the format's modifiers, the image question with one, an
 * import by the exact layout, and an export that asks where its pixels lie.
 * dmabuf: the 64x32 buffer of vulkan_dmabuf(), `out` its read-back buffer. */
static void vulkan_modifiers(VkPhysicalDevice phys, VkDevice dev, VkQueue q, VkCommandPool pool, int dmabuf,
                             uint32_t stride, VkBuffer out, const uint8_t *got)
{
    printf("images with a DRM format modifier\n");
    VkDrmFormatModifierPropertiesListEXT list = {.sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 props = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &list};
    VkDrmFormatModifierPropertiesEXT mods[4] = {{.drmFormatModifier = 1}};
    vkGetPhysicalDeviceFormatProperties2(phys, VK_FORMAT_R8G8B8A8_UNORM, &props);
    uint32_t count = list.drmFormatModifierCount;
    list.drmFormatModifierCount = 4;
    list.pDrmFormatModifierProperties = mods;
    vkGetPhysicalDeviceFormatProperties2(phys, VK_FORMAT_R8G8B8A8_UNORM, &props);
    VkFormatFeatureFlags wanted = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                  VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    CHECK(count == 1 && list.drmFormatModifierCount == 1 && mods[0].drmFormatModifier == DRM_FORMAT_MOD_LINEAR &&
              mods[0].drmFormatModifierPlaneCount == 1 &&
              (mods[0].drmFormatModifierTilingFeatures & wanted) == wanted && props.pNext == &list,
          "RGBA: LINEAR alone, one plane (%u, features 0x%x)", count, mods[0].drmFormatModifierTilingFeatures);
    list.drmFormatModifierCount = 0;
    vkGetPhysicalDeviceFormatProperties2(phys, VK_FORMAT_R8G8B8A8_UNORM, &props);
    CHECK(list.drmFormatModifierCount == 0 && props.formatProperties.optimalTilingFeatures, "...none written where there is no room");
    list.pDrmFormatModifierProperties = NULL;
    list.drmFormatModifierCount = 7;
    vkGetPhysicalDeviceFormatProperties2(phys, VK_FORMAT_B8G8R8A8_UNORM, &props);
    CHECK(list.drmFormatModifierCount == (getenv("FAKE_NO_BGRA") ? 0 : 1),
          "BGRA: %s", getenv("FAKE_NO_BGRA") ? "none, as the driver takes no such buffer" : "the same");

    VkPhysicalDeviceImageDrmFormatModifierInfoEXT mi = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
        .drmFormatModifier = DRM_FORMAT_MOD_LINEAR, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkPhysicalDeviceExternalImageFormatInfo ei = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
                                                  .pNext = &mi,
                                                  .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkPhysicalDeviceImageFormatInfo2 fi = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                                           .pNext = &ei, .format = VK_FORMAT_R8G8B8A8_UNORM, .type = VK_IMAGE_TYPE_2D,
                                           .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
                                           .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VkExternalImageFormatProperties ep = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 fp = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &ep};
    VkResult r = vkGetPhysicalDeviceImageFormatProperties2(phys, &fi, &fp);
    CHECK(r == VK_SUCCESS &&
              (ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) &&
              (ep.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
              ei.pNext == &mi, "a dmabuf's image by it: importable and exportable (%d)", r);
    /* The same question with the two structures the other way round. */
    fi.pNext = &mi;
    mi.pNext = &ei;
    ei.pNext = NULL;
    r = vkGetPhysicalDeviceImageFormatProperties2(phys, &fi, &fp);
    CHECK(r == VK_SUCCESS && mi.pNext == &ei && fi.pNext == &mi, "...in any order of the question's chain (%d)", r);
    mi.drmFormatModifier = 0x0100000000000001; /* Intel's X tiling */
    /* The layer refuses the question of a modifier it was not told of. */
    if (!getenv("VK_INSTANCE_LAYERS")) {
        r = vkGetPhysicalDeviceImageFormatProperties2(phys, &fi, &fp);
        CHECK(r == VK_ERROR_FORMAT_NOT_SUPPORTED, "another device's modifier: no such image (%d)", r);
    }

    /* Imported by its layout, as ANGLE does. */
    PFN_vkGetImageDrmFormatModifierPropertiesEXT which =
        (PFN_vkGetImageDrmFormatModifierPropertiesEXT)vkGetDeviceProcAddr(dev, "vkGetImageDrmFormatModifierPropertiesEXT");
    static const uint8_t left[4] = {0xf0, 0x30, 0x90, 0xff}, right[4] = {0x20, 0xc8, 0x60, 0xff};
    for (int wrong = 1; wrong >= 0; wrong--) {
        VkSubresourceLayout plane = {.rowPitch = wrong ? stride * 2 : stride};
        VkImageDrmFormatModifierExplicitCreateInfoEXT one = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
            .drmFormatModifier = DRM_FORMAT_MOD_LINEAR, .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = &plane};
        VkExternalMemoryImageCreateInfo ext = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                               .pNext = &one,
                                               .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ext,
                                .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                                .extent = {64, 32, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
                                .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VkImage image = VK_NULL_HANDLE;
        r = vkCreateImage(dev, &ii, NULL, &image);
        CHECK(r == VK_SUCCESS && ext.pNext == &one && ii.pNext == &ext, "an image by an exact layout, rows of %u bytes (%d)",
              (unsigned)plane.rowPitch, r);
        if (r != VK_SUCCESS)
            return;
        VkMemoryRequirements need;
        vkGetImageMemoryRequirements(dev, image, &need);
        VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = image};
        VkImportMemoryFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .pNext = &ded,
                                       .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = dup(dmabuf)};
        VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
                                    .allocationSize = need.size,
                                    .memoryTypeIndex = (uint32_t)__builtin_ctz(need.memoryTypeBits)};
        VkDeviceMemory memory = VK_NULL_HANDLE;
        r = vkAllocateMemory(dev, &mai, NULL, &memory);
        if (wrong) {
            CHECK(r == VK_ERROR_INVALID_EXTERNAL_HANDLE, "...the buffer's rows are shorter: the import is refused (%d)", r);
            close(imp.fd);
            vkDestroyImage(dev, image, NULL);
            continue;
        }
        CHECK(r == VK_SUCCESS, "...the buffer's own: imported (%d)", r);
        if (r != VK_SUCCESS)
            return;
        vkBindImageMemory(dev, image, memory, 0);
        VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                           .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VkCommandBuffer cb;
        vkAllocateCommandBuffers(dev, &cai, &cb);
        VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cb, &cbi);
        vkCmdFillBuffer(cb, out, 0, VK_WHOLE_SIZE, 0);
        VkMemoryBarrier filled = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                  .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
        VkImageMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                                   .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL, .dstQueueFamilyIndex = 0,
                                   .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &filled, 0, NULL,
                             1, &in);
        VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {64, 32, 1}};
        vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out, 1, &copy);
        VkMemoryBarrier to_host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                   .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, NULL, 0,
                             NULL);
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(q);
        CHECK(memcmp(got + (5 * 64 + 3) * 4, left, 4) == 0 && memcmp(got + (20 * 64 + 50) * 4, right, 4) == 0,
              "...it holds the buffer's pixels");
        VkImageDrmFormatModifierPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT,
                                                    .drmFormatModifier = 1};
        CHECK(which && which(dev, image, &mp) == VK_SUCCESS && mp.drmFormatModifier == DRM_FORMAT_MOD_LINEAR,
              "...and says its modifier is LINEAR");
        vkFreeCommandBuffers(dev, pool, 1, &cb);
        vkDestroyImage(dev, image, NULL);
        vkFreeMemory(dev, memory, NULL);
    }

    /* To be handed out, any of the modifiers the program knows; where its
     * pixels will lie is asked before there is memory, and holds after. And
     * an image of this driver's alone. */
    for (int shared = 1; shared >= 0; shared--) {
        const uint64_t known[] = {0x0100000000000001, DRM_FORMAT_MOD_LINEAR};
        VkImageDrmFormatModifierListCreateInfoEXT any = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
            .drmFormatModifierCount = 1, .pDrmFormatModifiers = known + 1};
        if (!getenv("VK_INSTANCE_LAYERS")) {
            any.drmFormatModifierCount = 2;
            any.pDrmFormatModifiers = known;
        }
        VkExternalMemoryImageCreateInfo ext = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                               .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        any.pNext = shared ? &ext : NULL;
        VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &any,
                                .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                                .extent = {48, 16, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
                                .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VkImage image = VK_NULL_HANDLE;
        r = vkCreateImage(dev, &ii, NULL, &image);
        if (r != VK_SUCCESS) {
            CHECK(0, "an image by a list of modifiers (%d)", r);
            return;
        }
        VkImageSubresource plane = {VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0};
        VkSubresourceLayout before = {.offset = 9}, after = {.offset = 9};
        vkGetImageSubresourceLayout(dev, image, &plane, &before);
        if (!shared) {
            CHECK(before.offset == 0 && before.rowPitch >= 48 * 4, "an image of the driver's alone: rows of %u bytes",
                  (unsigned)before.rowPitch);
            vkDestroyImage(dev, image, NULL);
            break;
        }
        VkMemoryRequirements need;
        vkGetImageMemoryRequirements(dev, image, &need);
        VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = image};
        VkExportMemoryAllocateInfo export = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &ded,
                                             .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &export,
                                    .allocationSize = need.size,
                                    .memoryTypeIndex = (uint32_t)__builtin_ctz(need.memoryTypeBits)};
        VkDeviceMemory memory = VK_NULL_HANDLE;
        r = vkAllocateMemory(dev, &mai, NULL, &memory);
        if (r == VK_SUCCESS)
            r = vkBindImageMemory(dev, image, memory, 0);
        vkGetImageSubresourceLayout(dev, image, &plane, &after);
        VkMemoryGetFdInfoKHR gi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = memory,
                                   .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        int fd = -1;
        if (r == VK_SUCCESS)
            r = ((PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdKHR"))(dev, &gi, &fd);
        int (*pixels_fd)(int) = dlsym(RTLD_DEFAULT, "cham_test_pixels_fd");
        int pixels = pixels_fd ? pixels_fd(fd) : -1;
        off_t size = lseek(pixels, 0, SEEK_END);
        CHECK(r == VK_SUCCESS && before.offset == 0 && size > 0 && before.rowPitch == (VkDeviceSize)size / 16 &&
                  after.rowPitch == before.rowPitch && after.offset == 0,
              "an image handed out: rows of %u bytes, said before and after, are the buffer's (%d, %lld bytes)",
              (unsigned)before.rowPitch, r, (long long)size);
        close(pixels);
        close(fd);
        vkDestroyImage(dev, image, NULL);
        vkFreeMemory(dev, memory, NULL);
    }
}

/* A session buffer's dmabuf taken into the card's Vulkan driver
 * (VK_EXT_external_memory_dma_buf), the way ANGLE, KWin or gamescope take a
 * client's buffer: an image made for dma-buf memory, its needs asked before
 * anything is bound, the fd's memory types asked, the dmabuf imported for
 * the image. The pixels written into the buffer are what the image holds. */
static void vulkan_dmabuf(void)
{
    printf("a session buffer's dmabuf taken in by the Vulkan driver\n");
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance inst;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) {
        CHECK(0, "an instance");
        return;
    }
    /* The stand-in's counts of Android buffers brought in and sync files
     * (loaded with the instance), left as found for the window checks after this. */
    int *imported = dlsym(dlopen(getenv("CHAMELEON_ANDROID_VULKAN"), RTLD_NOW | RTLD_NOLOAD), "fake_vulkan_state");
    int imported_before = imported ? imported[0] : 0, sync_files_before = imported ? imported[2] : 0;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &phys);
    VkExtensionProperties exts[256];
    n = 256;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, exts);
    CHECK(has_extension(exts, n, "VK_EXT_external_memory_dma_buf") && has_extension(exts, n, "VK_KHR_external_memory_fd") &&
              has_extension(exts, n, "VK_EXT_image_drm_format_modifier") &&
              !has_extension(exts, n, "VK_ANDROID_external_memory_android_hardware_buffer"),
          "dma-bufs offered, with modifiers (Android's buffers not)");

    /* The image format question, with a dmabuf's handle type. */
    VkPhysicalDeviceExternalImageFormatInfo ext_info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkPhysicalDeviceImageFormatInfo2 fi = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                                           .pNext = &ext_info, .format = VK_FORMAT_R8G8B8A8_UNORM,
                                           .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_LINEAR,
                                           .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VkExternalImageFormatProperties ext_props = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 fp = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &ext_props};
    VkResult r = vkGetPhysicalDeviceImageFormatProperties2(phys, &fi, &fp);
    VkExternalMemoryProperties *m = &ext_props.externalMemoryProperties;
    if (getenv("FAKE_NO_LINEAR")) {
        /* What Android's driver says of its own buffers holds. */
        CHECK(r == VK_ERROR_FORMAT_NOT_SUPPORTED,
              "a driver that draws into no plain buffer: no dmabuf image of plain rows either (%d)", r);
        vkDestroyInstance(inst, NULL);
        return;
    }
    CHECK(r == VK_SUCCESS &&
              m->externalMemoryFeatures == (VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT |
                                            VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT |
                                            VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) &&
              fp.imageFormatProperties.maxMipLevels == 1 && fp.imageFormatProperties.maxArrayLayers == 1 &&
              m->compatibleHandleTypes == VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
          "a dmabuf's image: importable and exportable, only for its image (%d, features 0x%x)", r, m->externalMemoryFeatures);
    VkPhysicalDeviceExternalBufferInfo bi = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
                                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                             .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkExternalBufferProperties bp = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    bp.externalMemoryProperties.externalMemoryFeatures = ~0u;
    vkGetPhysicalDeviceExternalBufferProperties(phys, &bi, &bp);
    CHECK(bp.externalMemoryProperties.externalMemoryFeatures == 0, "...but no buffers of dmabufs");

    float priority = 1;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                   .pQueuePriorities = &priority};
    const char *device_exts[] = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf",
                                 "VK_KHR_external_semaphore_fd", "VK_EXT_image_drm_format_modifier",
                                 "VK_KHR_image_format_list"};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = 5,
                              .ppEnabledExtensionNames = device_exts};
    VkDevice dev;
    r = vkCreateDevice(phys, &dci, NULL, &dev);
    CHECK(r == VK_SUCCESS, "a device with them (%d)", r);
    if (r != VK_SUCCESS)
        return;
    PFN_vkGetMemoryFdPropertiesKHR fd_props =
        (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdPropertiesKHR");

    /* A session buffer, 64x32, its left half one colour, its right another,
     * written through its dmabuf (on the host, plain memory). An Android
     * buffer of the stand-in Android's, made a buffer of the session as a
     * window's are (libchameleon's host build has stand-in buffers of a kind
     * of its own, which the stand-in Vulkan driver can't read). */
    struct ahb_desc_t {
        uint32_t width, height, layers, format;
        uint64_t usage;
        uint32_t stride, rfu0;
        uint64_t rfu1;
    } desc = {.width = 64, .height = 32, .layers = 1, .format = 1 /* RGBA8888 */,
              .usage = 0x22 /* plain rows: the CPU's, rarely */};
    void *android = dlopen(getenv("CHAMELEON_ANDROID_NATIVEWINDOW"), RTLD_NOW | RTLD_LOCAL);
    int (*ahb_allocate)(const struct ahb_desc_t *, void **);
    const void *(*ahb_handle)(const void *);
    void (*ahb_release)(void *);
    struct cham_bo *(*bo_wrap)(void *, const void *, uint32_t, uint32_t, uint32_t, uint32_t, void (*)(void *));
    uint32_t (*bo_handle_open)(struct cham_bo *, int);
    int (*bo_export_fd)(struct cham_bo *);
    *(void **)&ahb_allocate = android ? dlsym(android, "AHardwareBuffer_allocate") : NULL;
    *(void **)&ahb_handle = android ? dlsym(android, "AHardwareBuffer_getNativeHandle") : NULL;
    *(void **)&ahb_release = android ? dlsym(android, "AHardwareBuffer_release") : NULL;
    *(void **)&bo_wrap = dlsym(RTLD_DEFAULT, "cham_bo_wrap");
    *(void **)&bo_handle_open = dlsym(RTLD_DEFAULT, "cham_bo_handle_open");
    *(void **)&bo_export_fd = dlsym(RTLD_DEFAULT, "cham_bo_export_fd");
    void *ahb = NULL;
    if (ahb_allocate && bo_wrap)
        ahb_allocate(&desc, &ahb);
    struct cham_bo *bo = ahb ? bo_wrap(ahb, ahb_handle(ahb), 64, 32, 256, DRM_FORMAT_ABGR8888, ahb_release) : NULL;
    int dmabuf = bo && bo_handle_open(bo, g_render) ? bo_export_fd(bo) : -1;
    /* Written into the Android buffer itself: on a kernel whose dmabufs
     * share one inode the dmabuf is a stand-in file without the pixels. */
    const struct {
        int version, numFds, numInts;
        int data[];
    } *nh = ahb ? ahb_handle(ahb) : NULL;
    off_t size = nh ? lseek(nh->data[0], 0, SEEK_END) : 0;
    uint8_t *px = size > 0 && dmabuf >= 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, nh->data[0], 0)
                                         : MAP_FAILED;
    CHECK(px != MAP_FAILED, "a session buffer to take in (%d, %lld bytes)", dmabuf, (long long)size);
    if (px == MAP_FAILED)
        return;
    uint32_t stride = (uint32_t)(size / 32);
    static const uint8_t left[4] = {0xf0, 0x30, 0x90, 0xff}, right[4] = {0x20, 0xc8, 0x60, 0xff};
    for (uint32_t y = 0; y < 32; y++)
        for (uint32_t x = 0; x < 64; x++)
            memcpy(px + y * stride + x * 4, x < 32 ? left : right, 4);
    munmap(px, size);

    VkExternalMemoryImageCreateInfo ext_image = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
                                                 .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ext_image,
                            .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {64, 32, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
                            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage image;
    r = vkCreateImage(dev, &ii, NULL, &image);
    CHECK(r == VK_SUCCESS, "an image for dma-buf memory (%d)", r);
    VkMemoryDedicatedRequirements dreq = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements2 req = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &dreq};
    VkImageMemoryRequirementsInfo2 ri = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = image};
    vkGetImageMemoryRequirements2(dev, &ri, &req);
    CHECK(req.memoryRequirements.size >= 64 * 32 * 4 && req.memoryRequirements.memoryTypeBits &&
              dreq.requiresDedicatedAllocation,
          "its needs before it is bound: %llu bytes, types 0x%x, only memory of its own",
          (unsigned long long)req.memoryRequirements.size, req.memoryRequirements.memoryTypeBits);
    VkMemoryFdPropertiesKHR fdp = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    r = fd_props(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dmabuf, &fdp);
    uint32_t types = fdp.memoryTypeBits & req.memoryRequirements.memoryTypeBits;
    CHECK(r == VK_SUCCESS && types, "the dmabuf's memory types (0x%x, with the image's 0x%x)", fdp.memoryTypeBits,
          types);

    /* Refused: an import that names no image; a file that is no session
     * buffer. The file stays the program's then. */
    int stays = dup(dmabuf);
    VkImportMemoryFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
                                   .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = stays};
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
                                .allocationSize = req.memoryRequirements.size,
                                .memoryTypeIndex = (uint32_t)__builtin_ctz(types ? types : 1)};
    VkDeviceMemory memory = VK_NULL_HANDLE;
    r = vkAllocateMemory(dev, &mai, NULL, &memory);
    CHECK(r == VK_ERROR_INVALID_EXTERNAL_HANDLE && fcntl(stays, F_GETFD) >= 0,
          "an import naming no image: refused, the file still the program's (%d)", r);
    int other = memfd_create("not a buffer", 0);
    if (ftruncate(other, 64 * 32 * 4) != 0) {
    }
    VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = image};
    imp.pNext = &ded;
    imp.fd = other;
    r = vkAllocateMemory(dev, &mai, NULL, &memory);
    CHECK(r == VK_ERROR_INVALID_EXTERNAL_HANDLE && fcntl(other, F_GETFD) >= 0,
          "a file that is no session buffer: refused (%d)", r);
    close(other);

    /* The import: the file is the driver's then. */
    imp.fd = stays;
    r = vkAllocateMemory(dev, &mai, NULL, &memory);
    int taken = fcntl(stays, F_GETFD) < 0 && errno == EBADF;
    CHECK(r == VK_SUCCESS && taken, "the dmabuf imported for its image, the file taken (%d)", r);
    if (r != VK_SUCCESS) {
        close(stays);
        return;
    }
    r = vkBindImageMemory(dev, image, memory, 0);
    CHECK(r == VK_SUCCESS, "bound (%d)", r);

    /* The pixels, read back through Vulkan. */
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 64 * 32 * 4,
                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer out;
    vkCreateBuffer(dev, &bci, NULL, &out);
    VkMemoryRequirements breq;
    vkGetBufferMemoryRequirements(dev, out, &breq);
    VkPhysicalDeviceMemoryProperties mem;
    vkGetPhysicalDeviceMemoryProperties(phys, &mem);
    uint32_t host = 0;
    for (uint32_t t = 0; t < mem.memoryTypeCount; t++)
        if ((breq.memoryTypeBits & 1u << t) &&
            (mem.memoryTypes[t].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            host = t;
            break;
        }
    VkMemoryAllocateInfo oai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = breq.size,
                                .memoryTypeIndex = host};
    VkDeviceMemory out_mem;
    vkAllocateMemory(dev, &oai, NULL, &out_mem);
    vkBindBufferMemory(dev, out, out_mem, 0);
    VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandPool pool;
    vkCreateCommandPool(dev, &cpi, NULL, &pool);
    VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb;
    vkAllocateCommandBuffers(dev, &cai, &cb);
    VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(cb, &cbi);
    /* The buffer's pixels came from outside: kept through the move to a
     * layout for copying (from the foreign queue family to this one). */
    VkImageMemoryBarrier in = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL, .dstQueueFamilyIndex = 0,
                               .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
                         &in);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {64, 32, 1}};
    vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out, 1, &copy);
    VkMemoryBarrier to_host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &to_host, 0, NULL, 0,
                         NULL);
    vkEndCommandBuffer(cb);
    VkQueue q;
    vkGetDeviceQueue(dev, 0, 0, &q);
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(q);
    uint8_t *got = NULL;
    vkMapMemory(dev, out_mem, 0, VK_WHOLE_SIZE, 0, (void **)&got);
    int right_place = got && memcmp(got + (5 * 64 + 3) * 4, left, 4) == 0 && memcmp(got + (20 * 64 + 50) * 4, right, 4) == 0;
    CHECK(right_place, "the image holds the buffer's pixels (%02x%02x%02x %02x%02x%02x)", got ? got[(5 * 64 + 3) * 4] : 0,
          got ? got[(5 * 64 + 3) * 4 + 1] : 0, got ? got[(5 * 64 + 3) * 4 + 2] : 0, got ? got[(20 * 64 + 50) * 4] : 0,
          got ? got[(20 * 64 + 50) * 4 + 1] : 0, got ? got[(20 * 64 + 50) * 4 + 2] : 0);

    /* An image whose size isn't the buffer's: refused. */
    ii.extent = (VkExtent3D){32, 32, 1};
    VkImage small;
    vkCreateImage(dev, &ii, NULL, &small);
    ded.image = small;
    imp.fd = dup(dmabuf);
    VkDeviceMemory none = VK_NULL_HANDLE;
    r = vkAllocateMemory(dev, &mai, NULL, &none);
    CHECK(r == VK_ERROR_INVALID_EXTERNAL_HANDLE, "an image of another size: refused (%d)", r);
    close(imp.fd);
    vkDestroyImage(dev, small, NULL);

    vulkan_dmabuf_export(dev, q, pool);
    vulkan_modifiers(phys, dev, q, pool, dmabuf, stride, out, got);

    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyBuffer(dev, out, NULL);
    vkFreeMemory(dev, out_mem, NULL);
    vkDestroyImage(dev, image, NULL);
    vkFreeMemory(dev, memory, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    close(dmabuf);
    if (imported) {
        imported[0] = imported_before;
        imported[2] = sync_files_before;
    }
}

static void vulkan_app(struct wl_display *display, struct wl_surface *surface)
{
    printf("Vulkan windows\n");
    VkExtensionProperties exts[256];
    uint32_t n = 256;
    vkEnumerateInstanceExtensionProperties(NULL, &n, exts);
    CHECK(has_extension(exts, n, "VK_KHR_surface") && has_extension(exts, n, "VK_KHR_wayland_surface") &&
              !has_extension(exts, n, "VK_KHR_android_surface"),
          "Wayland surfaces offered (Android's own kind not)");
    const char *instance_exts[] = {"VK_KHR_surface", "VK_KHR_wayland_surface"};
    /* Vulkan 1.0, as vkcube asks for. */
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_0};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                .enabledExtensionCount = 2, .ppEnabledExtensionNames = instance_exts};
    VkInstance inst;
    VkResult r = vkCreateInstance(&ici, NULL, &inst);
    CHECK(r == VK_SUCCESS, "an instance with them (%d)", r);
    if (r != VK_SUCCESS)
        return;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &phys);
    VkWaylandSurfaceCreateInfoKHR wsci = {.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
                                          .display = display, .surface = surface};
    VkSurfaceKHR vk_surface = VK_NULL_HANDLE;
    r = vkCreateWaylandSurfaceKHR(inst, &wsci, NULL, &vk_surface);
    CHECK(r == VK_SUCCESS && vk_surface, "a surface on a wl_surface (%d)", r);
    if (r != VK_SUCCESS)
        return;
    VkBool32 can = VK_FALSE;
    r = vkGetPhysicalDeviceSurfaceSupportKHR(phys, 0, vk_surface, &can);
    CHECK(r == VK_SUCCESS && can && vkGetPhysicalDeviceWaylandPresentationSupportKHR(phys, 0, display),
          "the device's queue presents to it and to the compositor");
    VkSurfaceCapabilitiesKHR caps;
    r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, vk_surface, &caps);
    CHECK(r == VK_SUCCESS && caps.currentExtent.width == UINT32_MAX && caps.minImageExtent.width == 1 &&
              caps.maxImageExtent.width >= 2048,
          "a Wayland window: its size is the swapchain's");
    CHECK(caps.supportedCompositeAlpha == (VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR) &&
              caps.supportedTransforms == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR && caps.minImageCount >= 2,
          "opaque or pre-multiplied alpha, never rotated, at least %u images", caps.minImageCount);
    VkSurfaceFormatKHR formats[16];
    n = 16;
    r = vkGetPhysicalDeviceSurfaceFormatsKHR(phys, vk_surface, &n, formats);
    /* 10-bit too where the phone makes such buffers and the driver's own
     * swapchain may show them. */
    const char *wsi_env = getenv("CHAMELEON_VULKAN_WSI");
    int deep = !getenv("FAKE_AHB_NO_DEEP") && !(wsi_env && strcmp(wsi_env, "android") == 0);
    CHECK(r == VK_SUCCESS && n >= 2u + deep && formats[0].format == VK_FORMAT_R8G8B8A8_UNORM &&
              formats[1].format == VK_FORMAT_R8G8B8A8_SRGB &&
              (!deep || formats[2].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32),
          deep ? "formats: 8-bit RGBA, plain and sRGB, and 10-bit RGBA (%u)"
               : "formats: 8-bit RGBA, plain and sRGB; no 10-bit (%u)", n);
    /* BGRA where the phone makes such buffers and the driver draws into
     * them as plain rows (panvk does, the stock Mali doesn't). */
    int bgra = !getenv("FAKE_AHB_NO_BGRA") && !getenv("FAKE_NO_BGRA") && !getenv("FAKE_NO_LINEAR") &&
               !(wsi_env && strcmp(wsi_env, "android") == 0);
    uint32_t at = 2u + deep;
    CHECK(n == at + 2u * bgra &&
              (!bgra || (formats[at].format == VK_FORMAT_B8G8R8A8_UNORM &&
                         formats[at + 1].format == VK_FORMAT_B8G8R8A8_SRGB)),
          bgra ? "...and 8-bit BGRA, plain and sRGB, after them" : "...and no BGRA (%u)", n);
    n = 1;
    r = vkGetPhysicalDeviceSurfaceFormatsKHR(phys, vk_surface, &n, formats);
    CHECK(r == VK_INCOMPLETE && n == 1, "...a list that doesn't fit is cut and says so");
    VkPresentModeKHR modes[8];
    n = 8;
    r = vkGetPhysicalDeviceSurfacePresentModesKHR(phys, vk_surface, &n, modes);
    CHECK(r == VK_SUCCESS && n == 2 && modes[0] == VK_PRESENT_MODE_FIFO_KHR && modes[1] == VK_PRESENT_MODE_MAILBOX_KHR,
          "present modes: FIFO and mailbox");

    n = 256;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, exts);
    CHECK(has_extension(exts, n, "VK_KHR_swapchain"), "swapchains offered");
    float priority = 1;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                   .pQueuePriorities = &priority};
    const char *device_exts[] = {"VK_KHR_swapchain"};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = 1,
                              .ppEnabledExtensionNames = device_exts};
    r = vkCreateDevice(phys, &dci, NULL, &vk_dev);
    CHECK(r == VK_SUCCESS, "a device with them (%d)", r);
    if (r != VK_SUCCESS)
        return;
    vkGetDeviceQueue(vk_dev, 0, 0, &vk_queue);
    VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool pool;
    vkCreateCommandPool(vk_dev, &cpci, NULL, &pool);
    VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    vkAllocateCommandBuffers(vk_dev, &cbai, &vk_cmd);
    VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(vk_dev, &sci, NULL, &vk_acquired);
    vkCreateSemaphore(vk_dev, &sci, NULL, &vk_drawn);

    VkSwapchainCreateInfoKHR scci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = vk_surface,
                                     .minImageCount = caps.minImageCount, .imageFormat = VK_FORMAT_R8G8B8A8_UNORM,
                                     .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = {64, 32},
                                     .imageArrayLayers = 1,
                                     .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                     .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                     .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                                     .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE};
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    r = vkCreateSwapchainKHR(vk_dev, &scci, NULL, &swapchain);
    CHECK(r == VK_SUCCESS, "an opaque FIFO swapchain of 64x32, which Android only knows as \"inherit\" (%d)", r);
    if (r != VK_SUCCESS)
        return;
    VkImage images[16];
    uint32_t image_count = 16;
    vkGetSwapchainImagesKHR(vk_dev, swapchain, &image_count, images);

    static const float k_colours[6][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 1, 0}, {0, 1, 1}, {1, 0, 1}};
    int right = 0;
    r = VK_SUCCESS;
    for (int i = 0; i < 6 && r == VK_SUCCESS; i++) {
        r = vk_frame(swapchain, images, k_colours[i][0], k_colours[i][1], k_colours[i][2]);
        wl_display_roundtrip(display);
        right += shown((int)k_colours[i][0] * 255, (int)k_colours[i][1] * 255, (int)k_colours[i][2] * 255);
    }
    CHECK(r == VK_SUCCESS && srv.commits == 6 && right == 6,
          "6 frames -> %d commits, each with its colour on screen (%d)", srv.commits, right);
    CHECK(srv.buffers_created >= 2 && srv.buffers_created <= 3 && srv.buffers_unknown == 0 &&
              srv.buffers_known_to_kwin == srv.buffers_created && srv.buffers_prime == srv.buffers_created,
          "%d zero-copy buffers, all known to KWin and its render node", srv.buffers_created);
    CHECK(srv.last_width == 64 && srv.last_height == 32 && srv.last_stride == 256 &&
              srv.last_format == DRM_FORMAT_XBGR8888 && layouts_right(),
          "dmabuf %dx%d stride %d, XBGR8888 (opaque), %s", srv.last_width, srv.last_height, srv.last_stride,
          layout_name());
    CHECK(srv.releases == 5 && srv.frames_done == 6, "buffers released (%d) and frames paced (%d callbacks)",
          srv.releases, srv.frames_done);
    struct { int buffers_imported, android_swapchains, sync_files; } *vk_state =
        dlsym(dlopen(getenv("CHAMELEON_ANDROID_VULKAN"), RTLD_NOW | RTLD_NOLOAD), "fake_vulkan_state");
    const char *wsi = getenv("CHAMELEON_VULKAN_WSI");
    int no_linear = getenv("FAKE_NO_LINEAR") != NULL;
    int android_wsi = (wsi && strcmp(wsi, "android") == 0) || no_linear;
    if (android_wsi)
        CHECK(vk_state && vk_state->android_swapchains == 1 && vk_state->buffers_imported == 0,
              no_linear ? "a driver that draws into no plain buffer: Android's swapchain instead"
                        : "CHAMELEON_VULKAN_WSI=android: Android's swapchain, as before");
    else
        CHECK(vk_state && vk_state->android_swapchains == 0 && vk_state->buffers_imported == 3 &&
                  vk_state->sync_files == 6,
              "the driver's own swapchain: %d buffers of its own, a sync file with each frame (%d), no Android swapchain",
              vk_state ? vk_state->buffers_imported : -1, vk_state ? vk_state->sync_files : -1);

    /* The window gets another size: a new swapchain, this one unpaced and
     * with alpha. */
    VkSwapchainKHR old = swapchain;
    scci.imageExtent = (VkExtent2D){80, 40};
    scci.compositeAlpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    scci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
    scci.oldSwapchain = old;
    r = vkCreateSwapchainKHR(vk_dev, &scci, NULL, &swapchain);
    vkDestroySwapchainKHR(vk_dev, old, NULL);
    image_count = 16;
    vkGetSwapchainImagesKHR(vk_dev, swapchain, &image_count, images);
    int created = srv.buffers_created;
    right = 0;
    for (int i = 0; i < 4 && r == VK_SUCCESS; i++) {
        r = vk_frame(swapchain, images, k_colours[i][0], k_colours[i][1], k_colours[i][2]);
        wl_display_roundtrip(display);
        right += shown((int)k_colours[i][0] * 255, (int)k_colours[i][1] * 255, (int)k_colours[i][2] * 255);
    }
    CHECK(r == VK_SUCCESS && srv.commits == 10 && right == 4, "a mailbox swapchain of 80x40: 4 more frames shown (%d)",
          r);
    CHECK(srv.last_width == 80 && srv.last_height == 40 && srv.last_format == DRM_FORMAT_ABGR8888 &&
              srv.buffers_created > created && srv.buffers_unknown == 0,
          "new buffers at %dx%d with alpha reach KWin", srv.last_width, srv.last_height);
    CHECK(srv.frames_done == 6, "and nothing waited for the compositor's frame callbacks");
    struct { int robust_attrib_seen, client_version; char shader[512]; int tex_uploads, create_image_target,
             query_counter_calls, swaps, swap_interval_calls, last_swap_interval, readers, geometry_calls; } *fake =
        dlsym(dlopen(getenv("CHAMELEON_ANDROID_MEDIANDK"), RTLD_NOW | RTLD_NOLOAD), "fake_state");
    CHECK(fake && fake->readers == 1, "one window for the surface's life (%d)", fake ? fake->readers : -1);

    /* sRGB, which Android's buffers aren't: the buffers' plain images,
     * viewed as sRGB, with what acts on them directly put right. */
    old = swapchain;
    scci.imageFormat = VK_FORMAT_R8G8B8A8_SRGB;
    scci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    scci.oldSwapchain = old;
    int imported = vk_state ? vk_state->buffers_imported : 0;
    struct { int buffers_imported, android_swapchains, sync_files, srgb_viewable; } *vk_views = (void *)vk_state;
    int viewable = vk_views ? vk_views->srgb_viewable : 0;
    r = vkCreateSwapchainKHR(vk_dev, &scci, NULL, &swapchain);
    vkDestroySwapchainKHR(vk_dev, old, NULL);
    image_count = 16;
    vkGetSwapchainImagesKHR(vk_dev, swapchain, &image_count, images);
    right = 0;
    for (int i = 0; i < 3 && r == VK_SUCCESS; i++) {
        r = vk_frame(swapchain, images, k_colours[i][0], k_colours[i][1], k_colours[i][2]);
        wl_display_roundtrip(display);
        right += shown((int)k_colours[i][0] * 255, (int)k_colours[i][1] * 255, (int)k_colours[i][2] * 255);
    }
    CHECK(r == VK_SUCCESS && srv.commits == 13 && right == 3 &&
              (android_wsi || (vk_state && vk_state->buffers_imported > imported)),
          "an sRGB swapchain: 3 frames shown in their colours (%d)", r);
    if (!android_wsi)
        CHECK(vk_views && vk_views->srgb_viewable > viewable,
              "...on the buffers' own images, viewed as sRGB (no copy)");
    uint32_t sw = scci.imageExtent.width, sh = scci.imageExtent.height;
    r = vk_frame_view(swapchain, images, VK_FORMAT_R8G8B8A8_SRGB, sw, sh, 0.5f);
    wl_display_roundtrip(display);
    CHECK(r == VK_SUCCESS && shown_encoded_grey(), "drawn through an sRGB view: 0.5 shown encoded (%d, %d)", r,
          srv.shown[0]);
    struct srgb_case k = {.w = sw, .h = sh, .kind = 0};
    r = vk_frame_with(swapchain, images, srgb_record, &k);
    wl_display_roundtrip(display);
    CHECK(r == VK_SUCCESS && shown_encoded_grey(), "the image itself cleared to 0.5: shown encoded (%d)",
          srv.shown[0]);
    VkDeviceMemory other_memory, back_memory;
    k.other = vk_image(phys, VK_FORMAT_R8G8B8A8_SRGB, sw, sh, VK_SAMPLE_COUNT_1_BIT,
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &other_memory);
    vk_grey_source(k.other);
    k.kind = 1;
    r = vk_frame_with(swapchain, images, srgb_record, &k);
    wl_display_roundtrip(display);
    CHECK(r == VK_SUCCESS && shown_encoded_grey(), "an sRGB image of 0.5 blitted in: shown encoded (%d)",
          srv.shown[0]);
    vkDestroyImage(vk_dev, k.other, NULL);
    vkFreeMemory(vk_dev, other_memory, NULL);
    k.other = vk_image(phys, VK_FORMAT_R8G8B8A8_UNORM, sw, sh, VK_SAMPLE_COUNT_1_BIT,
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &other_memory);
    VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)sw * sh * 4,
                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    vkCreateBuffer(vk_dev, &bci, NULL, &k.readback);
    VkMemoryRequirements need;
    vkGetBufferMemoryRequirements(vk_dev, k.readback, &need);
    back_memory = vk_memory(phys, need, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    vkBindBufferMemory(vk_dev, k.readback, back_memory, 0);
    k.kind = 2;
    r = vk_frame_with(swapchain, images, srgb_record, &k);
    wl_display_roundtrip(display);
    unsigned char *px = NULL;
    vkMapMemory(vk_dev, back_memory, 0, VK_WHOLE_SIZE, 0, (void **)&px);
    int linear = px ? px[0] : -1;
    if (px)
        vkUnmapMemory(vk_dev, back_memory);
    /* 0.5 read back as linear in a plain image: 127 or 128 */
    CHECK(r == VK_SUCCESS && (linear == 127 || linear == 128) && shown_encoded_grey(),
          "blitted out into a plain image: read as 0.5, decoded (%d)", linear);
    vkDestroyBuffer(vk_dev, k.readback, NULL);
    vkFreeMemory(vk_dev, back_memory, NULL);
    vkDestroyImage(vk_dev, k.other, NULL);
    vkFreeMemory(vk_dev, other_memory, NULL);
    k.other = vk_image(phys, VK_FORMAT_R8G8B8A8_SRGB, sw, sh, VK_SAMPLE_COUNT_4_BIT,
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                       &other_memory);
    vk_grey_source(k.other);
    k.kind = 3;
    r = vk_frame_with(swapchain, images, srgb_record, &k);
    wl_display_roundtrip(display);
    CHECK(r == VK_SUCCESS && shown_encoded_grey(), "a multisampled sRGB image of 0.5 resolved in: shown encoded (%d)",
          srv.shown[0]);
    vkDestroyImage(vk_dev, k.other, NULL);
    vkFreeMemory(vk_dev, other_memory, NULL);

    if (!android_wsi) {
        /* The compositor holds every buffer it gets (still drawing from
         * them): the program must wait for one to come back. */
        srv.hold = 1;
        int frames = 0;
        for (int i = 0; i < 4 && r == VK_SUCCESS; i++) {
            r = vk_frame(swapchain, images, k_colours[i][0], k_colours[i][1], k_colours[i][2]);
            wl_display_roundtrip(display);
            frames += r == VK_SUCCESS;
        }
        VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence;
        vkCreateFence(vk_dev, &fci, NULL, &fence);
        uint32_t index;
        VkResult none = vkAcquireNextImageKHR(vk_dev, swapchain, 0, VK_NULL_HANDLE, fence, &index);
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        VkResult timed = vkAcquireNextImageKHR(vk_dev, swapchain, 20000000, VK_NULL_HANDLE, fence, &index);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long waited_ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
        CHECK(frames == 4 && none == VK_NOT_READY,
              "the compositor holding all 5 buffers: no image to acquire at once (%d)", none);
        CHECK(timed == VK_TIMEOUT && waited_ms >= 15, "...and a wait for one ends when its time is up (%d, %ld ms)",
              timed, waited_ms);
        srv.hold = 0;
        VkResult back = vkAcquireNextImageKHR(vk_dev, swapchain, UINT64_MAX, VK_NULL_HANDLE, fence, &index);
        CHECK(back == VK_SUCCESS && vkWaitForFences(vk_dev, 1, &fence, VK_TRUE, 1000000000) == VK_SUCCESS,
              "buffers given back: an image acquired, its fence signalled (%d)", back);
        vkDestroyFence(vk_dev, fence, NULL);
    }

    /* 10-bit, which zink asks for (a 10-bit EGL config) whether listed or
     * not: the driver's own buffers of that kind, or refused with a reason -
     * Android's swapchain would make buffers the window's reader doesn't
     * take, and nothing would show. */
    old = swapchain;
    scci.imageFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    scci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    scci.oldSwapchain = old;
    created = srv.buffers_created;
    int commits = srv.commits;
    r = vkCreateSwapchainKHR(vk_dev, &scci, NULL, &swapchain);
    vkDestroySwapchainKHR(vk_dev, old, NULL);
    if (deep && !no_linear) {
        image_count = 16;
        vkGetSwapchainImagesKHR(vk_dev, swapchain, &image_count, images);
        right = 0;
        for (int i = 0; i < 3 && r == VK_SUCCESS; i++) {
            r = vk_frame(swapchain, images, k_colours[i][0], k_colours[i][1], k_colours[i][2]);
            wl_display_roundtrip(display);
            /* A2B10G10R10: red in the low 10 bits, green in the next 10 */
            static const int k_bytes[3][3] = {{0xff, 0x03, 0x00}, {0x00, 0xfc, 0x0f}, {0x00, 0x00, 0xf0}};
            right += shown(k_bytes[i][0], k_bytes[i][1], k_bytes[i][2]);
        }
        CHECK(r == VK_SUCCESS && srv.commits == commits + 3 && right == 3,
              "a 10-bit swapchain: 3 frames shown in their colours (%d, %d right)", r, right);
        CHECK(srv.buffers_created > created && srv.last_format == DRM_FORMAT_XBGR2101010 && srv.last_stride == 320 &&
                  srv.buffers_unknown == 0,
              "its buffers reach KWin as XBGR2101010 (opaque), %dx%d stride %d", srv.last_width, srv.last_height,
              srv.last_stride);
    } else {
        CHECK(r == VK_ERROR_INITIALIZATION_FAILED, "a 10-bit swapchain this can't show: refused (%d)", r);
        swapchain = VK_NULL_HANDLE;
    }

    /* BGRA, which Wine and DXVK ask for whether listed or not: buffers of
     * BGRA pixels, told as XRGB8888, or refused with a reason. */
    static const VkFormat k_bgra[2] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
    for (int f = 0; f < 2; f++) {
        old = swapchain;
        scci.imageFormat = k_bgra[f];
        scci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        scci.oldSwapchain = old;
        created = srv.buffers_created;
        commits = srv.commits;
        r = vkCreateSwapchainKHR(vk_dev, &scci, NULL, &swapchain);
        vkDestroySwapchainKHR(vk_dev, old, NULL);
        if (!bgra) {
            CHECK(r == VK_ERROR_INITIALIZATION_FAILED, "a BGRA swapchain this can't show: refused (%d)", r);
            swapchain = VK_NULL_HANDLE;
            continue;
        }
        image_count = 16;
        vkGetSwapchainImagesKHR(vk_dev, swapchain, &image_count, images);
        right = 0;
        if (f == 0) {
            for (int i = 0; i < 3 && r == VK_SUCCESS; i++) {
                r = vk_frame(swapchain, images, k_colours[i][0], k_colours[i][1], k_colours[i][2]);
                wl_display_roundtrip(display);
                /* BGRA in memory: blue first */
                right += shown((int)k_colours[i][2] * 255, (int)k_colours[i][1] * 255, (int)k_colours[i][0] * 255);
            }
            CHECK(r == VK_SUCCESS && srv.commits == commits + 3 && right == 3,
                  "a BGRA swapchain: 3 frames shown in their colours, blue first (%d, %d right)", r, right);
            CHECK(srv.buffers_created > created && srv.last_format == DRM_FORMAT_XRGB8888 &&
                      srv.last_stride == 320 && srv.buffers_unknown == 0,
                  "its buffers reach KWin as XRGB8888 (opaque), %dx%d stride %d", srv.last_width,
                  srv.last_height, srv.last_stride);
        } else {
            /* A clear of a plain image under an sRGB swapchain is encoded
             * (the sRGB fix-up) whatever the order of the channels. */
            r = vk_frame(swapchain, images, 0.5f, 0.5f, 0.5f);
            wl_display_roundtrip(display);
            CHECK(r == VK_SUCCESS && shown(188, 188, 188) && srv.last_format == DRM_FORMAT_XRGB8888,
                  "a BGRA sRGB swapchain: a frame cleared to 0.5 shown as 188 (%d)", r);
        }
    }

    vkDestroySwapchainKHR(vk_dev, swapchain, NULL);
    vkDestroySemaphore(vk_dev, vk_acquired, NULL);
    vkDestroySemaphore(vk_dev, vk_drawn, NULL);
    vkDestroyCommandPool(vk_dev, pool, NULL);
    vkDestroyDevice(vk_dev, NULL);
    vkDestroySurfaceKHR(inst, vk_surface, NULL);
    vkDestroyInstance(inst, NULL);
    wl_display_roundtrip(display);
    CHECK(layouts_right(), "all %d buffers of every swapchain: %s", srv.buffers_created, layout_name());
    CHECK(1, "swapchain, device, surface and instance gone");
}

static double ms_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static PFN_vkWaitForPresentKHR vk_wait;
struct waiter {
    VkSwapchainKHR swapchain;
    uint64_t number;
    VkResult result;
};
static void *waiter_main(void *arg)
{
    struct waiter *w = arg;
    w->result = vk_wait(vk_dev, w->swapchain, w->number, 10000000000ull);
    return NULL;
}

/* Frames with numbers, waited for until they are shown (VK_KHR_present_id,
 * VK_KHR_present_wait), and a swapchain viewed in two formats
 * (VK_KHR_swapchain_mutable_format). */
static void vulkan_present_wait(struct wl_display *display, struct wl_surface *surface)
{
    printf("Vulkan frames waited for\n");
    const char *instance_exts[] = {"VK_KHR_surface", "VK_KHR_wayland_surface"};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                .enabledExtensionCount = 2, .ppEnabledExtensionNames = instance_exts};
    VkInstance inst;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS)
        return;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t n = 1;
    vkEnumeratePhysicalDevices(inst, &n, &phys);
    static VkExtensionProperties exts[512];
    n = 512;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, exts);
    const char *asked = getenv("CHAMELEON_PRESENT_WAIT"), *wsi = getenv("CHAMELEON_VULKAN_WSI");
    int off = !asked || strcmp(asked, "1") != 0;
    int wait_there = has_extension(exts, n, "VK_KHR_present_id") && has_extension(exts, n, "VK_KHR_present_wait");
    int mutable = has_extension(exts, n, "VK_KHR_swapchain_mutable_format");
    VkPhysicalDevicePresentWaitFeaturesKHR wait_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, .presentWait = 7};
    VkPhysicalDevice16BitStorageFeatures between = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES, .pNext = &wait_feature};
    VkPhysicalDevicePresentIdFeaturesKHR id_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, .pNext = &between, .presentId = 7};
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                          .pNext = &id_feature};
    vkGetPhysicalDeviceFeatures2(phys, &features);
    VkBool32 want = off ? VK_FALSE : VK_TRUE;
    CHECK(wait_there == !off && id_feature.presentId == want && wait_feature.presentWait == want &&
              features.pNext == &id_feature && id_feature.pNext == &between && between.pNext == &wait_feature,
          off ? "present ids and waits not offered unless CHAMELEON_PRESENT_WAIT=1 asks for them"
              : "present ids and waits offered, as features too; the program's chain as it was");
    int android_wsi = (wsi && strcmp(wsi, "android") == 0) || getenv("FAKE_NO_LINEAR");
    CHECK(mutable == !android_wsi, android_wsi ? "mutable swapchains not offered on Android's swapchains"
                                               : "mutable swapchains offered");
    float priority = 1;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                   .pQueuePriorities = &priority};
    const char *device_exts[4] = {"VK_KHR_swapchain"};
    uint32_t count = 1;
    if (mutable)
        device_exts[count++] = "VK_KHR_swapchain_mutable_format";
    if (wait_there)
        device_exts[count++] = "VK_KHR_present_id", device_exts[count++] = "VK_KHR_present_wait";
    between = (VkPhysicalDevice16BitStorageFeatures){.sType = between.sType, .pNext = &wait_feature};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                              .pNext = wait_there ? &id_feature : NULL, .pQueueCreateInfos = &qci,
                              .enabledExtensionCount = count, .ppEnabledExtensionNames = device_exts};
    VkResult r = vkCreateDevice(phys, &dci, NULL, &vk_dev);
    CHECK(r == VK_SUCCESS && id_feature.pNext == &between && between.pNext == &wait_feature,
          "a device with them, which Android's driver hears nothing of (%d)", r);
    if (r != VK_SUCCESS)
        return;
    vk_wait = (PFN_vkWaitForPresentKHR)vkGetDeviceProcAddr(vk_dev, "vkWaitForPresentKHR");
    CHECK(!vk_wait == !wait_there, "vkWaitForPresentKHR %s", wait_there ? "is there" : "isn't there");
    vkGetDeviceQueue(vk_dev, 0, 0, &vk_queue);
    VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VkCommandPool pool;
    vkCreateCommandPool(vk_dev, &cpci, NULL, &pool);
    VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    vkAllocateCommandBuffers(vk_dev, &cbai, &vk_cmd);
    VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(vk_dev, &sci, NULL, &vk_acquired);
    vkCreateSemaphore(vk_dev, &sci, NULL, &vk_drawn);
    VkWaylandSurfaceCreateInfoKHR wsci = {.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
                                          .display = display, .surface = surface};
    VkSurfaceKHR vk_surface = VK_NULL_HANDLE;
    vkCreateWaylandSurfaceKHR(inst, &wsci, NULL, &vk_surface);
    VkBool32 can;
    vkGetPhysicalDeviceSurfaceSupportKHR(phys, 0, vk_surface, &can);
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, vk_surface, &caps);
    VkSwapchainCreateInfoKHR scci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = vk_surface,
                                     .minImageCount = caps.minImageCount, .imageFormat = VK_FORMAT_R8G8B8A8_UNORM,
                                     .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = {64, 32},
                                     .imageArrayLayers = 1,
                                     .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                     .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                                     .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
                                     .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE};
    VkSwapchainKHR swapchain = VK_NULL_HANDLE, old;
    VkImage images[16];
    uint32_t image_count = 16;
    if (wait_there) {
        int callbacks = getenv("COMPOSITOR_NO_PRESENTATION") != NULL;
        r = vkCreateSwapchainKHR(vk_dev, &scci, NULL, &swapchain);
        vkGetSwapchainImagesKHR(vk_dev, swapchain, &image_count, images);
        int before = open_files();
        double best = 1e9;
        for (vk_number = 1; vk_number <= 5 && r == VK_SUCCESS; vk_number++) {
            r = vk_frame(swapchain, images, 0, 1, 0);
            double t = ms_now();
            if (r == VK_SUCCESS)
                r = vk_wait(vk_dev, swapchain, vk_number, UINT64_MAX);
            t = ms_now() - t;
            best = t < best ? t : best;
        }
        CHECK(r == VK_SUCCESS && best < 50 && srv.feedbacks == (callbacks ? 0 : 5),
              "5 frames, each waited for until the compositor says it is shown%s (%d, %.1f ms)",
              callbacks ? " (by its frame callback: no wp_presentation)" : "", r, best);
        CHECK(vk_wait(vk_dev, swapchain, 3, 0) == VK_SUCCESS, "an older one counts as shown");
        double t = ms_now();
        r = vk_wait(vk_dev, swapchain, 6, 20000000);
        t = ms_now() - t;
        CHECK(r == VK_TIMEOUT && t >= 19, "one not presented yet: the time runs out (%d, %.1f ms)", r, t);

        /* Waited for in one thread before another presents it. */
        struct waiter w = {.swapchain = swapchain, .number = 8};
        pthread_t thread;
        pthread_create(&thread, NULL, waiter_main, &w);
        usleep(30000);
        r = VK_SUCCESS;
        for (vk_number = 6; vk_number <= 8 && r == VK_SUCCESS; vk_number++)
            r = vk_frame(swapchain, images, 0, 0, 1);
        pthread_join(thread, NULL);
        CHECK(r == VK_SUCCESS && w.result == VK_SUCCESS,
              "waited for in a thread while another draws and presents: neither holds the other up (%d, %d)", r,
              w.result);

        if (!callbacks) {
            /* A window that isn't on screen: no word of its frames. */
            srv.silent = 1;
            vk_number = 9;
            r = vk_frame(swapchain, images, 1, 0, 0);
            VkResult early = vk_wait(vk_dev, swapchain, 9, 20000000);
            t = ms_now();
            VkResult end = vk_wait(vk_dev, swapchain, 9, UINT64_MAX);
            t = ms_now() - t;
            CHECK(r == VK_SUCCESS && early == VK_TIMEOUT && end == VK_SUCCESS && t < 1000,
                  "a hidden window: a wait ends all the same, 0.1 s after the GPU (%d, %d, %.0f ms)", early, end, t);
            /* A frame replaced before it was shown never will be. */
            srv.discarded = 0;
            vk_number = 10;
            r = vk_frame(swapchain, images, 1, 0, 0);
            vk_number = 11;
            if (r == VK_SUCCESS)
                r = vk_frame(swapchain, images, 0, 1, 0);
            wl_display_roundtrip(display);
            VkResult replaced = vk_wait(vk_dev, swapchain, 10, 0), last = vk_wait(vk_dev, swapchain, 11, 0);
            CHECK(r == VK_SUCCESS && srv.discarded == 2 && replaced == VK_SUCCESS && last == VK_TIMEOUT,
                  "a frame replaced before it was shown is done with, the newer one not yet (%d, %d)", replaced, last);
            srv.silent = 0;
        }
        /* Numbered and never asked about: nothing piles up. */
        for (vk_number = 12; vk_number < 112 && r == VK_SUCCESS; vk_number++)
            r = vk_frame(swapchain, images, 0, 1, 0);
        wl_display_roundtrip(display);
        int after = open_files();
        VkResult last = vk_wait(vk_dev, swapchain, 111, 1000000000);
        CHECK(r == VK_SUCCESS && last == VK_SUCCESS && after <= before + 16,
              "100 numbered frames nobody waits for: nothing piles up (%d files, %d before)", after, before);
    }
    vk_number = 0;

    /* Plain images, drawn into through an sRGB view of them. */
    static const VkFormat k_views[3] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UINT};
    VkImageFormatListCreateInfo views = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
                                         .viewFormatCount = 2, .pViewFormats = k_views};
    static const char *const k_names[3] = {"viewed as integers too (a copy)", "viewed as sRGB",
                                           "sRGB itself, viewed as plain"};
    for (int k = 0; k < 3 && mutable; k++) {
        old = swapchain;
        scci.oldSwapchain = old;
        scci.flags = VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
        scci.pNext = &views;
        scci.imageFormat = k == 2 ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        views.viewFormatCount = k == 0 ? 3 : 2;
        r = vkCreateSwapchainKHR(vk_dev, &scci, NULL, &swapchain);
        vkDestroySwapchainKHR(vk_dev, old, NULL);
        if (r != VK_SUCCESS)
            swapchain = VK_NULL_HANDLE;
        image_count = 16;
        if (r == VK_SUCCESS)
            vkGetSwapchainImagesKHR(vk_dev, swapchain, &image_count, images);
        if (r == VK_SUCCESS)
            r = vk_frame_view(swapchain, images, k == 2 ? k_views[0] : k_views[1], 64, 32, 0.5f);
        wl_display_roundtrip(display);
        int through = srv.shown[0];
        if (r == VK_SUCCESS)
            r = vk_frame(swapchain, images, 0.5f, 0.5f, 0.5f);
        wl_display_roundtrip(display);
        int direct = srv.shown[0], plain = k == 2 ? through : direct, srgb = k == 2 ? direct : through;
        CHECK(r == VK_SUCCESS && (plain == 127 || plain == 128) && srgb >= 187 && srgb <= 188,
              "a mutable swapchain %s: 0.5 is %d plain, %d as sRGB (%d)", k_names[k], plain, srgb, r);
    }
    vkDestroySwapchainKHR(vk_dev, swapchain, NULL);
    vkDestroySemaphore(vk_dev, vk_acquired, NULL);
    vkDestroySemaphore(vk_dev, vk_drawn, NULL);
    vkDestroyCommandPool(vk_dev, pool, NULL);
    vkDestroyDevice(vk_dev, NULL);
    vkDestroySurfaceKHR(inst, vk_surface, NULL);
    vkDestroyInstance(inst, NULL);
    wl_display_roundtrip(display);
}

int main(void)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    const char *socket_name = getenv("WAYLAND_DISPLAY");
    if (!runtime || !socket_name || !getenv("__EGL_VENDOR_LIBRARY_FILENAMES")) {
        fprintf(stderr, "run via run-host-test.sh\n");
        return 2;
    }
    *(void **)&buffer_ahb_acquire = dlsym(RTLD_DEFAULT, "cham_buffer_ahb_acquire");
    *(void **)&buffer_ahb_release = dlsym(RTLD_DEFAULT, "cham_buffer_ahb_release");

    /* As a compositor: DRM master first, then its socket, and a second one
     * the app uses below like a proxy's. */
    const char *card_path = getenv("CHAMELEON_DRM_PATH");
    int card = open(card_path ? card_path : "/dev/dri/card0", O_RDWR | O_CLOEXEC);
    g_render = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    struct wl_display *server = wl_display_create();
    if (card < 0 || wl_display_add_socket(server, socket_name) != 0 ||
        wl_display_add_socket(server, "wayland-proxy-cwl") != 0) {
        fprintf(stderr, "cannot create the Wayland socket\n");
        return 1;
    }
    wl_global_create(server, &wl_compositor_interface, 4, NULL, bind_compositor);
    wl_global_create(server, &k_dmabuf_iface, 3, NULL, bind_dmabuf);
    if (!getenv("COMPOSITOR_NO_PRESENTATION"))
        wl_global_create(server, &k_presentation_iface, 1, NULL, bind_presentation);
    pthread_t thread;
    pthread_create(&thread, NULL, server_main, server);

    printf("GPU rendering for Wayland apps\n");
    char old_socket[256];
    snprintf(old_socket, sizeof old_socket, "%s/chameleon-buffers", runtime);
    struct stat st;
    CHECK(buffer_ahb_acquire && stat(old_socket, &st) != 0,
          "no socket of its own for app buffers: they come through the render node");

    /* The app reaches the compositor through another socket, as behind
     * Firefox's wayland-proxy-N: its buffers are shared all the same. */
    setenv("WAYLAND_DISPLAY", "wayland-proxy-cwl", 1);
    socket_name = "wayland-proxy-cwl";

    struct wl_display *display = wl_display_connect(socket_name);
    struct wl_registry *reg = wl_display_get_registry(display);
    wl_registry_add_listener(reg, &k_registry_listener, NULL);
    wl_display_roundtrip(display);
    struct wl_surface *surface = wl_compositor_create_surface(g_compositor);
    if (getenv("VULKAN_WINDOW_TEST")) {
        vulkan_dmabuf();
        vulkan_app(display, surface);
        vulkan_present_wait(display, surface);
        wl_surface_destroy(surface);
        wl_display_roundtrip(display);
        wl_display_disconnect(display);
        srv.stop = 1;
        pthread_join(thread, NULL);
        wl_display_destroy(server);
        printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
        return failures != 0;
    }
    struct wl_egl_window *window = wl_egl_window_create(surface, 64, 32);

    if (getenv("EXPECT_DESKTOP_GL_QT")) {
        /* fake_qtgui.so is preloaded: a Qt built for desktop OpenGL */
        const char *mode = getenv("CHAMELEON_EGL_QT");
        int mesa = mode && strcmp(mode, "mesa") == 0;
        printf("desktop-OpenGL Qt%s\n", mesa ? ", CHAMELEON_EGL_QT=mesa" : "");
        EGLDisplay qdpy = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display, NULL);
        if (mesa) {
            CHECK(qdpy == EGL_NO_DISPLAY, "its Wayland display is left to the other vendors (Mesa)");
        } else {
            eglInitialize(qdpy, NULL, NULL);
            const char *vendor = eglQueryString(qdpy, EGL_VENDOR);
            CHECK(qdpy != EGL_NO_DISPLAY && vendor && strstr(vendor, "NVIDIA") && strcmp(vendor, "NVIDIA") != 0,
                  "GPU display, EGL_VENDOR steers Qt to OpenGL ES: '%s'", vendor ? vendor : "(null)");
        }
        srv.stop = 1;
        pthread_join(thread, NULL);
        printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
        return failures != 0;
    }

    const char *client_exts = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    CHECK(client_exts && strstr(client_exts, "EGL_KHR_platform_wayland"), "Wayland platform advertised");
    EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display, NULL);
    CHECK(dpy != EGL_NO_DISPLAY, "Wayland EGLDisplay from the Chameleon vendor");
    CHECK(eglInitialize(dpy, NULL, NULL), "eglInitialize");
    /* wgpu asks first with no connection named: the driver connects to the
     * default one (WAYLAND_DISPLAY) itself. */
    EGLDisplay def = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, EGL_DEFAULT_DISPLAY, NULL);
    CHECK(def != EGL_NO_DISPLAY && eglInitialize(def, NULL, NULL),
          "Wayland EGLDisplay with no connection named (the default one, as wgpu asks)");
    EGLConfig config;
    EGLint n = 0;
    const EGLint config_attribs[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE};
    eglChooseConfig(dpy, config_attribs, &config, 1, &n);
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, ctx_attribs);
    EGLSurface surf = eglCreatePlatformWindowSurface(dpy, config, window, NULL);
    CHECK(surf != EGL_NO_SURFACE, "window surface for a wl_egl_window");
    CHECK(eglMakeCurrent(dpy, surf, surf, ctx), "eglMakeCurrent on it");
    EGLint w = 0, h = 0;
    eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
    eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
    CHECK(w == 64 && h == 32, "eglQuerySurface: %dx%d", w, h);
    CHECK(eglSwapInterval(dpy, 1), "eglSwapInterval(1)");

    int ok = 1;
    for (int i = 0; i < 6; i++)
        ok &= eglSwapBuffers(dpy, surf) == EGL_TRUE;
    wl_display_roundtrip(display);
    CHECK(ok && srv.commits == 6, "6 swaps -> %d commits", srv.commits);
    CHECK(srv.buffers_created >= 2 && srv.buffers_created <= 3 && srv.buffers_unknown == 0 &&
              srv.buffers_known_to_kwin == srv.buffers_created,
          "%d zero-copy buffers, all known to KWin (%d unknown)", srv.buffers_created, srv.buffers_unknown);
    CHECK(srv.buffers_prime == srv.buffers_created, "...and each imports on the render node by PRIME (%d of %d)",
          srv.buffers_prime, srv.buffers_created);
    CHECK(srv.last_width == 64 && srv.last_height == 32 && srv.last_stride == 256 &&
              srv.last_format == DRM_FORMAT_ABGR8888 && layouts_right(),
          "dmabuf %dx%d stride %d, ABGR8888, %s", srv.last_width, srv.last_height, srv.last_stride, layout_name());
    CHECK(srv.releases == 5 && srv.frames_done >= 5, "buffers released (%d) and frames paced (%d callbacks)",
          srv.releases, srv.frames_done);

    wl_egl_window_resize(window, 80, 40, 0, 0);
    eglMakeCurrent(dpy, surf, surf, ctx); /* where apps start drawing the next frame */
    eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
    eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
    CHECK(w == 80 && h == 40, "resized wl_egl_window: surface now %dx%d", w, h);
    CHECK(eglSwapBuffers(dpy, surf), "swap after resize");
    wl_display_roundtrip(display);
    CHECK(srv.last_width == 80 && srv.last_height == 40 && srv.buffers_unknown == 0,
          "new buffers at %dx%d reach KWin", srv.last_width, srv.last_height);
    struct { int robust_attrib_seen, client_version; char shader[512]; int tex_uploads, create_image_target,
             query_counter_calls, swaps, swap_interval_calls, last_swap_interval, readers, geometry_calls;
             void *current_draw; int native_images, images_destroyed, copies, finishes; unsigned copy_source;
             unsigned swizzle_a_one; int fence_waits, fence_waits_flushed; unsigned vao_bound;
             int gpu_ms, fence_files; } *fake =
        getenv("CHAMELEON_ANDROID_MEDIANDK") /* the fake driver, loaded by the vendor */
            ? dlsym(dlopen(getenv("CHAMELEON_ANDROID_MEDIANDK"), RTLD_NOW | RTLD_NOLOAD), "fake_state")
            : NULL;
    CHECK(fake && fake->readers == 1 && fake->geometry_calls == 1,
          "the window was resized in place: %d reader, %d resize", fake ? fake->readers : -1,
          fake ? fake->geometry_calls : -1);

    CHECK(fake && fake->fence_waits == 0, "the EGL window's own buffers wait in the vendor, not at attach (%d waits)",
          fake ? fake->fence_waits : -1);

    /* The frames' fences (core/dmabuf.c). The compositor here asks, as
     * KWin does, whether a buffer is finished when it gets it. */
    printf("frames the GPU is still drawing\n");
    if (fake) {
        const char *keep = getenv("FENCE_TEST_FORCE_WAIT"); /* the run with CHAMELEON_SYNC_WAIT=1 */
        for (int i = 0; i < 6; i++) /* every buffer of this size has been asked about once */
            eglSwapBuffers(dpy, surf);
        wl_display_roundtrip(display);
        fake->gpu_ms = 60;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        ok = eglSwapBuffers(dpy, surf) == EGL_TRUE;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
        wl_display_roundtrip(display);
        struct pollfd later = {.fd = srv.last_fd, .events = POLLIN};
        if (keep) {
            CHECK(ok && ms >= 55 && srv.last_ready == 1,
                  "CHAMELEON_SYNC_WAIT=1: the swap waits for the GPU itself (%ld ms), the buffer arrives finished", ms);
        } else {
            CHECK(ok && ms < 40, "the swap returns without waiting for the GPU (%ld ms of 60)", ms);
            CHECK(srv.last_ready == 0, "the compositor is told the buffer isn't finished yet");
            CHECK(poll(&later, 1, 500) == 1, "...and when it is");
        }
        fake->gpu_ms = 0;
        usleep(80000);
    }

    /* A client rendering into gbm buffers and handing them over itself, as
     * Xwayland's glamor does: attaching such a buffer waits for the GPU work
     * of the thread's current context (core/wlsync.c). Its requests also
     * check that arguments of every kind pass through unchanged. */
    CHECK(layouts_right(), "all %d buffers of the EGL window: %s", srv.buffers_created, layout_name());
    printf("a client handing over its own dmabufs (Xwayland's glamor)\n");
    struct cham_bo *(*bo_create)(uint32_t, uint32_t, uint32_t, uint32_t);
    uint32_t (*bo_handle_open)(struct cham_bo *, int);
    int (*bo_export_fd)(struct cham_bo *);
    *(void **)&bo_create = dlsym(RTLD_DEFAULT, "cham_bo_create");
    *(void **)&bo_handle_open = dlsym(RTLD_DEFAULT, "cham_bo_handle_open");
    *(void **)&bo_export_fd = dlsym(RTLD_DEFAULT, "cham_bo_export_fd");
    /* as gbm on the render node makes one */
    struct cham_bo *bo = bo_create ? bo_create(48, 16, DRM_FORMAT_XRGB8888, 0) : NULL;
    uint32_t handle = bo ? bo_handle_open(bo, g_render) : 0;
    int dmabuf = handle ? bo_export_fd(bo) : -1;
    CHECK(g_dmabuf && dmabuf >= 0, "a session buffer to hand over (%d)", dmabuf);
    struct wl_proxy *params =
        wl_proxy_marshal_flags(g_dmabuf, 1 /* create_params */, &k_params_iface, 3, 0, NULL);
    wl_proxy_marshal_flags(params, 1 /* add */, NULL, 3, 0, dmabuf, 0u, 0u, 192u, 0x00ffffffu, 0xffffffffu);
    struct wl_proxy *buffer = wl_proxy_marshal_flags(params, 3 /* create_immed */, &wl_buffer_interface, 3, 0, NULL,
                                                     48, 16, (uint32_t)DRM_FORMAT_XRGB8888, 0u);
    wl_proxy_marshal_flags(params, 0 /* destroy */, NULL, 3, WL_MARSHAL_FLAG_DESTROY);
    close(dmabuf);
    wl_display_roundtrip(display);
    CHECK(buffer && srv.buffers_unknown == 0 && srv.last_width == 48 && srv.last_height == 16 &&
              srv.last_stride == 192 && srv.last_format == DRM_FORMAT_XRGB8888 &&
              srv.last_modifier == DRM_FORMAT_MOD_INVALID,
          "its wl_buffer reaches KWin as sent: %dx%d stride %d format %08x modifier %016llx", srv.last_width,
          srv.last_height, srv.last_stride, srv.last_format, (unsigned long long)srv.last_modifier);
    struct wl_surface *xsurface = wl_compositor_create_surface(g_compositor);
    int commits = srv.commits, files = fake ? fake->fence_files : 0;
    struct timespec g0, g1;
    wl_surface_attach(xsurface, (struct wl_buffer *)buffer, 0, 0);
    wl_surface_commit(xsurface);
    wl_display_roundtrip(display);
    CHECK(fake && fake->fence_files == files + 1 && fake->fence_waits == 0 && srv.commits == commits + 1 &&
              srv.last_ready == 1,
          "attaching it made one fence of the GPU work for it and waited (nobody asked about the buffer yet): %d",
          fake ? fake->fence_files - files : -1);
    if (fake)
        fake->gpu_ms = 60;
    clock_gettime(CLOCK_MONOTONIC, &g0);
    wl_surface_attach(xsurface, (struct wl_buffer *)buffer, 0, 0);
    clock_gettime(CLOCK_MONOTONIC, &g1);
    wl_surface_commit(xsurface);
    wl_display_roundtrip(display);
    long gms = (g1.tv_sec - g0.tv_sec) * 1000 + (g1.tv_nsec - g0.tv_nsec) / 1000000;
    if (getenv("FENCE_TEST_FORCE_WAIT"))
        CHECK(gms >= 55 && srv.last_ready == 1, "CHAMELEON_SYNC_WAIT=1: the next attach waits too (%ld ms)", gms);
    else
        CHECK(gms < 40 && srv.last_ready == 0, "the compositor asks: the next attach leaves the wait to it (%ld ms)", gms);
    if (fake)
        fake->gpu_ms = 0;
    usleep(80000);
    files = fake ? fake->fence_files : 0;
    wl_surface_attach(xsurface, NULL, 0, 0);
    wl_surface_commit(xsurface);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    wl_surface_attach(xsurface, (struct wl_buffer *)buffer, 0, 0);
    wl_surface_commit(xsurface);
    wl_display_roundtrip(display);
    CHECK(fake && fake->fence_files == files, "nothing for a NULL buffer, nor without a current context");
    eglMakeCurrent(dpy, surf, surf, ctx);
    wl_buffer_destroy((struct wl_buffer *)buffer);
    wl_surface_destroy(xsurface);
    wl_display_roundtrip(display);

    CHECK(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT), "release the surface");
    CHECK(eglDestroySurface(dpy, surf), "eglDestroySurface");
    wl_egl_window_destroy(window);
    wl_surface_destroy(surface);
    wl_display_roundtrip(display);
    wl_display_disconnect(display);

    srv.stop = 1;
    pthread_join(thread, NULL);
    wl_display_destroy(server);
    printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures != 0;
}
