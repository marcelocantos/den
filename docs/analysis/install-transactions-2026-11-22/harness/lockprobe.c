// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0
//
// Facts the T94 design depends on, measured on this host:
//  1. F_GETLK on a file another process holds with flock(): what is reported?
//  2. F_GETLK on a file another process holds with fcntl(F_SETLK): l_pid?
//  3. Is an fcntl lock held by a child after fork, once the parent exits?
//  4. Does closing a second descriptor of the file drop the fcntl lock?
//  5. Does flock() conflict with an fcntl lock on the same file?
//  6. Is the process start time readable for another pid (proc_pidinfo)?
// Usage: lockprobe <dir>

#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/proc_info.h>
#include <sys/wait.h>
#include <unistd.h>

static char dir[1024];

static void path(char* out, const char* name) { snprintf(out, 1100, "%s/%s", dir, name); }

static struct flock probe(const char* file) {
    struct flock fl = {0};
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    int fd = open(file, O_RDWR | O_CREAT, 0600);
    if (fcntl(fd, F_GETLK, &fl) != 0)
        fl.l_type = -2;
    close(fd);
    return fl;
}

static void report(const char* what, struct flock fl) {
    printf("%s: %s", what,
           fl.l_type == F_UNLCK   ? "unlocked"
           : fl.l_type == F_WRLCK ? "write-locked"
           : fl.l_type == F_RDLCK ? "read-locked"
                                  : "F_GETLK failed");
    if (fl.l_type == F_WRLCK || fl.l_type == F_RDLCK)
        printf(" l_pid=%d", (int)fl.l_pid);
    printf("\n");
}

static int setlk(int fd) {
    struct flock fl = {0};
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    return fcntl(fd, F_SETLK, &fl);
}

int main(int argc, char** argv) {
    if (argc < 2)
        return 2;
    strncpy(dir, argv[1], sizeof dir - 1);
    char a[1100], b[1100];
    int ready[2];

    // 1. flock holder seen through F_GETLK.
    path(a, "flock-held");
    pipe(ready);
    pid_t h = fork();
    if (h == 0) {
        int fd = open(a, O_RDWR | O_CREAT, 0600);
        flock(fd, LOCK_EX);
        write(ready[1], "x", 1);
        pause();
        _exit(0);
    }
    char c;
    read(ready[0], &c, 1);
    printf("holder pid %d\n", (int)h);
    report("1 F_GETLK on a flock-held file", probe(a));
    // 5. fcntl lock attempt on a flock-held file.
    {
        int fd = open(a, O_RDWR);
        int r = setlk(fd);
        printf("5 fcntl F_SETLK on a flock-held file: %s\n", r == 0 ? "granted" : strerror(errno));
        close(fd);
    }
    kill(h, SIGKILL);
    waitpid(h, NULL, 0);

    // 2. fcntl holder pid.
    path(b, "fcntl-held");
    pipe(ready);
    h = fork();
    if (h == 0) {
        int fd = open(b, O_RDWR | O_CREAT, 0600);
        setlk(fd);
        write(ready[1], "x", 1);
        pause();
        _exit(0);
    }
    read(ready[0], &c, 1);
    printf("holder pid %d\n", (int)h);
    report("2 F_GETLK on an fcntl-held file", probe(b));
    {
        int fd = open(b, O_RDWR);
        int r = flock(fd, LOCK_EX | LOCK_NB);
        printf("5b flock on an fcntl-held file: %s\n", r == 0 ? "granted" : strerror(errno));
        close(fd);
    }
    // 6. start time of another process.
    {
        struct proc_bsdinfo info;
        int n = proc_pidinfo(h, PROC_PIDTBSDINFO, 0, &info, sizeof info);
        printf("6 proc_pidinfo start time of %d: %s %llu.%06llu\n", (int)h,
               n == (int)sizeof info ? "ok" : "failed", (unsigned long long)info.pbi_start_tvsec,
               (unsigned long long)info.pbi_start_tvusec);
    }
    kill(h, SIGKILL);
    waitpid(h, NULL, 0);
    report("2b after the holder died", probe(b));

    // 3. fork inheritance: parent takes the lock, forks a child that keeps
    // running, then the parent exits.
    pipe(ready);
    pid_t mid = fork();
    if (mid == 0) {
        int fd = open(b, O_RDWR | O_CREAT, 0600);
        setlk(fd);
        pid_t kid = fork();
        if (kid == 0) {
            write(ready[1], "x", 1);
            sleep(5);
            _exit(0);
        }
        char k2;
        read(ready[0], &k2, 1); // wait for the child
        _exit(0);               // parent exits; the child keeps the fd
    }
    waitpid(mid, NULL, 0);
    usleep(100000);
    report("3 F_GETLK after the locking parent exited, child alive with the fd", probe(b));

    // 4. A second descriptor closed by the holder.
    pipe(ready);
    int go[2];
    pipe(go);
    h = fork();
    if (h == 0) {
        int fd = open(b, O_RDWR | O_CREAT, 0600);
        setlk(fd);
        write(ready[1], "x", 1);
        char g;
        read(go[0], &g, 1);
        int fd2 = open(b, O_RDONLY);
        close(fd2);
        write(ready[1], "y", 1);
        pause();
        _exit(0);
    }
    read(ready[0], &c, 1);
    report("4 F_GETLK while held", probe(b));
    write(go[1], "g", 1);
    read(ready[0], &c, 1);
    report("4 F_GETLK after the holder opened and closed a second fd", probe(b));
    kill(h, SIGKILL);
    waitpid(h, NULL, 0);
    return 0;
}
