#!/usr/bin/env python3
"""Deterministic two-process interleavings of den commands.

Usage: races.py <txn_driver> <crashinj.dylib> <workdir> <outdir>

Each case starts process A with a pause (PAUSE_AT=<n> before its n-th
mutation, or PAUSE_ON_OPEN=<path> before it first opens that path), waits
until A is parked there, runs process B to completion, resumes A, and
prints both exit codes, their output and the final visible state.
The pause points are looked up by name in a numbered dry run of A, so the
cases do not depend on hard-coded counts.
"""

import os
import shutil
import subprocess
import sys
import time
from pathlib import Path


def env_for(dylib, root, extra):
    env = dict(os.environ)
    env["DYLD_INSERT_LIBRARIES"] = str(dylib)
    env["CRASH_ROOT"] = str(root)
    env.update(extra)
    return env


def restore(base, root):
    if root.exists():
        shutil.rmtree(root)
    shutil.copytree(base, root, symlinks=True)


def numbered(driver, dylib, root, base, args, log):
    restore(base, root)
    if log.exists():
        log.unlink()
    subprocess.run([str(driver), str(root)] + args, env=env_for(dylib, root, {"CRASH_LOG": str(log)}),
                   capture_output=True, text=True)
    return log.read_text().splitlines()


def index_of(ops, *needles):
    for line in ops:
        if all(n in line for n in needles):
            return int(line.split()[0])
    raise SystemExit(f"no mutation matching {needles}")


def interleave(driver, dylib, root, base, a_args, a_env, b_args, work, b_env=None):
    restore(base, root)
    pause = work / "paused"
    resume = work / "resume"
    for f in (pause, resume):
        if f.exists():
            f.unlink()
    env = env_for(dylib, root, dict(a_env, PAUSE_FILE=str(pause), RESUME_FILE=str(resume)))
    a = subprocess.Popen([str(driver), str(root)] + a_args, env=env, stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, text=True)
    deadline = time.time() + 60
    while not pause.exists():
        if a.poll() is not None or time.time() > deadline:
            out = a.communicate()[0] if a.poll() is not None else ""
            raise SystemExit(f"A never paused (rc={a.returncode}): {out}")
        time.sleep(0.01)
    benv = dict(os.environ)
    benv.pop("DYLD_INSERT_LIBRARIES", None)
    if b_env:
        benv = env_for(dylib, root, b_env)
    b = subprocess.run([str(driver), str(root)] + b_args, env=benv, capture_output=True, text=True)
    resume.touch()
    a_out = a.communicate(timeout=120)[0]
    return a.returncode, a_out, b.returncode, b.stdout + b.stderr


def state(driver, root, cmd="state"):
    return subprocess.run([str(driver), str(root), cmd], capture_output=True, text=True).stdout


def main():
    driver, dylib, work, out = (Path(a).resolve() for a in sys.argv[1:5])
    work.mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)
    root = work / "root"
    base = work / "race-base"
    if root.exists():
        shutil.rmtree(root)
    r = subprocess.run([str(driver), str(root), "setup"], capture_output=True, text=True)
    if r.returncode != 0:
        raise SystemExit("setup failed: " + r.stdout + r.stderr)
    if base.exists():
        shutil.rmtree(base)
    shutil.copytree(root, base, symlinks=True)
    report = []

    def case(title, expect, a_rc, a_out, b_rc, b_out, final):
        report.append(f"## {title}\nexpected: {expect}\nA rc={a_rc}\n{a_out.strip()}\n"
                      f"B rc={b_rc}\n{b_out.strip()}\nfinal state:\n{final.strip()}\n")

    up_ops = numbered(driver, dylib, root, base, ["upgrade"], work / "ops-upgrade.log")
    (out / "ops-upgrade.log").write_text("\n".join(up_ops) + "\n")

    # R1: den cleanup runs while den upgrade is between its pour and its
    # manifest write.
    k = index_of(up_ops, "rename", "manifest.json.tmp")
    res = interleave(driver, dylib, root, base, ["upgrade"], {"PAUSE_AT": str(k)}, ["cleanup"], work)
    case("R1 upgrade paused before its manifest rename; cleanup runs", "STATE v2", *res,
         state(driver, root))

    # R2: a materialise (any other den command) reads the manifest before
    # the upgrade writes it and does its linking after the upgrade finished.
    res = interleave(driver, dylib, root, base, ["materialise"],
                     {"PAUSE_ON_OPEN": "prefix-linked/hello"}, ["upgrade"], work)
    case("R2 materialise snapshot taken, upgrade runs to the end, materialise resumes",
         "STATE v2", *res, state(driver, root))

    # R3: an uninstall completes while an upgrade is past its planning
    # (first mutation) and before its manifest write.
    res = interleave(driver, dylib, root, base, ["upgrade"], {"PAUSE_AT": "1"}, ["uninstall"], work)
    case("R3 upgrade paused at its first mutation; uninstall runs", "STATE none (the uninstall stands)",
         *res, state(driver, root))

    # R4: two upgrades in one DEN_HOME (the daemon and the user). B is
    # parked just before marking its extracted keg; A runs to the end.
    k = index_of(up_ops, "tmp-extract-hello-2.0/hello/2.0/.den-pour-incomplete")
    res = interleave(driver, dylib, root, base, ["upgrade"], {"PAUSE_AT": str(k)}, ["upgrade"], work)
    case("R4 second upgrade parked before P7; first upgrade runs to the end; second resumes",
         "STATE v2", *res, state(driver, root))

    # R5: two upgrades; the second, parked after its is_installed check
    # (first mutation), resumes after the first finished, removes the
    # finished keg at P5 and is killed before its rename.
    res = interleave(driver, dylib, root, base, ["upgrade"],
                     {"PAUSE_AT": "1", "CRASH_MATCH": "tmp-extract-hello-2.0/hello/2.0 -> "},
                     ["upgrade"], work)
    case("R5 second upgrade parked at its first mutation, resumes after the first finished, "
         "killed at its P8 rename", "STATE v2", *res, state(driver, root))

    # R6: config.json lost update. A reads config.json, parks before its
    # temp file; B sets trust.unattended=refuse; A resumes.
    restore(base, root)
    cfg_base = work / "cfg-base"
    if cfg_base.exists():
        shutil.rmtree(cfg_base)
    subprocess.run([str(driver), str(root), "set", "daemon.interval_secs", "600"], check=True,
                   capture_output=True)
    shutil.copytree(root, cfg_base, symlinks=True)
    res = interleave(driver, dylib, root, cfg_base, ["set", "daemon.auto_upgrade", "true"],
                     {"PAUSE_AT": "1"}, ["set", "trust.unattended", "refuse"], work)
    got = subprocess.run([str(driver), str(root), "get", "trust.unattended"], capture_output=True,
                         text=True)
    case("R6 two `den config set` at once", "trust.unattended = refuse and daemon.auto_upgrade = true",
         *res, "trust.unattended -> rc=%d %s" % (got.returncode, (got.stdout + got.stderr).strip()))

    # R7: a crash after the first symlink of the link pass, then any command
    # that materialises, then `den uninstall`: the first link survives.
    restore(base, root)
    crash = subprocess.run([str(driver), str(root), "upgrade"], capture_output=True, text=True,
                           env=env_for(dylib, root, {"CRASH_MATCH": f"symlink {root}/prefix/bin/hello-extra"}))
    mat = subprocess.run([str(driver), str(root), "materialise"], capture_output=True, text=True)
    after_mat = state(driver, root)
    un = subprocess.run([str(driver), str(root), "uninstall"], capture_output=True, text=True)
    case("R7 crash in the link pass, materialise, uninstall", "STATE none",
         crash.returncode, "after the materialise:\n" + after_mat, un.returncode,
         un.stdout + un.stderr, state(driver, root))

    # R8: a crash in `den uninstall` after its manifest write, then the same
    # uninstall again: opt/<n> is never released.
    restore(base, root)
    k = index_of(numbered(driver, dylib, root, base, ["uninstall"], work / "ops-uninstall.log"),
                 "unlink", "prefix/bin/hello-extra")
    restore(base, root)
    crash = subprocess.run([str(driver), str(root), "uninstall"], capture_output=True, text=True,
                           env=env_for(dylib, root, {"CRASH_AT": str(k)}))
    again = subprocess.run([str(driver), str(root), "uninstall"], capture_output=True, text=True)
    case("R8 crash in uninstall after the manifest write, uninstall again", "STATE none",
         crash.returncode, "", again.returncode, again.stdout + again.stderr, state(driver, root))

    text = "\n".join(report)
    (out / "races.txt").write_text(text)
    print(text)


if __name__ == "__main__":
    main()
