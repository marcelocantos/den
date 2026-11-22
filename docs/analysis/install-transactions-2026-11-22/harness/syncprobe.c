// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0
//
// What the T104 design costs and which calls it can use, on this host:
// return codes of fsync / F_FULLFSYNC / F_BARRIERFSYNC on a file and on a
// directory, and the time of the durable-replace sequence
//   write tmp; sync tmp; rename; sync dir
// with each primitive, plus "fsync every file, then one F_FULLFSYNC" for a
// keg-sized tree. It cannot show durability itself (that needs a power cut).
// Usage: syncprobe <dir> [files-per-keg]

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static const char* rc(int r) { return r == 0 ? "ok" : strerror(errno); }

enum Mode { NONE, FSYNC, FULL, BARRIER };
static const char* names[] = {"no sync", "fsync", "F_FULLFSYNC", "F_BARRIERFSYNC"};

static int do_sync(int fd, enum Mode m) {
    switch (m) {
    case NONE:
        return 0;
    case FSYNC:
        return fsync(fd);
    case FULL:
        return fcntl(fd, F_FULLFSYNC);
    case BARRIER:
        return fcntl(fd, F_BARRIERFSYNC);
    }
    return -1;
}

int main(int argc, char** argv) {
    if (argc < 2)
        return 2;
    const char* dir = argv[1];
    int nfiles = argc > 2 ? atoi(argv[2]) : 500;
    char path[2048], tmp[2048];
    mkdir(dir, 0755);

    snprintf(path, sizeof path, "%s/probe", dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    write(fd, "x", 1);
    printf("file fsync: %s\n", rc(fsync(fd)));
    printf("file F_FULLFSYNC: %s\n", rc(fcntl(fd, F_FULLFSYNC)));
    printf("file F_BARRIERFSYNC: %s\n", rc(fcntl(fd, F_BARRIERFSYNC)));
    close(fd);
    int dfd = open(dir, O_RDONLY);
    printf("dir fsync: %s\n", rc(fsync(dfd)));
    printf("dir F_FULLFSYNC: %s\n", rc(fcntl(dfd, F_FULLFSYNC)));
    printf("dir F_BARRIERFSYNC: %s\n", rc(fcntl(dfd, F_BARRIERFSYNC)));

    char body[4096];
    memset(body, 'a', sizeof body);
    const int reps = 40;
    for (int m = NONE; m <= BARRIER; ++m) {
        double t0 = now();
        for (int i = 0; i < reps; ++i) {
            snprintf(path, sizeof path, "%s/state.json", dir);
            snprintf(tmp, sizeof tmp, "%s/state.json.tmp", dir);
            int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            write(f, body, sizeof body);
            do_sync(f, (enum Mode)m);
            close(f);
            rename(tmp, path);
            do_sync(dfd, (enum Mode)m);
        }
        printf("replace 4 KiB state file, %s twice: %.2f ms each\n", names[m],
               (now() - t0) * 1000 / reps);
    }

    // A keg: nfiles files of 16 KiB.
    char kdir[2048];
    snprintf(kdir, sizeof kdir, "%s/keg", dir);
    mkdir(kdir, 0755);
    char big[16384];
    memset(big, 'b', sizeof big);
    for (int pass = 0; pass < 3; ++pass) {
        double t0 = now();
        for (int i = 0; i < nfiles; ++i) {
            snprintf(path, sizeof path, "%s/f%d", kdir, i);
            int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            write(f, big, sizeof big);
            if (pass == 1)
                fsync(f);
            if (pass == 2)
                fcntl(f, F_FULLFSYNC);
            close(f);
        }
        if (pass == 1) {
            int k = open(kdir, O_RDONLY);
            fcntl(k, F_FULLFSYNC);
            close(k);
        }
        printf("keg of %d x 16 KiB: %s: %.1f ms\n", nfiles,
               pass == 0   ? "write only"
               : pass == 1 ? "fsync each, then one F_FULLFSYNC"
                           : "F_FULLFSYNC each",
               (now() - t0) * 1000);
    }
    close(dfd);
    return 0;
}
