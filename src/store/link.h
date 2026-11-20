// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace den {

namespace fs = std::filesystem;

/// Validate a package name. Allows Homebrew names (`jq`, `python@3.12`,
/// `boost+icu`) and Go module paths (`honnef.co/go/tools/cmd/staticcheck`,
/// with an optional `@version` suffix). Rejects empty names, path traversal
/// (`..`, absolute, empty segments), and shell metacharacters.
bool is_valid_package_name(const std::string& name);

/// Validate and map a package name to a relative path whose leaf cannot
/// serve as a directory for a different qualified package.
std::string package_storage_name(const std::string& name);

/// Recursively symlink the contents of each `subdir` under `pkg_path` into
/// `env_dir/<subdir>`. The caller (typically the env materialiser) picks
/// the subdir set from the owning provider's `binary_paths()` — Homebrew
/// surfaces `bin/sbin/lib/include/share`; other providers may surface
/// fewer. Also creates `opt/<name>` pointing to the package root.
/// Returns the number of symlinks created.
uint32_t link_package(const fs::path& pkg_path, const fs::path& env_dir, const std::string& name,
                      const std::vector<std::string>& subdirs);

/// Remove symlinks created by `link_package`. Pass the same `subdirs`
/// the original `link_package` call used.
/// Returns the number of symlinks removed.
uint32_t unlink_package(const fs::path& pkg_path, const fs::path& env_dir, const std::string& name,
                        const std::vector<std::string>& subdirs);

/// Record which version of a package is linked in an environment.
/// Writes to env_dir/.den/linked/<name>.
void record_linked_version(const fs::path& env_dir, const std::string& name,
                           const std::string& version);

/// Read which version of a package is linked in an environment.
std::optional<std::string> linked_version(const fs::path& env_dir, const std::string& name);

} // namespace den
