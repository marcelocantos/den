# Defect hunt — den — 2026-11-20

Run completed 2026-11-21 against `filler/defect-hunt-2026-11-20` at `d8d7c9d` (cut from `filler/t77-t58-on-origin`). The driver linked `libden_lib.a` built RelWithDebInfo in `/tmp/den-defect-build` (Pueue tasks 797 and 798, `cmake --build -j 2`). Every reproduction used a temporary directory. Nothing under the home directory, no installed den, and no remote host or network service was touched.

## What this tree does

den is a C++23 package and environment manager. `src/main.cpp` hands `argc`/`argv` to `Cli::run`. A pour takes a Homebrew formula or cask from the index, checks the bottle digest against the shipped replica (`src/trust`), fetches the archive with libcurl (or an anonymous GHCR blob), extracts it with libarchive, rewrites `@@HOMEBREW_*@@` placeholders, and links the keg into a prefix and into named environments (symlink sets described by manifests). A background daemon (`run_daemon`) refreshes the index, prefetches bottles, and, when `daemon.auto_upgrade` is on inside the upgrade window, applies upgrades. A built-in supervisor double-forks and `exec`s service argv; it does not call launchctl. Self-update downloads a GitHub release tarball, requires a `.sha256` asset, and `rename`s the extracted `den` onto the running binary.

What it persists, under `DEN_HOME` (default `~/.den/`):

- `config.json` — settings, including `trust.unattended` (default `"warn"`)
- `envs/` — environment manifests
- `cache/archives` — downloaded bottles
- `trust/known_hashes.json` — user override of the replica, first candidate
- `trust/degraded_installs.json` — degraded and refused installs
- `daemon_state.json`, `daemon.pid`, `daemon.log`
- `services/<name>/` — spec, `sup.pid`, `pid`, `state.json`, log
- `prefix/Cellar` — kegs, unless a legacy or migrated layout shares Homebrew's Cellar
- `DEN_RECEIPT.json` inside a keg den poured, pins, and `share/den/known_hashes.json` beside the binary

What it starts: libcurl; `otool`, `install_name_tool`, and `codesign` (Mach-O relocate); `patchelf` on ELF; `lsof` for in-use detection; `posix_spawn` / `execvp` with no shell for providers and service argv; bundled Portable Ruby for formula source builds; `/usr/sbin/installer` for cask pkgs; `git clone` for a remote tap; optional `osascript` notifications.

## Worst silent failure

The ranking that decided what was read first:

1. Bytes that are not the verified archive are installed as a finished keg, or as a replaced `den` binary, and the call returns success.
2. The trust ledger or `trust.unattended` is recorded as something other than what is on disk, so a later unattended pour proceeds or an audit disappears.
3. Relocation corrupts the bundled Ruby (or skips it) and the unpack marker is still written, so source builds keep using a bad interpreter.
4. A keg directory left behind before relocation finishes is treated as installed, placeholders and all.
5. In-use detection fails open, and the upgrade pass replaces a keg whose files are open.
6. Stopping a service reports success while the service process is still running, or signals whatever pid happens to be in `sup.pid`.

## Confirmed defects

### 1. extract_archive never returns a partial or padded tree as success

Severity: critical. Callers rename this tree into the Cellar, the cask stage, the Ruby bundle, and the `den` binary. A hash-valid archive whose extract short-writes becomes a toolchain that looks installed.

Mechanism: the header loop stops on any status other than `ARCHIVE_OK`, including a fatal short read, and then returns the files already accepted. `archive_write_data_block` and `archive_write_finish_entry` return values are ignored, so a failed write still appends the entry to `result.files`. libarchive pads a short member out to the size in the ustar header. `install_update_tarball` then requires only that `den` be a regular file: the release hash is checked on the tarball before this function runs (`selfupdate.cpp` around the `.sha256` asset check and the call at line 401), so a truncated download is refused, but any extract that returns a regular `den` is what gets renamed onto the binary.

File: `src/download/archive.cpp:213` (loop condition), `src/download/archive.cpp:283-289` (ignored write and data status). Consumer: `src/selfupdate/selfupdate.cpp:477-487`.

Reproduction (linked to `den_lib`; assertions are the desired behaviour and fail on this tree). Build a ustar whose only member is `payload` (or `den`) of 20000 bytes of `A`, then keep the first 15360 bytes of the 30720-byte archive. Observed 2026-11-21: `extract_archive` returned, listed one file, and wrote 20000 bytes of which 14848 were `A` (15360 minus the 512-byte header). `install_update_tarball` replaced an 8000-byte target with that padded file and did not throw. A complete gzip of the same member extracts all 20000 `A`s, so the extractor can do this correctly. A second complete archive, extracted into a destination where `payload` already exists as a directory, also returns success, lists `payload`, and leaves the directory in place.

```cpp
#include "download/archive.h"
#include "selfupdate/selfupdate.h"

#include <fstream>
#include <string>

// truncated is the ustar described above; full is the uncut gzip of the same member.
std::string slurp(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void archive_must_not_pad_a_short_member() {
    const std::string payload(20000, 'A');
    bool threw = false;
    try {
        den::extract_archive(truncated, dest);
    } catch (const std::exception&) {
        threw = true;
    }
    // Desired: throw, and leave no full-sized padded file.
    // Observed: threw == false, slurp(dest/"payload").size() == 20000,
    // count of 'A' == 14848.
    assert(threw);
}

void selfupdate_must_not_install_a_padded_extract() {
    const auto exe = work / "den";
    std::ofstream(exe, std::ios::binary) << std::string(8000, 'Z');
    den::install_update_tarball(truncated_named_den, exe, false);
    assert(slurp(exe) == std::string(20000, 'A')); // observed: 14848 'A' then padding
}

void extract_must_not_claim_a_directory_collision() {
    std::filesystem::create_directories(dest / "payload");
    auto result = den::extract_archive(full_gzip, dest); // must throw
    assert(false); // observed: returns, result.files lists payload, payload/ is still a directory
}
```

Smallest fix: if `archive_write_data_block` or `archive_write_finish_entry` is not `ARCHIVE_OK`, or the final `archive_read_next_header` is not `ARCHIVE_EOF`, throw `ArchiveError` and delete `dest`. Count bytes written and require them to equal `archive_entry_size` before recording the path. `install_update_tarball` should also refuse a `den` whose size does not match the member size, but the extract failure is the one check every caller needs.

### 2. relocate_ruby never changes a binary's length or the bytes after a replaced prefix, and never returns after skipping the relocation

Severity: critical. Source builds and `den_build.rb` run this interpreter. The failure is sticky: `ensure_ruby_bundle_embedded` calls `relocate_ruby` and then always writes `.unpacked` (`src/ruby/bundle.cpp:80-96`).

Mechanism: `replace_binary` calls `std::string::replace`, which shrinks the buffer, then writes NUL at `data[pos + i]` for `i` in `[to.size(), from.size())`. Those indexes land in the bytes that slid forward, or past `size()` when the match reaches the end of the buffer. The original prefix baked into the bundle is 57 bytes (`/opt/homebrew/Library/Homebrew/vendor/portable-ruby/4.0.2`). A short `ruby_dir` is the usual case, so every occurrence is corrupted and the file gets shorter. A longer prefix logs and returns without throwing, leaving the original prefix in the binary. No test in the tree names `relocate_ruby`.

File: `src/build/relocate.cpp:83-101` (`replace_binary`), `src/build/relocate.cpp:984-992` (long prefix returns). `write_file` at `src/build/relocate.cpp:42-50` does not check the stream before `rename`.

Reproduction. `original` is the 57-byte prefix above. Observed: a file `HEAD ` + original + `TRAILER-SHOULD-SURVIVE-1234567890` (95 bytes) under `/tmp/dnrb/ruby/bin/ruby` became 47 bytes, the trailer was gone, and `relocate_ruby` did not throw. The same bytes under a 76-character directory were unchanged and the function returned. A file whose entire content was `original`, relocated to a 9-character directory, shrank to 9 bytes and the child did not die (this RelWithDebInfo libc++ did not trap the past-the-end `operator[]`).

```cpp
#include "build/relocate.h"

void ruby_prefix_keeps_its_neighbours() {
    const std::string original =
        "/opt/homebrew/Library/Homebrew/vendor/portable-ruby/4.0.2";
    const std::string trailer = "TRAILER-SHOULD-SURVIVE-1234567890";
    // ruby_dir is shorter than original, e.g. "/tmp/dnrb", with ruby/bin/ruby
    // containing ("HEAD " + original + trailer).
    den::relocate_ruby(ruby_dir, original);
    auto after = slurp(ruby_dir / "ruby" / "bin" / "ruby");
    assert(after.size() == std::string("HEAD ").size() + original.size() + trailer.size());
    assert(after.find(trailer) != std::string::npos);
}

void ruby_longer_prefix_fails_closed() {
    bool threw = false;
    try {
        den::relocate_ruby(long_dir, original); // long_dir.string().size() > 57
    } catch (const std::exception&) {
        threw = true;
    }
    assert(threw); // observed: returns, file still holds original
}
```

Smallest fix: overwrite in place. Copy `to` over the match and set the rest of the original span to NUL; do not call `string::replace`; advance `pos` by `from.size()`. If `to.size() > from.size()`, or the file write fails, throw. Write `.unpacked` only after `relocate_ruby` returns normally, and make the long-prefix path throw.

### 3. A settings mutation never replaces an unreadable config.json with defaults

Severity: high. `trust.unattended` defaults to `"warn"`. Replacing a corrupt file that had `"refuse"` turns the next unattended pour of a single-source bottle back on. `set_setting` uses `load_json_strict` and refuses a corrupt file; `read_settings` does not, and `tap_add` / `tap_remove` write the whole document back.

Mechanism: `load_json` turns a parse error into `{}` and a warning. `read_settings` then deserialises that empty object into a default `Settings` (the deserialise catch does the same). `tap_add` copies a local tap directory, then `read_settings` + `write_settings`. Manifest updates do the opposite: a corrupt manifest throws, so the read-modify-write cannot clobber it (`src/env/manifest.cpp` around the parse).

File: `src/settings/settings.cpp:193-198` and `src/settings/settings.cpp:296-304`. Writer: `src/tap/tap.cpp:249-252`.

Reproduction. A valid `{"trust":{"unattended":"refuse"}}` survived `tap_add` of a local directory (control). The same object truncated to `{ "trust": { "unattended": "refuse" ` did not: `tap_add` returned, and the new `config.json` (536 bytes) contained `warn` and not `refuse`.

```cpp
#include "tap/tap.h"

void tap_add_keeps_a_corrupt_config_intact() {
    std::ofstream(cfg.den_home / "config.json") << "{ \"trust\": { \"unattended\": \"refuse\" ";
    bool threw = false;
    try {
        den::tap_add(cfg, "example/tap", local_tap_dir.string()); // a real directory, no git URL
    } catch (const std::exception&) {
        threw = true;
    }
    auto after = slurp(cfg.den_home / "config.json");
    assert(threw);
    assert(after.find("refuse") != std::string::npos); // observed: threw == false, "warn", no "refuse"
}
```

Smallest fix: make `load_json` / `read_settings` throw on a file that exists but is unreadable or invalid, the way `load_json_strict` and `read_manifest` already do. Writers must not run after that throw.

### 4. accept_refused_install never returns true unless the accepted state is durable

Severity: high. `den trust accept` is the switch that lets one held bottle through an unattended refuse policy. A true return that did not hit disk leaves the entry `refused` while the operator thinks it was accepted. The next unattended run holds the bottle again, or a later reader disagrees with the command that just succeeded.

Mechanism: the function sets `state` to `accepted` in memory, calls `write_ledger`, and returns true. `write_ledger` logs and returns on an `ofstream` failure or a failed `rename`. It does not throw. The header's false return is only for "no refused entry".

File: `src/trust/degraded_installs.cpp:54-76` (`write_ledger`), `src/trust/degraded_installs.cpp:179-196` (`accept_refused_install`).

Reproduction. Ledger at `den_home/trust/degraded_installs.json` with `hello@1.0` in state `refused`. Mode of the trust directory `0555`, file `0444`. Observed: `accept_refused_install` returned true, did not throw, and the file still said `refused`.

```cpp
#include "trust/degraded_installs.h"

void accept_is_durable() {
    // write the refused ledger, then chmod the trust directory u-w (file stays readable).
    bool ok = den::accept_refused_install(cfg, "hello", "1.0");
    auto after = slurp(den::degraded_installs_path(cfg));
    assert(ok == (after.find("\"accepted\"") != std::string::npos));
    // observed: ok == true and the file still contains "refused"
}
```

Smallest fix: `write_ledger` returns false or throws when the temp file or the rename fails. `accept_refused_install` returns false (or throws) in that case and does not report success. Restore the directory mode in the test.

The following install overwriting an `accepted` entry with a degraded one is what `degraded_installs.h:26-27` describes. That overwrite is not this defect.

### 5. A pour never treats a directory that relocation did not finish as installed

Severity: high. `is_installed` is `exists && is_directory` (`src/store/store.cpp:31-34`). `install_one` returns before fetch, trust, extract, and `relocate_bottle` when that is true (`src/provider/homebrew_provider.cpp:97-103`), and `HomebrewProvider::install` skips the same way at line 431. A crash after `rename` into the Cellar and before relocation finishes leaves `@@HOMEBREW_PREFIX@@` on a path the next install will link. The relocate catch removes the keg only when a C++ exception unwinds, not when the process is killed.

Reproduction. `cfg.store/hello/1.0/bin/hello` contains `prefix=@@HOMEBREW_PREFIX@@`. Package `hello` 1.0, no archives. Observed: `pour_formula_keg` returned false and did not throw; the placeholder was still in the file. `ensure_prefix_opt_link` may add `prefix/opt/hello`. It does not relocate.

```cpp
#include "provider/homebrew_provider.h"

void unfinished_keg_is_not_installed() {
    write(cfg.store / "hello" / "1.0" / "bin" / "hello", "prefix=@@HOMEBREW_PREFIX@@\n");
    den::Package pkg;
    pkg.name = "hello";
    pkg.version = "1.0";
    bool newly = den::pour_formula_keg(cfg, pkg);
    auto body = slurp(cfg.store / "hello" / "1.0" / "bin" / "hello");
    assert(body.find("@@HOMEBREW_PREFIX@@") == std::string::npos);
    // observed: newly == false, placeholder still present
}
```

Smallest fix: write a partial marker into the staged tree before `rename` into the Cellar, and delete it only after `relocate_bottle` and `mark_keg_owned` both succeed. `is_installed` is false while the marker is present, and the next pour removes that keg and extracts again. Do not treat every receipt-less directory as den's: a legacy shared Cellar holds Homebrew kegs that den must not steal. The marker, carried by the rename, is the crash window den itself creates.

### 6. An upgrade never proceeds when in-use detection did not run

Severity: high. With the file held open and `PATH=/usr/bin:/bin`, `files_in_use_under` returned nothing and `run_upgrade_pass` called `apply` and recorded the upgrade. The same process with `PATH=/usr/sbin:/usr/bin:/bin` saw the open file (`seen=1`), so the `lsof` parser works. A launchd job whose path includes `/usr/sbin` gets luckier; a spawn failure, a stripped `PATH`, or a missing `lsof` takes the same empty return. The pass cannot tell "nothing is open" from "the probe did not run". `tests/test_upgrade_dependents.cpp` allows a host without `lsof`.

Mechanism: `posix_spawnp` of `lsof` on failure logs "assuming files not in use" and returns the empty set (`src/daemon/inuse.cpp:135-139`). The header documents that as the caller's choice (`src/daemon/inuse.h:20-23`). `run_upgrade_pass` treats an empty vector as free and applies (`src/daemon/upgrade_pass.cpp:114-128`). The daemon and the CLI both pass a real `apply`.

```cpp
#include "daemon/inuse.h"
#include "daemon/upgrade_pass.h"

#include <fcntl.h>

void upgrade_defers_when_lsof_did_not_run() {
    int fd = ::open(keg_file.c_str(), O_RDONLY); // keg_file under cellar/pkg/1.0/bin/tool
    ::setenv("PATH", "/usr/bin:/bin", 1);
    auto blind = den::files_in_use_under(cellar / "pkg" / "1.0");
    den::DaemonState state;
    state.pending.push_back({"pkg", "1.0", "2.0", 0, 0});
    int calls = 0;
    auto pass = den::run_upgrade_pass(cellar, den_home, state, [&](const den::PendingUpgrade&) {
        ++calls;
    });
    assert(blind.empty() == false || calls == 0);
    // observed: blind.empty(), calls == 1, pass.applied.size() == 1, deferred empty
    ::close(fd);
}
```

Smallest fix: return a tri-state (in use, not in use, unknown) from the probe, and have `run_upgrade_pass` defer on unknown the same way it defers on a held file. A warning is not a decision.

### 7. stop_service never reports success while the service child is still alive

Severity: high. The CLI prints that the service stopped, and `service_status.running` follows only the supervisor pid. The child is reparented and keeps running. The next start forks a second copy.

Mechanism: the supervisor `fork`/`exec`s the service and, on `SIGTERM`, forwards the signal (`src/supervisor/supervisor.cpp:422-448` and the `g_stop` branch). `stop_service` sends `SIGTERM` to the supervisor pid only. When the timeout expires it `SIGKILL`s that pid, sleeps 200ms, deletes both pid files, and returns whether the supervisor pid is gone (`src/supervisor/supervisor.cpp:599-632`). `SIGKILL` is not caught, so the forward never runs. `timeout_secs == 0` skips the wait because `timeout_ms` is zero; a stuck supervisor hits the same branch. Observed with `timeout_secs == 1` after `SIGSTOP` on the supervisor (so the `SIGTERM` could not be handled): `stop_service` returned true, supervisor 12098 was dead, `/bin/sleep 300` child 12099 was alive. The driver then killed 12099.

```cpp
#include "supervisor/supervisor.h"
#include <signal.h>

void stop_reaps_the_child() {
    den::ServiceSpec spec;
    spec.name = "reprosleep";
    spec.argv = {"/bin/sleep", "300"};
    spec.restart = den::RestartPolicy::Never;
    assert(den::start_service(cfg, spec));
    // wait until services/reprosleep/pid exists and kill(pid, 0) == 0
    ::kill(sup_pid, SIGSTOP);
    bool stopped = den::stop_service(cfg, spec.name, 1);
    assert(stopped);
    assert(::kill(svc_pid, 0) != 0); // observed: stopped == true and the sleeper is still alive
    ::kill(svc_pid, SIGKILL);        // the reproduction must not leave it behind
}
```

Smallest fix: the service stays in the supervisor's process group (the grandchild already called `setsid`). On stop, signal the group, or the pid recorded in `pid`, and do not return true or delete pid files until that child has been waited out or killed. `SIGKILL` of the supervisor alone is not a stop.

### 8. stop_service never signals a process that is not the supervisor holding sup.pid

Severity: high. `sup.pid` is an unchecked `write` of a pid (`src/supervisor/supervisor.cpp:395`). There is no flock and no start token before `kill`. A recycled pid, or a pid written into the file, receives `SIGTERM` and then `SIGKILL`.

Reproduction. A double-forked `/bin/sleep 300` (reparented, so it is not the caller's zombie) had its pid written to `services/planted/sup.pid`. No supervisor was started. Observed: `stop_service(cfg, "planted", 2)` returned true and the sleeper was dead. The first attempt, where the sleeper was still the caller's child, also delivered `SIGTERM` (wait status 15) but returned false because `kill(pid, 0)` is true for a zombie the caller has not reaped. The reparented run is the one that matches "reports success".

```cpp
void stop_does_not_signal_a_planted_pid() {
    pid_t sleeper = reparented_sleep(); // fork, fork, execl /bin/sleep 300; parent reaps the middle
    write(cfg.den_home / "services" / "planted" / "sup.pid", std::to_string(sleeper) + "\n");
    den::stop_service(cfg, "planted", 2);
    assert(::kill(sleeper, 0) == 0); // observed: returns true, sleeper is dead
}
```

Smallest fix: the supervisor already holds `LOCK_EX` on `sup.pid` until it exits. `stop_service` opens that file and tries `LOCK_EX|LOCK_NB`. If the lock is acquired, the supervisor is gone and the recorded pid must not be signalled (it may have been reused). If the lock is busy, the holder is the supervisor, and that is the pid to signal.

### 9. A failed daemon-state write never replaces the previous state

Severity: medium. The next maintenance cycle reads this file and, on any exception, warns and returns an empty `DaemonState` (`src/daemon/daemon.cpp:316-319`). Deferred upgrades and errors disappear. In-use is checked again at apply time, which is why this is below the probe fail-open, but a partial rename still destroys a good file and the read pretends there was nothing to remember.

Mechanism: `write_daemon_state` writes `daemon_state.json.tmp` with an `ofstream`, does not check the stream after `operator<<`, and `rename`s it onto the state file (`src/daemon/daemon.cpp:401-416`). The `catch` only covers open and rename exceptions. Contrast `write_manifest`, which checks the stream before rename.

Reproduction, in a child so `RLIMIT_FSIZE` cannot kill the driver. Ignore `SIGXFSZ`, write a state whose `errors` hold 4000 bytes (file was 4153 bytes), set `RLIMIT_FSIZE` to 512, write a larger state. Observed: the function did not throw (the child exited 10), the file was 512 bytes, and `read_daemon_state` returned `errors.size() == 0`.

```cpp
#include "daemon/daemon.h"
#include <sys/resource.h>

void state_write_keeps_the_previous_file() {
    den::DaemonState good;
    good.errors.push_back(std::string(4000, 'G'));
    den::write_daemon_state(home, good);
    auto before = std::filesystem::file_size(home / "daemon_state.json");
    signal(SIGXFSZ, SIG_IGN);
    struct rlimit lim {512, 512};
    setrlimit(RLIMIT_FSIZE, &lim);
    den::DaemonState bad;
    for (int i = 0; i < 40; ++i)
        bad.errors.push_back(std::string(200, 'E'));
    den::write_daemon_state(home, bad);
    auto after = std::filesystem::file_size(home / "daemon_state.json");
    assert(after >= before); // observed: before == 4153, after == 512, reread errors == 0
}
```

Smallest fix: check the stream (and `fail()`) after the write, `fsync` the descriptor, and rename only then. On failure, remove the temp file and leave the previous state. A state file that does not parse should surface in `state.errors`, not look like a fresh daemon.

## Unconfirmed suspicions

These were read or tried and did not meet the bar.

- A gzip truncated to 64 bytes of 123 fails closed. `extract_archive` throws `ArchiveError` "truncated gzip input" and writes nothing. The silent case is a member that starts, not a header that does not.
- `codesign_adhoc` only warns when `codesign` fails (`src/build/relocate.cpp` around the ad-hoc sign). Not reproduced: it needs a Mach-O and a `PATH` that shadows `codesign` with a failing stub. `unresolved_macho_placeholders` does not look at the signature. An `install_name_tool` failure that leaves `@@HOMEBREW_` placeholders still throws, and the pour's exception path removes the keg. That path is not a silent success.
- `write_file` renames without checking the stream (`src/build/relocate.cpp:42-50`). The Ruby reproduction's write succeeded, so a short write was not shown. The same pattern is confirmed for daemon state, above.
- Degraded-install ledger updates have no lock. Two writers can lose a line. A barrier race was not run; the accept failure is the confirmed write bug.
- `save_json_atomic` and `write_manifest` rename without `fsync`. A crash between write and durability was not shown. Manifest parse failure does fail closed, unlike settings.
- `archive.url.find("ghcr.io")` also matches a host that merely contains that substring, and `ghcr_repo_path` rewrites the first `@`. Not stood up: a non-empty sha256 is still verified, so a wrong host should fail the digest rather than install other bytes. Empty sha and `no_check` skip verification (`src/download/fetch.cpp`). That skip is intentional for casks and was not given a malicious archive.
- `keg_name` / `package_path` do not reject `..` before the pour writes. `is_valid_package_name` does, on the prefix-link path. A name that gets past `install_one` and escapes the Cellar was not produced.
- `run_upgrade_pass` builds `cellar / pu.name / pu.installed` and its "relative name" comment is stronger than the check (only empty strings are skipped). A `..` component was not fed through `compute_pending`.
- A null `apply` still marks the upgrade applied (`upgrade_pass.cpp:128-159`). The daemon and the CLI both set `apply`. Not treated as a product defect.
- `waitpid` returning an error other than `EINTR` sets `reaped` and can restart while the child lives (`supervisor.cpp` around 480). Not hit. `ECHILD` is a narrow window.
- `pid_alive` treats `EPERM` as alive, so a stale pid the user cannot signal blocks stop and start. Not planted.
- `service_dir` uses the service name with no extra sanitising. A `../../` spec was not resolved through the CLI.
- Cask rollback stores the backup under `backup_dir / dest.filename()` only, so two apps with the same basename share one backup (`src/cask/cask.cpp` in the swap path). Not run. `src/cask/uninstall_stanza.cpp` was not read.
- HTTP redirect to `file://`. libcurl's default redirect protocols were not re-checked against this Mac's libcurl 8.7.1. `file://` is allowed on the initial URL on purpose for taps and tests.
- Uppercase versus lowercase sha256 fails closed on compare (`hash_file` is lowercase). Not a silent install. The replica parser accepts only lowercase hex.
- `record_degraded_install` dropping `state` is the one-shot accept the header describes. Not filed.

## Coverage

Read against the ranking above, not as a tour of every file.

Read in full: `src/download/` (`archive`, `fetch`, `http`, `sha256`, headers included), `src/trust/` (`trust_model`, `unattended`, `degraded_installs`), `src/provider/homebrew_provider.cpp`, `src/daemon/upgrade_pass.cpp`, `src/daemon/inuse.h` and the macOS path of `inuse.cpp` through `files_in_use_under`, `src/supervisor/supervisor.cpp` and its header, `src/settings/settings.cpp` through `set_setting`, `src/ruby/bundle.cpp`, `src/tap/tap.cpp` `tap_add` / `tap_remove`, the manifest read/write in `src/env/manifest.cpp`, and `src/selfupdate/selfupdate.cpp` through `install_update_tarball` (the file is 529 lines).

Read in part: `src/build/relocate.cpp` (1063 lines) for `replace_binary`, `write_file`, `codesign_adhoc`, the end of `relocate_bottle`, and `relocate_ruby`. The ELF fixup and the text-placeholder walk were not read line by line. `src/store/store.cpp` (694) through `installed_version_scheme` and the `is_installed` / receipt helpers; cleanup after that was not. `src/daemon/daemon.cpp` (1020) for state I/O, the apply hook, and the maintenance loop; `compute_pending`'s body was not. `src/cask/cask.cpp` (1340) for stage, pkg install, and the swap/rollback; not the rest. `src/store/link.cpp` for `ensure_prefix_opt_link` and the package-name check. `src/cli/cli.cpp` (2046) only at the services start/stop site and the daemon `apply` wiring. `src/build/source_build.cpp` (830) only the `popen` / `std::system` helpers at the top. `src/core/config.cpp` for `detect` and `set_prefix`.

Not read: `src/build/macho_fixup.cpp` (380), `src/build/macho_scan.cpp` (275), `src/cask/uninstall_stanza.cpp` (602), `src/tap/url_formula.cpp` (1167), `src/index/index_cache.cpp` (651), `src/index/sat_solver.cpp` (388), `src/migrate/migrate.cpp` (880), `src/migrate/migrate_prefix.cpp` (1772), `src/doctor/doctor.cpp` (988), `src/env/environment.cpp` (818), the formula parser, and `tests/corpus`. The Linux `/proc` branch of `inuse.cpp` was not the path under test. Older audits were not used as a finding list. `agents-guide.md` was not read. There is no `AGENTS.md` in this worktree; `CLAUDE.md`, `~/.claude/cpp.md`, and `~/.claude/defensive-coding.md` were.
