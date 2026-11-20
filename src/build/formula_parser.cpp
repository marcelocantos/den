// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#include "formula_parser.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <optional>
#include <regex>
#include <sstream>

namespace den {

namespace {

/// Extract the install method body from formula source.
/// True if `line` (already trimmed) opens a block whose matching `end`
/// lives on a later line. Ruby has two syntactic forms for this:
///
///   1. A leading keyword:  `def`, `if`, `unless`, `case`, `while`,
///      `until`, `for`, `begin`, `module`, `class`, or bare `do`.
///   2. A method call that yields a block, signalled by a trailing
///      ` do` or ` do |args|`  (e.g. `resource "x" do`,
///      `Dir.chdir("x") do`, `array.each do |i|`).
///
/// Self-closing single-line forms like `if x then y end` or
/// `foo { |x| x + 1 }` don't open a block and are filtered out by the
/// caller.
bool opens_block(const std::string& line) {
    auto is_word_boundary = [&](size_t after_kw) {
        if (after_kw >= line.size())
            return true;
        char c = line[after_kw];
        return c == ' ' || c == '\t' || c == '(' || c == ':' || c == '\0';
    };
    auto starts_with_keyword = [&](const char* kw) {
        auto n = std::string_view(kw).size();
        return line.size() >= n && line.compare(0, n, kw) == 0 && is_word_boundary(n);
    };

    // Leading keywords that open a block.
    if (starts_with_keyword("def") || starts_with_keyword("if") || starts_with_keyword("unless") ||
        starts_with_keyword("case") || starts_with_keyword("while") ||
        starts_with_keyword("until") || starts_with_keyword("for") ||
        starts_with_keyword("begin") || starts_with_keyword("module") ||
        starts_with_keyword("class"))
        return true;
    // Bare `do` at the start of a line (rare but legal).
    if (line == "do" || starts_with_keyword("do"))
        return true;

    // Trailing-do form: any line ending in ` do`, `do`, ` do |args|`
    // opens a block. We look for the last ` do` occurrence and check
    // whether what follows is either empty, just a `|...|` block-args
    // list, or a comment.
    auto find_trailing_do = [&]() -> bool {
        // Case A: line literally ends in ` do`.
        if (line.size() >= 3 && line.ends_with(" do"))
            return true;
        // Case B: line ends in ` do |...|`.
        auto bar = line.rfind('|');
        if (bar == std::string::npos || bar == 0)
            return false;
        // Walk back from `bar` to find the matching opening `|`.
        auto open_bar = line.rfind('|', bar - 1);
        if (open_bar == std::string::npos)
            return false;
        // What's before the opening `|` must end in ` do`.
        // Allow optional whitespace.
        auto before = open_bar;
        while (before > 0 && (line[before - 1] == ' ' || line[before - 1] == '\t'))
            --before;
        return before >= 3 && line.compare(before - 3, 3, " do") == 0;
    };
    if (find_trailing_do())
        return true;

    return false;
}

std::string extract_install_body(const std::string& source) {
    // Find "def install" and extract until the matching "end".
    auto pos = source.find("def install");
    if (pos == std::string::npos)
        return "";

    pos = source.find('\n', pos);
    if (pos == std::string::npos)
        return "";
    ++pos;

    // Track nesting depth to find the matching end.
    int depth = 1;
    auto start = pos;
    while (pos < source.size() && depth > 0) {
        auto line_end = source.find('\n', pos);
        if (line_end == std::string::npos)
            line_end = source.size();

        auto line = source.substr(pos, line_end - pos);

        // Trim leading whitespace.
        auto trimmed = line;
        auto first = trimmed.find_first_not_of(" \t");
        if (first != std::string::npos)
            trimmed = trimmed.substr(first);

        // A line that opens a block increments the depth, unless it
        // also closes the same block on the same line (`if x then y
        // end`, `foo do bar end`).
        if (opens_block(trimmed)) {
            bool self_closes =
                trimmed.contains(" end") || trimmed.ends_with(" end") || trimmed.ends_with(";end");
            if (!self_closes)
                ++depth;
        }
        if (trimmed == "end" || trimmed.starts_with("end ") || trimmed.starts_with("end#")) {
            --depth;
        }

        pos = line_end + 1;
    }

    return source.substr(start, pos - start - 1);
}

/// Expand Homebrew's std_configure_args for a given prefix.
std::string std_configure_args(const std::string& prefix, const std::string& lib) {
    return "--disable-debug --disable-dependency-tracking --prefix=" + prefix + " --libdir=" + lib;
}

/// Expand Homebrew's std_cmake_args for a given prefix.
std::string std_cmake_args(const std::string& prefix) {
    return "-DCMAKE_INSTALL_PREFIX=" + prefix +
           " -DCMAKE_BUILD_TYPE=Release"
           " -DCMAKE_FIND_FRAMEWORK=LAST"
           " -DCMAKE_VERBOSE_MAKEFILE=ON"
           " -Wno-dev"
           " -DBUILD_TESTING=OFF";
}

/// Expand std_meson_args.
std::string std_meson_args(const std::string& prefix, const std::string& lib) {
    return "--prefix=" + prefix + " --libdir=" + lib +
           " --buildtype=release --wrap-mode=nofallback";
}

/// Parse a Ruby system() call into a shell command string.
/// Handles: system "cmd", "arg1", "arg2", *std_configure_args
std::string parse_system_call(const std::string& line, const std::string& prefix,
                              const std::string& lib, const std::string& name) {
    // Extract everything after "system "
    auto sys_pos = line.find("system ");
    if (sys_pos == std::string::npos)
        return "";

    auto args_str = line.substr(sys_pos + 7);

    // Comments are already stripped during line joining.
    // Split by comma, handling quoted strings.
    std::vector<std::string> parts;
    std::string current;
    bool in_quote = false;
    for (size_t i = 0; i < args_str.size(); ++i) {
        char c = args_str[i];
        if (c == '"' && (i == 0 || args_str[i - 1] != '\\')) {
            in_quote = !in_quote;
        } else if (c == ',' && !in_quote) {
            parts.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }
    if (!current.empty())
        parts.push_back(current);

    // Process each part.
    std::string cmd;
    for (auto& part : parts) {
        // Trim whitespace.
        auto start = part.find_first_not_of(" \t\n");
        if (start == std::string::npos)
            continue;
        part = part.substr(start);
        auto end = part.find_last_not_of(" \t\n");
        if (end != std::string::npos)
            part = part.substr(0, end + 1);

        // Handle special expansions.
        if (part == "*std_configure_args") {
            cmd += " " + std_configure_args(prefix, lib);
        } else if (part == "*std_cmake_args") {
            cmd += " " + std_cmake_args(prefix);
        } else if (part == "*std_meson_args") {
            cmd += " " + std_meson_args(prefix, lib);
        } else {
            // Substitute #{prefix}, #{lib}, #{bin}, etc.
            std::string val = part;
            auto replace_all = [](std::string& s, const std::string& from, const std::string& to) {
                size_t pos = 0;
                while ((pos = s.find(from, pos)) != std::string::npos) {
                    s.replace(pos, from.size(), to);
                    pos += to.size();
                }
            };

            replace_all(val, "#{prefix}", prefix);
            replace_all(val, "#{lib}", lib + "/lib");
            replace_all(val, "#{bin}", prefix + "/bin");
            replace_all(val, "#{include}", prefix + "/include");
            replace_all(val, "#{share}", prefix + "/share");
            replace_all(val, "#{sbin}", prefix + "/sbin");
            replace_all(val, "#{libexec}", prefix + "/libexec");
            replace_all(val, "#{man}", prefix + "/share/man");
            replace_all(val, "#{pkgshare}", prefix + "/share/" + name);
            replace_all(val, "#{etc}", prefix + "/etc");
            replace_all(val, "#{var}", prefix + "/var");
            replace_all(val, "#{rpath}", "@loader_path/../lib");

            if (!cmd.empty())
                cmd += " ";
            cmd += val;
        }
    }

    return cmd;
}

/// Strip Ruby interpolation so a leading-keyword test (e.g. "if") doesn't
/// misfire on a quoted string that happens to contain those characters.
bool line_starts_with_keyword(const std::string& line, const std::string& keyword) {
    if (!line.starts_with(keyword))
        return false;
    if (line.size() == keyword.size())
        return true;
    char next = line[keyword.size()];
    // The keyword must be a whole word, not a prefix of something else
    // (e.g. "iffy", "doctor", "case_insensitive"). Allow space, tab,
    // EOL, or an opening paren / brace.
    return next == ' ' || next == '\t' || next == '(' || next == '{' || next == ':';
}

/// Does the logical line end in a Ruby trailing conditional modifier
/// (`if`, `unless`, `while`, `until`)? These attach a predicate to an
/// arbitrary statement (`system "cmd" if build.head?`) and are a
/// silent-drop hazard: without this check the `system` branch would
/// happily parse the left-hand side as a plain invocation and fold the
/// `if build.head?` tail into the command's argument list.
///
/// We approximate by finding the rightmost match for ` if `, ` unless `,
/// ` while `, ` until ` that sits outside a double-quoted string, then
/// checking that what follows is a non-empty expression. String
/// boundaries are tracked by counting unescaped quotes; this is good
/// enough for Homebrew install bodies, which don't nest heredocs or
/// single-quoted strings containing double quotes.
bool has_trailing_conditional(const std::string& line) {
    static constexpr std::string_view kws[] = {" if ", " unless ", " while ", " until "};
    for (auto kw : kws) {
        auto pos = line.rfind(kw);
        if (pos == std::string::npos)
            continue;
        // Count unescaped double-quotes before `pos`. If odd, `pos` is
        // inside a string literal and doesn't open a modifier.
        int quotes = 0;
        for (size_t i = 0; i < pos; ++i) {
            if (line[i] == '"' && (i == 0 || line[i - 1] != '\\'))
                ++quotes;
        }
        if (quotes % 2 != 0)
            continue;
        // The condition expression must be non-empty.
        auto cond_start = pos + kw.size();
        while (cond_start < line.size() && (line[cond_start] == ' ' || line[cond_start] == '\t'))
            ++cond_start;
        if (cond_start < line.size())
            return true;
    }
    return false;
}

/// Does a logical line contain an unhandled DSL construct? Returns the
/// construct name to record, or empty if the line is plain. The returned
/// name identifies *why* the formula is complex, for explainability.
std::string detect_complexity_construct(const std::string& line) {
    // Trailing conditional modifiers come first: they can attach to any
    // statement (including `system`), and every subsequent branch needs
    // to treat them as "unhandled" rather than silently absorbing them.
    if (has_trailing_conditional(line))
        return "trailing-conditional";
    // Conditional / control flow.
    if (line_starts_with_keyword(line, "if"))
        return "if";
    if (line_starts_with_keyword(line, "unless"))
        return "unless";
    if (line_starts_with_keyword(line, "case"))
        return "case";
    if (line_starts_with_keyword(line, "begin"))
        return "begin";
    // Platform / arch gates — these are part of the install body in modern
    // formulae and must never be silently skipped.
    if (line_starts_with_keyword(line, "on_macos"))
        return "on_macos";
    if (line_starts_with_keyword(line, "on_linux"))
        return "on_linux";
    if (line_starts_with_keyword(line, "on_arm"))
        return "on_arm";
    if (line_starts_with_keyword(line, "on_intel"))
        return "on_intel";
    if (line_starts_with_keyword(line, "on_big_sur") ||
        line_starts_with_keyword(line, "on_monterey") ||
        line_starts_with_keyword(line, "on_ventura") ||
        line_starts_with_keyword(line, "on_sonoma") ||
        line_starts_with_keyword(line, "on_sequoia") ||
        line_starts_with_keyword(line, "on_tahoe") ||
        line_starts_with_keyword(line, "on_golden_gate"))
        return "on_macos_version";
    // Top-level DSL blocks that can appear in install.
    if (line_starts_with_keyword(line, "resource"))
        return "resource";
    if (line_starts_with_keyword(line, "patch"))
        return "patch";
    if (line_starts_with_keyword(line, "inreplace"))
        return "inreplace";
    if (line_starts_with_keyword(line, "bottle"))
        return "bottle";
    // Generic do-block (e.g. `Dir.chdir("foo") do`). We cannot reason
    // about what the block does without a real evaluator.
    if (line.ends_with(" do") || line.ends_with("|") || line.starts_with("do "))
        return "do";
    return "";
}

// The published stable dependency groups come from class-body declarations.
// Platform blocks are evaluated for the requested tag. A declaration in an
// unrecognised conditional scope requires Ruby.

bool is_ascii_word(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

bool is_ident_start(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

std::string trim_ws(std::string s) {
    size_t begin = 0;
    while (begin < s.size() && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r'))
        ++begin;
    size_t end = s.size();
    while (end > begin && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r'))
        --end;
    return s.substr(begin, end - begin);
}

std::string strip_ruby_comment(const std::string& line) {
    bool in_string = false;
    std::string out;
    out.reserve(line.size());
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (c == '"' && (i == 0 || line[i - 1] != '\\')) {
            in_string = !in_string;
            out.push_back(c);
        } else if (c == '#' && !in_string) {
            if (i + 1 < line.size() && line[i + 1] == '{')
                out.push_back(c);
            else
                break;
        } else {
            out.push_back(c);
        }
    }
    return trim_ws(out);
}

bool starts_with_word(const std::string& line, const char* keyword) {
    auto n = std::char_traits<char>::length(keyword);
    if (line.size() < n || line.compare(0, n, keyword) != 0)
        return false;
    if (line.size() == n)
        return true;
    char c = line[n];
    return c == ' ' || c == '\t' || c == '(' || c == ':';
}

bool contains_dependency_call(std::string_view line) {
    char quote = '\0';
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (quote) {
            if (c == '\\')
                ++i;
            else if (c == quote)
                quote = '\0';
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            continue;
        }
        if (i > 0 && is_ascii_word(line[i - 1]))
            continue;
        for (const std::string_view keyword : {"depends_on", "uses_from_macos"}) {
            const auto end = i + keyword.size();
            if (line.substr(i).starts_with(keyword) &&
                (end == line.size() || !is_ascii_word(line[end])))
                return true;
        }
    }
    return false;
}

bool contains_do_word(const std::string& line) {
    for (size_t i = 0; i + 2 <= line.size(); ++i) {
        if (line.compare(i, 2, "do") != 0)
            continue;
        bool left_bound = i == 0 || !is_ascii_word(line[i - 1]);
        bool right_bound = i + 2 == line.size() || !is_ascii_word(line[i + 2]);
        if (left_bound && right_bound)
            return true;
    }
    return false;
}

std::string block_opener_kind(const std::string& line) {
    if (line.starts_with("depends_on"))
        return {};
    for (const char* keyword :
         {"def", "class", "module", "if", "unless", "while", "until", "case", "begin", "for"}) {
        if (starts_with_word(line, keyword))
            return keyword;
    }
    if (!contains_do_word(line))
        return {};
    if (!is_ident_start(line.empty() ? '\0' : line[0]))
        return "do";
    size_t end = 1;
    while (end < line.size() && (is_ascii_word(line[end]) || line[end] == '@'))
        ++end;
    return line.substr(0, end);
}

enum class DependencyScope { Active, Inactive, Dynamic };

DependencyScope dependency_scope(const std::string& kind, const std::string& opener,
                                 std::string_view platform_tag) {
    using enum DependencyScope;
    if (kind == "head" || kind == "bottle" || kind == "resource" || kind == "def" ||
        kind == "patch")
        return Inactive;
    if (kind == "if" || kind == "unless" || kind == "case" || kind == "while" || kind == "until" ||
        kind == "for")
        return Dynamic;

    const bool linux = platform_tag.ends_with("_linux");
    if (kind == "on_linux")
        return linux ? Active : Inactive;
    if (kind == "on_macos")
        return linux ? Inactive : Active;
    const bool arm = platform_tag.empty() || platform_tag.starts_with("arm64_");
    if (kind == "on_arm")
        return arm ? Active : Inactive;
    if (kind == "on_intel")
        return arm ? Inactive : Active;
    if (!kind.starts_with("on_"))
        return Active;

    // Homebrew MacOSVersion::RELEASES, ordered from oldest to newest.
    static constexpr std::array<std::string_view, 12> releases{
        "el_capitan", "sierra",  "high_sierra", "mojave",  "catalina", "big_sur",
        "monterey",   "ventura", "sonoma",      "sequoia", "tahoe",    "golden_gate",
    };
    auto release = std::ranges::find(releases, std::string_view(kind).substr(3));
    if (release == releases.end())
        return Dynamic;
    if (linux)
        return Inactive;
    auto current = std::ranges::find(
        releases, platform_tag.starts_with("arm64_") ? platform_tag.substr(6) : platform_tag);
    if (current == releases.end())
        return Dynamic;
    const auto modifier = trim_ws(opener.substr(kind.size(), opener.size() - kind.size() - 2));
    if (modifier.empty())
        return current == release ? Active : Inactive;
    if (modifier == ":or_older")
        return current <= release ? Active : Inactive;
    if (modifier == ":or_newer")
        return current >= release ? Active : Inactive;
    return Dynamic;
}

bool is_dep_phase(const std::string& tag) {
    return tag == "build" || tag == "test" || tag == "optional" || tag == "recommended";
}

std::vector<std::string>& dep_bucket(ParsedFormula& result, const std::string& phase) {
    if (phase == "build")
        return result.build_deps;
    if (phase == "test")
        return result.test_deps;
    if (phase == "optional")
        return result.optional_deps;
    if (phase == "recommended")
        return result.recommended_deps;
    return result.runtime_deps;
}

void add_unique_dep(std::vector<std::string>& bucket, const std::string& name) {
    for (const auto& existing : bucket) {
        if (existing == name)
            return;
    }
    bucket.push_back(name);
}

bool symbol_requirement(const std::string& rest) {
    for (const char* symbol : {":macos", ":linux", ":arch"}) {
        auto n = std::char_traits<char>::length(symbol);
        if (rest.size() >= n && rest.compare(0, n, symbol) == 0 &&
            (rest.size() == n || !is_ascii_word(rest[n])))
            return true;
    }
    return false;
}

bool keyword_requirement(const std::string& rest) {
    for (const char* keyword : {"macos", "xcode", "arch", "linux", "maximum_macos"}) {
        auto n = std::char_traits<char>::length(keyword);
        if (rest.size() < n || rest.compare(0, n, keyword) != 0)
            continue;
        size_t i = n;
        while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t'))
            ++i;
        if (i < rest.size() && rest[i] == ':')
            return true;
    }
    return false;
}

bool has_dep_modifier(const std::string& rest) {
    for (const char* keyword : {" if ", " unless "}) {
        auto pos = rest.find(keyword);
        if (pos == std::string::npos)
            continue;
        int quotes = 0;
        for (size_t i = 0; i < pos; ++i) {
            if (rest[i] == '"')
                ++quotes;
        }
        if (quotes % 2 == 0)
            return true;
    }
    return false;
}

// Major component of OS::Mac::CLT.latest_clang_version (Homebrew
// os/mac/xcode.rb). DevelopmentTools.clang_build_version returns that
// component while a macOS bottle tag is being simulated. big_sur is the
// method's fallback. Linux and unknown tags stay unresolved.
std::optional<int> simulated_clang_build_version(std::string_view platform_tag) {
    if (platform_tag.empty() || platform_tag.ends_with("_linux"))
        return std::nullopt;
    if (platform_tag.starts_with("arm64_"))
        platform_tag.remove_prefix(6);
    static constexpr std::pair<std::string_view, int> kBuilds[] = {
        {"golden_gate", 2100}, {"tahoe", 2100},    {"sequoia", 1700}, {"sonoma", 1600},
        {"ventura", 1500},     {"monterey", 1400}, {"big_sur", 1300},
    };
    for (const auto& [release, build] : kBuilds) {
        if (platform_tag == release)
            return build;
    }
    return std::nullopt;
}

bool clang_version_holds(int clang, std::string_view op, int threshold) {
    if (op == "<=")
        return clang <= threshold;
    if (op == ">=")
        return clang >= threshold;
    if (op == "<")
        return clang < threshold;
    if (op == ">")
        return clang > threshold;
    if (op == "==")
        return clang == threshold;
    return false;
}

// A trailing `if DevelopmentTools.clang_build_version <op> <integer>`.
// Returns false when `guard` is some other condition.
bool parse_clang_build_guard(const std::string& guard, std::string& op, int& threshold) {
    static const std::regex pattern(
        R"(^DevelopmentTools\.clang_build_version[ \t]*(<=|>=|==|<|>)[ \t]*([0-9]+)[ \t]*$)");
    std::smatch match;
    if (!std::regex_match(guard, match, pattern))
        return false;
    op = match[1].str();
    threshold = 0;
    for (char c : match[2].str())
        threshold = threshold * 10 + (c - '0');
    return true;
}

bool consume_arrow(std::string& tail) {
    if (!tail.starts_with("=>"))
        return true;
    tail = trim_ws(tail.substr(2));
    return true;
}

bool parse_single_tag(std::string tail, std::string& tag) {
    consume_arrow(tail);
    if (tail.empty() || tail[0] != ':')
        return false;
    size_t end = 1;
    while (end < tail.size() && ((tail[end] >= 'a' && tail[end] <= 'z') || tail[end] == '_'))
        ++end;
    if (end == 1 || !trim_ws(tail.substr(end)).empty())
        return false;
    tag = tail.substr(1, end - 1);
    return true;
}

bool parse_tag_list(std::string tail, std::vector<std::string>& tags) {
    consume_arrow(tail);
    if (tail.empty() || tail[0] != '[')
        return false;
    auto close = tail.rfind(']');
    if (close == std::string::npos || !trim_ws(tail.substr(close + 1)).empty())
        return false;
    auto inner = trim_ws(tail.substr(1, close - 1));
    while (!inner.empty()) {
        const auto comma = inner.find(',');
        auto token = trim_ws(inner.substr(0, comma));
        std::string tag;
        if (!token.starts_with(':') || !parse_single_tag(token, tag))
            return false;
        tags.push_back(std::move(tag));
        if (comma == std::string::npos)
            break;
        inner = trim_ws(inner.substr(comma + 1));
    }
    return !tags.empty();
}

bool record_dep_tags(ParsedFormula& result, const std::string& name,
                     const std::vector<std::string>& tags) {
    std::vector<std::string> phases;
    for (const auto& tag : tags) {
        if (tag == "no_linkage")
            continue;
        if (!is_dep_phase(tag))
            return false;
        phases.push_back(tag);
    }
    if (phases.empty())
        phases.push_back("runtime");
    for (const auto& phase : phases)
        add_unique_dep(dep_bucket(result, phase), name);
    if (std::ranges::find(tags, "no_linkage") != tags.end())
        add_unique_dep(result.no_linkage_deps, name);
    return true;
}

// Returns true when the line is an unrecognised depends_on in a block
// the published JSON would have included.
bool take_depends_line(const std::string& line, ParsedFormula& result,
                       std::string_view platform_tag) {
    constexpr std::string_view kKeyword = "depends_on";
    if (!starts_with_word(line, "depends_on"))
        return false;
    auto rest = trim_ws(line.substr(kKeyword.size()));
    if (has_dep_modifier(rest)) {
        auto pos = rest.find(" if ");
        int quotes = 0;
        bool quoted = false;
        if (pos != std::string::npos) {
            for (size_t i = 0; i < pos; ++i) {
                if (rest[i] == '"')
                    ++quotes;
            }
            quoted = quotes % 2 != 0;
        }
        if (pos == std::string::npos || quoted)
            return true;
        std::string op;
        int threshold = 0;
        if (!parse_clang_build_guard(trim_ws(rest.substr(pos + 4)), op, threshold))
            return true;
        auto clang = simulated_clang_build_version(platform_tag);
        if (!clang || !clang_version_holds(*clang, op, threshold)) {
            if (!clang)
                return true;
            return false;
        }
        rest = trim_ws(rest.substr(0, pos));
    }
    if (symbol_requirement(rest) || keyword_requirement(rest))
        return false;
    if (rest.empty() || rest[0] != '"')
        return true;
    auto close = rest.find('"', 1);
    if (close == std::string::npos)
        return true;
    auto name = rest.substr(1, close - 1);
    if (name.empty() ||
        name.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./@+-") !=
            std::string::npos)
        return true;
    auto tail = trim_ws(rest.substr(close + 1));
    if (tail.empty()) {
        add_unique_dep(result.runtime_deps, name);
        return false;
    }
    if (!tail.starts_with("=>"))
        return true;
    std::string tag;
    if (parse_single_tag(tail, tag))
        return !record_dep_tags(result, name, {tag});
    std::vector<std::string> tags;
    if (parse_tag_list(tail, tags))
        return !record_dep_tags(result, name, tags);
    return true;
}

bool take_macos_provided_dep(const std::string& line, ParsedFormula& result) {
    static const std::regex declaration(
        R"re(^uses_from_macos[ \t]+"([a-zA-Z0-9_./@+-]+)"(?:[ \t]*=>[ \t]*(:[a-z_]+|\[[ :a-z_,]+\]))?(?:,[ \t]*since:[ \t]*:([a-z_]+))?$)re");
    std::smatch match;
    if (!std::regex_match(line, match, declaration))
        return false;
    MacOSProvidedDependency dep{match[1].str(), {}, match[3].str()};
    if (match[2].matched) {
        std::string single;
        auto spec = match[2].str();
        if (parse_single_tag(spec, single))
            dep.tags.push_back(single);
        else if (!parse_tag_list(spec, dep.tags))
            return false;
        for (const auto& tag : dep.tags) {
            if (!is_dep_phase(tag) && tag != "no_linkage")
                return false;
        }
    }
    if (std::find(result.uses_from_macos.begin(), result.uses_from_macos.end(), dep) ==
        result.uses_from_macos.end())
        result.uses_from_macos.push_back(std::move(dep));
    return true;
}

void extract_dependencies(const std::string& source, ParsedFormula& result,
                          std::string_view platform_tag) {
    struct Frame {
        std::string kind;
        std::string opener;
    };
    std::vector<Frame> stack;
    static const std::regex subclass(
        R"(^class[ \t]+[A-Z][a-zA-Z0-9_:]*[ \t]*<[ \t]*((?:::)?[A-Z][a-zA-Z0-9_:]*)[ \t]*$)");
    int line_no = 0;
    std::istringstream raw(source);
    std::string raw_line;
    while (std::getline(raw, raw_line)) {
        ++line_no;
        auto line = strip_ruby_comment(raw_line);
        if (line.empty() || line.starts_with("#"))
            continue;
        if (line == "end" || line.starts_with("end ") || line.starts_with("end#")) {
            if (!stack.empty())
                stack.pop_back();
            continue;
        }
        bool skip = false;
        bool dynamic_scope = false;
        for (const auto& frame : stack) {
            const auto scope = dependency_scope(frame.kind, frame.opener, platform_tag);
            skip |= scope == DependencyScope::Inactive;
            dynamic_scope |= scope == DependencyScope::Dynamic;
        }
        if (!skip) {
            const bool system_dep = starts_with_word(line, "uses_from_macos");
            bool unrecognised = false;
            if (system_dep)
                unrecognised = dynamic_scope || !take_macos_provided_dep(line, result);
            else if (starts_with_word(line, "depends_on"))
                unrecognised = dynamic_scope || take_depends_line(line, result, platform_tag);
            else if (line.find("depends_on") != std::string::npos ||
                     line.find("uses_from_macos") != std::string::npos)
                unrecognised = contains_dependency_call(line);
            if (unrecognised) {
                result.complexity_markers.push_back(
                    {system_dep ? "uses_from_macos" : "depends_on", line_no, line});
                result.complexity = FormulaComplexity::Complex;
            }
        }
        auto kind = block_opener_kind(line);
        if (kind == "class") {
            std::smatch match;
            if (std::regex_match(line, match, subclass) && match[1] != "Formula" &&
                match[1] != "::Formula") {
                result.complexity_markers.push_back({"formula-inheritance", line_no, line});
                result.complexity = FormulaComplexity::Complex;
            }
        }
        if (!kind.empty() && line.find(" end") == std::string::npos)
            stack.push_back({kind, line});
    }
}

} // namespace

const char* to_string(FormulaComplexity c) {
    switch (c) {
    case FormulaComplexity::Simple:
        return "simple";
    case FormulaComplexity::Complex:
        return "complex";
    case FormulaComplexity::Unsupported:
        return "unsupported";
    }
    return "?";
}

ParsedFormula parse_formula(const std::string& brew_cat_output, const std::string& prefix,
                            const std::string& name, std::string_view platform_tag) {
    ParsedFormula result;
    // Optimistic default: downgraded to Complex on any unhandled construct,
    // or left as Unsupported if the formula has no install body at all.
    result.complexity = FormulaComplexity::Simple;
    // Class-body depends_on are independent of the install body. Collect
    // them first so a formula with no install method still reports the
    // dependencies the published JSON lists. An unrecognised form sets
    // Complex here; a missing install body overwrites that with
    // Unsupported below.
    extract_dependencies(brew_cat_output, result, platform_tag);
    std::string lib = prefix + "/lib";

    // Extract source URL and SHA256.
    std::smatch match;
    std::regex url_re(R"RE(url\s+"([^"]+)")RE");
    if (std::regex_search(brew_cat_output, match, url_re))
        result.source_url = match[1].str();

    std::regex sha_re(R"RE(sha256\s+"([0-9a-f]{64})")RE");
    if (std::regex_search(brew_cat_output, match, sha_re))
        result.source_sha256 = match[1].str();

    // Parse the install method.
    auto body = extract_install_body(brew_cat_output);
    if (body.empty()) {
        SPDLOG_WARN("no install method found in formula for {}", name);
        result.complexity = FormulaComplexity::Unsupported;
        result.complexity_markers.push_back({"missing-install", 0, "no `def install` block found"});
        return result;
    }

    // Join continuation lines (lines ending with comma). Each entry is
    // paired with the 1-based line number it started on, so complexity
    // markers can point at the offending construct.
    struct LogicalLine {
        std::string text;
        int start_line;
    };
    std::vector<LogicalLine> lines;
    {
        std::istringstream raw(body);
        std::string raw_line;
        std::string accum;
        int accum_start = 0;
        int current_line = 0;
        while (std::getline(raw, raw_line)) {
            ++current_line;
            auto first = raw_line.find_first_not_of(" \t");
            if (first == std::string::npos)
                continue;
            auto trimmed = raw_line.substr(first);
            // Remove inline comments (but not #{} Ruby interpolation).
            // A comment starts with " #" where # is NOT followed by {.
            for (size_t i = 1; i < trimmed.size(); ++i) {
                if (trimmed[i] == '#' && trimmed[i - 1] == ' ') {
                    // Skip #{} interpolation.
                    if (i + 1 < trimmed.size() && trimmed[i + 1] == '{')
                        continue;
                    // Check we're not inside a quoted string.
                    int quotes = 0;
                    for (size_t j = 0; j < i; ++j)
                        if (trimmed[j] == '"')
                            ++quotes;
                    if (quotes % 2 == 0) {
                        trimmed = trimmed.substr(0, i);
                        break;
                    }
                }
            }

            // Trim trailing whitespace after comment removal.
            while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t'))
                trimmed.pop_back();

            if (accum.empty()) {
                accum = trimmed;
                accum_start = current_line;
            } else {
                accum += " " + trimmed;
            }

            // If accumulated line ends with comma, it continues on the next line.
            auto accum_trimmed = accum;
            while (!accum_trimmed.empty() &&
                   (accum_trimmed.back() == ' ' || accum_trimmed.back() == '\t'))
                accum_trimmed.pop_back();
            if (!accum_trimmed.empty() && accum_trimmed.back() == ',') {
                accum = accum_trimmed;
                continue;
            }

            lines.push_back({accum_trimmed, accum_start});
            accum.clear();
            accum_start = 0;
        }
        if (!accum.empty())
            lines.push_back({accum, accum_start});
    }

    // Process joined lines.
    for (const auto& ll : lines) {
        const auto& trimmed = ll.text;

        // Comments are not load-bearing.
        if (trimmed.starts_with("#"))
            continue;

        // Scope/structure tokens from previously-opened blocks. `else`/`end`/
        // closing braces on their own are not unhandled constructs — they're
        // the tail of a construct the parser already flagged when it saw the
        // opening keyword.
        if (trimmed == "else" || trimmed.starts_with("else ") || trimmed.starts_with("elsif ") ||
            trimmed == "end" || trimmed.starts_with("end ") || trimmed.starts_with("end#") ||
            trimmed == "}" || trimmed == ")" || trimmed.starts_with("| ") || trimmed == "|")
            continue;

        // Known DSL constructs the parser does not handle: emit a marker
        // and downgrade the verdict. Keep reading so every offender is
        // collected — callers get a full picture of *why* a formula is
        // complex, not just the first trigger.
        if (auto construct = detect_complexity_construct(trimmed); !construct.empty()) {
            result.complexity_markers.push_back({construct, ll.start_line, trimmed});
            result.complexity = FormulaComplexity::Complex;
            continue;
        }

        // ENV modifications.
        if (trimmed.starts_with("ENV.append") || trimmed.starts_with("ENV.prepend") ||
            trimmed.starts_with("ENV[")) {
            // Extract key=value from ENV.append "KEY", "value"
            std::regex env_re(R"RE(ENV\.\w+\s+"(\w+)",\s+"([^"]+)")RE");
            if (std::regex_search(trimmed, match, env_re)) {
                auto val = match[2].str();
                // 🎯T57: any `#{...}` we can't resolve is a silent drop.
                // The ENV branch does no substitution at all (all known
                // formula-path tokens would still appear literal), so we
                // simply refuse if the value contains any interpolation.
                if (val.find("#{") != std::string::npos) {
                    result.complexity_markers.push_back({"interpolation", ll.start_line, trimmed});
                    result.complexity = FormulaComplexity::Complex;
                    continue;
                }
                result.env_settings.push_back(match[1].str() + "+=" + val);
                continue;
            }
            // An ENV mutation we can't decode is an unhandled construct.
            result.complexity_markers.push_back({"ENV", ll.start_line, trimmed});
            result.complexity = FormulaComplexity::Complex;
            continue;
        }

        // system calls — the main build commands.
        if (trimmed.starts_with("system ")) {
            auto cmd = parse_system_call(trimmed, prefix, lib, name);
            if (cmd.empty()) {
                // A `system` line the parser couldn't decode is still
                // an unhandled construct — don't drop it on the floor.
                result.complexity_markers.push_back({"system", ll.start_line, trimmed});
                result.complexity = FormulaComplexity::Complex;
                continue;
            }
            // 🎯T57: after substitution, any surviving `#{...}` is an
            // interpolation the parser couldn't resolve (e.g. `#{ENV.cc}`,
            // `#{Formula["openssl@3"].opt_prefix}`). Passing it through as
            // a literal shell token is a silent-drop soundness bug.
            if (cmd.find("#{") != std::string::npos) {
                result.complexity_markers.push_back({"interpolation", ll.start_line, trimmed});
                result.complexity = FormulaComplexity::Complex;
                continue;
            }
            result.build_commands.push_back(cmd);
            continue;
        }

        // mkdir_p — directory manipulation.
        if (trimmed.starts_with("mkdir_p ")) {
            std::regex mkdir_re(R"RE(mkdir_p\s+"([^"]+)")RE");
            if (std::regex_search(trimmed, match, mkdir_re)) {
                auto dir = match[1].str();
                auto replace_prefix = [&](std::string& s) {
                    size_t p = 0;
                    while ((p = s.find("#{prefix}", p)) != std::string::npos)
                        s.replace(p, 9, prefix);
                };
                replace_prefix(dir);
                // 🎯T57: `mkdir_p` only substitutes `#{prefix}`. Any other
                // surviving interpolation (`#{pkgshare}`, `#{buildpath}`,
                // etc.) must refuse rather than exec `mkdir -p "#{…}"`.
                if (dir.find("#{") != std::string::npos) {
                    result.complexity_markers.push_back({"interpolation", ll.start_line, trimmed});
                    result.complexity = FormulaComplexity::Complex;
                    continue;
                }
                result.build_commands.push_back("mkdir -p " + dir);
                continue;
            }
            result.complexity_markers.push_back({"mkdir_p", ll.start_line, trimmed});
            result.complexity = FormulaComplexity::Complex;
            continue;
        }

        // Anything else is an unhandled statement. Record it so we never
        // silently drop install-method logic the parser does not understand.
        result.complexity_markers.push_back({"unknown-statement", ll.start_line, trimmed});
        result.complexity = FormulaComplexity::Complex;
    }

    return result;
}

} // namespace den
