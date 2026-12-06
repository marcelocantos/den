// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#include <doctest.h>

#include "core/error.h"
#include "core/operation_lock.h"

#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <random>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
struct LockRoot {
    fs::path path = fs::temp_directory_path() /
                    ("den-operation-lock-" + std::to_string(std::random_device{}()));
    LockRoot() { fs::create_directories(path); }
    ~LockRoot() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};
} // namespace

TEST_SUITE("operation_lock") {
    TEST_CASE("detached child does not keep its parent's transaction locked") {
        LockRoot root;
        int ready[2], quit[2];
        REQUIRE(::pipe(ready) == 0);
        REQUIRE(::pipe(quit) == 0);
        pid_t child = -1;
        {
            den::HomeMutationLock owner(root.path);
            den::HomeMutationLock nested(root.path); // Recursive scope shares ownership.
            child = ::fork();
            REQUIRE(child >= 0);
            if (child == 0) {
                ::close(ready[0]);
                ::close(quit[1]);
                den::release_operation_locks_after_fork();
                const char yes = 'y';
                if (::write(ready[1], &yes, 1) != 1)
                    ::_exit(2);
                char done;
                ::_exit(::read(quit[0], &done, 1) == 1 ? 0 : 3);
            }
            ::close(ready[1]);
            ::close(quit[0]);
            char yes;
            REQUIRE(::read(ready[0], &yes, 1) == 1);
        }
        const int fd = ::open((root.path / ".mutation.lock").c_str(), O_RDWR);
        CHECK(fd >= 0);
        if (fd >= 0) {
            CHECK(::flock(fd, LOCK_EX | LOCK_NB) == 0);
            ::close(fd);
        }
        const char done = 'd';
        CHECK(::write(quit[1], &done, 1) == 1);
        int status = 0;
        CHECK(::waitpid(child, &status, 0) == child);
        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 0);
        ::close(ready[0]);
        ::close(quit[1]);
    }

    TEST_CASE("unexpected lock objects fail closed without changing their targets") {
        LockRoot root;
        const auto lock = root.path / ".mutation.lock";
        const auto target = root.path / "valuable";
        std::ofstream(target) << "unchanged";
        fs::create_symlink(target, lock);
        CHECK_THROWS_AS(den::HomeMutationLock(root.path), den::UserError);
        std::string content;
        std::ifstream(target) >> content;
        CHECK(content == "unchanged");
        fs::remove(lock);
        REQUIRE(::mkfifo(lock.c_str(), 0600) == 0);
        CHECK_THROWS_AS(den::HomeMutationLock(root.path), den::UserError);
    }

    TEST_CASE("shared store registrations are canonical and malformed data is preserved") {
        LockRoot root;
        const auto store = root.path / "Cellar";
        const auto a = root.path / "a";
        const auto b = root.path / "b";
        fs::create_directories(a);
        fs::create_directories(b);
        fs::create_directory_symlink(a, root.path / "alias");
        CHECK_FALSE(den::register_store_home(store, a));
        CHECK_FALSE(den::register_store_home(store, root.path / "alias"));
        CHECK(den::register_store_home(store, b));
        std::ofstream(store / ".den-homes.json") << "broken";
        CHECK_THROWS_AS(den::register_store_home(store, a), den::UserError);
        std::string content;
        std::ifstream(store / ".den-homes.json") >> content;
        CHECK(content == "broken");
    }
}
