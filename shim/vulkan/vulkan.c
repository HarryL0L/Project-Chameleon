/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * libvulkan_chameleon.so: the card's Vulkan driver, for the Vulkan loader (an
 * "ICD", named to the loader by the launcher), on Android's own Vulkan
 * driver - as libEGL_chameleon.so is the card's EGL on Android's EGL.
 *
 * The loader writes its dispatch pointer into the first word of every
 * instance, physical device, device, queue and command buffer a driver hands
 * out, and Android's libvulkan.so keeps its own there. So programs get
 * wrappers of those five kinds of object, and every function unwraps: the
 * forwarders gen_vk.py generates (vk_forward.h) for a first argument, the
 * functions here wherever else one travels. gen_vk.py finds those and fails
 * if one isn't written.
 *
 * Offered are the driver's extensions that vk_forward.h knows, minus what
 * gen_vk.py leaves out, and Vulkan up to the header's version. Windows are
 * wsi.c's. VK_EXT_physical_device_drm names the card's nodes, which is how
 * a compositor matches this driver to the card it shows on.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define CHAM_VK_FORWARDERS /* vk_forward.h's forwarders and name table are here */
#include "vulkan.h"

#include "../../common/chameleon_drm.h"
#include "../core/cham_shim.h"

#define COUNT(a) (sizeof(a) / sizeof(*(a)))
#define ICD_EXPORT __attribute__((visibility("default"))) VKAPI_ATTR
#define ICD_LOADER_MAGIC 0x01CDC0DE /* the loader's vk_icd.h: a new object's first word */

/* ---- Android's driver ---- */

static PFN_vkGetInstanceProcAddr g_android;

/* The directory libadrenotools is told its hook libraries are in: one of the
 * session's with links to the two it loads by name, which Termux's package
 * has in $PREFIX/lib. Not that directory itself: the library has Android's
 * own libraries looked up in the one it is given too, and Termux's holds
 * files named as some of those (libbinder_ndk.so, libandroid.so). 0, or -1
 * and errno. */
static int hook_dir(char *dir, size_t size, const char *prefix)
{
    static const char *const names[] = {"libhook_impl.so", "libmain_hook.so"};
    const char *run = getenv("XDG_RUNTIME_DIR");
    int set = run && *run;
    if ((size_t)snprintf(dir, size, "%s/chameleon-vulkan-hooks", set ? run : "$XDG_RUNTIME_DIR") >= size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (!set) {
        errno = ENOENT;
        return -1;
    }
    if (mkdir(dir, 0700) != 0 && errno != EEXIST)
        return -1;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char from[PATH_MAX], to[PATH_MAX];
        if ((size_t)snprintf(from, sizeof from, "%s/lib/%s", prefix, names[i]) >= sizeof from ||
            (size_t)snprintf(to, sizeof to, "%s/%s", dir, names[i]) >= sizeof to) {
            errno = ENAMETOOLONG;
            return -1;
        }
        if (symlink(from, to) != 0 && errno != EEXIST)
            return -1;
    }
    return 0;
}

/* What Android's libraries, libadrenotools and a Mesa driver below say while
 * another driver is tried goes to Android's log, where nobody looks: the
 * lines of this thread that tell of trouble, and each step of the hook
 * library that loads the driver, are kept, for the program's terminal if the
 * driver turns out not to work. The rest of liblog's part is
 * as it was: every line still goes to Android's log. */
struct log_line { /* struct __android_log_message of <android/log.h> */
    size_t size;
    int32_t buffer, priority;
    const char *tag, *file;
    uint32_t line;
    const char *message;
};
typedef void log_fn(const struct log_line *line);
enum { LOG_PRIORITY_WARN = 5 }; /* ANDROID_LOG_WARN */

static struct {
    log_fn *android; /* where lines go otherwise */
    pthread_t thread;
    unsigned count, hook; /* lines, those of the hook library */
    char lines[16][400];
} g_heard;

static void hear(const struct log_line *line)
{
    const char *tag = line->tag ? line->tag : "", *text = line->message ? line->message : "";
    int hook = strcmp(tag, "hook_impl") == 0;
    if ((hook || line->priority >= LOG_PRIORITY_WARN) && pthread_equal(pthread_self(), g_heard.thread) &&
        g_heard.count < COUNT(g_heard.lines)) {
        g_heard.hook += hook;
        snprintf(g_heard.lines[g_heard.count++], sizeof *g_heard.lines, "%s: %.*s", tag,
                 (int)strcspn(text, "\n"), text);
    }
    g_heard.android(line);
}

/* How many GPUs a Vulkan library lists, the first's properties in *first;
 * -1 if it makes no instance. */
static int count_gpus(void *vulkan, VkPhysicalDeviceProperties *first)
{
    PFN_vkGetInstanceProcAddr get;
    *(void **)&get = dlsym(vulkan, "vkGetInstanceProcAddr");
    PFN_vkCreateInstance create = get ? (PFN_vkCreateInstance)get(VK_NULL_HANDLE, "vkCreateInstance") : NULL;
    VkInstance instance;
    if (!create || create(&(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}, NULL,
                          &instance) != VK_SUCCESS)
        return -1;
    PFN_vkEnumeratePhysicalDevices enumerate =
        (PFN_vkEnumeratePhysicalDevices)get(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties properties =
        (PFN_vkGetPhysicalDeviceProperties)get(instance, "vkGetPhysicalDeviceProperties");
    PFN_vkDestroyInstance destroy = (PFN_vkDestroyInstance)get(instance, "vkDestroyInstance");
    uint32_t count = 0, one = 1;
    VkPhysicalDevice gpu;
    if (enumerate(instance, &count, NULL) != VK_SUCCESS)
        count = 0;
    if (count) {
        VkResult result = enumerate(instance, &one, &gpu);
        if ((result == VK_SUCCESS || result == VK_INCOMPLETE) && one)
            properties(gpu, first);
        else
            count = 0;
    }
    destroy(instance, NULL);
    return (int)count;
}

/* Whether this process has the file mapped, by its inode and name: the
 * directory can have another name in the kernel's list. */
static int mapped(const struct stat *file, const char *name)
{
    FILE *maps = fopen("/proc/self/maps", "re");
    if (!maps)
        return 0;
    char line[PATH_MAX + 128];
    int found = 0;
    while (!found && fgets(line, sizeof line, maps)) {
        unsigned long long inode;
        int path = 0;
        line[strcspn(line, "\n")] = 0;
        if (sscanf(line, "%*s %*s %*s %*s %llu %n", &inode, &path) < 1 || !path)
            continue;
        const char *slash = strrchr(line + path, '/');
        found = slash && inode == file->st_ino && strcmp(slash + 1, name) == 0;
    }
    fclose(maps);
    return found;
}

/* Whether Android's Vulkan, given the driver, works with it. The driver is
 * opened only with the first instance, and a failure shows as no GPU and
 * nothing else, so one is made here. If there is no GPU: 0, once it is told
 * how far the driver came and what was said meanwhile. */
static int driver_works(void *vulkan, const char *dir, const char *name, const struct stat *file)
{
    void *log = dlopen("liblog.so", RTLD_NOW | RTLD_LOCAL);
    void (*set_logger)(log_fn *) = NULL; /* Android 11 */
    if (log) {
        *(void **)&set_logger = dlsym(log, "__android_log_set_logger");
        *(void **)&g_heard.android = dlsym(log, "__android_log_logd_logger");
    }
    if (set_logger && g_heard.android) {
        g_heard.thread = pthread_self();
        set_logger(hear);
    }
    VkPhysicalDeviceProperties gpu;
    /* The hook library says nothing if it can't load itself next to the
     * driver, and Android's Vulkan nothing if it gets no driver: the linker's
     * last complaint is all there is then. */
    dlerror();
    int gpus = count_gpus(vulkan, &gpu);
    const char *complaint = dlerror();
    char linker[600];
    snprintf(linker, sizeof linker, "%s", complaint ? complaint : "");
    int loaded = mapped(file, name);
    if (set_logger && g_heard.android)
        set_logger(g_heard.android);

    if (gpus > 0 && loaded) {
        cham_info("vulkan: the driver %s%s is loaded and drives %s", dir, name, gpu.deviceName);
        return 1;
    }
    if (gpus > 0)
        cham_log("vulkan: the driver %s%s was not loaded; Android's Vulkan took the phone's own (%s)", dir, name,
                 gpu.deviceName);
    else if (loaded)
        cham_log("vulkan: the driver %s%s was loaded but finds no GPU it can drive; using the phone's own driver",
                 dir, name);
    else
        cham_log("vulkan: the driver %s%s was not loaded, and Android's Vulkan has no GPU then; "
                 "using the phone's own driver", dir, name);
    for (unsigned i = 0; i < g_heard.count; i++)
        cham_log("vulkan:   Android's log: %s", g_heard.lines[i]);
    if (set_logger && g_heard.android && !g_heard.hook)
        cham_log("vulkan:   nothing was heard of libadrenotools' hook library: it may not have been asked for a driver");
    if (*linker)
        cham_log("vulkan:   the linker's last complaint: %s", linker);
    return gpus > 0;
}

/* CHAMELEON_VULKAN_DRIVER=/a/driver.so: Android's Vulkan with that driver in
 * place of the phone's own - a build for Android of Mesa's turnip or panvk,
 * say. Android's libvulkan.so takes its driver from the system and has no
 * setting for another, so this is libadrenotools' work
 * (https://github.com/bylaws/libadrenotools; Termux's package of that name,
 * loaded for this alone): it opens a copy of Android's libvulkan.so of its
 * own and answers that copy's request for the driver with the named file.
 * NULL, with the reason logged, if that can't be done or the driver finds no
 * GPU; the phone's driver serves then. */
static void *load_with_driver(const char *driver)
{
    /* adrenotools_open_libvulkan() of the library's adrenotools/driver.h */
    typedef void *open_fn(int mode, int features, const char *tmp_dir, const char *hook_dir,
                          const char *driver_dir, const char *driver_name, const char *redirect_dir,
                          void **mapping);
    enum { DRIVER_CUSTOM = 1 << 0 }; /* its ADRENOTOOLS_DRIVER_CUSTOM */

    /* The driver's directory, ending in '/', and its name there. */
    char dir[PATH_MAX], name[NAME_MAX + 1];
    struct stat st;
    const char *why = !realpath(driver, dir) || stat(dir, &st) != 0 ? strerror(errno)
                      : S_ISREG(st.st_mode) ? NULL : "not a file";
    if (why) {
        cham_log("vulkan: CHAMELEON_VULKAN_DRIVER=%s: %s; using the phone's own driver", driver, why);
        return NULL;
    }
    char *slash = strrchr(dir, '/');
    snprintf(name, sizeof name, "%s", slash + 1);
    slash[1] = 0;

    const char *prefix = getenv("PREFIX");
    if (!prefix || !*prefix)
        prefix = "/data/data/com.termux/files/usr";
    char lib[PATH_MAX], hooks[PATH_MAX];
    snprintf(lib, sizeof lib, "%s/lib/libadrenotools.so", prefix);

    /* Among Android's libraries, where the library makes a namespace of its
     * own from the one it is in, for the driver and Android's Vulkan. */
    void *tools = cham_android_dlopen(lib);
    open_fn *open_libvulkan = tools ? (open_fn *)dlsym(tools, "adrenotools_open_libvulkan") : NULL;
    if (!open_libvulkan) {
        cham_log("vulkan: CHAMELEON_VULKAN_DRIVER needs libadrenotools (%s); using the phone's own driver",
                 dlerror());
        return NULL;
    }
    if (hook_dir(hooks, sizeof hooks, prefix) != 0) {
        cham_log("vulkan: CHAMELEON_VULKAN_DRIVER: cannot make %s: %s; using the phone's own driver", hooks,
                 strerror(errno));
        return NULL;
    }
    dlerror(); /* the library names no reason; the linker's last complaint, if any, is told below */
    void *vulkan = open_libvulkan(RTLD_NOW | RTLD_LOCAL, DRIVER_CUSTOM, NULL, hooks, dir, name, NULL, NULL);
    if (!vulkan) {
        const char *linker = dlerror();
        cham_log("vulkan: libadrenotools cannot open Android's Vulkan with %s%s (%s); using the phone's own driver",
                 dir, name, linker ? linker : "it gives no reason");
        return NULL;
    }
    return driver_works(vulkan, dir, name, &st) ? vulkan : NULL;
}

static void load(void)
{
    void *lib = NULL;
    const char *driver = getenv("CHAMELEON_VULKAN_DRIVER");
    if (driver && *driver)
        lib = load_with_driver(driver);
    int with_driver = lib != NULL;
    if (!lib) {
        /* CHAMELEON_ANDROID_VULKAN: a stand-in library for the host tests */
        const char *path = getenv("CHAMELEON_ANDROID_VULKAN");
        if (!path)
            path = sizeof(void *) == 8 ? "/system/lib64/libvulkan.so" : "/system/lib/libvulkan.so";
        lib = cham_android_dlopen(path);
    }
    if (!lib) {
        cham_log("vulkan: cannot load Android's libvulkan: %s", dlerror());
        return;
    }
    /* A driver was named and doesn't serve: which GPU it would have to know.
     * The number is what turnip goes by. */
    VkPhysicalDeviceProperties gpu;
    if (driver && *driver && !with_driver && count_gpus(lib, &gpu) > 0)
        cham_log("vulkan: the phone's own driver names the GPU %s, number 0x%x", gpu.deviceName, gpu.deviceID);
    *(void **)&g_android = dlsym(lib, "vkGetInstanceProcAddr");
}

/* One of Android's functions that need no instance, or NULL. */
static PFN_vkVoidFunction android(const char *name)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, load);
    return g_android ? g_android(VK_NULL_HANDLE, name) : NULL;
}

/* ---- names ---- */

static int by_name(const void *name, const void *entry)
{
    return strcmp(name, ((const struct entry *)entry)->name);
}

static const struct entry *find(const char *name)
{
    return bsearch(name, entries, COUNT(entries), sizeof *entries, by_name);
}

static int by_string(const void *name, const void *string)
{
    return strcmp(name, *(const char *const *)string);
}

static int known_extension(const char *name)
{
    return bsearch(name, known_extensions, COUNT(known_extensions), sizeof *known_extensions, by_string) != NULL;
}

/* A driver's version, no newer than the functions here. */
static uint32_t known_version(uint32_t version)
{
    if (version >> 12 > CHAM_VK_VERSION >> 12)
        return CHAM_VK_VERSION | VK_API_VERSION_PATCH(version);
    return version;
}

/* The loader leaves its own structures at the start of a create call's
 * chain, made for its layers; Android's loader uses the same kind for its
 * own layers, and must not take these for them. */
static const void *without_loader_info(const void *chain, VkStructureType type)
{
    const VkBaseInStructure *s = chain;
    while (s && s->sType == type)
        s = s->pNext;
    return s;
}

/* ---- the card's nodes ---- */

static VkBool32 card_node(const char *path, int64_t *node_major, int64_t *node_minor)
{
    struct stat st;
    int there = stat(path, &st) == 0 && S_ISCHR(st.st_mode);
    *node_major = there ? major(st.st_rdev) : 0;
    *node_minor = there ? minor(st.st_rdev) : 0;
    return there;
}

static int card_present(void)
{
    int64_t node_major, node_minor;
    return card_node(CHAM_RENDER_PATH, &node_major, &node_minor);
}

/* ---- extension lists ---- */

#define EXTRA_EXTENSIONS 7 /* the room each list has for this driver's own */

static int listed(const VkExtensionProperties *all, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (strcmp(all[i].extensionName, name) == 0)
            return 1;
    return 0;
}

/* Gives the caller, the way vkEnumerate*ExtensionProperties does, the n
 * extensions of `all` that are known here, plus this driver's `extra`
 * (ended by a NULL name; `all` has room for them). Frees `all`. */
static VkResult give_extensions(VkExtensionProperties *all, uint32_t n, const VkExtensionProperties *extra,
                                uint32_t *count, VkExtensionProperties *out)
{
    uint32_t kept = 0;
    for (uint32_t i = 0; i < n; i++)
        if (known_extension(all[i].extensionName))
            all[kept++] = all[i];
    for (; extra->extensionName[0]; extra++)
        all[kept++] = *extra;
    VkResult result = VK_SUCCESS;
    if (out) {
        if (*count < kept) {
            kept = *count;
            result = VK_INCOMPLETE;
        }
        memcpy(out, all, kept * sizeof *all);
    }
    *count = kept;
    free(all);
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkEnumerateInstanceExtensionProperties(const char *pLayerName,
                                                                          uint32_t *pPropertyCount,
                                                                          VkExtensionProperties *pProperties)
{
    PFN_vkEnumerateInstanceExtensionProperties real =
        (PFN_vkEnumerateInstanceExtensionProperties)android("vkEnumerateInstanceExtensionProperties");
    if (pLayerName || !real)
        return VK_ERROR_LAYER_NOT_PRESENT;
    uint32_t n = 0;
    VkResult result = real(NULL, &n, NULL);
    if (result != VK_SUCCESS)
        return result;
    VkExtensionProperties *all = malloc((n + EXTRA_EXTENSIONS) * sizeof *all);
    if (!all)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    result = real(NULL, &n, all);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        free(all);
        return result;
    }
    /* Windows: Wayland and X11 surfaces here, on Android's own kind of
     * surface. */
    VkExtensionProperties extra[EXTRA_EXTENSIONS + 1] = {{{0}, 0}};
    int wayland = cham_wsi_available(), xcb = cham_wsi_xcb_available();
    if ((wayland || xcb) && listed(all, n, VK_KHR_SURFACE_EXTENSION_NAME) &&
        listed(all, n, "VK_KHR_android_surface")) {
        int k = 0;
        extra[k++] = (VkExtensionProperties){VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_SURFACE_SPEC_VERSION};
        if (wayland)
            extra[k++] =
                (VkExtensionProperties){VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME, VK_KHR_WAYLAND_SURFACE_SPEC_VERSION};
        if (xcb)
            extra[k++] = (VkExtensionProperties){VK_KHR_XCB_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_SPEC_VERSION};
        if (xcb && cham_wsi_xlib_available())
            extra[k++] =
                (VkExtensionProperties){VK_KHR_XLIB_SURFACE_EXTENSION_NAME, VK_KHR_XLIB_SURFACE_SPEC_VERSION};
    }
    return give_extensions(all, n, extra, pPropertyCount, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice,
                                                                        const char *pLayerName,
                                                                        uint32_t *pPropertyCount,
                                                                        VkExtensionProperties *pProperties)
{
    struct inst_obj *p = (struct inst_obj *)physicalDevice;
    PFN_vkEnumerateDeviceExtensionProperties real = INST_FN(p, vkEnumerateDeviceExtensionProperties);
    if (pLayerName)
        return VK_ERROR_LAYER_NOT_PRESENT;
    uint32_t n = 0;
    VkResult result = real(p->real, NULL, &n, NULL);
    if (result != VK_SUCCESS)
        return result;
    VkExtensionProperties *all = malloc((n + EXTRA_EXTENSIONS) * sizeof *all);
    if (!all)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    result = real(p->real, NULL, &n, all);
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        free(all);
        return result;
    }
    VkExtensionProperties extra[EXTRA_EXTENSIONS + 1] = {{{0}, 0}};
    uint32_t extras = 0;
    if (card_present())
        extra[extras++] = (VkExtensionProperties){VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
                                                  VK_EXT_PHYSICAL_DEVICE_DRM_SPEC_VERSION};
    if ((cham_wsi_available() || cham_wsi_xcb_available()) && listed(all, n, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
        extra[extras++] = (VkExtensionProperties){VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_SWAPCHAIN_SPEC_VERSION};
        if (cham_wsi_present_wait_offered()) {
            extra[extras++] =
                (VkExtensionProperties){VK_KHR_PRESENT_ID_EXTENSION_NAME, VK_KHR_PRESENT_ID_SPEC_VERSION};
            extra[extras++] =
                (VkExtensionProperties){VK_KHR_PRESENT_WAIT_EXTENSION_NAME, VK_KHR_PRESENT_WAIT_SPEC_VERSION};
        }
        if (cham_wsi_mutable_offered((struct physical *)p, all, n))
            extra[extras++] = (VkExtensionProperties){VK_KHR_SWAPCHAIN_MUTABLE_FORMAT_EXTENSION_NAME,
                                                      VK_KHR_SWAPCHAIN_MUTABLE_FORMAT_SPEC_VERSION};
    }
    if (cham_dmabuf_offered((struct physical *)p))
        extra[extras++] = (VkExtensionProperties){VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                                                  VK_EXT_EXTERNAL_MEMORY_DMA_BUF_SPEC_VERSION};
    if (cham_modifiers_offered((struct physical *)p))
        extra[extras++] = (VkExtensionProperties){VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
                                                  VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_SPEC_VERSION};
    return give_extensions(all, n, extra, pPropertyCount, pProperties);
}

/* Layers are the loader's. */
VKAPI_ATTR VkResult VKAPI_CALL cham_vkEnumerateInstanceLayerProperties(uint32_t *pPropertyCount,
                                                                      VkLayerProperties *pProperties)
{
    (void)pProperties;
    *pPropertyCount = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkEnumerateDeviceLayerProperties(VkPhysicalDevice physicalDevice,
                                                                    uint32_t *pPropertyCount,
                                                                    VkLayerProperties *pProperties)
{
    (void)physicalDevice;
    (void)pProperties;
    *pPropertyCount = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkEnumerateInstanceVersion(uint32_t *pApiVersion)
{
    PFN_vkEnumerateInstanceVersion real = (PFN_vkEnumerateInstanceVersion)android("vkEnumerateInstanceVersion");
    *pApiVersion = VK_API_VERSION_1_0;
    VkResult result = real ? real(pApiVersion) : VK_SUCCESS;
    *pApiVersion = known_version(*pApiVersion);
    return result;
}

/* ---- instances ---- */

VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateInstance(const VkInstanceCreateInfo *pCreateInfo,
                                                    const VkAllocationCallbacks *pAllocator,
                                                    VkInstance *pInstance)
{
    PFN_vkCreateInstance real = (PFN_vkCreateInstance)android("vkCreateInstance");
    if (!real)
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    struct instance *inst = calloc(1, sizeof *inst);
    if (!inst)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    VkInstanceCreateInfo info = *pCreateInfo;
    info.pNext = without_loader_info(info.pNext, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO);
    /* A Wayland or X11 surface here is Android's kind of surface below,
     * asked for once. */
    const char **names = malloc((info.enabledExtensionCount + 1) * sizeof *names);
    if (!names) {
        free(inst);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < info.enabledExtensionCount; i++) {
        const char *name = info.ppEnabledExtensionNames[i];
        if (strcmp(name, VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME) == 0 ||
            strcmp(name, VK_KHR_XCB_SURFACE_EXTENSION_NAME) == 0 ||
            strcmp(name, VK_KHR_XLIB_SURFACE_EXTENSION_NAME) == 0) {
            if (inst->windows)
                continue;
            name = "VK_KHR_android_surface";
            inst->windows = 1;
        }
        names[kept++] = name;
    }
    info.enabledExtensionCount = kept;
    info.ppEnabledExtensionNames = names;
    /* Android's own instance asks for Vulkan 1.1 at least. Android 17's
     * window code calls the driver's vkGetPhysicalDeviceImageFormatProperties2
     * without checking it, and a driver that keeps to the instance's version
     * (Mesa's) gives none on a 1.0 instance: a program asking for 1.0, such
     * as vkcube, would crash there. The program still uses only what it
     * asked for. */
    VkApplicationInfo app;
    uint32_t loader_version = VK_API_VERSION_1_0;
    PFN_vkEnumerateInstanceVersion version = (PFN_vkEnumerateInstanceVersion)android("vkEnumerateInstanceVersion");
    if (version && version(&loader_version) != VK_SUCCESS)
        loader_version = VK_API_VERSION_1_0;
    if (loader_version >= VK_API_VERSION_1_1 &&
        (!info.pApplicationInfo || info.pApplicationInfo->apiVersion < VK_API_VERSION_1_1)) {
        if (info.pApplicationInfo)
            app = *info.pApplicationInfo;
        else
            app = (VkApplicationInfo){.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_1;
        info.pApplicationInfo = &app;
    }
    VkInstance created;
    VkResult result = real(&info, pAllocator, &created);
    free(names);
    if (result != VK_SUCCESS) {
        free(inst);
        return result;
    }
    inst->o.loader = ICD_LOADER_MAGIC;
    inst->o.real = created;
    inst->o.t = &inst->table;
    for (size_t i = 0; i < COUNT(entries); i++)
        if (!entries[i].own && (entries[i].level == LEVEL_INSTANCE || entries[i].level == LEVEL_PHYSICAL))
            inst->table.fn[entries[i].slot] = g_android(created, entries[i].name);
    inst->device_proc = (PFN_vkGetDeviceProcAddr)g_android(created, "vkGetDeviceProcAddr");
    if (inst->windows)
        inst->android_surface = g_android(created, "vkCreateAndroidSurfaceKHR");
    pthread_mutex_init(&inst->lock, NULL);
    *pInstance = (VkInstance)inst;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL cham_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks *pAllocator)
{
    struct instance *inst = (struct instance *)instance;
    if (!inst)
        return;
    cham_wsi_instance_gone(inst);
    INST_FN(&inst->o, vkDestroyInstance)(inst->o.real, pAllocator);
    for (uint32_t i = 0; i < inst->physical_count; i++)
        free(inst->physical[i]);
    free(inst->physical);
    pthread_mutex_destroy(&inst->lock);
    free(inst);
}

/* What the loader asks a driver for a function with: an instance's, a
 * device's as the instance reaches it, or (no instance) one that needs none. */
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL cham_vkGetInstanceProcAddr(VkInstance instance, const char *pName)
{
    struct instance *inst = (struct instance *)instance;
    const struct entry *e = find(pName);
    if (!e)
        return NULL;
    if (e->level == LEVEL_GLOBAL || e->fn == (PFN_vkVoidFunction)cham_vkGetInstanceProcAddr)
        return android("vkCreateInstance") ? e->fn : NULL;
    if (!inst)
        return NULL;
    if (e->own)
        return e->level == LEVEL_DEVICE || inst->windows ? e->fn : NULL;
    if (e->level == LEVEL_DEVICE)
        return g_android(inst->o.real, pName) ? e->fn : NULL;
    return inst->table.fn[e->slot] ? e->fn : NULL;
}

ICD_EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName)
{
    return cham_vkGetInstanceProcAddr(instance, pName);
}

/* A physical device's function the loader doesn't know by name (a newer
 * extension's). */
ICD_EXPORT PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName)
{
    struct instance *inst = (struct instance *)instance;
    const struct entry *e = find(pName);
    if (!e || e->level != LEVEL_PHYSICAL)
        return NULL;
    return (e->own ? inst->windows : inst->table.fn[e->slot] != NULL) ? e->fn : NULL;
}

/* Version 5 of the loader's driver interface: these three entry points, the
 * loader's word in each object, and Vulkan versions above 1.0 handed through. */
ICD_EXPORT VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion)
{
    if (!android("vkCreateInstance")) {
        cham_log("vulkan: Android's Vulkan isn't usable here; leaving Vulkan to the other drivers");
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    }
    if (*pSupportedVersion > 5)
        *pSupportedVersion = 5;
    return VK_SUCCESS;
}

/* ---- physical devices ---- */

/* The wrapper of one of the driver's physical devices, made at first sight
 * and kept with the instance. Under inst->lock; NULL without memory. */
static struct physical *physical_for(struct instance *inst, VkPhysicalDevice real)
{
    for (uint32_t i = 0; i < inst->physical_count; i++)
        if (inst->physical[i]->o.real == real)
            return inst->physical[i];
    struct physical **list = realloc(inst->physical, (inst->physical_count + 1) * sizeof *list);
    if (!list)
        return NULL;
    inst->physical = list;
    struct physical *p = calloc(1, sizeof *p);
    if (!p)
        return NULL;
    p->o.loader = ICD_LOADER_MAGIC;
    p->o.real = real;
    p->o.t = &inst->table;
    p->instance = inst;
    list[inst->physical_count++] = p;
    return p;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkEnumeratePhysicalDevices(VkInstance instance,
                                                              uint32_t *pPhysicalDeviceCount,
                                                              VkPhysicalDevice *pPhysicalDevices)
{
    struct instance *inst = (struct instance *)instance;
    VkResult result =
        INST_FN(&inst->o, vkEnumeratePhysicalDevices)(inst->o.real, pPhysicalDeviceCount, pPhysicalDevices);
    if (!pPhysicalDevices || (result != VK_SUCCESS && result != VK_INCOMPLETE))
        return result;
    pthread_mutex_lock(&inst->lock);
    for (uint32_t i = 0; i < *pPhysicalDeviceCount; i++) {
        struct physical *p = physical_for(inst, pPhysicalDevices[i]);
        if (!p) {
            memset(pPhysicalDevices, 0, *pPhysicalDeviceCount * sizeof *pPhysicalDevices);
            *pPhysicalDeviceCount = 0;
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
            break;
        }
        pPhysicalDevices[i] = (VkPhysicalDevice)p;
    }
    pthread_mutex_unlock(&inst->lock);
    return result;
}

static VkResult physical_groups(struct instance *inst, PFN_vkEnumeratePhysicalDeviceGroups real, uint32_t *count,
                                VkPhysicalDeviceGroupProperties *groups)
{
    VkResult result = real(inst->o.real, count, groups);
    if (!groups || (result != VK_SUCCESS && result != VK_INCOMPLETE))
        return result;
    pthread_mutex_lock(&inst->lock);
    for (uint32_t i = 0; i < *count; i++) {
        for (uint32_t j = 0; j < groups[i].physicalDeviceCount; j++) {
            struct physical *p = physical_for(inst, groups[i].physicalDevices[j]);
            if (!p) {
                for (uint32_t k = 0; k < *count; k++)
                    groups[k].physicalDeviceCount = 0;
                *count = 0;
                pthread_mutex_unlock(&inst->lock);
                return VK_ERROR_OUT_OF_HOST_MEMORY;
            }
            groups[i].physicalDevices[j] = (VkPhysicalDevice)p;
        }
    }
    pthread_mutex_unlock(&inst->lock);
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkEnumeratePhysicalDeviceGroups(
    VkInstance instance, uint32_t *pPhysicalDeviceGroupCount, VkPhysicalDeviceGroupProperties *pPhysicalDeviceGroupProperties)
{
    struct instance *inst = (struct instance *)instance;
    return physical_groups(inst, INST_FN(&inst->o, vkEnumeratePhysicalDeviceGroups), pPhysicalDeviceGroupCount,
                           pPhysicalDeviceGroupProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkEnumeratePhysicalDeviceGroupsKHR(
    VkInstance instance, uint32_t *pPhysicalDeviceGroupCount, VkPhysicalDeviceGroupProperties *pPhysicalDeviceGroupProperties)
{
    struct instance *inst = (struct instance *)instance;
    return physical_groups(inst, INST_FN(&inst->o, vkEnumeratePhysicalDeviceGroupsKHR), pPhysicalDeviceGroupCount,
                           pPhysicalDeviceGroupProperties);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice,
                                                             VkPhysicalDeviceProperties *pProperties)
{
    struct inst_obj *p = (struct inst_obj *)physicalDevice;
    INST_FN(p, vkGetPhysicalDeviceProperties)(p->real, pProperties);
    pProperties->apiVersion = known_version(pProperties->apiVersion);
}

void cham_chain_take(void *first, const VkStructureType *types, int count, struct taken *out)
{
    out->n = 0;
    for (VkBaseOutStructure *b = first; b->pNext;) {
        int ours = 0;
        for (int i = 0; i < count; i++)
            ours |= b->pNext->sType == types[i];
        if (!ours || out->n == (int)COUNT(out->it)) {
            b = b->pNext;
            continue;
        }
        out->before[out->n] = b;
        out->it[out->n++] = b->pNext;
        b->pNext = b->pNext->pNext;
    }
}

void cham_chain_put_back(struct taken *taken)
{
    while (taken->n > 0) {
        taken->n--;
        taken->before[taken->n]->pNext = taken->it[taken->n];
    }
}

/* The features that are this driver's (wsi.c), not Android's driver's. */
static const VkStructureType k_own_features[] = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR,
                                                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};

/* Both structures: a type, a pNext and one VkBool32. */
static VkBool32 *own_feature(VkBaseOutStructure *s)
{
    return s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR
               ? &((VkPhysicalDevicePresentIdFeaturesKHR *)s)->presentId
               : &((VkPhysicalDevicePresentWaitFeaturesKHR *)s)->presentWait;
}

static void features2(struct inst_obj *p, PFN_vkGetPhysicalDeviceFeatures2 real, VkPhysicalDeviceFeatures2 *features)
{
    struct taken own;
    cham_chain_take(features, k_own_features, COUNT(k_own_features), &own);
    real(p->real, features);
    for (int i = 0; i < own.n; i++)
        *own_feature(own.it[i]) = cham_wsi_present_wait_offered() ? VK_TRUE : VK_FALSE;
    cham_chain_put_back(&own);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice physicalDevice,
                                                            VkPhysicalDeviceFeatures2 *pFeatures)
{
    struct inst_obj *p = (struct inst_obj *)physicalDevice;
    features2(p, INST_FN(p, vkGetPhysicalDeviceFeatures2), pFeatures);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPhysicalDeviceFeatures2KHR(VkPhysicalDevice physicalDevice,
                                                               VkPhysicalDeviceFeatures2 *pFeatures)
{
    struct inst_obj *p = (struct inst_obj *)physicalDevice;
    features2(p, INST_FN(p, vkGetPhysicalDeviceFeatures2KHR), pFeatures);
}

/* The card's nodes are answered here: Android's driver never sees the
 * question, which is taken out of the chain for its call. */
static void properties2(struct inst_obj *p, PFN_vkGetPhysicalDeviceProperties2 real,
                        VkPhysicalDeviceProperties2 *properties)
{
    VkBaseOutStructure *before = (VkBaseOutStructure *)properties;
    VkPhysicalDeviceDrmPropertiesEXT *drm = NULL;
    for (; before->pNext; before = before->pNext) {
        if (before->pNext->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT) {
            drm = (VkPhysicalDeviceDrmPropertiesEXT *)before->pNext;
            before->pNext = before->pNext->pNext;
            break;
        }
    }
    real(p->real, properties);
    properties->properties.apiVersion = known_version(properties->properties.apiVersion);
    if (drm) {
        before->pNext = (VkBaseOutStructure *)drm;
        drm->hasPrimary = card_node(CHAM_DRM_PATH, &drm->primaryMajor, &drm->primaryMinor);
        drm->hasRender = card_node(CHAM_RENDER_PATH, &drm->renderMajor, &drm->renderMinor);
    }
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPhysicalDeviceProperties2(VkPhysicalDevice physicalDevice,
                                                              VkPhysicalDeviceProperties2 *pProperties)
{
    struct inst_obj *p = (struct inst_obj *)physicalDevice;
    properties2(p, INST_FN(p, vkGetPhysicalDeviceProperties2), pProperties);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPhysicalDeviceProperties2KHR(VkPhysicalDevice physicalDevice,
                                                                 VkPhysicalDeviceProperties2 *pProperties)
{
    struct inst_obj *p = (struct inst_obj *)physicalDevice;
    properties2(p, INST_FN(p, vkGetPhysicalDeviceProperties2KHR), pProperties);
}

/* ---- devices ---- */

VKAPI_ATTR VkResult VKAPI_CALL cham_vkCreateDevice(VkPhysicalDevice physicalDevice,
                                                  const VkDeviceCreateInfo *pCreateInfo,
                                                  const VkAllocationCallbacks *pAllocator, VkDevice *pDevice)
{
    struct physical *p = (struct physical *)physicalDevice;
    VkDeviceCreateInfo info = *pCreateInfo;
    info.pNext = without_loader_info(info.pNext, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO);

    /* A device group names physical devices: the driver gets a copy of
     * that structure with its own, in the chain's same place. Only the
     * structure before it can point to the copy; when that one is the
     * program's, its pointer is put back after the call. */
    VkBaseOutStructure *before = (VkBaseOutStructure *)&info, *group_before = NULL;
    VkDeviceGroupDeviceCreateInfo group;
    VkPhysicalDevice group_devices[VK_MAX_DEVICE_GROUP_SIZE];
    for (; before->pNext; before = before->pNext) {
        if (before->pNext->sType != VK_STRUCTURE_TYPE_DEVICE_GROUP_DEVICE_CREATE_INFO)
            continue;
        group = *(const VkDeviceGroupDeviceCreateInfo *)before->pNext;
        if (group.physicalDeviceCount > VK_MAX_DEVICE_GROUP_SIZE)
            return VK_ERROR_INITIALIZATION_FAILED;
        for (uint32_t i = 0; i < group.physicalDeviceCount; i++)
            group_devices[i] = ((struct inst_obj *)group.pPhysicalDevices[i])->real;
        group.pPhysicalDevices = group_devices;
        group_before = before;
        break;
    }

    struct device *dev = calloc(1, sizeof *dev);
    /* The card's extension is this driver's, not Android's; and room for what
     * this driver's own swapchains need of Android's. */
    const char **names = malloc((info.enabledExtensionCount + 9) * sizeof *names);
    if (!dev || !names) {
        free(dev);
        free(names);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    uint32_t kept = 0;
    int swapchain = 0, dmabuf = 0;
    for (uint32_t i = 0; i < info.enabledExtensionCount; i++) {
        /* This driver's own, which Android's doesn't hear of. */
        static const char *const k_own[] = {
            VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME, VK_KHR_PRESENT_ID_EXTENSION_NAME,
            VK_KHR_PRESENT_WAIT_EXTENSION_NAME, VK_KHR_SWAPCHAIN_MUTABLE_FORMAT_EXTENSION_NAME};
        int own = 0;
        for (size_t k = 0; k < COUNT(k_own); k++)
            own |= strcmp(info.ppEnabledExtensionNames[i], k_own[k]) == 0;
        if (!own)
            names[kept++] = info.ppEnabledExtensionNames[i];
        dev->present_wait |= strcmp(info.ppEnabledExtensionNames[i], VK_KHR_PRESENT_WAIT_EXTENSION_NAME) == 0;
        swapchain |= strcmp(info.ppEnabledExtensionNames[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
        dmabuf |= strcmp(info.ppEnabledExtensionNames[i], VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME) == 0;
        dev->dmabuf.modifiers |=
            strcmp(info.ppEnabledExtensionNames[i], VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) == 0;
    }
    kept = cham_dmabuf_device_extensions(p, names, kept);
    VkExtensionProperties *have = NULL;
    uint32_t have_count = 0;
    if (swapchain && INST_FN(&p->o, vkEnumerateDeviceExtensionProperties)(p->o.real, NULL, &have_count, NULL) ==
                         VK_SUCCESS &&
        (have = malloc((have_count + 1) * sizeof *have)) &&
        INST_FN(&p->o, vkEnumerateDeviceExtensionProperties)(p->o.real, NULL, &have_count, have) == VK_SUCCESS)
        kept = cham_wsi_device_extensions(have, have_count, names, kept);
    free(have);
    info.enabledExtensionCount = kept;
    info.ppEnabledExtensionNames = names;

    VkBaseOutStructure *theirs = NULL;
    if (group_before) {
        theirs = group_before->pNext;
        group_before->pNext = (VkBaseOutStructure *)&group;
    }
    struct taken own;
    cham_chain_take(&info, k_own_features, COUNT(k_own_features), &own);
    VkResult result = VK_SUCCESS;
    for (int i = 0; i < own.n; i++)
        if (*own_feature(own.it[i]) && !cham_wsi_present_wait_offered())
            result = VK_ERROR_FEATURE_NOT_PRESENT;
    VkDevice created;
    if (result == VK_SUCCESS)
        result = INST_FN(&p->o, vkCreateDevice)(p->o.real, &info, pAllocator, &created);
    cham_chain_put_back(&own);
    if (group_before)
        group_before->pNext = theirs;
    if (result != VK_SUCCESS) {
        free(names);
        free(dev);
        return result;
    }
    dev->o.loader = ICD_LOADER_MAGIC;
    dev->o.real = created;
    dev->o.t = &dev->table;
    dev->physical = p;
    for (size_t i = 0; i < COUNT(entries); i++)
        if (!entries[i].own && entries[i].level == LEVEL_DEVICE)
            dev->table.fn[entries[i].slot] = p->instance->device_proc(created, entries[i].name);
    pthread_mutex_init(&dev->lock, NULL);
    for (uint32_t i = 0; i < info.enabledExtensionCount; i++) {
        if (strcmp(names[i], "VK_ANDROID_external_memory_android_hardware_buffer") == 0) {
            VkPhysicalDeviceProperties props;
            INST_FN(&p->o, vkGetPhysicalDeviceProperties)(p->o.real, &props);
            cham_wsi_device_made(dev, props.apiVersion);
        }
    }
    cham_dmabuf_device_made(dev, names, info.enabledExtensionCount, dmabuf);
    free(names);
    *pDevice = (VkDevice)dev;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL cham_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks *pAllocator)
{
    struct device *dev = (struct device *)device;
    if (!dev)
        return;
    cham_wsi_device_gone(dev);
    cham_dmabuf_device_gone(dev);
    DEV_FN(&dev->o, vkDestroyDevice)(dev->o.real, pAllocator);
    while (dev->queues) {
        struct queue *q = dev->queues;
        dev->queues = q->next;
        free(q);
    }
    while (dev->cmds) {
        struct cmd *c = dev->cmds;
        dev->cmds = c->next;
        free(c);
    }
    pthread_mutex_destroy(&dev->lock);
    free(dev);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL cham_vkGetDeviceProcAddr(VkDevice device, const char *pName)
{
    struct device *dev = (struct device *)device;
    const struct entry *e = find(pName);
    if (!e || e->level != LEVEL_DEVICE)
        return NULL;
    if (e->fn == (PFN_vkVoidFunction)cham_vkWaitForPresentKHR)
        return dev->present_wait ? e->fn : NULL;
    return (e->own ? dev->dmabuf.modifiers : dev->table.fn[e->slot] != NULL) ? e->fn : NULL;
}

/* ---- queues ---- */

/* A queue's one wrapper, made when it is first asked for. */
static VkQueue queue_for(struct device *dev, VkQueue real, uint32_t family)
{
    if (!real)
        return VK_NULL_HANDLE;
    pthread_mutex_lock(&dev->lock);
    struct queue *q = dev->queues;
    while (q && q->o.real != real)
        q = q->next;
    if (!q && (q = calloc(1, sizeof *q))) {
        q->o.loader = ICD_LOADER_MAGIC;
        q->o.real = real;
        q->o.t = &dev->table;
        q->device = dev;
        q->family = family;
        q->next = dev->queues;
        dev->queues = q;
    }
    pthread_mutex_unlock(&dev->lock);
    return (VkQueue)q;
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex,
                                                uint32_t queueIndex, VkQueue *pQueue)
{
    struct device *dev = (struct device *)device;
    VkQueue real = VK_NULL_HANDLE;
    DEV_FN(&dev->o, vkGetDeviceQueue)(dev->o.real, queueFamilyIndex, queueIndex, &real);
    *pQueue = queue_for(dev, real, queueFamilyIndex);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2 *pQueueInfo,
                                                 VkQueue *pQueue)
{
    struct device *dev = (struct device *)device;
    VkQueue real = VK_NULL_HANDLE;
    DEV_FN(&dev->o, vkGetDeviceQueue2)(dev->o.real, pQueueInfo, &real);
    *pQueue = queue_for(dev, real, pQueueInfo->queueFamilyIndex);
}

static VkCommandBuffer real_cmd(VkCommandBuffer cmd)
{
    return cmd ? ((struct dev_obj *)cmd)->real : VK_NULL_HANDLE;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkQueueSubmit(VkQueue queue, uint32_t submitCount,
                                                 const VkSubmitInfo *pSubmits, VkFence fence)
{
    struct dev_obj *q = (struct dev_obj *)queue;
    VkSubmitInfo few_submits[4], *submits = few_submits;
    VkCommandBuffer few_cmds[16], *cmds = few_cmds;
    void *block = NULL;
    size_t total = 0;
    for (uint32_t i = 0; i < submitCount; i++)
        total += pSubmits[i].commandBufferCount;
    if (submitCount > COUNT(few_submits) || total > COUNT(few_cmds)) {
        block = malloc(submitCount * sizeof *submits + total * sizeof *cmds);
        if (!block)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        submits = block;
        cmds = (VkCommandBuffer *)(submits + submitCount);
    }
    for (uint32_t i = 0; i < submitCount; i++) {
        submits[i] = pSubmits[i];
        submits[i].pCommandBuffers = cmds;
        for (uint32_t j = 0; j < pSubmits[i].commandBufferCount; j++)
            *cmds++ = real_cmd(pSubmits[i].pCommandBuffers[j]);
    }
    VkResult result = DEV_FN(q, vkQueueSubmit)(q->real, submitCount, submits, fence);
    free(block);
    return result;
}

static VkResult submit2(struct dev_obj *q, PFN_vkQueueSubmit2 real, uint32_t count, const VkSubmitInfo2 *theirs,
                        VkFence fence)
{
    VkSubmitInfo2 few_submits[4], *submits = few_submits;
    VkCommandBufferSubmitInfo few_cmds[16], *cmds = few_cmds;
    void *block = NULL;
    size_t total = 0;
    for (uint32_t i = 0; i < count; i++)
        total += theirs[i].commandBufferInfoCount;
    if (count > COUNT(few_submits) || total > COUNT(few_cmds)) {
        block = malloc(count * sizeof *submits + total * sizeof *cmds);
        if (!block)
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        submits = block;
        cmds = (VkCommandBufferSubmitInfo *)(submits + count);
    }
    for (uint32_t i = 0; i < count; i++) {
        submits[i] = theirs[i];
        submits[i].pCommandBufferInfos = cmds;
        for (uint32_t j = 0; j < theirs[i].commandBufferInfoCount; j++) {
            *cmds = theirs[i].pCommandBufferInfos[j];
            cmds->commandBuffer = real_cmd(cmds->commandBuffer);
            cmds++;
        }
    }
    VkResult result = real(q->real, count, submits, fence);
    free(block);
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkQueueSubmit2(VkQueue queue, uint32_t submitCount,
                                                  const VkSubmitInfo2 *pSubmits, VkFence fence)
{
    struct dev_obj *q = (struct dev_obj *)queue;
    return submit2(q, DEV_FN(q, vkQueueSubmit2), submitCount, pSubmits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkQueueSubmit2KHR(VkQueue queue, uint32_t submitCount,
                                                     const VkSubmitInfo2 *pSubmits, VkFence fence)
{
    struct dev_obj *q = (struct dev_obj *)queue;
    return submit2(q, DEV_FN(q, vkQueueSubmit2KHR), submitCount, pSubmits, fence);
}

/* ---- command buffers ---- */

static void cmd_drop(struct device *dev, struct cmd *c)
{
    if (c->prev)
        c->prev->next = c->next;
    else
        dev->cmds = c->next;
    if (c->next)
        c->next->prev = c->prev;
    free(c);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkAllocateCommandBuffers(VkDevice device,
                                                            const VkCommandBufferAllocateInfo *pAllocateInfo,
                                                            VkCommandBuffer *pCommandBuffers)
{
    struct device *dev = (struct device *)device;
    uint32_t n = pAllocateInfo->commandBufferCount;
    struct cmd *made = NULL; /* n wrappers, before anything can fail halfway */
    VkResult result = VK_SUCCESS;
    for (uint32_t i = 0; i < n && result == VK_SUCCESS; i++) {
        struct cmd *c = calloc(1, sizeof *c);
        if (c) {
            c->next = made;
            made = c;
        } else {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }
    if (result == VK_SUCCESS)
        result = DEV_FN(&dev->o, vkAllocateCommandBuffers)(dev->o.real, pAllocateInfo, pCommandBuffers);
    if (result != VK_SUCCESS) {
        while (made) {
            struct cmd *c = made;
            made = c->next;
            free(c);
        }
        memset(pCommandBuffers, 0, n * sizeof *pCommandBuffers);
        return result;
    }
    pthread_mutex_lock(&dev->lock);
    for (uint32_t i = 0; i < n; i++) {
        struct cmd *c = made;
        made = c->next;
        c->o.loader = ICD_LOADER_MAGIC;
        c->o.real = pCommandBuffers[i];
        c->o.t = &dev->table;
        c->device = dev;
        c->pool = pAllocateInfo->commandPool;
        c->prev = NULL;
        c->next = dev->cmds;
        if (dev->cmds)
            dev->cmds->prev = c;
        dev->cmds = c;
        pCommandBuffers[i] = (VkCommandBuffer)c;
    }
    pthread_mutex_unlock(&dev->lock);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL cham_vkFreeCommandBuffers(VkDevice device, VkCommandPool commandPool,
                                                    uint32_t commandBufferCount,
                                                    const VkCommandBuffer *pCommandBuffers)
{
    struct device *dev = (struct device *)device;
    VkCommandBuffer real[32];
    for (uint32_t done = 0; done < commandBufferCount;) {
        uint32_t n = commandBufferCount - done < COUNT(real) ? commandBufferCount - done : COUNT(real);
        for (uint32_t i = 0; i < n; i++)
            real[i] = real_cmd(pCommandBuffers[done + i]);
        DEV_FN(&dev->o, vkFreeCommandBuffers)(dev->o.real, commandPool, n, real);
        pthread_mutex_lock(&dev->lock);
        for (uint32_t i = 0; i < n; i++)
            if (pCommandBuffers[done + i])
                cmd_drop(dev, (struct cmd *)pCommandBuffers[done + i]);
        pthread_mutex_unlock(&dev->lock);
        done += n;
    }
}

/* A pool's command buffers are freed with it. */
VKAPI_ATTR void VKAPI_CALL cham_vkDestroyCommandPool(VkDevice device, VkCommandPool commandPool,
                                                    const VkAllocationCallbacks *pAllocator)
{
    struct device *dev = (struct device *)device;
    DEV_FN(&dev->o, vkDestroyCommandPool)(dev->o.real, commandPool, pAllocator);
    pthread_mutex_lock(&dev->lock);
    for (struct cmd *c = dev->cmds, *next; c; c = next) {
        next = c->next;
        if (c->pool == commandPool)
            cmd_drop(dev, c);
    }
    pthread_mutex_unlock(&dev->lock);
}

/* Executing a list in pieces is executing it. */
VKAPI_ATTR void VKAPI_CALL cham_vkCmdExecuteCommands(VkCommandBuffer commandBuffer,
                                                    uint32_t commandBufferCount,
                                                    const VkCommandBuffer *pCommandBuffers)
{
    struct dev_obj *c = (struct dev_obj *)commandBuffer;
    VkCommandBuffer real[32];
    for (uint32_t done = 0; done < commandBufferCount;) {
        uint32_t n = commandBufferCount - done < COUNT(real) ? commandBufferCount - done : COUNT(real);
        for (uint32_t i = 0; i < n; i++)
            real[i] = real_cmd(pCommandBuffers[done + i]);
        DEV_FN(c, vkCmdExecuteCommands)(c->real, n, real);
        done += n;
    }
}

VKAPI_ATTR void VKAPI_CALL cham_vkCmdPreprocessGeneratedCommandsEXT(
    VkCommandBuffer commandBuffer, const VkGeneratedCommandsInfoEXT *pGeneratedCommandsInfo,
    VkCommandBuffer stateCommandBuffer)
{
    struct dev_obj *c = (struct dev_obj *)commandBuffer;
    DEV_FN(c, vkCmdPreprocessGeneratedCommandsEXT)(c->real, pGeneratedCommandsInfo, real_cmd(stateCommandBuffer));
}

/* ---- objects named by type and number ---- */

static uint64_t real_object(VkObjectType type, uint64_t handle)
{
    if (!handle)
        return 0;
    switch (type) {
    case VK_OBJECT_TYPE_INSTANCE:
    case VK_OBJECT_TYPE_PHYSICAL_DEVICE:
        return (uintptr_t)((struct inst_obj *)(uintptr_t)handle)->real;
    case VK_OBJECT_TYPE_DEVICE:
    case VK_OBJECT_TYPE_QUEUE:
    case VK_OBJECT_TYPE_COMMAND_BUFFER:
        return (uintptr_t)((struct dev_obj *)(uintptr_t)handle)->real;
    default:
        return handle;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkSetPrivateData(VkDevice device, VkObjectType objectType,
                                                    uint64_t objectHandle, VkPrivateDataSlot privateDataSlot,
                                                    uint64_t data)
{
    struct dev_obj *d = (struct dev_obj *)device;
    return DEV_FN(d, vkSetPrivateData)(d->real, objectType, real_object(objectType, objectHandle), privateDataSlot,
                                       data);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPrivateData(VkDevice device, VkObjectType objectType,
                                                uint64_t objectHandle, VkPrivateDataSlot privateDataSlot,
                                                uint64_t *pData)
{
    struct dev_obj *d = (struct dev_obj *)device;
    DEV_FN(d, vkGetPrivateData)(d->real, objectType, real_object(objectType, objectHandle), privateDataSlot, pData);
}

VKAPI_ATTR VkResult VKAPI_CALL cham_vkSetPrivateDataEXT(VkDevice device, VkObjectType objectType,
                                                       uint64_t objectHandle,
                                                       VkPrivateDataSlot privateDataSlot, uint64_t data)
{
    struct dev_obj *d = (struct dev_obj *)device;
    return DEV_FN(d, vkSetPrivateDataEXT)(d->real, objectType, real_object(objectType, objectHandle),
                                          privateDataSlot, data);
}

VKAPI_ATTR void VKAPI_CALL cham_vkGetPrivateDataEXT(VkDevice device, VkObjectType objectType,
                                                   uint64_t objectHandle, VkPrivateDataSlot privateDataSlot,
                                                   uint64_t *pData)
{
    struct dev_obj *d = (struct dev_obj *)device;
    DEV_FN(d, vkGetPrivateDataEXT)(d->real, objectType, real_object(objectType, objectHandle), privateDataSlot,
                                   pData);
}
