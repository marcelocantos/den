// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0
//
// Drives den's real install, upgrade, uninstall and cleanup code against a
// scratch root, for the crash sweep (sweep.py). Linked against den_lib.
//
//   txn_driver <root> setup       bottles for hello 1.0 and 2.0 in the cache,
//                                 then `den install hello` (1.0)
//   txn_driver <root> upgrade     `den upgrade hello` to 2.0
//   txn_driver <root> uninstall   `den uninstall hello`
//   txn_driver <root> cleanup     `den cleanup`
//   txn_driver <root> materialise materialise the root env from a manifest read now
//   txn_driver <root> state       print the visible installation, then one of
//                                 STATE v1 | STATE v2 | STATE none | STATE MIXED
//   txn_driver <root> cask-setup  zipped Demo.app 1.0 and 2.0, then install 1.0
//   txn_driver <root> cask-upgrade  install Demo 2.0 over 1.0 (install_cask)
//   txn_driver <root> cask-state  print the app, swap dirs, receipts, settings:
//                                 CASK v1 | CASK v2 | CASK MIXED
//   txn_driver <root> set <k> <v> `den config set <k> <v>` (set_setting)
//   txn_driver <root> get <k>     print the setting
//
// The bottles are Portable (any_skip_relocation) with @@HOMEBREW_PREFIX@@ in
// a text file, so every pour runs the text relocation pass. Nothing here
// touches the network or the real ~/.den: every path is under <root>.

#include "cask/cask.h"
#include "cli/install.h"
#include "core/config.h"
#include "core/error.h"
#include "download/sha256.h"
#include "env/environment.h"
#include "env/manifest.h"
#include "index/package.h"
#include "provider/exec.h"
#include "provider/homebrew_provider.h"
#include "settings/settings.h"
#include "store/store.h"

#include <spdlog/spdlog.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace den;

namespace {

const std::vector<std::string> kFiles = {"bin/hello", "bin/hello-extra", "share/hello/data.txt"};

Config config_for(const fs::path& root) {
    Config c;
    c.den_home = root / "den";
    c.prefix = root / "prefix";
    c.store = c.prefix / "Cellar";
    c.cache = c.den_home / "cache";
    c.homebrew_prefix = root / "brew"; // not shared: den's default private prefix
    c.homebrew_cellar = c.homebrew_prefix / "Cellar";
    c.homebrew_caskroom = c.homebrew_prefix / "Caskroom";
    c.homebrew_taps = c.homebrew_prefix / "Library" / "Taps";
    c.appdir = root / "Applications";
    c.arch = Arch::Arm64;
    return c;
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write_text(const fs::path& p, const std::string& body) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << body;
}

std::string bottle_sha(const fs::path& root, const std::string& version) {
    return slurp(root / "bottles" / (version + ".sha"));
}

Package hello(const fs::path& root, const std::string& version) {
    Package pkg;
    pkg.name = "hello";
    pkg.version = version;
    Package::Archive ar;
    ar.url = "file:///nonexistent/hello-" + version + ".tar.gz";
    ar.sha256 = bottle_sha(root, version);
    ar.relocation = RelocationType::Portable;
    pkg.archives["default"] = std::move(ar);
    return pkg;
}

PackageIndex index_at(const fs::path& root, const std::string& version) {
    PackageIndex idx;
    idx.packages["hello"] = hello(root, version);
    return idx;
}

void make_bottle(const fs::path& root, const Config& cfg, const std::string& version) {
    auto stage = root / "bottles" / ("stage-" + version);
    for (const auto& f : kFiles) {
        write_text(stage / "hello" / version / f,
                   "hello " + version + " " + f + " prefix=@@HOMEBREW_PREFIX@@\n");
    }
    fs::permissions(stage / "hello" / version / "bin" / "hello", fs::perms::owner_all,
                    fs::perm_options::add);
    auto tarball = root / "bottles" / ("hello-" + version + ".tar.gz");
    auto r = run_tool({"tar", "-czf", tarball.string(), "-C", stage.string(), "hello"});
    if (r.exit_code != 0)
        throw std::runtime_error("tar failed");
    const auto sha = hash_file(tarball);
    write_text(root / "bottles" / (version + ".sha"), sha);
    fs::create_directories(cfg.cache / "archives");
    fs::copy_file(tarball, cfg.cache / "archives" / (sha + ".tar.gz"),
                  fs::copy_options::overwrite_existing);
}

// ---- state ----------------------------------------------------------------

std::string link_version(const fs::path& link) {
    std::error_code ec;
    if (fs::symlink_status(link, ec).type() == fs::file_type::not_found)
        return "absent";
    if (!fs::is_symlink(link, ec))
        return "not-a-link";
    auto t = fs::read_symlink(link, ec).string();
    if (!fs::exists(link, ec))
        return "dangling(" + t + ")";
    for (const char* v : {"1.0", "2.0"}) {
        if (t.find(std::string("/hello/") + v) != std::string::npos)
            return v;
    }
    return "other(" + t + ")";
}

struct KegState {
    bool exists = false, marker = false, receipt = false, installed = false;
    int files = 0;
    bool relocated = true;
    std::string describe() const {
        if (!exists)
            return "absent";
        std::ostringstream o;
        o << "dir" << (marker ? "+marker" : "") << (receipt ? "+receipt" : "") << " files=" << files
          << "/" << kFiles.size() << (relocated ? "" : " UNRELOCATED")
          << (installed ? " is_installed" : "");
        return o.str();
    }
    bool good() const {
        return exists && !marker && receipt && files == static_cast<int>(kFiles.size()) && relocated;
    }
};

KegState keg_state(const Config& cfg, const std::string& v) {
    KegState k;
    auto dir = cfg.store / "hello" / v;
    std::error_code ec;
    k.exists = fs::is_directory(dir, ec);
    if (!k.exists)
        return k;
    k.marker = fs::exists(dir / kPourIncompleteFilename, ec);
    k.receipt = keg_owned_by_den(dir);
    k.installed = is_installed(cfg.store, "hello", v);
    for (const auto& f : kFiles) {
        if (fs::is_regular_file(dir / f, ec)) {
            ++k.files;
            if (slurp(dir / f).find("@@HOMEBREW_PREFIX@@") != std::string::npos)
                k.relocated = false;
        }
    }
    return k;
}

int print_state(const Config& cfg) {
    std::string man = "-";
    try {
        auto m = read_manifest(cfg.den_home, "/");
        if (auto b = m.packages.find("homebrew"); b != m.packages.end()) {
            if (auto it = b->second.find("hello"); it != b->second.end())
                man = it->second;
        }
    } catch (const std::exception& e) {
        man = std::string("UNREADABLE(") + e.what() + ")";
    }
    std::cout << "manifest " << man << "\n";

    std::map<std::string, std::string> links;
    for (const auto& f : kFiles) {
        links[f] = link_version(cfg.prefix / f);
        std::cout << "link " << f << " " << links[f] << "\n";
    }
    const auto state_dir = cfg.den_home / "envs" / "ROOT" / ".den";
    std::map<std::string, std::string> ledger;
    {
        std::ifstream in(state_dir / "prefix-links" / "hello");
        std::string line;
        while (std::getline(in, line)) {
            auto tab = line.find('\t');
            if (tab == std::string::npos)
                continue;
            auto link = fs::path(line.substr(0, tab)).lexically_relative(cfg.prefix).string();
            auto target = line.substr(tab + 1);
            ledger[link] = target.find("/hello/2.0") != std::string::npos   ? "2.0"
                           : target.find("/hello/1.0") != std::string::npos ? "1.0"
                                                                            : target;
        }
    }
    for (const auto& f : kFiles)
        std::cout << "ledger " << f << " " << (ledger.count(f) ? ledger[f] : "-") << "\n";
    std::string verrec = "-";
    {
        std::ifstream in(state_dir / "prefix-linked" / "hello");
        std::string v;
        if (in && std::getline(in, v) && !v.empty())
            verrec = v;
    }
    std::cout << "verrec " << verrec << "\n";
    const auto opt = link_version(cfg.prefix / "opt" / "hello");
    std::cout << "opt " << opt << "\n";
    std::map<std::string, KegState> kegs;
    for (const char* v : {"1.0", "2.0"}) {
        kegs[v] = keg_state(cfg, v);
        std::cout << "keg " << v << " " << kegs[v].describe() << "\n";
    }
    // Leftovers nobody will remove.
    std::vector<std::string> stray;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(cfg.prefix, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        auto name = it->path().filename().string();
        if (name.ends_with(".tmp") || name.ends_with("%tmp") || name.ends_with(".den-tmp") ||
            name.ends_with(".den-rollback"))
            stray.push_back(it->path().lexically_relative(cfg.prefix).string());
    }
    for (const auto& s : stray)
        std::cout << "stray " << s << "\n";

    auto consistent = [&](const std::string& v) {
        if (man != v || verrec != v || opt != v)
            return false;
        for (const auto& f : kFiles) {
            if (links[f] != v || !ledger.count(f) || ledger[f] != v)
                return false;
        }
        return kegs[v].good();
    };
    auto none = [&]() {
        if (man != "-" || verrec != "-" || opt != "absent")
            return false;
        for (const auto& f : kFiles) {
            if (links[f] != "absent" || ledger.count(f))
                return false;
        }
        return true;
    };
    // A keg is_installed() accepts must be whole.
    bool false_keg = false;
    for (const auto& [v, k] : kegs) {
        if (k.installed && !k.good())
            false_keg = true;
    }
    std::string verdict = consistent("1.0") ? "v1" : consistent("2.0") ? "v2" : none() ? "none" : "MIXED";
    std::cout << "STATE " << verdict << (false_keg ? " FALSE_KEG" : "") << "\n";
    return 0;
}

// ---- casks -----------------------------------------------------------------

Package demo_cask(const fs::path& root, const std::string& version) {
    Package pkg;
    pkg.name = "demo";
    pkg.version = version;
    pkg.artifact_type = ArtifactType::App;
    Package::Archive ar;
    ar.url = "file://" + (root / "bottles" / ("demo-" + version + ".zip")).string();
    ar.relocation = RelocationType::Portable;
    pkg.archives["default"] = std::move(ar);
    CaskArtifact app;
    app.kind = CaskArtifactKind::App;
    app.source = "Demo.app";
    pkg.cask_artifacts.push_back(app);
    return pkg;
}

void make_app_zip(const fs::path& root, const std::string& version) {
    auto stage = root / "bottles" / ("app-" + version);
    auto app = stage / "Demo.app";
    write_text(app / "Contents" / "Info.plist", "<?xml version=\"1.0\"?><plist></plist>\n");
    write_text(app / "Contents" / "version.txt", version + "\n");
    write_text(app / "Contents" / "MacOS" / "Demo", "#!/bin/sh\necho " + version + "\n");
    fs::permissions(app / "Contents" / "MacOS" / "Demo", fs::perms::owner_all,
                    fs::perm_options::add);
    auto zip = root / "bottles" / ("demo-" + version + ".zip");
    auto r = run_tool({"/usr/bin/ditto", "-c", "-k", "--keepParent", app.string(), zip.string()});
    if (r.exit_code != 0)
        throw std::runtime_error("ditto failed");
}

std::string app_version(const fs::path& app) {
    std::error_code ec;
    if (!fs::exists(app / "Contents" / "version.txt", ec))
        return fs::exists(app, ec) ? "incomplete" : "absent";
    auto v = slurp(app / "Contents" / "version.txt");
    while (!v.empty() && (v.back() == '\n'))
        v.pop_back();
    return v;
}

int print_cask_state(const Config& cfg) {
    const auto app = cfg.appdir / "Demo.app";
    const auto ver = app_version(app);
    std::cout << "app " << ver << "\n";
    int strays = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(cfg.appdir, ec)) {
        auto n = e.path().filename().string();
        if (n.starts_with(".den-")) {
            std::cout << "swapdir " << n.substr(0, 14) << "* holds "
                      << app_version(e.path() / "Demo.app") << "\n";
            ++strays;
        }
    }
    std::string settings_ver = "-";
    try {
        auto s = read_settings(cfg.den_home);
        if (auto it = s.casks.find("demo"); it != s.casks.end())
            settings_ver = it->second;
    } catch (const std::exception& e) {
        settings_ver = "UNREADABLE";
    }
    std::cout << "settings " << settings_ver << "\n";
    std::set<std::string> receipts;
    for (const char* v : {"1.0", "2.0"}) {
        if (read_cask_receipt(cask_version_path(cfg, "demo", v)))
            receipts.insert(v);
        std::cout << "receipt " << v << " " << (receipts.count(v) ? "yes" : "no") << "\n";
    }
    const auto installed = installed_cask_version(cfg, "demo");
    std::cout << "installed_cask_version " << (installed.empty() ? "-" : installed) << "\n";
    auto is = [&](const std::string& v) {
        return ver == v && settings_ver == v && receipts == std::set<std::string>{v} && strays == 0;
    };
    std::cout << "CASK " << (is("1.0") ? "v1" : is("2.0") ? "v2" : "MIXED")
              << (ver == "absent" ? " APP_MISSING" : "") << (strays ? " STRAY_COPIES" : "")
              << "\n";
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "usage: txn_driver <root> setup|upgrade|uninstall|cleanup|materialise|state\n";
        return 2;
    }
    spdlog::set_level(spdlog::level::err);
    const fs::path root = fs::absolute(argv[1]);
    const std::string cmd = argv[2];
    auto cfg = config_for(root);
    try {
        if (cmd == "setup") {
            fs::create_directories(cfg.den_home);
            fs::create_directories(cfg.store);
            make_bottle(root, cfg, "1.0");
            make_bottle(root, cfg, "2.0");
            auto idx = index_at(root, "1.0");
            HomebrewProvider brew(&idx);
            install_packages(cfg, brew, idx, {"hello"}, {}, false);
            return print_state(cfg);
        }
        if (cmd == "upgrade") {
            auto idx = index_at(root, "2.0");
            HomebrewProvider brew(&idx);
            upgrade_packages(cfg, brew, idx, {"hello"}, false, false);
            return 0;
        }
        if (cmd == "uninstall") {
            auto idx = index_at(root, "2.0");
            HomebrewProvider brew(&idx);
            uninstall_packages(cfg, brew, {"hello"});
            return 0;
        }
        if (cmd == "cleanup") {
            cleanup_kegs(cfg.store, cfg.den_home, cfg.cache, false);
            return 0;
        }
        if (cmd == "materialise") {
            auto idx = index_at(root, "2.0");
            materialise(cfg.den_home, cfg.store, "/", &idx);
            return 0;
        }
        if (cmd == "state") {
            return print_state(cfg);
        }
        if (cmd == "cask-setup") {
            fs::create_directories(cfg.den_home);
            fs::create_directories(cfg.appdir);
            make_app_zip(root, "1.0");
            make_app_zip(root, "2.0");
            install_cask(cfg, demo_cask(root, "1.0"));
            return print_cask_state(cfg);
        }
        if (cmd == "cask-upgrade") {
            install_cask(cfg, demo_cask(root, "2.0"));
            return 0;
        }
        if (cmd == "cask-state") {
            return print_cask_state(cfg);
        }
        if (cmd == "set" && argc == 5) {
            fs::create_directories(cfg.den_home);
            set_setting(cfg.den_home, argv[3], argv[4]);
            return 0;
        }
        if (cmd == "get" && argc == 4) {
            std::cout << get_setting(cfg.den_home, argv[3]) << "\n";
            return 0;
        }
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
    std::cerr << "unknown command " << cmd << "\n";
    return 2;
}
