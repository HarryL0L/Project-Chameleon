/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * chameleon-init: the session's command runs below it, a process that
 * detaches from its parent becomes init's child and is reaped by it, signals
 * and the exit status pass through; what is left when the command exits is
 * stopped, chameleon-kernel last; the session goes on the faster cores.
 *
 *   init_test PATH/chameleon-init
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "check.h"

static void on_term(int sig)
{
    (void)sig;
    _exit(9);
}

static void polite_term(int sig)
{
    (void)sig;
    static const char said[] = "polite got SIGTERM\n";
    if (write(1, said, sizeof said - 1) < 0)
        _exit(1);
    _exit(0);
}

static int gone(pid_t pid)
{
    for (int i = 0; i < 2000; i++) {
        if (kill(pid, 0) != 0 && errno == ESRCH)
            return 1;
        usleep(1000);
    }
    return 0;
}

static double now(void);

/* What comes through fd until its end, or for 3 s at most: a broken init
 * leaves programs holding it open. */
static void read_for(int fd, char *buf, size_t size)
{
    size_t len = 0;
    double until = now() + 3;
    buf[0] = 0;
    while (len < size - 1) {
        int left = (int)((until - now()) * 1000);
        struct pollfd p = {fd, POLLIN, 0};
        if (left <= 0 || poll(&p, 1, left) <= 0)
            break;
        ssize_t n = read(fd, buf + len, size - 1 - len);
        if (n <= 0)
            break;
        len += (size_t)n;
        buf[len] = 0;
    }
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* The command chameleon-init runs in the tests. */
static int session(const char *what)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!strcmp(what, "detach")) {
        printf("init %s parent %d\n", getenv("CHAMELEON_INIT"), (int)getppid());
        int report[2];
        if (pipe(report) != 0)
            return 1;
        pid_t middle = fork();
        if (middle == 0) {
            if (fork() == 0) { /* the detached program: who is my parent once the middle one is gone? */
                pid_t was = getppid();
                for (int i = 0; i < 2000 && getppid() == was; i++)
                    usleep(1000);
                int mine[2] = {getpid(), getppid()};
                if (write(report[1], mine, sizeof mine) != sizeof mine)
                    _exit(1);
                _exit(0);
            }
            _exit(0);
        }
        waitpid(middle, NULL, 0);
        int detached[2] = {0, 0};
        if (read(report[0], detached, sizeof detached) != sizeof detached)
            return 1;
        /* Reaped: no such process. Left as a zombie it would still be there. */
        int gone = 0;
        for (int i = 0; i < 2000 && !gone; i++) {
            gone = kill(detached[0], 0) != 0 && errno == ESRCH;
            usleep(1000);
        }
        printf("detached-parent %d reaped %d\n", detached[1], gone);
        return 7;
    }
    if (!strcmp(what, "term")) {
        signal(SIGTERM, on_term);
        printf("ready\n");
        for (;;)
            pause();
    }
    if (!strcmp(what, "cores")) { /* the cores it may run on, as a mask of the first 64 */
        cpu_set_t set;
        unsigned long long mask = 0;
        if (sched_getaffinity(0, sizeof set, &set) != 0)
            return 1;
        for (int i = 0; i < 64; i++)
            if (CPU_ISSET(i, &set))
                mask |= 1ULL << i;
        printf("%llx\n", mask);
        return 0;
    }
    if (!strcmp(what, "killed"))
        raise(SIGKILL);
    if (!strcmp(what, "kernel")) { /* the stand-in chameleon-kernel: follows init */
        pid_t init = atoi(getenv("CHAMELEON_INIT"));
        while (kill(init, 0) == 0)
            usleep(5000);
        const char *p = getenv("TEST_POLITE"), *s = getenv("TEST_STUBBORN");
        int others = (p ? gone(atoi(p)) : 1) && (s ? gone(atoi(s)) : 1);
        printf("kernel outlived init, the others were gone %d\n", others);
        return 0;
    }
    if (!strcmp(what, "leftovers") || !strcmp(what, "kernelonly")) {
        char num[16], kernel[PATH_MAX];
        snprintf(kernel, sizeof kernel, "%s", getenv("TEST_KERNEL"));
        if (!strcmp(what, "leftovers")) {
            pid_t polite = fork();
            if (polite == 0) {
                signal(SIGTERM, polite_term);
                for (;;)
                    pause();
            }
            pid_t stubborn = fork();
            if (stubborn == 0) {
                signal(SIGTERM, SIG_IGN);
                for (;;)
                    pause();
            }
            snprintf(num, sizeof num, "%d", (int)polite);
            setenv("TEST_POLITE", num, 1);
            snprintf(num, sizeof num, "%d", (int)stubborn);
            setenv("TEST_STUBBORN", num, 1);
            printf("stubborn %d polite %d\n", (int)stubborn, (int)polite);
        }
        if (fork() == 0) {
            execl(kernel, kernel, "session", "kernel", (char *)NULL);
            _exit(126);
        }
        usleep(50000); /* all of them running before the command goes */
        return 5;
    }
    return 1;
}

/* Runs chameleon-init with a command; its output comes through *out. */
static pid_t start(const char *init, const char *command, const char *arg, int *out)
{
    int fds[2];
    if (pipe(fds) != 0)
        return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(fds[1], 1);
        close(fds[0]);
        close(fds[1]);
        unsetenv("CHAMELEON_INIT");
        execl(init, init, command, "session", arg, (char *)NULL);
        _exit(126);
    }
    close(fds[1]);
    *out = fds[0];
    return pid;
}

static int status_of(pid_t pid)
{
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
}

/* The cores the command ran on under init, as a mask; the line init wrote
 * about them in *said. */
static unsigned long long cores_of(const char *init, const char *self, char *said, size_t size)
{
    int err[2];
    if (pipe(err) != 0)
        return 0;
    int saved = dup(2);
    dup2(err[1], 2);
    close(err[1]);
    int out;
    pid_t pid = start(init, self, "cores", &out);
    dup2(saved, 2);
    close(saved);
    char text[64] = "";
    for (ssize_t n, len = 0; (n = read(out, text + len, sizeof text - 1 - len)) > 0;)
        len += n;
    close(out);
    status_of(pid);
    ssize_t n = read(err[0], said, size - 1);
    said[n > 0 ? n : 0] = 0;
    char *end = strchr(said, '\n');
    if (end)
        *end = 0;
    close(err[0]);
    return strtoull(text, NULL, 16);
}

/* Stand-in cpufreq files: the cores in mask have top clocks from clock(). */
static void fake_cores(const char *dir, unsigned long long allowed, long (*clock)(int nth))
{
    char path[512];
    int nth = 0;
    mkdir(dir, 0700);
    for (int i = 0; i < 64; i++) {
        if (!(allowed >> i & 1))
            continue;
        snprintf(path, sizeof path, "%s/cpu%d", dir, i);
        mkdir(path, 0700);
        snprintf(path, sizeof path, "%s/cpu%d/cpufreq", dir, i);
        mkdir(path, 0700);
        snprintf(path, sizeof path, "%s/cpu%d/cpufreq/cpuinfo_max_freq", dir, i);
        long khz = clock(nth++);
        unlink(path);
        if (khz) {
            FILE *f = fopen(path, "w");
            fprintf(f, "%ld\n", khz);
            fclose(f);
        }
    }
}

static int g_cores;
static long two_kinds(int nth) { return nth < g_cores / 2 ? 2000000 : 3000000; }
static long three_kinds(int nth) { return nth == g_cores - 1 ? 3000000 : nth < g_cores / 2 ? 2000000 : 2600000; }
static long one_kind(int nth) { (void)nth; return 2000000; }
static long one_unreadable(int nth) { return nth == 0 ? 0 : 2000000 + nth; }

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "session"))
        return session(argv[2]);
    if (argc != 2) {
        fprintf(stderr, "usage: %s PATH/chameleon-init\n", argv[0]);
        return 2;
    }
    const char *init = argv[1];
    printf("chameleon-init\n");
    setenv("CHAMELEON_CPUS", "all", 1); /* the cores are checked on their own below */

    int out;
    pid_t pid = start(init, argv[0], "detach", &out);
    char text[256] = "";
    for (ssize_t n, len = 0; (n = read(out, text + len, sizeof text - 1 - len)) > 0;)
        len += n;
    close(out);
    int named = 0, parent = 0, adopter = 0, reaped = 0;
    sscanf(text, "init %d parent %d detached-parent %d reaped %d", &named, &parent, &adopter, &reaped);
    CHECK(parent == pid, "the command runs below init (parent %d, init %d)", parent, (int)pid);
    CHECK(named == pid, "CHAMELEON_INIT names init (%d)", named);
    CHECK(adopter == pid, "a program that detached is init's child (parent %d)", adopter);
    CHECK(reaped == 1, "init reaped it when it exited");
    CHECK(status_of(pid) == 7, "the command's exit status is init's");

    pid = start(init, argv[0], "term", &out);
    char ready[8] = ""; /* the line may come in more than one piece */
    for (size_t len = 0; len < 6 && !strchr(ready, '\n');) {
        ssize_t n = read(out, ready + len, 6 - len);
        if (n <= 0)
            break;
        len += (size_t)n;
    }
    CHECK(!strcmp(ready, "ready\n"), "a second command runs");
    kill(pid, SIGINT);
    usleep(100000);
    CHECK(waitpid(pid, NULL, WNOHANG) == 0, "the terminal's interrupt leaves init to the command");
    kill(pid, SIGTERM);
    CHECK(status_of(pid) == 9, "SIGTERM for init reaches the command");
    close(out);

    pid = start(init, argv[0], "killed", &out);
    CHECK(status_of(pid) == 128 + SIGKILL, "a killed command: status 128 + the signal");
    close(out);

    /* The end: init next to a stand-in chameleon-kernel (a copy of this test). */
    char end_dir[] = "/tmp/init_end.XXXXXX", end_init[PATH_MAX], end_kernel[PATH_MAX], cmd[3 * PATH_MAX];
    if (mkdtemp(end_dir)) {
        snprintf(end_init, sizeof end_init, "%s/chameleon-init", end_dir);
        snprintf(end_kernel, sizeof end_kernel, "%s/chameleon-kernel", end_dir);
        snprintf(cmd, sizeof cmd, "cp '%s' '%s' && cp '%s' '%s'", init, end_init, argv[0], end_kernel);
        CHECK(system(cmd) == 0, "copies for the end checks");
        setenv("TEST_KERNEL", end_kernel, 1);

        double t = now();
        pid = start(end_init, argv[0], "leftovers", &out);
        int st = status_of(pid);
        double took = now() - t;
        char said[512];
        read_for(out, said, sizeof said);
        close(out);
        int stubborn = 0, polite = 0;
        char *at = strstr(said, "stubborn ");
        if (at)
            sscanf(at, "stubborn %d polite %d", &stubborn, &polite);
        CHECK(st == 5, "with programs left: still the command's exit status (%d)", st);
        CHECK(strstr(said, "polite got SIGTERM") != NULL, "a program left over gets SIGTERM when the command exits");
        CHECK(stubborn > 0 && gone(stubborn), "one ignoring SIGTERM is killed");
        CHECK(took > 4.5 && took < 8, "after about 5 s (%.1f s)", took);
        CHECK(strstr(said, "kernel outlived init, the others were gone 1") != NULL,
              "chameleon-kernel isn't stopped by init, and outlives it and the rest (%s)", said);
        if (stubborn > 0) /* what a broken init left behind */
            kill(stubborn, SIGKILL);
        if (polite > 0)
            kill(polite, SIGKILL);

        t = now();
        pid = start(end_init, argv[0], "kernelonly", &out);
        st = status_of(pid);
        took = now() - t;
        read_for(out, said, sizeof said);
        close(out);
        CHECK(st == 5 && took < 1.5, "only chameleon-kernel left: init exits at once (%.1f s)", took);
        CHECK(strstr(said, "kernel outlived init") != NULL, "and the kernel stops after it");
        unlink(end_init);
        unlink(end_kernel);
        rmdir(end_dir);
    }

    pid = start(init, "/nonexistent/command", "x", &out);
    CHECK(status_of(pid) == 127, "a command that can't run: 127");
    close(out);

    /* The cores: stand-in cpufreq files for the cores this test may use. */
    cpu_set_t set;
    unsigned long long allowed = 0, upper = 0;
    sched_getaffinity(0, sizeof set, &set);
    for (int i = 0; i < 64; i++)
        if (CPU_ISSET(i, &set)) {
            allowed |= 1ULL << i;
            g_cores++;
        }
    for (int i = 0, nth = 0; i < 64; i++)
        if (allowed >> i & 1 && nth++ >= g_cores / 2)
            upper |= 1ULL << i;
    char dir[] = "/tmp/init_test.XXXXXX", said[512];
    if (g_cores < 2 || !mkdtemp(dir)) {
        printf("  (the cores aren't checked: this machine lets the test use one core)\n");
    } else {
        unsetenv("CHAMELEON_CPUS");
        setenv("CHAMELEON_TEST_CPU_DIR", dir, 1);
        fake_cores(dir, allowed, two_kinds);
        CHECK(cores_of(init, argv[0], said, sizeof said) == upper && strstr(said, "the session runs on cores"),
              "two kinds of core: the session runs on the faster (%s)", said);
        setenv("CHAMELEON_LOG", "quiet", 1);
        CHECK(cores_of(init, argv[0], said, sizeof said) == upper && !strstr(said, "the session runs on"),
              "CHAMELEON_LOG=quiet: the same cores, not said");
        unsetenv("CHAMELEON_LOG");
        if (g_cores >= 3) {
            fake_cores(dir, allowed, three_kinds);
            CHECK(cores_of(init, argv[0], said, sizeof said) == upper, "three kinds: all but the slowest kind");
        }
        fake_cores(dir, allowed, one_kind);
        CHECK(cores_of(init, argv[0], said, sizeof said) == allowed && strstr(said, "same top clock"),
              "one kind of core: every core (%s)", said);
        fake_cores(dir, allowed, one_unreadable);
        CHECK(cores_of(init, argv[0], said, sizeof said) == allowed && strstr(said, "can't be read"),
              "a core whose clock can't be read: every core");
        fake_cores(dir, allowed, two_kinds);
        setenv("CHAMELEON_CPUS", "all", 1);
        CHECK(cores_of(init, argv[0], said, sizeof said) == allowed && !said[0], "CHAMELEON_CPUS=all: every core, nothing said");
        char list[16];
        int first = __builtin_ctzll(allowed);
        snprintf(list, sizeof list, "%d", first);
        setenv("CHAMELEON_CPUS", list, 1);
        CHECK(cores_of(init, argv[0], said, sizeof said) == 1ULL << first, "CHAMELEON_CPUS=%s: that core", list);
        setenv("CHAMELEON_CPUS", "200-201", 1);
        CHECK(cores_of(init, argv[0], said, sizeof said) == allowed && strstr(said, "names none"),
              "a list of cores Android doesn't allow: every core");
        setenv("CHAMELEON_CPUS", "fast", 1);
        CHECK(cores_of(init, argv[0], said, sizeof said) == allowed && strstr(said, "no list"),
              "CHAMELEON_CPUS that isn't a list: every core");
        for (int i = 0; i < 64; i++) {
            char path[512];
            snprintf(path, sizeof path, "%s/cpu%d/cpufreq/cpuinfo_max_freq", dir, i);
            unlink(path);
            snprintf(path, sizeof path, "%s/cpu%d/cpufreq", dir, i);
            rmdir(path);
            snprintf(path, sizeof path, "%s/cpu%d", dir, i);
            rmdir(path);
        }
        rmdir(dir);
    }

    printf(failures ? "init_test: %d FAILED\n" : "init_test: PASSED\n", failures);
    return failures ? 1 : 0;
}
