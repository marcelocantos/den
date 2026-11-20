// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "error.h"

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace den::detail {

/// Hold an exclusive lock on a stable file for the duration of an update.
class FileLock {
  public:
    explicit FileLock(const std::filesystem::path& path)
        : fd_(::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644)) {
        if (fd_ < 0) {
            throw InternalError("failed to open lock file " + path.string() + ": " +
                                std::strerror(errno));
        }
        while (::flock(fd_, LOCK_EX) < 0) {
            const int error = errno;
            if (error == EINTR)
                continue;
            ::close(fd_);
            throw InternalError("failed to lock " + path.string() + ": " + std::strerror(error));
        }
    }

    ~FileLock() { ::close(fd_); }

    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

  private:
    int fd_;
};

} // namespace den::detail
