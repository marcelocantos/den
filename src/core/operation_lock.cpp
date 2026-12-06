// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#include "operation_lock.h"

#include "error.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace den {

namespace {
constexpr auto kLockTimeout = std::chrono::seconds(30);
constexpr auto kLockPoll = std::chrono::milliseconds(25);
// Thread-local recursion deliberately does not turn a second thread into a
// lock owner. The kernel serializes those threads just like separate CLIs.
thread_local std::map<std::filesystem::path, std::weak_ptr<int>> held_fds;
thread_local pid_t registry_pid = ::getpid();
} // namespace

struct OperationLock::State {
    std::shared_ptr<int> fd;
    explicit State(std::shared_ptr<int> descriptor) : fd(std::move(descriptor)) {}
};

void release_operation_locks_after_fork() {
    for (auto& [path, weak] : held_fds) {
        (void)path;
        if (auto fd = weak.lock(); fd && *fd >= 0) {
            ::close(*fd);
            *fd = -1;
        }
    }
    held_fds.clear();
    registry_pid = ::getpid();
}

OperationLock::OperationLock(const std::filesystem::path& path,
                             const std::function<bool()>& cancelled) {
    auto check_cancelled = [&] {
        if (cancelled && cancelled())
            throw UserError("operation lock acquisition cancelled");
    };
    check_cancelled();
    if (registry_pid != ::getpid())
        release_operation_locks_after_fork();
    std::filesystem::create_directories(path.parent_path());
    const auto key = std::filesystem::canonical(path.parent_path()) / path.filename();
    if (auto fd = held_fds[key].lock()) {
        state_ = std::make_shared<State>(std::move(fd));
        return;
    }
    const int raw =
        ::open(key.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (raw < 0)
        throw UserError("cannot open operation lock " + key.string() + ": " + std::strerror(errno));
    auto fd = std::shared_ptr<int>(new int(raw), [](int* value) {
        if (*value >= 0)
            ::close(*value);
        delete value;
    });
    struct stat info{};
    if (::fstat(raw, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid())
        throw UserError("operation lock must be a regular file owned by this user: " +
                        key.string());
    const auto deadline = std::chrono::steady_clock::now() + kLockTimeout;
    while (::flock(raw, LOCK_EX | LOCK_NB) != 0) {
        const int error = errno;
        check_cancelled();
        if (error != EINTR && error != EWOULDBLOCK && error != EAGAIN)
            throw UserError("cannot acquire operation lock " + key.string() + ": " +
                            std::strerror(error));
        if (std::chrono::steady_clock::now() >= deadline)
            throw UserError("another Den operation is busy (" + key.string() +
                            "); retry when it finishes");
        std::this_thread::sleep_for(kLockPoll);
    }
    check_cancelled();
    held_fds[key] = fd;
    state_ = std::make_shared<State>(std::move(fd));
}

OperationLock::~OperationLock() = default;

std::filesystem::path store_mutation_lock_path(const std::filesystem::path& store) {
    const auto canonical = std::filesystem::weakly_canonical(std::filesystem::absolute(store));
    return canonical.parent_path() / (".den-" + canonical.filename().string() + "-mutation.lock");
}

StoreMutationLocks::StoreMutationLocks(std::vector<std::filesystem::path> stores) {
    for (auto& store : stores)
        store = std::filesystem::weakly_canonical(std::filesystem::absolute(store));
    std::sort(stores.begin(), stores.end());
    stores.erase(std::unique(stores.begin(), stores.end()), stores.end());
    for (const auto& store : stores)
        locks_.push_back(std::make_unique<StoreMutationLock>(store));
}

bool register_store_home(const std::filesystem::path& store, const std::filesystem::path& home) {
    StoreMutationLock operation(store);
    std::filesystem::create_directories(store);
    const auto path = store / ".den-homes.json";
    auto homes = nlohmann::json::array();
    if (std::filesystem::exists(path)) {
        constexpr auto kMaxRegistryBytes = 1024 * 1024;
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path)) ||
            std::filesystem::file_size(path) > kMaxRegistryBytes)
            throw UserError("invalid shared Cellar home registry: " + path.string());
        std::ifstream input(path);
        if (!input)
            throw UserError("cannot read shared Cellar home registry: " + path.string());
        try {
            input >> homes;
        } catch (const nlohmann::json::exception&) {
            throw UserError("invalid shared Cellar home registry: " + path.string());
        }
        if (!homes.is_array())
            throw UserError("invalid shared Cellar home registry: " + path.string());
        for (const auto& entry : homes)
            if (!entry.is_string() ||
                !std::filesystem::path(entry.get<std::string>()).is_absolute())
                throw UserError("invalid shared Cellar home registry: " + path.string());
    }
    const auto canonical_home = std::filesystem::weakly_canonical(home).string();
    if (std::find(homes.begin(), homes.end(), canonical_home) == homes.end()) {
        homes.push_back(canonical_home);
        const auto temp = path.string() + ".tmp";
        // The stable store lock excludes every registry reader and writer.
        // O_NOFOLLOW prevents a stale or planted temporary symlink being used.
        const int fd =
            ::open(temp.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd < 0)
            throw UserError("cannot write shared Cellar home registry: " + path.string());
        struct stat info{};
        if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
            ::ftruncate(fd, 0) != 0) {
            ::close(fd);
            throw UserError("invalid shared Cellar home registry temporary file: " + temp);
        }
        const auto body = homes.dump() + "\n";
        size_t written = 0;
        while (written < body.size()) {
            const auto n = ::write(fd, body.data() + written, body.size() - written);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                ::close(fd);
                throw UserError("cannot write shared Cellar home registry: " + path.string());
            }
            written += static_cast<size_t>(n);
        }
        if (::close(fd) != 0 || ::rename(temp.c_str(), path.c_str()) != 0)
            throw UserError("cannot publish shared Cellar home registry: " + path.string());
    }
    return homes.size() > 1;
}

} // namespace den
