----------------------------- MODULE Supervisor -----------------------------
(***************************************************************************)
(* stop_service against one supervised service (src/supervisor/            *)
(* supervisor.cpp:368-704), with the supervisor or its child dying at any  *)
(* instant and their pids reused by unrelated processes.                   *)
(*                                                                         *)
(* Pids: SP is the supervisor's, CP the service child's.  owner[x] is who  *)
(* holds pid x now: "S", "C", "U" (an unrelated process that got a dead    *)
(* pid) or "none".  Legacy = TRUE models a supervisor started by a den     *)
(* that opened sup.pid without O_CLOEXEC and did not close it in the       *)
(* child, so the child shares the flock'd open file description.           *)
(*                                                                         *)
(* Design = "current": stop_service as on dc19a44.                        *)
(* Design = "fixed": section 6.1 of the report: a stop request on the      *)
(* supervisor's own control socket, a process-owned fcntl lock whose       *)
(* holder F_GETLK names, and a (pid, start time) token for the child and   *)
(* for legacy supervisors; nothing is signalled on a bare pid.             *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Design, Legacy, MaxPolls, MaxReuse

SP == 1
CP == 2
Pids == {SP, CP}
Fixed == Design = "fixed"

VARIABLES owner, flockHolders, stopping, supFile, svcFile, spc, polls,
          reuses, wrongSignal, falseSuccess

vars == <<owner, flockHolders, stopping, supFile, svcFile, spc, polls, reuses,
          wrongSignal, falseSuccess>>

Init ==
    /\ owner = [x \in Pids |-> IF x = SP THEN "S" ELSE "C"]
    /\ flockHolders = IF Legacy THEN {"S", "C"} ELSE {"S"}
    /\ stopping = FALSE
    /\ supFile = SP
    /\ svcFile = CP
    /\ spc = "start"
    /\ polls = 0
    /\ reuses = 0
    /\ wrongSignal = FALSE
    /\ falseSuccess = FALSE

Alive(who) == \E x \in Pids : owner[x] = who
PidAlive(x) == x # 0 /\ owner[x] # "none"          \* kill(x, 0) succeeds (or EPERM)
FlockBusy == \E h \in flockHolders : Alive(h)
ChildAlive == PidAlive(svcFile)                     \* child_alive(), :620-624

\* A signal to pid x: a hit on "U" is the defect.  TERM to the supervisor
\* makes it stop its child and exit; KILL to either ends it.
Signal(x, sig) ==
    /\ wrongSignal' = (wrongSignal \/ (x # 0 /\ owner[x] = "U"))
    /\ owner' = IF x # 0 /\ owner[x] = "C" THEN [owner EXCEPT ![x] = "none"]
                ELSE IF x # 0 /\ owner[x] = "S" /\ sig = "KILL" THEN [owner EXCEPT ![x] = "none"]
                ELSE owner
    /\ stopping' = (stopping \/ (x # 0 /\ owner[x] = "S" /\ sig = "TERM"))

----------------------------------------------------------------------------
(* The environment.                                                       *)

\* The supervisor dies (crash, kill -9 by the user, OOM).  It removes no files.
SupDies ==
    /\ owner[SP] = "S"
    /\ owner' = [owner EXCEPT ![SP] = "none"]
    /\ UNCHANGED <<flockHolders, stopping, supFile, svcFile, spc, polls, reuses,
                   wrongSignal, falseSuccess>>

\* The service exits by itself; a live supervisor reaps it and removes
\* svc.pid (:501-503) and, with restart = never, exits cleanly (:543-548).
ChildDies ==
    /\ owner[CP] = "C"
    /\ owner' = [owner EXCEPT ![CP] = "none"]
    /\ svcFile' = IF owner[SP] = "S" THEN 0 ELSE svcFile
    /\ UNCHANGED <<flockHolders, stopping, supFile, spc, polls, reuses, wrongSignal,
                   falseSuccess>>

\* A live supervisor told to stop forwards TERM to its own child, reaps it
\* (waitpid on its own child: exact), removes svc.pid and sup.pid, exits.
SupHandlesStop ==
    /\ owner[SP] = "S" /\ stopping
    /\ owner' = [x \in Pids |-> IF owner[x] \in {"S", "C"} THEN "none" ELSE owner[x]]
    /\ svcFile' = 0
    /\ supFile' = 0
    /\ UNCHANGED <<flockHolders, stopping, spc, polls, reuses, wrongSignal, falseSuccess>>

\* A dead pid is handed to an unrelated new process.
Reuse(x) ==
    /\ owner[x] = "none"
    /\ reuses < MaxReuse
    /\ owner' = [owner EXCEPT ![x] = "U"]
    /\ reuses' = reuses + 1
    /\ UNCHANGED <<flockHolders, stopping, supFile, svcFile, spc, polls, wrongSignal,
                   falseSuccess>>

----------------------------------------------------------------------------
(* stop_service as on dc19a44.                                            *)

ReturnTrue == /\ spc' = "true"
              /\ falseSuccess' = (falseSuccess \/ Alive("S") \/ Alive("C"))
ReturnFalse == spc' = "false" /\ UNCHANGED falseSuccess

CurOpen ==                                          \* :635-664
    /\ spc = "start"
    /\ IF supFile = 0 \/ ~FlockBusy
       THEN /\ IF ChildAlive THEN ReturnFalse ELSE ReturnTrue      \* stop_without_supervisor
            /\ UNCHANGED <<supFile, svcFile>>
       ELSE spc' = "term" /\ UNCHANGED <<supFile, svcFile, falseSuccess>>
    /\ UNCHANGED <<owner, flockHolders, stopping, polls, reuses, wrongSignal>>

CurTerm ==                                          \* :666
    /\ spc = "term"
    /\ Signal(supFile, "TERM")
    /\ spc' = "poll"
    /\ UNCHANGED <<flockHolders, supFile, svcFile, polls, reuses, falseSuccess>>

CurPoll ==                                          \* :673-680
    /\ spc = "poll"
    /\ IF ~PidAlive(supFile) /\ ~ChildAlive
       THEN ReturnTrue /\ UNCHANGED polls
       ELSE IF polls < MaxPolls THEN polls' = polls + 1 /\ UNCHANGED <<spc, falseSuccess>>
       ELSE spc' = "kill" /\ UNCHANGED <<polls, falseSuccess>>
    /\ UNCHANGED <<owner, flockHolders, stopping, supFile, svcFile, reuses, wrongSignal>>

\* :684-692.  getsid(child) == getsid(supervisor) only for the real pair.
CurKill ==
    /\ spc = "kill"
    /\ IF PidAlive(supFile)
       THEN LET sameSession == svcFile # 0 /\ owner[svcFile] \in {"S", "C"}
                               /\ owner[supFile] \in {"S", "C"}
                afterChild == IF sameSession /\ owner[svcFile] = "C"
                              THEN [owner EXCEPT ![svcFile] = "none"] ELSE owner
            IN /\ wrongSignal' = (wrongSignal \/ owner[supFile] = "U")
               /\ owner' = IF afterChild[supFile] = "S"
                           THEN [afterChild EXCEPT ![supFile] = "none"] ELSE afterChild
       ELSE UNCHANGED <<owner, wrongSignal>>
    /\ spc' = "wait"
    /\ UNCHANGED <<flockHolders, stopping, supFile, svcFile, polls, reuses, falseSuccess>>

CurWait ==                                          \* :694-703
    /\ spc = "wait"
    /\ IF ~PidAlive(supFile) /\ ~ChildAlive THEN ReturnTrue ELSE ReturnFalse
    /\ UNCHANGED <<owner, flockHolders, stopping, supFile, svcFile, polls, reuses, wrongSignal>>

----------------------------------------------------------------------------
(* The fixed stop (section 6.1).                                          *)
(*  - A supervisor den starts holds a fcntl (POSIX) lock on sup.lock and  *)
(*    listens on services/<n>/control.  Only the live supervisor answers.  *)
(*  - svc.pid holds "pid starttime"; a token matches only the same        *)
(*    process (modelled as owner = "C").                                   *)
(*  - A legacy supervisor has neither; its identity is its pid plus the    *)
(*    start_time in its runtime state, compared with the process's start   *)
(*    time (owner = "S"); a legacy child has no token and is never         *)
(*    signalled.                                                           *)

FixOpen ==
    /\ spc = "start"
    /\ IF owner[SP] = "S"
       THEN /\ stopping' = TRUE        \* control request, or TERM after a token match
            /\ spc' = "fwait"
       ELSE /\ spc' = "orphan" /\ UNCHANGED stopping
    /\ UNCHANGED <<owner, flockHolders, supFile, svcFile, polls, reuses, wrongSignal,
                   falseSuccess>>

\* Wait for the lock (fcntl, or the legacy flock / token) to say the
\* supervisor is gone.  On timeout, KILL the lock holder F_GETLK names
\* (or the token-matched legacy pid): owner = "S" by construction.
FixWait ==
    /\ spc = "fwait"
    /\ IF owner[SP] # "S" THEN spc' = "orphan" /\ UNCHANGED <<owner, polls>>
       ELSE IF polls < MaxPolls THEN polls' = polls + 1 /\ UNCHANGED <<owner, spc>>
       ELSE /\ owner' = [owner EXCEPT ![SP] = "none"]
            /\ spc' = "orphan" /\ UNCHANGED polls
    /\ UNCHANGED <<flockHolders, stopping, supFile, svcFile, reuses, wrongSignal, falseSuccess>>

\* An orphaned child: signalled only when its token matches.
FixOrphan ==
    /\ spc = "orphan"
    /\ IF svcFile # 0 /\ owner[svcFile] = "C" /\ ~Legacy
       THEN /\ owner' = [owner EXCEPT ![svcFile] = "none"]
            /\ spc' = "fcheck"
       ELSE /\ spc' = "fcheck" /\ UNCHANGED owner
    /\ UNCHANGED <<flockHolders, stopping, supFile, svcFile, polls, reuses, wrongSignal,
                   falseSuccess>>

FixCheck ==
    /\ spc = "fcheck"
    /\ IF Alive("C") \/ Alive("S") THEN ReturnFalse ELSE ReturnTrue
    /\ UNCHANGED <<owner, flockHolders, stopping, supFile, svcFile, polls, reuses, wrongSignal>>

Stopper == IF Fixed THEN FixOpen \/ FixWait \/ FixOrphan \/ FixCheck
           ELSE CurOpen \/ CurTerm \/ CurPoll \/ CurKill \/ CurWait

Done == spc \in {"true", "false"}

Next == \/ Stopper
        \/ SupDies \/ ChildDies \/ SupHandlesStop \/ \E x \in Pids : Reuse(x)
        \/ Done /\ UNCHANGED vars

Spec == Init /\ [][Next]_vars

\* Acceptance 1: true only once the supervisor and its child are dead.
StopTruth == ~falseSuccess
\* Acceptance 2 and 3: no signal reaches a process that is not this service's.
NoWrongSignal == ~wrongSignal

=============================================================================
