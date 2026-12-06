#!/usr/bin/env python3
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
"""Real Den CLI concurrency journey against a gated local bottle server.

The real Homebrew provider downloads, pours, links and records each fixture.
One delayed, failed install must not roll back a successful waiting operation;
two homes installing one keg must preserve the completed contents and receipts.
No daily-driver config, network upstream, or installed service is used.
"""

import argparse
import fcntl
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile
import threading
import time


def require(value, message):
    if not value:
        raise RuntimeError(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    args.root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="concurrency-", dir=args.root) as directory:
        root = Path(directory)
        prefix = root / "prefix"
        payloads = {}
        reached, release = threading.Event(), threading.Event()
        gated = {"path": ""}

        class Handler(BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path == gated["path"]:
                    reached.set()
                    if not release.wait(20):
                        self.send_error(504)
                        return
                data = payloads[self.path]
                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                try:
                    self.wfile.write(data)
                except (BrokenPipeError, ConnectionResetError):
                    pass  # The crash-recovery case deliberately kills a client.

            def log_message(self, *unused):
                pass

        server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        serving = threading.Thread(target=server.serve_forever, daemon=True)
        serving.start()
        children = []

        def package(name, version, executable=None):
            contents = f"#!/bin/sh\nprintf '%s\\n' '{name} {version}'\n".encode()
            stream = io.BytesIO()
            with tarfile.open(fileobj=stream, mode="w:gz") as archive:
                entry = tarfile.TarInfo(f"{name}/{version}/bin/{executable or name}")
                entry.mode = 0o755
                entry.size = len(contents)
                archive.addfile(entry, io.BytesIO(contents))
            path = f"/{name}-{version}.tar.gz"
            data = stream.getvalue()
            payloads[path] = data
            bottle = {"url": f"http://127.0.0.1:{server.server_port}{path}",
                      "sha256": hashlib.sha256(data).hexdigest(), "relocation": "portable"}
            return {"name": name, "version": version,
                    "archives": {tag: bottle for tag in
                                 ("arm64_sonoma", "sonoma", "x86_64_linux", "arm64_linux")}}

        def environment(name):
            home = root / name
            (home / "cache").mkdir(parents=True)
            return {"HOME": str(home), "DEN_HOME": str(home), "DEN_PREFIX": str(prefix),
                    "DEN_ENV": "ROOT", "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
                    "HOMEBREW_PREFIX": str(root / "brew"), "DEN_APPDIR": str(root / "apps")}

        def index(env, entries):
            cache = Path(env["DEN_HOME"]) / "cache"
            (cache / "index.json").write_text(json.dumps({"packages": entries}))
            # PackageIndex may have generated a lookup cache for the previous
            # JSON. Remove generated accelerators only inside this isolate.
            for child in cache.iterdir():
                if child.is_file() and child.name != "index.json":
                    child.unlink()

        def start(env, *command):
            p = subprocess.Popen([str(binary), *command], env=env, cwd=root,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            children.append(p)
            return p

        def finish(p, success=True):
            output = p.communicate(timeout=25)[0]
            require((p.returncode == 0) == success,
                    f"{p.args}: unexpected exit {p.returncode}\n{output}")
            return output

        def run(env, *command, success=True):
            return finish(start(env, *command), success)

        def wait_blocked(p):
            # A live child blocked behind the controlled provider request is
            # the observable contract; completion before release is a failure.
            try:
                output = p.communicate(timeout=0.5)[0]
            except subprocess.TimeoutExpired:
                return
            raise RuntimeError(f"operation escaped active transaction: {p.args}\n{output}")

        def manifest(env):
            return json.loads((Path(env["DEN_HOME"]) / "manifests/ROOT/manifest.json").read_text())

        try:
            first = environment("home-a")
            second = environment("home-b")
            one, two = package("sentinel", "1"), package("sentinel", "2")
            index(first, [one])
            run(first, "install", "sentinel")
            index(first, [two])
            run(first, "install", "sentinel")
            run(first, "use", "sentinel", "1")

            # Upgrade an installed package into a link conflict after its
            # download/pour. A fresh install deliberately retains its manifest
            # entry on conflict; an upgrade must restore the previous version.
            previous = package("broken", "1")
            index(first, [two, previous])
            run(first, "install", "broken")
            bad = package("broken", "2", "occupied")
            index(first, [two, bad])
            (prefix / "bin/occupied").write_text("owner's file\n")
            gated["path"] = "/broken-2.tar.gz"
            failing = start(first, "upgrade", "broken")
            require(reached.wait(10), "first install never reached the real provider")
            waiting = start(first, "use", "sentinel", "2")
            wait_blocked(waiting)
            release.set()
            finish(failing, False)
            finish(waiting)
            resolved = manifest(first)["packages"]["homebrew"]
            require(resolved["sentinel"] == "2" and resolved["broken"] == "1",
                    f"failed install overwrote waiting mutation: {resolved}")
            require(subprocess.check_output([str(prefix / "bin/sentinel")], text=True).strip()
                    == "sentinel 2", "manifest and executable disagree after rollback")
            require(subprocess.check_output([str(prefix / "bin/broken")], text=True).strip()
                    == "broken 1", "failed upgrade lost the original executable")
            print("PASS: failed upgrade then waiting CLI preserves manifest and original executables")

            # Different homes share a store lock, not just a home mutex.
            shared = package("shared", "1")
            index(first, [shared, two])
            index(second, [shared])
            reached.clear()
            release.clear()
            gated["path"] = "/shared-1.tar.gz"
            pouring = start(first, "install", "shared")
            require(reached.wait(10), "shared pour never reached provider")
            competitor = start(second, "install", "shared")
            wait_blocked(competitor)
            release.set()
            finish(pouring)
            finish(competitor)
            keg = prefix / "Cellar/shared/1"
            require((keg / "DEN_RECEIPT.json").is_file(), "completed shared keg lost its receipt")
            require(subprocess.check_output([str(keg / "bin/shared")], text=True).strip()
                    == "shared 1", "competing pour changed completed keg")
            for env in (first, second):
                require(manifest(env)["packages"]["homebrew"]["shared"] == "1",
                        "one home lost its manifest update")
            output = run(second, "cleanup", success=False)
            require("shared by multiple Den homes" in output and keg.exists(),
                    "cleanup removed a keg referenced by another home")
            print("PASS: cross-home pours preserve receipts; shared cleanup fails closed")

            # Kernel ownership ends on a process crash, allowing the waiter
            # to finish without requiring deletion of a stale lock file.
            recovery_package = package("recovered", "1")
            index(first, [recovery_package])
            index(second, [recovery_package])
            reached.clear()
            release.clear()
            gated["path"] = "/recovered-1.tar.gz"
            interrupted = start(first, "install", "recovered")
            require(reached.wait(10), "crash fixture did not reach gated download")
            survivor = start(second, "install", "recovered")
            wait_blocked(survivor)
            interrupted.kill()
            finish(interrupted, success=False)
            release.set()
            finish(survivor)
            require(manifest(second)["packages"]["homebrew"]["recovered"] == "1",
                    "waiting installation failed to recover after lock owner died")
            require("recovered" not in manifest(first)["packages"]["homebrew"],
                    "interrupted installation published a manifest")
            print("PASS: real waiting installation recovers after the lock owner is killed")

            # A waiter must not retain the config it detected before locking.
            with (Path(first["DEN_HOME"]) / ".mutation.lock").open("r+") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                change = start(first, "set", "daemon.auto_upgrade", "true")
                wait_blocked(change)
                config = Path(first["DEN_HOME"]) / "config.json"
                config.write_text(json.dumps({"daemon": {"interval_secs": 73}}))
                fcntl.flock(lock, fcntl.LOCK_UN)
                finish(change)
            cfg = json.loads(config.read_text())
            require(cfg["daemon"] == {"interval_secs": 73, "auto_upgrade": True},
                    "waiting settings mutation lost the update made by its predecessor")
            print("PASS: waiting settings command reads committed config after acquiring lock")

            # SIGTERM must interrupt a waiting daemon without waiting for the
            # transaction owner. Migration holds these locks while stopping it.
            for lock_kind in ("home", "store"):
                blocked_env = environment("blocked-daemon-" + lock_kind)
                blocked_home = Path(blocked_env["DEN_HOME"])
                blocked_prefix = root / ("blocked-prefix-" + lock_kind)
                blocked_prefix.mkdir()
                blocked_env["DEN_PREFIX"] = str(blocked_prefix)
                lock_path = (blocked_home / ".mutation.lock" if lock_kind == "home" else
                             blocked_prefix / ".den-Cellar-mutation.lock")
                with lock_path.open("w+") as lock:
                    fcntl.flock(lock, fcntl.LOCK_EX)
                    daemon = start(blocked_env, "daemon", "run", "--once")
                    log = blocked_home / "daemon.log"
                    wait_message = f"waiting for {lock_kind} mutation lock"
                    deadline = time.monotonic() + 10
                    while not (log.exists() and wait_message in log.read_text()):
                        require(daemon.poll() is None, "daemon exited before waiting for lock")
                        require(time.monotonic() < deadline, "daemon never attempted its mutation lock")
                        time.sleep(0.02)
                    started = time.monotonic()
                    daemon.terminate()
                    output = daemon.communicate(timeout=2)[0]
                    require(daemon.returncode == 0 and time.monotonic() - started < 2,
                            f"daemon did not cancel lock wait normally: {output}")
                    require("maintenance cycle start" not in log.read_text(),
                            "cancelled daemon began refreshing the catalogue")
                    require(not (blocked_home / "daemon_state.json").exists(),
                            "cancelled daemon published a maintenance cycle")
                    # This descriptor still owns the lock throughout shutdown.
                    fcntl.flock(lock, fcntl.LOCK_UN)
            print("PASS: SIGTERM cancels daemon home/store lock waits in under two seconds")

            # A real maintenance process must wait at either transaction lock,
            # before refreshing metadata or applying a stale plan. Stop it while
            # blocked so this controlled journey never contacts upstream.
            for lock_path in (Path(first["DEN_HOME"]) / ".mutation.lock",
                              prefix / ".den-Cellar-mutation.lock"):
                with lock_path.open("r+") as lock:
                    fcntl.flock(lock, fcntl.LOCK_EX)
                    maintenance = start(first, "daemon", "run", "--once")
                    log = Path(first["DEN_HOME"]) / "daemon.log"
                    deadline = time.monotonic() + 5
                    started = f"daemon started (pid {maintenance.pid},"
                    while not (log.exists() and started in log.read_text()):
                        require(maintenance.poll() is None and time.monotonic() < deadline,
                                "maintenance did not reach its transaction lock")
                        time.sleep(0.02)
                    wait_blocked(maintenance)
                    require("maintenance cycle start" not in log.read_text(),
                            "maintenance bypassed a manual operation's lock")
                    maintenance.terminate()
                    fcntl.flock(lock, fcntl.LOCK_UN)
                    finish(maintenance)
            print("PASS: real maintenance waits for home and shared-store transactions")

            # A symlinked Cellar still denotes the same transaction domain.
            # The crash-recovery slice replaced this home's catalogue. Supply
            # this slice's real installed package records before starting it.
            index(second, [shared, recovery_package])
            alias = root / "alias-prefix"
            alias.mkdir()
            (alias / "Cellar").symlink_to(prefix / "Cellar", target_is_directory=True)
            alias_env = dict(second, DEN_PREFIX=str(alias))
            with (prefix / ".den-Cellar-mutation.lock").open("r+") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                alias_install = start(alias_env, "install", "shared")
                wait_blocked(alias_install)
                require(not (alias / "bin").exists(), "alias operation mutated before ownership")
                fcntl.flock(lock, fcntl.LOCK_UN)
                finish(alias_install)
            print("PASS: Cellar symlink aliases contend on the canonical store lock")

            # Recoverability must not depend on opening the store being left.
            recovery = environment("recovery-home")
            recovery.pop("DEN_PREFIX")
            recovery_home = Path(recovery["DEN_HOME"])
            working_prefix = root / "recovery-prefix"
            recovery_config = recovery_home / "config.json"
            specdir = recovery_home / "services/recovery-service"
            specdir.mkdir(parents=True)
            (specdir / "spec.json").write_text(json.dumps({
                "name": "recovery-service", "argv": ["/bin/sleep", "60"], "restart": "never"}))
            recovery_manifest = recovery_home / "manifests/ROOT/manifest.json"
            recovery_manifest.parent.mkdir(parents=True)
            recovery_manifest.write_text(json.dumps({"packages": {"homebrew": {"recorded": "1"}}}))
            for failure in ("unavailable", "bad-registry"):
                recovery_config.write_text(json.dumps({"store": {"prefix": str(working_prefix)}}))
                registry = working_prefix / "Cellar/.den-homes.json"
                if registry.exists():
                    registry.write_text(json.dumps([str(recovery_home.resolve())]))
                run(recovery, "services", "start", "recovery-service")
                try:
                    if failure == "unavailable":
                        damaged = root / "not-a-prefix"
                        damaged.write_text("unrelated file\n")
                        recovery_config.write_text(json.dumps({"store": {"prefix": str(damaged)}}))
                    else:
                        registry.write_text("broken registry\n")
                    run(recovery, "services", "stop", "recovery-service")
                    run(recovery, "pin", "recorded")
                    replacement = root / ("replacement-" + failure)
                    run(recovery, "set", "store.prefix", str(replacement))
                    require(json.loads(recovery_config.read_text())["store"]["prefix"] == str(replacement),
                            "prefix recovery did not persist")
                    require(not replacement.exists(), "home-only config write created a Cellar")
                    if failure == "unavailable":
                        require(damaged.read_text() == "unrelated file\n", "damaged prefix changed")
                    else:
                        require(registry.read_text() == "broken registry\n", "recovery rewrote bad registry")
                finally:
                    recovery_config.write_text(json.dumps({"store": {"prefix": str(working_prefix)}}))
                    if registry.exists():
                        registry.write_text(json.dumps([str(recovery_home.resolve())]))
                    run(recovery, "services", "stop", "recovery-service")
            print("PASS: service stop, pin and prefix recovery survive unavailable/malformed old stores")

            # Resume must own the destination before examining/discarding a
            # keg left in flight, and retain both stores through final linking.
            migration = environment("migration-home")
            source = root / "migration-brew"
            migration.update(DEN_PREFIX=str(source), HOMEBREW_PREFIX=str(source),
                             HOMEBREW_CELLAR=str(source / "Cellar"))
            moving = package("moving", "1")
            index(migration, [moving])
            run(migration, "install", "moving")
            run(migration, "set", "store.prefix", str(source))
            migration.pop("DEN_PREFIX")
            migration_home = Path(migration["DEN_HOME"])
            destination = migration_home / "prefix"
            competing_keg = destination / "Cellar/moving/1"
            competing_keg.mkdir(parents=True)
            marker = competing_keg / ".den-pour-incomplete"
            marker.write_text("active pour owner\n")
            payload = competing_keg / "owned-by-competitor"
            payload.write_text("must survive while destination is locked\n")
            journal = migration_home / "migrate-prefix.json"
            journal.write_text(json.dumps({"from": str(source), "to": str(destination),
                                           "phase": "pour", "pouring": "moving/1"}))
            journal_before = journal.read_bytes()
            with (destination / ".den-Cellar-mutation.lock").open("w+") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                resume = start(migration, "migrate-prefix", "--resume")
                wait_blocked(resume)
                require(payload.read_text() == "must survive while destination is locked\n"
                        and marker.read_text() == "active pour owner\n",
                        "migration reclaimed an in-flight keg before owning the destination")
                require(journal.read_bytes() == journal_before, "blocked migration changed its journal")
                fcntl.flock(lock, fcntl.LOCK_UN)
                finish(resume)
            require(subprocess.check_output([str(destination / "bin/moving")], text=True).strip()
                    == "moving 1", "migration did not finish after destination ownership became available")
            print("PASS: prefix migration waits before destination recovery and completes under both locks")
        finally:
            release.set()
            for child in children:
                if child.poll() is None:
                    child.kill()
                child.communicate()
            server.shutdown()
            server.server_close()
            serving.join()


if __name__ == "__main__":
    main()
