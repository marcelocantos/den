#!/usr/bin/env python3
"""Build the crash harness against an existing den build and run it.

Usage: run_harness.py <den build dir> <work dir> [sweep|races|both]

Compiles txn_driver.cpp with the exact compile and link commands ninja uses
for den's own main.cpp (so it links the same den_lib), builds crashinj.dylib,
then runs sweep.py and/or races.py with <work dir> as scratch. Results go to
../results-harness/ next to this directory.
"""

import shlex
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
RESULTS = HERE.parent / "results-harness"


def ninja_command(build, target):
    out = subprocess.check_output(["ninja", "-C", str(build), "-t", "commands", target], text=True)
    return out.strip().splitlines()[-1]


def main():
    build = Path(sys.argv[1]).resolve()
    work = Path(sys.argv[2]).resolve()
    what = sys.argv[3] if len(sys.argv) > 3 else "both"
    work.mkdir(parents=True, exist_ok=True)
    RESULTS.mkdir(exist_ok=True)
    obj = work / "txn_driver.o"
    exe = work / "txn_driver"
    dylib = work / "crashinj.dylib"

    compile_cmd = shlex.split(ninja_command(build, "CMakeFiles/den.dir/src/main.cpp.o"))
    src_i = next(i for i, a in enumerate(compile_cmd) if a.endswith("src/main.cpp"))
    compile_cmd[src_i] = str(HERE / "txn_driver.cpp")
    o_i = compile_cmd.index("-o")
    compile_cmd[o_i + 1] = str(obj)
    # Drop dependency-file flags that name den's own object.
    for flag in ("-MD", "-MT", "-MF"):
        while flag in compile_cmd:
            i = compile_cmd.index(flag)
            del compile_cmd[i:i + (1 if flag == "-MD" else 2)]
    subprocess.run(compile_cmd, cwd=build, check=True)

    link = ninja_command(build, "den")
    # CMake writes ": && <link command> && :".
    segment = next(seg for seg in link.split("&&") if " -o " in seg)
    link_cmd = shlex.split(segment)
    link_cmd = [str(obj) if a.endswith("src/main.cpp.o") else a for a in link_cmd]
    o_i = link_cmd.index("-o")
    link_cmd[o_i + 1] = str(exe)
    subprocess.run(link_cmd, cwd=build, check=True)

    subprocess.run(["clang", "-dynamiclib", "-O1", "-Wall", "-o", str(dylib),
                    str(HERE / "crashinj.c")], check=True)

    rc = 0
    if what in ("sweep", "both"):
        rc |= subprocess.run([sys.executable, "-I", str(HERE / "sweep.py"), str(exe), str(dylib),
                              str(work / "sweep"), str(RESULTS)]).returncode
    if what in ("races", "both"):
        rc |= subprocess.run([sys.executable, "-I", str(HERE / "races.py"), str(exe), str(dylib),
                              str(work / "races"), str(RESULTS)]).returncode
    return rc


if __name__ == "__main__":
    sys.exit(main())
