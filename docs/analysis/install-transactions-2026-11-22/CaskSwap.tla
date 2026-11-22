------------------------------ MODULE CaskSwap ------------------------------
(***************************************************************************)
(* The swap and commit phases of install_cask for an upgrade of one .app  *)
(* (src/cask/cask.cpp:1096-1251), with a crash at any step and the same   *)
(* command run again.                                                      *)
(*                                                                         *)
(* dest is <appdir>/<App>.app; staging and backup are the private          *)
(* .den-staging-XXXXXX and .den-rollback-XXXXXX directories of the run    *)
(* that made them.  A run that dies leaves its directories behind under    *)
(* random names; "orphans" counts app copies nobody will find again.       *)
(*                                                                         *)
(* Design = "current": rename(dest, backup); rename(staged, dest).         *)
(* Design = "fixed": a journal in caskroom/<token>/<version>/ names the    *)
(* staging directory before the swap; the swap is one                      *)
(* renamex_np(staged, dest, RENAME_SWAP); the next run (or uninstall)      *)
(* reads the journal and removes what it names.                           *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Design, MaxCrashes, MaxRestarts

Fixed == Design = "fixed"

VARIABLES dest, staging, backup, orphans, journal, receiptNew, settingsVer, oldDir,
          pc, crashes, restarts

vars == <<dest, staging, backup, orphans, journal, receiptNew, settingsVer, oldDir, pc,
          crashes, restarts>>

Init ==
    /\ dest = "old" /\ staging = "none" /\ backup = "none" /\ orphans = 0
    /\ journal = FALSE
    /\ receiptNew = FALSE /\ settingsVer = "old" /\ oldDir = TRUE
    /\ pc = "start" /\ crashes = 0 /\ restarts = 0

Leak(n) == orphans' = orphans + n

\* installed_cask_version (:642-667): settings first, if that version has
\* a receipt; else any version with a receipt.
Installed == IF settingsVer = "new" /\ receiptNew THEN "new"
             ELSE IF oldDir THEN "old" ELSE IF receiptNew THEN "new" ELSE "none"

Start ==
    /\ pc = "start"
    /\ pc' = IF Fixed THEN "recover" ELSE IF Installed = "new" THEN "done" ELSE "stage"
    /\ UNCHANGED <<dest, staging, backup, orphans, journal, receiptNew, settingsVer, oldDir,
                   crashes, restarts>>

\* Fixed: the journal names an earlier run's staging directory; remove it.
\* This runs before the "already installed" return (cask.cpp:736-743), so a
\* run that died after recording the new version is still cleaned up.
\* The journal is written (and synced) right after mkdtemp, before the copy.
Recover ==
    /\ pc = "recover"
    /\ IF journal /\ staging # "none" THEN staging' = "none" ELSE UNCHANGED staging
    /\ journal' = FALSE
    /\ pc' = IF Installed = "new" THEN "done" ELSE "journal"
    /\ UNCHANGED <<dest, backup, orphans, receiptNew, settingsVer, oldDir, crashes, restarts>>

\* C1 + C4: version dir reset, new app copied into a fresh staging dir.
\* Current: an earlier run's staging and backup copies are now unreachable.
Stage ==
    /\ pc = "stage"
    /\ receiptNew' = FALSE
    /\ Leak((IF staging # "none" THEN 1 ELSE 0) + (IF backup # "none" THEN 1 ELSE 0))
    /\ staging' = "new"
    /\ backup' = "none"
    /\ pc' = IF Fixed THEN "swap" ELSE "save"
    /\ UNCHANGED <<dest, journal, settingsVer, oldDir, crashes, restarts>>

Journal ==
    /\ pc = "journal" /\ journal' = TRUE /\ pc' = "stage"
    /\ UNCHANGED <<dest, staging, backup, orphans, receiptNew, settingsVer, oldDir, crashes, restarts>>

\* C7 current, first rename: the old app goes into the rollback dir.  The
\* legacy .den-backup-<token>-<version> lookup (:1123-1131) never matches a
\* directory this code wrote.
Save ==
    /\ pc = "save"
    /\ IF dest # "none" THEN backup' = dest /\ dest' = "none" ELSE UNCHANGED <<backup, dest>>
    /\ pc' = "place"
    /\ UNCHANGED <<staging, orphans, journal, receiptNew, settingsVer, oldDir, crashes, restarts>>

\* C7 current, second rename: staged app to dest.
Place ==
    /\ pc = "place"
    /\ dest' = staging /\ staging' = "none"
    /\ pc' = "receipt"
    /\ UNCHANGED <<backup, orphans, journal, receiptNew, settingsVer, oldDir, crashes, restarts>>

\* C7 fixed: one atomic exchange (RENAME_SWAP), or RENAME_EXCL when dest is absent.
Swap ==
    /\ pc = "swap"
    /\ dest' = staging
    /\ staging' = dest
    /\ pc' = "receipt"
    /\ UNCHANGED <<backup, orphans, journal, receiptNew, settingsVer, oldDir, crashes, restarts>>

Receipt ==
    /\ pc = "receipt" /\ receiptNew' = TRUE /\ pc' = "settings"
    /\ UNCHANGED <<dest, staging, backup, orphans, journal, settingsVer, oldDir, crashes, restarts>>

Settings ==
    /\ pc = "settings" /\ settingsVer' = "new" /\ pc' = "commit"
    /\ UNCHANGED <<dest, staging, backup, orphans, journal, receiptNew, oldDir, crashes, restarts>>

\* C11: remove this run's backup / staging, then the old version dir.
Commit ==
    /\ pc = "commit"
    /\ backup' = "none" /\ staging' = "none" /\ journal' = FALSE /\ oldDir' = FALSE
    /\ pc' = "done"
    /\ UNCHANGED <<dest, orphans, receiptNew, settingsVer, crashes, restarts>>

Crash ==
    /\ pc \notin {"done", "crashed"} /\ crashes < MaxCrashes
    /\ pc' = "crashed" /\ crashes' = crashes + 1
    /\ UNCHANGED <<dest, staging, backup, orphans, journal, receiptNew, settingsVer, oldDir, restarts>>

Restart ==
    /\ pc = "crashed" /\ restarts < MaxRestarts
    /\ pc' = "start" /\ restarts' = restarts + 1
    /\ UNCHANGED <<dest, staging, backup, orphans, journal, receiptNew, settingsVer, oldDir, crashes>>

AtRest == pc \in {"done", "crashed"}

Next == \/ Start \/ Recover \/ Stage \/ Journal \/ Save \/ Place \/ Swap \/ Receipt
        \/ Settings \/ Commit \/ Crash \/ Restart
        \/ AtRest /\ UNCHANGED vars

Spec == Init /\ [][Next]_vars

\* The app is always there, old or new, whenever den is not running.
AppPresent == AtRest => dest # "none"
\* After the rerun finishes: the new app, recorded, and no stray copies.
Recovers == pc = "done" => dest = "new" /\ settingsVer = "new" /\ receiptNew
                           /\ orphans = 0 /\ staging = "none" /\ backup = "none"

=============================================================================
