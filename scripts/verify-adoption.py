#!/usr/bin/env python3
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
"""Verify manual Den adoption through the real CLI in a fresh scratch prefix.

Property: installed programs run, dependency removal is refused, two source
versions can be switched, and failed installs preserve the working environment.
Requires network access to Homebrew/GHCR and a host C compiler. No step skips.
This is a local-build journey, not evidence for published-release validation.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import pwd
import shlex
import signal
import subprocess
import sys
import tarfile
from datetime import datetime, timezone


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    require(binary.is_file() and os.access(binary, os.X_OK), "binary is not executable")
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
        "binary": str(binary), "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
        "source_commit": subprocess.check_output(
            ["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip(),
        "root": str(root), "steps": [], "status": "running",
    }

    def run(name, command, *, failure=None, contains=None, equals=None):
        print(f"RUN {name}: {shlex.join(map(str, command))}", flush=True)
        log = root / "logs" / f"{len(report['steps']) + 1:02d}-{name}.log"
        with subprocess.Popen(list(map(str, command)), cwd=root, env=env,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, start_new_session=True) as process:
            try:
                output, _ = process.communicate(timeout=1200)
            except BaseException:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                output, _ = process.communicate()
                log.write_text(output)
                raise
            result = subprocess.CompletedProcess(command, process.returncode, output)
        log.write_text(result.stdout)
        report["steps"].append({"name": name, "exit_code": result.returncode,
                                "log": str(log)})
        if failure is None:
            require(result.returncode == 0, f"{name} exited {result.returncode}; see {log}")
        else:
            require(result.returncode != 0 and failure.lower() in result.stdout.lower(),
                    f"{name} did not refuse for {failure!r}; see {log}")
        if contains is not None:
            require(contains in result.stdout, f"{name} omitted {contains!r}; see {log}")
        if equals is not None:
            require(result.stdout.strip() == equals, f"{name} output differs; see {log}")
        print(f"PASS {name}", flush=True)
        return result.stdout

    def den(name, *args, **checks):
        return run(name, [binary, *args], **checks)

    manifest = den_home / "manifests" / "ROOT" / "manifest.json"
    fixture = repo / "tests" / "fixtures" / "den-fixture-tap"
    package, tap = "den-vr-hello", "den-fixture/adoption"
    qualified = f"{tap}/{package}"

    def source_tap(version, *, bad_hash=False):
        # The expected text comes from the committed fixture. The generated
        # archive contains C source, not a prebuilt executable: make must run.
        original = (fixture / "payload" / package).read_text()
        require('echo "den-vr-hello 1.0.0"' in original, "hello fixture contract changed")
        directory = root / f"fixture-{version}"
        source = directory / "source"
        formula_dir = directory / "tap" / "Formula"
        source.mkdir(parents=True)
        formula_dir.mkdir(parents=True)
        (source / "hello.c").write_text(
            '#include <stdio.h>\nint main(void) { puts("den-vr-hello '
            + version + '"); return 0; }\n')
        (source / "Makefile").write_text(
            "all:\n\t$(CC) $(CFLAGS) hello.c -o den-vr-hello\n"
            "install: all\n\tinstall -d \"$(DESTDIR)$(PREFIX)/bin\"\n"
            "\tinstall -m 755 den-vr-hello \"$(DESTDIR)$(PREFIX)/bin/den-vr-hello\"\n")
        archive = directory / f"{package}-{version}.tar.gz"
        with tarfile.open(archive, "w:gz") as tar:
            tar.add(source, arcname=f"{package}-{version}")
        digest = "0" * 64 if bad_hash else hashlib.sha256(archive.read_bytes()).hexdigest()
        formula = (fixture / "Formula" / f"{package}.rb.in").read_text()
        formula = formula.replace("@URL@", archive.as_uri()).replace("@SHA256@", digest)
        formula = formula.replace('version "1.0.0"', f'version "{version}"')
        formula = formula.replace('    bin.install "den-vr-hello"',
                                  '    system "make"\n'
                                  '    system "make", "install", "PREFIX=#{prefix}"')
        (formula_dir / f"{package}.rb").write_text(formula)
        return directory / "tap"

    try:
        den("version", "--version")
        config = den("isolation", "config")
        for key, expected in (("den_home", den_home), ("prefix", prefix),
                              ("store", prefix / "Cellar")):
            values = [line.split(":", 1)[1].strip() for line in config.splitlines()
                      if line.startswith(key + ":")]
            require(values == [str(expected)], f"config {key} escapes the isolated layout: {values}")
        den("update", "update")
        den("bottle", "install", "jq")
        run("bottle-exec", [prefix / "bin" / "jq", "-nc", '{answer: (6 * 7)}'],
            equals='{"answer":42}')
        packages = json.loads(manifest.read_text())["packages"]["homebrew"]
        require("jq" in packages and "oniguruma" in packages,
                "jq's runtime dependency was not recorded")
        before = manifest.read_bytes()
        den("dependency-refusal", "uninstall", "oniguruma", failure="required by jq")
        require(manifest.read_bytes() == before, "dependency refusal changed the manifest")

        for version in ("1.0.0", "2.0.0"):
            if version != "1.0.0":
                den("untap-v1", "tap", "--remove", tap)
            tap_source = source_tap(version)
            den(f"tap-{version}", "tap", "add", tap, tap_source)
            if version == "1.0.0":
                den(f"source-{version}", "install", "--build-from-source", qualified)
            else:
                den(f"upgrade-{version}", "upgrade", qualified)
            run(f"source-exec-{version}", [prefix / "bin" / package],
                equals=f"{package} {version}")
            require((prefix / "Cellar" / package / version / "bin" / package).is_file(),
                    f"missing built keg {version}")
        for version in ("1.0.0", "2.0.0"):
            den(f"switch-{version}", "use", qualified, version)
            run(f"switch-exec-{version}", [prefix / "bin" / package],
                equals=f"{package} {version}")
            packages = json.loads(manifest.read_text())["packages"]["homebrew"]
            require(packages.get(qualified) == version, "version switch did not update the manifest")

        den("untap-v2", "tap", "--remove", tap)
        den("tap-invalid", "tap", "add", tap, source_tap("3.0.0", bad_hash=True))
        before = manifest.read_bytes()
        executable = (prefix / "bin" / package).resolve()
        before_binary = executable.read_bytes()
        den("failed-upgrade", "upgrade", qualified, failure="SHA256 mismatch")
        require(manifest.read_bytes() == before, "failed install changed the manifest")
        require((prefix / "bin" / package).resolve() == executable
                and executable.read_bytes() == before_binary,
                "failed install changed the active executable")
        run("after-failure-exec", [prefix / "bin" / package], equals=f"{package} 2.0.0")
        require(not (prefix / "Cellar" / package / "3.0.0").exists(),
                "failed checksum left an installed keg")
        den("uninstall-source", "uninstall", qualified)
        require(not (prefix / "bin" / package).exists(), "source executable survived uninstall")
        den("untap-invalid", "tap", "--remove", tap)
        doctor = den("doctor", "doctor")
        require("[error]" not in doctor.lower(), "doctor reported an error")
        den("uninstall-jq", "uninstall", "jq")
        den("uninstall-oniguruma", "uninstall", "oniguruma")
        require(not (prefix / "bin" / "jq").exists(), "jq survived uninstall")
        remaining = json.loads(manifest.read_text()).get("packages", {}).get("homebrew", {})
        require(not remaining, f"packages remained in the manifest: {remaining}")
        report["status"] = "passed"
    except BaseException as exc:
        report["status"] = "failed"
        report["error"] = str(exc)
        raise
    finally:
        report["finished_at"] = datetime.now(timezone.utc).isoformat()
        (root / "result.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"Evidence: {root / 'result.json'}", flush=True)
    print("PASS: manual adoption journey (no skips)")


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError) as exc:
        print(f"FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
