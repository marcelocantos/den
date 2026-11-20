// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#include "bundle.h"
#include "ruby_env.h"

#include "../core/error.h"

#ifdef __APPLE__
#include "../build/relocate.h"
#include "../download/archive.h"
#include <cstdio>
#include <fstream>
#include <spdlog/spdlog.h>
#include <sys/file.h>
#include <unistd.h>
#else
#include "portable_ruby.h"
#endif

namespace den {

#ifdef __APPLE__

// The bundle data is compiled from src/ruby/bundle_data.c.
extern "C" {
extern const unsigned char _den_ruby_bundle_start[];
extern const size_t _den_ruby_bundle_size;
}

namespace {

fs::path ensure_ruby_bundle_embedded(const fs::path& den_home) {
    auto ruby_dir = den_home / "ruby";
    auto marker = ruby_dir / ".unpacked";

    // Fast path: already unpacked.
    if (fs::exists(marker)) {
        return ruby_dir;
    }

    // Lock to prevent concurrent unpacking.
    auto lock_path = den_home / "ruby.lock";
    fs::create_directories(den_home);
    struct UnpackLock {
        int fd;
        ~UnpackLock() {
            if (fd >= 0)
                ::close(fd);
        }
    } lock{::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644)};
    if (lock.fd < 0) {
        throw InternalError("cannot create lock file: " + lock_path.string());
    }
    if (::flock(lock.fd, LOCK_EX) != 0)
        throw InternalError("cannot lock file: " + lock_path.string());

    // Double-check after acquiring lock.
    if (fs::exists(marker))
        return ruby_dir;

    SPDLOG_INFO("unpacking embedded Ruby bundle to {}", ruby_dir.string());

    // Write the compressed bundle to a temp file.
    auto tmp_archive = den_home / "cache" / "ruby-bundle.tar.zst";
    fs::create_directories(tmp_archive.parent_path());
    {
        std::ofstream f(tmp_archive, std::ios::binary);
        auto size = _den_ruby_bundle_size;
        f.write(reinterpret_cast<const char*>(_den_ruby_bundle_start),
                static_cast<std::streamsize>(size));
        f.close();
        if (!f)
            throw InternalError("cannot write Ruby archive: " + tmp_archive.string());
    }

    // Extract using libarchive (handles tar.zst natively).
    fs::create_directories(ruby_dir);
    extract_archive(tmp_archive, ruby_dir);

    // Clean up the temp archive.
    std::error_code ec;
    fs::remove(tmp_archive, ec);

    // Relocate the Ruby binary from its original hardcoded prefix
    // to the unpacked location. .unpacked is written only after this returns:
    // a thrown relocate must not stick, or the next launch keeps the bad tree.
    static const std::string ORIGINAL_RUBY_PREFIX =
        "/opt/homebrew/Library/Homebrew/vendor/portable-ruby/4.0.2";
    try {
        relocate_ruby(ruby_dir, ORIGINAL_RUBY_PREFIX);
    } catch (...) {
        std::error_code rec;
        fs::remove_all(ruby_dir, rec);
        throw;
    }

    // Make the ruby binary executable.
    auto ruby_bin = ruby_dir / "ruby" / "bin" / "ruby";
    if (fs::exists(ruby_bin)) {
        fs::permissions(ruby_bin,
                        fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                        fs::perm_options::add);
    }

    // Write the marker file.
    {
        std::ofstream f(marker);
        f << "unpacked\n";
    }

    SPDLOG_INFO("Ruby bundle unpacked ({} files)",
                std::distance(fs::recursive_directory_iterator(ruby_dir),
                              fs::recursive_directory_iterator{}));
    return ruby_dir;
}

} // namespace

#endif // __APPLE__

fs::path ensure_ruby_bundle(const fs::path& den_home) {
#ifdef __APPLE__
    // macOS: use the Ruby bundle embedded in the den binary at build time.
    // The bundle's own den_build.rb predates later fixes, so always run the
    // copy compiled into this den (cheap compare on every call).
    auto ruby_dir = ensure_ruby_bundle_embedded(den_home);
    refresh_den_build_script(ruby_dir);
    ensure_bundle_library_link(ruby_dir);
    return ruby_dir;
#else
    // Linux: lazy-download Homebrew Portable Ruby from the pinned GitHub
    // release on first use (🎯T47).
    return ensure_portable_ruby_linux(den_home);
#endif
}

} // namespace den
