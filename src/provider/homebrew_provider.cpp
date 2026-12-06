// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#include "homebrew_provider.h"
#include "../core/operation_lock.h"

#include "../build/relocate.h"
#include "../build/source_plan.h"
#include "../cask/cask.h"
#include "../core/config.h"
#include "../core/error.h"
#include "../core/path_component.h"
#include "../download/archive.h"
#include "../download/fetch.h"
#include "../env/environment.h"
#include "../env/manifest.h"
#include "../index/bottle_cellar.h"
#include "../index/dep_resolve.h"
#include "../platform/platform.h"
#include "../store/link.h"
#include "../store/store.h"
#include "../tap/url_formula.h"
#include "../trust/degraded_installs.h"
#include "../trust/trust_model.h"
#include "../trust/unattended.h"

#include <curl/curl.h>
#include <spdlog/spdlog.h>

#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <strings.h>
#include <vector>

namespace den {

namespace {

// "ffmpeg" → "homebrew/core/ffmpeg"; "python@3.12" → "homebrew/core/python/3.12"
std::string ghcr_repo_path(const std::string& name) {
    std::string path = name;
    auto at = path.find('@');
    if (at != std::string::npos) {
        path[at] = '/';
    }
    return "homebrew/core/" + path;
}

bool is_ghcr_url(const std::string& url) {
    std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> parsed(curl_url(), &curl_url_cleanup);
    if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), 0) != CURLUE_OK)
        return false;
    char* value = nullptr;
    if (curl_url_get(parsed.get(), CURLUPART_HOST, &value, 0) != CURLUE_OK)
        return false;
    std::unique_ptr<char, decltype(&curl_free)> host(value, &curl_free);
    return ::strcasecmp(host.get(), "ghcr.io") == 0;
}

fs::path fetch_bottle(const Package& pkg, const Package::Archive& archive,
                      const fs::path& cache_dir) {
    if (archive.url.empty() || is_ghcr_url(archive.url))
        return fetch_ghcr_blob(ghcr_repo_path(pkg.name), archive.sha256, cache_dir);
    return fetch_archive(archive.url, archive.sha256, cache_dir);
}

} // namespace

fs::path find_bottle_keg_dir(const fs::path& extract_root, const std::string& name,
                             const std::string& version) {
    std::error_code ec;
    const auto exact = package_path(extract_root, name, version);
    if (fs::is_directory(exact, ec)) {
        return exact;
    }
    fs::path match;
    for (const auto& e : fs::directory_iterator(exact.parent_path(), ec)) {
        if (!e.is_directory()) {
            continue;
        }
        const auto d = e.path().filename().string();
        if (d == version || d.starts_with(version + "_")) {
            if (!match.empty()) {
                return {}; // ambiguous
            }
            match = e.path();
        }
    }
    return match;
}

namespace {

bool install_one(const Config& config, const Package& pkg);

// Tap-qualified packages ("user/repo/name") install into Cellar/<name>.
bool install_one_qualified(const Config& config, const Package& pkg) {
    if (keg_name(pkg.name) == pkg.name)
        return install_one(config, pkg);
    Package keg = pkg;
    keg.name = keg_name(pkg.name);
    return install_one(config, keg);
}

bool install_one(const Config& config, const Package& pkg) {
    // Covers crash recovery, pour, relocation and receipt publication even
    // when this provider is invoked outside the CLI (or from another home).
    StoreMutationLock operation(config.store);
    register_store_home(config.store, config.den_home);
    // Cask / app packages take a completely different path from Cellar bottles.
    // Dispatch before any bottle-tag / GHCR logic so "default" archives and
    // DMG/ZIP/PKG artifacts are handled by the cask installer.
    if (pkg.artifact_type == ArtifactType::App || !pkg.cask_artifacts.empty()) {
#ifndef __APPLE__
        throw UserError("casks are not supported on Linux (macOS only)");
#else
        install_cask(config, pkg);
        return true;
#endif
    }

    {
        // A crash after rename and before relocation leaves the marker. That
        // directory is not installed: remove it and pour again. A legacy keg
        // has no marker and is left alone.
        auto existing = package_path(config.store, pkg.name, pkg.version);
        if (pour_is_incomplete(existing)) {
            std::error_code ec;
            fs::remove_all(existing, ec);
            if (ec || fs::exists(existing))
                throw UserError("cannot remove unfinished keg '" + existing.string() + "'");
        }
    }

    if (is_installed(config.store, pkg.name, pkg.version)) {
        SPDLOG_DEBUG("{} {} already installed", pkg.name, pkg.version);
        // A keg poured before den maintained opt links (or by a Homebrew
        // that has since lost the link) still needs <prefix>/opt/<name>.
        ensure_prefix_opt_link(config.store, pkg.name,
                               package_path(config.store, pkg.name, pkg.version));
        return false;
    }

    // Tap formulae that ship a prebuilt download instead of a bottle.
    if (pkg.archives.empty() && pkg.url_install) {
        install_url_formula(config, pkg);
        return true;
    }

    std::vector<std::string> available_tags;
    for (const auto& [tag, _] : pkg.archives)
        available_tags.push_back(tag);

    auto best = best_archive_tag(config.arch, config.macos_version, available_tags);
    if (!best) {
        throw UserError("no archive available for " + pkg.name + " " + pkg.version +
                        " on this platform");
    }

    const auto& archive = pkg.archives.at(*best);

    // Like Homebrew, only :any / :any_skip_relocation bottles pour anywhere.
    // A bottle built for a fixed Cellar (e.g. /opt/homebrew/Cellar) has that
    // path compiled in, so refuse before downloading rather than pour a keg
    // that can't work.
    if (!bottle_pours_into(*best, archive, config.store)) {
        throw UserError(
            fixed_cellar_refusal(pkg, *best, required_bottle_cellar(*best, archive), config.store));
    }

    // 🎯T42/T64: trust cross-check BEFORE we download or extract.
    //
    // Source A is the hash Homebrew's API gave us (archive.sha256, baked into
    // the index). Source B is den's replica snapshot — the LOCAL copy shipped
    // with den (or a <den_home>/trust override); nothing is fetched here.
    // Replica entries are seeded by CI from formulae.brew.sh's own hashes,
    // each confirmed by pulling the bottle from GHCR, so B catches A changing
    // a hash after the snapshot was taken, not a bottle that was already bad
    // when it was seeded.
    //
    // A missing entry or missing snapshot degrades to single-source (warned
    // and recorded in the degraded-install ledger). A snapshot that exists
    // but cannot be read refuses: corrupting the file must not be a way to
    // switch the cross-check off.
    //
    // Nobody watches an unattended install (the daemon's upgrade pass), so
    // trust.unattended decides whether a single-source bottle pours or is
    // held back (see trust/unattended.h).
    std::optional<DegradedInstall> degraded;
    bool trust_verified = false;
    {
        BottleTrust trust = evaluate_bottle_trust(config, pkg, *best, archive);
        TrustPolicy policy = current_trust_policy(config);
        bool accepted = trust.decision == TrustDecision::WarnProceed && policy.unattended &&
                        is_install_accepted(config, pkg.name, pkg.version);
        switch (bottle_action(policy, trust.decision, accepted)) {
        case BottleAction::Install:
            SPDLOG_INFO("trust: {} {} cross-checked against replica — {}", pkg.name, pkg.version,
                        trust.message);
            trust_verified = true;
            break;
        case BottleAction::InstallDegraded:
            SPDLOG_WARN("trust: {} {} — {} (degraded trust)", pkg.name, pkg.version, trust.message);
            degraded = DegradedInstall{pkg.name, pkg.version, trust.reason_tag, *best, {}};
            break;
        case BottleAction::HoldBack:
            record_refused_install(config, trust_hold_entry(pkg, trust, archive.sha256));
            throw TrustHeldBack(pkg.name, pkg.version,
                                "held back '" + pkg.name + " " + pkg.version + "' (" +
                                    *policy.unattended + ", trust.unattended=refuse): " +
                                    trust.message + "; review with `den trust review`");
        case BottleAction::Refuse:
            // Nobody sees the error of an unattended run: the ledger keeps it
            // for `den trust review` and `den doctor`.
            if (policy.unattended)
                record_refused_install(config, trust_hold_entry(pkg, trust, archive.sha256));
            throw UserError("refusing to install '" + pkg.name + " " + pkg.version +
                            "': trust check failed — " + trust.message);
        }
    }

    std::cout << "==> Downloading " << pkg.name << " " << pkg.version << "\n";

    auto cache_dir = config.cache / "archives";
    fs::create_directories(cache_dir);

    const auto archive_path = fetch_bottle(pkg, archive, cache_dir);

    auto dest = package_path(config.store, pkg.name, pkg.version);
    auto tmp_dir = config.cache / ("tmp-extract-" + pkg.name + "-" + pkg.version);
    std::error_code rm_ec;
    fs::remove_all(tmp_dir, rm_ec);
    fs::create_directories(tmp_dir);

    std::cout << "==> Extracting " << pkg.name << " " << pkg.version << "\n";
    // tmp_dir stands in for the Cellar (the keg unpacks as
    // <name>/<version>/ and is renamed into $HOMEBREW_CELLAR), so bottle
    // symlinks into $HOMEBREW_PREFIX/etc, /opt, ... are legitimate.
    ExtractOptions xopts;
    xopts.symlink_scope = SymlinkScope::BottlePrefix;
    auto result = extract_archive(archive_path, tmp_dir, xopts);
    SPDLOG_INFO("extracted {} files", result.files.size());

    auto inner = tmp_dir / pkg.name / pkg.version;
    if (!fs::is_directory(inner)) {
        // Revisioned/rebuilt bottles unpack as <name>/<version>_<rev>/ (e.g.
        // libgit2/1.9.7_2/). Taking <name>/ as the keg nested the real keg one
        // level down, so <keg>/lib didn't exist and dependents failed to load.
        inner = find_bottle_keg_dir(tmp_dir, pkg.name, pkg.version);
        if (inner.empty()) {
            inner = tmp_dir / result.root;
        } else if (inner.filename() != pkg.version) {
            // The bottle was built as <version>_<rev> but the index entry
            // has no revision (an index.json written before den tracked
            // revisions). Pouring it under the bare version would break
            // every dependent, whose load commands name the revisioned
            // directory, so refuse and ask for a fresh index.
            const auto bottle_dir = inner.filename().string();
            std::error_code tec;
            fs::remove_all(tmp_dir, tec);
            throw UserError("bottle for " + pkg.name + " unpacks as " + pkg.name + "/" +
                            bottle_dir + " but the index says " + pkg.version +
                            "; the package index is out of date. Run `den update` and retry.");
        }
    }

    if (fs::exists(dest)) {
        fs::remove_all(dest);
    }
    try {
        fs::create_directories(dest.parent_path());
    } catch (const fs::filesystem_error& e) {
        throw UserError("cannot create Cellar directory '" + dest.parent_path().string() +
                        "': " + e.code().message() + "\nCheck that '" +
                        dest.parent_path().parent_path().string() +
                        "' exists and is writable by the current user.");
    }
    // The marker is inside `inner`, so the rename carries the crash window
    // into the Cellar. It is removed only after relocation and the receipt.
    mark_pour_incomplete(inner);
    try {
        fs::rename(inner, dest);
    } catch (const fs::filesystem_error& e) {
        throw UserError("cannot install '" + pkg.name + "' to '" + dest.string() +
                        "': " + e.code().message());
    }

    // Every bottle gets the text pass: Homebrew expands @@HOMEBREW_*@@ in
    // scripts even for :any_skip_relocation (Portable) bottles and only skips
    // dynamic-linkage rewriting for them (automake, gradle, yarn, ...).
    {
        RelocationOptions reloc;
        reloc.dependencies = pkg.dependencies;
        reloc.skip_linkage = archive.relocation == RelocationType::Portable;
        reloc.shared_prefix = config.shares_homebrew_cellar();
        if (!reloc.skip_linkage) {
            std::cout << "==> Relocating " << pkg.name << "\n";
        }
        try {
            relocate_bottle(dest, pkg.name, pkg.version, config.store, reloc);
        } catch (...) {
            // Never leave a keg that can't load: a later install would see it
            // as present and skip re-pouring.
            std::error_code rec;
            fs::remove_all(dest, rec);
            fs::remove_all(tmp_dir, rec);
            throw;
        }
    }

    std::error_code ec;
    fs::remove_all(tmp_dir, ec);

    // Stamp the keg den just poured. The early return above skips kegs that
    // were already in the shared Cellar, so a Homebrew install is never
    // marked as ours and `den cleanup` will not delete it.
    mark_keg_owned(dest, pkg.name, pkg.version, pkg.version_scheme);

    // Keep single-source installs visible after the warning has scrolled
    // away (`den doctor`, `den daemon status`).
    if (degraded) {
        degraded->keg = dest;
        record_degraded_install(config, *degraded);
    } else if (trust_verified) {
        clear_degraded_install(config, pkg.name, pkg.version);
    }

    // Text files relocated to <prefix>/opt/<name> (e.g. node shebangs) need
    // the shared opt link; create it, or move it along from an older den keg.
    ensure_prefix_opt_link(config.store, pkg.name, dest);

    return true;
}

} // namespace

BottleTrust evaluate_bottle_trust(const Config& config, const Package& pkg, const std::string& tag,
                                  const Package::Archive& archive) {
    MaybeHash homebrew_hash = archive.sha256.empty() ? std::nullopt : MaybeHash(archive.sha256);
    ReplicaAnswer replica = lookup_local_replica(config, pkg.name, pkg.upstream_version(), tag);
    TrustCheckResult check = cross_check_hashes(homebrew_hash, replica);
    BottleTrust out;
    out.decision = check.decision;
    out.message = check.message;
    out.reason_tag = homebrew_hash || replica.status == ReplicaLookupStatus::Unreadable
                         ? replica_status_tag(replica.status)
                         : "homebrew-hash-missing";
    out.bottle_tag = tag;
    return out;
}

DegradedInstall trust_hold_entry(const Package& pkg, const BottleTrust& trust,
                                 const std::string& bottle_sha) {
    DegradedInstall d{
        pkg.name, pkg.version, hold_reason(trust.decision, trust.reason_tag), trust.bottle_tag, {}};
    d.state = "refused";
    d.status = trust.reason_tag;
    d.bottle_sha = bottle_sha;
    return d;
}

std::optional<BottleTrust> evaluate_bottle_trust(const Config& config, const Package& pkg) {
    if (pkg.artifact_type == ArtifactType::App || !pkg.cask_artifacts.empty() ||
        pkg.archives.empty()) {
        return std::nullopt;
    }
    std::vector<std::string> tags;
    for (const auto& [tag, _] : pkg.archives)
        tags.push_back(tag);
    auto best = best_archive_tag(config.arch, config.macos_version, tags);
    if (!best)
        return std::nullopt;
    Package keg = pkg;
    keg.name = keg_name(pkg.name);
    return evaluate_bottle_trust(config, keg, *best, pkg.archives.at(*best));
}

bool pour_formula_keg(const Config& config, const Package& pkg) {
    return install_one_qualified(config, pkg);
}

HomebrewProvider::HomebrewProvider(const PackageIndex* idx) : idx_(idx) {}

std::string_view HomebrewProvider::provider_name() const {
    return "homebrew";
}

bool HomebrewProvider::accepts(std::string_view /*name*/) const {
    // Default fallback provider — claims any name.
    return true;
}

InstallResult HomebrewProvider::install(const Config& config, std::string_view name,
                                        std::string_view /*version_hint*/) {
    StoreMutationLock operation(config.store);
    if (!idx_) {
        throw UserError("HomebrewProvider::install requires a package index");
    }

    std::string name_str(name);
    auto* pkg = idx_->find(name_str);
    if (!pkg) {
        throw UserError("package '" + name_str + "' not found in index. Run `den update` first.");
    }

    // Forward conflict check: does this package conflict with anything already
    // present? We use the active env's manifest as the authoritative "what's
    // installed" view, because the on-disk store is a shared Cellar (a package
    // may sit there without being part of any env). Conflicts are scoped to
    // the Homebrew block — only Homebrew formulae declare conflicts_with, and
    // colliding names across providers are a separate concern.
    auto active = active_env_path(config.den_home);
    auto manifest = read_manifest(config.den_home, active);
    const auto& homebrew_pkgs = manifest.packages["homebrew"];

    for (const auto& conflict : pkg->conflicts_with) {
        if (homebrew_pkgs.count(conflict)) {
            throw UserError("cannot install '" + name_str + "': conflicts with '" + conflict +
                            "' (already installed). Uninstall '" + conflict + "' first.");
        }
    }
    // Reverse conflict check.
    for (const auto& [installed_name, _] : homebrew_pkgs) {
        const auto* installed_pkg = idx_->find(installed_name);
        if (!installed_pkg)
            continue;
        for (const auto& conflict : installed_pkg->conflicts_with) {
            if (conflict == name_str) {
                throw UserError("cannot install '" + name_str + "': conflicts with '" +
                                installed_name + "' (already installed). Uninstall '" +
                                installed_name + "' first.");
            }
        }
    }

    // Resolve the full install order via the SAT solver (🎯T63). It enforces
    // version constraints, conflicts, and stability preferences across the
    // transitive dependency closure — there is no greedy fallback path.
    std::vector<std::string> installed_names;
    installed_names.reserve(homebrew_pkgs.size());
    for (const auto& [installed_name, _] : homebrew_pkgs)
        installed_names.push_back(installed_name);

    auto resolution = resolve_request(*idx_, {name_str}, installed_names);
    if (!resolution.satisfiable) {
        std::string detail;
        for (const auto& e : resolution.explanation) {
            if (e.kind == sat::ExplainEntry::Kind::Conflict) {
                detail = e.message;
                break;
            }
        }
        throw UserError("cannot resolve dependencies for '" + name_str + "'" +
                        (detail.empty() ? "" : ": " + detail));
    }

    // Surface stability warnings (🎯T30) to the user before installing.
    for (const auto& w : resolution.warnings)
        SPDLOG_WARN("{}", w);

    InstallResult result;
    result.resolved_version = pkg->version;
    auto effective = resolve_per_provider(config.den_home, active);
    const auto& effective_homebrew = effective["homebrew"];
    for (const auto* p : resolution.install_order) {
        const bool is_cask = p->artifact_type == ArtifactType::App || !p->cask_artifacts.empty();
        bool source_upgrade = false;
        const auto previous = effective_homebrew.find(p->name);
        if (p->archives.empty() && p->url_install && previous != effective_homebrew.end() &&
            previous->second != p->version) {
            // A tap explicitly installed from source must retain the Ruby
            // build path on upgrade. Another environment's stored keg, or a
            // receipt for another package/version/tap, is not that choice.
            const auto old_keg = package_path(config.store, keg_name(p->name), previous->second);
            if (keg_owned_by_den(old_keg)) {
                const auto source = read_source_build_receipt(old_keg);
                const auto slash = p->name.rfind('/');
                const auto tap = slash == std::string::npos ? "" : p->name.substr(0, slash);
                source_upgrade = source && source->formula_tap == tap;
            }
        }
        if (is_cask) {
            install_one(config, *p);
        } else if (::den::is_installed(config.store, keg_name(p->name), p->version)) {
            // Already present in the shared Cellar — skip the download/extract.
            SPDLOG_DEBUG("{} {} already installed", p->name, p->version);
        } else if (has_source_build(*p) &&
                   (source_upgrade || !foreign_fixed_cellar(config, *p).empty())) {
            // Preserve a source-installed tap's build method, or replace a
            // bottle that needs a foreign fixed Cellar with a source build.
            // Both paths retain dependency planning and unattended gates.
            route_to_source_build(config, *idx_, *p);
        } else {
            install_one_qualified(config, *p);
        }
        if (p->name != name_str) {
            result.auto_deps.push_back(p->name);
        }
    }

    return result;
}

void HomebrewProvider::uninstall(const Config& config, std::string_view name) {
    StoreMutationLock operation(config.store);
    // Casks den installed live under den's caskroom (not the shared Cellar).
    // Remove their apps/binaries via receipt-scoped uninstall.
    auto token = name;
    if (token.starts_with("cask/"))
        token.remove_prefix(5);
    if (is_path_component(token) && is_cask_installed(config, token)) {
        uninstall_cask(config, std::string(token));
        return;
    }
    // The shared Cellar is retained for fast reinstall. The CLI drops the
    // package from the active env manifest and rematerialises; the keg stays
    // on disk until `den cleanup`, which removes it only if den poured it and
    // no environment still references that version. Uninstall is a no-op here.
}

std::vector<InstalledPackage> HomebrewProvider::list_installed(const Config& config) const {
    auto pkgs = ::den::list_installed(config.store);
    for (auto& c : list_den_casks(config)) {
        pkgs.push_back(std::move(c));
    }
    return pkgs;
}

bool HomebrewProvider::is_installed(const Config& config, std::string_view name,
                                    std::string_view version) const {
    if (PackageProvider::is_installed(config, name, version))
        return true;
    // Qualified formula identities live in manifests; their installed kegs
    // use the leaf name. Preserve the exact-name check above for casks and
    // other identities, and do not count an unfinished pour as installed.
    const auto bare = keg_name(name);
    return bare != name && ::den::is_installed(config.store, bare, std::string(version));
}

fs::path HomebrewProvider::package_root(const Config& config, std::string_view name,
                                        std::string_view version) const {
    // Casks live under den's caskroom, not the shared Cellar.
    if (name.starts_with("cask/"))
        return cask_version_path(config, std::string(name.substr(5)), std::string(version));
    if (is_path_component(name)) {
        auto cask_path = cask_version_path(config, std::string(name), std::string(version));
        if (fs::exists(cask_path))
            return cask_path;
    }
    // Cellar layout: <store>/<name>/<version>/ (bare name for "user/repo/name").
    return package_path(config.store, keg_name(name), std::string(version));
}

std::vector<fs::path> HomebrewProvider::binary_paths(const Config& /*config*/,
                                                     const InstalledPackage& pkg) const {
    // Cask stages do not use the Cellar bin/lib layout. Binaries are linked
    // at install time into the env bin; materialise should not re-link the
    // whole stage tree. Returning no subdirs makes materialise a no-op for
    // the package body while still recording the linked version.
    if (pkg.path.string().find("/caskroom/") != std::string::npos) {
        return {};
    }
    // The directories `brew link` links out of a keg — the materialiser
    // symlinks the contents of each into the env's (or, for the root env,
    // the prefix's) matching subdir.
    std::vector<fs::path> paths;
    for (const auto& sub : {"bin", "sbin", "lib", "include", "share", "etc", "var", "Frameworks"}) {
        auto p = pkg.path / sub;
        if (fs::is_directory(p)) {
            paths.push_back(p);
        }
    }
    return paths;
}

std::optional<fs::path> prefetch_bottle(const Config& config, const Package& pkg) {
    if (pkg.artifact_type == ArtifactType::App || !pkg.cask_artifacts.empty())
        return std::nullopt;
    std::vector<std::string> tags;
    for (const auto& [tag, _] : pkg.archives)
        tags.push_back(tag);
    auto best = best_archive_tag(config.arch, config.macos_version, tags);
    if (!best)
        return std::nullopt;
    const auto& archive = pkg.archives.at(*best);
    if (!bottle_pours_into(*best, archive, config.store))
        return std::nullopt; // install_one refuses it; don't download it
    auto cache_dir = config.cache / "archives";
    fs::create_directories(cache_dir);
    return fetch_bottle(pkg, archive, cache_dir);
}

} // namespace den
