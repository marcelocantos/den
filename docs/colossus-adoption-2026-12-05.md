# Colossus manual adoption — 2026-12-05

The later [automatic-upgrade trial](colossus-auto-trial-2026-12-06.md) expands
this adoption and enables a bounded maintenance daemon. The settings and
exclusions below describe the original manual-only deployment.

The scoped manual-use soak started on **2026-12-05 at 22:17:54 AEDT**
(11:17:54 UTC). Den 0.18.0 is a local build, not a published release.

## Installed state

- Source commit: `9aa2d5cb8c78edae7729dc60ae67eccf36332baa`.
- Binary SHA-256: `2811ebbb0b9d205f1b98864334971ca742cd523cffc2f877cf82c22c27b0edd7`.
- Executable: ~/.den/bin/den; private prefix: ~/.den/prefix.
- Explicit packages: SQLite 3.54.1, jq 1.8.2 and ripgrep 16.0.0.
- Dependencies: readline 8.3.6, oniguruma 6.9.10 and pcre2 10.49.
- A fresh login shell resolves sqlite3, jq and rg into the private prefix.
  Existing terminals should be reopened to acquire that environment.
- The Den daemon is stopped. Automatic downloads and upgrades are off.
  Shell configuration files were preserved byte-for-byte.

Use serial, explicitly requested package mutations during this soak.
Homebrew's package inventory and service name/status pairs matched their
immediate pre-adoption snapshots exactly. Den services were not adopted.

## Source integration and fixes

The local branch `colossus-adoption-20261205` integrates upstream commit
`65f42df9c863d6aa1520803bc8db80f08efe9a59` and all 31 hardening commits through
`dc19a44` from `filler/fix-hunt-findings`. The original master checkout and its
pre-existing Makefile changes were preserved. Nothing was pushed or released.

The live journey exposed three additional defects, fixed in this build:

- 🎯T121: source-built tap URL formulae retain verified source provenance
  through a real upgrade; unattended trust restrictions remain in force.
- 🎯T122: tap-qualified rollback finds the installed keg even without its
  old index entry; an unavailable version exits nonzero without switching.
- 🎯T123: Doctor accepts read-only public PEM assets while retaining private
  permissions for private, unknown, malformed, mixed or unreadable material.
  This classification does not establish cryptographic validity.

## Verification

- Pueue 3391 succeeded: build, base-OS-only dynamic linkage, focused regressions,
  pinned formatting, the complete live adoption journey, and **22/22 CTest
  checks**. The installed binary's checksum matches this run.
- The live journey passed without skips: bottle install and execution,
  dependency-removal refusal, Portable Ruby source build, actual source
  upgrade, version rollback and forward switching, rejected-checksum upgrade
  with the installed version preserved, Doctor, and uninstall cleanup.
- Pueue 3394 succeeded for the exact isolated SQLite/jq/ripgrep basket.
- Pueue 3413 succeeded for the live Colossus adoption, including execution
  of all three programs, fresh-shell selection and Homebrew preservation.
  The non-TTY login-shell probe emitted job-control and gitstatus startup
  diagnostics; all three path-resolution assertions passed. An interactive
  terminal UI was not tested, and no shell files were changed to hide this.
- Independent review found no blocker for this scope. The backed-up binary,
  configuration and manifest, and the unchanged shell files, match their
  pre-adoption hashes. A subsequent daemon-status read confirmed it is stopped.

Doctor reports zero errors and one warning: five kegs have a primary-source
hash but no independent replica entry. The warning names oniguruma, pcre2,
readline, ripgrep and sqlite. No replica-coverage claim is made for those kegs.

Two earlier adoption attempts restored the old installation. Task 3402
detected an independently installed Loadmon version against a baseline taken
before the long tests; subsequent attempts take the full baseline immediately
before adoption. Task 3405 timed out on its final service query during severe
host load. Restoration hashes were verified after both attempts. Task 3413
used `/usr/sbin/taskpolicy -a` when starting the durable Pueue job; its product
checks and rollback guards were unchanged. No other workload was stopped.

## Evidence and rollback

The private durable record is
~/.local/state/den/adoptions/20261205T111732Z/.
It contains receipt.json, verification.json, the checked operational script,
adoption-3413.log, the command logs, journey/result.json and journey/logs/.
The before/ directory contains the full regression log and CTest log, binary
seal, independent review, exact basket evidence, generated journey fixtures,
integration commit list, build configuration and earlier failure evidence.
Original scratch paths remain in captured logs; their contents were archived
here before scratch cleanup.

The entire former Den home is preserved as previous-den/ in that record.
It contains the prior 0.13.0 installation, including its pre-existing stale
manifest links; rollback restores that prior state.

To roll back:

1. Finish all Den package mutations and confirm its daemon remains stopped.
2. Confirm previous-den/ exists in this record and adopted-den/ does not.
3. Rename ~/.den to adopted-den/ inside this record, preserving the adopted
   state rather than deleting it.
4. Rename previous-den/ from this record to ~/.den.
5. Open a fresh terminal. Homebrew and the shell files need no restoration.

Do not reuse one of the failed-attempt receipts as the rollback source: their
previous-den directories were already restored during those attempts.

## Remaining scope

This achieves 🎯T120's scoped local adoption, not 🎯T75's published release
candidate, cross-platform validation or seven-day sole-manager milestone.
The seven-day milestone has not elapsed. Casks and full Homebrew replacement
are outside this adoption. Automatic upgrades remain excluded while 🎯T93 is
open; Den supervisor adoption remains excluded while 🎯T94 is open; concurrent
mutations remain excluded while 🎯T103 is open. This integration was not tested
on Linux. Keep those exclusions until their own evidence is green.

To repeat the isolated journey on a future build, run
`make verify-adoption BINARY=build/den ADOPTION_ROOT="$(scratch-root)/den-jN"`
with a fresh, short root name. The journey refuses occupied roots and requires
live network access and a compiler. A long scratch path can exceed Portable
Ruby's relocation limit; the initial failed attempt exercised that refusal.
