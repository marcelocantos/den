// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "error.h"

#include <algorithm>
#include <string_view>

namespace den {

inline bool is_path_component(std::string_view name) {
    return !name.empty() && name != "." && !name.contains("..") &&
           name.find_first_of("/\\") == std::string_view::npos &&
           std::ranges::none_of(name, [](unsigned char c) { return c < ' ' || c == '\x7f'; });
}

inline void require_path_component(std::string_view name, std::string_view kind) {
    if (!is_path_component(name))
        throw UserError("invalid " + std::string(kind) + " for a filesystem path");
}

} // namespace den
