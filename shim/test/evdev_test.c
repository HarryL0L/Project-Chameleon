/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The input devices libchameleon.so serves, seen by the system's real
 * libinput through libchameleon_udev.so: a stub presenter sends touch, key
 * and mouse messages, and libinput's udev backend must find the Chameleon
 * touchscreen, keyboard and mouse and report the input. Run with LD_PRELOAD=libchameleon.so:libchameleon_udev.so, as
 * kwin_wayland is.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <libinput.h>
#include <limits.h>
#include <libudev.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../common/cham_io.h"
#include "../../common/chameleon_drm.h"

#include "check.h"

/* stat() of `path` answers as the system does (past the interposers): the
 * path isn't the card's. */
static int as_system(const char *path)
{
    struct stat seen, real;
    int seen_ok = stat(path, &seen) == 0, seen_errno = errno;
    int real_ok = syscall(SYS_newfstatat, AT_FDCWD, path, &real, 0) == 0;
    return seen_ok == real_ok && (seen_ok ? seen.st_rdev == real.st_rdev && seen.st_ino == real.st_ino
                                          : seen_errno == errno);
}

static int open_restricted(const char *path, int flags, void *data)
{
    (void)data;
    int fd = open(path, flags);
    return fd < 0 ? -errno : fd;
}

static void close_restricted(int fd, void *data)
{
    (void)data;
    close(fd);
}

static const struct libinput_interface iface = {open_restricted, close_restricted};

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + (uint64_t)ts.tv_nsec;
}

static void send_input(int c, uint32_t kind, uint64_t a, uint64_t b)
{
    struct cham_msg m = {CHAM_INPUT, kind, a, b};
    cham_send(c, &m, -1);
}

/* The next libinput event of `type` within 2 s, other events skipped. */
static struct libinput_event *wait_event(struct libinput *li, enum libinput_event_type type)
{
    struct pollfd p = {libinput_get_fd(li), POLLIN, 0};
    for (int tries = 0; tries < 100; tries++) {
        libinput_dispatch(li);
        struct libinput_event *ev;
        while ((ev = libinput_get_event(li))) {
            if (libinput_event_get_type(ev) == type)
                return ev;
            libinput_event_destroy(ev);
        }
        poll(&p, 1, 20);
    }
    return NULL;
}

/* Keeps key events coming while the test forks: several times faster than the
 * app sends keys (one a ms), but not so fast that chameleon-kernel's input
 * thread can't keep up and drops what comes after them. */
static volatile int g_typing;
static void *type_keys(void *arg)
{
    int c = *(int *)arg;
    for (int down = 1; g_typing; down = !down) {
        send_input(c, CHAM_INPUT_KEY, KEY_B, (uint64_t)down);
        usleep(200);
    }
    return NULL;
}

/* A forked child closes every inherited fd, as a process spawn does before
 * exec; it must not hang on state the parent's helper thread held. */
static int fork_and_close(void)
{
    pid_t pid = fork();
    if (pid == 0) {
        for (int fd = 3; fd < 1024; fd++)
            close(fd);
        _exit(0);
    }
    for (int i = 0; pid > 0 && i < 200; i++) {
        if (waitpid(pid, NULL, WNOHANG) == pid)
            return 1;
        usleep(10000);
    }
    if (pid > 0) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    return 0;
}

/* Opening the card waits for the app's first report, which the stub sends
 * once the shim connects to it. */
static void *open_card(void *path)
{
    return (void *)(intptr_t)open(path, O_RDWR | O_CLOEXEC);
}

/* The session started before the app reported its screen: the card's screen
 * and the touchpad have the assumed size (1080x1920), and the app's window,
 * reported later, is longer. All of the glass must still reach the touchpad. */
static int late_app(int c, pthread_t *opener)
{
    printf("an app that reports after the session started\n");
    void *opened;
    pthread_join(*opener, &opened); /* returns once the service stops waiting */
    CHECK((int)(intptr_t)opened >= 0, "the card opens without the app's report");
    struct cham_msg window = {CHAM_WINDOW, 0, 1080 | (uint64_t)2400 << 32, 0};
    struct cham_msg surface = {CHAM_CONFIG, 0, 1080 | (uint64_t)2400 << 32, 60000};
    cham_send(c, &window, -1);
    cham_send(c, &surface, -1);
    int pad = open("/dev/input/event3", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct input_absinfo pad_y = {0};
    CHECK(pad >= 0 && ioctl(pad, EVIOCGABS(ABS_MT_POSITION_Y), &pad_y) == 0 && pad_y.maximum == 1919,
          "touchpad: axes of the assumed screen (max %d, want 1919)", pad_y.maximum);
    /* (0.5, 0.9) of the window, then its far corner */
    const uint64_t at[] = {CHAM_INPUT_POS(32768, 58982), CHAM_INPUT_POS(65535, 65535)};
    const int want[][2] = {{432, 1727}, {863, 1919}};
    for (int i = 0; i < 2; i++) {
        send_input(c, i ? CHAM_INPUT_PAD_MOTION : CHAM_INPUT_PAD_DOWN, 3, at[i]);
        send_input(c, CHAM_INPUT_PAD_FRAME, 0, 0);
        int x = -1, y = -1;
        struct pollfd pp = {pad, POLLIN, 0};
        struct input_event pe;
        while (pad >= 0 && poll(&pp, 1, 1000) == 1 && read(pad, &pe, sizeof pe) == sizeof pe &&
               !(pe.type == EV_SYN && pe.code == SYN_REPORT && x >= 0)) {
            if (pe.type == EV_ABS && pe.code == ABS_MT_POSITION_X)
                x = pe.value;
            if (pe.type == EV_ABS && pe.code == ABS_MT_POSITION_Y)
                y = pe.value;
        }
        CHECK(x == want[i][0] && y == want[i][1], "touchpad: the window's %s is at %d,%d (want %d,%d)",
              i ? "far corner" : "(0.5, 0.9)", x, y, want[i][0], want[i][1]);
    }
    if (pad >= 0)
        close(pad);
    close(c);
    close((int)(intptr_t)opened);
    printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures != 0;
}

/* Where event device n's single finger or pointer went (ABS_X, ABS_Y). */
static void abs_position(int dev, int *x, int *y)
{
    struct input_absinfo ax = {0}, ay = {0};
    ioctl(dev, EVIOCGABS(ABS_X), &ax);
    ioctl(dev, EVIOCGABS(ABS_Y), &ay);
    *x = ax.value;
    *y = ay.value;
}

/* The modes named "WxH@Hz " in the connector's order. */
static void mode_names(const drmModeConnector *conn, char *out, size_t size)
{
    out[0] = 0;
    for (int i = 0; conn && i < conn->count_modes; i++)
        snprintf(out + strlen(out), size - strlen(out), "%s@%u ", conn->modes[i].name, conn->modes[i].vrefresh);
}

/* The lower resolutions listed next to the 900x1600 panel's own mode, and
 * where touches land once one of another shape is set: 768x1024 is shown
 * 900x1200 in the middle, with 200 pixels of black above and below. */
static void lower_modes(int c, int fd, drmModeConnector *conn, drmModeRes *res)
{
    char names[512], faster[512];
    mode_names(conn, names, sizeof names);
    CHECK(strcmp(names, "900x1600@60 900x1440@60 800x1280@60 720x1280@60 768x1024@60 600x800@60 480x640@60 ") == 0,
          "then the common ones that fit, turned like it: %s", names);
    int preferred = 0;
    for (int i = 0; conn && i < conn->count_modes; i++)
        preferred += !!(conn->modes[i].type & DRM_MODE_TYPE_PREFERRED);
    CHECK(preferred == 1, "only the panel's own is preferred (%d)", preferred);

    /* the keyboard opens and the panel speeds up: what was picked stays */
    struct cham_msg cfg = {CHAM_CONFIG, 0, 900 | (uint64_t)1300 << 32, 120000};
    cham_send(c, &cfg, -1);
    usleep(200000);
    drmModeConnector *now = drmModeGetConnector(fd, conn->connector_id);
    mode_names(now, faster, sizeof faster);
    CHECK(strcmp(faster, "900x1300@120 800x1280@120 800x1280@60 720x1280@120 720x1280@60 768x1024@120 768x1024@60 "
                         "600x800@120 600x800@60 480x640@120 480x640@60 ") == 0, "at 120 Hz each at both rates: %s", faster);
    int same = 0;
    for (int i = 1; now && i < now->count_modes; i++)
        for (int k = 1; k < conn->count_modes; k++)
            same += memcmp(&now->modes[i], &conn->modes[k], sizeof now->modes[i]) == 0;
    CHECK(same == 5, "...the 60 Hz ones exactly as before (%d of 5)", same);
    drmModeFreeConnector(now);
    cfg.a = 900 | (uint64_t)1600 << 32;
    cfg.b = 60000;
    cham_send(c, &cfg, -1);
    usleep(200000);

    drmModeModeInfo *m = NULL;
    for (int i = 0; conn && i < conn->count_modes; i++)
        if (strcmp(conn->modes[i].name, "768x1024") == 0)
            m = &conn->modes[i];
    uint32_t handle = 0, pitch = 0, fb = 0;
    uint64_t size = 0;
    int ok = m && drmModeCreateDumbBuffer(fd, 768, 1024, 32, 0, &handle, &pitch, &size) == 0 &&
             drmModeAddFB(fd, 768, 1024, 24, 32, pitch, handle, &fb) == 0 &&
             drmModeSetCrtc(fd, res->crtcs[0], fb, 0, 0, &conn->connector_id, 1, m) == 0;
    CHECK(ok, "a lower mode is set");
    int touch = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    int tablet = open("/dev/input/event4", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    /* sent: fractions of the panel; want: fractions of the desktop */
    static const struct {
        int x, y, want_x, want_y;
    } k_at[] = {{16384, 32768, 16384, 32768}, {16384, 36864, 16384, 38229}, {65535, 2000, 65535, 0}, {0, 65000, 0, 65535}};
    int touch_ok = 1, tablet_ok = 1, x, y;
    for (int i = 0; i < 4; i++) {
        send_input(c, CHAM_INPUT_TOUCH_DOWN, 5, CHAM_INPUT_POS(k_at[i].x, k_at[i].y));
        send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);
        send_input(c, CHAM_INPUT_POINTER_ABS, 0, CHAM_INPUT_POS(k_at[i].x, k_at[i].y));
        usleep(100000);
        abs_position(touch, &x, &y);
        if (abs(x - k_at[i].want_x) > 1 || abs(y - k_at[i].want_y) > 1)
            touch_ok = 0, printf("  touch %d: %d,%d\n", i, x, y);
        abs_position(tablet, &x, &y);
        if (abs(x - k_at[i].want_x) > 1 || abs(y - k_at[i].want_y) > 1)
            tablet_ok = 0, printf("  pointer %d: %d,%d\n", i, x, y);
        send_input(c, CHAM_INPUT_TOUCH_UP, 5, 0);
        send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);
    }
    CHECK(touch_ok, "touches land on what the smaller picture shows there");
    CHECK(tablet_ok, "...and so does the uncaptured mouse");
    drmModeSetCrtc(fd, res->crtcs[0], 0, 0, 0, NULL, 0, NULL);
    send_input(c, CHAM_INPUT_TOUCH_DOWN, 5, CHAM_INPUT_POS(16384, 2000));
    send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);
    usleep(100000);
    abs_position(touch, &x, &y);
    CHECK(x == 16384 && y == 2000, "without a mode: as they come (%d,%d)", x, y);
    send_input(c, CHAM_INPUT_TOUCH_UP, 5, 0);
    send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);
    if (touch >= 0)
        close(touch);
    if (tablet >= 0)
        close(tablet);
    if (fb)
        drmModeRmFB(fd, fb);
    if (handle)
        drmModeDestroyDumbBuffer(fd, handle);
}

int main(void)
{
    const char *dev_path = getenv("CHAMELEON_DRM_PATH");
    const char *sock_path = getenv("CHAMELEON_SOCKET");
    if (!dev_path || !sock_path || !getenv("XDG_RUNTIME_DIR")) {
        fprintf(stderr, "run via run-host-test.sh\n");
        return 2;
    }

    int l = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strncpy(addr.sun_path, sock_path, sizeof addr.sun_path - 1);
    unlink(sock_path);
    bind(l, (struct sockaddr *)&addr, sizeof addr);
    listen(l, 1);
    pthread_t opener; /* opening the card starts the shim's presenter link */
    pthread_create(&opener, NULL, open_card, (void *)dev_path);
    struct pollfd p = {l, POLLIN, 0};
    CHECK(poll(&p, 1, 5000) == 1, "shim connects to the presenter");
    int c = accept(l, NULL, NULL);
    if (getenv("EVDEV_TEST_LATE_APP"))
        return late_app(c, &opener);
    /* The app's first report, with the keyboard up: its whole window, then
     * the surface the keyboard leaves for the desktop. */
    struct cham_msg window = {CHAM_WINDOW, 0, 1080 | (uint64_t)2400 << 32, 0};
    struct cham_msg surface = {CHAM_CONFIG, 0, 1080 | (uint64_t)1443 << 32, 60000};
    cham_send(c, &window, -1);
    cham_send(c, &surface, -1);
    void *opened;
    pthread_join(opener, &opened);
    int fd = (int)(intptr_t)opened;
    CHECK(fd >= 0, "open fake DRM device");
    /* A finger down before any program reads the touchscreen: as with the
     * kernel, the device has it down when libinput opens it (checked below). */
    send_input(c, CHAM_INPUT_TOUCH_DOWN, 1, CHAM_INPUT_POS(0, 0));
    send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);

    printf("udev\n");
    struct udev *udev = udev_new();
    /* The card, as a compositor looks for GPUs. */
    struct udev_enumerate *e = udev_enumerate_new(udev);
    udev_enumerate_add_match_subsystem(e, "drm");
    udev_enumerate_add_match_sysname(e, "card[0-9]");
    udev_enumerate_scan_devices(e);
    struct udev_list_entry *first = udev_enumerate_get_list_entry(e);
    const char *syspath = first ? udev_list_entry_get_name(first) : NULL;
    CHECK(syspath && !udev_list_entry_get_next(first), "one card listed (%s)", syspath ? syspath : "none");
    struct udev_device *d = syspath ? udev_device_new_from_syspath(udev, syspath) : NULL;
    const char *node = d ? udev_device_get_devnode(d) : NULL;
    struct stat st;
    CHECK(node && strcmp(node, dev_path) == 0 && stat(node, &st) == 0 && S_ISCHR(st.st_mode) &&
              st.st_rdev == udev_device_get_devnum(d),
          "its node is the card the shim answers for, with the same number");
    CHECK(d && udev_device_has_tag(d, "master-of-seat") && strcmp(udev_device_get_devtype(d), "drm_minor") == 0,
          "a drm_minor tagged master-of-seat");
    if (d)
        udev_device_unref(d);
    udev_enumerate_unref(e);
    /* Its render node, as a program that only renders looks for one. */
    e = udev_enumerate_new(udev);
    udev_enumerate_add_match_subsystem(e, "drm");
    udev_enumerate_add_match_sysname(e, "renderD*");
    udev_enumerate_scan_devices(e);
    first = udev_enumerate_get_list_entry(e);
    syspath = first ? udev_list_entry_get_name(first) : NULL;
    CHECK(syspath && !udev_list_entry_get_next(first), "one render node listed (%s)", syspath ? syspath : "none");
    d = syspath ? udev_device_new_from_syspath(udev, syspath) : NULL;
    node = d ? udev_device_get_devnode(d) : NULL;
    CHECK(node && strcmp(node, CHAM_RENDER_PATH) == 0 && stat(node, &st) == 0 && S_ISCHR(st.st_mode) &&
              st.st_rdev == makedev(226, CHAM_RENDER_MINOR) && st.st_rdev == udev_device_get_devnum(d),
          "%s, 226:%u (%s)", CHAM_RENDER_PATH, CHAM_RENDER_MINOR, node ? node : "none");
    CHECK(d && !udev_device_get_tags_list_entry(d) && udev_device_get_property_value(d, "ID_PATH"),
          "untagged, with its path (ID_PATH)");
    if (d)
        udev_device_unref(d);
    udev_enumerate_unref(e);

    /* libdrm names and describes the card from its sysfs entries, as for a
     * platform card with a render node (virtio-gpu's nodes). */
    printf("libdrm\n");
    char *name = drmGetPrimaryDeviceNameFromFd(fd);
    CHECK(name && strcmp(name, CHAM_DRM_PATH) == 0, "primary node name (%s)", name ? name : "none");
    free(name);
    name = drmGetRenderDeviceNameFromFd(fd);
    CHECK(name && strcmp(name, CHAM_RENDER_PATH) == 0, "render node name (%s)", name ? name : "none");
    free(name);
    CHECK(drmGetNodeTypeFromFd(fd) == DRM_NODE_PRIMARY, "node type: primary");
    int rfd = open(CHAM_RENDER_PATH, O_RDWR | O_CLOEXEC);
    CHECK(rfd >= 0 && drmGetNodeTypeFromFd(rfd) == DRM_NODE_RENDER, "the render node opens; node type: render");
    name = rfd >= 0 ? drmGetPrimaryDeviceNameFromFd(rfd) : NULL;
    CHECK(name && strcmp(name, CHAM_DRM_PATH) == 0, "...its primary node (%s)", name ? name : "none");
    free(name);
    name = rfd >= 0 ? drmGetDeviceNameFromFd2(rfd) : NULL;
    CHECK(name && strcmp(name, CHAM_RENDER_PATH) == 0, "...its name from its uevent (%s)", name ? name : "none");
    free(name);
    if (rfd >= 0)
        close(rfd);
    name = drmGetDeviceNameFromFd2(fd);
    CHECK(name && strcmp(name, CHAM_DRM_PATH) == 0, "device name from its uevent (%s)", name ? name : "none");
    free(name);
    drmDevicePtr dev = NULL;
    CHECK(drmGetDevice2(fd, 0, &dev) == 0 && dev->bustype == DRM_BUS_PLATFORM &&
              dev->available_nodes == (1 << DRM_NODE_PRIMARY | 1 << DRM_NODE_RENDER) &&
              strcmp(dev->nodes[DRM_NODE_PRIMARY], CHAM_DRM_PATH) == 0 &&
              strcmp(dev->nodes[DRM_NODE_RENDER], CHAM_RENDER_PATH) == 0 &&
              strcmp(dev->businfo.platform->fullname, "chameleon") == 0 &&
              strcmp(dev->deviceinfo.platform->compatible[0], "chameleon") == 0,
          "drmGetDevice2: platform device \"chameleon\" with %s and %s", CHAM_DRM_NAME, CHAM_RENDER_NAME);
    drmFreeDevice(&dev);
    char resolved[PATH_MAX];
    char link[64];
    snprintf(link, sizeof link, "/sys/dev/char/226:%u/device", CHAM_DRM_MINOR);
    CHECK(realpath(link, resolved) && strcmp(resolved, "/sys/devices/platform/chameleon") == 0,
          "realpath of its device link (%s)", resolved);
    snprintf(link, sizeof link, "/sys/dev/char/226:%u/device", CHAM_RENDER_MINOR);
    CHECK(realpath(link, resolved) &&
              strcmp(resolved, "/sys/devices/platform/chameleon") == 0,
          "...the render node's leads to the same device (%s)", resolved);
    int fd2 = open(CHAM_DRM_PATH, O_RDWR | O_CLOEXEC);
    CHECK(fd2 >= 0 && drmIsKMS(fd2), "the named node opens as the card");
    if (fd2 >= 0)
        close(fd2);
    /* /dev/dri lists the card next to whatever real entries there are (read
     * here with raw system calls, past the interposers), which stay real. */
    char listed[4096] = "";
    DIR *dir = opendir("/dev/dri");
    for (struct dirent *e; dir && (e = readdir(dir));)
        snprintf(listed + strlen(listed), sizeof listed - strlen(listed), "%s ", e->d_name);
    if (dir)
        closedir(dir);
    char our_names[2][24];
    snprintf(our_names[0], sizeof our_names[0], "%s ", CHAM_DRM_NAME);
    snprintf(our_names[1], sizeof our_names[1], "%s ", CHAM_RENDER_NAME);
    int missing = !strstr(listed, our_names[0]) + !strstr(listed, our_names[1]), real_dri = (int)syscall(SYS_openat, AT_FDCWD, "/dev/dri",
                                                                     O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    char dents[4096];
    long n;
    while (real_dri >= 0 && (n = syscall(SYS_getdents64, real_dri, dents, sizeof dents)) > 0)
        for (long off = 0; off < n;) {
            struct {
                unsigned long long ino;
                long long off;
                unsigned short reclen;
                unsigned char type;
                char name[];
            } *d = (void *)(dents + off);
            char want[300];
            snprintf(want, sizeof want, "%s ", d->name);
            if (d->name[0] != '.' && strcmp(want, our_names[0]) != 0 && strcmp(want, our_names[1]) != 0) {
                struct stat real_st, seen_st;
                missing += !strstr(listed, want) ||
                           (fstatat(real_dri, d->name, &real_st, 0) == 0 &&
                            (snprintf(want, sizeof want, "/dev/dri/%s", d->name), stat(want, &seen_st) != 0 ||
                             seen_st.st_rdev != real_st.st_rdev));
            }
            off += d->reclen;
        }
    if (real_dri >= 0)
        close(real_dri);
    CHECK(!missing, "/dev/dri: the card's nodes and every real entry, the real ones as they are (%s)", listed);
    if (CHAM_RENDER_MINOR != 128) {
        /* A phone's own render node at the first number (as on Exynos phones)
         * stays its own: the card took the next free numbers. */
        CHECK(as_system("/dev/dri/renderD128") && as_system("/dev/dri/card0"),
              "the card on %s and %s; card0 and renderD128 are left to the system", CHAM_DRM_NAME, CHAM_RENDER_NAME);
    }

    /* Tag filters as systemd's libudev applies them: a device needs every
     * tag; the card has seat, the input event nodes none. */
    e = udev_enumerate_new(udev);
    udev_enumerate_add_match_subsystem(e, "drm");
    udev_enumerate_add_match_subsystem(e, "input");
    udev_enumerate_add_match_tag(e, "seat");
    CHECK(udev_enumerate_scan_devices(e) == 0, "scan with a tag filter succeeds");
    first = udev_enumerate_get_list_entry(e);
    syspath = first ? udev_list_entry_get_name(first) : NULL;
    CHECK(syspath && strstr(syspath, CHAM_DRM_NAME) && !udev_list_entry_get_next(first),
          "tag seat: only the card (%s)", syspath ? syspath : "none");
    udev_enumerate_add_match_tag(e, "power-switch");
    udev_enumerate_scan_devices(e);
    CHECK(!udev_enumerate_get_list_entry(e), "tags seat and power-switch: nothing");
    udev_enumerate_unref(e);

    e = udev_enumerate_new(udev);
    udev_enumerate_add_match_subsystem(e, "input");
    udev_enumerate_add_match_property(e, "ID_INPUT_TOUCHSCREEN", "1");
    udev_enumerate_scan_devices(e);
    first = udev_enumerate_get_list_entry(e);
    syspath = first ? udev_list_entry_get_name(first) : NULL;
    CHECK(syspath && !udev_list_entry_get_next(first), "one touchscreen listed (%s)", syspath ? syspath : "none");
    d = syspath ? udev_device_new_from_syspath(udev, syspath) : NULL;
    node = d ? udev_device_get_devnode(d) : NULL;
    CHECK(node && strcmp(node, "/dev/input/event0") == 0, "its node is /dev/input/event0");
    CHECK(node && stat(node, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == udev_device_get_devnum(d),
          "stat: a character device with udev's number");
    int nfd = node ? open(node, O_RDONLY | O_NONBLOCK) : -1;
    CHECK(nfd >= 0 && fstat(nfd, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == udev_device_get_devnum(d),
          "open + fstat: the same device");
    if (nfd >= 0)
        close(nfd);
    if (d)
        udev_device_unref(d);
    udev_enumerate_unref(e);
    e = udev_enumerate_new(udev);
    udev_enumerate_add_match_subsystem(e, "input");
    udev_enumerate_add_match_subsystem(e, "mem");
    udev_enumerate_scan_devices(e);
    first = udev_enumerate_get_list_entry(e);
    int ours = 0, real = 0;
    struct udev_list_entry *entry;
    udev_list_entry_foreach(entry, first) {
        const char *name = udev_list_entry_get_name(entry);
        if (strncmp(name, "/sys/devices/virtual/input/", 27) == 0)
            ours += !real; /* all before the real ones */
        else
            real++;
    }
    CHECK(ours == 5 && real > 0 && udev_list_entry_get_by_name(first, "/sys/devices/virtual/input/input3/event3"),
          "with another subsystem: Chameleon's devices, then the real ones (%d, %d)", ours, real);
    udev_enumerate_unref(e);

    printf("libinput\n");
    struct libinput *li = libinput_udev_create_context(&iface, NULL, udev);
    CHECK(li && libinput_udev_assign_seat(li, "seat0") == 0, "libinput_udev_assign_seat");
    int touchscreen = 0, keyboard = 0, mouse = 0, touchpad = 0, tablet = 0;
    struct libinput_event *ev;
    for (int i = 0; li && i < 5 && (ev = wait_event(li, LIBINPUT_EVENT_DEVICE_ADDED)); i++) {
        struct libinput_device *dev = libinput_event_get_device(ev);
        const char *name = libinput_device_get_name(dev);
        touchscreen |= !strcmp(name, "Chameleon touchscreen") &&
                       libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_TOUCH);
        keyboard |= !strcmp(name, "Chameleon keyboard") &&
                    libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_KEYBOARD);
        mouse |= !strcmp(name, "Chameleon mouse") && libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_POINTER);
        touchpad |= !strcmp(name, "Chameleon touchpad") &&
                    libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_POINTER) &&
                    libinput_device_config_tap_get_finger_count(dev) > 0 &&
                    libinput_device_config_tap_get_default_enabled(dev) == LIBINPUT_CONFIG_TAP_ENABLED;
        tablet |= !strcmp(name, "Chameleon tablet") && libinput_device_has_capability(dev, LIBINPUT_DEVICE_CAP_POINTER);
        libinput_event_destroy(ev);
    }
    CHECK(tablet, "libinput adds the tablet as a pointer");
    CHECK(touchscreen, "libinput adds the touchscreen as a touch device");
    CHECK(keyboard, "libinput adds the keyboard as a keyboard");
    CHECK(mouse, "libinput adds the mouse as a pointer");
    CHECK(touchpad, "libinput adds the touchpad, tapping on by default");

    /* The early finger lifts (libinput, which never saw it go down, ignores
     * that); the next gesture is libinput's. */
    send_input(c, CHAM_INPUT_TOUCH_UP, 1, 0);
    send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);
    send_input(c, CHAM_INPUT_TOUCH_DOWN, 3, CHAM_INPUT_POS(32768, 16384)); /* (0.5, 0.25) */
    send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);
    send_input(c, CHAM_INPUT_TOUCH_DOWN, 7, CHAM_INPUT_POS(0, 65535)); /* second finger */
    send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);
    send_input(c, CHAM_INPUT_TOUCH_MOTION, 3, CHAM_INPUT_POS(16384, 16384));
    send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);
    send_input(c, CHAM_INPUT_TOUCH_UP, 3, 0);
    send_input(c, CHAM_INPUT_TOUCH_UP, 7, 0);
    send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);

    double x = -1, y = -1;
    int slot0 = -1, slot1 = -1;
    if (li && (ev = wait_event(li, LIBINPUT_EVENT_TOUCH_DOWN))) {
        struct libinput_event_touch *t = libinput_event_get_touch_event(ev);
        x = libinput_event_touch_get_x_transformed(t, 1000);
        y = libinput_event_touch_get_y_transformed(t, 1000);
        slot0 = libinput_event_touch_get_slot(t);
        libinput_event_destroy(ev);
    }
    CHECK(x > 499 && x < 501 && y > 249 && y < 251,
          "touch down at %.1f,%.1f (want 500,250; 0,0 = a finger of the gesture begun without a reader)", x, y);
    if (li && (ev = wait_event(li, LIBINPUT_EVENT_TOUCH_DOWN))) {
        slot1 = libinput_event_touch_get_slot(libinput_event_get_touch_event(ev));
        libinput_event_destroy(ev);
    }
    CHECK(slot0 >= 0 && slot1 >= 0 && slot0 != slot1, "second finger in its own slot (%d, %d)", slot0, slot1);
    x = -1;
    if (li && (ev = wait_event(li, LIBINPUT_EVENT_TOUCH_MOTION))) {
        x = libinput_event_touch_get_x_transformed(libinput_event_get_touch_event(ev), 1000);
        libinput_event_destroy(ev);
    }
    CHECK(x > 249 && x < 251, "touch motion to x %.1f (want 250)", x);
    int ups = 0;
    while (li && ups < 2 && (ev = wait_event(li, LIBINPUT_EVENT_TOUCH_UP))) {
        ups++;
        libinput_event_destroy(ev);
    }
    CHECK(ups == 2, "both fingers up (%d)", ups);

    uint64_t when = now_ns() - 5000000; /* the app's event time: 5 ms ago */
    send_input(c, CHAM_INPUT_TIME, 0, when);
    send_input(c, CHAM_INPUT_KEY, KEY_A, 1);
    send_input(c, CHAM_INPUT_TIME, 0, 0);
    send_input(c, CHAM_INPUT_KEY, KEY_A, 0);
    int key = -1, pressed = 0, released = 0;
    uint64_t pressed_at = 0;
    for (int i = 0; li && i < 2 && (ev = wait_event(li, LIBINPUT_EVENT_KEYBOARD_KEY)); i++) {
        struct libinput_event_keyboard *k = libinput_event_get_keyboard_event(ev);
        key = (int)libinput_event_keyboard_get_key(k);
        if (libinput_event_keyboard_get_key_state(k) == LIBINPUT_KEY_STATE_PRESSED) {
            pressed++;
            pressed_at = libinput_event_keyboard_get_time_usec(k);
        } else {
            released++;
        }
        libinput_event_destroy(ev);
    }
    CHECK(key == KEY_A && pressed == 1 && released == 1, "key A pressed and released (key %d)", key);
    CHECK(pressed_at == when / 1000, "the press carries the app's event time (%llu us, want %llu)",
          (unsigned long long)pressed_at, (unsigned long long)(when / 1000));

    send_input(c, CHAM_INPUT_MOUSE_MOTION, 0, CHAM_INPUT_DELTA(7, -3));
    send_input(c, CHAM_INPUT_MOUSE_BUTTON, BTN_RIGHT, 1);
    send_input(c, CHAM_INPUT_MOUSE_BUTTON, BTN_RIGHT, 0);
    send_input(c, CHAM_INPUT_MOUSE_WHEEL, 0, 120); /* a notch up */
    x = y = 0;
    if (li && (ev = wait_event(li, LIBINPUT_EVENT_POINTER_MOTION))) {
        struct libinput_event_pointer *p = libinput_event_get_pointer_event(ev);
        x = libinput_event_pointer_get_dx_unaccelerated(p);
        y = libinput_event_pointer_get_dy_unaccelerated(p);
        libinput_event_destroy(ev);
    }
    CHECK(x == 7 && y == -3, "mouse moved %.1f,%.1f (want 7,-3)", x, y);
    int button = -1;
    if (li && (ev = wait_event(li, LIBINPUT_EVENT_POINTER_BUTTON))) {
        button = (int)libinput_event_pointer_get_button(libinput_event_get_pointer_event(ev));
        libinput_event_destroy(ev);
    }
    CHECK(button == BTN_RIGHT, "right button (button 0x%x)", button);
    double v120 = 0;
    if (li && (ev = wait_event(li, LIBINPUT_EVENT_POINTER_SCROLL_WHEEL))) {
        v120 = libinput_event_pointer_get_scroll_value_v120(libinput_event_get_pointer_event(ev),
                                                            LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL);
        libinput_event_destroy(ev);
    }
    CHECK(v120 == -120, "wheel a notch up (v120 %.0f, want -120)", v120);

    /* The mouse before the app captures it: the tablet, absolute; its
     * buttons follow, and a release goes where its press went. */
    send_input(c, CHAM_INPUT_POINTER_ABS, 0, CHAM_INPUT_POS(16384, 32768)); /* (0.25, 0.5) */
    send_input(c, CHAM_INPUT_MOUSE_BUTTON, BTN_LEFT, 1);
    send_input(c, CHAM_INPUT_MOUSE_MOTION, 0, CHAM_INPUT_DELTA(1, 0)); /* captured meanwhile */
    send_input(c, CHAM_INPUT_MOUSE_BUTTON, BTN_LEFT, 0);
    x = y = -1;
    if (li && (ev = wait_event(li, LIBINPUT_EVENT_POINTER_MOTION_ABSOLUTE))) {
        struct libinput_event_pointer *p = libinput_event_get_pointer_event(ev);
        x = libinput_event_pointer_get_absolute_x_transformed(p, 1000);
        y = libinput_event_pointer_get_absolute_y_transformed(p, 1000);
        libinput_event_destroy(ev);
    }
    CHECK(x > 249 && x < 251 && y > 499 && y < 501, "tablet: pointer at %.1f,%.1f (want 250,500)", x, y);
    const char *press_dev = "", *release_dev = "";
    /* (libinput's debounce may hold the mouse's right button release until now) */
    for (int i = 0; li && i < 4 && !*release_dev && (ev = wait_event(li, LIBINPUT_EVENT_POINTER_BUTTON)); i++) {
        struct libinput_event_pointer *p = libinput_event_get_pointer_event(ev);
        if (libinput_event_pointer_get_button(p) == BTN_LEFT)
            *(libinput_event_pointer_get_button_state(p) ? &press_dev : &release_dev) =
                libinput_device_get_name(libinput_event_get_device(ev));
        libinput_event_destroy(ev);
    }
    CHECK(!strcmp(press_dev, "Chameleon tablet") && !strcmp(release_dev, "Chameleon tablet"),
          "tablet: left button pressed and released there (%s, %s)", press_dev, release_dev);

    /* Touchpad: one finger moves the pointer, a tap clicks. */
    /* ...sent in one burst, as Android delivers batched moves: their event
     * times keep them 10 ms apart for libinput. */
    uint64_t start = now_ns() - 110000000;
    send_input(c, CHAM_INPUT_TIME, 0, start);
    send_input(c, CHAM_INPUT_PAD_DOWN, 1, CHAM_INPUT_POS(20000, 20000));
    send_input(c, CHAM_INPUT_PAD_FRAME, 0, 0);
    for (int i = 1; i <= 10; i++) {
        send_input(c, CHAM_INPUT_TIME, 0, start + i * 10000000ull);
        send_input(c, CHAM_INPUT_PAD_MOTION, 1, CHAM_INPUT_POS(20000 + i * 600, 20000));
        send_input(c, CHAM_INPUT_PAD_FRAME, 0, 0);
    }
    send_input(c, CHAM_INPUT_TIME, 0, 0);
    send_input(c, CHAM_INPUT_PAD_UP, 1, 0);
    send_input(c, CHAM_INPUT_PAD_FRAME, 0, 0);
    x = 0;
    if (li && (ev = wait_event(li, LIBINPUT_EVENT_POINTER_MOTION))) {
        x = libinput_event_pointer_get_dx_unaccelerated(libinput_event_get_pointer_event(ev));
        libinput_event_destroy(ev);
    }
    CHECK(x > 0, "touchpad: a finger moving right moves the pointer right (dx %.1f)", x);
    usleep(500000);
    send_input(c, CHAM_INPUT_PAD_DOWN, 2, CHAM_INPUT_POS(30000, 30000));
    send_input(c, CHAM_INPUT_PAD_FRAME, 0, 0);
    usleep(50000);
    send_input(c, CHAM_INPUT_PAD_UP, 2, 0);
    send_input(c, CHAM_INPUT_PAD_FRAME, 0, 0);
    button = -1; /* (the mouse's right button release may come first) */
    for (int i = 0; li && i < 3 && button != BTN_LEFT && (ev = wait_event(li, LIBINPUT_EVENT_POINTER_BUTTON)); i++) {
        button = (int)libinput_event_pointer_get_button(libinput_event_get_pointer_event(ev));
        libinput_event_destroy(ev);
    }
    CHECK(button == BTN_LEFT, "touchpad: a tap is a left click (button 0x%x)", button);
    /* The touchpad is the whole window, not the smaller first surface: its
     * axes are the window's longer side, and a finger low on the glass (over
     * the keyboard) isn't cut off at the desktop's edge. */
    int pad = open("/dev/input/event3", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct input_absinfo pad_y = {0};
    CHECK(pad >= 0 && ioctl(pad, EVIOCGABS(ABS_MT_POSITION_Y), &pad_y) == 0 && pad_y.maximum == 2399,
          "touchpad: axes span the window's longer side (max %d, want 2399)", pad_y.maximum);
    send_input(c, CHAM_INPUT_PAD_DOWN, 3, CHAM_INPUT_POS(32768, 58982)); /* (0.5, 0.9) of the window */
    send_input(c, CHAM_INPUT_PAD_FRAME, 0, 0);
    int pad_x = -1, pad_yv = -1;
    struct pollfd pp = {pad, POLLIN, 0};
    struct input_event pe;
    while (pad >= 0 && poll(&pp, 1, 1000) == 1 && read(pad, &pe, sizeof pe) == sizeof pe &&
           !(pe.type == EV_SYN && pe.code == SYN_REPORT && pad_x >= 0)) {
        if (pe.type == EV_ABS && pe.code == ABS_MT_POSITION_X)
            pad_x = pe.value;
        if (pe.type == EV_ABS && pe.code == ABS_MT_POSITION_Y)
            pad_yv = pe.value;
    }
    CHECK(pad_x == 540 && pad_yv == 2159, "touchpad: a finger at (0.5, 0.9) of the window is at %d,%d (want 540,2159)",
          pad_x, pad_yv);
    send_input(c, CHAM_INPUT_PAD_UP, 3, 0);
    send_input(c, CHAM_INPUT_PAD_FRAME, 0, 0);
    if (pad >= 0)
        close(pad);

    printf("hotplug\n");
    /* The app's window changes: the connector's mode follows, and a udev
     * monitor of drm devices sees the card's change uevent (HOTPLUG=1). */
    struct udev_monitor *drm_mon = udev_monitor_new_from_netlink(udev, "udev");
    struct udev_monitor *input_mon = udev_monitor_new_from_netlink(udev, "udev");
    struct udev_monitor *seat_mon = udev_monitor_new_from_netlink(udev, "udev");
    struct udev_monitor *other_mon = udev_monitor_new_from_netlink(udev, "udev");
    udev_monitor_filter_add_match_subsystem_devtype(drm_mon, "drm", NULL);
    udev_monitor_filter_add_match_subsystem_devtype(input_mon, "input", NULL);
    udev_monitor_filter_add_match_tag(seat_mon, "power-switch"); /* any of the tags */
    udev_monitor_filter_add_match_tag(seat_mon, "seat");
    udev_monitor_filter_add_match_tag(other_mon, "power-switch");
    udev_monitor_enable_receiving(drm_mon);
    udev_monitor_enable_receiving(input_mon);
    udev_monitor_enable_receiving(seat_mon);
    udev_monitor_enable_receiving(other_mon);
    struct cham_msg cfg = {CHAM_CONFIG, 0, 900 | (uint64_t)1600 << 32, 60000};
    cham_send(c, &cfg, -1);
    struct pollfd mp = {udev_monitor_get_fd(drm_mon), POLLIN, 0};
    struct udev_device *uev = poll(&mp, 1, 2000) == 1 ? udev_monitor_receive_device(drm_mon) : NULL;
    const char *action = uev ? udev_device_get_action(uev) : NULL;
    const char *hotplug = uev ? udev_device_get_property_value(uev, "HOTPLUG") : NULL;
    CHECK(uev && action && strcmp(action, "change") == 0 && strcmp(udev_device_get_sysname(uev), CHAM_DRM_NAME) == 0 &&
              hotplug && strcmp(hotplug, "1") == 0,
          "window resized: %s \"change\" with HOTPLUG=1 (%s)", CHAM_DRM_NAME, action ? action : "no event");
    if (uev)
        udev_device_unref(uev);
    drmModeRes *res = drmModeGetResources(fd);
    drmModeConnector *conn = res && res->count_connectors ? drmModeGetConnector(fd, res->connectors[0]) : NULL;
    CHECK(conn && conn->count_modes >= 1 && conn->modes[0].hdisplay == 900 && conn->modes[0].vdisplay == 1600 &&
              conn->modes[0].vrefresh == 60 && (conn->modes[0].type & DRM_MODE_TYPE_PREFERRED),
          "the connector's first mode is the window: %dx%d@%d, preferred", conn && conn->count_modes ? conn->modes[0].hdisplay : 0,
          conn && conn->count_modes ? conn->modes[0].vdisplay : 0, conn && conn->count_modes ? conn->modes[0].vrefresh : 0);
    CHECK(conn && conn->mmWidth == 69 && conn->mmHeight == 152,
          "the screen's physical size is the whole window's: %ux%u mm (want 69x152)", conn ? conn->mmWidth : 0,
          conn ? conn->mmHeight : 0);
    lower_modes(c, fd, conn, res);
    while (poll(&mp, 1, 0) == 1 && (uev = udev_monitor_receive_device(drm_mon))) /* its two changes of the window */
        udev_device_unref(uev);
    drmModeFreeConnector(conn);
    drmModeFreeResources(res);
    drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    drmModePlaneRes *pres = drmModeGetPlaneResources(fd);
    CHECK(pres && pres->count_planes == 1, "an app that doesn't show a cursor plane: the primary plane only (%d)",
          pres ? (int)pres->count_planes : -1);
    drmModeFreePlaneResources(pres);
    cham_send(c, &cfg, -1); /* the same window again: nothing changed */
    CHECK(poll(&mp, 1, 300) == 0, "the same size again: no uevent");
    struct pollfd ip = {udev_monitor_get_fd(input_mon), POLLIN, 0};
    CHECK(poll(&ip, 1, 0) == 0, "a monitor of input devices doesn't see the card");
    struct pollfd sp[2] = {{udev_monitor_get_fd(seat_mon), POLLIN, 0}, {udev_monitor_get_fd(other_mon), POLLIN, 0}};
    poll(sp, 2, 0);
    CHECK((sp[0].revents & POLLIN) && !(sp[1].revents & POLLIN),
          "tag monitors: power-switch or seat sees the card, power-switch alone doesn't");
    udev_monitor_unref(drm_mon);
    udev_monitor_unref(input_mon);
    udev_monitor_unref(seat_mon);
    udev_monitor_unref(other_mon);

    g_typing = 1;
    pthread_t typist;
    pthread_create(&typist, NULL, type_keys, &c);
    int forks = 0;
    while (forks < 300 && fork_and_close())
        forks++;
    g_typing = 0;
    pthread_join(typist, NULL);
    CHECK(forks == 300, "fork while events arrive: the child closes its fds and exits (%d of 300)", forks);

    /* The app goes away with a key, a button and a finger down: the kernel
     * lets go of what an unplugged device held; so does chameleon-kernel.
     * The finger is read from the touchscreen itself: libinput holds
     * touches back while the tablet's pointer (used above) is near. */
    int ts = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    send_input(c, CHAM_INPUT_KEY, KEY_BACKSPACE, 1);
    send_input(c, CHAM_INPUT_MOUSE_BUTTON, BTN_LEFT, 1);
    send_input(c, CHAM_INPUT_TOUCH_DOWN, 9, CHAM_INPUT_POS(32768, 32768));
    send_input(c, CHAM_INPUT_TOUCH_FRAME, 0, 0);
    int held = 0;
    while (li && !held && (ev = wait_event(li, LIBINPUT_EVENT_KEYBOARD_KEY))) {
        struct libinput_event_keyboard *k = libinput_event_get_keyboard_event(ev);
        held = libinput_event_keyboard_get_key(k) == KEY_BACKSPACE &&
               libinput_event_keyboard_get_key_state(k) == LIBINPUT_KEY_STATE_PRESSED;
        libinput_event_destroy(ev);
    }
    CHECK(held, "Backspace held");
    close(c);
    c = -1;
    int let_go = 0;
    while (li && !let_go && (ev = wait_event(li, LIBINPUT_EVENT_KEYBOARD_KEY))) {
        struct libinput_event_keyboard *k = libinput_event_get_keyboard_event(ev);
        let_go = libinput_event_keyboard_get_key(k) == KEY_BACKSPACE &&
                 libinput_event_keyboard_get_key_state(k) == LIBINPUT_KEY_STATE_RELEASED;
        libinput_event_destroy(ev);
    }
    CHECK(let_go, "the app went away: Backspace released");
    int button_up = 0;
    for (int i = 0; li && i < 50 && !button_up && (ev = wait_event(li, LIBINPUT_EVENT_POINTER_BUTTON)); i++) {
        struct libinput_event_pointer *b = libinput_event_get_pointer_event(ev);
        button_up = libinput_event_pointer_get_button(b) == BTN_LEFT &&
                    libinput_event_pointer_get_button_state(b) == LIBINPUT_BUTTON_STATE_RELEASED;
        libinput_event_destroy(ev);
    }
    CHECK(button_up, "the app went away: its mouse button released");
    int down = 0, lifted = 0;
    struct pollfd tp = {ts, POLLIN, 0};
    for (int i = 0; ts >= 0 && i < 100 && !lifted && poll(&tp, 1, 20) >= 0; i++) {
        struct input_event e;
        while (read(ts, &e, sizeof e) == (ssize_t)sizeof e) {
            if (e.type == EV_KEY && e.code == BTN_TOUCH)
                e.value ? (void)(down = 1) : (void)(lifted = down);
        }
    }
    CHECK(ts >= 0 && lifted, "the app went away: its finger lifted (touchscreen: down %d)", down);
    if (ts >= 0)
        close(ts);

    if (li)
        libinput_unref(li);
    udev_unref(udev);
    close(fd);
    printf("%s: %d failure(s)\n", failures ? "FAILED" : "PASSED", failures);
    return failures != 0;
}
