----------------------------- MODULE InstallTxn -----------------------------
(***************************************************************************)
(* den: pour, version change, materialise of the root environment,        *)
(* uninstall and cleanup, for one package with versions 1 and 2 and two   *)
(* linked files, with process crashes at every step and two concurrent    *)
(* den processes.  Design = "current" follows the code on dc19a44 step by *)
(* step (labels name the steps of section 2 of the report); "fixed" is    *)
(* the design of section 6.                                               *)
(*                                                                         *)
(* Abstractions (each is a statement about the code, see the report):     *)
(*  - a keg is {ex, marker, receipt, reloc, files}; remove_all deletes    *)
(*    its entries one at a time in any order (readdir order on APFS);     *)
(*  - the shared tmp-extract-<n>-<v> directory is one record per DEN_HOME;*)
(*  - the manifest is one number (0 = not in the env), written atomically *)
(*    under its lock (with_manifest);                                      *)
(*  - <prefix>/bin links, the ledger prefix-links/<n>, the version record  *)
(*    prefix-linked/<n> and opt/<n> are modelled per file;                *)
(*  - downloads, hashing, trust checks and conflicts with foreign files   *)
(*    are not modelled.                                                    *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets, Sequences, TLC

CONSTANTS Scenario, Design, MaxCrashes, MaxRestarts

Fixed == Design = "fixed"
F == {"f1", "f2"}
FSeq == <<"f1", "f2">>
V == {1, 2}

Procs == IF Scenario \in {"crash_upgrade", "crash_uninstall", "crash_linkfail"} THEN {"a"}
         ELSE {"a", "b"}

\* crash_linkfail: the new keg lacks a library installed kegs load through
\* opt/<n>, so the linkage check (T2, version_change.cpp:449-499) rolls the
\* change back every time it runs.
LinkFails == Scenario = "crash_linkfail"

Op(p) ==
    CASE Scenario = "crash_upgrade"         -> "upgrade"
      [] Scenario = "crash_linkfail"        -> "upgrade"
      [] Scenario = "crash_uninstall"       -> "uninstall"
      [] Scenario = "double_upgrade"        -> "upgrade"
      [] Scenario = "double_upgrade_ptmp"   -> "upgrade"
      [] Scenario = "upgrade_cleanup"       -> IF p = "a" THEN "upgrade" ELSE "cleanup"
      [] Scenario = "upgrade_mat"           -> IF p = "a" THEN "upgrade" ELSE "mat"
      [] Scenario = "upgrade_uninstall"     -> IF p = "a" THEN "upgrade" ELSE "uninstall"

\* Each DEN_HOME has one tmp-extract-<n>-<v>; mkdtemp in the fixed design,
\* or two DEN_HOMEs sharing a Cellar ("double_upgrade_ptmp"), gives one each.
TmpKey(p) == IF Fixed \/ Scenario = "double_upgrade_ptmp" THEN p ELSE "shared"
TmpKeys == Procs \cup {"shared"}

NoKeg   == [ex |-> FALSE, marker |-> FALSE, receipt |-> FALSE, reloc |-> FALSE, files |-> {}]
GoodKeg == [ex |-> TRUE, marker |-> FALSE, receipt |-> TRUE, reloc |-> TRUE, files |-> F]
NoTmp   == [ex |-> FALSE, marker |-> FALSE, files |-> {}]

Terminal == {"done", "failed", "crashed"}

VARIABLES keg, tmp, man, link, ledger, verrec, opt, pc, lv, crashes, restarts, lock

vars == <<keg, tmp, man, link, ledger, verrec, opt, pc, lv, crashes, restarts, lock>>

InitLv == [ret |-> "none", mret |-> "none", rmV |-> 1, kegExisted |-> FALSE,
           optBefore |-> 0, poured |-> FALSE, snap |-> 0, cur |-> 0,
           L0 |-> [f \in F |-> 0], newL |-> [f \in F |-> 0],
           plan |-> [f \in F |-> "none"], i |-> 1, cands |-> {}, refs |-> 0]

Init ==
    /\ keg = [v \in V |-> IF v = 1 THEN GoodKeg ELSE NoKeg]
    /\ tmp = [k \in TmpKeys |-> NoTmp]
    /\ man = 1
    /\ link = [f \in F |-> 1]
    /\ ledger = [f \in F |-> 1]
    /\ verrec = 1
    /\ opt = 1
    /\ pc = [p \in Procs |-> "start"]
    /\ lv = [p \in Procs |-> InitLv]
    /\ crashes = 0
    /\ restarts = [p \in Procs |-> 0]
    /\ lock = "none"

Good(v) == keg[v] = GoodKeg
LooksInstalled(v) == keg[v].ex /\ ~keg[v].marker          \* is_installed, store.cpp:53-61
Owned(v) == keg[v].ex /\ keg[v].receipt                   \* keg_owned_by_den
NonEmpty(v) == keg[v].files # {} \/ keg[v].marker \/ keg[v].receipt

\* ensure_prefix_opt_link(store, n, keg v), link.cpp:291-376
EnsureOpt(v) ==
    IF ~keg[v].ex THEN opt
    ELSE IF opt = 0 \/ ~keg[opt].ex THEN v
    ELSE IF opt = v THEN v
    ELSE IF Owned(opt) /\ v > opt THEN v
    ELSE opt

Goto(p, l) == pc' = [pc EXCEPT ![p] = l]
SetLv(p, r) == lv' = [lv EXCEPT ![p] = r]

Env == <<man, link, ledger, verrec, opt>>
Store == <<keg, tmp>>
Ctl == <<crashes, restarts, lock>>

----------------------------------------------------------------------------
(* remove_all(Cellar/<n>/<v>): one entry per step in any order, then the   *)
(* directory.  Fixed: rename to a trash name first, so it is one step.    *)
RmStep(p) ==
    /\ pc[p] = "rm"
    /\ LET v == lv[p].rmV IN
       IF ~keg[v].ex THEN Goto(p, lv[p].ret) /\ UNCHANGED keg
       ELSE IF Fixed THEN keg' = [keg EXCEPT ![v] = NoKeg] /\ Goto(p, lv[p].ret)
       ELSE \/ \E f \in keg[v].files : keg' = [keg EXCEPT ![v].files = @ \ {f}] /\ UNCHANGED pc
            \/ keg[v].marker /\ keg' = [keg EXCEPT ![v].marker = FALSE] /\ UNCHANGED pc
            \/ keg[v].receipt /\ keg' = [keg EXCEPT ![v].receipt = FALSE] /\ UNCHANGED pc
            \/ ~NonEmpty(v) /\ keg' = [keg EXCEPT ![v] = NoKeg] /\ Goto(p, lv[p].ret)
    /\ UNCHANGED <<tmp, lv>> /\ UNCHANGED Env /\ UNCHANGED Ctl

StartRm(p, v, ret) == /\ SetLv(p, [lv[p] EXCEPT !.rmV = v, !.ret = ret]) /\ Goto(p, "rm")

----------------------------------------------------------------------------
(* Upgrade of the package to version 2 (den upgrade, the daemon's pass, or *)
(* den install of a newer version): 2.1 then 2.2.                         *)

Start(p) ==
    /\ pc[p] = "start"
    /\ SetLv(p, [InitLv EXCEPT !.kegExisted = keg[2].ex, !.optBefore = opt])   \* T0
    \* `den upgrade` selects only packages whose manifest version is older
    \* than the index (install.cpp:398-430): a rerun after the manifest was
    \* written does nothing, materialise included.
    /\ Goto(p, CASE Op(p) = "upgrade"   -> IF Fixed THEN "tclr" ELSE IF man = 2 THEN "done" ELSE "p0"
                 [] Op(p) = "uninstall" -> IF Fixed THEN "lock" ELSE "un_man"
                 [] Op(p) = "cleanup"   -> IF Fixed THEN "lock" ELSE "c_read"
                 [] Op(p) = "mat"       -> IF Fixed THEN "lock" ELSE "mat_go")
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED Ctl

\* Fixed design: one store lock (flock in <prefix>/var/den), released by the
\* kernel when the holder dies.  Taken after download and extraction.
Lock(p) ==
    /\ pc[p] = "lock"
    /\ lock = "none"
    /\ lock' = p
    /\ SetLv(p, [lv[p] EXCEPT !.kegExisted = keg[2].ex, !.optBefore = opt])
    \* Fixed: the intent record of a crashed run is finished first; a
    \* manifest that already names 2 means roll forward (materialise).
    /\ Goto(p, CASE Op(p) = "upgrade"   -> IF man = 0 THEN "done"
                                           ELSE IF man = 2 THEN "mat_go" ELSE "p0"
                 [] Op(p) = "uninstall" -> "un_man"
                 [] Op(p) = "cleanup"   -> "c_read"
                 [] Op(p) = "mat"       -> "mat_go")
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED <<crashes, restarts>>

\* P0: an unfinished keg is removed before pouring again.
P0(p) ==
    /\ pc[p] = "p0"
    /\ IF keg[2].ex /\ keg[2].marker THEN StartRm(p, 2, "p1") ELSE Goto(p, "p1") /\ UNCHANGED lv
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED Ctl

\* P1: a directory without the marker counts as installed.
P1(p) ==
    /\ pc[p] = "p1"
    /\ IF LooksInstalled(2)
       THEN IF Fixed THEN Goto(p, "man") /\ UNCHANGED opt
            ELSE opt' = EnsureOpt(2) /\ Goto(p, "man")
       ELSE Goto(p, IF Fixed THEN "p7" ELSE "tclr") /\ UNCHANGED opt
    /\ UNCHANGED <<man, link, ledger, verrec>> /\ UNCHANGED Store /\ UNCHANGED lv /\ UNCHANGED Ctl

\* P3: remove_all(tmp) and create it.
TClr(p) ==
    /\ pc[p] = "tclr"
    /\ tmp' = [tmp EXCEPT ![TmpKey(p)] = [ex |-> TRUE, marker |-> FALSE, files |-> {}]]
    /\ SetLv(p, [lv[p] EXCEPT !.i = 1])
    /\ Goto(p, "ext")
    /\ UNCHANGED keg /\ UNCHANGED Env /\ UNCHANGED Ctl

\* P4: extract_archive writes one member at a time (creating parents).
Ext(p) ==
    /\ pc[p] = "ext"
    /\ LET k == TmpKey(p) IN
       IF lv[p].i <= Len(FSeq)
       THEN /\ tmp' = [tmp EXCEPT ![k] = [ex |-> TRUE, marker |-> @.marker,
                                          files |-> @.files \cup {FSeq[lv[p].i]}]]
            /\ SetLv(p, [lv[p] EXCEPT !.i = @ + 1])
            /\ UNCHANGED pc
       ELSE /\ Goto(p, IF Fixed THEN "lock" ELSE "p5")
            /\ UNCHANGED <<tmp, lv>>
    /\ UNCHANGED keg /\ UNCHANGED Env /\ UNCHANGED Ctl

\* P5: if Cellar/<n>/<v> exists, remove_all it.
P5(p) ==
    /\ pc[p] = "p5"
    /\ IF keg[2].ex THEN StartRm(p, 2, "p7") ELSE Goto(p, "p7") /\ UNCHANGED lv
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED Ctl

\* P7: marker into the extracted keg; an ofstream cannot create a missing
\* parent, so a vanished extract directory throws (store.cpp:42-51).
P7(p) ==
    /\ pc[p] = "p7"
    /\ LET k == TmpKey(p) IN
       IF tmp[k].ex
       THEN tmp' = [tmp EXCEPT ![k] = [ex |-> TRUE, marker |-> TRUE, files |-> @.files]]
            /\ Goto(p, "p8")
       ELSE Goto(p, "fail") /\ UNCHANGED tmp
    /\ UNCHANGED keg /\ UNCHANGED Env /\ UNCHANGED lv /\ UNCHANGED Ctl

\* P8: rename(tmp/<n>/<v>, Cellar/<n>/<v>); ENOTEMPTY or ENOENT throws.
P8(p) ==
    /\ pc[p] = "p8"
    /\ LET k == TmpKey(p) IN
       IF ~tmp[k].ex \/ (keg[2].ex /\ NonEmpty(2))
       THEN Goto(p, "fail") /\ UNCHANGED <<keg, tmp>>
       ELSE /\ keg' = [keg EXCEPT ![2] = [ex |-> TRUE, marker |-> tmp[k].marker, receipt |-> FALSE,
                                          reloc |-> FALSE, files |-> tmp[k].files]]
            /\ tmp' = [tmp EXCEPT ![k] = NoTmp]
            /\ Goto(p, "p9")
    /\ UNCHANGED Env /\ UNCHANGED lv /\ UNCHANGED Ctl

\* P9: relocate in place; a keg that vanished makes relocate_bottle throw,
\* and its catch remove_alls whatever is at dest now (:298-305).
P9(p) ==
    /\ pc[p] = "p9"
    /\ IF keg[2].ex
       THEN keg' = [keg EXCEPT ![2].reloc = TRUE] /\ Goto(p, "p11a") /\ UNCHANGED lv
       ELSE StartRm(p, 2, "fail") /\ UNCHANGED keg
    /\ UNCHANGED tmp /\ UNCHANGED Env /\ UNCHANGED Ctl

\* P11: receipt, then marker removed.  mark_keg_owned is a no-op on a
\* missing keg (store.cpp:213-216): the pour then reports success.
P11a(p) ==
    /\ pc[p] = "p11a"
    /\ IF keg[2].ex THEN keg' = [keg EXCEPT ![2].receipt = TRUE] ELSE UNCHANGED keg
    /\ Goto(p, "p11b")
    /\ UNCHANGED tmp /\ UNCHANGED Env /\ UNCHANGED lv /\ UNCHANGED Ctl

P11b(p) ==
    /\ pc[p] = "p11b"
    /\ IF keg[2].ex THEN keg' = [keg EXCEPT ![2].marker = FALSE] ELSE UNCHANGED keg
    /\ SetLv(p, [lv[p] EXCEPT !.poured = TRUE])
    /\ Goto(p, IF Fixed THEN "man" ELSE "p13")
    /\ UNCHANGED tmp /\ UNCHANGED Env /\ UNCHANGED Ctl

\* P13: opt/<n> moves forward at pour time, before the manifest switches.
P13(p) ==
    /\ pc[p] = "p13"
    /\ opt' = EnsureOpt(2)
    /\ Goto(p, "man")
    /\ UNCHANGED <<man, link, ledger, verrec>> /\ UNCHANGED Store /\ UNCHANGED lv /\ UNCHANGED Ctl

\* T2 when the linkage check fails: the change is rolled back before the
\* manifest.  Current: opt links go back to what this run found at T0
\* (restore_failed_opt_links) and undo_pour removes a keg that did not exist
\* at T0.  Fixed: opt was never moved; a keg this run poured is removed.
LinkCheck(p) ==
    /\ pc[p] = "man"
    /\ LinkFails
    /\ opt' = IF ~Fixed /\ opt # lv[p].optBefore /\ lv[p].optBefore # 0 /\ keg[lv[p].optBefore].ex
              THEN lv[p].optBefore ELSE opt
    /\ IF (~Fixed /\ ~lv[p].kegExisted /\ Owned(2)) \/ (Fixed /\ lv[p].poured)
       THEN StartRm(p, 2, "failed")
       ELSE Goto(p, "failed") /\ UNCHANGED lv
    /\ UNCHANGED <<man, link, ledger, verrec>> /\ UNCHANGED Store /\ UNCHANGED Ctl

\* T3: bucket[name] = to under the manifest lock.
Man(p) ==
    /\ pc[p] = "man"
    /\ ~LinkFails
    /\ man' = 2
    /\ SetLv(p, [lv[p] EXCEPT !.mret = "done"])
    /\ Goto(p, "m_read")
    /\ UNCHANGED <<link, ledger, verrec, opt>> /\ UNCHANGED Store /\ UNCHANGED Ctl

\* T1x: apply_version_changes' catch: opt links back, undo_pour of a keg
\* that did not exist at T0 and carries a den receipt, whoever poured it.
Fail(p) ==
    /\ pc[p] = "fail"
    /\ opt' = IF opt # lv[p].optBefore /\ lv[p].optBefore # 0 /\ keg[lv[p].optBefore].ex
              THEN lv[p].optBefore ELSE opt
    /\ IF ~Fixed /\ ~lv[p].kegExisted /\ Owned(2)
       THEN StartRm(p, 2, "failed")
       ELSE Goto(p, "failed") /\ UNCHANGED lv
    /\ UNCHANGED <<man, link, ledger, verrec>> /\ UNCHANGED Store /\ UNCHANGED Ctl

----------------------------------------------------------------------------
(* materialise_root for the one package (2.3).                            *)

MatGo(p) ==
    /\ pc[p] = "mat_go"
    /\ SetLv(p, [lv[p] EXCEPT !.mret = "done"])
    /\ Goto(p, "m_read")
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED Ctl

\* :333 manifest snapshot (every manifest of the chain, once per pass).
MRead(p) ==
    /\ pc[p] = "m_read"
    /\ SetLv(p, [lv[p] EXCEPT !.snap = man])
    /\ Goto(p, "m_cur")
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED Ctl

\* :376 keg present, :382 linked version, read when the package's turn comes.
MCur(p) ==
    /\ pc[p] = "m_cur"
    /\ LET s == lv[p].snap IN
       /\ SetLv(p, [lv[p] EXCEPT !.cur = verrec, !.L0 = ledger])
       /\ Goto(p, IF s = 0
                  THEN IF verrec # 0 \/ \E f \in F : ledger[f] # 0 THEN "m_unl0" ELSE "m_end"
                  ELSE IF ~keg[s].ex THEN "m_end"
                  ELSE IF verrec = s THEN "m_opt"
                  ELSE IF verrec # 0 THEN "m_unl0" ELSE "m_plan")
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED Ctl

\* M2 / M7: unlink_from_prefix reads the ledger once, removes the links that
\* still point where it says, then the ledger, then the version record.
MUnl0(p) ==
    /\ pc[p] = "m_unl0"
    /\ SetLv(p, [lv[p] EXCEPT !.L0 = ledger, !.i = 1])
    /\ Goto(p, "m_unl")
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED Ctl

MUnl(p) ==
    /\ pc[p] = "m_unl"
    /\ IF lv[p].i <= Len(FSeq)
       THEN LET f == FSeq[lv[p].i] IN
            /\ link' = IF lv[p].L0[f] # 0 /\ link[f] = lv[p].L0[f]
                       THEN [link EXCEPT ![f] = 0] ELSE link
            /\ SetLv(p, [lv[p] EXCEPT !.i = @ + 1])
            /\ UNCHANGED pc
       ELSE Goto(p, "m_unl_l") /\ UNCHANGED <<link, lv>>
    /\ UNCHANGED <<man, ledger, verrec, opt>> /\ UNCHANGED Store /\ UNCHANGED Ctl

MUnlL(p) ==
    /\ pc[p] = "m_unl_l"
    /\ ledger' = [f \in F |-> 0]
    /\ Goto(p, "m_unl_v")
    /\ UNCHANGED <<man, link, verrec, opt>> /\ UNCHANGED Store /\ UNCHANGED lv /\ UNCHANGED Ctl

MUnlV(p) ==
    /\ pc[p] = "m_unl_v"
    /\ verrec' = 0
    /\ Goto(p, IF lv[p].snap = 0 THEN "m_end" ELSE "m_plan")
    /\ UNCHANGED <<man, link, ledger, opt>> /\ UNCHANGED Store /\ UNCHANGED lv /\ UNCHANGED Ctl

\* M3 plan (prefix_link.cpp:167-253): a link already at this keg is skipped
\* and not recorded; an absent one is Link; one into another den keg, or a
\* dangling one, is Replace.  Then the ledger file is read (:331).
MPlan(p) ==
    /\ pc[p] = "m_plan"
    /\ LET s == lv[p].snap IN
       SetLv(p, [lv[p] EXCEPT
                 !.plan = [f \in F |-> IF link[f] = s THEN "skip"
                                       ELSE IF link[f] = 0 THEN "link" ELSE "replace"],
                 !.newL = ledger, !.i = 1])
    /\ Goto(p, "m_link")
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED Ctl

\* M3 execution, one step per entry; the ledger is written only at the end.
\* A Link step whose destination appeared meanwhile fails (EEXIST, logged).
MLink(p) ==
    /\ pc[p] = "m_link"
    /\ LET s == lv[p].snap IN
       IF lv[p].i <= Len(FSeq)
       THEN LET f == FSeq[lv[p].i]
                k == lv[p].plan[f] IN
            /\ CASE k = "skip" ->
                      /\ UNCHANGED link
                      /\ SetLv(p, [lv[p] EXCEPT !.i = @ + 1,
                                   !.newL = IF Fixed THEN [@ EXCEPT ![f] = s] ELSE @])
                 [] k = "link" /\ link[f] # 0 ->
                      /\ UNCHANGED link
                      /\ SetLv(p, [lv[p] EXCEPT !.i = @ + 1])
                 [] OTHER ->
                      /\ link' = [link EXCEPT ![f] = s]
                      /\ SetLv(p, [lv[p] EXCEPT !.i = @ + 1, !.newL = [@ EXCEPT ![f] = s]])
            /\ UNCHANGED pc
       ELSE Goto(p, "m_wl") /\ UNCHANGED <<link, lv>>
    /\ UNCHANGED <<man, ledger, verrec, opt>> /\ UNCHANGED Store /\ UNCHANGED Ctl

MWl(p) ==
    /\ pc[p] = "m_wl"
    /\ ledger' = lv[p].newL
    /\ Goto(p, "m_opt")
    /\ UNCHANGED <<man, link, verrec, opt>> /\ UNCHANGED Store /\ UNCHANGED lv /\ UNCHANGED Ctl

\* M4 root_opt_link.  In the fixed design the opt link moves here, under the
\* lock, to the version the manifest now names (no "only forward" rule).
MOpt(p) ==
    /\ pc[p] = "m_opt"
    /\ opt' = IF Fixed THEN (IF keg[lv[p].snap].ex THEN lv[p].snap ELSE opt)
              ELSE EnsureOpt(lv[p].snap)
    /\ Goto(p, IF lv[p].cur = lv[p].snap THEN "m_end" ELSE "m_ver")   \* :407-411: no record
    /\ UNCHANGED <<man, link, ledger, verrec>> /\ UNCHANGED Store /\ UNCHANGED lv /\ UNCHANGED Ctl

\* M5 record_prefix_linked_version.
MVer(p) ==
    /\ pc[p] = "m_ver"
    /\ verrec' = lv[p].snap
    /\ Goto(p, "m_end")
    /\ UNCHANGED <<man, link, ledger, opt>> /\ UNCHANGED Store /\ UNCHANGED lv /\ UNCHANGED Ctl

MEnd(p) ==
    /\ pc[p] = "m_end"
    /\ Goto(p, lv[p].mret)
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED lv /\ UNCHANGED Ctl

----------------------------------------------------------------------------
(* Uninstall (2.4): erase, materialise (stale cleanup), release opt.      *)

UnMan(p) ==
    /\ pc[p] = "un_man"
    /\ man' = 0
    \* poured doubles as "this run removed the package" (install.cpp:322-336)
    /\ SetLv(p, [lv[p] EXCEPT !.mret = "un_opt", !.poured = (man # 0)])
    /\ Goto(p, "m_read")
    /\ UNCHANGED <<link, ledger, verrec, opt>> /\ UNCHANGED Store /\ UNCHANGED Ctl

\* release_prefix_opt_link (store.cpp:631-723), for the one environment,
\* called only for names this run removed (install.cpp:350-363).  Fixed:
\* decided from the state, so a rerun after a crash still releases it.
UnOpt(p) ==
    /\ pc[p] = "un_opt"
    /\ opt' = IF (Fixed \/ lv[p].poured) /\ opt # 0 /\ Owned(opt) /\ man # opt
              THEN (IF man # 0 /\ Owned(man) THEN man ELSE 0) ELSE opt
    /\ Goto(p, "done")
    /\ UNCHANGED <<man, link, ledger, verrec>> /\ UNCHANGED Store /\ UNCHANGED lv /\ UNCHANGED Ctl

----------------------------------------------------------------------------
(* den cleanup (store.cpp:538-629): references read once, then remove_all  *)
(* of each unreferenced den keg, then opt/<n> handed on.                   *)

CRead(p) ==
    /\ pc[p] = "c_read"
    /\ SetLv(p, [lv[p] EXCEPT !.refs = man,
                 !.cands = {v \in V : LooksInstalled(v) /\ Owned(v) /\ v # man}])
    /\ Goto(p, "c_next")
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED Ctl

CNext(p) ==
    /\ pc[p] = "c_next"
    /\ IF lv[p].cands = {}
       THEN Goto(p, "done") /\ UNCHANGED lv
       ELSE LET v == CHOOSE x \in lv[p].cands : TRUE IN
            /\ SetLv(p, [lv[p] EXCEPT !.cands = @ \ {v}, !.rmV = v, !.ret = "c_opt"])
            /\ Goto(p, "rm")
    /\ UNCHANGED Store /\ UNCHANGED Env /\ UNCHANGED Ctl

COpt(p) ==
    /\ pc[p] = "c_opt"
    /\ LET v == lv[p].rmV
           left == {x \in V : keg[x].ex} IN
       opt' = IF opt = v
              THEN (IF left = {} THEN 0 ELSE CHOOSE x \in left : \A y \in left : y <= x)
              ELSE opt
    /\ Goto(p, "c_next")
    /\ UNCHANGED <<man, link, ledger, verrec>> /\ UNCHANGED Store /\ UNCHANGED lv /\ UNCHANGED Ctl

----------------------------------------------------------------------------

Finish(p) ==
    /\ pc[p] \in {"done", "failed"}
    /\ lock = p
    /\ lock' = "none"
    /\ UNCHANGED <<pc, lv, crashes, restarts>> /\ UNCHANGED Store /\ UNCHANGED Env

\* A crash (kill -9, panic, power to the process) at any step.  The kernel
\* drops the process's flocks.
Crash(p) ==
    /\ pc[p] \notin Terminal
    /\ crashes < MaxCrashes
    /\ crashes' = crashes + 1
    /\ Goto(p, "crashed")
    /\ lock' = IF lock = p THEN "none" ELSE lock
    /\ UNCHANGED <<lv, restarts>> /\ UNCHANGED Store /\ UNCHANGED Env

\* The user (or launchd, for the daemon) runs the same command again.
Restart(p) ==
    /\ pc[p] = "crashed"
    /\ restarts[p] < MaxRestarts
    /\ restarts' = [restarts EXCEPT ![p] = @ + 1]
    /\ Goto(p, "start")
    /\ SetLv(p, InitLv)
    /\ UNCHANGED <<crashes, lock>> /\ UNCHANGED Store /\ UNCHANGED Env

Step(p) ==
    \/ Start(p) \/ Lock(p) \/ RmStep(p) \/ P0(p) \/ P1(p) \/ TClr(p) \/ Ext(p)
    \/ P5(p) \/ P7(p) \/ P8(p) \/ P9(p) \/ P11a(p) \/ P11b(p) \/ P13(p) \/ Man(p) \/ LinkCheck(p)
    \/ Fail(p) \/ MatGo(p) \/ MRead(p) \/ MCur(p) \/ MUnl0(p) \/ MUnl(p) \/ MUnlL(p) \/ MUnlV(p)
    \/ MPlan(p) \/ MLink(p) \/ MWl(p) \/ MOpt(p) \/ MVer(p) \/ MEnd(p)
    \/ UnMan(p) \/ UnOpt(p) \/ CRead(p) \/ CNext(p) \/ COpt(p)
    \/ Finish(p) \/ Crash(p) \/ Restart(p)

AtRest == \A p \in Procs : pc[p] \in Terminal /\ lock # p

Next == \/ \E p \in Procs : Step(p)
        \/ AtRest /\ UNCHANGED vars      \* quiescent states are final

Spec == Init /\ [][Next]_vars

----------------------------------------------------------------------------
(* Properties.                                                            *)

TypeOK ==
    /\ man \in 0..2 /\ verrec \in 0..2 /\ opt \in 0..2
    /\ link \in [F -> 0..2] /\ ledger \in [F -> 0..2]
    /\ crashes \in 0..MaxCrashes

\* The visible installation is the state "version v is installed": the
\* manifest names v, its keg is whole, every command link and the ledger
\* name v, the version record says v and opt/<n> points at v.  v = 0 is
\* "not installed": no links, no ledger, no record, no opt link.
Consistent(v) ==
    /\ man = v
    /\ verrec = v
    /\ opt = v
    /\ \A f \in F : link[f] = v /\ ledger[f] = v
    /\ v # 0 => Good(v)

OldState == 1
NewState == IF Op("a") = "uninstall" THEN 0 ELSE IF LinkFails THEN 1 ELSE 2

NoCrashLeft == \A p \in Procs : pc[p] # "crashed"
Succeeded(o) == \E p \in Procs : Op(p) = o /\ pc[p] = "done"

\* (A) Atomicity: every quiescent state, including right after a crash with
\* no rerun, is the old or the new installation.
Atomic == AtRest => Consistent(OldState) \/ Consistent(NewState)

\* (B) Recovery: once every crashed command has been run again to the end,
\* the installation is consistent, and it is the old or the new state.
Recovers == (AtRest /\ NoCrashLeft) =>
              \/ Consistent(OldState) \/ Consistent(NewState)
              \/ Consistent(0) /\ Scenario = "upgrade_uninstall"

\* (C) A keg that is_installed() accepts is whole, at every instant (other
\* den processes and Homebrew read the Cellar while this one works).
NoFalseKeg == \A v \in V : LooksInstalled(v) => Good(v)

\* (D) What a finished upgrade reported is true at the end.
UpgradeHolds == (AtRest /\ NoCrashLeft /\ Succeeded("upgrade") /\ ~Succeeded("uninstall"))
                    => Consistent(2)

\* (E) A finished uninstall is not undone by a concurrent upgrade.
UninstallSticks == (AtRest /\ NoCrashLeft /\ Succeeded("uninstall")) => man = 0

\* (F) Once crashed commands have been run again, no link in the prefix is
\* missing from the ledger (such a link is never removed by uninstall).
NoOrphanLink == (AtRest /\ NoCrashLeft) => \A f \in F : link[f] # 0 => ledger[f] = link[f]

\* (G) After an upgrade reported success, the prefix serves the version the
\* manifest names (a concurrent materialise does not put the old one back).
LinksMatchManifest == (AtRest /\ NoCrashLeft /\ Succeeded("upgrade"))
                          => \A f \in F : link[f] = man

=============================================================================
