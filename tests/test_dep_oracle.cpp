// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#include <archive.h>
#include <archive_entry.h>
#include <doctest.h>
#include <nlohmann/json.hpp>

#include "build/formula_parser.h"
#include "download/sha256.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace den {
namespace {

using nlohmann::json;
using Strings = std::vector<std::string>;

constexpr auto kSnapshotHash = "89748545b8c55996b6653ac96db1daf156701305e22ad855385a12e42d87554f";
constexpr auto kSampleHash = "23dba38c9c1b473020ca62c9766aca559fdacaf11aa4525ce3ba4eeac18874cd";
constexpr std::size_t kDrawSize = 400;
const std::set<std::string> kSupplemental{
    "gzip", "jq", "lz4", "openssl@3", "pcre2", "pigz", "tree", "wget", "xz",
};

std::string read_snapshot(const fs::path& path) {
    std::unique_ptr<archive, decltype(&archive_read_free)> reader(archive_read_new(),
                                                                  archive_read_free);
    REQUIRE(reader);
    REQUIRE(archive_read_support_filter_gzip(reader.get()) == ARCHIVE_OK);
    REQUIRE(archive_read_support_format_raw(reader.get()) == ARCHIVE_OK);
    INFO(path);
    REQUIRE(archive_read_open_filename(reader.get(), path.c_str(), 65536) == ARCHIVE_OK);
    archive_entry* entry = nullptr;
    REQUIRE(archive_read_next_header(reader.get(), &entry) == ARCHIVE_OK);
    std::string data;
    std::array<char, 65536> buffer{};
    la_ssize_t count;
    while ((count = archive_read_data(reader.get(), buffer.data(), buffer.size())) > 0) {
        data.append(buffer.data(), static_cast<std::size_t>(count));
    }
    REQUIRE(count == 0);
    REQUIRE(hash_string(data) == kSnapshotHash);
    return data;
}

std::set<std::string> read_sample(const fs::path& path) {
    std::ifstream in(path);
    REQUIRE(in.is_open());
    std::set<std::string> names;
    std::string locked;
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line.starts_with('#'))
            continue;
        REQUIRE(names.insert(line).second);
        locked += line + '\n';
    }
    REQUIRE(hash_string(locked) == kSampleHash);
    REQUIRE(names.size() == kDrawSize + kSupplemental.size());
    return names;
}

bool equal_phase(Strings actual, const json& expected_json) {
    auto expected = expected_json.get<Strings>();
    std::sort(expected.begin(), expected.end());
    std::sort(actual.begin(), actual.end());
    return actual == expected;
}

bool equal_macos_deps(const std::vector<MacOSProvidedDependency>& actual, const json& specs,
                      const json& bounds) {
    REQUIRE(specs.is_array());
    REQUIRE(bounds.is_array());
    REQUIRE(specs.size() == bounds.size());
    if (actual.size() != specs.size())
        return false;
    auto remaining = actual;
    for (std::size_t i = 0; i < specs.size(); ++i) {
        const auto& spec = specs.at(i);
        MacOSProvidedDependency dep;
        dep.since = bounds.at(i).value("since", "");
        REQUIRE(bounds.at(i).size() == (dep.since.empty() ? 0 : 1));
        if (spec.is_string()) {
            dep.name = spec.get<std::string>();
        } else {
            REQUIRE(spec.is_object());
            REQUIRE(spec.size() == 1);
            const auto entry = spec.begin();
            dep.name = entry.key();
            dep.tags =
                entry->is_array() ? entry->get<Strings>() : Strings{entry->get<std::string>()};
        }
        const auto match = std::find(remaining.begin(), remaining.end(), dep);
        if (match == remaining.end())
            return false;
        remaining.erase(match);
    }
    return true;
}

} // namespace

TEST_SUITE("formula_dependency_oracle") {
    TEST_CASE("stable dependency sets match the pinned Homebrew platform views") {
        const auto root = fs::path(DEN_SOURCE_DIR) / "tests" / "corpus" / "dep_oracle";
        const auto names = read_sample(root / "sample.txt");
        const auto snapshot = json::parse(read_snapshot(root / "formula.json.gz"));
        REQUIRE(snapshot.is_array());

        // The API generator evaluates the top-level record on the newest
        // supported macOS on ARM. It has no separate variation for that view.
        std::set<std::string> platforms{"arm64_golden_gate"};
        std::map<std::string, const json*> sample;
        for (const auto& formula : snapshot) {
            const auto name = formula.at("name").get<std::string>();
            if (names.contains(name))
                REQUIRE(sample.emplace(name, &formula).second);
            for (const auto& [tag, variation] : formula.at("variations").items())
                platforms.insert(tag);
        }
        REQUIRE(sample.size() == names.size());
        REQUIRE_FALSE(platforms.empty());

        std::size_t matched = 0;
        std::size_t supplemental_matched = 0;
        const bool verbose = std::getenv("DEN_DEP_ORACLE_VERBOSE") != nullptr;
        for (const auto& [name, reference] : sample) {
            CAPTURE(name);
            const auto source_path = root / "formulae" / (name + ".rb");
            std::ifstream source_file(source_path);
            REQUIRE(source_file.is_open());
            std::ostringstream source;
            source << source_file.rdbuf();
            const auto ruby = source.str();
            REQUIRE(hash_string(ruby) ==
                    reference->at("ruby_source_checksum").at("sha256").get<std::string>());

            bool same = true;
            for (const auto& tag : platforms) {
                const auto& variations = reference->at("variations");
                const auto variation = variations.find(tag);
                const auto field = [&](const char* key) -> const json& {
                    if (variation != variations.end() && variation->contains(key))
                        return variation->at(key);
                    return reference->at(key);
                };
                const auto actual = parse_formula(ruby, "/ORACLE_PREFIX/" + name, name, tag);
                std::vector<std::string> differences;
                for (const auto& [key, group] :
                     {std::pair{"build_dependencies", &actual.build_deps},
                      std::pair{"dependencies", &actual.runtime_deps},
                      std::pair{"optional_dependencies", &actual.optional_deps},
                      std::pair{"recommended_dependencies", &actual.recommended_deps},
                      std::pair{"test_dependencies", &actual.test_deps},
                      std::pair{"no_linkage_dependencies", &actual.no_linkage_deps}}) {
                    if (!equal_phase(*group, field(key)))
                        differences.emplace_back(key);
                }
                if (!equal_macos_deps(actual.uses_from_macos, field("uses_from_macos"),
                                      field("uses_from_macos_bounds")))
                    differences.emplace_back("uses_from_macos");
                if (!differences.empty()) {
                    CHECK_MESSAGE(actual.complexity != FormulaComplexity::Simple,
                                  name << " (" << tag << ") has incorrect SIMPLE dependencies: "
                                       << json(differences).dump());
                    same = false;
                    if (verbose)
                        std::cout << name << ' ' << tag << ' ' << json(differences).dump() << '\n';
                }
            }
            if (same) {
                if (kSupplemental.contains(name))
                    ++supplemental_matched;
                else
                    ++matched;
            }
        }

        std::ifstream baseline(root / "baseline.txt");
        std::size_t expected, supplemental_expected;
        REQUIRE(static_cast<bool>(baseline >> expected >> supplemental_expected));
        std::string trailing;
        CHECK_FALSE(static_cast<bool>(baseline >> trailing));
        std::cout << "dep oracle exact matches: " << matched << " / " << kDrawSize << " seeded; "
                  << supplemental_matched << " / " << kSupplemental.size() << " supplemental; "
                  << platforms.size() << " platform views\n";
        CHECK(matched == expected);
        CHECK(supplemental_matched == supplemental_expected);
    }
}

} // namespace den
