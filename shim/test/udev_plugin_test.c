/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * A program without libudev loads a plugin that needs it, as GStreamer does:
 * the plugin's calls work on the system's devices and on Chameleon's card,
 * also after the plugin was unloaded and loaded again.
 * Built twice: the plugin (-DPLUGIN, linked with libudev) and the program.
 * Run with LD_PRELOAD=libchameleon_udev.so and the plugin's path.
 */
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include "check.h"

#ifdef PLUGIN
#include <libudev.h>

int plugin_run(void);
int plugin_run(void)
{
    struct udev *udev = udev_new();
    struct udev_enumerate *e = udev_enumerate_new(udev);
    CHECK(e && udev_enumerate_add_match_subsystem(e, "mem") == 0 && udev_enumerate_scan_devices(e) == 0,
          "enumerate subsystem mem");
    int found = 0;
    struct udev_list_entry *entry;
    udev_list_entry_foreach(entry, e ? udev_enumerate_get_list_entry(e) : NULL)
        found |= strcmp(udev_list_entry_get_name(entry), "/sys/devices/virtual/mem/null") == 0;
    CHECK(found, "the system's /dev/null is listed");
    udev_enumerate_unref(e);

    struct udev_device *d = udev_device_new_from_subsystem_sysname(udev, "mem", "null");
    const char *node = d ? udev_device_get_devnode(d) : NULL;
    CHECK(node && strcmp(node, "/dev/null") == 0, "and opened by name");
    CHECK(d && !udev_device_has_current_tag(d, "seat"), "it has no tag");
    udev_device_unref(d);

    d = udev_device_new_from_subsystem_sysname(udev, "drm", "card0");
    CHECK(d && udev_device_get_usec_since_initialized(d) == 0, "Chameleon's card: no time since its start is known");
    entry = d ? udev_device_get_current_tags_list_entry(d) : NULL;
    const char *tag = entry ? udev_list_entry_get_name(entry) : NULL;
    CHECK(tag && udev_device_has_current_tag(d, tag) && !udev_device_has_current_tag(d, "no-such-tag"),
          "its tags are current (%s)", tag ? tag : "none");
    CHECK(d && udev_device_set_sysattr_value(d, "no-such-file", "1") < 0, "it has no such file to write");
    udev_device_unref(d);
    udev_unref(udev);
    return failures;
}
#else
int main(int argc, char **argv)
{
    CHECK(argc == 2 && !dlopen("libudev.so.1", RTLD_LAZY | RTLD_NOLOAD), "the program starts without libudev");
    for (int i = 0; argc == 2 && i < 2; i++) {
        printf("a plugin that needs libudev, %s\n", i ? "loaded again" : "loaded late");
        void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        int (*run)(void) = h ? (int (*)(void))dlsym(h, "plugin_run") : NULL;
        CHECK(run != NULL, "it loads%s%s", h ? "" : ": ", h ? "" : dlerror());
        if (run)
            failures += run();
        if (h)
            dlclose(h);
    }
    printf(failures ? "FAILED (%d)\n" : "PASSED\n", failures);
    return failures != 0;
}
#endif
