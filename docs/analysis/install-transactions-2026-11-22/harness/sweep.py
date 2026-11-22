#!/usr/bin/env python3
"""Crash den at every file-system mutation of a command, then run it again.

Usage: sweep.py <txn_driver> <crashinj.dylib> <workdir> <outdir>

For each operation (upgrade, uninstall, cleanup) the command is run once to
number its mutations (CRASH_LOG), then once per mutation k with CRASH_AT=k
(the process is killed just before mutation k), on a fresh copy of the same
starting tree at the same absolute path (den's ledgers hold absolute paths).
After each crash the visible state is classified (txn_driver state), the
same command is run again without injection, and the state is classified
again.

For "upgrade", every crash that leaves an unfinished keg is followed by a
second crash at each mutation of the rerun that deletes inside that keg
(the P0 remove_all), then a final clean rerun.

Writes <outdir>/sweep-<op>.tsv and <outdir>/sweep-summary.txt.
"""

import os
import shutil
import subprocess
import sys
from collections import Counter
from pathlib import Path


def run(driver, dylib, root, cmd, env_extra=None, inject=True):
    env = dict(os.environ)
    env.pop("DYLD_INSERT_LIBRARIES", None)
    if inject:
        env["DYLD_INSERT_LIBRARIES"] = str(dylib)
        env["CRASH_ROOT"] = str(root)
    if env_extra:
        env.update(env_extra)
    return subprocess.run([str(driver), str(root), cmd], env=env, capture_output=True, text=True)


def state(driver, root, cmd="state", tag="STATE "):
    out = run(driver, None, root, cmd, inject=False).stdout
    verdict = "?"
    lines = []
    for line in out.splitlines():
        if line.startswith(tag):
            verdict = line[len(tag):]
        else:
            lines.append(line)
    return verdict, lines


def restore(base, root):
    if root.exists():
        shutil.rmtree(root)
    shutil.copytree(base, root, symlinks=True)


def numbered_ops(driver, dylib, root, cmd, logfile, extra=None):
    if logfile.exists():
        logfile.unlink()
    env = {"CRASH_LOG": str(logfile)}
    if extra:
        env.update(extra)
    r = run(driver, dylib, root, cmd, env)
    ops = logfile.read_text().splitlines() if logfile.exists() else []
    return r, ops


def diff(lines, want):
    return "; ".join(l for l in lines if l not in want)


def main():
    driver, dylib, work, out = (Path(a).resolve() for a in sys.argv[1:5])
    out.mkdir(parents=True, exist_ok=True)
    work.mkdir(parents=True, exist_ok=True)
    root = work / "root"
    summary = []

    # Starting trees.
    bases = {}
    base_setup = work / "base-installed"
    if base_setup.exists():
        shutil.rmtree(base_setup)
    if root.exists():
        shutil.rmtree(root)
    r = run(driver, None, root, "setup", inject=False)
    if r.returncode != 0:
        sys.exit("setup failed: " + r.stdout + r.stderr)
    shutil.copytree(root, base_setup, symlinks=True)
    bases["upgrade"] = base_setup
    bases["uninstall"] = base_setup
    base_upgraded = work / "base-upgraded"
    if base_upgraded.exists():
        shutil.rmtree(base_upgraded)
    r = run(driver, None, root, "upgrade", inject=False)
    if r.returncode != 0:
        sys.exit("upgrade failed: " + r.stdout + r.stderr)
    shutil.copytree(root, base_upgraded, symlinks=True)
    bases["cleanup"] = base_upgraded

    reference = {}
    for name, base in (("v1", base_setup), ("v2", base_upgraded)):
        restore(base, root)
        reference[name] = state(driver, root)
    summary.append("reference v1: " + " | ".join(reference["v1"][1]))
    summary.append("reference v2: " + " | ".join(reference["v2"][1]))

    for op in ("upgrade", "uninstall", "cleanup"):
        restore(bases[op], root)
        log = work / f"count-{op}.log"
        r, ops = numbered_ops(driver, dylib, root, op, log)
        clean_verdict, _ = state(driver, root)
        rows = []
        after_crash = Counter()
        after_rerun = Counter()
        for k in range(1, len(ops) + 1):
            restore(bases[op], root)
            r = run(driver, dylib, root, op, {"CRASH_AT": str(k)})
            if r.returncode != 137:
                rows.append(f"{k}\t{ops[k-1]}\tNO-CRASH rc={r.returncode}\t\t")
                continue
            v1, l1 = state(driver, root)
            want = reference["v1" if op != "cleanup" else "v2"][1]
            d1 = diff(l1, want) if v1 == "MIXED" or "FALSE_KEG" in v1 else ""
            r2 = run(driver, None, root, op, inject=False)
            v2, l2 = state(driver, root)
            target = {"upgrade": reference["v2"][1], "uninstall": None, "cleanup": reference["v2"][1]}[op]
            d2 = diff(l2, target) if target is not None and (v2 == "MIXED" or "FALSE_KEG" in v2) else ""
            after_crash[v1] += 1
            after_rerun[v2] += 1
            rows.append(f"{k}\t{ops[k-1]}\t{v1}\t{d1}\trerun rc={r2.returncode} {v2}\t{d2}")

            # Second crash inside the P0 remove_all of an unfinished keg.
            if op == "upgrade" and any("keg 2.0 dir+marker" in l for l in l1):
                log2 = work / "count-rerun.log"
                restore(bases[op], root)
                run(driver, dylib, root, op, {"CRASH_AT": str(k)})
                snapshot = work / "after-first-crash"
                if snapshot.exists():
                    shutil.rmtree(snapshot)
                shutil.copytree(root, snapshot, symlinks=True)
                _, ops2 = numbered_ops(driver, dylib, root, op, log2)
                deletes = [i + 1 for i, o in enumerate(ops2)
                           if o.split()[1] in ("unlink", "unlinkat", "rmdir")
                           and "/Cellar/hello/2.0" in o]
                for k2 in deletes:
                    restore(snapshot, root)
                    rr = run(driver, dylib, root, op, {"CRASH_AT": str(k2)})
                    if rr.returncode != 137:
                        continue
                    va, la = state(driver, root)
                    rr2 = run(driver, None, root, op, inject=False)
                    vb, lb = state(driver, root)
                    db = diff(lb, reference["v2"][1]) if vb != "v2" else ""
                    rows.append(f"{k}+{k2}\t{ops2[k2-1]}\t{va}\t{diff(la, reference['v1'][1])}"
                                f"\trerun rc={rr2.returncode} {vb}\t{db}")
                    after_rerun["double:" + vb] += 1

        (out / f"sweep-{op}.tsv").write_text(
            "k\tmutation\tafter crash\tdifference\tafter rerun\tdifference\n" + "\n".join(rows) + "\n")
        summary.append(f"{op}: {len(ops)} mutations; uninterrupted run ends {clean_verdict}")
        summary.append(f"  after crash: {dict(after_crash)}")
        summary.append(f"  after rerun: {dict(after_rerun)}")
    # Cask upgrade: crash at every mutation, then the same install again.
    cask_base = work / "base-cask"
    if cask_base.exists():
        shutil.rmtree(cask_base)
    if root.exists():
        shutil.rmtree(root)
    r = run(driver, None, root, "cask-setup", inject=False)
    if r.returncode != 0:
        summary.append("cask-setup failed: " + (r.stdout + r.stderr).strip().replace("\n", " | "))
    else:
        shutil.copytree(root, cask_base, symlinks=True)
        restore(cask_base, root)
        log = work / "count-cask.log"
        r, ops = numbered_ops(driver, dylib, root, "cask-upgrade", log)
        clean_verdict, _ = state(driver, root, "cask-state", "CASK ")
        rows = []
        after_crash = Counter()
        after_rerun = Counter()
        for k in range(1, len(ops) + 1):
            restore(cask_base, root)
            r = run(driver, dylib, root, "cask-upgrade", {"CRASH_AT": str(k)})
            if r.returncode != 137:
                rows.append(f"{k}\t{ops[k-1]}\tNO-CRASH rc={r.returncode}\t\t")
                continue
            v1, l1 = state(driver, root, "cask-state", "CASK ")
            r2 = run(driver, None, root, "cask-upgrade", inject=False)
            v2, l2 = state(driver, root, "cask-state", "CASK ")
            after_crash[v1] += 1
            after_rerun[v2] += 1
            rows.append(f"{k}\t{ops[k-1]}\t{v1}\t{'; '.join(l1)}\trerun rc={r2.returncode} {v2}"
                        f"\t{'; '.join(l2) if v2 != 'v2' else ''}")
        (out / "sweep-cask-upgrade.tsv").write_text(
            "k\tmutation\tafter crash\tstate\tafter rerun\tstate\n" + "\n".join(rows) + "\n")
        summary.append(f"cask-upgrade: {len(ops)} mutations; uninterrupted run ends {clean_verdict}")
        summary.append(f"  after crash: {dict(after_crash)}")
        summary.append(f"  after rerun: {dict(after_rerun)}")

    (out / "sweep-summary.txt").write_text("\n".join(summary) + "\n")
    print("\n".join(summary))


if __name__ == "__main__":
    main()
