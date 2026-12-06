# Maintenance and shell startup

`den set daemon.interval_secs 3600` stores a JSON integer, including on its
first use or when repairing a string written by an older Den. The interval
must be a positive unsigned 64-bit decimal integer. Zero, signs, whitespace,
fractions, suffixes and overflow are rejected without changing the config.
The daemon logs the effective interval before waiting for its next cycle.

The maintenance daemon keeps a stable, exclusive lock on `daemon.pid`.
A competing invocation fails without altering the running daemon's PID.
Normal shutdown clears the PID while holding the lock, then closes it; the
empty file remains deliberately. Its existence alone does not mean a daemon
is running. Use `den daemon status`. Do not delete the file while a daemon
may be running, since that would separate the filename from its locked inode.
An abrupt process death releases the kernel lock; the next daemon replaces
the stale PID after acquiring it. This does not coordinate with old Den
binaries that still unlink the PID file during shutdown.

Shell initialization now restores an inherited `DEN_ENV` after login PATH
setup. `DEN_ENV` remains an encoded filesystem slug. With no argument,
`den shell-env` restores that inherited identity; if none exists it selects
the globally active environment. `den shell-env default` explicitly selects
the globally active environment. Explicit environment arguments are paths
or literal bare names, not encoded slugs. To reapply the exported environment,
use `eval "$(den shell-env)"` without passing `$DEN_ENV` as an argument.

The init script registers a pre-prompt repair hook in bash/zsh (and the
`fish_prompt` event in fish). If later startup code prepends PATH, the next
prompt restores the selected Den environment's precedence. Existing user
prompt hooks remain registered. Bash's string and array `PROMPT_COMMAND`
forms are preserved. Reinitialization does not add duplicate hooks, and
repeated activation deduplicates search paths. `den env use` still selects
the requested environment; the hook follows that selection. Den has no
deactivation command.

Initialization and repair use the running executable's location, including
installations where `DEN_INSTALL_DIR` is separate from `DEN_HOME`.

This preserves `VIRTUAL_ENV` and other activation state, but Den's selected
executables take precedence over an overlapping virtualenv command. A
noninteractive shell has no prompt hook: put `den init` after any PATH setup
that should precede Den, or explicitly reapply `den shell-env` afterwards.

The `operational_journey` CTest drives the real CLI, resident and competing
daemon processes, and interactive bash/zsh login shells in an isolated home.
It checks the PID bytes and lock inode, normal stop, fresh/inherited ROOT and
nested named environments, existing prompt hooks, virtualenv state, repeated
activation, and refusal of malformed inherited slugs. Fish runtime coverage
requires a fish installation and is not supplied by this journey.
