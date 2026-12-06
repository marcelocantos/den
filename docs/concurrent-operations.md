# Concurrent Den operations

Updated Den processes serialize mutations using two stable advisory lock
files. The home lock is acquired first, then the Cellar lock. The latter
lives beside the canonical Cellar as `.den-Cellar-mutation.lock`; Cellar
symlink aliases share it. Neither file
is removed or replaced. The CLI takes these locks before detecting the
configuration used by its command or reading a transaction plan. It keeps
them through installation, manifest updates, link changes and rollback.

Settings, pins, tap/trust changes, self-update and service stop take only
the home lock. In particular, changing `store.prefix` or stopping a service
remains possible when the previous Cellar is inaccessible or its home
registry is damaged. Service start/restart still acquire both locks.

Prefix migration takes the home lock and then all participating store
locks in sorted canonical order, retaining them through planning, recovery,
pouring, linking and rollback. A rejected mutating migration can leave an
otherwise empty target prefix containing its stable lock file; it does
not create or select the destination Cellar before the migration journal.
Read-only migration plans do not create destination locks or promise a
coherent snapshot of other homes' activity.

The maintenance daemon takes the same locks for each cycle, not while it
sleeps. After acquiring the home lock it reads the current prefix and
settings again, so a waiting cycle does not apply an old configuration.
Package pours and cleanup also take the Cellar lock when called directly.
Recursive calls on the owning thread retain the same lock; another thread
or process must wait.

Waiting is bounded at 30 seconds per lock. A CLI that cannot acquire a lock
reports that another Den operation is busy and asks the caller to retry.
A regular maintenance cycle records a deferral and retries on its next
scheduled cycle; an explicit `daemon run --once` reports failure. A nested
Den process launched by an install script is another process, so it may
also report busy. Long-running commands can therefore delay other work.
This deliberately favors transaction safety over parallel pour throughput.
The daemon's lock waits are cancellation-aware: SIGTERM stops a waiting
daemon promptly, without needing the transaction owner to release its lock.
If prefix migration fails while preparing service stops, it restores the
services already stopped and reports any recovery failure explicitly.

Read-only commands and daemon lifecycle controls do not take transaction
locks. Read-only output is not promised to be a coherent transaction
snapshot. The separate daemon PID lock still prevents duplicate daemons.
Detached service supervisors discard inherited transaction descriptors;
ordinary executed child programs cannot retain them across exec.

The Cellar records canonical participating Den homes in its home registry.
If multiple homes have participated, cleanup refuses to remove kegs because
one home's manifests cannot establish what another home still references.
Malformed or unreadable registration data also fails closed. Registrations
do not expire automatically: an absent home may be on a disconnected disk.
There is currently no CLI for reconciling abandoned registrations.

These locks coordinate updated Den processes only. Older Den binaries,
Homebrew, direct filesystem edits and arbitrary package scripts do not
honor them. Existing unregistered users of a shared Cellar cannot be
discovered reliably from the registry. A private prefix remains the safest
deployment. The locks also do not stop a user from launching a package
after the in-use probe, and do not replace service draining or the final
in-use check.

The standing `concurrent_operations_journey` check drives the actual CLI
and Homebrew bottle provider against a gated local HTTP server. It checks
a failed upgrade followed by a waiting version switch, concurrent pours
from different homes, completed keg receipts and executables, conservative
shared-store cleanup, and a settings writer reading its predecessor's
committed configuration. The `operation_lock` C++ suite additionally
checks fork descriptor release, recursive ownership, unsafe lock-file
types and registry validation. These are controlled package fixtures, not
claims about upstream availability or compatibility with Homebrew writers.
