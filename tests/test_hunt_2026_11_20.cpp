// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

// Reproductions for docs/audits/defect-hunt-2026-11-20.md. Each case is the
// desired behaviour; it fails on the tree the hunt read.

#include <doctest.h>

#include "build/relocate.h"
#include "cask/cask.h"
#include "core/config.h"
#include "core/error.h"
#include "core/self_exe.h"
#include "daemon/daemon.h"
#include "daemon/inuse.h"
#include "daemon/upgrade_pass.h"
#include "download/archive.h"
#include "download/sha256.h"
#include "provider/cargo_provider.h"
#include "provider/exec.h"
#include "provider/homebrew_provider.h"
#include "provider/node_provider.h"
#include "provider/python_provider.h"
#include "ruby/bundle.h"
#include "selfupdate/selfupdate.h"
#include "settings/settings.h"
#include "store/store.h"
#include "supervisor/supervisor.h"
#include "tap/tap.h"
#include "trust/degraded_installs.h"

#include <archive.h>
#include <archive_entry.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace den;

namespace {

struct Tmp {
    fs::path path;
    explicit Tmp(std::string prefix) {
        path = fs::temp_directory_path() /
               (prefix + std::to_string(::getpid()) + "-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }
    ~Tmp() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    Tmp(const Tmp&) = delete;
    Tmp& operator=(const Tmp&) = delete;
};

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write_bytes(const fs::path& p, const std::string& body) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << body;
}

/// One regular member. gzip false writes an uncompressed ustar.
fs::path write_member(const fs::path& out, const std::string& name, const std::string& body,
                      bool gzip, bool sparse = false) {
    struct archive* a = archive_write_new();
    if (gzip)
        archive_write_add_filter_gzip(a);
    archive_write_set_format_pax_restricted(a);
    REQUIRE(archive_write_open_filename(a, out.c_str()) == ARCHIVE_OK);
    struct archive_entry* ae = archive_entry_new();
    archive_entry_set_pathname(ae, name.c_str());
    archive_entry_set_filetype(ae, AE_IFREG);
    archive_entry_set_perm(ae, 0644);
    archive_entry_set_size(ae, static_cast<la_int64_t>(body.size()));
    if (sparse)
        archive_entry_sparse_add_entry(ae, body.size() - 1, 1);
    REQUIRE(archive_write_header(a, ae) == ARCHIVE_OK);
    REQUIRE(archive_write_data(a, body.data(), body.size()) ==
            static_cast<la_ssize_t>(body.size()));
    archive_entry_free(ae);
    REQUIRE(archive_write_close(a) == ARCHIVE_OK);
    archive_write_free(a);
    return out;
}

fs::path truncate_to(const fs::path& src, const fs::path& dest, std::uintmax_t keep) {
    auto bytes = slurp(src);
    REQUIRE(bytes.size() > keep);
    write_bytes(dest, bytes.substr(0, static_cast<size_t>(keep)));
    return dest;
}

struct PidReaper {
    pid_t pid = -1;
    ~PidReaper() {
        if (pid > 0) {
            ::kill(pid, SIGKILL);
            int st = 0;
            ::waitpid(pid, &st, 0);
        }
    }
};

pid_t reparented_sleep() {
    int pipefd[2];
    REQUIRE(::pipe(pipefd) == 0);
    pid_t mid = ::fork();
    REQUIRE(mid >= 0);
    if (mid == 0) {
        pid_t grand = ::fork();
        if (grand < 0)
            ::_exit(1);
        if (grand == 0) {
            ::close(pipefd[0]);
            ::close(pipefd[1]);
            ::execl("/bin/sleep", "sleep", "300", nullptr);
            ::_exit(127);
        }
        ::close(pipefd[0]);
        (void)::write(pipefd[1], &grand, sizeof grand);
        ::_exit(0);
    }
    ::close(pipefd[1]);
    pid_t sleeper = -1;
    REQUIRE(::read(pipefd[0], &sleeper, sizeof sleeper) == static_cast<ssize_t>(sizeof sleeper));
    ::close(pipefd[0]);
    int st = 0;
    ::waitpid(mid, &st, 0);
    REQUIRE(sleeper > 0);
    return sleeper;
}

} // namespace

#ifdef __APPLE__
TEST_CASE("relocation reports a denied mode change without replacing the executable") {
    constexpr auto test_name =
        "relocation reports a denied mode change without replacing the executable";
    constexpr auto fixture_env = "DEN_TEST_RELOCATE_MODE_DIR";
    const std::string original = "#!/bin/sh\nprintf '%s\\n' @@HOMEBREW_PREFIX@@\n";
    if (const char* fixture = std::getenv(fixture_env)) {
        const auto executable = fs::path(fixture) / "run";
        std::error_code denied;
        fs::permissions(executable, fs::perms::owner_all, denied);
        REQUIRE(denied);
        CHECK_THROWS_WITH_AS(relocate_text_placeholders(fixture, "/prefix", "/cellar"),
                             doctest::Contains("permissions"), Error);
        CHECK(slurp(executable) == original);
        CHECK((fs::status(executable).permissions() & fs::perms::owner_exec) != fs::perms::none);
        CHECK_FALSE(fs::exists(executable.string() + ".tmp"));
        return;
    }

    Tmp tmp("den-hunt-mode-");
    const auto dir = fs::canonical(tmp.path);
    write_bytes(dir / "run", original);
    fs::permissions(dir / "run", fs::perms::owner_all);
    const auto self = current_executable_path();
    REQUIRE(self);
    const auto res = run_tool(
        {"/usr/bin/sandbox-exec", "-D", "FIXTURE=" + dir.string(), "-p",
         "(version 1) (allow default) (deny file-write-mode (subpath (param \"FIXTURE\")))",
         self->string(), std::string("--test-case=") + test_name},
        {{fixture_env, dir.string()}});
    CHECK_MESSAGE(res.exit_code == 0, res.output);
}
#endif

TEST_CASE("extract_archive rejects a ustar member that ends early") {
    Tmp tmp("den-hunt-ar-");
    const std::string payload(20000, 'A');
    auto full = write_member(tmp.path / "full.tar", "payload", payload, false);
    auto truncated = truncate_to(full, tmp.path / "cut.tar", 15360);
    auto dest = tmp.path / "out";
    CHECK_THROWS_AS(extract_archive(truncated, dest), ArchiveError);
    CHECK_FALSE(fs::exists(dest / "payload"));
}

TEST_CASE("extract_archive accepts a complete gzip of the same member") {
    Tmp tmp("den-hunt-gz-");
    const std::string payload(20000, 'A');
    auto full = write_member(tmp.path / "full.tar.gz", "payload", payload, true);
    auto dest = tmp.path / "out";
    auto result = extract_archive(full, dest);
    CHECK(result.files.size() == 1);
    CHECK(slurp(dest / "payload") == payload);
}

TEST_CASE("failed archive extraction preserves files already in the destination") {
    Tmp tmp("den-hunt-ar-existing-");
    auto full = write_member(tmp.path / "full.tar", "payload", std::string(20000, 'A'), false);
    auto truncated = truncate_to(full, tmp.path / "cut.tar", 15360);
    auto dest = tmp.path / "out";
    write_bytes(dest / "existing", "keep this file");
    CHECK_THROWS_AS(extract_archive(truncated, dest), ArchiveError);
    CHECK(slurp(dest / "existing") == "keep this file");
}

TEST_CASE("extract_archive extracts sparse files with leading holes") {
    Tmp tmp("den-hunt-ar-sparse-");
    auto payload = std::string(20000, '\0') + "A";
    auto archive = write_member(tmp.path / "sparse.tar", "payload", payload, false, true);
    auto dest = tmp.path / "out";
    CHECK_NOTHROW(extract_archive(archive, dest));
    CHECK(slurp(dest / "payload") == payload);
}

TEST_CASE("extract_archive refuses a file over a nonempty directory") {
    Tmp tmp("den-hunt-ar-collision-");
    auto archive = write_member(tmp.path / "full.tar.gz", "payload", "file", true);
    auto dest = tmp.path / "out";
    write_bytes(dest / "payload" / "existing", "keep this file");
    CHECK_THROWS_AS(extract_archive(archive, dest), ArchiveError);
    CHECK(slurp(dest / "payload" / "existing") == "keep this file");
}

TEST_CASE("install_update_tarball does not replace the binary from a short extract") {
    Tmp tmp("den-hunt-su-");
    const std::string payload(20000, 'A');
    auto full = write_member(tmp.path / "full.tar", "den", payload, false);
    auto truncated = truncate_to(full, tmp.path / "cut.tar", 15360);
    auto exe = tmp.path / "den";
    const std::string original(8000, 'Z');
    write_bytes(exe, original);
    CHECK_THROWS_AS(install_update_tarball(truncated, exe, false), UserError);
    CHECK(slurp(exe) == original);
}

TEST_CASE("relocate_ruby keeps bytes around a shorter prefix") {
    const std::string original = "/opt/homebrew/Library/Homebrew/vendor/portable-ruby/4.0.2";
    const std::string trailer = "TRAILER-SHOULD-SURVIVE-1234567890";
    const std::string head = "HEAD ";
    // A short prefix. macOS temp directories are longer than the baked path.
    Tmp tmp("x");
    fs::path ruby_dir = fs::path("/tmp") / ("dnrb" + std::to_string(::getpid()));
    struct Cleanup {
        fs::path p;
        ~Cleanup() {
            std::error_code ec;
            fs::remove_all(p, ec);
        }
    } cleanup{ruby_dir};
    fs::remove_all(ruby_dir);
    auto bin = ruby_dir / "ruby" / "bin" / "ruby";
    write_bytes(bin, head + original + trailer);
    const auto before = slurp(bin);
    relocate_ruby(ruby_dir, original);
    auto after = slurp(bin);
    CHECK(after.size() == before.size());
    CHECK(after.find(trailer) != std::string::npos);
    CHECK(after.find(head) == 0);
    CHECK(after.find('\0') != std::string::npos);
}

TEST_CASE("relocate_ruby fails closed when the new prefix is longer") {
    const std::string original = "/opt/homebrew/Library/Homebrew/vendor/portable-ruby/4.0.2";
    Tmp tmp("den-hunt-ruby-");
    auto ruby_dir = tmp.path / std::string(80, 'L');
    auto bin = ruby_dir / "ruby" / "bin" / "ruby";
    write_bytes(bin, original);
    CHECK_THROWS_AS(relocate_ruby(ruby_dir, original), Error);
    CHECK(slurp(bin) == original);
}

#ifdef __APPLE__
TEST_CASE("failed Ruby bundle unpack releases the lock for a retry") {
    Tmp tmp("den-hunt-bundle-");
    auto home = tmp.path / std::string(80, 'L');
    auto archive = home / "cache" / "ruby-bundle.tar.zst";
    fs::create_directories(archive);
    CHECK_THROWS(ensure_ruby_bundle(home));
    CHECK_FALSE(fs::exists(home / "ruby" / ".unpacked"));
    int fd = ::open((home / "ruby.lock").c_str(), O_RDWR);
    REQUIRE(fd >= 0);
    int locked = ::flock(fd, LOCK_EX | LOCK_NB);
    ::close(fd);
    CHECK(locked == 0);
}

TEST_CASE("failed Ruby relocation leaves no unpacked marker") {
    Tmp tmp("den-hunt-bundle-");
    auto home = tmp.path / std::string(80, 'L');
    CHECK_THROWS_WITH(ensure_ruby_bundle(home), doctest::Contains("longer than original"));
    CHECK_FALSE(fs::exists(home / "ruby" / ".unpacked"));
}
#endif

TEST_CASE("tap_add does not replace an unreadable config.json with defaults") {
    Tmp tmp("den-hunt-cfg-");
    const std::string bad = "{ \"trust\": { \"unattended\": \"refuse\" ";
    write_bytes(tmp.path / "config.json", bad);
    fs::path local = tmp.path / "tap-src";
    fs::create_directories(local);
    Config cfg;
    cfg.den_home = tmp.path;
    CHECK_THROWS(tap_add(cfg, "example/tap", local.string()));
    auto after = slurp(tmp.path / "config.json");
    CHECK(after.find("refuse") != std::string::npos);
    CHECK(after.find("warn") == std::string::npos);
    CHECK(after == bad);
}

TEST_CASE("read_settings uses defaults only when config.json is absent") {
    Tmp tmp("den-hunt-cfg-access-");
    CHECK(read_settings(tmp.path).trust.unattended == "warn");
    auto path = tmp.path / "config.json";
    write_bytes(path, R"({"trust":{"unattended":"refuse"}})");
    CHECK(read_settings(tmp.path).trust.unattended == "refuse");
    fs::permissions(path, fs::perms::none);
    CHECK_THROWS_AS(read_settings(tmp.path), SettingsFileError);
}

TEST_CASE("a dangling config.json is an unreadable configuration") {
    Tmp tmp("den-hunt-cfg-link-");
    auto path = tmp.path / "config.json";
    fs::create_symlink(tmp.path / "missing.json", path);
    CHECK_THROWS_AS(read_settings(tmp.path), SettingsFileError);
    CHECK_THROWS_AS(set_setting(tmp.path, "trust.unattended", "warn"), SettingsFileError);
    CHECK(fs::is_symlink(path));
}

TEST_CASE("accept_refused_install is false when the ledger cannot be replaced") {
    Tmp tmp("den-hunt-trust-");
    Config cfg;
    cfg.den_home = tmp.path;
    auto ledger = degraded_installs_path(cfg);
    fs::create_directories(ledger.parent_path());
    write_bytes(ledger, "{\n  \"schema_version\": 1,\n  \"installs\": {\n    \"hello@1.0\": {\n"
                        "      \"name\": \"hello\",\n      \"version\": \"1.0\",\n"
                        "      \"state\": \"refused\"\n    }\n  }\n}\n");
    fs::permissions(ledger, fs::perms::owner_read);
    fs::permissions(ledger.parent_path(), fs::perms::owner_read | fs::perms::owner_exec);
    struct Restore {
        fs::path dir;
        fs::path file;
        ~Restore() {
            fs::permissions(dir, fs::perms::owner_all);
            fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);
        }
    } restore{ledger.parent_path(), ledger};
    bool ok = false;
    CHECK_NOTHROW(ok = accept_refused_install(cfg, "hello", "1.0"));
    auto after = slurp(ledger);
    CHECK_FALSE(ok);
    CHECK(after.find("\"refused\"") != std::string::npos);
    CHECK(after.find("\"accepted\"") == std::string::npos);
}

TEST_CASE("a keg marked unfinished is poured again instead of linked as installed") {
    Tmp tmp("den-hunt-keg-");
    auto prefix = tmp.path / "prefix";
    auto store = prefix / "Cellar";
    auto stage = tmp.path / "stage";
    fs::create_directories(stage / "hello" / "1.0" / "bin");
    write_bytes(stage / "hello" / "1.0" / "bin" / "hello", "relocated\n");
    auto tarball = tmp.path / "hello-1.0.tar.gz";
    auto tar = run_tool({"tar", "-czf", tarball.string(), "-C", stage.string(), "hello"});
    REQUIRE(tar.exit_code == 0);
    const auto sha = hash_file(tarball);

    auto keg_file = store / "hello" / "1.0" / "bin" / "hello";
    write_bytes(keg_file, "prefix=@@HOMEBREW_PREFIX@@\n");
    write_bytes(store / "hello" / "1.0" / ".den-pour-incomplete", "1\n");

    Package pkg;
    pkg.name = "hello";
    pkg.version = "1.0";
    Package::Archive ar;
    ar.url = "file:///nonexistent/hello-1.0.tar.gz";
    ar.sha256 = sha;
    ar.relocation = RelocationType::Portable;
    pkg.archives["default"] = std::move(ar);

    Config cfg;
    cfg.den_home = tmp.path / "den";
    cfg.cache = cfg.den_home / "cache";
    cfg.store = store;
    cfg.prefix = prefix;
    cfg.homebrew_cellar = store;
    fs::create_directories(cfg.cache / "archives");
    fs::copy_file(tarball, cfg.cache / "archives" / (sha + ".tar.gz"));

    CHECK(pour_formula_keg(cfg, pkg));
    CHECK(slurp(keg_file).find("@@HOMEBREW_PREFIX@@") == std::string::npos);
    CHECK(slurp(keg_file) == "relocated\n");
    CHECK_FALSE(fs::exists(store / "hello" / "1.0" / ".den-pour-incomplete"));
    CHECK(is_installed(store, "hello", "1.0"));
}

TEST_CASE("a receipt-less cellar directory is not treated as an unfinished den pour") {
    Tmp tmp("den-hunt-legacy-");
    auto store = tmp.path / "Cellar";
    auto keg_file = store / "hello" / "1.0" / "bin" / "hello";
    write_bytes(keg_file, "prefix=@@HOMEBREW_PREFIX@@\n");
    Package pkg;
    pkg.name = "hello";
    pkg.version = "1.0";
    Config cfg;
    cfg.den_home = tmp.path / "den";
    cfg.cache = cfg.den_home / "cache";
    cfg.store = store;
    cfg.prefix = tmp.path / "prefix";
    CHECK_FALSE(pour_formula_keg(cfg, pkg));
    CHECK(slurp(keg_file) == "prefix=@@HOMEBREW_PREFIX@@\n");
    CHECK(is_installed(store, "hello", "1.0"));
}

TEST_CASE("a failed keg receipt leaves the incomplete marker in place") {
    Tmp tmp("den-hunt-receipt-");
    auto keg = tmp.path / "hello" / "1.0";
    fs::create_directories(keg / kDenReceiptFilename);
    mark_pour_incomplete(keg);
    CHECK_THROWS(mark_keg_owned(keg, "hello", "1.0"));
    CHECK_FALSE(is_installed(tmp.path, "hello", "1.0"));
    CHECK(fs::exists(keg / kPourIncompleteFilename));

    fs::remove(keg / kDenReceiptFilename);
    REQUIRE_NOTHROW(mark_keg_owned(keg, "hello", "1.0"));
    CHECK(keg_owned_by_den(keg));
    CHECK(is_installed(tmp.path, "hello", "1.0"));
}

#ifdef __APPLE__
TEST_CASE("the macOS in-use probe works without lsof on PATH") {
    Tmp tmp("den-hunt-inuse-path-");
    const auto keg_file = tmp.path / "Cellar" / "pkg" / "1.0" / "tool";
    write_bytes(keg_file, "tool\n");
    std::ifstream held(keg_file);
    REQUIRE(held);

    const char* old_path = ::getenv("PATH");
    struct RestorePath {
        std::optional<std::string> saved;
        ~RestorePath() {
            if (saved)
                ::setenv("PATH", saved->c_str(), 1);
            else
                ::unsetenv("PATH");
        }
    } restore{old_path ? std::optional<std::string>(old_path) : std::nullopt};
    REQUIRE(::setenv("PATH", tmp.path.c_str(), 1) == 0);

    CHECK(is_file_in_use(keg_file));
    const auto probe = files_in_use_under(keg_file.parent_path());
    CHECK(probe.probe == InUseProbe::InUse);
    CHECK(probe.files == std::vector<fs::path>{keg_file});
}

TEST_CASE("run_upgrade_pass defers when lsof cannot be started") {
    constexpr auto fixture_env = "DEN_TEST_LSOF_EXEC_DENIED";
    if (!std::getenv(fixture_env)) {
        const auto self = current_executable_path();
        REQUIRE(self);
        const auto res = run_tool(
            {"/usr/bin/sandbox-exec", "-p",
             "(version 1) (allow default) (deny process-exec (literal \"/usr/sbin/lsof\"))",
             self->string(), "--test-case=run_upgrade_pass defers when lsof cannot be started"},
            {{fixture_env, "1"}, {"PATH", "/usr/bin:/bin:/usr/sbin:/sbin"}});
        CHECK_MESSAGE(res.exit_code == 0, res.output);
        return;
    }

    Tmp tmp("den-hunt-inuse-");
    auto keg_file = tmp.path / "Cellar" / "pkg" / "1.0" / "bin" / "tool";
    write_bytes(keg_file, "tool\n");
    int fd = ::open(keg_file.c_str(), O_RDONLY);
    REQUIRE(fd >= 0);
    struct CloseFd {
        int fd;
        ~CloseFd() { ::close(fd); }
    } closer{fd};

    auto blind = files_in_use_under(tmp.path / "Cellar" / "pkg" / "1.0");
    DaemonState state;
    state.pending.push_back({"pkg", "1.0", "2.0", 0, 0});
    int calls = 0;
    auto pass = run_upgrade_pass(tmp.path / "Cellar", tmp.path / "home", state,
                                 [&](const PendingUpgrade&) { ++calls; });
    CHECK(blind.probe == InUseProbe::Unknown);
    CHECK(calls == 0);
    CHECK(pass.applied.empty());
    REQUIRE(pass.deferred.size() == 1);
    CHECK(pass.deferred[0].reason == "in-use check did not run");
}
#endif

TEST_CASE("in-use check is unknown when a keg subtree is unreadable") {
    Tmp tmp("den-hunt-inuse-tree-");
    auto blocked = tmp.path / "keg" / "private";
    write_bytes(blocked / "tool", "tool");
    fs::permissions(blocked, fs::perms::none);
    auto probe = files_in_use_under(blocked.parent_path()).probe;
    fs::permissions(blocked, fs::perms::owner_all);
    CHECK(probe == InUseProbe::Unknown);
}

TEST_CASE("two processes accepting different installs serialize their ledger changes") {
    Tmp tmp("den-hunt-trust-lock-");
    Config cfg;
    cfg.den_home = tmp.path;
    for (const char* name : {"alpha", "beta"})
        record_refused_install(cfg, {.name = name, .version = "1.0"});

    auto lock_path = degraded_installs_path(cfg);
    lock_path += ".lock";
    const int lock = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    REQUIRE(lock >= 0);
    REQUIRE(::flock(lock, LOCK_EX) == 0);
    int ready[2];
    REQUIRE(::pipe(ready) == 0);
    int done[2];
    REQUIRE(::pipe(done) == 0);

    auto accept = [&](const char* name) -> pid_t {
        const pid_t pid = ::fork();
        if (pid != 0)
            return pid;
        ::close(lock);
        ::close(ready[0]);
        ::close(done[0]);
        if (::write(ready[1], "r", 1) != 1)
            ::_exit(1);
        try {
            const bool accepted = accept_refused_install(cfg, name, "1.0");
            ::_exit(accepted && ::write(done[1], "a", 1) == 1 ? 0 : 1);
        } catch (...) {
            ::_exit(1);
        }
    };
    PidReaper alpha{accept("alpha")};
    PidReaper beta{accept("beta")};
    REQUIRE(alpha.pid > 0);
    REQUIRE(beta.pid > 0);
    ::close(ready[1]);
    ::close(done[1]);
    char signal;
    REQUIRE(::read(ready[0], &signal, 1) == 1);
    REQUIRE(::read(ready[0], &signal, 1) == 1);
    ::close(ready[0]);

    // Either unlocked writer would complete while the parent still owns the lock.
    pollfd completion{done[0], POLLIN, 0};
    CHECK(::poll(&completion, 1, 1000) == 0);
    ::close(lock);
    for (auto* child : {&alpha, &beta}) {
        int status = 0;
        REQUIRE(::waitpid(child->pid, &status, 0) == child->pid);
        child->pid = -1;
        CHECK(status == 0);
    }
    ::close(done[0]);
    CHECK(is_install_accepted(cfg, "alpha", "1.0"));
    CHECK(is_install_accepted(cfg, "beta", "1.0"));
}

TEST_CASE("package and service paths refuse unsafe name components") {
    Tmp tmp("den-hunt-name-");
    Config cfg;
    cfg.den_home = tmp.path / "home";
    cfg.store = tmp.path / "Cellar";
    auto provider = HomebrewProvider(nullptr);
    auto cargo = CargoProvider();
    auto pip = PythonProvider();
    auto npm = NodeProvider();

    for (const std::string& name :
         std::vector<std::string>{".", "..", "nested/name", "nested\\name", "line\nbreak",
                                  std::string("a\0b", 3), "delete\x7f"}) {
        CAPTURE(name);
        CHECK_THROWS_AS(package_path(cfg.store, name, "1.0"), UserError);
        CHECK_THROWS_AS(package_path(cfg.store, "tool", name), UserError);
        CHECK_THROWS_AS(find_bottle_keg_dir(cfg.store, name, "1.0"), UserError);
        CHECK_THROWS_AS(cask_version_path(cfg, name, "1.0"), UserError);
        CHECK_THROWS_AS(installed_cask_version(cfg, name), UserError);
        CHECK_THROWS_AS(provider.package_root(cfg, name, "1.0"), UserError);
        CHECK_THROWS_AS(cargo.package_root(cfg, name, "1.0"), UserError);
        CHECK_THROWS_AS(pip.package_root(cfg, "tool", name), UserError);
        CHECK_THROWS_AS(npm.package_root(cfg, name, "1.0"), UserError);
        CHECK_THROWS_AS(service_dir(cfg, name), UserError);
        CHECK_THROWS_AS(stop_service(cfg, name), UserError);
    }
    CHECK_THROWS_AS(keg_name("owner/../formula"), UserError);
    CHECK(keg_name("owner/tap/formula") == "formula");
    CHECK(provider.package_root(cfg, "owner/tap/formula", "1.0") == cfg.store / "formula" / "1.0");
    CHECK(npm.package_root(cfg, "@scope/tool", "1.0") ==
          cfg.den_home / "providers" / "npm" / "@scope" / "tool" / "1.0");
    CHECK(service_dir(cfg, "example-service@1") == cfg.den_home / "services" / "example-service@1");
    CHECK_FALSE(fs::exists(cfg.den_home));
}

TEST_CASE("an upgrade pass refuses malformed pending paths and preserves qualified formulae") {
    Tmp tmp("den-hunt-pending-path-");
    DaemonState state;
    state.pending = {{"..", "1.0", "2.0", 0, 0},        {"nested/name", "1.0", "2.0", 0, 0},
                     {"bad\nname", "1.0", "2.0", 0, 0}, {"tool", "../1.0", "2.0", 0, 0},
                     {"tool", "1.0", "../2.0", 0, 0},   {"owner/tap/tool", "1.0", "2.0", 0, 0}};
    std::vector<std::string> calls;
    run_upgrade_pass(tmp.path / "Cellar", tmp.path / "home", state,
                     [&](const PendingUpgrade& pu) { calls.push_back(pu.name); });
    CHECK(calls == std::vector<std::string>{"owner/tap/tool"});
    CHECK(state.pending.size() == 5);
}

TEST_CASE("stop_service fails safely while its supervisor cannot process control requests") {
    Tmp tmp("den-hunt-stop-");
    Config cfg;
    cfg.den_home = tmp.path;
    ServiceSpec spec;
    spec.name = "reprosleep";
    spec.argv = {"/bin/sleep", "300"};
    spec.restart = RestartPolicy::Never;
    REQUIRE(start_service(cfg, spec));
    auto sup_path = tmp.path / "services" / "reprosleep" / "sup.pid";
    auto svc_path = tmp.path / "services" / "reprosleep" / "pid";
    for (int i = 0; i < 100 && slurp(svc_path).empty(); ++i)
        ::usleep(20000);
    auto sup = slurp(sup_path);
    auto svc = slurp(svc_path);
    REQUIRE_FALSE(sup.empty());
    REQUIRE_FALSE(svc.empty());
    pid_t sup_pid = std::stoi(sup);
    pid_t svc_pid = std::stoi(svc);
    PidReaper sup_reap{sup_pid};
    PidReaper svc_reap{svc_pid};
    REQUIRE(::kill(sup_pid, SIGSTOP) == 0);
    bool stopped = stop_service(cfg, spec.name, 1);
    CHECK_FALSE(stopped);
    CHECK(::kill(svc_pid, 0) == 0);
    REQUIRE(::kill(sup_pid, SIGCONT) == 0);
    CHECK(stop_service(cfg, spec.name, 2));
    CHECK(::kill(svc_pid, 0) != 0);
    if (::kill(svc_pid, 0) != 0)
        svc_reap.pid = -1;
    if (::kill(sup_pid, 0) != 0)
        sup_reap.pid = -1;
    else
        ::kill(sup_pid, SIGCONT);
}

TEST_CASE("stop_service does not signal a pid that is not holding the supervisor lock") {
    Tmp tmp("den-hunt-plant-");
    pid_t sleeper = reparented_sleep();
    PidReaper reap{sleeper};
    Config cfg;
    cfg.den_home = tmp.path;
    write_bytes(tmp.path / "services" / "planted" / "sup.pid", std::to_string(sleeper) + "\n");
    bool stopped = stop_service(cfg, "planted", 2);
    CHECK(::kill(sleeper, 0) == 0);
    (void)stopped;
}

TEST_CASE("stop_service refuses an unclean supervisor record without a live child record") {
    Tmp tmp("den-hunt-unclean-supervisor-");
    Config cfg;
    cfg.den_home = tmp.path;
    // A reaped process gives us a genuinely exited PID without guessing one.
    const pid_t exited = ::fork();
    REQUIRE(exited >= 0);
    if (exited == 0)
        ::_exit(0);
    int status = 0;
    REQUIRE(::waitpid(exited, &status, 0) == exited);
    const auto dir = tmp.path / "services" / "unclean";
    const auto record = std::to_string(exited) + "\n";
    write_bytes(dir / "sup.pid", record);
    CHECK_FALSE(stop_service(cfg, "unclean", 0));
    CHECK(slurp(dir / "sup.pid") == record);
    CHECK_FALSE(fs::exists(dir / "pid"));
    // A stale child record is equally inconclusive: a newer child could have
    // been forked just before the supervisor crashed while publishing its PID.
    write_bytes(dir / "pid", record);
    CHECK_FALSE(stop_service(cfg, "unclean", 0));
    CHECK(slurp(dir / "sup.pid") == record);
    CHECK(slurp(dir / "pid") == record);
}

TEST_CASE("stop_service does not signal an unverified child after supervisor exit") {
    Tmp tmp("den-hunt-stale-child-");
    pid_t sleeper = reparented_sleep();
    PidReaper reap{sleeper};
    Config cfg;
    cfg.den_home = tmp.path;
    auto pid = tmp.path / "services" / "stale" / "pid";
    write_bytes(pid, std::to_string(sleeper) + "\n");
    CHECK_FALSE(stop_service(cfg, "stale", 0));
    CHECK(::kill(sleeper, 0) == 0);
    CHECK(fs::exists(pid));
}

TEST_CASE("write_daemon_state leaves the previous file when the new write is short") {
    Tmp tmp("den-hunt-state-");
    DaemonState good;
    good.errors.push_back(std::string(4000, 'G'));
    write_daemon_state(tmp.path, good);
    const auto before = slurp(tmp.path / "daemon_state.json");
    REQUIRE_FALSE(before.empty());
    pid_t child = ::fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        ::signal(SIGXFSZ, SIG_IGN);
        struct rlimit lim{512, 512};
        if (::setrlimit(RLIMIT_FSIZE, &lim) != 0)
            ::_exit(2);
        DaemonState bad;
        for (int i = 0; i < 40; ++i)
            bad.errors.push_back(std::string(200, 'E'));
        try {
            write_daemon_state(tmp.path, bad);
        } catch (...) {
            ::_exit(3);
        }
        ::_exit(slurp(tmp.path / "daemon_state.json") == before ? 0 : 11);
    }
    int status = 0;
    REQUIRE(::waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK(slurp(tmp.path / "daemon_state.json") == before);
    auto reread = read_daemon_state(tmp.path);
    REQUIRE(reread.errors.size() == 1);
    CHECK(reread.errors[0] == std::string(4000, 'G'));
}

TEST_CASE("read_daemon_state records an unparseable state file") {
    Tmp tmp("den-hunt-state-bad-");
    CHECK(read_daemon_state(tmp.path).errors.empty());
    write_bytes(tmp.path / "daemon_state.json", "{ \"errors\": ");
    auto state = read_daemon_state(tmp.path);
    CHECK_FALSE(state.errors.empty());
}
