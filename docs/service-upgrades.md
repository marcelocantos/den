# Controlled upgrades of Den services

Den restarts only services it supervises and whose saved spec explicitly permits
upgrades. Services managed by launchd, Homebrew or another manager remain outside
this mechanism. The default is to defer. No running Colossus service is opted in
by installing this feature.

This contract is for foreground services whose supervised process owns their
shutdown, including stopping its own workers. The supervisor verifies its direct
child; it does not yet verify arbitrary surviving descendants or daemonizing
wrappers. Keep those services under their existing manager (tracked in 🎯T129).
After a supervisor crash, reconcile any orphaned service before an explicit
`services start`; automatic upgrades refuse the unclean record, but explicit
start does not yet enforce that recovery check (🎯T130).

Add an `upgrade` object to the service's existing spec under
`$DEN_HOME/services/<service>/spec.json`:

```json
{
  "upgrade": {
    "package": "my-server",
    "policy": "restart",
    "health_argv": ["/absolute/path/to/application-readiness-check"],
    "timeout_secs": 10
  }
}
```

The package association is an explicit ownership declaration. The readiness
command must check the actual application (for example a successful request),
not merely whether a PID exists. It is executed without a shell using the
service's working directory and environment. Failed probes retry within one
total deadline (1–60 seconds); hung probes and their process group are killed.
Already stopped services remain stopped. `policy: "defer"` revokes permission.

Manual upgrades, version switches and maintenance use the same transaction:
stop affected opted-in services in dependency order, recheck real open files,
change versions, start dependencies first, and require readiness. An unrelated
process holding a binary/library, or an inconclusive file inspection, still
blocks the change. A failed replacement is stopped before restoring the original
manifest, links, service specification and healthy original service. Newly staged
kegs may remain for diagnosis. Failures appear in the CLI or maintenance errors;
failed upgrades are not logged as successes.

Absolute arguments beneath a versioned keg are moved to the corresponding new
keg; stable opt paths follow the restored/selected links. Embedded paths inside
shell command strings are not rewritten. Use direct argv entries rather than
shell wrappers. The transaction currently stops services before the provider
installation, so a slow download/build can extend downtime. Automatic source
build policy remains separate. Use prefetch for a shorter window.

Stop commands use a private control FIFO. Only the owning supervisor signals and
reaps its own child; the client never signals a PID copied from a file. An old
supervisor without this channel or an unresponsive supervisor fails closed.
Stop a legacy process using its existing trusted manager/operator procedure and
start it again with the new Den before enabling upgrade restarts. A frozen
supervisor is reported as a failed stop; Den does not guess which PID to kill. An unlocked but nonempty supervisor PID file also fails closed,
even when its child PID is absent or dead: a crash may have happened between
forking a child and publishing that child's PID. Den preserves these records for
operator recovery instead of declaring that service stopped.

Rollback covers package selection and processes, **not application data or schema
migrations**. Stateful services need a compatible application-level migration and
backup policy. A new process can begin using a keg after inspection: this is not
an OS-wide execution barrier. Upgrade predictions do not change this contract.

`verify-service-upgrades.py` runs a compiled service through the actual CLI:
default refusal, unmanaged-process and malformed-spec refusal, other-file-user refusal, successful upgrade with delayed
readiness, broken replacement rollback, bounded probe timeout, version switching,
and a planted unrelated PID. The C++ service transaction test runs the real
maintenance upgrade pass and `apply_daemon_upgrade` with the Homebrew provider
and actual service processes, including an opted-in service holding a dependency
file and an unrelated holder that must veto the change. Admission and
transaction selection share the refreshed index dependency closure; it uses local preinstalled fixture kegs rather
than upstream metadata or network downloads.
