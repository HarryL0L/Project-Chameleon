/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * chameleon-init COMMAND [ARG...]: the session's init.
 *
 * Runs the command and adopts every process below it whose parent exits: a
 * daemon that detaches, a service the session bus starts. On a Linux system
 * init does that, and `systemd --user` for a desktop session, by the same
 * means (PR_SET_CHILD_SUBREAPER). Without it such a process becomes a child
 * of Android's init, and some phones' process cleaners kill those (ColorOS:
 * "orphan process"): chameleon-kernel, the portals, the sound server.
 *
 * It reaps what it adopted, passes SIGTERM and SIGHUP on to the command and
 * exits with the command's status. When the command has exited it stops what
 * is left below it, as systemd stops a session's units: SIGTERM, a few
 * seconds to finish, SIGKILL for what is still there. chameleon-kernel is
 * left alone: it follows init and stops last, as a machine's GPU outlives the
 * desktop on it, so a compositor still shutting down keeps its card.
 *
 * Before the command starts it puts the session on the phone's faster cores:
 * those whose top clock (cpufreq's cpuinfo_max_freq) is above the slowest
 * kind's, among the cores Android allows. Every program of the session
 * inherits that. Android runs work that comes in short bursts, as a desktop
 * does, on the slow cores at a low clock; on the fast ones a frame's work is
 * done sooner. CHAMELEON_CPUS=all leaves the session on every core, a list
 * such as CHAMELEON_CPUS=4-7 names the cores.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pid_t g_command;

/* Reads a core list such as "0-3,6" into *set; 0 if it isn't one. */
static int parse_cores(const char *text, cpu_set_t *set)
{
    CPU_ZERO(set);
    while (*text) {
        char *end;
        long a = strtol(text, &end, 10), b = a;
        if (end == text || a < 0)
            return 0;
        if (*end == '-') {
            text = end + 1;
            b = strtol(text, &end, 10);
            if (end == text || b < a)
                return 0;
        }
        if (b >= CPU_SETSIZE)
            return 0;
        for (long i = a; i <= b; i++)
            CPU_SET(i, set);
        if (*end == ',')
            end++;
        else if (*end)
            return 0;
        text = end;
    }
    return CPU_COUNT(set) > 0;
}

/* Writes a set as a core list such as "4-7". */
static void core_list(const cpu_set_t *set, char *out, size_t size)
{
    size_t len = 0;
    out[0] = 0;
    for (int i = 0; i < CPU_SETSIZE; i++) {
        if (!CPU_ISSET(i, set))
            continue;
        int j = i;
        while (j + 1 < CPU_SETSIZE && CPU_ISSET(j + 1, set))
            j++;
        int n = j > i ? snprintf(out + len, size - len, "%s%d-%d", len ? "," : "", i, j)
                      : snprintf(out + len, size - len, "%s%d", len ? "," : "", i);
        if (n < 0 || (size_t)n >= size - len)
            return;
        len += (size_t)n;
        i = j;
    }
}

/* A core's top clock in kHz, 0 if it can't be read. */
static long top_clock(const char *dir, int core)
{
    char path[256];
    snprintf(path, sizeof path, "%s/cpu%d/cpufreq/cpuinfo_max_freq", dir, core);
    FILE *f = fopen(path, "re");
    long khz = 0;
    if (f) {
        if (fscanf(f, "%ld", &khz) != 1)
            khz = 0;
        fclose(f);
    }
    return khz;
}

static void pick_cores(void)
{
    const char *asked = getenv("CHAMELEON_CPUS");
    if (asked && !strcmp(asked, "all"))
        return;
    cpu_set_t allowed, chosen;
    if (sched_getaffinity(0, sizeof allowed, &allowed) != 0) {
        fprintf(stderr, "chameleon: init: the session stays on every core: can't read which ones Android allows: %s\n", strerror(errno));
        return;
    }
    const char *why = "";
    if (asked && *asked) {
        if (!parse_cores(asked, &chosen)) {
            fprintf(stderr, "chameleon: init: CHAMELEON_CPUS=%s is no list of cores (such as 4-7); the session stays on every core\n", asked);
            return;
        }
        why = ", as CHAMELEON_CPUS says";
    } else {
        /* A test names stand-in files; on a phone it is the kernel's. */
        const char *dir = getenv("CHAMELEON_TEST_CPU_DIR");
        if (!dir)
            dir = "/sys/devices/system/cpu";
        long clock[CPU_SETSIZE] = {0}, slowest = 0;
        for (int i = 0; i < CPU_SETSIZE; i++) {
            if (!CPU_ISSET(i, &allowed))
                continue;
            if (!(clock[i] = top_clock(dir, i))) {
                fprintf(stderr, "chameleon: init: the session stays on every core: core %d's top clock can't be read\n", i);
                return;
            }
            if (!slowest || clock[i] < slowest)
                slowest = clock[i];
        }
        CPU_ZERO(&chosen);
        for (int i = 0; i < CPU_SETSIZE; i++)
            if (CPU_ISSET(i, &allowed) && clock[i] > slowest)
                CPU_SET(i, &chosen);
        if (!CPU_COUNT(&chosen)) {
            fprintf(stderr, "chameleon: init: the session stays on every core: they all have the same top clock\n");
            return;
        }
        why = " (the faster kinds; CHAMELEON_CPUS=all for every core)";
    }
    CPU_AND(&chosen, &chosen, &allowed);
    char list[256];
    if (!CPU_COUNT(&chosen)) {
        core_list(&allowed, list, sizeof list);
        fprintf(stderr, "chameleon: init: CHAMELEON_CPUS=%s names none of the cores Android allows (%s); the session stays on every core\n", asked, list);
        return;
    }
    core_list(&chosen, list, sizeof list);
    const char *log = getenv("CHAMELEON_LOG");
    if (sched_setaffinity(0, sizeof chosen, &chosen) != 0)
        fprintf(stderr, "chameleon: init: the session stays on every core: can't put it on cores %s: %s\n", list, strerror(errno));
    else if (!log || strcmp(log, "quiet") != 0 || getenv("CHAMELEON_DEBUG_LOG")) /* as cham_info() */
        fprintf(stderr, "chameleon: the session runs on cores %s%s\n", list, why);
}

static void pass_on(int sig)
{
    if (g_command > 0)
        kill(g_command, sig);
}

/* How long what is left gets to finish after SIGTERM. */
#define STOP_SECONDS 5

struct proc {
    pid_t pid, parent;
    int zombie;
};

/* Every process now, with its parent; *count of them, NULL if /proc can't
 * be read. */
static struct proc *processes(size_t *count)
{
    DIR *d = opendir("/proc");
    if (!d)
        return NULL;
    struct proc *all = NULL;
    size_t n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        char *end;
        long pid = strtol(e->d_name, &end, 10);
        if (*end || pid <= 0)
            continue;
        char path[64], text[512];
        snprintf(path, sizeof path, "/proc/%ld/stat", pid);
        FILE *f = fopen(path, "re");
        if (!f)
            continue;
        size_t len = fread(text, 1, sizeof text - 1, f);
        fclose(f);
        text[len] = 0;
        /* "pid (name) state parent ...": the name may hold anything. */
        char *close = strrchr(text, ')'), state;
        int parent;
        if (!close || sscanf(close + 1, " %c %d", &state, &parent) != 2)
            continue;
        if (n == cap) {
            struct proc *more = realloc(all, (cap = cap ? cap * 2 : 256) * sizeof *all);
            if (!more)
                break;
            all = more;
        }
        all[n++] = (struct proc){(pid_t)pid, parent, state == 'Z'};
    }
    closedir(d);
    *count = n;
    return all ? all : calloc(1, sizeof *all);
}

/* chameleon-kernel next to this program. */
static char g_kernel[PATH_MAX];

static int is_kernel(pid_t pid)
{
    char path[64], exe[PATH_MAX];
    snprintf(path, sizeof path, "/proc/%d/exe", (int)pid);
    ssize_t n = readlink(path, exe, sizeof exe - 1);
    if (n <= 0)
        return 0;
    exe[n] = 0;
    return g_kernel[0] && !strcmp(exe, g_kernel);
}

/* Sends sig to every live process below init but chameleon-kernel; how many. */
static int signal_left(int sig)
{
    size_t n;
    struct proc *all = processes(&n);
    if (!all)
        return 0;
    pid_t self = getpid();
    /* Below init: its parent is init or below it. Marked pass by pass. */
    char *below = calloc(n ? n : 1, 1);
    for (int changed = 1; below && changed;) {
        changed = 0;
        for (size_t i = 0; i < n; i++) {
            if (below[i])
                continue;
            int mine = all[i].parent == self;
            for (size_t j = 0; !mine && j < n; j++)
                mine = below[j] && all[j].pid == all[i].parent;
            if (mine)
                below[i] = changed = 1;
        }
    }
    int count = 0;
    for (size_t i = 0; below && i < n; i++)
        if (below[i] && !all[i].zombie && !is_kernel(all[i].pid) && kill(all[i].pid, sig) == 0)
            count++;
    free(below);
    free(all);
    return count;
}

static void reap(void)
{
    while (waitpid(-1, NULL, WNOHANG) > 0)
        ;
}

/* What is left once the command exited: asked to stop, then stopped. */
static void stop_left(void)
{
    ssize_t n = readlink("/proc/self/exe", g_kernel, sizeof g_kernel - 1);
    char *slash = n > 0 ? memrchr(g_kernel, '/', (size_t)n) : NULL;
    if (slash && (size_t)(slash - g_kernel) + sizeof "/chameleon-kernel" <= sizeof g_kernel)
        strcpy(slash + 1, "chameleon-kernel");
    else
        g_kernel[0] = 0;

    reap();
    if (!signal_left(SIGTERM))
        return;
    struct timespec tick = {0, 100 * 1000 * 1000};
    for (int i = 0; i < STOP_SECONDS * 10; i++) {
        nanosleep(&tick, NULL);
        reap();
        if (!signal_left(0))
            return;
    }
    int killed = signal_left(SIGKILL);
    fprintf(stderr, "chameleon: init: %d program%s of the session didn't stop within %d s of SIGTERM; killed\n",
            killed, killed == 1 ? "" : "s", STOP_SECONDS);
    for (int i = 0; i < 10 && signal_left(0); i++) {
        nanosleep(&tick, NULL);
        reap();
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s COMMAND [ARG...]\n", argv[0]);
        return 2;
    }
    /* The launcher runs through here once: it finds its init by this. */
    char self[16];
    snprintf(self, sizeof self, "%d", (int)getpid());
    setenv("CHAMELEON_INIT", self, 1);

    /* Held back until the command's pid is known and the handlers are set. */
    sigset_t passed, before;
    sigemptyset(&passed);
    sigaddset(&passed, SIGTERM);
    sigaddset(&passed, SIGHUP);
    sigaddset(&passed, SIGINT); /* and the terminal's, until init ignores them */
    sigaddset(&passed, SIGQUIT);
    sigprocmask(SIG_BLOCK, &passed, &before);

    pick_cores(); /* before the fork: the command and all below it inherit it */

    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0)
        fprintf(stderr, "chameleon: init: can't adopt the session's detached programs: %s\n", strerror(errno));
    else if ((g_command = fork()) < 0)
        fprintf(stderr, "chameleon: init: fork: %s\n", strerror(errno));
    if (g_command <= 0) { /* the command; in this process when there is nothing to stay for */
        sigprocmask(SIG_SETMASK, &before, NULL);
        execvp(argv[1], argv + 1);
        fprintf(stderr, "chameleon: init: %s: %s\n", argv[1], strerror(errno));
        _exit(127);
    }

    struct sigaction pass = {.sa_handler = pass_on};
    sigaction(SIGTERM, &pass, NULL);
    sigaction(SIGHUP, &pass, NULL);
    /* The terminal's ^C and ^\ reach the command by themselves; init waits for
     * it. One that came while they were held is dropped here. */
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    sigprocmask(SIG_SETMASK, &before, NULL);

    for (;;) {
        int status;
        pid_t pid = waitpid(-1, &status, 0);
        if (pid < 0 && errno != EINTR)
            return 1;
        if (pid == g_command) {
            g_command = 0;
            stop_left();
            return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        }
    }
}
