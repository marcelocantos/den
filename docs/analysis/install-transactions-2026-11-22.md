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

den is one C++23 binary (`src/main.cpp`, all logic in `den_lib`). Every
command is a short-lived process that reads and writes files under three
roots; there is no server process between them except the optional daemon
(`den daemon run`, `src/daemon/daemon.cpp:947`), which is itself just
another writer of the same files on a timer.

The three roots (`src/core/config.cpp:139-172`):

| Root | Default | Shared by | Holds |
|---|---|---|---|
| `DEN_HOME` | `~/.den` | the CLI and the daemon of one user | `manifests/<slug>/manifest.json` (+ `.lock`), `envs/<slug>/` link trees, `envs/ROOT/.den/prefix-links/<name>` (the root link ledger) and `prefix-linked/<name>` (the linked version), `active_env`, `config.json`, `trust/degraded_installs.json` (+ lock), `daemon.json`/state, `caskroom/<token>/<version>/` (stage + `DEN_CASK_RECEIPT`), `services/<name>/` (`sup.pid`, `svc.pid`, state, log), `cache/` (bottle archives, `tmp-extract-*`, build trees) |
| prefix | `DEN_HOME/prefix`; or `store.prefix` / `DEN_PREFIX`, which may be `/opt/homebrew` | every `DEN_HOME` that names it, and Homebrew when it is `/opt/homebrew` | `Cellar/<name>/<version>/` kegs (with `DEN_RECEIPT.json` and, while pouring, `.den-pour-incomplete`), `opt/<name>` links, `bin`, `lib`, `share`, … links of the root environment |
| appdir | `/Applications` (macOS) | everything on the machine | `.app` bundles of casks, `.den-staging-XXXXXX/` and `.den-rollback-XXXXXX/` swap directories |

Long-lived tasks: the daemon's maintenance cycle (index refresh, prefetch,
and with `daemon.auto_upgrade` an upgrade pass that calls the same
`apply_version_changes` as `den upgrade`, `daemon.cpp:849`), and service
supervisors (double-forked grandchildren, `src/supervisor/supervisor.cpp:368`).
Everything else runs to completion inside one CLI invocation.

The persisted formats are JSON files written by "write a temporary file,
then `rename` it over the final name", plain one-line text files written in
place (`active_env` is renamed; `prefix-linked/<name>` and
`envs/<slug>/.den/linked/<name>` are truncated and rewritten in place), tab
separated ledgers (renamed), symlinks (created directly, or created beside
the final name and renamed over it), and whole directory trees (kegs, app
bundles) moved by one `rename`.

Synchronisation that exists:

- `with_manifest` (`src/env/manifest_impl.h:23-41`): an exclusive `flock`
  on `manifests/<slug>/.lock` around one read-modify-write of that one
  manifest. Nothing else takes it.
- The trust ledger lock (`src/trust/degraded_installs.cpp:140,159,198,244,262`).
- The daemon's pid-file `flock` (`daemon.cpp:958`), which only stops a
  second daemon; CLI commands never look at it.
- The supervisor's `flock` on `sup.pid` (`supervisor.cpp:395`) and the
  Portable Ruby / bundle locks (`src/ruby/portable_ruby.cpp:60`,
  `src/ruby/bundle.cpp:55`).

Nothing serialises pours, materialise, cleanup, cask swaps, settings
writes or self-update against each other. Nothing calls `fsync`,
`F_FULLFSYNC` or syncs a directory anywhere in `src/` (`grep -rn
"fsync\|F_FULLFSYNC\|F_BARRIERFSYNC" src` is empty).

Recovery that exists: the `.den-pour-incomplete` marker (hunt fix #5) makes
a keg renamed into the Cellar but not yet relocated look not installed, and
the next pour of that keg removes it (`src/provider/homebrew_provider.cpp:119-130`,
`src/build/source_build.cpp:425-431`). Cask installs recover a backup only
from the legacy fixed-name directory `.den-backup-<token>-<version>`
(`src/cask/cask.cpp:1123-1132`). There is no journal, no intent record and
no recovery pass at startup; a crashed command is repaired, if at all, by
the next command that happens to touch the same files.

## 2. The on-disk state machine

Each row is one effect on disk, in program order, with the step name the
TLA+ model uses. "Visible" means a user, a shell, a dependent binary or
another den process can observe it. Line numbers are on `dc19a44`.

### 2.1 Pour one keg (`install_one`, `src/provider/homebrew_provider.cpp:106-330`)

Called for every formula in the resolved install order
(`HomebrewProvider::install`, `:459-475`), and from `den upgrade` and the
daemon through `apply_version_changes`.

| Step | Effect | Where | Visible |
|---|---|---|---|
| P0 | if `Cellar/<n>/<v>/.den-pour-incomplete` exists: `remove_all(Cellar/<n>/<v>)` | `:123-129` | yes: keg disappears |
| P1 | if `Cellar/<n>/<v>` is a directory with no marker: treat as installed, `ensure_prefix_opt_link`, return false | `:132-139`, `store.cpp:53-61` | opt link may move |
| P2 | download to `cache/archives/<sha>.download`, verify, `rename` to `<sha>.<ext>` | `fetch.cpp:26-48` | no |
| P3 | `remove_all(cache/tmp-extract-<n>-<v>)`; `create_directories` it | `:227-230` | no (but shared by every process of this `DEN_HOME`) |
| P4 | `extract_archive` into it | `:238` | no |
| P5 | if `Cellar/<n>/<v>` exists (any kind): `remove_all` it | `:264-266` | yes |
| P6 | `create_directories(Cellar/<n>)` | `:268` | no |
| P7 | create `<tmp>/<n>/<v>/.den-pour-incomplete` | `:277`, `store.cpp:42-51` | no |
| P8 | `rename(<tmp>/<n>/<v>, Cellar/<n>/<v>)` (fails if the target is a non-empty directory) | `:279` | yes: an *incomplete* keg |
| P9 | relocate in place: each changed file written to `<file>.tmp`, renamed over it; Mach-O rewrites with `install_name_tool`, ad-hoc `codesign` | `:297`, `relocate.cpp:43-63` | yes, file by file |
| P10 | `remove_all(tmp)` | `:309` | no |
| P11 | write `DEN_RECEIPT.json.tmp`, `rename` to `DEN_RECEIPT.json`, then remove the marker | `:314`, `store.cpp:253-276` | yes: keg becomes installed and den-owned |
| P12 | degraded/refused trust ledger record or clear (locked, `tmp.<pid>` + rename) | `:318-323`, `degraded_installs.cpp:61-88` | `den doctor` |
| P13 | `opt/<n>`: create, or repoint from an older den keg by `symlink(opt/.<n>.den-tmp)` + `rename` | `:327`, `link.cpp:291-376` | yes: shebangs and opt-linked dylibs now use the new keg |

On a relocation exception the keg and `tmp` are removed (`:298-305`). The
source-build path (`source_build.cpp:425-472`, `:674`) and the URL-formula
path (`url_formula.cpp:1145-1164`) follow the same marker protocol; the
source build creates `Cellar/<n>/<v>` and then the marker
(`create_directories(dest); mark_pour_incomplete(dest)`), so for one
system call an empty keg directory without a marker exists.

### 2.2 Version change transaction (`apply_version_changes`, `src/env/version_change.cpp:364-602`)

Used by `den install` (`src/cli/install.cpp:145-228`), `den upgrade`,
`den use` (with `install = false`) and the daemon.

| Step | Effect | Where |
|---|---|---|
| T0 | in memory: snapshot every `opt/*` link text; per change, whether the target keg existed (`keg_existed`) | `:406-414`, `:230-249` |
| T1 | pour every change and its dependency closure (2.1), including P13, so opt links move forward now | `:416-444` |
| T1x | on an exception: restore all opt links, `undo_pour` every snapshot whose keg did not exist at T0, rethrow | `:420-428`, `:254-291` |
| T2 | linkage check; failing changes' opt links are restored | `:449-499` |
| T3 | `with_manifest`: lock, read, write `manifest.json.tmp`, `rename` | `:501-521`, `manifest.cpp:199-233` |
| T4 | `materialise_checked` of the active env, then of every descendant env (2.3) | `:523` |
| T5 | for conflicted changes: manifest written back to `from` (T3 again), materialise again, opt links restored, `undo_pour` | `:570-600` |

`undo_pour` removes a keg when it did not exist at T0 and has a den receipt
(`:254-291`); it does not know which process poured it.

### 2.3 Materialise the root environment (`materialise_root`, `src/env/environment.cpp:330-459`)

No lock. Reads every manifest in the inheritance chain once at the start
(`:333-334`), then for each package in that snapshot:

| Step | Effect | Where |
|---|---|---|
| M1 | conflict check of the new version against the prefix (nothing written) | `:420-428` |
| M2 | `unlink_from_prefix(old)`: remove each link named in `prefix-links/<n>` that still points where the ledger says, prune empty dirs, remove the ledger file, remove `prefix-linked/<n>` | `:429`, `prefix_link.cpp:407-449` |
| M3 | `link_into_prefix(new)`: plan, then `mkdir`/`symlink`/replace one entry at a time; only at the end write `prefix-links/<n>%tmp` and rename it to `prefix-links/<n>` | `:432`, `prefix_link.cpp:313-369` |
| M4 | `opt/<n>` (P13 logic) | `:440` |
| M5 | `prefix-linked/<n>` truncated and rewritten in place with the version | `:441`, `prefix_link.cpp:461-468` |
| M6 | post-install link steps | `:442` |
| M7 | for every ledger name not in the snapshot: M2 | `:448-454` |

Between M2 and the end of M3 the package's commands are missing from
`<prefix>/bin`. Named environments (`materialise_one`, `:461-628`) do the
same with `unlink_package`/`link_package` and `envs/<slug>/.den/linked/<n>`
(also rewritten in place, `link.cpp:396-412`), and have no ledger.

### 2.4 Uninstall (`uninstall_packages`, `src/cli/install.cpp:315-365`)

| Step | Effect | Where |
|---|---|---|
| U1 | inside the manifest lock: `provider.uninstall` (a formula: nothing; a cask: 2.6's uninstall, which deletes the `.app`), unpin, erase the entry | `:323-342`, `homebrew_provider.cpp:479-493` |
| U2 | manifest rename (T3) | `manifest_impl.h:35` |
| U3 | materialise (M7 removes the links) | `:344` |
| U4 | `opt/<n>` handed to another referenced den keg or removed | `:350-363`, `store.cpp:631-723` |

The keg stays until `den cleanup` (`store.cpp:538-629`), which computes
"referenced" from every manifest once, then `remove_all`s each unreferenced
den-owned keg and fixes `opt/<n>`.

### 2.5 Cask install and rollback (`install_cask`, `src/cask/cask.cpp:699-1257`)

| Step | Effect | Where |
|---|---|---|
| C1 | `remove_all(caskroom/<t>/<v>)`, recreate | `:801-802` |
| C2 | download (cache, renamed) or use a local file | `:807-821` |
| C3 | stage into `caskroom/<t>/<v>/stage` | `:825`, `:315-382` |
| C4 | `mkdtemp(<appdir>/.den-staging-XXXXXX)`; `ditto` each `.app` into it; quarantine, codesign checks | `:881-886` |
| C5 | plan binary links, wrapper scripts, fonts (files written under the stage) | `:930-1068` |
| C6 | upgrade only: run the old version's stop stanza (quit, signal, launchctl) | `:1085-1094` |
| C7 | per app: if `<appdir>/<App>.app` exists, `mkdtemp(<appdir>/.den-rollback-XXXXXX)` and `rename` the old app into it; then `rename` the staged app to `<appdir>/<App>.app` | `:1174-1180`, `:1114-1134` |
| C8 | per binary: remove the old link, `symlink` the new one | `:1181-1192` |
| C9 | per font: back up as C7, copy to `.den-tmp-<font>`, rename | `:1193-1206` |
| C10 | write `DEN_CASK_RECEIPT.tmp`, rename; `record_settings_cask` (read `config.json`, write `config.json.tmp`, rename) | `:1214-1215`, `:115-164`, `:407-412` |
| C11 | commit: `remove_all` the rollback and staging dirs; remove the old version's apps not reused, old links, old `caskroom/<t>/<old>` | `:1222-1251` |
| CR | on an exception in C7-C10: fonts and apps restored from the backups (`remove_all(dest)`, `rename(backup, dest)`), links restored, `caskroom/<t>/<v>` removed | `:1136-1170` |

The only recovery of an interrupted C7 is the legacy fixed name
`<appdir>/.den-backup-<token>-<version>/` (`:1112`, `:1123-1131`). The
`.den-rollback-XXXXXX` directories that the current code writes are found
by nothing after the process that made them is gone.

### 2.6 Self-update (`apply_update` / `install_update_tarball`, `src/selfupdate/selfupdate.cpp:344-418`, `:463-527`)

| Step | Effect | Where |
|---|---|---|
| S1 | download into memory, verify SHA-256 | `:352-379` |
| S2 | `mkdtemp($TMPDIR/den-self-update.XXXXXX)`, write the tarball | `:381-397` |
| S3 | `mkdtemp(den-self-update-x.XXXXXX)`, extract | `:464-481` |
| S4 | `chmod 0755` the new binary | `:495-498` |
| S5 | `rename(new, exe)`; across filesystems: `copy_file` to `exe.new.<pid>`, `rename` over `exe` | `:508-523` |
| S6 | `share/den/known_hashes.json.new` copied, renamed over `known_hashes.json` | `:525`, `:135-167` |
| S7 | `share/den/installed-tag.new` written, renamed | `:404`, `:169-198` |

### 2.7 Small state files

| File | Writer | Method | Lock |
|---|---|---|---|
| `config.json` | `save_json_atomic` (`settings.cpp:209-256`); callers `set_setting`, `tap add/remove`, cask record/erase, migrate | `config.json.tmp` (fixed name), `O_TRUNC`, `rename` | none |
| `manifests/<slug>/manifest.json` | `write_manifest` (`manifest.cpp:199-233`) | `manifest.json.tmp` (fixed), `rename` | `with_manifest` callers only; `den env create` (`cli.cpp:1123`) writes without it |
| `trust/degraded_installs.json` | `write_ledger` (`degraded_installs.cpp:61-88`) | `tmp.<pid>`, `rename` | ledger lock |
| `active_env` | `set_active_env` (`environment.cpp:794-816`) | `active_env.tmp` (fixed), `rename` | none |
| `envs/ROOT/.den/prefix-links/<n>` | `write_ledger` (`prefix_link.cpp:50-70`) | `<n>%tmp` (fixed), `rename` | none |
| `envs/ROOT/.den/prefix-linked/<n>`, `envs/<slug>/.den/linked/<n>` | in place, `O_TRUNC` | none | none |
| daemon state | `write_daemon_state` (`daemon.cpp:328`) | temp + rename (hunt fix #9) | none against the CLI |
| `services/<n>/sup.pid` | supervisor: `open` without `O_TRUNC`, `flock`, `ftruncate`, `write` (`supervisor.cpp:389-406`) | in place | the `flock` itself |

## 3. Invariants

"Model" means `docs/analysis/install-transactions-2026-11-22/*.tla`, checked
by TLC to the bound stated in section 4; "harness" means the crash and race
runs on the real code (section 4.3). A status of "violated" cites the run
that shows it.

| # | Invariant (checkable) | Maintained by | How it breaks | Status |
|---|---|---|---|---|
| I1 | A keg directory that `is_installed` accepts (no `.den-pour-incomplete`) has every file, relocated, and a den receipt | the marker protocol: marker before P8, removed after P11 (`homebrew_provider.cpp:277-314`, `store.cpp:37-61`) | `remove_all` of a keg can delete the marker before the other entries: P0 `:126`, P5 `:265`, the relocation catch `:302`, `undo_pour` `version_change.cpp:279`, `cleanup_kegs` `store.cpp:584`; a crash, or a reader, in between sees a marker-less part keg. Two processes of one `DEN_HOME` share `cache/tmp-extract-<n>-<v>` (`:227`): one renames the other's freshly re-extracted, unmarked tree into the Cellar. The source build creates the keg directory before its marker (`source_build.cpp:673-674`). Power loss can persist the marker's unlink before the files' data | violated: model `txn-crash-upgrade-falsekeg-current`, `txn-double-upgrade-falsekeg-current`, `txn-upgrade-cleanup-falsekeg-current`; harness (4.3) |
| I2 | Every link den made in the prefix is in that package's ledger `prefix-links/<n>`, so uninstall and upgrade remove it | `link_into_prefix` writes the ledger after linking (`prefix_link.cpp:331-366`) | a crash between the first `symlink` and `write_ledger` leaves links outside the ledger; the next pass plans "already linked to this exact file" and skips them without recording them (`:198-199`), so they stay after uninstall | violated: model `txn-crash-upgrade-recovers-current` (`NoOrphanLink`); harness |
| I3 | When no den command is running, the version each manifest names is the version linked in its env (links, ledger, version record) | `apply_version_changes` writes the manifest then materialises (`version_change.cpp:501-523`) | a crash between T3 and the end of T4; a concurrent materialise that read the manifests before T3 and links after T4 (`environment.cpp:333` reads once, `:382` per package) | violated: model `txn-crash-upgrade-atomic-current`, `txn-upgrade-mat-current`; heals at the next materialise except for I2 |
| I4 | A keg a manifest names exists and is whole | nothing removes a referenced keg: cleanup checks references (`store.cpp:542-566`), `undo_pour` checks `keg_existed` | cleanup computes references once, before a concurrent install writes its manifest, and deletes the keg that install just poured; a second pour's P5 deletes the first pour's finished keg; a failed second pour's `undo_pour` deletes the keg the first one poured (it did not exist at the second one's T0) | violated: model `txn-upgrade-cleanup-current`, `txn-double-upgrade-current`, `txn-double-upgrade-ptmp-current`; harness R1, R4, R5 |
| I5 | `opt/<n>` points at the version the manifest uses | P13, M4, U4, the T1x/T2/T5 restores | P13 moves it before the manifest switches; after a crash there, `ensure_prefix_opt_link` never moves a den link backwards (`link.cpp:360`), and a rerun whose linkage check fails snapshots the moved link as "before" and leaves it | violated: model `txn-crash-linkfail-recovers-current` |
| I6 | A finished `den uninstall` is not undone by an upgrade that started before it | nothing | T3 writes `bucket[name] = to` without checking the package is still there (`version_change.cpp:508`); the daemon's pending list is computed before the pass | violated: model `txn-upgrade-uninstall-current`; harness R3 |
| I7 | While no den command runs, every cask app den manages exists at its path (old or new version) | the swap only touches live state after staging (`cask.cpp:1096-1219`) | a crash between `rename(dest, backup)` and `rename(staged, dest)` (`:1120`, `:1178`), or in the rollback between `remove_all(dest)` and `rename(backup, dest)` (`:1140-1143`) | violated: model `cask-apppresent-current`; harness cask sweep |
| I8 | Every copy den moves aside (rollback backup, staging) is removed or restored by a later run | the commit and rollback paths of the same process | the backup and staging directories have random names (`mkdtemp`, `:748-756`) and nothing records them; recovery looks only for the legacy fixed name (`:1123-1131`); a rerun that finds the new version recorded returns early (`:736-743`) | violated: model `cask-recovers-current`; harness cask sweep |
| I9 | A `config.json` read-modify-write neither loses a concurrent update nor publishes another writer's bytes | nothing (no lock; fixed `config.json.tmp`) | two writers (`den config set`, `den tap add`, a cask install recording its version, `settings.cpp:209-256`, `cask.cpp:407-418`) interleave | violated: harness R6 (lost update); torn file by argument |
| I10 | Writers of one manifest serialise | `with_manifest`'s `flock` (`manifest_impl.h:23-41`) | `den env create` writes without it (`cli.cpp:1123`), harmlessly (a new env) | holds by argument |
| I11 | Trust-ledger updates serialise and a reported accept is on disk | the ledger lock and the hunt fix #4 | power loss (I12) | holds by argument for crashes |
| I12 | A state file is never empty or torn after a power loss, and a reported update survives it | nothing: no `fsync` anywhere in `src/` | write-back may persist a rename before the data it names | violated in the model under that assumption (`dur-*-current`); platform-dependent, not tested on hardware |
| I13 | `stop_service` signals only this service's supervisor or child, and returns true only once both are dead | the `flock` on `sup.pid` as a liveness check (`supervisor.cpp:651`) | the supervisor dies and its pid is reused between the lock check and `kill` (`:651`-`:666`), or during the poll loop before the SIGKILL (`:673-691`); a legacy child holds the `flock`, so a dead legacy supervisor's reused pid is signalled | first half holds (`sup-*-stoptruth-current`); second violated (`sup-new-nowrongsignal-current`, `sup-legacy-nowrongsignal-current`) |
| I14 | After a crash in self-update the den binary is the old or the new one, whole | one `rename` onto the binary (`selfupdate.cpp:508-523`) | power loss (I12): the renamed file's data may not be on disk | holds for crashes by argument (one atomic step); violated for power loss in the model |
| I15 | After self-update the binary, `share/den/known_hashes.json` and `installed-tag` come from one release | nothing | a crash after S5 and before S6/S7 (`:525`, `:404`) leaves the new binary with the old replica | violated by argument (no reproduction run) |
| I16 | `apply_version_changes` removes only kegs it poured | `keg_existed` at T0 (`version_change.cpp:236`, `:255`) | another process pours the keg after T0 | violated: model `txn-double-upgrade-ptmp-current` |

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
