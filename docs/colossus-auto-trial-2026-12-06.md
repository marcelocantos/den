# Colossus automatic-upgrade trial — 2026-12-06

Enabled at 12:03:33 AEDT on Colossus. The maintenance LaunchAgent
`dev.den.daemon` runs the verified local binary from commit `cf1a04c`.
The initial PID was 83898. This is local deployment, not a published release.

The following tools now execute from ~/.den/prefix/bin in both fresh and
inherited ROOT shells:

- uv 0.13.13
- GitHub CLI 2.106.1
- Ruff 0.17.6

These installed Homebrew tools were selected for recent frequent upstream
releases and bottles with no current runtime dependencies. Homebrew's copies
remain available for fallback; its inventory and service states were unchanged.
The original Den packages are pinned: jq 1.8.2, oniguruma 6.9.10, pcre2 10.49,
readline 8.3.6, ripgrep 16.0.0 and sqlite 3.54.1.

## Metadata and upgrade settings

The daemon fetches the Homebrew formula and cask catalogues before evaluating
upgrades on every maintenance cycle. This refresh is independent of the
automatic-download and automatic-upgrade switches. It now runs hourly on
Colossus; the previous stopped daemon did not refresh anything automatically.
`den install` reads the cached catalogue, while `den update` refreshes it.
The installed-package manifest changes only when an installation or upgrade
succeeds. This configuration does not automatically update the Den binary.

Effective settings:

- `daemon.auto_download`: true
- `daemon.auto_upgrade`: true
- `daemon.interval_secs`: numeric 3600
- `daemon.upgrade_window`: 03:00–05:00, local Melbourne time
- `trust.unattended`: warn; notifications on; unattended source builds off

The actual supervised cycle at 12:03:27 AEDT fetched both upstream catalogues,
completed without errors, and found no pending upgrades. The cached versions
of the three candidates match their executing versions.

**A daily-driver automatic version change is still pending a future upstream
release.** The isolated live journey below observed a real automatic upgrade;
the initial supervised daily-driver cycle had nothing to upgrade.

## Activated verification

- CV42 passed all 22 CTest checks and the base-OS-only linkage gate. Its main
  suite passed 1,224 cases and 170,236 assertions, with 17 reported skips.
  This is macOS evidence, not Linux or complete product coverage.
- Formatting passed with pinned clang-format 23.1.4.
- CV43 passed the new live journey with no skips. It installed genuine frozen
  Homebrew uv 0.11.2 and gh 2.89.0 bottles, pinned gh, held an actual uv keg file
  open, and ran the real daemon. The daemon refreshed upstream metadata and
  deferred uv. After the descriptor closed, a second cycle upgraded uv to
  0.13.13. Executable output, receipts, manifest and daemon activity agreed;
  gh and the retained old uv executable remained unchanged.
- CV45 passed deployment, both shell cases, package behavior checks, exact
  pins/receipts, the real supervised refresh, final hourly configuration,
  Doctor, and Homebrew inventory/service preservation. Independent review
  confirmed the deployed state and shell selection.

The in-use fix in `b955705` and `cf1a04c` captures lsof diagnostics and checks
setup, read completion, reaping and exit status. Only a complete empty normal
no-match result establishes an idle keg. Positive open-file evidence remains
sufficient to defer. Tests exercise actual lsof with automatic child reaping
to force ECHILD. Read-error and signal failures are covered at the internal
classification boundary; actual kernel read failures were not injected.

The installed binary's SHA-256 is
`d4a7d234fbfe4478a5d0dae6e843df9c2d19c50810064e8bd6fbbab9d1df25ca`.

## Shell correction and failed attempt

CV44 restored the previous installation after its fresh-shell check failed.
The helper had inherited `DEN_ENV=/`, which caused `den init` to skip startup
activation. A separate real shell-order issue also put ~/.py/bin/uv 0.6.14
ahead of Den, because the global Python venv activates after tools.zsh.
The rollback's binary, configuration, pins, active environment and manifest
hashes were independently verified; the daemon was absent.

CV45 adds a marked ROOT-only activation block at the end of ~/.zshrc, after
the other PATH changes. The original integration remains in ~/.zsh/tools.zsh.
Both an unset DEN_ENV and inherited DEN_ENV=ROOT now select all six Den tools
and their expected versions. Python, Python 3, VIRTUAL_ENV and sys.prefix
still refer to the existing ~/.py environment. Named environments are left
untouched. Open a new terminal to pick up the change.

## Operating the trial

Read-only observation:

```sh
~/.den/bin/den daemon status
~/.den/bin/den log
~/.den/bin/den pin --list
```

Before **any manual Den mutation**, including package changes, cleanup, pins
or environment switching:

1. Run `~/.den/bin/den daemon uninstall`.
2. Confirm `launchctl print gui/$(id -u)/dev.den.daemon` reports no service
   and `~/.den/bin/den daemon status` says it is not running. Do not mutate
   while either still reports a live daemon.
3. Perform the work and review the active environment, package set and pins.
   This trial assumes ROOT and only the three selected tools unpinned.
4. Run `~/.den/bin/den daemon install` and confirm it is running again.

`den daemon stop` alone does not pause the supervised service: launchd's
KeepAlive restarts it. Never run `daemon run --once` beside the service.

The window gates entry into an upgrade pass; an upgrade may finish after
05:00. Metadata refresh and downloads occur outside the window. Pins are not
a permanent allowlist: new installations, active environments and future
dependency changes can expand the affected set. Review those changes with
the service unloaded. Concurrent mutation safety remains open under 🎯T103.
Den-managed package services remain excluded under 🎯T94; the maintenance
daemon is a separate service. Eight installed packages have no independent
replica entry, so warn mode does not imply independent checksum coverage.

Follow-ups recorded during this work are 🎯T125 (numeric settings written
with their declared type), 🎯T126 (competing daemon invocation preserves the
PID file), and 🎯T127 (general inherited shell/environment restoration).
The hourly interval was written atomically as a JSON integer to avoid 🎯T125.

## Durable evidence and rollback

Successful receipt directory:
~/.local/state/den/automatic-upgrade-trials/20261206T010239982906Z/.
It contains receipt.json, regression.json, the exact deployment helper,
journey results and logs, before/after state, shell backups, and the full
previous-den/ rollback copy. CV42, CV43 and CV45 logs and the full CTest log
are archived there. The failed CV44 receipt is retained at
~/.local/state/den/automatic-upgrade-trials/20261206T005847631829Z/.

To roll back, first unload the service and confirm both its process and
kernel PID-file lock are gone. Finish other Den mutations. Preserve the
current ~/.den by renaming it into the receipt directory, then restore a
copy of previous-den/ to ~/.den. Restore before/shell/.zshrc only if the live
file still matches the receipt's deployed hash; otherwise remove just the
marked trial block while preserving subsequent owner changes. Open a new
terminal and verify the original six packages and disabled daemon settings.
Do not restore a home or shell file over a live writer or concurrent edits.

The source and evidence are committed on local branch
`colossus-auto-trial-20261206`. The original checkout's divergent master and
pre-existing Makefile edits were preserved. Nothing was pushed or released.

To repeat the isolated journey on another local build:

```sh
make verify-auto-upgrade BINARY=build/den \
  AUTO_UPGRADE_ROOT="$(scratch-root)/den-aN" SEED_INDEX=/path/to/frozen/index.json
```

Use a fresh short root and an unmodified genuine older Homebrew index. The
journey fails on unavailable upstream services or bottles; it never skips.
