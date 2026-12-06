// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0
#include <doctest.h>

#include "core/config.h"
#include "daemon/daemon.h"
#include "daemon/inuse.h"
#include "daemon/upgrade_pass.h"
#include "env/manifest.h"
#include "provider/exec.h"
#include "provider/homebrew_provider.h"
#include "supervisor/supervisor.h"

#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>

using namespace den;
namespace {
struct ServiceFixture {
    fs::path root = fs::temp_directory_path() /
                    ("den-service-transaction-" + std::to_string(::getpid()) + "-" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Config cfg;
    ServiceSpec spec;
    ServiceFixture() {
        cfg.den_home = root / "home";
        cfg.prefix = root / "prefix";
        cfg.store = cfg.prefix / "Cellar";
        cfg.cache = cfg.den_home / "cache";
        cfg.arch = Arch::Arm64;
        fs::create_directories(root);
        const auto source = root / "service.c";
        std::ofstream(source) << "#include <unistd.h>\n"
                                 "int main(void) { if (VERSION == 3) return 3; "
                                 "for (;;) pause(); }\n";
        for (const auto& version : {"1", "2", "3"}) {
            const auto binary = cfg.store / "trial-service" / version / "bin" / "trial-service";
            fs::create_directories(binary.parent_path());
            const auto built = run_tool({"cc", std::string("-DVERSION=") + version, source.string(),
                                         "-o", binary.string()});
            INFO(built.output);
            REQUIRE(built.spawned);
            REQUIRE(built.exit_code == 0);
        }
        Manifest manifest;
        manifest.packages["homebrew"]["trial-service"] = "1";
        write_manifest(cfg.den_home, "/", manifest);
        spec.name = "trial-service";
        spec.argv = {(cfg.store / "trial-service/1/bin/trial-service").string(), "300"};
        spec.upgrade_package = "trial-service";
        spec.upgrade_restart = true;
        spec.health_argv = {"/usr/bin/true"};
        spec.health_timeout_secs = 2;
    }
    ~ServiceFixture() {
        stop_service(cfg, spec.name, 1);
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};
} // namespace

TEST_CASE("service transaction: unattended production apply restarts and rolls back") {
    ServiceFixture f;
    REQUIRE(start_service(f.cfg, f.spec));
    REQUIRE(service_healthy(f.cfg, f.spec));
    PackageIndex index;
    Package package;
    package.name = f.spec.name;
    package.version = "2";
    index.packages[package.name] = package;
    HomebrewProvider provider(&index);
    DaemonState state;
    state.pending = {{package.name, "1", "2"}};
    auto apply = [&](const PendingUpgrade& pending) {
        apply_daemon_upgrade(f.cfg, provider, index, pending);
    };
    auto pass = run_upgrade_pass(f.cfg.store, f.cfg.den_home, state, apply);
    REQUIRE(pass.applied.size() == 1);
    CHECK(state.pending.empty());
    CHECK(read_manifest(f.cfg.den_home, "/").packages["homebrew"][package.name] == "2");
    auto upgraded = load_spec(f.cfg, package.name);
    REQUIRE(upgraded);
    CHECK(upgraded->argv.front() == (f.cfg.store / "trial-service/2/bin/trial-service").string());
    REQUIRE(service_healthy(f.cfg, *upgraded));

    index.packages[package.name].version = "3";
    state.pending = {{package.name, "2", "3"}};
    pass = run_upgrade_pass(f.cfg.store, f.cfg.den_home, state, apply);
    CHECK(pass.applied.empty());
    CHECK(state.pending.size() == 1);
    CHECK_FALSE(state.errors.empty());
    CHECK(read_manifest(f.cfg.den_home, "/").packages["homebrew"][package.name] == "2");
    REQUIRE(service_healthy(f.cfg, *upgraded));
}

TEST_CASE("service supervisor owns children despite inherited ignored SIGCHLD") {
    ServiceFixture f;
    struct sigaction ignored{}, before{};
    ignored.sa_handler = SIG_IGN;
    sigemptyset(&ignored.sa_mask);
    ignored.sa_flags = SA_NOCLDWAIT;
    REQUIRE(::sigaction(SIGCHLD, &ignored, &before) == 0);
    const bool started = start_service(f.cfg, f.spec);
    REQUIRE(::sigaction(SIGCHLD, &before, nullptr) == 0);
    REQUIRE(started);
    REQUIRE(service_healthy(f.cfg, f.spec));
    auto status = service_status(f.cfg, f.spec.name);
    REQUIRE(status);
    REQUIRE(status->svc_pid);
    const auto child = *status->svc_pid;
    CHECK(stop_service(f.cfg, f.spec.name, 1));
    CHECK(::kill(child, 0) != 0);
}

TEST_CASE("service transaction: maintenance restarts a service holding an upgraded dependency") {
    ServiceFixture f;
    const auto old_library = f.cfg.store / "trial-library/1/lib/data";
    const auto new_library = f.cfg.store / "trial-library/2/lib/data";
    for (const auto& library : {old_library, new_library}) {
        fs::create_directories(library.parent_path());
        std::ofstream(library) << "actual dependency file held by the service\n";
    }
    with_manifest(f.cfg.den_home, "/", [&](Manifest& manifest) {
        manifest.packages["homebrew"]["trial-library"] = "1";
    });
    f.spec.argv = {"/bin/sh",
                   "-c",
                   "exec 3<\"$1\"; exec \"$2\" 300",
                   "den-service-fixture",
                   old_library.string(),
                   f.spec.argv.front()};
    REQUIRE(start_service(f.cfg, f.spec));
    REQUIRE(service_healthy(f.cfg, f.spec));
    REQUIRE(files_in_use_under(old_library.parent_path().parent_path()).probe == InUseProbe::InUse);

    PackageIndex index;
    Package service;
    service.name = f.spec.name;
    service.version = "1";
    service.dependencies = {"trial-library"};
    index.packages[service.name] = service;
    Package library;
    library.name = "trial-library";
    library.version = "2";
    index.packages[library.name] = library;
    HomebrewProvider provider(&index);
    unsigned attempts = 0;
    MaintenanceHooks hooks;
    hooks.refresh_index = [&] { return index; };
    hooks.installed = [&] { return read_manifest(f.cfg.den_home, "/").packages["homebrew"]; };
    hooks.apply = [&](const PendingUpgrade& pending) {
        ++attempts;
        apply_daemon_upgrade(f.cfg, provider, index, pending);
    };
    MaintenanceSettings settings;
    settings.auto_download = false;
    settings.auto_upgrade = true;
    DaemonState state;

    // Permission allows the stop-and-recheck attempt, not an unconditional
    // bypass: another holder still blocks the dependency's version change.
    {
        std::ifstream unrelated(old_library);
        REQUIRE(unrelated.is_open());
        const auto pass =
            run_maintenance_cycle(f.cfg.store, f.cfg.den_home, settings, state, hooks);
        CHECK(attempts == 1);
        CHECK(pass.applied == 0);
        CHECK(pass.deferred == 1);
        CHECK(state.errors.empty());
        CHECK(read_manifest(f.cfg.den_home, "/").packages["homebrew"][library.name] == "1");
        REQUIRE(service_healthy(f.cfg, f.spec));
    }
    const auto pass = run_maintenance_cycle(f.cfg.store, f.cfg.den_home, settings, state, hooks);
    CHECK(attempts == 2);
    CHECK(pass.applied == 1);
    CHECK(state.pending.empty());
    CHECK(state.errors.empty());
    CHECK(read_manifest(f.cfg.den_home, "/").packages["homebrew"][library.name] == "2");
    const auto upgraded = load_spec(f.cfg, f.spec.name);
    REQUIRE(upgraded);
    CHECK(upgraded->argv.at(4) == new_library.string());
    REQUIRE(service_healthy(f.cfg, *upgraded));
    CHECK(files_in_use_under(old_library.parent_path().parent_path()).probe ==
          InUseProbe::NotInUse);
    CHECK(files_in_use_under(new_library.parent_path().parent_path()).probe == InUseProbe::InUse);
}
