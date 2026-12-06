// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#pragma once

#if defined(__APPLE__)

#include <filesystem>
#include <optional>
#include <set>
#include <span>
#include <string_view>

namespace den::inuse_detail {

// Internal result-classification seam shared by the real lsof runner and its
// fault regressions. Output contains both stdout and stderr; a negative probe
// must be complete and diagnostic-free. Positive evidence still holds a keg.
std::optional<std::set<std::filesystem::path>>
classify_lsof_result(std::string_view output, std::span<const std::filesystem::path> requested,
                     bool read_complete, bool wait_complete, int wait_status);

} // namespace den::inuse_detail

#endif
