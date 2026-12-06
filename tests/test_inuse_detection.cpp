// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

// 🎯T72 verification harness — in-use file detection.
//
// Exercises files held by live processes through the actual OS detector,
// plus conservative macOS result classification when lsof cannot establish
// that a keg is idle. The platform-independent feature guards below retain
// compatibility with builds that do not expose the detector.

#include <doctest.h>

// --------------------------------------------------------------------------
// Compile-time feature probe.
// --------------------------------------------------------------------------

// When the in-use detector is implemented it should expose a header at one
// of these paths.  We probe at compile time and set HAS_INUSE_DETECTOR.
#if __has_include("daemon/inuse.h")
#include "daemon/inuse.h"
#define HAS_INUSE_DETECTOR 1
#elif __has_include("daemon/file_inuse.h")
#include "daemon/file_inuse.h"
#define HAS_INUSE_DETECTOR 1
#else
#define HAS_INUSE_DETECTOR 0
#endif

#include <array>
#include <filesystem>
#include <fstream>
#include <string>

#if defined(__APPLE__)
#include "daemon/inuse_detail.h"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#endif

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace den {
namespace test {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/// RAII temp directory.
struct InuseTmpDir {
    fs::path path;

    InuseTmpDir() {
        path = fs::temp_directory_path() /
               ("den_test_inuse_" + std::to_string(static_cast<unsigned long>(::getpid())));
        fs::create_directories(path);
    }

    ~InuseTmpDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    InuseTmpDir(const InuseTmpDir&) = delete;
    InuseTmpDir& operator=(const InuseTmpDir&) = delete;
};

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

TEST_SUITE("inuse_detection") {

#if defined(__APPLE__)
    TEST_CASE("only a complete empty lsof no-match result establishes an idle keg") {
        InuseTmpDir tmp;
        const fs::path file = tmp.path / "idle.dylib";
        std::ofstream(file) << "idle\n";
        const std::array requested{file};
        constexpr int kLsofNoMatches = 1;
        constexpr int kUnexpectedFailure = 2;
        const int no_match = W_EXITCODE(kLsofNoMatches, 0);
        const int success = W_EXITCODE(EXIT_SUCCESS, 0);
        const int unexpected_failure = W_EXITCODE(kUnexpectedFailure, 0);
        const auto classify = [&](std::string_view output, bool read_complete, bool wait_complete,
                                  int status) {
            return inuse_detail::classify_lsof_result(output, requested, read_complete,
                                                      wait_complete, status);
        };

        const auto idle = classify("", true, true, no_match);
        REQUIRE(idle.has_value());
        CHECK(idle->empty());
        CHECK_FALSE(classify("", false, true, no_match));
        CHECK_FALSE(classify("", true, false, no_match));
        CHECK_FALSE(classify("", true, true, SIGKILL));
        CHECK_FALSE(classify("", true, true, unexpected_failure));
        CHECK_FALSE(classify("", true, true, success));
        CHECK_FALSE(classify("lsof: permission denied\n", true, true, no_match));
        CHECK_FALSE(classify("p123\n", true, true, no_match));
        CHECK_FALSE(classify("n" + file.string(), false, true, success));
        CHECK_FALSE(classify("n/outside-the-requested-keg\n", true, true, success));

        // Finding an actual requested open file is already enough to hold the
        // keg, even if the stream or child status subsequently becomes unknown.
        const std::string held = "p123\nn" + file.string() + "\n";
        for (const auto& output : {held, "lsof: another file failed\n" + held}) {
            const auto found = classify(output, false, false, SIGKILL);
            REQUIRE(found.has_value());
            CHECK(found->contains(fs::weakly_canonical(file)));
        }
    }

    TEST_CASE("a real lsof child without wait status cannot establish an idle keg") {
        InuseTmpDir tmp;
        const fs::path file = tmp.path / "library.dylib";
        std::ofstream(file) << "library\n";
        bool hold_open = false;
        SUBCASE("no open file is Unknown after automatic child reaping") {}
        SUBCASE("open-file evidence remains InUse after automatic child reaping") {
            hold_open = true;
        }

        const pid_t child = ::fork();
        REQUIRE(child >= 0);
        if (child == 0) {
            // Change only this isolated process: the real lsof child will be
            // automatically reaped, forcing the production waitpid to ECHILD.
            struct sigaction ignore{};
            ignore.sa_handler = SIG_IGN;
            ignore.sa_flags = SA_NOCLDWAIT;
            ::sigemptyset(&ignore.sa_mask);
            if (::sigaction(SIGCHLD, &ignore, nullptr) != 0)
                ::_exit(EXIT_FAILURE);
            int fd = -1;
            if (hold_open) {
                fd = ::open(file.c_str(), O_RDONLY);
                if (fd < 0)
                    ::_exit(EXIT_FAILURE);
            }
            const auto result = files_in_use_under(tmp.path);
            const auto expected = hold_open ? InUseProbe::InUse : InUseProbe::Unknown;
            const bool child_was_reaped = ::waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD;
            const bool correct =
                result.probe == expected && child_was_reaped &&
                (hold_open ? result.files == std::vector<fs::path>{file} : result.files.empty());
            if (fd >= 0)
                ::close(fd);
            ::_exit(correct ? EXIT_SUCCESS : EXIT_FAILURE);
        }
        int status = 0;
        pid_t waited;
        do {
            waited = ::waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
        REQUIRE(waited == child);
        REQUIRE(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == EXIT_SUCCESS);
    }
#endif

    TEST_CASE("detector reports file held open by child process") {
#if HAS_INUSE_DETECTOR == 0
        MESSAGE("in-use detector not yet implemented (upstream gap: 🎯T51) — skipping");
        return;
#elif defined(_WIN32)
        MESSAGE("POSIX-only test — skipping on Windows");
        return;
#else
        InuseTmpDir tmp;

        // Build a fake Cellar path: <tmp>/Cellar/openssl/3.2.0/lib/libssl.dylib
        fs::path cellar_root = tmp.path / "Cellar";
        fs::path keg = cellar_root / "openssl" / "3.2.0" / "lib";
        fs::create_directories(keg);
        fs::path target_file = keg / "libssl.dylib";
        {
            std::ofstream f(target_file);
            f << "fake library\n";
        }

        // Fork a child that opens the file and blocks until we signal it.
        // Parent↔child synchronisation via a pipe: parent writes one byte
        // when ready to check, child exits after reading it.
        int sync_pipe[2];
        REQUIRE(::pipe(sync_pipe) == 0);

        pid_t child = ::fork();
        REQUIRE(child >= 0);

        if (child == 0) {
            // Child: open the target file, signal readiness, wait for parent.
            ::close(sync_pipe[1]); // close write end
            int fd = ::open(target_file.c_str(), O_RDONLY);
            if (fd < 0) {
                ::_exit(1);
            }
            // Signal parent: file is now open.
            // (child is ready when it successfully opened the file.)
            // We block until parent closes the write end (EOF on read).
            char buf;
            (void)::read(sync_pipe[0], &buf, 1); // wait for parent signal
            ::close(fd);
            ::close(sync_pipe[0]);
            ::_exit(0);
        }

        // Parent.
        ::close(sync_pipe[0]); // close read end

        // Give child a moment to open the file.
        // (A short usleep is acceptable here — no daemon sleep pattern.)
        ::usleep(50'000); // 50 ms

        // ---- Probe the detector ----
        bool in_use = den::is_file_in_use(target_file);
        CHECK(in_use);

        // Signal child to exit and reap.
        ::close(sync_pipe[1]);
        int status = 0;
        ::waitpid(child, &status, 0);

        // After child exits the file should no longer be in use.
        // (Allow a moment for the OS to update lsof/proc maps.)
        ::usleep(100'000); // 100 ms
        bool still_in_use = den::is_file_in_use(target_file);
        CHECK_FALSE(still_in_use);
#endif
    }

    TEST_CASE("detector reports false for file with no open handles") {
#if HAS_INUSE_DETECTOR == 0
        MESSAGE("in-use detector not yet implemented (upstream gap: 🎯T51) — skipping");
        return;
#elif defined(_WIN32)
        MESSAGE("POSIX-only test — skipping on Windows");
        return;
#else
        InuseTmpDir tmp;
        fs::path idle_file = tmp.path / "idle.dylib";
        {
            std::ofstream f(idle_file);
            f << "idle\n";
        }

        CHECK_FALSE(den::is_file_in_use(idle_file));
        const auto idle = den::files_in_use_under(tmp.path);
        CHECK(idle.probe == den::InUseProbe::NotInUse);
        CHECK(idle.files.empty());
#endif
    }

    TEST_CASE("detector returns false for nonexistent path") {
#if HAS_INUSE_DETECTOR == 0
        MESSAGE("in-use detector not yet implemented (upstream gap: 🎯T51) — skipping");
        return;
#elif defined(_WIN32)
        MESSAGE("POSIX-only test — skipping on Windows");
        return;
#else
        InuseTmpDir tmp;
        CHECK_FALSE(den::is_file_in_use(tmp.path / "no_such_file.dylib"));
#endif
    }

    TEST_CASE("files_in_use_under scans a Cellar keg for held-open files") {
#if HAS_INUSE_DETECTOR == 0
        MESSAGE("in-use detector not yet implemented (upstream gap: 🎯T51) — skipping");
        return;
#elif defined(_WIN32)
        MESSAGE("POSIX-only test — skipping on Windows");
        return;
#else
        InuseTmpDir tmp;
        fs::path cellar_root = tmp.path / "Cellar";
        fs::path keg = cellar_root / "curl" / "8.5.0" / "lib";
        fs::create_directories(keg);
        fs::path lib_a = keg / "libcurl.dylib";
        fs::path lib_b = keg / "libcurl.4.dylib";
        {
            std::ofstream f(lib_a);
            f << "a\n";
        }
        {
            std::ofstream f(lib_b);
            f << "b\n";
        }

        int sync_pipe[2];
        REQUIRE(::pipe(sync_pipe) == 0);

        pid_t child = ::fork();
        REQUIRE(child >= 0);

        if (child == 0) {
            ::close(sync_pipe[1]);
            int fd = ::open(lib_a.c_str(), O_RDONLY);
            if (fd < 0) {
                ::_exit(1);
            }
            char buf;
            (void)::read(sync_pipe[0], &buf, 1);
            ::close(fd);
            ::close(sync_pipe[0]);
            ::_exit(0);
        }

        ::close(sync_pipe[0]);
        ::usleep(50'000);

        // Bulk scanner: returns paths under the keg that are in use.
        auto held = den::files_in_use_under(cellar_root / "curl" / "8.5.0");
        CHECK(held.probe == den::InUseProbe::InUse);
        CHECK(!held.files.empty());
        bool found_a = false;
        for (const auto& p : held.files) {
            if (p == lib_a) {
                found_a = true;
            }
        }
        CHECK(found_a);

        ::close(sync_pipe[1]);
        int status = 0;
        ::waitpid(child, &status, 0);
#endif
    }

} // TEST_SUITE

} // namespace test
} // namespace den
