# den install transactions: crash consistency and concurrency (2026-11-22)

Status: in progress. Sections are filled and committed one at a time; a
section that still says "pending" has not been written yet.

Base: branch `filler/analysis-2026-11-22`, cut from `filler/fix-hunt-findings`
at `dc19a44` (the reviewed hunt fixes, not yet on `master`).

Question: after a crash or a kill at any instant during install, upgrade,
uninstall, cask install and rollback, or self-update, is the installation
always either the old state or the new state, never a mixture, and can two
concurrent den commands corrupt it? And the designs for 🎯T94 (supervisor
identity for service stop), 🎯T103 (concurrent pours of one keg) and 🎯T104
(power-loss durability for settings, manifests and the trust ledger).

## 1. What the system is (from the code)

Pending.

## 2. The on-disk state machine

Pending.

## 3. Invariants

Pending.

## 4. The TLA+ model and what TLC found

Pending.

## 5. Confirmed defects

Pending.

## 6. Designs for 🎯T94, 🎯T103, 🎯T104

Pending.

## 7. Design findings that are not defects

Pending.

## 8. Unconfirmed suspicions

Pending.

## 9. Coverage

Pending.
