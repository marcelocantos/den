#!/usr/bin/env python3
"""Print a TLC counterexample from results/<name>.log as one line per step:
the action, the process whose pc moved, and the variables that changed.

Usage: trace.py <name> [<name> ...]
"""

import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def parse(log):
    states = re.split(r"\nState (\d+): ", log)
    out = []
    for i in range(1, len(states), 2):
        body = states[i + 1]
        header = body.split("\n", 1)[0]
        action = header.strip("<>").split(" ")[0]
        values = {}
        for m in re.finditer(r"/\\ (\w+) = (.*?)(?=\n/\\ |\n\n|\Z)", body, re.S):
            values[m.group(1)] = " ".join(m.group(2).split())
        out.append((int(states[i]), action, values))
    return out


def main():
    for name in sys.argv[1:]:
        log = (HERE / "results" / f"{name}.log").read_text()
        m = re.search(r"Error: (Invariant \w+ is violated\.)", log)
        print(f"== {name}: {m.group(1) if m else 'no invariant violation'}")
        prev = {}
        for n, action, values in parse(log):
            changed = {k: v for k, v in values.items() if prev.get(k) != v and k != "lv"}
            if n == 1:
                changed = {k: v for k, v in values.items() if k != "lv"}
            print(f"{n:3} {action:10} " + "; ".join(f"{k}={v}" for k, v in changed.items()))
            prev = values
        print()


if __name__ == "__main__":
    main()
