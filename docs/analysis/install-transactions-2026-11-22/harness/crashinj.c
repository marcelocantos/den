// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0
//
// Crash and pause injection for the install-transactions analysis.
//
// Loaded with DYLD_INSERT_LIBRARIES into a process (macOS only). Every
// file-system mutation whose path lies under CRASH_ROOT is numbered from 1.
//
//   CRASH_LOG=<file>    append "<n> <op> <path>" for each numbered mutation
//   CRASH_AT=<n>        _exit(137) immediately before mutation n (a kill -9
//                       at that instant: nothing after it reaches the disk)
//   PAUSE_AT=<n>        before mutation n, create PAUSE_FILE and wait until
//                       RESUME_FILE exists, then carry on (deterministic
//                       interleaving with a second process)
//   CRASH_MATCH=<s>     _exit(137) before the first numbered mutation whose
//                       log line ("<op> <path>[ -> <path2>]") contains <s>
//   PAUSE_ON_OPEN=<s>   the same pause, before the first open (any mode) of a
//                       path containing <s>: a pause between two reads
//
// Reads, and writes through an already open descriptor, are not numbered:
// den replaces every state file by tmp + rename, so a crash between two
// write() calls of one temporary file is the same state as a crash before
// the rename that would publish it.

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <unistd.h>

#define DYLD_INTERPOSE(_replacement, _replacee)                                                  \
    __attribute__((used)) static struct {                                                        \
        const void* replacement;                                                                 \
        const void* replacee;                                                                    \
    } _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = {                 \
        (const void*)(unsigned long)&_replacement, (const void*)(unsigned long)&_replacee};

extern int renamex_np(const char*, const char*, unsigned int);
extern int renameatx_np(int, const char*, int, const char*, unsigned int);

static char g_root[PATH_MAX];
static int g_ready = 0;
static long g_count = 0;
static long g_crash_at = -1;
static long g_pause_at = -1;

static void init_once(void) {
    if (g_ready)
        return;
    g_ready = 1;
    const char* root = getenv("CRASH_ROOT");
    if (root && realpath(root, g_root) == NULL)
        g_root[0] = '\0';
    const char* c = getenv("CRASH_AT");
    if (c)
        g_crash_at = atol(c);
    const char* p = getenv("PAUSE_AT");
    if (p)
        g_pause_at = atol(p);
}

// Absolute form of (dirfd, path) without resolving the last component.
static void absolute(int dirfd, const char* path, char* out) {
    out[0] = '\0';
    if (!path)
        return;
    if (path[0] == '/') {
        strlcpy(out, path, PATH_MAX);
        return;
    }
    char base[PATH_MAX];
    if (dirfd == AT_FDCWD) {
        if (!getcwd(base, sizeof base))
            return;
    } else if (fcntl(dirfd, F_GETPATH, base) == -1) {
        return;
    }
    snprintf(out, PATH_MAX, "%s/%s", base, path);
}

static int under_root(const char* abs) {
    if (!g_root[0] || !abs[0])
        return 0;
    size_t n = strlen(g_root);
    // macOS reports /private/var/... for $TMPDIR; compare both spellings.
    if (strncmp(abs, g_root, n) == 0 && (abs[n] == '/' || abs[n] == '\0'))
        return 1;
    if (strncmp(g_root, "/private/", 9) == 0 && strncmp(abs, g_root + 8, n - 8) == 0 &&
        (abs[n - 8] == '/' || abs[n - 8] == '\0'))
        return 1;
    return 0;
}

static void note(const char* op, int dirfd, const char* path, int dirfd2, const char* path2) {
    init_once();
    char a[PATH_MAX], b[PATH_MAX];
    absolute(dirfd, path, a);
    b[0] = '\0';
    if (path2)
        absolute(dirfd2, path2, b);
    if (!under_root(a) && !(path2 && under_root(b)))
        return;
    long n = ++g_count;
    const char* match = getenv("CRASH_MATCH");
    if (match) {
        char line[3 * PATH_MAX];
        snprintf(line, sizeof line, "%s %s%s%s", op, a, path2 ? " -> " : "", path2 ? b : "");
        if (strstr(line, match))
            _exit(137);
    }
    const char* log = getenv("CRASH_LOG");
    if (log) {
        // Raw syscalls via the real functions would recurse; use a
        // descriptor opened with the real open.
        static int (*real_open)(const char*, int, ...) = NULL;
        if (!real_open)
            real_open = (int (*)(const char*, int, ...))dlsym(RTLD_NEXT, "open");
        int fd = real_open(log, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) {
            char line[3 * PATH_MAX];
            int len = snprintf(line, sizeof line, "%ld %s %s%s%s\n", n, op, a, path2 ? " -> " : "",
                               path2 ? b : "");
            if (len > 0)
                (void)write(fd, line, (size_t)len < sizeof line ? (size_t)len : sizeof line - 1);
            close(fd);
        }
    }
    if (n == g_crash_at)
        _exit(137);
    if (n == g_pause_at) {
        const char* pf = getenv("PAUSE_FILE");
        const char* rf = getenv("RESUME_FILE");
        if (pf && rf) {
            static int (*real_open2)(const char*, int, ...) = NULL;
            if (!real_open2)
                real_open2 = (int (*)(const char*, int, ...))dlsym(RTLD_NEXT, "open");
            int fd = real_open2(pf, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
            if (fd >= 0)
                close(fd);
            struct stat st;
            while (stat(rf, &st) != 0)
                usleep(10000);
        }
    }
}

static void wait_for_resume(void) {
    const char* pf = getenv("PAUSE_FILE");
    const char* rf = getenv("RESUME_FILE");
    if (!pf || !rf)
        return;
    int fd = open(pf, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0)
        close(fd);
    struct stat st;
    while (stat(rf, &st) != 0)
        usleep(10000);
}

static void pause_on_open(const char* path) {
    static int done = 0;
    const char* sub = getenv("PAUSE_ON_OPEN");
    if (done || !sub || !path || !strstr(path, sub))
        return;
    done = 1;
    wait_for_resume();
}

static int my_open(const char* path, int flags, ...) {
    pause_on_open(path);
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (flags & (O_CREAT | O_TRUNC))
        note("open", AT_FDCWD, path, 0, NULL);
    return open(path, flags, mode);
}
DYLD_INTERPOSE(my_open, open)

static int my_openat(int fd, const char* path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (flags & (O_CREAT | O_TRUNC))
        note("openat", fd, path, 0, NULL);
    return openat(fd, path, flags, mode);
}
DYLD_INTERPOSE(my_openat, openat)

static FILE* my_fopen(const char* path, const char* mode) {
    pause_on_open(path);
    if (mode && (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')))
        note("fopen", AT_FDCWD, path, 0, NULL);
    return fopen(path, mode);
}
DYLD_INTERPOSE(my_fopen, fopen)

static int my_mkdir(const char* path, mode_t m) {
    note("mkdir", AT_FDCWD, path, 0, NULL);
    return mkdir(path, m);
}
DYLD_INTERPOSE(my_mkdir, mkdir)

static int my_mkdirat(int fd, const char* path, mode_t m) {
    note("mkdirat", fd, path, 0, NULL);
    return mkdirat(fd, path, m);
}
DYLD_INTERPOSE(my_mkdirat, mkdirat)

static int my_rmdir(const char* path) {
    note("rmdir", AT_FDCWD, path, 0, NULL);
    return rmdir(path);
}
DYLD_INTERPOSE(my_rmdir, rmdir)

static int my_unlink(const char* path) {
    note("unlink", AT_FDCWD, path, 0, NULL);
    return unlink(path);
}
DYLD_INTERPOSE(my_unlink, unlink)

static int my_unlinkat(int fd, const char* path, int flag) {
    note("unlinkat", fd, path, 0, NULL);
    return unlinkat(fd, path, flag);
}
DYLD_INTERPOSE(my_unlinkat, unlinkat)

static int my_rename(const char* a, const char* b) {
    note("rename", AT_FDCWD, a, AT_FDCWD, b);
    return rename(a, b);
}
DYLD_INTERPOSE(my_rename, rename)

static int my_renameat(int fa, const char* a, int fb, const char* b) {
    note("renameat", fa, a, fb, b);
    return renameat(fa, a, fb, b);
}
DYLD_INTERPOSE(my_renameat, renameat)

static int my_renamex_np(const char* a, const char* b, unsigned int f) {
    note("renamex_np", AT_FDCWD, a, AT_FDCWD, b);
    return renamex_np(a, b, f);
}
DYLD_INTERPOSE(my_renamex_np, renamex_np)

static int my_renameatx_np(int fa, const char* a, int fb, const char* b, unsigned int f) {
    note("renameatx_np", fa, a, fb, b);
    return renameatx_np(fa, a, fb, b, f);
}
DYLD_INTERPOSE(my_renameatx_np, renameatx_np)

static int my_symlink(const char* target, const char* path) {
    note("symlink", AT_FDCWD, path, 0, NULL);
    return symlink(target, path);
}
DYLD_INTERPOSE(my_symlink, symlink)

static int my_symlinkat(const char* target, int fd, const char* path) {
    note("symlinkat", fd, path, 0, NULL);
    return symlinkat(target, fd, path);
}
DYLD_INTERPOSE(my_symlinkat, symlinkat)

static int my_link(const char* a, const char* b) {
    note("link", AT_FDCWD, b, 0, NULL);
    return link(a, b);
}
DYLD_INTERPOSE(my_link, link)

static int my_truncate(const char* path, off_t len) {
    note("truncate", AT_FDCWD, path, 0, NULL);
    return truncate(path, len);
}
DYLD_INTERPOSE(my_truncate, truncate)

static int my_chmod(const char* path, mode_t m) {
    note("chmod", AT_FDCWD, path, 0, NULL);
    return chmod(path, m);
}
DYLD_INTERPOSE(my_chmod, chmod)

static int my_clonefile(const char* a, const char* b, uint32_t f) {
    note("clonefile", AT_FDCWD, b, 0, NULL);
    return clonefile(a, b, f);
}
DYLD_INTERPOSE(my_clonefile, clonefile)
