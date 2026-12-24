/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A stand-in for libadrenotools.so on a desktop: the one function the card's
 * Vulkan driver calls for CHAMELEON_VULKAN_DRIVER. It writes down what it was
 * asked ($FAKE_ADRENOTOOLS_LOG) and, like the real one, wants the driver file
 * to be at the directory and name given, joined as they are; then it opens
 * the stand-in for Android's Vulkan ($CHAMELEON_ANDROID_VULKAN) where the
 * real one opens its own copy of libvulkan.so. $FAKE_ADRENOTOOLS_FAIL: it
 * fails as the real one does where the linker can't load a hook library.
 *
 * The driver file is loaded too, as Android's Vulkan does with it, unless
 * $FAKE_DRIVER is "missing" (the hook library fails: no driver at all) or
 * "own" (the hook falls back to the phone's own). With "missing", or
 * "refuses" (the driver doesn't know the GPU), the Vulkan handed back is the
 * one below, which lists no GPU. What the real ones say of it goes to
 * liblog.so (built from this file too, -DFAKE_LIBLOG).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define EXPORT __attribute__((visibility("default")))

struct message {
    size_t size;
    int32_t buffer, priority;
    const char *tag, *file;
    uint32_t line;
    const char *text;
};

#ifdef FAKE_LIBLOG
static void (*g_logger)(const struct message *);
EXPORT void __android_log_logd_logger(const struct message *m) { printf("logd %s: %s", m->tag, m->text); }
EXPORT void __android_log_set_logger(void (*logger)(const struct message *)) { g_logger = logger; }
EXPORT void fake_say(int priority, const char *tag, const char *text)
{
    struct message m = {sizeof m, 0, priority, tag, NULL, 0, text};
    (g_logger ? g_logger : __android_log_logd_logger)(&m);
}
#else
#include <vulkan/vulkan_core.h>

static void say(int priority, const char *tag, const char *text)
{
    void *log = dlopen("liblog.so", RTLD_NOW);
    void (*fake_say)(int, const char *, const char *) = NULL;
    if (log)
        *(void **)&fake_say = dlsym(log, "fake_say");
    if (fake_say)
        fake_say(priority, tag, text);
}

/* A Vulkan without a GPU. */
static VKAPI_ATTR VkResult VKAPI_CALL create(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *a,
                                             VkInstance *out)
{
    (void)info, (void)a;
    *out = (VkInstance)&create;
    if (strcmp(getenv("FAKE_DRIVER"), "missing") == 0) {
        say(4, "hook_impl", "hook_android_dlopen_ext: filename: vulkan.adreno.so\n");
        dlopen("/nowhere/libhook_impl.so", RTLD_NOW); /* fails, and the real one doesn't say so */
    } else {
        say(6, "TU", "tu_device.cc:1724: device (chip_id = 44050A99, gpu_id = 0) is unsupported\n");
    }
    return VK_SUCCESS;
}
static VKAPI_ATTR VkResult VKAPI_CALL enumerate(VkInstance i, uint32_t *count, VkPhysicalDevice *out)
{
    (void)i, (void)out;
    *count = 0;
    return VK_SUCCESS;
}
static VKAPI_ATTR void VKAPI_CALL destroy(VkInstance i, const VkAllocationCallbacks *a) { (void)i, (void)a; }

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance i, const char *name)
{
    (void)i;
    return strcmp(name, "vkCreateInstance") == 0             ? (PFN_vkVoidFunction)create
           : strcmp(name, "vkEnumeratePhysicalDevices") == 0 ? (PFN_vkVoidFunction)enumerate
           : strcmp(name, "vkDestroyInstance") == 0          ? (PFN_vkVoidFunction)destroy
                                                             : NULL;
}

#define S(s) ((s) ? (s) : "(none)")

EXPORT void *adrenotools_open_libvulkan(int mode, int features, const char *tmp_dir, const char *hook_dir,
                                 const char *driver_dir, const char *driver_name, const char *redirect_dir,
                                 void **mapping)
{
    const char *log = getenv("FAKE_ADRENOTOOLS_LOG");
    FILE *f = log ? fopen(log, "a") : NULL;
    if (f) {
        fprintf(f, "features %d tmp %s hooks %s dir %s name %s redirect %s mapping %s\n", features, S(tmp_dir),
                S(hook_dir), S(driver_dir), S(driver_name), S(redirect_dir), mapping ? "given" : "(none)");
        fclose(f);
    }
    if (getenv("FAKE_ADRENOTOOLS_FAIL"))
        return dlopen("/nowhere/libhook_impl.so", mode);
    if (!driver_dir || !driver_name)
        return NULL;
    char path[4096];
    struct stat st;
    snprintf(path, sizeof path, "%s%s", driver_dir, driver_name);
    if (stat(path, &st) != 0)
        return NULL;
    const char *driver = getenv("FAKE_DRIVER");
    int refuses = driver && strcmp(driver, "refuses") == 0;
    if ((!driver || refuses) && !dlopen(path, RTLD_NOW))
        return NULL;
    Dl_info self;
    if (refuses || (driver && strcmp(driver, "missing") == 0))
        return dladdr(create, &self) ? dlopen(self.dli_fname, mode) : NULL;
    const char *vulkan = getenv("CHAMELEON_ANDROID_VULKAN");
    return vulkan ? dlopen(vulkan, mode) : NULL;
}
#endif
