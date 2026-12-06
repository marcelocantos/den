#!/usr/bin/env python3
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
"""Real CLI/service journey: permission, quiescence, readiness and rollback."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time

SOURCE = r'''
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
static volatile sig_atomic_t stopping;
static void stop(int signal) { (void)signal; stopping = 1; }
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    if (!strcmp(argv[1], "health")) {
        if (VERSION == 4) { sleep(30); return 1; }
        FILE *f = fopen(argv[2], "r");
        int v = 0; if (f) { fscanf(f, "%d", &v); fclose(f); }
        return v == VERSION ? 0 : 1;
    }
    if (VERSION == 3) return 3;
    signal(SIGTERM, stop);
    if (VERSION == 2) sleep(1); // readiness must tolerate actual startup delay
    FILE *f = fopen(argv[2], "w"); if (!f) return 4;
    fprintf(f, "%d\n", VERSION); fclose(f);
    while (!stopping) pause();
    unlink(argv[2]);
    return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--work-root", required=True, type=Path)
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="service-journey-", dir=args.work_root) as temporary:
        root = Path(temporary)
        home = root / "den"
        prefix = home / "prefix"
        cellar = prefix / "Cellar"
        marker = root / "ready"
        home.mkdir()
        env = dict(os.environ, DEN_HOME=str(home), DEN_PREFIX=str(prefix), DEN_NO_INDEX_CACHE="1")
        env.pop("DEN_ENV", None)
        env["HOME"] = str(root)
        source = root / "service.c"
        source.write_text(SOURCE)
        bins = {}
        for version in range(1, 5):
            bins[version] = cellar / "journey-service" / str(version) / "bin" / "journey-service"
            bins[version].parent.mkdir(parents=True)
            subprocess.run(["/usr/bin/cc", f"-DVERSION={version}", str(source), "-o", str(bins[version])], check=True)
        manifest = home / "manifests" / "ROOT" / "manifest.json"
        manifest.parent.mkdir(parents=True)
        manifest.write_text(json.dumps({"packages": {"homebrew": {"journey-service": "1"}}}))
        specdir = home / "services" / "journey-service"
        specdir.mkdir(parents=True)
        spec = {"name": "journey-service", "argv": [str(bins[1]), "serve", str(marker)],
                "restart": "never", "upgrade": {"package": "journey-service", "policy": "defer",
                "health_argv": [str(bins[1]), "health", str(marker)], "timeout_secs": 2}}
        specpath = specdir / "spec.json"
        specpath.write_text(json.dumps(spec))
        (home / "cache").mkdir()

        def run(*argv, succeeds=True):
            proc = subprocess.run([str(binary), *argv], env=env, capture_output=True, text=True, timeout=20)
            if (proc.returncode == 0) != succeeds:
                raise AssertionError(f"{argv}: exit {proc.returncode}\n{proc.stdout}\n{proc.stderr}")
            return proc

        def index(version):
            (home / "cache" / "index.json").write_text(json.dumps({"packages": [{"name": "journey-service", "version": str(version)}]}))

        def selected(version):
            data = json.loads(manifest.read_text())
            assert data["packages"]["homebrew"]["journey-service"] == str(version), data
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                if marker.exists() and marker.read_text().strip() == str(version):
                    return
                time.sleep(0.025)
            raise AssertionError(f"service did not become ready at {version}")

        run("use", "journey-service", "1")
        # With no registered service, a real unmanaged process still blocks
        # both an upgrade and a version switch. Neither may silently proceed.
        specpath.unlink()
        index(2)
        with subprocess.Popen([str(bins[1]), "serve", str(marker)]) as unmanaged:
            try:
                selected(1)
                run("upgrade", "journey-service", succeeds=False)
                run("use", "journey-service", "2", succeeds=False)
                selected(1)
            finally:
                unmanaged.terminate()
                unmanaged.wait(timeout=5)
        specpath.write_text(json.dumps(spec))
        run("services", "start", "missing-service", succeeds=False)
        run("services", "start", "journey-service")
        try:
            selected(1)
            index(2)
            run("upgrade", "journey-service", succeeds=False)
            selected(1)
            spec["upgrade"]["policy"] = "restart"
            specpath.write_text(json.dumps(spec))
            # An unreadable/unparseable ownership declaration cannot make
            # the running service invisible to upgrade safety.
            old_child = (specdir / "pid").read_text()
            specpath.write_text("{malformed")
            try:
                run("upgrade", "journey-service", succeeds=False)
                run("use", "journey-service", "2", succeeds=False)
                selected(1)
                assert (specdir / "pid").read_text() == old_child
            finally:
                specpath.write_text(json.dumps(spec))
            # Another user's open file must still veto an authorized restart.
            with bins[1].open("rb"):
                run("upgrade", "journey-service", succeeds=False)
            selected(1)
            run("upgrade", "journey-service")
            selected(2)
            assert json.loads(specpath.read_text())["argv"][0] == str(bins[2])
            index(3)
            run("upgrade", "journey-service", succeeds=False)
            selected(2)
            index(4)
            start = time.monotonic()
            run("upgrade", "journey-service", succeeds=False)
            assert time.monotonic() - start < 10, "health timeout was not bounded"
            selected(2)
            run("use", "journey-service", "1")
            selected(1)
            # CLI failure must be nonzero when the supervisor cannot respond.
            supervisor = int((specdir / "sup.pid").read_text())
            os.kill(supervisor, signal.SIGSTOP)
            try:
                run("services", "stop", "journey-service", "--timeout", "1", succeeds=False)
                selected(1)
            finally:
                os.kill(supervisor, signal.SIGCONT)
            run("services", "stop", "journey-service")
            run("services", "start", "journey-service")
            selected(1)
            # Plant an unrelated live PID while the real lock is busy.
            with subprocess.Popen(["/bin/sleep", "30"]) as unrelated:
                (specdir / "sup.pid").write_text(str(unrelated.pid) + "\n")
                run("services", "stop", "journey-service")
                assert unrelated.poll() is None, "stop signalled a planted PID"
                unrelated.terminate()
                unrelated.wait(timeout=5)
            assert not marker.exists(), "service child survived reported stop"
            with (specdir / "sup.pid").open("r+") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            print("service upgrade CLI journey passed: permission, shared-use veto, delayed readiness, rollback, timeout, PID safety")
        finally:
            run("services", "stop", "journey-service")


if __name__ == "__main__":
    main()
