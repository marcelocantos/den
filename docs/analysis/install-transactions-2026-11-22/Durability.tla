----------------------------- MODULE Durability -----------------------------
(***************************************************************************)
(* Power loss during den's two commit patterns, with a file system that    *)
(* writes back dirty data and directory changes on its own schedule.       *)
(*                                                                         *)
(* 1. A state file X (config.json, a manifest, the trust ledger, a cask    *)
(*    receipt, active_env, a link ledger, and the den binary itself) is    *)
(*    replaced by writing tmp and renaming it over X.                      *)
(* 2. A keg is committed by removing .den-pour-incomplete after its files  *)
(*    (extracted, then relocated by tmp + rename) are written.             *)
(*                                                                         *)
(* RenameBeforeData = TRUE lets a rename (or the marker's unlink) reach    *)
(* the disk before the data of the files written just before it, which    *)
(* POSIX allows and which neither APFS nor ext4 rules out for a new file   *)
(* (ext4's auto_da_alloc covers only replace-by-rename); the report says   *)
(* what needs platform verification.  Sync means the call that makes data *)
(* durable on the platform: fcntl(F_FULLFSYNC) on macOS (fsync there does  *)
(* not flush the drive's cache), fsync on Linux.                          *)
(*                                                                         *)
(* Design = "current": no sync on these writes (dc19a44; only the daemon   *)
(* state, not modelled here, fsyncs its temporary file).                  *)
(* Design = "fixed": section 6.3: sync tmp, rename, sync the directory;    *)
(* for a keg, sync every file written, then the directories, then remove   *)
(* the marker and sync its directory.                                      *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Design, RenameBeforeData

Fixed == Design = "fixed"
KegFiles == {"k1", "k2"}

VARIABLES
    \* state-file update
    upc, volBind, durBind, volNew, durNew,
    \* keg commit
    kpc, volKeg, durKeg, volMarker, durMarker,
    \* power
    lost, reported

vars == <<upc, volBind, durBind, volNew, durNew, kpc, volKeg, durKeg, volMarker, durMarker,
          lost, reported>>

Init ==
    /\ upc = "write"
    /\ volBind = "old" /\ durBind = "old"          \* which inode the name X points at
    /\ volNew = "none" /\ durNew = "none"          \* the new inode's data: none, part, full
    /\ kpc = "files"
    /\ volKeg = [f \in KegFiles |-> "none"]
    /\ durKeg = [f \in KegFiles |-> "none"]
    /\ volMarker = TRUE /\ durMarker = TRUE        \* the keg is already renamed in, marked
    /\ lost = FALSE
    /\ reported = {}                               \* calls that returned success

Live == ~lost

----------------------------------------------------------------------------
(* State-file update: write tmp, [sync tmp], rename, [sync dir], return.   *)

UWrite == Live /\ upc = "write" /\ volNew' = "full" /\ upc' = (IF Fixed THEN "synctmp" ELSE "rename")
          /\ UNCHANGED <<volBind, durBind, durNew, kpc, volKeg, durKeg, volMarker, durMarker, lost, reported>>
USyncTmp == Live /\ upc = "synctmp" /\ durNew' = "full" /\ upc' = "rename"
          /\ UNCHANGED <<volBind, durBind, volNew, kpc, volKeg, durKeg, volMarker, durMarker, lost, reported>>
URename == Live /\ upc = "rename" /\ volBind' = "new" /\ upc' = (IF Fixed THEN "syncdir" ELSE "ret")
          /\ UNCHANGED <<durBind, volNew, durNew, kpc, volKeg, durKeg, volMarker, durMarker, lost, reported>>
USyncDir == Live /\ upc = "syncdir" /\ durBind' = "new" /\ upc' = "ret"
          /\ UNCHANGED <<volBind, volNew, durNew, kpc, volKeg, durKeg, volMarker, durMarker, lost, reported>>
URet == Live /\ upc = "ret" /\ reported' = reported \cup {"update"} /\ upc' = "end"
          /\ UNCHANGED <<volBind, durBind, volNew, durNew, kpc, volKeg, durKeg, volMarker, durMarker, lost>>

(* Write-back: dirty data reaches the disk in pieces; a directory change  *)
(* reaches it whole, but possibly before the data it names.               *)
FlushNewData == Live /\ volNew = "full" /\ durNew # "full"
          /\ durNew' \in {"part", "full"} \ {durNew}
          /\ UNCHANGED <<upc, volBind, durBind, volNew, kpc, volKeg, durKeg, volMarker, durMarker, lost, reported>>
FlushRename == Live /\ volBind = "new" /\ durBind = "old"
          /\ (RenameBeforeData \/ durNew = "full")
          /\ durBind' = "new"
          /\ UNCHANGED <<upc, volBind, volNew, durNew, kpc, volKeg, durKeg, volMarker, durMarker, lost, reported>>

----------------------------------------------------------------------------
(* Keg commit: files written, [sync files, sync dirs], unlink marker,      *)
(* [sync dir], receipt-and-return.                                         *)

KFiles == Live /\ kpc = "files" /\ volKeg' = [f \in KegFiles |-> "full"]
          /\ kpc' = (IF Fixed THEN "sync" ELSE "unmark")
          /\ UNCHANGED <<upc, volBind, durBind, volNew, durNew, durKeg, volMarker, durMarker, lost, reported>>
KSync == Live /\ kpc = "sync" /\ durKeg' = [f \in KegFiles |-> "full"] /\ kpc' = "unmark"
          /\ UNCHANGED <<upc, volBind, durBind, volNew, durNew, volKeg, volMarker, durMarker, lost, reported>>
KUnmark == Live /\ kpc = "unmark" /\ volMarker' = FALSE /\ kpc' = (IF Fixed THEN "syncdir" ELSE "ret")
          /\ UNCHANGED <<upc, volBind, durBind, volNew, durNew, volKeg, durKeg, durMarker, lost, reported>>
KSyncDir == Live /\ kpc = "syncdir" /\ durMarker' = FALSE /\ kpc' = "ret"
          /\ UNCHANGED <<upc, volBind, durBind, volNew, durNew, volKeg, durKeg, volMarker, lost, reported>>
KRet == Live /\ kpc = "ret" /\ reported' = reported \cup {"keg"} /\ kpc' = "end"
          /\ UNCHANGED <<upc, volBind, durBind, volNew, durNew, volKeg, durKeg, volMarker, durMarker, lost>>

FlushKegData == Live /\ \E f \in KegFiles :
          /\ volKeg[f] = "full" /\ durKeg[f] # "full"
          /\ durKeg' = [durKeg EXCEPT ![f] = IF @ = "none" THEN "part" ELSE "full"]
          /\ UNCHANGED <<upc, volBind, durBind, volNew, durNew, kpc, volKeg, volMarker, durMarker, lost, reported>>
FlushUnmark == Live /\ ~volMarker /\ durMarker
          /\ (RenameBeforeData \/ \A f \in KegFiles : durKeg[f] = "full")
          /\ durMarker' = FALSE
          /\ UNCHANGED <<upc, volBind, durBind, volNew, durNew, kpc, volKeg, durKeg, volMarker, lost, reported>>

----------------------------------------------------------------------------

PowerLoss == Live /\ lost' = TRUE
          /\ UNCHANGED <<upc, volBind, durBind, volNew, durNew, kpc, volKeg, durKeg, volMarker, durMarker, reported>>

Next == \/ UWrite \/ USyncTmp \/ URename \/ USyncDir \/ URet \/ FlushNewData \/ FlushRename
        \/ KFiles \/ KSync \/ KUnmark \/ KSyncDir \/ KRet \/ FlushKegData \/ FlushUnmark
        \/ PowerLoss
        \/ (lost \/ (upc = "end" /\ kpc = "end")) /\ UNCHANGED vars

Spec == Init /\ [][Next]_vars

(* After power loss the disk holds the durable state.                     *)

\* X names the old file, or the new one complete; never a torn or empty one.
Readable == lost => (durBind = "old" \/ durNew = "full")
\* An update that returned success is still there.
DurableWhenReported == lost /\ "update" \in reported => durBind = "new" /\ durNew = "full"
\* A keg without the marker has every file complete.
KegWhole == lost /\ ~durMarker => \A f \in KegFiles : durKeg[f] = "full"
\* A keg reported installed is still installed.
KegDurableWhenReported == lost /\ "keg" \in reported => ~durMarker

=============================================================================
