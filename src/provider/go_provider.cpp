// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#include "go_provider.h"

#include "../core/config.h"
#include "../core/error.h"
#include "../store/link.h"
#include "exec.h"

#include <cctype>

#include <spdlog/spdlog.h>

#include <array>
#include <functional>
#include <optional>
#include <string>

namespace den {

namespace {

constexpr std::string_view kProviderName = "go";

// Curated bare-name → module-path map for popular Go tools. Users may always
// pass a full module path instead; this table just spares them the typing for
// the common cases.
struct GoAlias {
    std::string_view name;
    std::string_view module_path;
};
constexpr std::array<GoAlias, 6> kAliases = {{
    {"gofumpt", "mvdan.cc/gofumpt"},
    {"golangci-lint", "github.com/golangci/golangci-lint/v2/cmd/golangci-lint"},
    {"gopls", "golang.org/x/tools/gopls"},
    {"staticcheck", "honnef.co/go/tools/cmd/staticcheck"},
    {"stringer", "golang.org/x/tools/cmd/stringer"},
    {"goimports", "golang.org/x/tools/cmd/goimports"},
}};

fs::path provider_root(const Config& config) {
    return config.den_home / "providers" / "go";
}

fs::path pkg_versioned_root(const Config& config, std::string_view name, std::string_view version) {
    return provider_root(config) / std::string(name) / std::string(version);
}

// A Go package spec is either a bare alias (`staticcheck`) or a module path
// (`honnef.co/go/tools/cmd/staticcheck`), optionally followed by `@version`
// (`@latest`, `@v0.7.0`, or a pseudo-version). The version is not part of the
// on-disk path; `go install` receives it as the `@` suffix.
struct GoSpec {
    std::string path;
    std::string version; // empty when the user did not pass @version
};

bool valid_version_token(std::string_view version) {
    if (version.empty() || version.front() == '-' || version.front() == '.' ||
        version.front() == '+') {
        return false;
    }
    for (char c : version) {
        bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '+' ||
                  c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool valid_module_or_alias(std::string_view name) {
    if (name.empty() || name.front() == '-' || name.front() == '.' || name.front() == '/') {
        return false;
    }
    if (name.back() == '/' || name.find("..") != std::string_view::npos ||
        name.find("//") != std::string_view::npos) {
        return false;
    }
    std::size_t start = 0;
    while (start <= name.size()) {
        auto slash = name.find('/', start);
        auto seg = name.substr(start, slash == std::string_view::npos ? std::string_view::npos
                                                                      : slash - start);
        if (seg.empty() || seg == "." || seg == "..") {
            return false;
        }
        for (char c : seg) {
            bool ok =
                std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.';
            if (!ok) {
                return false;
            }
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return true;
}

std::optional<GoSpec> parse_go_spec(std::string_view name) {
    std::string_view path = name;
    std::string_view version;
    auto at = name.rfind('@');
    if (at != std::string_view::npos) {
        path = name.substr(0, at);
        version = name.substr(at + 1);
        if (!valid_version_token(version)) {
            return std::nullopt;
        }
    }
    if (!valid_module_or_alias(path)) {
        return std::nullopt;
    }
    return GoSpec{std::string(path), std::string(version)};
}

// Map the user-typed name to the module path go install understands.
std::string resolve_module_path(std::string_view name) {
    if (name.find('/') != std::string_view::npos) {
        return std::string(name); // already a module path
    }
    for (const auto& a : kAliases) {
        if (a.name == name) {
            return std::string(a.module_path);
        }
    }
    // Bare, unknown name — go install almost certainly won't resolve it, but
    // let it try and surface go's own error rather than guessing.
    return std::string(name);
}

// Parse the module version from `go version -m <binary>` output, which lists a
// line of the form "\tmod\t<path>\t<version>\t<hash>".
std::string parse_module_version(const std::string& out) {
    std::string::size_type pos = 0;
    while (pos < out.size()) {
        auto eol = out.find('\n', pos);
        std::string line = out.substr(pos, eol == std::string::npos ? eol : eol - pos);
        pos = (eol == std::string::npos) ? out.size() : eol + 1;

        // Look for a "mod" field (tab-delimited, leading tab).
        auto mod = line.find("\tmod\t");
        if (mod == std::string::npos) {
            continue;
        }
        // Fields after "\tmod\t": <path>\t<version>\t...
        auto rest = line.substr(mod + 5);
        auto tab1 = rest.find('\t');
        if (tab1 == std::string::npos) {
            continue;
        }
        auto after_path = rest.substr(tab1 + 1);
        auto tab2 = after_path.find('\t');
        return after_path.substr(0, tab2);
    }
    return {};
}

} // namespace

GoProvider::GoProvider() = default;

std::string_view GoProvider::provider_name() const {
    return kProviderName;
}

bool GoProvider::accepts(std::string_view /*name*/) const {
    return false;
}

InstallResult GoProvider::install(const Config& config, std::string_view name,
                                  std::string_view version_hint) {
    auto spec = parse_go_spec(name);
    if (!spec) {
        throw UserError("go provider: invalid package name '" + std::string(name) + "'");
    }
    if (!version_hint.empty()) {
        if (!valid_version_token(version_hint)) {
            throw UserError("go provider: invalid package name '" + std::string(name) + "'");
        }
        spec->version = std::string(version_hint);
    }
    if (!tool_available("go")) {
        throw UserError("go provider: `go` not found on PATH. Install the Go toolchain to "
                        "install Go packages, or use a different provider.");
    }

    auto module_path = resolve_module_path(spec->path);
    std::string version = spec->version.empty() ? "latest" : spec->version;
    std::string target = module_path + "@" + version;

    // Binary name = last path component of the module (sans any /vN suffix is
    // handled by go itself; we use the user's bare name as the manifest key).
    auto slash = module_path.find_last_of('/');
    std::string binary = slash == std::string::npos ? module_path : module_path.substr(slash + 1);

    // Preserve the requested spec as the on-disk identity. Different
    // manifest entries for the same module can resolve to different versions.
    const auto key = package_storage_name(std::string(name));
    auto staging = provider_root(config) / key / ".staging";
    auto staging_bin = staging / "bin";
    std::error_code ec;
    fs::remove_all(staging, ec);
    fs::create_directories(staging_bin);

    // Redirect Go's caches into den's cache so installs never touch ~/go.
    auto gopath = config.cache / "go" / "gopath";
    auto gomodcache = config.cache / "go" / "modcache";
    fs::create_directories(gopath, ec);
    fs::create_directories(gomodcache, ec);

    std::map<std::string, std::string> env = {
        {"GOBIN", staging_bin.string()},
        {"GOPATH", gopath.string()},
        {"GOMODCACHE", gomodcache.string()},
        {"GOFLAGS", "-mod=mod"},
        {"GOTELEMETRY", "off"},
    };

    auto inst = run_tool({"go", "install", target}, env);
    if (inst.exit_code != 0) {
        fs::remove_all(staging, ec);
        throw UserError("go provider: `go install " + target + "` failed:\n" + inst.output);
    }

    auto installed_bin = staging_bin / binary;
    if (!fs::exists(installed_bin)) {
        // go installed something under a different binary name — pick the first
        // executable it produced so the manifest/run can still find it.
        for (const auto& e : fs::directory_iterator(staging_bin, ec)) {
            if (e.is_regular_file(ec)) {
                installed_bin = e.path();
                break;
            }
        }
    }

    std::string resolved;
    if (fs::exists(installed_bin)) {
        auto ver = run_tool({"go", "version", "-m", installed_bin.string()}, env);
        resolved = parse_module_version(ver.output);
    }
    if (!valid_version_token(resolved)) {
        resolved = version; // fall back to the requested ref ("latest" etc.)
    }

    auto dest = pkg_versioned_root(config, key, resolved);
    fs::remove_all(dest, ec);
    fs::create_directories(dest.parent_path());
    fs::rename(staging, dest, ec);
    if (ec) {
        fs::remove_all(staging, ec);
        throw InternalError("go provider: failed to move install into place: " + ec.message());
    }

    InstallResult result;
    result.resolved_version = resolved;
    return result;
}

void GoProvider::uninstall(const Config& config, std::string_view name) {
    if (!parse_go_spec(name))
        throw UserError("go provider: invalid package name '" + std::string(name) + "'");
    auto pkg_root = provider_root(config) / package_storage_name(std::string(name));
    std::error_code ec;
    fs::remove_all(pkg_root, ec);
}

std::vector<InstalledPackage> GoProvider::list_installed(const Config& config) const {
    std::vector<InstalledPackage> result;
    auto root = provider_root(config);
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        return result;
    }
    // Only package keys can own a version directory. A path segment named
    // "bin" may be part of the module name and need not contain executables.
    std::function<void(const fs::path&)> walk = [&](const fs::path& dir) {
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (entry.symlink_status(ec).type() != fs::file_type::directory) {
                continue;
            }
            auto fname = entry.path().filename().string();
            if (fname.starts_with('.')) {
                continue;
            }
            auto key = entry.path().parent_path().lexically_relative(root).generic_string();
            const bool alias =
                key != "." && !key.contains('/') &&
                resolve_module_path(key.substr(0, key.find('@'))) != key.substr(0, key.find('@'));
            if ((alias || key.contains('@')) && fs::is_directory(entry.path() / "bin", ec)) {
                if (key.ends_with('@'))
                    key.pop_back();
                result.push_back({key, fname, entry.path()});
            } else {
                walk(entry.path());
            }
        }
    };
    walk(root);
    return result;
}

fs::path GoProvider::package_root(const Config& config, std::string_view name,
                                  std::string_view version) const {
    if (!parse_go_spec(name) || !valid_version_token(version))
        return {};
    return pkg_versioned_root(config, package_storage_name(std::string(name)), version);
}

std::vector<fs::path> GoProvider::binary_paths(const Config& /*config*/,
                                               const InstalledPackage& pkg) const {
    std::vector<fs::path> paths;
    auto bin = pkg.path / "bin";
    if (fs::is_directory(bin)) {
        paths.push_back(bin);
    }
    return paths;
}

} // namespace den
