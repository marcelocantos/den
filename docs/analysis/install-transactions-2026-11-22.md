# den install transactions: crash consistency and concurrency (2026-11-22)

Status: complete for the scope in section 9.

Base: branch `filler/analysis-2026-11-22`, cut from `filler/fix-hunt-findings`
at `dc19a44` (the reviewed hunt fixes, not yet on `master`).

Question: after a crash or a kill at any instant during install, upgrade,
uninstall, cask install and rollback, or self-update, is the installation
always either the old state or the new state, never a mixture, and can two
concurrent den commands corrupt it? And the designs for 🎯T94 (supervisor
identity for service stop), 🎯T103 (concurrent pours of one keg) and 🎯T104
(power-loss durability for settings, manifests and the trust ledger).

## Answer

**Old state or new state after a crash: no.** Killing den before each of
its file-system mutations in turn (real code, section 4.4): `den upgrade`
is left neither old nor new at 16 of 45 points, `den uninstall` at 7 of 10,
a cask upgrade at 16 of 48; at one cask point the app is missing from the
appdir. A window like this is expected with a link farm; what matters is
that nothing closes it. Running the same command again leaves 13 of the
upgrade points broken (the rerun finds nothing to upgrade and never
relinks, D1), all 7 uninstall points (D12) and 16 cask points (15 of them
with whole app copies stranded in hidden directories, D8). A second crash during the retry's cleanup of an unfinished
keg makes den accept an empty keg as installed and exit 0 over it (D2),
which is hunt finding #5 coming back through its own fix. Self-update
swaps the binary with one `rename`, so a crash leaves the old or the new
binary. It is not atomic with the trust replica and tag record (I15). No
write in den is synced, so what survives a power cut is undefined (D13,
🎯T104).

**Two concurrent den commands: yes, they corrupt it.** Reproduced on the
real code, and in every case at least one command reported success over
the damage: `den cleanup` deletes the keg a running upgrade just poured (D3);
two upgrades of one formula (the daemon and the user) delete each other's
kegs (D4, 🎯T103, wider than recorded); an upgrade undoes a finished
uninstall (D5); a concurrent materialise reverts an upgrade's links (D6);
two `den config set` lose `trust.unattended = refuse` (D9). The only lock
covering this ground is the per-manifest one, and it covers one manifest
read-modify-write.

**Designs.** 🎯T94 (6.1), 🎯T103 (6.2) and 🎯T104 (6.3) rest on one store
transaction (6.0): a store lock in the prefix, re-planning under it, an
intent record finished by the next command, deletion by rename, ledger
adoption, opt links moved at commit. Each is the `fixed` branch of a model
and holds there to the stated bound, for every property the current code
violates (section 4.3). One property no design here gives: a running
command still shows a mixture until it finishes or the next den command
repairs it, because the root env links file by file into a shared prefix.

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
writes or self-update against each other. The only sync in `src/` is the
daemon-state writer's `fsync` of its temporary file before the rename
(`daemon.cpp:453`, hunt fix #9); nothing uses `F_FULLFSYNC` or syncs a
directory (`grep -rn "fsync\|F_FULLFSYNC\|F_BARRIERFSYNC" src`).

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
| daemon state | `write_daemon_state` (`daemon.cpp:328`) | fixed `.tmp`, `fsync`, rename (hunt fix #9) | none against the CLI |
| `services/<n>/sup.pid` | supervisor: `open` without `O_TRUNC`, `flock`, `ftruncate`, `write` (`supervisor.cpp:389-406`) | in place | the `flock` itself |

## 3. Invariants

"Model" means `docs/analysis/install-transactions-2026-11-22/*.tla`, checked
by TLC to the bound stated in section 4; "harness" means the crash and race
runs on the real code (section 4.4). A status of "violated" cites the run
that shows it.

| # | Invariant (checkable) | Maintained by | How it breaks | Status |
|---|---|---|---|---|
| I1 | A keg directory that `is_installed` accepts (no `.den-pour-incomplete`) has every file, relocated, and a den receipt | the marker protocol: marker before P8, removed after P11 (`homebrew_provider.cpp:277-314`, `store.cpp:37-61`) | `remove_all` of a keg can delete the marker before the other entries: P0 `:126`, P5 `:265`, the relocation catch `:302`, `undo_pour` `version_change.cpp:279`, `cleanup_kegs` `store.cpp:584`; a crash, or a reader, in between sees a marker-less part keg. Two processes of one `DEN_HOME` share `cache/tmp-extract-<n>-<v>` (`:227`): one renames the other's freshly re-extracted, unmarked tree into the Cellar. The source build creates the keg directory before its marker (`source_build.cpp:673-674`). Power loss can persist the marker's unlink before the files' data | violated: model `txn-crash-upgrade-falsekeg-current`, `txn-double-upgrade-falsekeg-current`, `txn-upgrade-cleanup-falsekeg-current`; harness: crash sweep, double crash in P0 and `den cleanup` |
| I2 | Every link den made in the prefix is in that package's ledger `prefix-links/<n>`, so uninstall and upgrade remove it | `link_into_prefix` writes the ledger after linking (`prefix_link.cpp:331-366`) | a crash between the first `symlink` and `write_ledger` leaves links outside the ledger; the next pass plans "already linked to this exact file" and skips them without recording them (`:198-199`), so they stay after uninstall | violated: model `txn-crash-upgrade-orphan-current`, and by two concurrent materialises overwriting each other's ledger, `txn-upgrade-mat-current`; harness R7 |
| I3 | When no den command is running, the version each manifest names is the version linked in its env (links, ledger, version record) | `apply_version_changes` writes the manifest then materialises (`version_change.cpp:501-523`) | a crash between T3 and the end of T4; a concurrent materialise that read the manifests before T3 and links after T4 (`environment.cpp:333` reads once, `:382` per package) | violated: model `txn-crash-upgrade-atomic-current`, `txn-upgrade-mat-revert-current`; harness R2 and the upgrade crash sweep; heals at the next materialise except for I2, but see I17 |
| I4 | A keg a manifest names exists and is whole | nothing removes a referenced keg: cleanup checks references (`store.cpp:542-566`), `undo_pour` checks `keg_existed` | cleanup computes references once, before a concurrent install writes its manifest, and deletes the keg that install just poured; a second pour's P5 deletes the first pour's finished keg; a failed second pour's `undo_pour` deletes the keg the first one poured (it did not exist at the second one's T0) | violated: model `txn-upgrade-cleanup-current`, `txn-double-upgrade-current`, `txn-double-upgrade-ptmp-current`; harness R1, R4, R5 |
| I5 | `opt/<n>` points at the version the manifest uses | P13, M4, U4, the T1x/T2/T5 restores | U4 runs only for names the current invocation removed (`install.cpp:350-363`); P13 moves it before the manifest switches; after a crash there, `ensure_prefix_opt_link` never moves a den link backwards (`link.cpp:360`), and a rerun whose linkage check fails snapshots the moved link as "before" and leaves it | violated: model `txn-crash-linkfail-recovers-current`; after an interrupted uninstall, harness R8 and the uninstall sweep (`opt/<n>` never released) |
| I6 | A finished `den uninstall` is not undone by an upgrade that started before it | nothing | T3 writes `bucket[name] = to` without checking the package is still there (`version_change.cpp:508`); the daemon's pending list is computed before the pass | violated: model `txn-upgrade-uninstall-current`; harness R3 |
| I7 | While no den command runs, every cask app den manages exists at its path (old or new version) | the swap only touches live state after staging (`cask.cpp:1096-1219`) | a crash between `rename(dest, backup)` and `rename(staged, dest)` (`:1120`, `:1178`), or in the rollback between `remove_all(dest)` and `rename(backup, dest)` (`:1140-1143`) | violated: model `cask-apppresent-current`; harness cask sweep |
| I8 | Every copy den moves aside (rollback backup, staging) is removed or restored by a later run | the commit and rollback paths of the same process | the backup and staging directories have random names (`mkdtemp`, `:748-756`) and nothing records them; recovery looks only for the legacy fixed name (`:1123-1131`); a rerun that finds the new version recorded returns early (`:736-743`) | violated: model `cask-recovers-current`; harness cask sweep |
| I9 | A `config.json` read-modify-write neither loses a concurrent update nor publishes another writer's bytes | nothing (no lock; fixed `config.json.tmp`) | two writers (`den config set`, `den tap add`, a cask install recording its version, `settings.cpp:209-256`, `cask.cpp:407-418`) interleave | violated: harness R6 (lost update); torn file by argument |
| I10 | Writers of one manifest serialise | `with_manifest`'s `flock` (`manifest_impl.h:23-41`) | `den env create` writes without it (`cli.cpp:1123`), harmlessly (a new env) | holds by argument |
| I11 | Trust-ledger updates serialise and a reported accept is on disk | the ledger lock and the hunt fix #4 | power loss (I12) | holds by argument for crashes |
| I12 | A state file is never empty or torn after a power loss, and a reported update survives it | nothing, except the daemon state's plain `fsync` of its temp file (`daemon.cpp:453`) | write-back may persist a rename before the data it names | violated in the model under that assumption (`dur-*-current`); platform-dependent, not tested on hardware |
| I13 | `stop_service` signals only this service's supervisor or child, and returns true only once both are dead | the `flock` on `sup.pid` as a liveness check (`supervisor.cpp:651`) | the supervisor dies and its pid is reused between the lock check and `kill` (`:651`-`:666`), or during the poll loop before the SIGKILL (`:673-691`); a legacy child holds the `flock`, so a dead legacy supervisor's reused pid is signalled | first half holds (`sup-*-stoptruth-current`); second violated (`sup-new-nowrongsignal-current`, `sup-legacy-nowrongsignal-current`) |
| I14 | After a crash in self-update the den binary is the old or the new one, whole | one `rename` onto the binary (`selfupdate.cpp:508-523`) | power loss (I12): the renamed file's data may not be on disk | holds for crashes by argument (one atomic step); violated for power loss in the model |
| I15 | After self-update the binary, `share/den/known_hashes.json` and `installed-tag` come from one release | nothing | a crash after S5 and before S6/S7 (`:525`, `:404`) leaves the new binary with the old replica | violated by argument (no reproduction run) |
| I16 | `apply_version_changes` removes only kegs it poured | `keg_existed` at T0 (`version_change.cpp:236`, `:255`) | another process pours the keg after T0 | violated: model `txn-double-upgrade-ptmp-current`; harness R4 |
| I17 | Running an interrupted command again leaves the installation old or new | nothing explicit: each command is meant to be idempotent | `den upgrade` selects work from the manifest, which the interrupted run already moved (`install.cpp:398-430`), so the rerun skips materialise; uninstall's rerun skips U4; a cask rerun returns at "already installed" before cleaning up | violated: harness crash sweeps (13 of 45 upgrade points, 7 of 10 uninstall, 16 of 48 cask); model `txn-crash-upgrade-rerun-current`, `txn-crash-uninstall-recovers-current`, `cask-recovers-current` |

## 4. The TLA+ models and what TLC found

Files (all under `docs/analysis/install-transactions-2026-11-22/`):
`InstallTxn.tla` (pour, version change, root materialise, uninstall,
cleanup), `Supervisor.tla` (🎯T94), `Durability.tla` (🎯T104),
`CaskSwap.tla` (cask swap), `run_tlc.py` (every check, one property per
run), `trace.py` (prints a counterexample one step per line),
`results/` (the `.cfg`, the TLC log of every run, and `summary.txt`).
TLC 2.19, two workers, `-deadlock` off for `InstallTxn` (quiescent states
stutter on purpose).

### 4.1 What is modelled, and the bound

`InstallTxn`: one package with versions 1 and 2, two linked files, one
environment (the root env), and one or two den processes. Each process
runs one command (upgrade to 2, uninstall, cleanup, or a bare materialise)
step by step, with a step per effect in section 2: P0, P1, P3-P13, T1x,
T2 (scenario `crash_linkfail` only), T3, M1-M5 and M7, U2-U4, cleanup's
read, removals and opt hand-off. `remove_all` of a keg deletes one entry
per step in any order. Any process may crash before any step
(`MaxCrashes` 0 to 2) and be run again (`MaxRestarts` 0 to 2). Not
modelled: downloads, hashes and trust, conflicts with foreign files,
named environments, more than one package (so no dependency closure and
no revision-bumped dependents), Homebrew writing the shared Cellar.

The visible installation "is version v" (`Consistent(v)`) when the manifest
names v, keg v is whole, both links and both ledger entries name v, the
version record says v and `opt/<n>` points at v; "not installed" is all of
those empty. Properties:

| Property | Statement |
|---|---|
| `Atomic` | every quiescent state, including just after a crash, is the old or the new installation |
| `Recovers` | once every crashed command has been run again to the end, the installation is the old or the new one |
| `NoFalseKeg` | at every instant, a keg `is_installed` accepts is whole |
| `NoOrphanLink` | once crashed commands have been rerun, no prefix link is missing from the ledger |
| `UpgradeHolds` | if an upgrade reported success (and nothing uninstalled), the end state is version 2 |
| `UninstallSticks` | a finished uninstall leaves the package uninstalled |
| `LinksMatchManifest` | after a successful upgrade, every link serves the version the manifest names |

`Supervisor`: two pids (supervisor, child), each of which can die at any
instant and be handed to an unrelated process (at most two reuses), with
the stop command's polls bounded at two. `Durability`: one state-file
replace and one keg commit, with write-back free to persist pieces of data
and directory changes at any time, and a power loss at any instant.
`CaskSwap`: one app upgraded, up to two crashes and two reruns.

All runs are exhaustive for their bound; the largest explores about 12,600
distinct states and every run takes seconds.

### 4.2 Counterexamples, mapped to code

`python3 trace.py <run>` prints each trace; the step names are section 2's.

**`txn-crash-upgrade-atomic-current`** (and `-fixed`): `den upgrade` is
killed between M2 and M3: P0-P13, T3 (manifest says 2), M2 removes the
version-1 links (`prefix_link.cpp:413-427`) and the ledger and version
record (`:445-446`), crash. `hello` is gone from `<prefix>/bin` while the
manifest names 2.0 and `opt/hello` already points at 2.0. No den design that
links file by file into a shared prefix avoids this window; the fixed
design's answer is that the next den command finishes it (`Recovers`).

**`txn-crash-upgrade-orphan-current`** (`NoOrphanLink`, one crash, one
rerun): the crash comes in M3 after the first `symlink`
(`prefix_link.cpp:355`) and before `write_ledger` (`:366`); the rerun of
`den upgrade` does nothing (D1), so the link is in the prefix and in no
ledger. If any later command materialises instead (R7 on the real code),
that pass reads no version record, plans the existing link as "already
linked to this exact file" (`:198-199`), links the rest, and writes a ledger
without the first link. Either way that link is never removed by
`den uninstall` (M7 removes ledger entries only).

**`txn-crash-upgrade-rerun-current`** (`Recovers`, one crash): the crash
comes after T3; the rerun of `den upgrade` finds the manifest at 2.0 and
stops (`install.cpp:398-430`). The harness's 13 broken rerun points are this
trace.

**`txn-crash-upgrade-falsekeg-current`**: crash after P8 (`homebrew_provider.cpp:279`)
leaves `Cellar/hello/2.0` with the marker, not relocated. The rerun's P0
(`:123-129`) calls `remove_all`, whose first deletion is the marker; at that
instant the directory is a marker-less, unrelocated keg with no receipt, and
`is_installed` (`store.cpp:53-61`) accepts it. With a second crash there,
the next rerun's P1 (`:132`) adopts it and it is linked with
`@@HOMEBREW_PREFIX@@` placeholders: hunt finding #5, back through the
recovery path that was added to fix it. `txn-crash-upgrade-recovers-current`
is exactly that sequence run to the end: crash after P8, crash in the
rerun's P0 after the marker went, second rerun adopts the keg (P1), records
2.0 and links it; the command reports success over a keg that was never
relocated and has no receipt.

**`txn-crash-linkfail-recovers-current`**: the first run pours 2.0 and P13
points `opt/hello` at it (`link.cpp:363-375`), then dies before T2. The rerun
takes its T0 snapshot with `opt/hello` already at 2.0 (`version_change.cpp:407`),
finds the keg installed (P1), fails the linkage check, and
`restore_failed_opt_links` restores the link to "before", which is 2.0.
The manifest and every link say 1.0, `opt/hello` says 2.0, and every keg that
loads `<prefix>/opt/hello/lib/…` now loads a keg that lacks the library the
check was protecting. `ensure_prefix_opt_link` will never move it back
(it only moves forward, `link.cpp:360`).

**`txn-double-upgrade-current`** (shared `DEN_HOME`, e.g. the daemon's
upgrade pass and the user's `den upgrade`): A extracts into
`cache/tmp-extract-hello-2.0` (P3-P4), passes P5 and marks its tree (P7);
B starts, clears the same directory (`:229`) and re-extracts it, without a
marker; A's P8 renames *B's* unmarked tree into the Cellar, where it is
immediately "installed" (I1); B's P5 removes it (`:264-266`); A writes a
receipt into nothing (`store.cpp:213-216` returns quietly), records 2.0 in
the manifest and materialise skips it ("not in store", `environment.cpp:376`);
A reports "Installed hello 2.0"; B's P7 fails. End: the manifest says 2.0,
there is no 2.0 keg, the links are 1.0.

**`txn-double-upgrade-ptmp-current`** (private temp directories, as with
two `DEN_HOME`s on one Cellar): A pours completely; B's P8 rename fails
`ENOTEMPTY`; B's catch (`version_change.cpp:420-428`) restores `opt/hello`
to its own T0 view (1.0) and `undo_pour` removes A's keg, because it did not
exist at B's T0 and it carries a den receipt (`:254-291`). A then commits.
End as above, with `opt/hello` back at 1.0.

**`txn-upgrade-cleanup-current`**: `den cleanup` reads the manifests
(`store.cpp:542-547`) after A's pour finished and before A's T3, so 2.0 is an
unreferenced den keg and is removed (`:584`); A records 2.0 and reports
success; `opt/hello` is handed back to 1.0 (`:594-598`).

**`txn-upgrade-mat-current`** (`UpgradeHolds`): two materialises of the
root env at once, A's (inside its upgrade) and B's (any other command that
materialises: another `den install`, `den uninstall`, the daemon's
post-cycle `materialise`, `daemon.cpp:1019-1024`). B reads the manifest
(2.0) and the version record while A is between M2 and M3, so B also sees a
version change; B plans one link as "already linked" (skipped, not
recorded) and the other as a new link, which fails with `EEXIST` because A
made it meanwhile (`prefix_link.cpp:355-358`, logged and not recorded); B
then writes its ledger, read before A's `write_ledger`, over A's
(`:331`, `:366`). The links serve 2.0 and the ledger is empty, so
`den uninstall hello` later removes nothing from `<prefix>/bin`.
**`txn-upgrade-mat-revert-current`** (`LinksMatchManifest`) is the other
outcome of the same race: B reads the manifests before A's T3 (1.0), A
completes, B reaches `hello`, reads the version record (2.0,
`environment.cpp:382`), sees a change, unlinks 2.0 and links 1.0. The
manifest says 2.0, the prefix serves 1.0.

**`txn-crash-uninstall-recovers-current`**: the crash comes after M7 and
before U4; the rerun finds nothing to remove from the manifest, so it does
not call `release_prefix_opt_link` (`install.cpp:350-363`), and `opt/hello`
keeps pointing at the uninstalled keg.

**`txn-upgrade-uninstall-current`**: A (an upgrade, typically the daemon's
pass, whose pending list predates the uninstall) has planned and poured;
B uninstalls `hello` (U1-U4); A's T3 writes `bucket[hello] = 2.0`
(`version_change.cpp:508`) and materialises. The uninstalled package is
back, at a newer version.

**`sup-new-nowrongsignal-current`**: `stop_service` finds the `flock` on
`sup.pid` busy (`supervisor.cpp:651`), the supervisor exits and its pid is
reused before `kill(sup, SIGTERM)` (`:666`): an unrelated process gets
SIGTERM. The same window reopens during the poll loop (`:673-680`): if the
supervisor exits on the TERM and its pid is reused within the timeout,
`pid_alive` stays true and the unrelated process gets SIGKILL (`:684-691`).
**`sup-legacy-nowrongsignal-current`**: the residue the hunt named: a legacy
child keeps the `flock`, the legacy supervisor dies, its pid is reused, and
`stop_service` signals the new owner.

**`cask-apppresent-current`**: crash between `rename(dest, backup)`
(`cask.cpp:1120`) and `rename(staged, dest)` (`:1178`): no
`<appdir>/Demo.app`. **`cask-recovers-current`**: crash after
`record_settings_cask` (`:1215`) and before the commit removes the backup
(`:1222-1225`); the rerun returns at "already installed" (`:736-743`) and the
old app stays in `<appdir>/.den-rollback-XXXXXX/` for good.

**`dur-reorder-*-current`**: the rename of `config.json.tmp` (or any other
state file) reaches the disk before its data: after the power cut
`config.json` is empty, which since hunt fix #3 stops every den command
(`settings.cpp:195-206`); a manifest that is empty makes `read_manifest`
throw "corrupt manifest" (`manifest.cpp:187-194`). For a keg, the marker's
unlink reaches the disk before the relocated files: the keg is installed
and its files are empty.

### 4.3 TLC results

Final batch (Pueue task 1652, after the model corrections described below):
60 runs, every outcome as expected. `violated` on the current code is a
counterexample mapped in 4.2; `holds` is exhaustive to the bound in 4.1.

| Run (`results/<run>.log`) | Property | Current code | Fixed design | Distinct states (current / fixed) |
|---|---|---|---|---|
| `txn-crash-upgrade-atomic` | `Atomic` | violated | violated | 29 / 29 |
| `txn-crash-upgrade-recovers` | `Recovers`, `NoOrphanLink` | violated | holds | 259 / 898 |
| `txn-crash-upgrade-orphan` | `NoOrphanLink` | violated | holds | 183 / 335 |
| `txn-upgrade-mat-revert` | `LinksMatchManifest` | violated | holds | 9136 / 165 |
| `txn-crash-upgrade-falsekeg` | `NoFalseKeg` | violated | holds | 128 / 898 |
| `txn-crash-linkfail-recovers` | `Recovers` | violated | holds | 172 / 98 |
| `txn-crash-uninstall-recovers` | `Recovers`, `NoOrphanLink` | violated | holds | 156 / 196 |
| `txn-crash-upgrade-rerun` | `Recovers` | violated | holds | 125 / 335 |
| `txn-double-upgrade` | `UpgradeHolds`, `NoOrphanLink` | violated | holds | 5955 / 622 |
| `txn-double-upgrade-falsekeg` | `NoFalseKeg` | violated | holds | 141 / 622 |
| `txn-double-upgrade-ptmp` | `UpgradeHolds` | violated | holds | 5172 / 622 |
| `txn-double-upgrade-crash` | `Recovers`, `NoFalseKeg` | violated | holds | 519 / 12612 |
| `txn-upgrade-cleanup` | `UpgradeHolds` | violated | holds | 789 / 147 |
| `txn-upgrade-cleanup-falsekeg` | `NoFalseKeg` | violated | holds | 101 / 147 |
| `txn-upgrade-mat` | `UpgradeHolds` | violated | holds | 10755 / 165 |
| `txn-upgrade-uninstall` | `UninstallSticks` | violated | holds | 5754 / 193 |
| `sup-new-nowrongsignal` | `NoWrongSignal` | violated | holds | 81 / 204 |
| `sup-new-stoptruth` | `StopTruth` | holds | holds | 260 / 204 |
| `sup-legacy-nowrongsignal` | `NoWrongSignal` | violated | holds | 96 / 236 |
| `sup-legacy-stoptruth` | `StopTruth` | holds | holds | 256 / 236 |
| `dur-reorder-Readable` | `Readable` | violated | holds | 98 / 270 |
| `dur-reorder-DurableWhenReported` | `DurableWhenReported` | violated | holds | 75 / 270 |
| `dur-reorder-KegWhole` | `KegWhole` | violated | holds | 159 / 270 |
| `dur-reorder-KegDurableWhenReported` | `KegDurableWhenReported` | violated | holds | 137 / 270 |
| `dur-ordered-Readable` | `Readable` | holds | holds | 720 / 270 |
| `dur-ordered-DurableWhenReported` | `DurableWhenReported` | violated | holds | 68 / 270 |
| `dur-ordered-KegWhole` | `KegWhole` | holds | holds | 720 / 270 |
| `dur-ordered-KegDurableWhenReported` | `KegDurableWhenReported` | violated | holds | 130 / 270 |
| `cask-apppresent` | `AppPresent` | violated | holds | 32 / 98 |
| `cask-recovers` | `Recovers` | violated | holds | 75 / 98 |

`Atomic` is violated by the fixed design too, as 6.0 says it must be: a
crash in the middle of a link pass is visible until the next den command.

The model was corrected three times against the code and the harness,
and each correction is in the commit history: the manifest read and the
version-record read are separate steps (`environment.cpp:333` and `:382`),
and the "already linked" branch writes no version record (`:407-411`); a
rerun of `den upgrade` after the manifest names the target does nothing
(`install.cpp:398-430`), which the harness showed before the model did;
`den uninstall` releases `opt/<n>` only for names it removed in that run
(`install.cpp:350-363`), also found by the harness first. Two property
scopes were wrong in early batches (`NoOrphanLink` and the cask design's
recovery point) and were fixed before the final batch.

### 4.4 Reproductions on the real code

`harness/` builds a driver (`txn_driver.cpp`) against the same `den_lib` as
`den` (compile and link lines taken from ninja, `run_harness.py`) and runs
den's own `install_packages`, `upgrade_packages`, `uninstall_packages`,
`cleanup_kegs`, `materialise`, `install_cask` and `set_setting` in a scratch
root (under `scratch-root`) with a private prefix, bottles pre-seeded in
den's archive cache (nothing is downloaded) of a three-file formula `hello` 1.0 and 2.0 (Portable, with
`@@HOMEBREW_PREFIX@@` in every file, so relocation runs), and a zipped fake
`Demo.app` 1.0 and 2.0. `crashinj.c`, loaded with `DYLD_INSERT_LIBRARIES`,
numbers every file-system mutation under the scratch root (open with
`O_CREAT`/`O_TRUNC`, `fopen` for writing, `mkdir`, `rmdir`, `unlink`,
`rename`, `symlink`, their `*at` forms, `renamex_np`, `clonefile`, `chmod`,
`truncate`) and either `_exit(137)`s before mutation *k* (a `kill -9` at
that instant), or parks the process there until told to go on.

**Crash sweep** (`sweep.py`, `results-harness/sweep-*.tsv`): each command is
killed before each of its mutations in turn, on a fresh copy of the same
tree; the state is classified; the same command is run again; the state is
classified again. `v1`/`v2`/`none` mean `Consistent` as in 4.1; `FALSE_KEG`
means a keg `is_installed` accepts is not whole.

| Command | Mutations | After the crash | After running the same command again |
|---|---|---|---|
| `den upgrade hello` (1.0 → 2.0) | 45 | v1 27, v2 2, MIXED 16 | v2 32, **MIXED 13** (k = 31-43: every crash inside materialise) |
| the same, second crash inside the rerun's P0 `remove_all` (104 runs from the 11 first crashes that leave an unfinished keg) | | | v2 58, **MIXED FALSE_KEG 46** |
| `den uninstall hello` | 10 | v1 3, MIXED 7 | none 3, **MIXED 7** (`opt/hello` left on the 1.0 keg) |
| `den cleanup` (after the upgrade) | 11 | v2 4, **v2 FALSE_KEG 7** | v2 7, **v2 FALSE_KEG 4** (receipt deleted before the files: kept as foreign for good) |
| cask `Demo` 1.0 → 2.0 (`install_cask`) | 48 | v1 24, v2 8, MIXED 16 (1 with **no `Demo.app`**) | v2 32, **MIXED 16** (15 with whole app copies left in hidden swap directories) |

What the rows show, in the code's terms:

- `den upgrade` writes the manifest (T3) before it materialises (T4). A
  rerun compares the manifest with the index, finds nothing outdated and
  returns without materialising (`install.cpp:398-430`), so a crash at any of
  the 13 mutations of the link pass is never repaired by the command the
  user would run again. At k = 37-40 `hello` is missing from
  `<prefix>/bin`; at k = 31-36 the prefix serves 1.0 while the manifest says
  2.0. The daemon is no better: its pending list comes from the same
  comparison.
- A crash after P8 leaves an unfinished keg; the rerun's P0 `remove_all`
  deletes `bin/hello-extra`, `bin/hello`, `bin`, then `.den-pour-incomplete`
  (readdir order), and a second crash after that leaves `Cellar/hello/2.0`
  with no marker and 0 or 1 of its 3 files. The third run's P1 accepts it,
  records 2.0, links nothing, and exits 0.
- `den cleanup`'s `remove_all` of keg 1.0 deletes the files, then
  `DEN_RECEIPT.json`, then the rest. A crash after the receipt leaves a
  marker-less, receipt-less, part-empty `Cellar/hello/1.0` that
  `is_installed` accepts and that every later cleanup counts as not den's
  (`kept_unowned`), so it is never removed and a later `den use hello 1.0`
  would link it.
- The cask sweep finds the window between the two renames (`Demo.app`
  absent), and every crash from the rollback `mkdtemp` (`cask.cpp:1118`) to
  the end of the commit leaves the previous run's `.den-staging-*` and
  `.den-rollback-*` directories in the appdir, most holding a whole copy of
  an app version, which no later run finds.

**Races** (`races.py`, `results-harness/races.txt`): process A is parked at
a named point, B runs to the end, A continues.

| Case | A parked | B | Result (expected) |
|---|---|---|---|
| R1 | `den upgrade` before its manifest rename | `den cleanup` | A exits 0 ("1 package(s) upgraded", "0 symlinks"); keg 2.0 deleted by B; manifest 2.0, links and opt 1.0 (v2) |
| R2 | `materialise` after reading the manifests (first open of `prefix-linked/hello`) | `den upgrade` | manifest 2.0, links 1.0, `opt` 2.0 (v2) |
| R3 | `den upgrade` at its first mutation | `den uninstall` ("Removed 'hello'") | `hello` back at 2.0, linked (none) |
| R4 | `den upgrade` just before P7 | `den upgrade` (exits 0) | A fails "cannot mark unfinished pour", its `undo_pour` deletes B's keg and puts `opt` back to 1.0; links dangle (v2) |
| R5 | `den upgrade` at its first mutation, killed at its P8 rename | `den upgrade` (exits 0) | A's P5 deleted B's finished, linked keg; keg 2.0 absent, links dangle (v2) |
| R6 | `den config set daemon.auto_upgrade true` after reading `config.json` | `den config set trust.unattended refuse` | both exit 0; `trust.unattended` is gone (refuse) |
| R7 | (crash) `den upgrade` after the first `symlink` of M3; then `materialise`; then `den uninstall hello` | | `<prefix>/bin/hello` still links to the 2.0 keg; the ledger never had it (none) |
| R8 | (crash) `den uninstall` after its manifest write; then `den uninstall` again | | `opt/hello` still points at the 1.0 keg (none) |

R7 and R8 were first run by hand in the same scratch root and then added to
`races.py`. The committed file `results-harness/races.txt` comes from a
second, complete run (Pueue task 1657). It reproduced all eight cases, with
R1-R6 ending exactly as in the first run (task 1620).

Probes (`lockprobe.c`, `syncprobe.c`, `results-probes.txt`): the lock and
sync facts quoted in 6.1 and 6.3.

## 5. Confirmed defects

Most severe first. Each title is the desired state. "Repro" names the real
code run (4.4) and the model run (4.2); every one was reproduced on the
real code unless it says "model only".

### D1. After `den upgrade` is interrupted while linking, running it again relinks the package

- Severity: **high**. A `kill`, a crash, a closed laptop lid with the
  daemon mid-pass, or Ctrl-C during the link pass leaves the package's
  commands missing from `<prefix>/bin` (or the old version linked under a
  manifest naming the new one), and neither `den upgrade` nor the daemon
  ever repairs it; it lasts until some unrelated command happens to
  materialise.
- Mechanism: the commit order is manifest (T3) then materialise (T4)
  (`src/env/version_change.cpp:501-523`); a rerun of `den upgrade` selects
  packages by comparing the manifest with the index
  (`src/cli/install.cpp:398-430`), finds none, and returns before
  materialising. The same holds for the daemon (`outdated_plan` →
  `compute_pending`).
- Repro: crash sweep, `den upgrade`, k = 31-43: 13 of 45 crash points stay
  `MIXED` after the rerun. Model: `txn-crash-upgrade-rerun-current`.
- Smallest fix: end `upgrade_packages` (and `install_packages`) with a
  materialise of the active env when any manifest entry's linked version
  record differs from the manifest, even when nothing was outdated; the
  durable fix is the intent record of 6.0 item 3.

### D2. A keg den is deleting is never accepted as installed

- Severity: **high**. It brings hunt finding #5 back through the code that
  fixed it: after two interrupted runs, `den upgrade` exits 0 over an empty
  or unrelocated keg that den will never pour again; after an interrupted
  `den cleanup`, an empty receipt-less keg stays for good as "installed,
  not den's".
- Mechanism: every keg removal is `fs::remove_all`, which deletes entries in
  directory order; `.den-pour-incomplete` and `DEN_RECEIPT.json` can go
  before the files, and `is_installed` accepts any directory without the
  marker (`src/store/store.cpp:53-61`). Sites:
  `src/provider/homebrew_provider.cpp:126` (P0), `:265` (P5), `:302`
  (relocation catch), `src/env/version_change.cpp:279` (`undo_pour`),
  `src/store/store.cpp:584` (`cleanup_kegs`).
- Repro: crash sweep, double crash: 46 of 104 second crashes in P0 end
  `MIXED FALSE_KEG` with the third run exiting 0; `den cleanup`: 7 of 11
  crash points leave a `FALSE_KEG`, 4 survive a rerun. Model:
  `txn-crash-upgrade-falsekeg-current`, `txn-crash-upgrade-recovers-current`.
- Smallest fix: rename the keg to `<prefix>/var/den/trash/<n>-<v>-XXXXXX`
  first, then delete the trash (6.0 item 5).

### D3. `den cleanup` never deletes a keg that a running install or upgrade has poured

- Severity: **high**. The install exits 0 and prints "Installed"/"upgraded";
  the manifest names a keg that no longer exists, the package stays linked
  at the old version (or, for a fresh install, is not linked at all), and
  `opt/<n>` is handed back.
- Mechanism: `cleanup_kegs` reads every manifest once
  (`src/store/store.cpp:542-547`) and deletes each den-owned keg not
  referenced (`:578-600`); a pour finishes and receipts its keg (P11)
  before the install writes its manifest (T3). No lock separates them.
- Repro: R1. Model: `txn-upgrade-cleanup-current`.
- Smallest fix: the store lock (6.0 item 1) taken by `den cleanup` and by
  the install from its pour to its manifest write.

### D4. Two pours of one keg never remove each other's work (🎯T103, wider than recorded)

- Severity: **high**. The daemon's upgrade pass and a user's `den upgrade`
  or `den install` of the same formula (one `DEN_HOME`), or two `DEN_HOME`s
  on one Cellar, can leave the keg deleted under a manifest and links that
  name it, with the command that "won" reporting success.
- Mechanism: three paths, (a) and (b) reproduced on the real code, (c) in
  the model. (a) `undo_pour` removes any keg
  that did not exist at this command's T0 and has a den receipt
  (`src/env/version_change.cpp:236`, `:254-291`), which includes the other
  command's finished keg, and `restore_opt_links` puts `opt/<n>` back to this
  command's T0 view (`:420-428`). (b) P5 deletes whatever is at the keg path
  (`src/provider/homebrew_provider.cpp:264-266`), including a finished,
  linked keg poured after this command's P1 check. (c) Both commands extract
  into the same `cache/tmp-extract-<n>-<v>` (`:227-230`); one can rename the
  other's freshly re-extracted, unmarked tree into the Cellar, where it is
  "installed" before it is relocated.
- Repro: R4 (a), R5 (b). Model: `txn-double-upgrade-current` (c),
  `txn-double-upgrade-ptmp-current` (a), `txn-double-upgrade-falsekeg-current`.
- Smallest fix: 6.2 (store lock with re-check, `undo_pour` by ownership,
  private extraction directory); the hunt's retry race is the same lock.

### D5. A finished `den uninstall` stays finished

- Severity: **medium**. An upgrade that planned before the uninstall (always
  the case for the daemon, whose pending list predates the pass) puts the
  package back, linked, at the newer version.
- Mechanism: T3 sets `bucket[name] = to` for every change
  (`src/env/version_change.cpp:508`) without checking that the entry is
  still `from`.
- Repro: R3. Model: `txn-upgrade-uninstall-current`.
- Smallest fix: inside that `with_manifest` lambda, skip (and report) a
  change with a non-empty `from` whose bucket entry is missing or no longer
  equals `from`.

### D6. A concurrent materialise neither puts back the links an upgrade replaced nor drops their ledger

- Severity: **medium**. Any second den command that materialises the root
  env during an upgrade (another install or uninstall, the daemon's
  post-cycle materialise) can leave the prefix serving the old version
  under a manifest naming the new one (until the next materialise), or
  leave the new links with an empty ledger (for good: see D7).
- Mechanism: `materialise_root` takes no lock, reads the manifests once
  (`src/env/environment.cpp:333`) and the version record per package
  (`:382`); `link_into_prefix` reads the ledger before linking and writes it
  after (`src/store/prefix_link.cpp:331`, `:366`).
- Repro: R2 (revert). Model: `txn-upgrade-mat-revert-current`,
  `txn-upgrade-mat-current` (ledger lost).
- Smallest fix: the store lock around every materialise.

### D7. Every link den makes in the prefix is in the ledger, even after a crash

- Severity: **medium**. Links outside the ledger survive `den uninstall`
  and `den cleanup` and dangle once the keg goes; `brew` and the user see
  a command den claims is uninstalled.
- Mechanism: the ledger is written once, after the link pass
  (`src/store/prefix_link.cpp:366`); a later pass skips a link that
  already points at the keg without recording it (`:198-199`).
- Repro: R7 (by hand, then in `races.py`). Model:
  `txn-crash-upgrade-orphan-current`.
- Smallest fix: record the skipped "already linked to this exact file"
  entries in the ledger at `:198-199`.

### D8. An interrupted cask upgrade leaves exactly one copy of the app, at its path

- Severity: **medium**. For one window the app is missing from
  `/Applications`; for most of the swap and commit phase, a crash leaves a
  whole copy of an app version in a hidden `.den-staging-*` or
  `.den-rollback-*` directory in `/Applications` that nothing finds again
  (Launch Services may still register it).
- Mechanism: two renames (`src/cask/cask.cpp:1120`, `:1178`); backup and
  staging directories named by `mkdtemp` (`:748-756`) and recorded nowhere;
  recovery looks only for the legacy fixed name (`:1123-1131`); a rerun that
  finds the new version recorded returns before any cleanup (`:736-743`).
- Repro: cask crash sweep (k = 27: no `Demo.app`; 15 of 48 leave copies after
  the rerun). Model: `cask-apppresent-current`, `cask-recovers-current`.
- Smallest fix: `renamex_np(staged, dest, RENAME_SWAP)` for the swap, and a
  journal naming the staging directory, read before the "already
  installed" return (modelled as `CaskSwap` "fixed").

### D9. Two concurrent writers of `config.json` keep both updates

- Severity: **medium**. Settings writes come from `den config set`,
  `den tap add/remove` and every cask install and uninstall (which record
  the cask's version). A lost update can silently undo
  `trust.unattended = refuse`, re-enabling unattended single-source
  installs; two writers can also publish one writer's bytes through the
  shared `config.json.tmp`, and an unparsable `config.json` stops every den
  command since hunt fix #3.
- Mechanism: read, modify, write `config.json.tmp`, rename, with no lock
  (`src/settings/settings.cpp:209-256`; callers `src/cask/cask.cpp:407-418`,
  `src/tap/tap.cpp:255`, `:291`, `src/cli/cli.cpp:1329`).
- Repro: R6.
- Smallest fix: a lock around the read-modify-write and a unique temporary
  name (`durable_replace`, 6.3).

### D10. A crash during an upgrade never leaves `opt/<n>` on a keg the manifest does not use

- Severity: **medium** (model only). After a crash between P13 and T3 and a
  rerun whose linkage check rolls the change back, `opt/<n>` stays on the
  new keg, so every installed keg that loads through `<prefix>/opt/<n>`
  loads the keg the check found lacking a library.
- Mechanism: P13 moves the link at pour time (`homebrew_provider.cpp:327`);
  the rerun's T0 snapshot (`version_change.cpp:407`) already sees it moved;
  `ensure_prefix_opt_link` never moves backwards (`link.cpp:360`).
- Repro: model `txn-crash-linkfail-recovers-current` only (a real
  reproduction needs Mach-O dylibs with a soname change).
- Smallest fix: move the opt link at commit, not at pour (6.0 item 6).

### D11. `den services stop` signals only its own supervisor and child (🎯T94)

- Severity: **medium**. Needs a pid reused within the stop's window (or a
  supervisor started by an older den), but the result is SIGTERM or SIGKILL
  to an unrelated process of the same user.
- Mechanism: lock check, then a pid read from a file, then `kill`
  (`src/supervisor/supervisor.cpp:651-666`); the poll loop waits on
  `pid_alive`, which a reused pid satisfies, then SIGKILLs it (`:673-691`);
  a legacy child keeps the `flock`.
- Repro: model `sup-new-nowrongsignal-current`,
  `sup-legacy-nowrongsignal-current`. Not run on real processes.
- Fix: 6.1.

### D12. An interrupted `den uninstall` releases `opt/<n>` when run again

- Severity: **low**. `opt/<n>` keeps advertising (and shebangs keep running)
  a version no env uses, until `den cleanup` deletes that keg.
- Mechanism: `release_prefix_opt_link` runs only for names this invocation
  removed from the manifest (`src/cli/install.cpp:350-363`); the rerun
  removed nothing.
- Repro: crash sweep, `den uninstall`, 7 of 10; R8. Model:
  `txn-crash-uninstall-recovers-current`.
- Smallest fix: release the opt link for every requested name that no env
  references, not only those removed this time.

### D13. A state file or keg is not empty after a power cut (🎯T104)

- Severity: **high if the platform behaves as assumed** (model only). A
  zero-length `config.json` stops every den command; a zero-length
  manifest makes every mutation refuse; a zero-length den binary cannot
  update itself; a keg whose marker unlink persisted before its files'
  data is installed and empty.
- Mechanism: no file or directory sync on any of these writes; the only
  sync in `src/` is the daemon state's `fsync` of its temporary file
  (`daemon.cpp:453`), which on macOS does not reach past the drive's cache.
- Repro: model `dur-reorder-*-current`, under the assumption that a rename
  or unlink can reach the disk before the data written just before it.
  Not tested by cutting power.
- Fix: 6.3.

## 6. Designs for 🎯T94, 🎯T103, 🎯T104

Each design is the `Design = "fixed"` branch of a model in
`docs/analysis/install-transactions-2026-11-22/`, checked by TLC with the
same constants and properties as the current code (section 4 lists the
runs). The three share one mechanism, so it comes first.

### 6.0 The store transaction (shared by all three)

1. **One store lock.** `flock` on `<prefix>/var/den/store.lock`, opened
   `O_CLOEXEC` and closed in every child den forks without exec (the
   supervisor double fork, `supervisor.cpp:573-589`), taken by every command
   that writes the Cellar, the prefix, a manifest, an env link tree or a cask
   (install, upgrade, use, uninstall, cleanup, cask install/uninstall,
   migrate, and the daemon's upgrade pass and its follow-up materialise).
   It lives in the prefix, not `DEN_HOME`, so two `DEN_HOME`s on one Cellar
   serialise too. The kernel drops it when the holder dies, so a held lock
   always means a live holder: this is what makes "the other pourer is still
   running" decidable (🎯T103) without an owner record. Downloads and
   extraction happen before it is taken, into a private `mkdtemp` directory
   (today `cache/tmp-extract-<n>-<v>` is shared by every process of a
   `DEN_HOME`, `homebrew_provider.cpp:227`).
2. **Re-plan under the lock.** After taking it, the command re-reads the
   manifests and the Cellar: an upgrade of a package the manifest no longer
   names is dropped (the uninstall stands); a pour whose keg is now complete
   adopts it instead of removing it (today P5, `:264-266`, removes it
   unconditionally); an unfinished keg is removed, which is now safe because
   its pourer is dead.
3. **Intent record.** Before the manifest write, the command writes
   `DEN_HOME/txn/current.json` (env, each change with `from`, `to`, whether
   this command poured the keg, the opt links it found). The manifest rename
   is the commit point. Every command, after taking the lock, and the daemon
   at start, finishes a record it finds: if the manifest already names `to`,
   it materialises (roll forward); otherwise it removes the kegs the record
   says it poured and puts the opt links back (roll back); then it deletes the
   record. This turns "repaired, if at all, by the next command that happens
   to touch the same files" into "repaired by the next den command".
4. **No orphan links.** `link_into_prefix` records an entry the plan skips
   because the link already points at this keg (`prefix_link.cpp:198-199`),
   or writes the ledger with every planned link before creating them. Either
   makes a re-run after a crash own the links the crashed run made.
5. **Deletion by rename.** Every `remove_all` of a keg (P0 `:126`, the
   relocation catch `:302`, `undo_pour` `version_change.cpp:279`,
   `cleanup_kegs` `store.cpp:584`) first renames the keg to
   `<prefix>/var/den/trash/<n>-<v>-XXXXXX`, then deletes the trash. A crash
   leaves either the whole keg or nothing at its name, never a keg without
   its marker and half its files. The trash is outside the Cellar, so
   neither den's `list_installed` nor Homebrew sees it.
6. **opt links move at commit.** P13 (`homebrew_provider.cpp:327`) is
   dropped; materialise (M4) points `opt/<n>` at the version the manifest
   names, under the lock. Nothing outside a committed transaction moves an
   opt link, so `restore_opt_links` is no longer needed for pours.
7. **`undo_pour` removes only what this command poured** (the `install_one`
   return value, not "the keg did not exist at T0", `version_change.cpp:255`).

Cost: commands that write serialise for their commit phase (seconds per
pour; downloads stay parallel). The intent record is one small synced file
per transaction. Points 4, 5 and 7 are a few lines each and are worth
taking on their own even without the lock.

What it does not give: a crash still leaves a visible mixture until the next
den command runs (the root env links one file at a time into a prefix that
may be shared with Homebrew; there is no single pointer to flip). A named
env could be built beside its directory and swapped in with
`renamex_np(RENAME_SWAP)`, which would make named envs atomic; the root env
would need a prefix den owns alone.

### 6.1 🎯T94: supervisor identity for `den services stop`

Model: `Supervisor.tla`. The environment can kill the supervisor or the child
at any instant and hand a dead pid to an unrelated process (`MaxReuse = 2`).
Properties: `NoWrongSignal` (no signal reaches a process that is not this
service's supervisor or child) and `StopTruth` (true only once both are
dead), with new and with legacy supervisors.

Design, as modelled:

1. **Stop by asking, not by pid.** A supervisor den starts listens on
   `services/<n>/control` (a Unix socket in the service directory, mode
   0600). `stop_service` connects and asks it to stop; the supervisor
   forwards TERM to its own child, reaps it with `waitpid` (exact: it is the
   parent), escalates to KILL after the timeout, removes `svc.pid`, and
   exits. No pid is read from a file on this path.
2. **Liveness is a process-owned lock.** The supervisor holds an `fcntl`
   write lock on `services/<n>/sup.lock`. An `fcntl` lock is not inherited
   across `fork` and is dropped when its process dies; `F_GETLK` names the
   holder's pid. `stop_service` waits for "no holder", not for a pid to
   vanish, so pid reuse cannot make it wait or KILL the wrong process. If the
   supervisor does not answer the socket within the timeout, the holder
   `F_GETLK` names gets SIGKILL (on Linux through `pidfd_open` plus a second
   `F_GETLK`, which closes the gap; on macOS the gap is two system calls).
   The supervisor must never open `sup.lock` a second time, because closing
   any descriptor of the file drops a POSIX lock. Measured on this host
   (`harness/lockprobe.c`, `results-probes.txt`): `F_GETLK` names an
   `fcntl` holder's pid; a child forked by the holder does not hold the lock
   once the parent exits; the holder opening and closing a second descriptor
   drops the lock; `flock` and `fcntl` locks on one file conflict with each
   other, and `F_GETLK` on a `flock`-held file reports it locked with
   `l_pid = -1`. So the new lock goes on a separate file (`sup.lock`), not
   on `sup.pid`, and `l_pid = -1` on `sup.pid` is how a legacy supervisor
   (or its orphaned child) is recognised.
3. **The child carries a start token.** `svc.pid` holds
   `pid start_sec start_usec` (`proc_pidinfo(PROC_PIDTBSDINFO)` on macOS,
   `/proc/<pid>/stat` field 22 on Linux). An orphaned child (supervisor dead)
   is signalled only when the token matches; `ESRCH` is dead; `EPERM` is
   "alive, identity unverified": no signal, return false.
4. **Legacy supervisors** (holding a `flock` on `sup.pid`, with the child
   sharing the descriptor): detected as "`F_GETLK` on `sup.pid` reports a
   lock with `l_pid = -1` and there is no `fcntl` holder on `sup.lock`"
   (on Linux, where the two lock kinds do not interact, as "`flock`
   busy"). The supervisor is identified by its pid plus the `start_time` in
   its runtime state (`supervisor.cpp:424-428`)
   matched against the process start time; on a match it gets SIGTERM, which
   it handles. Otherwise nothing is signalled and the command says the
   service was started by an older den and must be stopped by hand. A
   legacy child has no token and is never signalled.
5. **`waitpid`:** `EINTR` retries; `ECHILD` means already reaped (only when
   `SIGCHLD` is ignored) and is checked against the token; any other error
   keeps polling instead of declaring the child reaped (today any non-EINTR
   error sets `reaped = true`, `:492-497`, and with `restart = always` a
   second child is started beside a live first one).
6. **`start_service`** refuses a duplicate by the lock, not `pid_alive`,
   and never unlinks a lock file (today it removes `sup.pid` before forking,
   `:566`, which lets a second supervisor lock a new inode while the first
   still holds the old one). The daemon's pid file has the same two problems
   (`daemon.cpp:954` truncates before the `flock`; `stop_daemon` signals the
   recorded pid, `:1043-1062`) and takes the same fix.

Checked: `sup-new-*-fixed` and `sup-legacy-*-fixed` hold (`NoWrongSignal`
and `StopTruth`, with up to two pid reuses); the current code violates
`NoWrongSignal` for new and legacy supervisors. The model treats the
token match as exact; the residue is the gap between the identity check
and `kill` on macOS (two system calls) and a start token with
one-second resolution in legacy runtime state.

### 6.2 🎯T103: concurrent pours of one keg

Model: `InstallTxn.tla`, scenarios `double_upgrade` (same `DEN_HOME`, shared
`tmp-extract`), `double_upgrade_ptmp` (private temp directories, as two
`DEN_HOME`s on one Cellar), each also with a crash, plus `upgrade_cleanup`.

Of the three options in the target:

- *Per-keg lock outside the keg* is 6.0's store lock narrowed to one keg.
  It closes the retry race, but cleanup, `undo_pour` and a concurrent adopter
  of the same keg (P1) also need it, and P1 to the manifest write must hold
  it, so in practice it becomes the store lock with a finer key. Worth it
  only if pours of different packages must run in parallel.
- *Owner claim in the marker* (pid and start token in
  `.den-pour-incomplete`) needs the stale-owner check of 6.1 item 3 and still
  needs a lock for the decide-then-remove step, so it is the lock plus an
  extra file.
- *Private staging and a no-replace publish* is the strongest for the keg
  itself: relocation uses the keg directory only to walk files; every
  replacement string comes from the store path (`relocate.cpp:948-967`), so
  the whole pour (extract, relocate, receipt) can happen in
  `<prefix>/var/den/staging/XXXXXX/<n>/<v>` on the Cellar's volume and be
  published by `renamex_np(..., RENAME_EXCL)` (`renameat2(RENAME_NOREPLACE)`
  on Linux). A keg is then complete or absent; `EEXIST` means another
  process published first, and this one adopts it and discards its own copy.
  The marker is no longer needed for bottles. The source build, which
  builds into the final keg path on purpose (`source_build.cpp:673-689`),
  keeps the marker and takes the lock.

Recommendation: 6.0 (store lock, re-plan, deletion by rename, `undo_pour`
by ownership), with private staging and the no-replace publish for bottle
pours. The model checks the lock variant; the publish variant only removes
states (no keg is ever visible with its marker), so it cannot add a
counterexample the lock variant does not have.

Checked: every `txn-*-fixed` run holds except `Atomic` (by design), in
particular `txn-double-upgrade-fixed`, `-ptmp-fixed`, `-crash-fixed`
(`UpgradeHolds`, `Recovers`, `NoFalseKeg` with two upgrades of one keg and a
crash), `txn-upgrade-cleanup-fixed`, `txn-upgrade-uninstall-fixed` and
`txn-upgrade-mat-fixed`. The same runs fail on the current code, and R4 and
R5 show two of the paths on the real code.

### 6.3 🎯T104: what survives power loss

Model: `Durability.tla`: a state file replaced by tmp + rename and a keg
committed by removing its marker, with write-back that may persist a rename
or an unlink before the data written just before it (`RenameBeforeData`).

Contract (proposed text for the docs): "When a den command reports success,
the state it changed is on disk: after a power loss you see that state, or,
if the power failed before the command finished, the state before it. A
state file is never empty or torn. A keg damaged by a power cut is found
and poured again before it is used." It covers `config.json`, manifests,
the trust ledger, keg receipts and markers, cask receipts, the root link
ledger and version records, `active_env` and the den binary. The daemon's state, the activity log and
the archive cache are atomic only (rebuilt or refetched if lost).

Mechanism:

1. One `durable_replace(path, bytes, mode)` used by every writer above:
   create the temp file with a unique name (`O_EXCL`, so two writers cannot
   share it, unlike today's fixed `config.json.tmp`, `manifest.json.tmp`,
   `active_env.tmp` and `<n>%tmp`), write, sync it, rename, sync the
   directory. Sync is `fcntl(F_FULLFSYNC)` on macOS (plain `fsync` there
   only reaches the drive's cache) and `fsync` on Linux.
2. Keg commit, when a keg is to be durable: after relocation, `fsync`
   every regular file of the keg, then one `F_FULLFSYNC` (it flushes the
   drive cache for all of them), then write the receipt durably, remove the
   marker, sync the keg directory. With private staging (6.2) the same sync
   happens before the publish rename, and the Cellar directory is synced
   after it. See the cost below for why this is not the default.
3. Self-update: sync the new binary before `rename(new, exe)`
   (`selfupdate.cpp:508`) and sync `exe`'s directory after. A den binary of
   zero length after a power cut cannot repair itself.
4. Reporting: a sync failure before the rename fails the command and
   leaves the old state (the temp file is removed). A sync failure after the
   rename is reported as a failure ("applied but not confirmed on disk"),
   with no attempt to undo it, because the undo would be another unsynced
   write; `den trust accept` returns false in that case, as it does for a
   failed write today. An `fsync` that reported an error is never retried as
   if a second success proved the data is there.
5. With every step durable, a power loss is a crash at a step boundary, so
   the crash analysis (6.0) covers what follows it.

Cost, measured on this host's internal SSD (`harness/syncprobe.c`,
`results-probes.txt`, 40 replaces of a 4 KiB file): 0.4 ms with no sync,
19.6 ms with `fsync` on the file and the directory, 72 ms with `F_FULLFSYNC`
on both. A command writes three to six state files, so `F_FULLFSYNC` on
each costs up to about 0.4 s per command; syncing each temp file and
directory with `fsync` and issuing one `F_FULLFSYNC` at the end of the
command (it flushes the drive cache for everything already sent) costs
about 0.1 s and gives the same promise at the point the command reports
success. For kegs, 500 files of 16 KiB took 1.5 s to write, 3.7 s with an
`fsync` per file and one `F_FULLFSYNC`, and 37.6 s with `F_FULLFSYNC` per
file. A large keg (several thousand files) would pay tens of seconds.

So the contract is chosen per kind of write (the third option in the
target):

- state files and the den binary: durable as above (cheap);
- kegs: atomic by default, not durable. The receipt records
  `kern.bootsessionuuid` and `"synced": false`; after a reboot, the first den
  command that would use such a keg checks each file's size against the
  cached bottle's listing and re-pours on a mismatch (the bottle stays in
  the archive cache until `den cleanup`). `store.durable_pours = true` pays
  the per-file `fsync` instead. The model checks the durable variant; the
  boot-session check is not modelled.

Checked: `dur-*-fixed` hold (`Readable`, `DurableWhenReported`, `KegWhole`,
`KegDurableWhenReported`) with and without rename-before-data write-back;
on the current code `Readable` and `KegWhole` fail when write-back may
reorder, and both "reported" properties fail even when it may not (a
reported update whose directory entry was never synced can vanish).

What needs platform verification before the promise is made: that APFS
orders a synced file's data before a later rename on the same volume, that
`F_FULLFSYNC` on a directory descriptor persists its entries (the probe
shows only that `fsync`, `F_FULLFSYNC` and `F_BARRIERFSYNC` all succeed on
files and directories on both volumes here, and what they cost), and ext4,
XFS and btrfs behaviour for directory `fsync`. None of that can be tested
without cutting power, which this analysis did not do.

## 7. Design findings that are not defects

1. **Twelve hand-written "temp file, then rename" writers, each different.**
   `write_manifest` (`manifest.cpp:216-232`, fixed `.tmp`), `save_json_atomic`
   (`settings.cpp:209-256`, fixed `.tmp`, mode set), `write_ledger` (trust,
   `degraded_installs.cpp:61-88`, `.tmp.<pid>`), `write_ledger` (links,
   `prefix_link.cpp:50-70`, `%tmp`), `mark_keg_owned` (`store.cpp:253-276`),
   `write_receipt` (`cask.cpp:143-163`), `set_active_env`
   (`environment.cpp:794-816`), `write_file` (`relocate.cpp:43-63`),
   `write_daemon_state` (`daemon.cpp:411`, fixed `.tmp`, the only one that
   `fsync`s), `refresh_packaged_replica` and
   `update_installed_tag_record` (`selfupdate.cpp:135-198`, `.new`), and the
   supervisor's `write_atomic` (`supervisor.cpp:91`). All but the trust
   ledger use a fixed temporary name that two processes can share (I9);
   only one syncs, and only with `fsync` (I12); and they differ in whether
   a short write or a failed rename is an error. One `durable_replace`
   (6.3) used by all of them fixes the shared-name race and gives 🎯T104 one
   place to live. Cost: a small module and twelve call-site changes, one of
   which (`relocate.cpp`) must keep its permission handling.
2. **Three predicates for "this keg is den's and complete", each partial.**
   `is_installed` (directory and no marker), `keg_owned_by_den` (receipt
   names the directory), and `undo_pour`'s "did not exist at T0". A marker-
   less empty directory is installed; a keg poured by another process is
   "ours to undo". One `KegState classify(keg)` returning
   {absent, pouring, complete-den, complete-foreign, damaged} would let every
   caller ask the same question. Cost: small, mostly mechanical.
3. **Compensation instead of a commit point.** `apply_version_changes`
   undoes by `restore_opt_links`, `undo_pour` and a second materialise
   (`version_change.cpp:420-428`, `:496-499`, `:570-600`), each written for one
   failure. None runs after a crash. An intent record and a single commit
   point (6.0 item 3) replace them with one forward or backward rule that
   also runs at the next start. Cost: moderate; the existing rollback tests
   (`tests/test_upgrade_rollback.cpp`) are the oracle for keeping behaviour.
4. **`materialise` has no owner.** It is called by install, uninstall, use,
   upgrade, source builds, root migration and the daemon, with no lock, and
   it decides from a snapshot it took at its start. Every concurrency defect
   in section 5 that involves the prefix comes back to this. The store lock
   (6.0) gives it one.
5. **`mark_keg_owned` returns quietly on a missing keg** (`store.cpp:210-216`)
   because `tests/test_cleanup.cpp:229` pins that as a no-op. In the pour
   path it turns "another process removed my keg" into a successful pour of
   nothing (the `txn-double-upgrade-current` trace ends with the first
   upgrade reporting success and no keg). The pour should check that its
   keg still exists after the receipt, whatever the helper does for
   cleanup's callers. Cost: one check.
6. **Unfinished kegs of a version nobody pours again stay forever.**
   `list_installed` skips marker kegs (`store.cpp:81`), so `den cleanup`
   never sees them; only a new pour of the same version removes one. A
   cleanup pass under the store lock (where a marker means a dead pourer)
   could remove them. Cost: small once the lock exists.
7. **`supervisor.cpp:492-497` treats any `waitpid` error other than `EINTR`
   as "reaped"**, so with `restart = always` a second child can be started
   next to a live first one; 6.1 item 5 covers it.

## 8. Unconfirmed suspicions

Each was read in the code; none was reproduced.

1. **Two `den services start <n>` at once start two supervisors.**
   `start_service` checks `pid_alive` on `sup.pid`, then removes the pid files
   (`supervisor.cpp:559-567`) before forking; if the first supervisor has
   already opened and locked `sup.pid`, the second command unlinks it and its
   supervisor locks a new inode, so both run and `stop_service` sees only
   the second. Not run: it needs two real supervisors and careful timing.
2. **A second `den daemon run` truncates the running daemon's pid file**
   (`daemon.cpp:954` opens with `O_TRUNC` before the `flock` at `:958`), after
   which `den daemon stop` reads pid 0 and refuses. Not run.
3. **Concurrent downloads of one bottle share `<sha>.<ext>.download`**
   (`fetch.cpp:26-48`). Both writers truncate and write the same file; one
   rename publishes it while the other may still be writing into the same
   inode. Every reader re-verifies the hash, so the expected outcome is a
   failed download, not a bad keg. Not run.
4. **Two root-env materialises writing `<n>%tmp` at the same instant**
   (`prefix_link.cpp:55`) can publish one writer's bytes under the other's
   rename. The model treats each ledger write as atomic; the lost ledger
   it does find (`txn-upgrade-mat-current`, section 5) comes from
   read-before-link, write-after-link, not from the shared temp name.
5. **`opt/.<n>.den-tmp` is shared** by concurrent `ensure_prefix_opt_link`
   and `release_prefix_opt_link` calls (`link.cpp:364`, `store.cpp:707`):
   one call can rename the other's temporary link. Expected effect: one
   call logs a failed repoint; the link names one of the two targets.
6. **Self-update leaves a mixed install after a crash between the binary
   rename and the replica copy** (I15). The new binary then cross-checks
   bottles against the previous release's `known_hashes.json`, which can
   turn verified bottles into degraded (or, with `trust.unattended=refuse`,
   held-back) installs until the next self-update. Not run: the sweep
   covers formulae and casks only.
7. **Linux.** The durability model's `RenameBeforeData` assumption is the
   conservative one; ext4's `auto_da_alloc` would make the replace-by-rename
   case safe there in practice. Nothing was run on Linux.

## 9. Coverage

Read in full: `src/provider/homebrew_provider.cpp` (1-560),
`src/store/store.{h,cpp}`, `src/store/link.cpp`, `src/store/prefix_link.cpp`,
`src/env/environment.cpp`, `src/env/version_change.{h,cpp}`,
`src/env/manifest.cpp`, `src/env/manifest_impl.h`, `src/core/file_lock.h`,
`src/selfupdate/selfupdate.cpp`, `src/daemon/upgrade_pass.cpp`.
Read in the parts named in the text: `src/cli/install.cpp` (1-420),
`src/supervisor/supervisor.cpp` (330-818), `src/cask/cask.cpp` (97-166,
400-422, 480-1367), `src/settings/settings.cpp` (195-330),
`src/trust/degraded_installs.cpp` (61-280), `src/daemon/daemon.cpp`
(320-345, 405-415, 930-1082), `src/build/relocate.cpp` (43-63, 945-1000),
`src/build/source_build.cpp` (415-480, 655-690), `src/tap/url_formula.cpp`
(1120-1168), `src/cli/cli.cpp` (1100-1170). Searched, not read:
`src/download/fetch.cpp`, `src/core/config.cpp`, `src/trust/unattended.*`.

Not read: `src/selfupdate/launchd_restart.cpp`, `src/migrate/*`,
`src/doctor/*`, `src/env/post_install.cpp`, `src/cask/uninstall_stanza.cpp`,
`src/index/*`, the source-build pipeline past the keg marker, the
non-Homebrew providers, `src/tap/tap.cpp` beyond its settings writes.

Modelled: section 4.1, to the bounds stated there; every TLC run is
exhaustive for its bound (`results/summary.txt`, 60 runs, Pueue task 1652).
Run on the real code: the crash sweep (Pueue task 1620) and races (tasks
1620 and 1657) of 4.4, on macOS 26 with a private prefix, in a scratch root
on the external APFS volume `scratch-root` names; the probes ran on the
internal SSD and that volume (task 1621). Build: `den_lib` and `den` at
`dc19a44`, Release (task 1619). No product code or existing test was
changed.

Not run: anything on Linux; a real power cut; real Mach-O relocation and
the linkage check (D10 is model only); real supervisors and pid reuse
(D11 is model only); a crash sweep of self-update; named environments;
a prefix shared with Homebrew; two `DEN_HOME`s on one Cellar on the real
code (modelled as `double_upgrade_ptmp`). No installed den, live
`~/.den`, service, remote host or network was touched; every run used a
scratch root under `scratch-root` or the session scratchpad, and TLC and
builds ran through Pueue with two workers.
