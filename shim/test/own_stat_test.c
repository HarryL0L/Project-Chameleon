/* A program looks through its own open files as Chromium does before it
 * locks a process down: every one must answer a stat. Run with libchameleon.so
 * preloaded and CHAMELEON_TEST_STAT_REFUSED naming the file given as argv[1],
 * which the library then treats as one Android refuses to stat.
 * argv[2] "refused": the refusal is expected to be left (CHAMELEON_OWN_FILES=refuse). */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failed;

static void check(int ok, const char *what)
{
    printf("  %s: %s\n", ok ? "ok" : "FAIL", what);
    failed += !ok;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return 2;
    int want_refused = argc > 2 && strcmp(argv[2], "refused") == 0;
    int file = open(argv[1], O_WRONLY | O_CREAT, 0600), other = open("/dev/null", O_WRONLY);
    int proc = open("/proc", O_DIRECTORY | O_RDONLY);
    int fds = openat(proc, "self/fd/", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    DIR *dir = fdopendir(fds);
    struct dirent *de;
    struct stat st;
    char path[64];
    int all = 1, seen = 0, dirs = 0, refused = 0, made = 0;
    printf("== a program's own open files%s\n", want_refused ? " (answers switched off)" : "");
    if (file < 0 || other < 0 || !dir)
        return 2;
    while ((de = readdir(dir))) {
        if (de->d_name[0] == '.')
            continue;
        int r = fstatat(fds, de->d_name, &st, 0);
        seen++;
        if (r != 0) {
            all = 0;
            refused += errno == EACCES && atoi(de->d_name) == file;
        } else if (S_ISDIR(st.st_mode)) {
            dirs++;
        } else if (atoi(de->d_name) == file) {
            made = st.st_ino == 0; /* the library's answer has no inode number */
        }
    }
    if (want_refused) {
        check(refused == 1 && !all, "the refused file stays refused, with EACCES");
        return failed != 0;
    }
    check(all && seen >= 5, "every open file answers a stat through /proc/self/fd");
    check(made, "the refused file's answer in that walk is the one made here");
    check(dirs == 2, "only the two directories opened here are directories");
    snprintf(path, sizeof path, "/proc/self/fd/%d", file);
    check(stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_ino == 0 && st.st_uid == getuid(), "by its /proc/self/fd name: a regular file");
    snprintf(path, sizeof path, "/proc/%d/fd/%d", (int)getpid(), file);
    check(stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_ino == 0, "by its /proc/PID/fd name");
    check(fstat(file, &st) == 0 && S_ISREG(st.st_mode) && st.st_ino == 0, "by fstat");
    check(fstat(other, &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev != 0, "another file keeps its real answer");
    check(fstatat(fds, de ? "x" : "999999", &st, 0) != 0 && errno == ENOENT, "a file that isn't open: ENOENT as before");
    check(lstat(path, &st) == 0 && S_ISLNK(st.st_mode), "the /proc link itself is still a link");
    return failed != 0;
}
