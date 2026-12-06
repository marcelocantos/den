#!/usr/bin/env python3
# Copyright 2026 Marcelo Cantos
# SPDX-License-Identifier: Apache-2.0
"""Exercise numeric settings, competing daemons and real login-shell activation.

Everything runs through the built CLI in a private home below --root. No
LaunchAgent is installed, and the daemon is stopped before its first cycle.
"""

import argparse
import fcntl
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import time


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def wait_until(check, process):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if check():
            return
        require(process.poll() is None, "daemon exited before reaching the expected state")
        time.sleep(0.02)
    raise RuntimeError("daemon did not reach the expected state within 15 seconds")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--root", type=Path, required=True)
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    root = args.root.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="den-operational-", dir=root) as directory:
        home = Path(directory)
        den_home = home / ".den"
        # Exercise the supported installation layout with code outside DEN_HOME.
        den_home.mkdir(parents=True)
        prefix = den_home / "prefix"
        env = {
            "HOME": str(home), "DEN_HOME": str(den_home), "DEN_PREFIX": str(prefix),
            "PATH": "/usr/bin:/bin:/usr/sbin:/sbin", "SHELL": "/bin/bash",
            "LANG": "C", "TMPDIR": str(home),
        }

        def run(*command, ok=True, environment=None, input_text=None):
            result = subprocess.run(command, env=environment or env, input=input_text,
                                    capture_output=True, text=True, timeout=30)
            if ok:
                require(result.returncode == 0,
                        f"{command}: exit {result.returncode}\n{result.stdout}\n{result.stderr}")
            return result

        def den(*command, **kwargs):
            return run(str(binary), *command, **kwargs)

        den("set", "daemon.interval_secs", "3600")
        config = den_home / "config.json"
        require(type(json.loads(config.read_text())["daemon"]["interval_secs"]) is int,
                "first set wrote a string instead of a JSON integer")
        before = config.read_bytes()
        for invalid in ("0", "-1", "+1", "1x", "1.5", "1e3", " 1", "1 ",
                        "18446744073709551616"):
            require(den("set", "daemon.interval_secs", invalid, ok=False).returncode != 0,
                    f"accepted invalid interval {invalid!r}")
            require(config.read_bytes() == before, "invalid setting changed config.json")

        # A real resident daemon uses the first-set interval. Losing contenders
        # must neither alter its PID bytes nor acquire its existing lock inode.
        pid_file = den_home / "daemon.pid"
        log_file = den_home / "daemon.log"
        with (home / "daemon-output.log").open("w+") as output:
            process = subprocess.Popen([str(binary), "daemon", "run"], env=env,
                                       stdout=output, stderr=subprocess.STDOUT)
            try:
                wait_until(lambda: log_file.exists() and
                           "next maintenance check in 3600s" in log_file.read_text(), process)
                expected_pid = f"{process.pid}\n".encode()
                require(pid_file.read_bytes() == expected_pid, "daemon published the wrong PID")
                inode = pid_file.stat().st_ino
                for _ in range(4):
                    rejected = den("daemon", "run", "--once", ok=False)
                    require(rejected.returncode != 0, "competing daemon unexpectedly ran")
                    require(pid_file.read_bytes() == expected_pid, "contender erased the live PID")
                    require(pid_file.stat().st_ino == inode, "contender replaced the lock inode")
                with pid_file.open("r+") as lock_file:
                    try:
                        fcntl.flock(lock_file, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    except BlockingIOError:
                        pass
                    else:
                        raise RuntimeError("running daemon no longer holds its lock")
                den("daemon", "stop")
                require(process.wait(timeout=10) == 0, "daemon did not stop normally")
                require(pid_file.stat().st_ino == inode, "shutdown unlinked the stable inode")
                require(pid_file.read_bytes() == b"", "shutdown retained a stale PID")
                with pid_file.open("r+") as lock_file:
                    fcntl.flock(lock_file, fcntl.LOCK_EX | fcntl.LOCK_NB)
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()
        print("PASS: numeric CLI settings and resident/competing daemon lifecycle")

        # Real interactive login shells run their registered pre-prompt hooks.
        # The probe executable is a controlled PATH fixture, not a fake shell.
        named_path = "/team/nested-name%literal"
        named_slug = "team%2Fnested%2Dname%25literal"
        den("env", "create", named_path)
        switched = den("env", "use", named_path)
        require(f'export DEN_ENV="{named_slug}"' in switched.stdout,
                "direct environment switch encoded its slug twice")
        den("env", "use", "/")
        locations = {"ROOT": prefix / "bin", named_slug: den_home / "envs" / named_slug / "bin"}
        venv_bin = home / "venv" / "bin"
        locations["venv"] = venv_bin
        for name, folder in locations.items():
            folder.mkdir(parents=True, exist_ok=True)
            probe = folder / "den-activation-probe"
            probe.write_text(f"#!/bin/sh\nprintf '%s\\n' {shlex.quote(name)}\n")
            probe.chmod(0o755)
        require(shutil.which("bash"), "bash is required for the shell journey")
        shells = ["/bin/bash"]
        zsh = shutil.which("zsh", path=env["PATH"])
        if os.uname().sysname == "Darwin":
            require(zsh, "zsh is required on macOS")
        if zsh:
            shells.append(zsh)
        for shell in shells:
            shell_name = Path(shell).name
            init = f'eval "$({shlex.quote(str(binary))} init --shell {shell_name})"\n'
            hook = ('_old_hook() { export OLD_HOOK_SEEN=yes; }\nprecmd_functions=(_old_hook)\n'
                    if shell_name == "zsh" else 'PROMPT_COMMAND="export OLD_HOOK_SEEN=yes"\n')
            startup = ('export PATH=/usr/bin:/bin:/usr/sbin:/sbin\n' + hook + init + init +
                       f'export VIRTUAL_ENV={shlex.quote(str(home / "venv"))}\n'
                       f'export PATH={shlex.quote(str(venv_bin))}:"$PATH"\n')
            startup_path = home / (".zshrc" if shell_name == "zsh" else ".bash_profile")
            startup_path.write_text(startup)
            for inherited in (None, "ROOT", named_slug):
                selected = inherited or "ROOT"
                shell_env = dict(env, SHELL=shell, DEN_SHELL=shell_name, ZDOTDIR=str(home),
                                 EXPECTED_ENV=selected, EXPECTED_BIN=str(locations[selected]))
                if inherited:
                    shell_env["DEN_ENV"] = inherited
                commands = """set -e
test "$DEN_ENV" = "$EXPECTED_ENV"
test "$(command -v den-activation-probe)" = "$EXPECTED_BIN/den-activation-probe"
test "$(den-activation-probe)" = "$EXPECTED_ENV"
test "$OLD_HOOK_SEEN" = yes
test "$VIRTUAL_ENV" = "$HOME/venv"
before="$PATH|$LIBRARY_PATH|$CPATH|$PKG_CONFIG_PATH|$CMAKE_PREFIX_PATH|$MANPATH|$INFOPATH"
_den_restore_environment
test "$before" = "$PATH|$LIBRARY_PATH|$CPATH|$PKG_CONFIG_PATH|$CMAKE_PREFIX_PATH|$MANPATH|$INFOPATH"
eval "$(command den shell-env)"
test "$before" = "$PATH|$LIBRARY_PATH|$CPATH|$PKG_CONFIG_PATH|$CMAKE_PREFIX_PATH|$MANPATH|$INFOPATH"
den env use /
test "$DEN_ENV" = ROOT
test "$(den-activation-probe)" = ROOT
exit 0
"""
                run(shell, "-il", environment=shell_env, input_text=commands)
                print(f"PASS: {shell_name} login shell, inherited={inherited!r}, hooks and venv preserved")
        # Explicit paths are literal even when they look like the exported slug.
        literal = den("shell-env", "/" + named_slug, environment=dict(env, DEN_ENV=named_slug))
        require('DEN_ENV="team%252Fnested%252Dname%2525literal"' in literal.stdout,
                "explicit literal environment path was mistaken for an inherited slug")
        for malformed in ("../escape", "a%2fb", "a%00b"):
            require(den("shell-env", environment=dict(env, DEN_ENV=malformed), ok=False).returncode != 0,
                    "invalid inherited slug was accepted")
        print("PASS: explicit path identity and malformed inherited slug refusal")


if __name__ == "__main__":
    main()
