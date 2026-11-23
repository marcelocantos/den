#!/usr/bin/env python3
"""Run every TLC check of the install-transactions analysis.

Usage: run_tlc.py [model-name ...]   (default: all)

Writes one log per check to results/<name>.log and a summary to
results/summary.txt. Each check is one property against one scenario and
design, so a violation of one does not hide the others. TLC runs with two
workers, as the analysis brief allows.
"""

import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
RESULTS = HERE / "results"

# (spec, check name, constants, invariants, expected outcome)
CHECKS = []


def txn(name, scenario, design, crashes, restarts, invariants, expect):
    consts = {
        "Scenario": f'"{scenario}"',
        "Design": f'"{design}"',
        "MaxCrashes": str(crashes),
        "MaxRestarts": str(restarts),
    }
    CHECKS.append(("InstallTxn", name, consts, invariants, expect))


for design in ("current", "fixed"):
    bad = "violated" if design == "current" else "holds"
    txn(f"txn-crash-upgrade-atomic-{design}", "crash_upgrade", design, 1, 0,
        ["Atomic"], "violated")
    txn(f"txn-crash-upgrade-recovers-{design}", "crash_upgrade", design, 2, 2,
        ["TypeOK", "Recovers", "NoOrphanLink"], bad)
    txn(f"txn-crash-upgrade-orphan-{design}", "crash_upgrade", design, 1, 1,
        ["NoOrphanLink"], bad)
    txn(f"txn-upgrade-mat-revert-{design}", "upgrade_mat", design, 0, 0,
        ["LinksMatchManifest"], bad)
    txn(f"txn-crash-upgrade-falsekeg-{design}", "crash_upgrade", design, 2, 2,
        ["NoFalseKeg"], bad)
    txn(f"txn-crash-linkfail-recovers-{design}", "crash_linkfail", design, 1, 1,
        ["TypeOK", "Recovers"], bad)
    txn(f"txn-crash-uninstall-recovers-{design}", "crash_uninstall", design, 2, 2,
        ["TypeOK", "Recovers", "NoOrphanLink"], bad)
    txn(f"txn-crash-upgrade-rerun-{design}", "crash_upgrade", design, 1, 1,
        ["Recovers"], bad)
    txn(f"txn-double-upgrade-{design}", "double_upgrade", design, 0, 0,
        ["TypeOK", "UpgradeHolds", "NoOrphanLink"], bad)
    txn(f"txn-double-upgrade-falsekeg-{design}", "double_upgrade", design, 0, 0,
        ["NoFalseKeg"], bad)
    txn(f"txn-double-upgrade-ptmp-{design}", "double_upgrade_ptmp", design, 0, 0,
        ["TypeOK", "UpgradeHolds"], bad)
    txn(f"txn-double-upgrade-crash-{design}", "double_upgrade", design, 1, 1,
        ["TypeOK", "Recovers", "NoFalseKeg"], bad)
    txn(f"txn-upgrade-cleanup-{design}", "upgrade_cleanup", design, 0, 0,
        ["TypeOK", "UpgradeHolds"], bad)
    txn(f"txn-upgrade-cleanup-falsekeg-{design}", "upgrade_cleanup", design, 0, 0,
        ["NoFalseKeg"], bad)
    txn(f"txn-upgrade-mat-{design}", "upgrade_mat", design, 0, 0,
        ["TypeOK", "UpgradeHolds"], bad)
    txn(f"txn-upgrade-uninstall-{design}", "upgrade_uninstall", design, 0, 0,
        ["TypeOK", "UninstallSticks"], bad)


def simple(spec, name, consts, invariants, expect, properties=()):
    CHECKS.append((spec, name, consts, invariants, expect, list(properties)))


def java():
    explicit = os.environ.get("TLC_JAVA")
    if explicit:
        return explicit
    home = subprocess.check_output(["/usr/libexec/java_home", "-v", "11+"], text=True).strip()
    return str(Path(home) / "bin" / "java")


def extra_checks():
    """Models other than InstallTxn register themselves here."""
    for mod in ("checks_supervisor", "checks_durability", "checks_cask"):
        path = HERE / f"{mod}.py"
        if path.exists():
            scope = {"simple": simple}
            exec(compile(path.read_text(), str(path), "exec"), scope)


def run(check, jar, jvm):
    spec, name, consts, invariants, expect = check[:5]
    properties = check[5] if len(check) > 5 else []
    cfg = RESULTS / f"{name}.cfg"
    lines = ["SPECIFICATION Spec", "CONSTANTS"]
    lines += [f"    {k} = {v}" for k, v in consts.items()]
    lines += [f"INVARIANT {inv}" for inv in invariants]
    lines += [f"PROPERTY {prop}" for prop in properties]
    cfg.write_text("\n".join(lines) + "\n")
    meta = RESULTS / "states" / name
    cmd = [jvm, "-XX:+UseParallelGC", "-Xmx2g", "-cp", jar, "tlc2.TLC",
           "-workers", "2", "-deadlock", "-config", str(cfg), "-metadir", str(meta),
           str(HERE / f"{spec}.tla")]
    if spec != "InstallTxn":
        cmd.remove("-deadlock")
    proc = subprocess.run(cmd, cwd=HERE, capture_output=True, text=True)
    log = proc.stdout + proc.stderr
    (RESULTS / f"{name}.log").write_text(log)
    if "Model checking completed. No error has been found." in log:
        outcome = "holds"
    elif "is violated" in log or "Temporal properties were violated" in log:
        outcome = "violated"
    else:
        outcome = "error"
    states = ""
    for line in log.splitlines():
        if "distinct states found" in line:
            states = line.strip()
    return outcome, expect, states


def main():
    extra_checks()
    RESULTS.mkdir(exist_ok=True)
    jar = os.environ.get("TLA2TOOLS_JAR", str(Path.home() / ".local/lib/tla2tools.jar"))
    jvm = java()
    wanted = set(sys.argv[1:])
    rows = []
    for check in CHECKS:
        name = check[1]
        if wanted and name not in wanted and not any(name.startswith(w) for w in wanted):
            continue
        outcome, expect, states = run(check, jar, jvm)
        mark = "as expected" if outcome == expect else "UNEXPECTED"
        row = f"{name}: {outcome} ({mark}; expected {expect}) {states}"
        print(row, flush=True)
        rows.append(row)
    summary = RESULTS / ("summary.txt" if not wanted else "summary-partial.txt")
    summary.write_text("\n".join(rows) + "\n")
    return 0 if all("as expected" in r for r in rows) else 1


if __name__ == "__main__":
    sys.exit(main())
