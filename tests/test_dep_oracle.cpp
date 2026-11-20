// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

// 🎯T58 — dependency oracle.
//
// The sample in tests/corpus/dep_oracle/ is a seeded draw of 400 formulae
// from Homebrew's published formula list, plus every formula the existing
// tests name. Reference dependencies are the build/runtime/optional/
// recommended/test arrays from https://formulae.brew.sh/api/formula.json
// at the tap commit recorded in reference.json. The Ruby next to each
// entry is the formula file from that same commit, so the parser and the
// oracle describe one snapshot.
//
// The test prints how many formulae the native parser matches exactly and
// locks that count to baseline.txt. Raising the count is a deliberate
// change to the baseline. Names are never removed from sample.txt.

#include <doctest.h>
#include <nlohmann/json.hpp>

#include "build/formula_parser.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef DEN_CORPUS_DIR
static constexpr const char* kCorpusDir = DEN_CORPUS_DIR;
#else
static constexpr const char* kCorpusDir = "";
#endif

namespace den {
namespace {

namespace fs = std::filesystem;

std::string read_text(const fs::path& path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<std::string> read_sample(const fs::path& path) {
    std::vector<std::string> names;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos) {
            line = line.substr(0, hash);
        }
        auto first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            continue;
        }
        auto last = line.find_last_not_of(" \t\r\n");
        names.push_back(line.substr(first, last - first + 1));
    }
    return names;
}

std::vector<std::string> sorted_strings(const nlohmann::json& arr) {
    std::vector<std::string> out;
    if (!arr.is_array()) {
        return out;
    }
    for (const auto& v : arr) {
        out.push_back(v.get<std::string>());
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> sorted_copy(std::vector<std::string> v) {
    std::sort(v.begin(), v.end());
    return v;
}

fs::path oracle_dir() {
    if (std::string(kCorpusDir).empty()) {
        return {};
    }
    return fs::path(kCorpusDir).parent_path() / "dep_oracle";
}

} // namespace

TEST_SUITE("formula_dependency_oracle") {

    TEST_CASE("native parser dependency sets match the pinned Homebrew JSON") {
        auto root = oracle_dir();
        if (root.empty() || !fs::exists(root / "reference.json")) {
            MESSAGE("dependency oracle data is missing");
            return;
        }

        auto names = read_sample(root / "sample.txt");
        REQUIRE(names.size() >= 400);

        auto reference = nlohmann::json::parse(read_text(root / "reference.json"));
        auto baseline_text = read_text(root / "baseline.txt");
        int baseline = std::stoi(baseline_text);

        int matched = 0;
        for (const auto& name : names) {
            CAPTURE(name);
            auto ruby_path = root / "formulae" / (name + ".rb");
            REQUIRE_MESSAGE(fs::exists(ruby_path), "pinned formula source missing: " << ruby_path);
            REQUIRE(reference["formulae"].contains(name));

            auto parsed = parse_formula(read_text(ruby_path), "/ORACLE_PREFIX/" + name, name);
            const auto& expected = reference["formulae"][name];
            bool same =
                sorted_copy(parsed.build_deps) == sorted_strings(expected["build"]) &&
                sorted_copy(parsed.runtime_deps) == sorted_strings(expected["runtime"]) &&
                sorted_copy(parsed.optional_deps) == sorted_strings(expected["optional"]) &&
                sorted_copy(parsed.recommended_deps) == sorted_strings(expected["recommended"]) &&
                sorted_copy(parsed.test_deps) == sorted_strings(expected["test"]);
            if (same) {
                ++matched;
            }
        }

        std::cout << "dep oracle exact matches: " << matched << " / " << names.size() << "\n";
        CHECK(matched == baseline);
    }
}

} // namespace den
