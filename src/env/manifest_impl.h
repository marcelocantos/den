// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "manifest.h"

#include "../core/file_lock.h"

#include <type_traits>

namespace den {

namespace detail {

/// Return the manifest directory for a given env path.
inline fs::path manifest_dir(const fs::path& den_home, const std::string& env_path) {
    return den_home / "manifests" / env_slug(env_path);
}

} // namespace detail

template <typename F>
auto with_manifest(const fs::path& den_home, const std::string& env_path,
                   F&& fn) -> decltype(fn(std::declval<Manifest&>())) {
    auto dir = detail::manifest_dir(den_home, env_path);
    fs::create_directories(dir);

    auto lock_path = dir / ".lock";
    detail::FileLock lock(lock_path);

    auto manifest = read_manifest(den_home, env_path);
    if constexpr (std::is_void_v<decltype(fn(manifest))>) {
        fn(manifest);
        write_manifest(den_home, env_path, manifest);
    } else {
        auto result = fn(manifest);
        write_manifest(den_home, env_path, manifest);
        return result;
    }
}

} // namespace den
