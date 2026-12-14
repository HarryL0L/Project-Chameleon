/* SPDX-License-Identifier: GPL-2.0-or-later */
/* libchameleon_udev.so's file hooks run on every thread of every program,
 * and programs make threads with small stacks (Chromium does): the hooks
 * must fit there, for any path and for the card's own. Run with the
 * library preloaded and chameleon-kernel running; the thread's stack size
 * is the first argument. The default, 24 KiB, is about 7 KiB above what
 * glibc itself needs here: the hooks once took 17 KiB for any path and
 * 39 KiB for the card's, and Chromium's threads crashed in them. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
    failures += !ok;
}

static void calls(const char *path, int exists)
{
    struct stat st;
    char what[256], link[PATH_MAX];
    snprintf(what, sizeof what, "on a small stack: stat, lstat, fstatat%s of %s", strncmp(path, "/dev/input/", 11) ? ", access" : "",
             path);
    /* access() isn't answered for the input devices' nodes (a gap of its own, not stack) */
    check((stat(path, &st) == 0) == exists && (lstat(path, &st) == 0) == exists &&
              (fstatat(AT_FDCWD, path, &st, 0) == 0) == exists &&
              (!strncmp(path, "/dev/input/", 11) || (access(path, F_OK) == 0) == exists),
          what);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    int fd2 = openat(AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
    FILE *f = fopen(path, "r");
    DIR *d = opendir(path);
    snprintf(what, sizeof what, "on a small stack: open, openat, fopen, opendir, readlink of %s", path);
    check(exists ? (fd >= 0 || d != NULL) : (fd < 0 && fd2 < 0 && !f && !d), what);
    if (readlink(path, link, sizeof link) < 0)
        link[0] = 0;
    if (fd >= 0)
        close(fd);
    if (fd2 >= 0)
        close(fd2);
    if (f)
        fclose(f);
    if (d)
        closedir(d);
}

static void *run(void *arg)
{
    (void)arg;
    calls("/proc/self/exe", 1);
    calls("/sys/fs/cgroup/cpuset/chameleon-nothing-here", 0);
    calls("/dev/input/event0", 1);
    calls("/dev/dri", 1);
    char link[PATH_MAX];
    ssize_t n = readlink("/sys/dev/char/226:0", link, sizeof link - 1);
    link[n > 0 ? n : 0] = 0;
    check(strstr(link, "/devices/platform/chameleon/drm/card0") != NULL,
          "on a small stack: the card's /sys/dev/char entry is Chameleon's");
    return NULL;
}

int main(int argc, char **argv)
{
    size_t size = argc > 1 ? strtoul(argv[1], NULL, 0) : 24576;
    pthread_attr_t a;
    pthread_t t;
    pthread_attr_init(&a);
    if (pthread_attr_setstacksize(&a, size) != 0 || pthread_create(&t, &a, run, NULL) != 0) {
        printf("  FAIL  a thread with a %zu byte stack\n", size);
        return 1;
    }
    pthread_join(t, NULL);
    return failures ? 1 : 0;
}
