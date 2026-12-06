#!/usr/bin/env python3
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
"""Verify unattended upgrades through real Den and Homebrew in a scratch prefix.

A frozen upstream index supplies real older uv and gh bottles. The daemon must
refresh that index, defer uv while its keg is held open, then upgrade uv after
the descriptor closes. Pinned gh must remain unchanged throughout. Requires
live Homebrew/GHCR and the platform's process inspection tools; outages fail,
never skip. This tests a local binary, not launchd scheduling or a release.
"""

import argparse
from datetime import datetime, timezone
import fcntl
import hashlib
import json
import os
from pathlib import Path
import pwd
import re
import shlex
import signal
import subprocess
import sys


COMMAND_TIMEOUT_SECONDS = 1200
PACKAGES = ("uv", "gh")


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def sha256(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def versions(index):
    packages = json.loads(index)["packages"]
    selected = {}
    for name in PACKAGES:
        matches = [package for package in packages if package.get("name") == name]
        require(len(matches) == 1, f"index must contain exactly one {name} entry")
        version = matches[0].get("version")
        require(isinstance(version, str) and version, f"missing {name} index version")
        require(matches[0].get("archives"), f"{name} has no bottles in this index")
        selected[name] = version
    return selected


def upstream_outage(text):
    return bool(re.search(r"HTTP (?:404|410|429|5\d\d) fetching https?://", text)
                or "Could not resolve host" in text or "Couldn't resolve host" in text
                or "Could not connect to server" in text or "Failed to connect to" in text)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--seed-index", type=Path, required=True,
                        help="unaltered frozen upstream index with older uv and gh bottles")
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    require(binary.is_file() and os.access(binary, os.X_OK), "binary is not executable")
    seed = args.seed_index.resolve(strict=True)
    seed_bytes = seed.read_bytes()
    old = versions(seed_bytes)
    root = args.root.absolute()
    require(not root.is_symlink(), "scratch root must not be a symlink")
    root = root.resolve()
    scratch = Path(subprocess.check_output(["scratch-root"], text=True).strip()).resolve()
    real_home = Path(pwd.getpwuid(os.getuid()).pw_dir).resolve()
    require(root != scratch and root.is_relative_to(scratch),
            "--root must be a task directory below the current scratch-root")
    forbidden = [real_home / ".den", Path("/opt/homebrew"), Path("/usr/local"),
                 Path("/home/linuxbrew/.linuxbrew")]
    require(root != real_home and not any(root.is_relative_to(p.resolve()) for p in forbidden),
            "refusing a daily-driver or Homebrew directory")
    require(not root.exists() or (root.is_dir() and not any(root.iterdir())),
            "--root must be absent or empty; previous evidence is never overwritten")
    root.mkdir(parents=True, exist_ok=True)
    repo = Path(__file__).resolve().parent.parent
    home, den_home, prefix = root / "home", root / "den", root / "prefix"
    for directory in (home, den_home, prefix, root / "tmp", root / "logs"):
        directory.mkdir()
    env = {
        "HOME": str(home), "DEN_HOME": str(den_home), "DEN_PREFIX": str(prefix),
        "DEN_ENV": "/", "PATH": f"{prefix}/bin:/usr/bin:/bin:/usr/sbin:/sbin",
        "TMPDIR": str(root / "tmp"), "XDG_CACHE_HOME": str(root / "cache"),
        "HOMEBREW_PREFIX": str(root / "homebrew"),
        "HOMEBREW_CELLAR": str(root / "homebrew" / "Cellar"),
        "HOMEBREW_CASKROOM": str(root / "homebrew" / "Caskroom"),
        "HOMEBREW_NO_AUTO_UPDATE": "1", "HOMEBREW_NO_ANALYTICS": "1",
        "DEN_APPDIR": str(root / "apps"), "DEN_FONTDIR": str(root / "fonts"),
        "DEN_CASK_PKG_ROOT": str(root / "pkgroot"),
        "USER": pwd.getpwuid(os.getuid()).pw_name, "LANG": "en_US.UTF-8",
    }
    report = {
        "started_at": datetime.now(timezone.utc).isoformat(),
        "binary": str(binary), "binary_sha256": sha256(binary),
        "source_commit": subprocess.check_output(
            ["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip(),
        "source_status": subprocess.check_output(
            ["git", "-C", str(repo), "status", "--short"], text=True),
        "seed_index": str(seed), "seed_sha256": hashlib.sha256(seed_bytes).hexdigest(),
        "seed_versions": old, "root": str(root), "environment": env,
        "steps": [], "status": "running", "skips": [],
        "coverage_limits": [
            "Direct daemon --once cycles do not verify launchd scheduling.",
            "trust.unattended=warn permits single-source bottles; this does not prove "
            "independent replica coverage.",
            "No concurrent Den mutation is exercised.",
        ],
    }

    def save_report():
        temporary = root / "result.json.tmp"
        temporary.write_text(json.dumps(report, indent=2) + "\n")
        temporary.replace(root / "result.json")

    def run(name, command):
        print(f"RUN {name}: {shlex.join(map(str, command))}", flush=True)
        log = root / "logs" / f"{len(report['steps']) + 1:02d}-{name}.log"
        step = {"name": name, "command": list(map(str, command)), "log": str(log),
                "started_at": datetime.now(timezone.utc).isoformat()}
        report["steps"].append(step)
        save_report()
        # Output goes straight to disk so interruption preserves the last line.
        with log.open("w") as output:
            with subprocess.Popen(list(map(str, command)), cwd=root, env=env,
                                  stdout=output, stderr=subprocess.STDOUT,
                                  start_new_session=True) as process:
                step["pid"] = process.pid
                save_report()
                try:
                    process.wait(timeout=COMMAND_TIMEOUT_SECONDS)
                except BaseException:
                    try:
                        os.killpg(process.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        pass
                    process.wait()
                    step["exit_code"] = process.returncode
                    raise
        step["exit_code"] = process.returncode
        step["finished_at"] = datetime.now(timezone.utc).isoformat()
        output = log.read_text()
        if process.returncode != 0 and upstream_outage(output):
            report["failure_kind"] = "upstream-outage"
        save_report()
        require(process.returncode == 0,
                f"{'OUTAGE: ' if report.get('failure_kind') == 'upstream-outage' else ''}"
                f"{name} exited {process.returncode}; see {log}. "
                "Required upstream services and frozen bottles must be available; no skips.")
        print(f"PASS {name}", flush=True)
        return output

    def den(name, *arguments):
        return run(name, [binary, *arguments])

    def check_executable(name, version, stage):
        link = prefix / "bin" / name
        executable = link.resolve(strict=True)
        keg = prefix / "Cellar" / name / version
        require(executable.is_relative_to(keg), f"{name} executable escapes its expected keg")
        output = run(f"{stage}-{name}-exec", [link, "--version"])
        fields = output.splitlines()[0].split()
        expected = ["gh", "version", version] if name == "gh" else ["uv", version]
        require(fields[:len(expected)] == expected, f"{name} executed an unexpected version")
        receipt = json.loads((keg / "DEN_RECEIPT.json").read_text())
        require(receipt.get("poured_by") == "den" and receipt.get("name") == name
                and receipt.get("version") == version and not receipt.get("built_from_source"),
                f"{name} is not a completed real Den bottle install")
        require(not (keg / ".den-pour-incomplete").exists(), f"{name} pour is incomplete")
        return {"path": str(executable), "sha256": sha256(executable), "receipt": receipt}

    manifest = den_home / "manifests" / "ROOT" / "manifest.json"
    index = den_home / "cache" / "index.json"
    state_path = den_home / "daemon_state.json"
    activity_path = den_home / "activity.json"
    pins_path = den_home / "pins.json"
    live_plist = real_home / "Library" / "LaunchAgents" / "dev.den.daemon.plist"
    original_plist = live_plist.read_bytes() if live_plist.exists() else None

    def snapshot_cycle(stage):
        current_bytes = index.read_bytes()
        current = versions(current_bytes)
        (root / f"index-{stage}.json").write_bytes(current_bytes)
        state_bytes = state_path.read_bytes()
        (root / f"state-{stage}.json").write_bytes(state_bytes)
        state = json.loads(state_bytes)
        (root / f"manifest-{stage}.json").write_bytes(manifest.read_bytes())
        activity = json.loads(activity_path.read_text()) if activity_path.exists() else []
        (root / f"activity-{stage}.json").write_text(json.dumps(activity, indent=2) + "\n")
        report[stage] = {"index_sha256": hashlib.sha256(current_bytes).hexdigest(),
                         "versions": current, "state": state, "activity": activity}
        if upstream_outage("\n".join(state.get("errors", []))):
            report["failure_kind"] = "upstream-outage"
        save_report()
        require(not state.get("errors"),
                f"{'OUTAGE: ' if report.get('failure_kind') == 'upstream-outage' else ''}"
                f"{stage} daemon errors: {state.get('errors')}")
        require(state.get("last_check"), f"{stage} did not record a maintenance check")
        require(current_bytes != seed_bytes, "daemon did not refresh the frozen index")
        for name in PACKAGES:
            require(current[name] != old[name], f"fresh upstream {name} is not newer than seed")
        # The daemon now preserves its lock inode across invocations. Clean
        # exit clears the PID and releases the lock instead of unlinking it.
        with (den_home / "daemon.pid").open("r+") as daemon_lock:
            require(not daemon_lock.read(), "one-shot daemon left its PID published")
            fcntl.flock(daemon_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        require(not (home / "Library" / "LaunchAgents").exists(),
                "journey unexpectedly created a LaunchAgent")
        require((live_plist.read_bytes() if live_plist.exists() else None) == original_plist,
                "one-shot daemon changed the real LaunchAgent")
        return current, state, activity

    def interrupt(signum, _frame):
        raise InterruptedError(f"received {signal.Signals(signum).name}")

    previous_sigterm = signal.signal(signal.SIGTERM, interrupt)
    try:
        save_report()
        (root / "seed-index.json").write_bytes(seed_bytes)
        index.parent.mkdir()
        index.write_bytes(seed_bytes)
        den("version", "--version")
        config = den("isolation", "config")
        for key, expected in (("den_home", den_home), ("prefix", prefix),
                              ("store", prefix / "Cellar"), ("shares_brew_cellar", "no")):
            values = [line.split(":", 1)[1].strip() for line in config.splitlines()
                      if line.startswith(key + ":")]
            require(values == [str(expected)], f"config {key} escapes isolation: {values}")
        for key, value in (("daemon.auto_download", "true"), ("daemon.auto_upgrade", "true"),
                           ("daemon.upgrade_window", ""), ("trust.unattended", "warn"),
                           ("trust.unattended_source_builds", "off"), ("trust.notify", "false")):
            den(f"set-{key}", "set", key, value)
        report["settings"] = json.loads((den_home / "config.json").read_text())
        for section, expected in (("daemon", {"auto_download": True, "auto_upgrade": True,
                                              "upgrade_window": ""}),
                                  ("trust", {"unattended": "warn", "notify": False,
                                             "unattended_source_builds": "off"})):
            require(all(report["settings"][section].get(key) == value
                        for key, value in expected.items()), f"unexpected {section} settings")
        den("install-frozen-bottles", "--unattended", "install", "uv", "gh")
        require(index.read_bytes() == seed_bytes, "initial installation changed the frozen index")
        require(json.loads(manifest.read_text())["packages"]["homebrew"] == old,
                "initial manifest does not match the frozen versions")
        installed = {name: check_executable(name, old[name], "seed") for name in PACKAGES}
        report["seed_installs"] = installed
        (root / "manifest-seed.json").write_bytes(manifest.read_bytes())
        den("pin-gh", "pin", "gh")
        pinned = pins_path.read_bytes()
        require(json.loads(pinned)["pins"] == {"gh": {"version": old["gh"]}},
                "CLI pin did not record the frozen gh version")
        before_manifest = manifest.read_bytes()
        before_activity = json.loads(activity_path.read_text()) if activity_path.exists() else []
        # A parent-owned descriptor is visible to the real process inspector,
        # without replacing lsof or manufacturing a process-inspection result.
        with Path(installed["uv"]["path"]).open("rb") as held_file:
            report["held_file"] = {"path": held_file.name, "pid": os.getpid(),
                                   "descriptor": held_file.fileno()}
            den("daemon-held-open", "daemon", "run", "--once")
            current, state, activity = snapshot_cycle("held")
            require(manifest.read_bytes() == before_manifest,
                    "daemon changed the manifest while uv was open and gh pinned")
            require(activity == before_activity, "deferred cycle recorded an upgrade")
            require(not state.get("last_upgrade"), "deferred cycle claimed a completed upgrade")
            pending = {entry["name"]: entry for entry in state.get("pending", [])}
            require(set(pending) == set(PACKAGES)
                    and all(pending[name].get("installed") == old[name]
                            and pending[name].get("available") == current[name] for name in PACKAGES),
                    "held cycle did not discover both real upstream upgrades")
            require(state.get("deferred") == [{"name": "uv", "installed": old["uv"],
                                               "available": current["uv"],
                                               "reason": "binary in use"}],
                    "uv was not deferred because its real keg file was open")
            for name in PACKAGES:
                observed = check_executable(name, old[name], "held")
                require(observed == installed[name], f"{name} changed during the held cycle")
            require(pins_path.read_bytes() == pinned, "daemon changed the gh pin")

        den("daemon-released", "daemon", "run", "--once")
        current, state, activity = snapshot_cycle("released")
        expected = {"uv": current["uv"], "gh": old["gh"]}
        require(json.loads(manifest.read_text())["packages"]["homebrew"] == expected,
                "daemon did not upgrade only uv and preserve pinned gh")
        report["upgraded_uv"] = check_executable("uv", current["uv"], "released")
        require(check_executable("gh", old["gh"], "released") == installed["gh"],
                "pinned gh changed after the automatic upgrade")
        require(pins_path.read_bytes() == pinned, "automatic upgrade changed the gh pin")
        require(sha256(Path(installed["uv"]["path"])) == installed["uv"]["sha256"],
                "automatic upgrade changed the retained old uv executable")
        require(state.get("last_upgrade") and state["last_upgrade"] >= state["last_check"],
                "daemon did not record a completed upgrade in this cycle")
        require(not state.get("deferred") and not state.get("trust_held")
                and not state.get("disabled_blocked"), "automatic upgrade remains blocked")
        pending = state.get("pending", [])
        require(len(pending) == 1 and pending[0].get("name") == "gh"
                and pending[0].get("installed") == old["gh"]
                and pending[0].get("available") == current["gh"],
                "pending upgrades do not preserve only pinned gh")
        require(activity[:len(before_activity)] == before_activity
                and len(activity) == len(before_activity) + 1,
                "daemon did not record exactly one automatic upgrade")
        upgrade = activity[-1]
        require(upgrade.get("package") == "uv" and upgrade.get("from") == old["uv"]
                and upgrade.get("to") == current["uv"] and upgrade.get("trigger") == "daemon"
                and state["last_check"] <= upgrade.get("timestamp", 0) <= state["last_upgrade"],
                "activity does not agree with the real automatic uv upgrade")
        den("daemon-status", "daemon", "status")
        trust_ledger = den_home / "trust" / "degraded_installs.json"
        report["trust_ledger"] = json.loads(trust_ledger.read_text()) if trust_ledger.exists() else None
        report["status"] = "passed"
    except BaseException as exc:
        report["status"] = "failed"
        report["error"] = str(exc)
        raise
    finally:
        signal.signal(signal.SIGTERM, previous_sigterm)
        report["finished_at"] = datetime.now(timezone.utc).isoformat()
        save_report()
        print(f"Evidence: {root / 'result.json'}", flush=True)
    print("PASS: automatic upgrade journey (no skips)")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError, ValueError, KeyError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
