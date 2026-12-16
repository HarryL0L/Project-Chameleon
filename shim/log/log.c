/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * chameleon-log FILE [BYTES]: the recorder of `chameleon --debug-log`.
 *
 * Copies what it reads (everything the session's programs print) to its
 * output unchanged and to FILE with the time since it started in front of
 * each line. FILE stays under BYTES (28 MiB if not given): once it would
 * grow past that, the start of the session and the most recent part are
 * kept and the middle is left out, with a line saying how much.
 *
 * It ends the file when its input ends or, two seconds after SIGTERM (the
 * launcher's, when the session's command has ended: the service's last lines
 * still come), says where the file is, and then only passes on what programs
 * that outlive the session still print.
 *
 * While it runs the recent part is in FILE.0 and FILE.1 next to FILE.
 *
 * The "frame time:" lines the session's windows print every few seconds
 * (shim/vendor/window.c) are added up as they pass, and the file ends with
 * where each program's frames spent their time over the whole session.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_term;
static void on_term(int sig) { (void)sig; g_term = 1; }

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void write_all(int fd, const char *data, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, data, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return; /* a closed terminal or a full disk: the rest still goes on */
        data += w;
        n -= (size_t)w;
    }
}

static char g_head[4096], g_older[4100], g_newer[4100];
static uint64_t g_head_max, g_part_max; /* the start's size; each of the two recent parts' */
static uint64_t g_head_size, g_part_size, g_older_size, g_left_out;
static int g_file = -1, g_part = -1;

/* One whole line, with its time, into the file. */
static void record(const char *line, size_t n)
{
    if (g_part < 0 && g_head_size + n <= g_head_max) {
        write_all(g_file, line, n);
        g_head_size += n;
        return;
    }
    if (g_part >= 0 && g_part_size + n > g_part_max) { /* the older part goes, this one becomes it */
        g_left_out += g_older_size;
        close(g_part);
        g_part = -1;
        rename(g_newer, g_older);
        g_older_size = g_part_size;
    }
    if (g_part < 0) {
        g_part = open(g_newer, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        g_part_size = 0;
        if (g_part < 0)
            return;
    }
    write_all(g_part, line, n);
    g_part_size += n;
}

/* ---- where the time went ----
 *
 * A line reads "... frame time: PROGRAM[PID], WHAT SHOWS IT, WxH: N frames
 * in S s (...); ms a frame, average/most: PART A/M; PART A/M; ...". */
#define FT_MARK "chameleon: frame time: "
#define FW_MARK "chameleon: frame whys: "
enum { FT_KEYS = 48, FT_PARTS = 12, FT_WHYS = 14 };
static struct ft {
    char key[112];
    double frames, secs;
    int parts;
    struct {
        char name[56];
        double ms, most; /* ms: in all frames together */
    } part[FT_PARTS];
    int whys;
    struct {
        char text[128];
        double times;
    } why[FT_WHYS];
} g_ft[FT_KEYS];
static int g_fts;

/* "... call time: PROGRAM[PID]: GL and EGL calls took T ms of S s: CALL T ms
 * in N (at most M, K of 5 ms or more); ..." */
#define CT_MARK "chameleon: call time: "
enum { CT_KEYS = 48, CT_CALLS = 24 };
static struct ct {
    char key[48];
    double ms, secs;
    int calls;
    struct {
        char name[48];
        double ms, n, most, slow;
    } call[CT_CALLS];
} g_ct[CT_KEYS];
static int g_cts;

static void call_time_note(char *p)
{
    char *end = strstr(p, ": ");
    double ms, secs;
    if (!end || end - p >= (long)sizeof g_ct[0].key || sscanf(end, ": GL and EGL calls took %lf ms of %lf s:", &ms, &secs) != 2)
        return;
    int k = 0;
    while (k < g_cts && (strlen(g_ct[k].key) != (size_t)(end - p) || memcmp(g_ct[k].key, p, (size_t)(end - p))))
        k++;
    if (k == CT_KEYS)
        return;
    struct ct *t = &g_ct[k];
    if (k == g_cts) {
        memcpy(t->key, p, (size_t)(end - p));
        g_cts++;
    }
    t->ms += ms;
    t->secs += secs;
    p = strstr(end + 2, " s:");
    p = p ? p + 3 : "";
    while (*p) {
        while (*p == ' ' || *p == ';')
            p++;
        char name[48];
        double cms, n, most, slow;
        if (sscanf(p, "%47s %lf ms in %lf (at most %lf, %lf of", name, &cms, &n, &most, &slow) != 5)
            break;
        int i = 0;
        while (i < t->calls && strcmp(t->call[i].name, name))
            i++;
        if (i < CT_CALLS) {
            if (i == t->calls)
                strcpy(t->call[t->calls++].name, name);
            t->call[i].ms += cms;
            t->call[i].n += n;
            t->call[i].slow += slow;
            if (most > t->call[i].most)
                t->call[i].most = most;
        }
        p += strcspn(p, ";\n");
    }
}

static void call_time_sum(void)
{
    char line[400];
    for (int k = 0; k < g_cts; k++) {
        struct ct *t = &g_ct[k];
        int n = snprintf(line, sizeof line,
                         "chameleon: what the GL and EGL calls took: %s: %.0f ms of the %.1f s they were counted in\n",
                         t->key, t->ms, t->secs);
        write_all(g_file, line, (size_t)n);
        write_all(1, line, (size_t)n);
        for (int j = 0; j < 8; j++) { /* the eight that took the most */
            int top = -1;
            for (int i = 0; i < t->calls; i++)
                if (t->call[i].ms > 0 && (top < 0 || t->call[i].ms > t->call[top].ms))
                    top = i;
            if (top < 0)
                break;
            n = snprintf(line, sizeof line, "chameleon:   %8.0f ms  %s, %.0f calls (at most %.1f ms, %.0f of 5 ms or more)\n",
                         t->call[top].ms, t->call[top].name, t->call[top].n, t->call[top].most, t->call[top].slow);
            write_all(g_file, line, (size_t)n);
            write_all(1, line, (size_t)n);
            t->call[top].ms = 0;
        }
    }
}

/* "... frame whys: PROGRAM[PID], WHAT SHOWS IT: N times WHY; N times WHY" */
static void frame_why_note(char *p)
{
    char *end = strstr(p, ": ");
    if (!end)
        return;
    int k = 0;
    while (k < g_fts && (strlen(g_ft[k].key) != (size_t)(end - p) || memcmp(g_ft[k].key, p, (size_t)(end - p))))
        k++;
    if (k == g_fts) /* its times come first */
        return;
    struct ft *t = &g_ft[k];
    p = end + 1;
    while (*p) {
        while (*p == ' ' || *p == ';')
            p++;
        double times;
        int skip = 0;
        if (sscanf(p, "%lf times %n", &times, &skip) != 1 || !skip)
            break;
        p += skip;
        size_t len = strcspn(p, ";\n");
        int i = 0;
        while (i < t->whys && (strlen(t->why[i].text) != len || memcmp(t->why[i].text, p, len)))
            i++;
        if (i < FT_WHYS && len < sizeof t->why[0].text) {
            if (i == t->whys) {
                memcpy(t->why[i].text, p, len);
                t->whys++;
            }
            t->why[i].times += times;
        }
        p += len;
    }
}

static void frame_time_note(char *line)
{
    char *p = strstr(line, FT_MARK);
    if (!p) {
        if ((p = strstr(line, FW_MARK)))
            frame_why_note(p + strlen(FW_MARK));
        else if ((p = strstr(line, CT_MARK)))
            call_time_note(p + strlen(CT_MARK));
        return;
    }
    p += strlen(FT_MARK);
    char *kind = strstr(p, ", "), *size = kind ? strstr(kind + 2, ", ") : NULL;
    char *counts = size ? strstr(size, ": ") : NULL, *parts = counts ? strstr(counts, "average/most:") : NULL;
    double frames, secs;
    if (!parts || size - p >= (long)sizeof g_ft[0].key || sscanf(counts, ": %lf frames in %lf s", &frames, &secs) != 2 ||
        frames <= 0)
        return;
    int k = 0;
    while (k < g_fts && (strlen(g_ft[k].key) != (size_t)(size - p) || memcmp(g_ft[k].key, p, (size_t)(size - p))))
        k++;
    if (k == FT_KEYS)
        return;
    struct ft *t = &g_ft[k];
    if (k == g_fts) {
        memcpy(t->key, p, (size_t)(size - p));
        g_fts++;
    }
    t->frames += frames;
    t->secs += secs;
    p = parts + strlen("average/most:");
    while (*p) {
        while (*p == ' ' || *p == ';')
            p++;
        char *end = p + strcspn(p, ";\n"), *num = end;
        while (num > p && num[-1] != ' ')
            num--;
        double avg, most;
        if (num == p || sscanf(num, "%lf/%lf", &avg, &most) != 2)
            break;
        size_t len = (size_t)(num - 1 - p);
        int i = 0;
        while (i < t->parts && (strlen(t->part[i].name) != len || memcmp(t->part[i].name, p, len)))
            i++;
        if (i < FT_PARTS && len < sizeof t->part[0].name) {
            if (i == t->parts) {
                memcpy(t->part[i].name, p, len);
                t->parts++;
            }
            t->part[i].ms += avg * frames;
            if (most > t->part[i].most)
                t->part[i].most = most;
        }
        p = end;
    }
}

static void frame_time_sum(void)
{
    char line[400];
    for (int k = 0; k < g_fts; k++) {
        struct ft *t = &g_ft[k];
        double all = 0;
        int top = 0;
        for (int i = 0; i < t->parts; i++) {
            all += t->part[i].ms;
            if (t->part[i].ms > t->part[top].ms)
                top = i;
        }
        int n = snprintf(line, sizeof line,
                         "chameleon: where the time went: %s: %.0f frames in %.1f s (%.1f a second), %.3f ms a frame\n",
                         t->key, t->frames, t->secs, t->secs > 0 ? t->frames / t->secs : 0, all / t->frames);
        write_all(g_file, line, (size_t)n);
        write_all(1, line, (size_t)n);
        for (int i = 0; i < t->parts; i++) {
            if (t->part[i].ms / t->frames < 0.0005)
                continue;
            n = snprintf(line, sizeof line, "chameleon:   %8.3f ms  %s (at most %.1f)%s\n", t->part[i].ms / t->frames,
                         t->part[i].name, t->part[i].most, i == top ? "  <- most of it" : "");
            write_all(g_file, line, (size_t)n);
            write_all(1, line, (size_t)n);
        }
        for (int i = 0; i < t->whys; i++) {
            n = snprintf(line, sizeof line, "chameleon:   why: %.0f times %s\n", t->why[i].times, t->why[i].text);
            write_all(g_file, line, (size_t)n);
            write_all(1, line, (size_t)n);
        }
    }
}

static void append(const char *path)
{
    char buf[65536];
    ssize_t n;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    while ((n = read(fd, buf, sizeof buf)) > 0)
        write_all(g_file, buf, (size_t)n);
    close(fd);
    unlink(path);
}

static void finish(void)
{
    char line[160];
    if (g_part >= 0) {
        close(g_part);
        if (g_left_out) {
            int n = snprintf(line, sizeof line,
                             "[...] %llu bytes of the session are left out here, to keep this file small\n",
                             (unsigned long long)g_left_out);
            write_all(g_file, line, (size_t)n);
        }
        if (g_older_size)
            append(g_older);
        append(g_newer);
    }
    frame_time_sum();
    call_time_sum();
    off_t size = lseek(g_file, 0, SEEK_END);
    close(g_file);
    char say[4400];
    int n = snprintf(say, sizeof say,
                     "chameleon: the debug log is %s (%.1f %s). Read it before sharing it: it holds everything "
                     "the session's programs printed.\n",
                     g_head, size < 1048576 ? (double)size / 1024.0 : (double)size / 1048576.0,
                     size < 1048576 ? "KiB" : "MiB");
    write_all(1, say, (size_t)n);
}

int main(int argc, char **argv)
{
    if (argc < 2 || strlen(argv[1]) >= sizeof g_head) {
        fprintf(stderr, "usage: %s FILE [BYTES]\n", argv[0]);
        return 2;
    }
    uint64_t max = argc > 2 ? strtoull(argv[2], NULL, 10) : 28ull << 20;
    g_head_max = max / 7;
    g_part_max = max * 3 / 7 - 128; /* less the line that says what is left out */
    snprintf(g_head, sizeof g_head, "%s", argv[1]);
    snprintf(g_older, sizeof g_older, "%s.0", argv[1]);
    snprintf(g_newer, sizeof g_newer, "%s.1", argv[1]);
    g_file = open(g_head, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (g_file < 0) {
        fprintf(stderr, "chameleon: cannot write the debug log %s: %s\n", g_head, strerror(errno));
        /* the session still runs: pass its output on */
    }
    /* The terminal's ^C and its closing are for the session; this ends with it. */
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction term = {.sa_handler = on_term};
    sigaction(SIGTERM, &term, NULL);

    double start = now(), stop_at = 0;
    static char in[65536], line[4096 + 34];
    size_t len = 0;       /* of the line being gathered, after its time */
    int stamp = 0;        /* the time's length at the line's start */
    int recording = g_file >= 0;
    for (;;) {
        if (recording && g_term && !stop_at)
            stop_at = now() + 2;
        if (recording && stop_at && now() >= stop_at)
            break;
        struct pollfd p = {0, POLLIN, 0};
        if (poll(&p, 1, recording ? 200 : -1) <= 0)
            continue;
        ssize_t n = read(0, in, sizeof in);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        write_all(1, in, (size_t)n);
        if (!recording)
            continue;
        for (ssize_t i = 0; i < n; i++) {
            if (!stamp)
                stamp = snprintf(line, sizeof line, "[%9.3f] ", now() - start);
            line[stamp + len++] = in[i];
            if (in[i] == '\n' || len == 4096) { /* a longer line goes on as a next one */
                if (in[i] != '\n')
                    line[stamp + len++] = '\n';
                record(line, (size_t)stamp + len);
                line[stamp + len] = 0;
                frame_time_note(line + stamp);
                len = 0;
                stamp = 0;
            }
        }
    }
    if (!recording)
        return 0;
    if (len) {
        line[stamp + len++] = '\n';
        record(line, (size_t)stamp + len);
    }
    finish();
    /* Programs that outlive the session keep the pipe: their lines still
     * reach the terminal, from a process nobody waits for. */
    if (fork() != 0)
        return 0;
    ssize_t n;
    while ((n = read(0, in, sizeof in)) > 0 || (n < 0 && errno == EINTR))
        if (n > 0)
            write_all(1, in, (size_t)n);
    return 0;
}
