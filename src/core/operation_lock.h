// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace den {

// Transaction locks are stable files, never replaced or unlinked. Acquire
// home before store; hold both across reads, writes, linking and rollback.
// Re-entry on the same thread is allowed. Other processes/threads wait up to
// 30 seconds, then fail before changing anything. Homebrew does not participate.
class OperationLock {
  public:
    explicit OperationLock(const std::filesystem::path& path,
                           const std::function<bool()>& cancelled = {});
    ~OperationLock();
    OperationLock(const OperationLock&) = delete;
    OperationLock& operator=(const OperationLock&) = delete;

  private:
    struct State;
    std::shared_ptr<State> state_;
};

class HomeMutationLock : public OperationLock {
  public:
    explicit HomeMutationLock(const std::filesystem::path& home,
                              const std::function<bool()>& cancelled = {})
        : OperationLock(home / ".mutation.lock", cancelled) {}
};

std::filesystem::path store_mutation_lock_path(const std::filesystem::path& store);

class StoreMutationLock : public OperationLock {
  public:
    explicit StoreMutationLock(const std::filesystem::path& store,
                               const std::function<bool()>& cancelled = {})
        : OperationLock(store_mutation_lock_path(store), cancelled) {}
};

// Call with no store lock already held. Canonical ordering prevents two
// migrations involving the same stores in opposite directions deadlocking.
class StoreMutationLocks {
  public:
    explicit StoreMutationLocks(std::vector<std::filesystem::path> stores);

  private:
    std::vector<std::unique_ptr<StoreMutationLock>> locks_;
};

// A detached fork child must close inherited flock descriptors without
// unlocking them (LOCK_UN would release its parent's transaction).
void release_operation_locks_after_fork();

// Called while holding the store lock. Registrations never expire: cleanup
// cannot infer whether a home on a disconnected volume has been abandoned.
bool register_store_home(const std::filesystem::path& store, const std::filesystem::path& home);

} // namespace den
