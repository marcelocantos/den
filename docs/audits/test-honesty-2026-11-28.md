# Test honesty, 2026-11-28

Read-only audit of the test suite and the gates against this worktree
(`filler/audit-tests-2026-11-28`, `bcd4ad3`). Every finding is **by reading**.
Nothing was built, tested, installed, or run. `den` was not executed. The
installed prefix was not opened.

The ledger audit on this same tree (`b9e99dc`, `docs/audits/ledger-2026-11-28.md`)
found eight achieved targets whose code does not do what they claim: **T12,
T13, T16, T51, T54, T64, T72, T73.3**. T51 and T72 are one mechanism. This
report answers which tests and gates let those eight stay green, then the
other places the suite cannot fail.

`CMakeLists.txt:78-87` compiles every `tests/*.cpp` into one binary,
`den_tests`, and registers one CTest test. Doctest exits 0 when no assertion
fails. `MESSAGE` plus `return`, `WARN`, `CHECK(true)`, and `doctest::skip(true)`
all leave that exit code at 0, so `make test` and CI's `ctest` stay green.

## Which tests let the eight stay green

| Target | What the code does (ledger, confirmed here) | What the suite checks | Why that stays green |
|---|---|---|---|
| T51, T72 | `run_upgrade_pass` records a deferral or clears the pending row. It does not pour (`src/daemon/upgrade_pass.cpp:71-76`). | `tests/test_upgrade_deferral.cpp` checks `result.applied` / `result.deferred`. `tests/harness/smoke.sh:751-769` checks that `den daemon status` prints `daemon`. | The test creates both kegs, then reads the vector the function pushes. The harness never holds a file open. |
| T13 | The maintenance tick logs three TODOs and does not refresh the index, discover outdated packages, or download bottles (`src/daemon/daemon.cpp:403-416`). | `tests/test_cli.cpp:199-211` and `tests/test_settings.cpp` round-trip the `daemon.auto_upgrade` setting. | No test calls the tick. The pending list the deferral tests use is built by the test. |
| T64 | `install_one` does call `cross_check_hashes` (`src/provider/homebrew_provider.cpp:69-94`). The shipped replica has twelve digests, all for `tree` 2.3.2 and `jq` 1.8.2 (`data/known_hashes.json:7-18`). Any other formula is `WarnProceed`. | `tests/test_trust_model.cpp` feeds hashes the test invented. The "real install path" cases call `replica_lookup` on a map the test built. An empty map expecting `WarnProceed` is a passing case (`:122-130`). | A missing replica entry is the success path. `install_one` is not called. The replica file's key set is not asserted. |
| T54 | `build_from_source` spawns bundled Ruby, then `brew ruby`, and only then the native parser (`src/build/source_build.cpp:227-295`). | `tests/test_portable_ruby.cpp` requires the Ruby manifest. `tests/test_source_build_smoke.cpp:71-86` checks that function pointers are non-null. The "no Ruby" workflow never looks for a Ruby process. | Deleting `src/ruby/` fails the manifest test. A Ruby spawn fails nothing. |
| T12 | Casks are indexed and extracted like portable bottles. There is no `--cask` install and no `.app` staging. | `tests/test_migration_fixture.cpp:331-368` scans a fixture Caskroom and records tokens in the manifest. | That is migrate bookkeeping. No test installs a cask. |
| T16 | `den services` drives the in-process supervisor. It does not load launchd plists. | `tests/test_supervisor_e2e.cpp:317-330` asserts a `launchctl` spy was **not** invoked. | The suite locks the replacement. It has no assertion of the launchd behaviour the achieved sentence names, so that sentence had nothing that could go red. |
| T73.3 | `release-candidate.yml` publishes a prerelease after the Linux harness only (`:230-232`). | The macOS gate is a checkbox on promotion (`promote-rc.yml:22-25`, `:57-69`), which is a later workflow. | The prerelease job's `needs` list has no macOS result. The Linux harness that does gate it treats the T72 step as a string check and turns several feature failures into `SKIP`. |

## An applied upgrade replaces the keg

**Severity: high.** T51 and T72 say a deferred upgrade is poured once the
holding process exits. A green run of the only test that claims to watch
that pour leaves both kegs as the shell stubs the test wrote. Users can be
told an upgrade was applied while the installed bytes are unchanged.

`tests/test_upgrade_deferral.cpp:113-115` creates `openssl` 3.2.0 and 3.3.0
before the call. `:145-176` then requires `result2.applied` to contain
`openssl`. `run_upgrade_pass` reaches that vector by pushing the pending
entry (`src/daemon/upgrade_pass.cpp:71-76`) after `files_in_use_under`
returns empty. The comment in the function says the pour belongs to the
install pipeline. Nothing in `src/daemon/` calls `install_packages` or
`HomebrewProvider::install`.

The same shape is the second case (`tests/test_upgrade_deferral.cpp:193-208`).

The third case turns a missing deferral into success (`:261-266`): when
`loaded.deferred` is empty it prints a message and `return`s. An in-use
detection miss, or a `write_daemon_state` that drops `deferred`, passes
this case. The first case still has `CHECK(result.deferred.size() == 1)`
(`:149`), so a total detection failure can still redden the binary. The
third case on its own cannot.

`tests/test_inuse_detection.cpp` does call `den::is_file_in_use` and
`files_in_use_under`. Those checks can fail. They do not pour. The parent
sleeps 50 ms (`:128`) and hopes the child has opened the file; the child
never signals readiness first (`:113-117`). That can flake into a failure.
It cannot flake into a pour.

`tests/test_outdated_reports_deferral.cpp:71-95` checks that a
`DaemonState` the test filled prints `curl` and one of `deferred` / `in use`
/ `DEFERRED`. `DAEMON_STATE_HAS_DEFERRED` is set (`src/daemon/daemon.h:36`),
so the cases run. They cover the printer. The ledger's reporting half is
the half that exists.

`tests/harness/smoke.sh:751-769` is the step the release harness runs for
T72. It passes when `den outdated` produced any output or exited 0, and
`den daemon status` exited 0 and the output matches `/daemon/i`. The comment
at `:746-747` says a real deferral cannot be forced in the sandbox.

`tests/test_cli.cpp:277-282` checks that a fresh home prints `not running`.
`tests/test_settings.cpp` (read in full) round-trips the bool at `:58`,
`:67`, `:83`, and `:101-104`. Neither starts a tick.

Smallest honest change, paste over the apply checks in
`tests/test_upgrade_deferral.cpp` (both cases). It fails on this tree
because the pass does not replace the stub:

```cpp
// The test created this file (make_fake_keg writes "echo <version>").
// result.applied is the pending row pushed at upgrade_pass.cpp:76.
// A pour replaces the stub. Reading it back is the check.
{
    std::ifstream in(cellar / "openssl" / "3.3.0" / "bin" / "openssl");
    std::string body((std::istreambuf_iterator<char>(in)), {});
    CHECK(body.find("echo 3.3.0") == std::string::npos);
    CHECK_FALSE(fs::exists(cellar / "openssl" / "3.2.0" / "bin" / "openssl"));
}
```

Use `tree` / `2.2.0` / `2.1.1` in the second case. And replace the empty
early return at `:261-266` with `REQUIRE_FALSE(loaded.deferred.empty());`.

Confirming command, not run: `ctest --test-dir build -R den_tests` is one
binary; doctest filter `[upgrade_deferral]`.

## The maintenance tick discovers work

**Severity: high.** T13 says the daemon refreshes the formula index,
downloads bottles for outdated packages, and auto-upgrades inside a window.
The tick is three log lines (`src/daemon/daemon.cpp:403-416`). `state.pending`
is whatever was already in `daemon_state.json`. The deferral tests push onto
that vector themselves (`tests/test_upgrade_deferral.cpp:119`), so they
cannot notice that the tick never fills it.

`run_daemon` (`src/daemon/daemon.cpp:348`) sleeps `interval_secs` or the
default before the tick, and a zero setting is replaced by the default
(`:381-382`). There is no `run_maintenance_cycle` a test can call without
sleeping. `tests/test_cli.cpp:199-204` asserts that `den set
daemon.auto_upgrade true` echoes the key. The comment at `:191-197` records
that the stored value is a string the bool reader does not pick up, and the
test still passes on the echo. `tests/test_settings.cpp` (read in full) does
round-trip `daemon.auto_upgrade` as a bool: `write_settings` then
`read_settings` (`:58`, `:67`), `get_setting` (`:83`), and `set_setting`
then `read_settings` (`:101-104`, `:123-128`). Those checks can fail. They
still never enter the tick.

Smallest honest change: extract the body at `daemon.cpp:399-452` as
`DaemonState run_maintenance_cycle(const Config&, DaemonState)` and add:

```cpp
TEST_CASE("maintenance cycle discovers an outdated keg") {
    // Cellar holds curl 8.5.0. Index (written into DEN_HOME by the test)
    // says 8.6.0. auto_upgrade and auto_download are on.
    DaemonState before; // pending empty
    DaemonState after = run_maintenance_cycle(cfg, before);
    REQUIRE(after.pending.size() == 1);
    CHECK(after.pending[0].name == "curl");
    CHECK(after.pending[0].available == "8.6.0");
    // auto_download created a cache entry whose sha matches the index.
    CHECK(fs::exists(cfg.cache / "archives" / "curl-8.6.0.tar.gz"));
}
```

Until that function exists the case cannot be compiled, which is the honest
state: the tick is not a testable unit. The three `TODO` comments are the
whole implementation.

## The replica the install consults has an entry for the formula

**Severity: high.** T64's acceptance is that every install consults an
independent replica, disagreement refuses, and one unreachable source warns.
The decision table in `tests/test_trust_model.cpp:39-80` matches
`cross_check_hashes` and can fail if that function's branches move. The
cases labelled "real install path" (`:94-130`) do not call `install_one`.
They build a `std::map`, call `replica_lookup`, and call `cross_check_hashes`
again. `:122-130` uses an empty map for `ffmpeg` and requires
`TrustDecision::WarnProceed`. That is the branch `install_one` takes for
every formula other than `tree` and `jq` (`homebrew_provider.cpp:88-89`,
`data/known_hashes.json:7-18`). The test encodes the coverage gap as the
expected success.

`tests/test_doctor_trust.cpp:88-94` is `doctor()` followed by `CHECK(true)`.
The only way it fails is an exception. `:235-253` writes a one-entry replica
under the temp home and checks the substring `entries: 1`. The shipped file
is not opened. `build_trust_report` pushes `cross-source-hash-agreement`
whenever the replica loaded (`src/doctor/trust_checks.cpp:75-77`), which
makes the "T44 not yet wired" warning unreachable (`:110-111`). The unit
case at `tests/test_doctor_trust.cpp:186-201` feeds a hand-built
`TrustReport` with an empty layer list, so it still sees the warning. The
report `check_trust_model` actually builds does not take that path.

`scripts/replica_verify.py` is the gate that is supposed to keep the replica
honest:

- The formula set is the set of keys already in the snapshot (`:94-97`).
  A formula that was never added is never fetched.
- An empty snapshot returns 0 (`:98-100`).
- A formulae.brew.sh failure prints `WARN` and `continue`s (`:110-113`).
  If every fetch fails, `changed` stays 0 and the process returns 0 (`:142-144`).
- Unchanged keys are not re-downloaded (`:117-118`). A digest that was
  committed without a GHCR check stays until the API hash changes.

`verify_diff_entry` itself hashes the file (`src/trust/trust_model.cpp:180-195`)
and `den replica-verify` returns non-zero on mismatch (`src/cli/cli.cpp:846-857`).
`tests/test_replica_diff_verify.cpp` (read in full) checks that function
against strings the test hashed with `hash_string`. The batch cases (`:134-184`)
reimplement the loop locally; they do not run `scripts/replica_verify.py`.
The hash compare is real. It does not constrain `data/known_hashes.json`.

`local_replica_path` (`src/trust/trust_model.cpp:110-123`) returns the first
existing file among `den_home/trust/known_hashes.json`,
`../share/den/known_hashes.json`, `/usr/local/share/den/known_hashes.json`,
and `data/known_hashes.json`. A dev run can bind to the installed prefix's
copy before the repo file. No test asserts the search order.

Smallest honest change, in `tests/test_trust_model.cpp`. The names are a
frozen list, not the file's own key set:

```cpp
TEST_CASE("shipped replica covers the install set, not only tree and jq") {
    auto path = fs::path(DEN_CORPUS_DIR).parent_path().parent_path().parent_path()
                / "data" / "known_hashes.json";
    std::ifstream in(path);
    REQUIRE(in);
    auto doc = nlohmann::json::parse(in);
    std::set<std::string> formulae;
    for (auto it = doc["hashes"].begin(); it != doc["hashes"].end(); ++it) {
        auto key = it.key();
        formulae.insert(key.substr(0, key.find("--")));
    }
    for (const char* name : {"curl", "openssl", "git", "wget", "cmake"}) {
        CHECK_MESSAGE(formulae.count(name) == 1,
                      "no replica digest for " << name);
    }
}

TEST_CASE("install_one refuses when the replica disagrees") {
    // Seed cfg.den_home/trust/known_hashes.json (candidate 1) with a digest
    // that is not pkg.archives[tag].sha256. Expect UserError. install_one
    // throws before download (homebrew_provider.cpp:91-93).
    CHECK_THROWS_AS(install_one(cfg, pkg), UserError);
}
```

And in `scripts/replica_verify.py`, a fetch exception increments `failures`
instead of `continue`, and an empty `formulae` list returns 1.

Confirming command, not run: `python3 scripts/replica_verify.py` with
`formulae.brew.sh` blocked (expect exit 1; today exit 0). Do not run it
against the network from this audit.

## A native source build does not spawn Ruby

**Severity: high.** T54's name is that no Ruby process is ever spawned and
`src/ruby/` is deleted. The context on the target says the opposite and
that the target should have been set aside. The suite enforces the context.

`tests/test_portable_ruby.cpp:32-59` (read in full) requires
`kPortableRubyVersion`, two GitHub URLs containing that version, and two
distinct 64-hex SHA-256 constants from `ruby/portable_ruby_manifest.h`.
Removing the manifest fails this file.

`tests/test_source_build_smoke.cpp:71-86` takes the address of
`build_from_source`, `extract_build_recipe`, and `fetch_formula_source` and
checks it is not null. A linked function's address is not null.
`:110-128` calls `extract_build_recipe` and, on any exception, swallows it.
Both outcomes pass. The live case (`:193-200`) is behind
`DEN_SOURCE_BUILD_LIVE`, which `CMakeLists.txt` does not define, and its
body is `CHECK(false && ...)` so turning the flag on would fail the suite
on purpose. The workflow comment says the workflow covers that path.

`.github/workflows/simple-install-cron.yml` is titled as a no-Ruby install:

- The nightly cron is commented out (`:36-42`) with a header that still
  says T58 has not landed. T58 is achieved. The workflow runs only on
  `workflow_dispatch`. It is not in CI's pull-request set (`ci.yml` is
  `check` plus `format`).
- The install step (`:155-162`) runs `den install --build-from-source` and
  does not record whether `ruby` was executed. `build_from_source` tries
  Ruby first (`src/build/source_build.cpp:227-251`).
- The verify step (`:169-191`) checks `/opt/homebrew/Cellar/<formula>` or
  `/usr/local/Cellar` or `/home/linuxbrew/.linuxbrew/Cellar`. A runner that
  already has `xz` or `gzip` there satisfies `[ -d "${pkg_dir}" ]` whether
  or not this den wrote it. `den update || true` (`:151`) drops an index
  failure.

`.github/workflows/source-build-smoke.yml:144-159` looks for the binary
under `$DEN_HOME/store`. The install path uses the Homebrew Cellar
(`src/core/config.cpp` sets `store` from the Cellar; ledger). On a miss it
runs `which tree && tree --version || true` and the step is
`continue-on-error: true`. The xcrun spy (`:161-168`) fails the job only
when its log file exists. An absolute `/usr/bin/xcrun` does not go through
the PATH entry the spy prepends (`:118`).

`tests/test_shim_free_build.cpp:143-157` (read in full): if the parser says
Simple, the commands must be xcrun-free; otherwise the test checks that the
classification is not Simple. Both branches are a pass unless a Simple
formula still contains the token `xcrun`. `:169-178` is `CHECK(true)` and
is compiled only with `DEN_LIVE_XCRUN_CHECK`, which no CMake line sets.

Smallest honest change, a step in `simple-install-cron.yml` in front of
the install, and a failing assert in the unit file:

```yaml
- name: Ruby spy
  run: |
    mkdir -p "$RUNNER_TEMP/spy/bin"
    cat > "$RUNNER_TEMP/spy/bin/ruby" <<'EOF'
    #!/bin/sh
    echo "RUBY_INVOKED: $*" >> "$RUNNER_TEMP/spy/ruby.log"
    exit 1
    EOF
    chmod +x "$RUNNER_TEMP/spy/bin/ruby"
    echo "$RUNNER_TEMP/spy/bin" >> "$GITHUB_PATH"
- name: Fail if Ruby ran
  if: always()
  run: |
    if [ -f "$RUNNER_TEMP/spy/ruby.log" ]; then
      cat "$RUNNER_TEMP/spy/ruby.log"
      exit 1
    fi
```

That spy catches a PATH lookup. `build_from_source` invokes
`ruby_dir / "ruby" / "bin" / "ruby"` by absolute path (`source_build.cpp:230-251`),
so a PATH spy misses Path A. The unit assert has to be on the call:

```cpp
// build_from_source must not reach ensure_ruby_bundle for a formula
// the native parser classifies Simple. Today Path A runs first
// (source_build.cpp:227). Point DEN_HOME at a temp dir whose
// ruby/bin/ruby is a script that touches ruby-ran, and require that
// marker to be absent after a Simple build of the synthetic tree formula.
CHECK_FALSE(fs::exists(cfg.den_home / "ruby-ran"));
```

And point the verify step at the keg `den` printed, under the store from
`den config`, rather than the runner's pre-existing Cellar. Un-comment the
cron only after that spy fails the job when Ruby runs. Confirming command,
not run: dispatch the workflow, or `DEN_HOME=/tmp/den-audit-t59 ./build/den
install --build-from-source xz` under a tracer. This audit did not run it.

## Installing a cask stages the application

**Severity: high.** T12's achieved sentence is `den install --cask` of a
DMG or ZIP copying `.app` into `/Applications` and tracking it. No test
file mentions `--cask`, `hdiutil`, or `/Applications` (search of
`tests/*.cpp` and `tests/harness/*.sh`).

`tests/test_migration_fixture.cpp:312-368` builds a fake Caskroom with
`visual-studio-code` and `audacity` directories and checks
`scan_homebrew_caskroom` and `migrate_from_homebrew` record those tokens.
That can fail if migrate drops casks. It passes with no installer.

Smallest honest change: a test that is red on this tree.

```cpp
TEST_CASE("den install firefox stages an .app bundle") {
    // Isolated DEN_HOME, HOME, and a fake /Applications the test owns.
    // A one-file zip fixture registered in the index as ArtifactType::App.
    auto out = run_den("install firefox", home);
    CHECK(fs::is_directory(apps / "Firefox.app"));
    CHECK(out.find("Applications") != std::string::npos);
}
```

There is no such fixture and no `--cask` flag (`rg --cask src/cli` is empty
in the ledger pass). The test fails at the missing behaviour, which is the
gap.

## A prerelease waits for both harnesses

**Severity: high.** T73.3 says publish the GitHub prerelease only when the
Linux harness and the macOS harness passed.

`.github/workflows/release-candidate.yml:6-8` says the macOS harness is
manual. The publish job `needs` preflight, build, and the Linux harness
(`:230-232`). There is no macOS job. `promote-rc.yml:57-69` rejects the
dispatch unless `confirm_macos_harness_passed` is the string `true`. That
checkbox gates promotion to GA, and it is an operator input, not a log.

The Linux harness that does gate the prerelease
(`tests/harness/linux/run.sh` runs `tests/harness/smoke.sh` and propagates
the container exit code, `:255-258`) exits 1 only when smoke's `_fail`
counter is non-zero (`smoke.sh:820-823`). Several steps that cover achieved
behaviour convert a failure into `SKIP`, and skips do not increment `_fail`:

- `step_defer_while_in_use` (`:751-769`) is the T72 check described above.
- `step_source_build_via_tap` (`:564-602`) skips when `TAP_NAME` is unset,
  which is the default, and skips again when the source build exits non-zero.
- `_provider_step` (`:634-637`) skips when `den install --provider` exits
  non-zero. The comment says a registry failure should not redden CI.
- `step_multi_version_coinstall` (`:519-530`) skips when `MULTI_PKG` is
  unset (the default) and skips when install exits non-zero.
- `step_migrate_from_brew` (`:707-739`) passes on `den migrate --dry-run`
  alone unless `RUN_DEEP_MIGRATE=1`.
- `step_deps_explain` (`:490-500`) runs `den deps --explain pkgX libbar`,
  which is the demo universe below, and passes on the word `satisfiable`.

`tests/harness/macos/run.sh` counts `SKIP:` lines the same way (grep at
`:324-332`) and is not a job in `release-candidate.yml`.

Smallest honest change in `release-candidate.yml`, on the publish job:

```yaml
publish:
  needs: [preflight, build, harness, harness-macos]
```

with `harness-macos` downloading an artifact uploaded by
`tests/harness/macos/run.sh`, and that script exiting 1 when `FAIL > 0`
(it must already) **and** when a step that was requested skipped. Inside
`smoke.sh`, `step_defer_while_in_use` should fail unless a held file
produced a `Deferred` line and a later tick removed it. The checkbox in
`promote-rc.yml` can stay as a second look; it does not satisfy T73.3.

## The achieved launchd sentence has no test

**Severity: medium.** T16's text says `den services` manages launchd plists.
`tests/test_supervisor_e2e.cpp:317` (`services start does not invoke
launchctl`) and the sibling cases at `:340`, `:364`, `:389`, `:409` put a
fake `launchctl` on `PATH` and require the spy log to stay empty. Those
assertions fail if services starts calling `launchctl`. They are evidence
for T33 / T61, which the code does. They are not a test that let a false
launchd claim pass: nothing in the suite loads a plist with `launchctl`,
so the achieved sentence had no check that could go red.

The spy is a `PATH` entry (`tests/test_supervisor_e2e.cpp:142-151`).
`launchctl_not_invoked` (`:198-205`) returns true when the log file is
absent. An exec of `/bin/launchctl` by absolute path leaves that log absent
and the cases stay green. The cases that do run (`:317-568`, read in full)
require `Started`, a live pid, captured stdout, restart counts, and stop
order. Those can fail. They fail for the supervisor, which is the code.

The T34 and T52 cases at `:575-594` are `doctest::skip(true)`. T34 and T52
are unachieved. Leaving them skipped matches the code. They are listed
under untested paths because a green supervisor suite leaves them out.

Smallest honest change is in the ledger, not a new launchctl test: the
achieved sentence should name the supervisor. Adding a test that requires
`launchctl` would lock the behaviour the code deliberately does not have.
The paste for the suite header:

```cpp
// T16's launchd wording is not what this file tests. These cases require
// that services start/stop/status do not exec launchctl. A green run is
// evidence for the supervisor (T33), not for launchd plist management.
```

## `den deps --explain` explains the index it was given

**Severity: medium.** T63 is achieved and is not one of the eight. The SAT
corpus tests are real (below). The CLI explain test is not.

`tests/test_explain.cpp:123-145` runs `den deps --explain pkgX` against an
empty temp home. The comments say the tests are skipped until T29; the
`TEST_CASE`s are not decorated with `skip`. `print_deps_explain`
(`src/cli/cli.cpp:122-145`) uses the index only when every name is present,
and otherwise solves `explain_demo_universe()` (`:87-115`), a table copied
from the corpus scenarios so the command always prints clause and preference
words. The test's needles are `clause` or `constraint` or `depends`, and
`preference` or `stable` or `prefer` (`test_explain.cpp:136-145`). The demo
printer exists so those substrings appear. A broken `resolve_request`
explanation for a package that is in the index still passes, because `pkgX`
is not in the index.

`tests/harness/smoke.sh:490-500` uses the same `pkgX libbar` pair and passes
on `satisfiable` or `UNSATISFIABLE`.

`tests/test_sat_solver_corpus.cpp:553-855` loads `dep_scenarios.yaml` and
compares `sat_solve` assignments to versions written in that file (`curl`
8.6.0, `libz` 1.3.1, and the rest). The expected versions are not computed
from the solver's output. That part can fail. Each scenario case returns
with no assertion when the yaml path is missing (`:555-556` and the same
guard on every case). The meta-case at `:503-506` does the same. Deleting
`tests/corpus/dep_scenarios.yaml` turns the T63 corpus green.
`DEN_CORPUS_DIR` is always passed (`CMakeLists.txt:85-86`), so a normal
configure finds the file. The guard is the hole.

Smallest honest change: delete the demo fallback for the test by pointing
`DEN_HOME` at a fixture index that contains `pkgX`, and require the
explanation lines from `resolve_request`, not from `explain_demo_universe`.
Replace each `if (!fs::exists(path)) return;` in the corpus file with
`REQUIRE(fs::exists(path));`.

The yaml loader (`tests/test_sat_solver_corpus.cpp:196-441`, read in full)
throws when the file cannot be opened and otherwise keeps scenarios whose
indent matches the schema. Unknown keys are dropped. With the file present,
a scenario that lost its `expected` map fails the assignment checks below.
The early `return` is the hole, not the parser.

## Environment slug tests assert a private copy

**Severity: high.** `tests/test_manifest.cpp` (read in full) never includes
`env/manifest.h`. Lines 27-123 define `encode_component`, `env_slug`, and
`slug_to_path` inside the test, and every `CHECK` calls those. The copy
joins components with `--` and encodes only `%` and `-`. Production
`env_slug` (`src/env/manifest.cpp:56-86`) encodes `/` as `%2F`, `.` as
`%2E`, `-` as `%2D`, and `%` as `%25`, because an unencoded `.` made
`env_slug("..")` equal `".."` (the comment at `:67-69`, Fable F3).
`tests/test_security_fable.cpp:147-153` calls the real function and
requires `env_slug("..") == "%2E%2E"`. The manifest file's case at
`:214-221` says the task asked for `"/work/legacy" -> "work%2Dlegacy"` and
then only round-trips the copy. A change to `den::env_slug` leaves this
file green, including a change that puts `..` back.

Smallest honest change: delete the local functions and call the product.

```cpp
#include "env/manifest.h"

TEST_CASE("root path encodes to ROOT") {
    CHECK(env_slug("/") == "ROOT");
}
TEST_CASE("a slash becomes %2F") {
    CHECK(env_slug("/work/legacy") == "work%2Flegacy");
}
TEST_CASE("a dot becomes %2E") {
    CHECK(env_slug("..") == "%2E%2E");
    CHECK(env_slug("/my-project") == "my%2Dproject");
    CHECK(slug_to_path(env_slug("/work/50%off")) == "/work/50%off");
}
```

## Keyword search acceptance never calls `den search`

**Severity: high.** T24 and T62 are unachieved. The keyword suite still
looks like a passing acceptance test. `tests/test_search_e2e.cpp:94-115`
(the file is now read in full) defines `keyword_search` in the test and
the comment says it replicates `den search`. The three intent cases
(`:173-204`) call that copy against an index the same file builds
(`:119-156`). `curl`'s description in that index contains the phrase
`HTTP client`, so `"http client"` matches by `string::find` on the copy.
`src/cli/cli.cpp:632-645` is the same loop, on `load_index`'s map, and
nothing in this file calls it. The embedding and LLM cases are
`WARN_MESSAGE(false, ...)` (`:229-249`). The two CLI `den set` cases are
`doctest::skip(true)` (`:291-322`). Deleting the search callback in
`cli.cpp` leaves the keyword suite green.

Smallest honest change: write the cache `load_index` reads and run the
binary. `package_from_json` (`src/index/index.cpp:244-248`) takes `name`,
`version`, and `description`. `Config::detect` sets `cache` to
`den_home / "cache"` (`src/core/config.cpp:36`).

```cpp
TEST_CASE("den search finds the seeded description") {
    TempDir tmp;
    fs::create_directories(tmp.path / "cache");
    std::ofstream(tmp.path / "cache" / "index.json") << R"({
      "packages": [
        {"name":"curl","version":"8.6.0","description":"command-line HTTP client"},
        {"name":"cmake","version":"3.30.0","description":"cross-platform build system"}
      ]
    })";
    auto out = run_den("search \"http client\"", tmp.path.string());
    CHECK(out.find("curl") != std::string::npos);
    CHECK(out.find("cmake") == std::string::npos);
    CHECK(out.find("Index is empty") == std::string::npos);
}
```

Delete `keyword_search` and `build_test_index`.

## A tapped install passes when the formula name is absent

**Severity: medium.** `den tap` is a registered subcommand
(`src/cli/cli.cpp:1087-1124`). Bare `den tap` prints `No taps registered.`
(`:1123-1124`), which does not contain `not expected`, so
`tap_subcommand_exists` (`tests/test_tap_install.cpp:80-82`) is true by
reading and the skip at `:111-113` does not run. `run_den` (`:60-77`)
discards `pclose`. The first case (`:120-138`) requires the output to lack
`not found` and `Unknown`, then returns success when `hello-tap` is also
absent. The second case (`:159-167`) has the same `not found` check and,
when `hello-tap` is absent, prints a `MESSAGE` and does not return and
does not `CHECK`. Any output that avoids the substring `not found` passes
that case. The same `run_den` and the same probe are in
`tests/test_tap_management.cpp:63-93` and
`tests/test_tap_remove_unresolves.cpp:56-79`. Those two files' later
checks (`Tapped`, `Untapped`, a tap directory, `looks_like_not_found`) can
fail once the probe is true. The install file's resolution cases cannot,
except on those two substrings.

`tests/test_tap_management.cpp:177-180` also passes when `tap --list` on a
fresh home prints nothing, because `out.empty()` is one of the accepted
results. Production prints `No taps registered.`, so a live binary hits
the other branch. An empty capture still passes.

Smallest honest change in `test_tap_install.cpp`: keep the status and
require the name.

```cpp
struct Run {
    int code;
    std::string out;
};
// pclose status, same as test_supervisor_e2e.cpp:193-195.
Run run_den(const std::string& args, const std::string& den_home);

TEST_CASE("install resolves formula from tapped repo") {
    // tap add, then:
    auto r = run_den("install --build-from-source fixture/fake-tap/hello-tap", home);
    CHECK(r.out.find("hello-tap") != std::string::npos);
    CHECK(r.out.find("not found") == std::string::npos);
    // A build failure is a failure of this case. Do not MESSAGE and return.
    CHECK(r.code == 0);
}
```

## Provider cycles pass when the install fails

**Severity: high.** `tests/test_multi_provider_e2e.cpp` (read in full) is
the T60 acceptance harness. The header at `:18-21` says a missing toolchain
or a failed install emits `MESSAGE` and returns without asserting.
`provider_cycle` (`:125-134`) does that on any non-zero `den install
--provider`. The Homebrew `jq` case does the same for `den update` and
`den install` (`:176-186`), and when `den run jq` is non-zero it skips the
version check (`:199-205`). The closing case (`:423-432`) discards the
exit code and passes unless the output contains `unknown provider`. The
comment above it says the command under test is `den install black` with
no provider syntax. The command it runs is `install --provider pip black`.
A broken install that prints `error: network` passes. The Go module cases
at `:319-353` do `REQUIRE` a zero exit when `go` is on `PATH`, so those
two can fail on a machine that has Go. Every other cycle in the file can
return green on failure.

Smallest honest change: fail the cycle when the install was attempted.

```cpp
auto [install_rc, install_out] =
    run_den(std::string("install --provider ") + provider + " " + pkg, tmp.path);
REQUIRE_MESSAGE(install_rc == 0, install_out);
```

Keep the `have_tool` return for a toolchain the job does not install, and
name that job. The "syntax is not required" case should run `install black`
and require exit 0, or it should be deleted until that command is the one
under test.

## Other gates and cases that cannot fail

### CI format check exits 0

**Severity: medium.** `.github/workflows/ci.yml:64-71` runs `clang-format-18
-i` and, when `git diff` is non-empty, prints a warning and the diff stat.
The step has no `exit 1`. `make format` (`Makefile:31-34`) does fail.
Pull-request CI does not.

```yaml
if ! git diff --quiet; then
  git diff --stat
  exit 1
fi
```

The `find` expression on `:65` is `find src tests -name '*.h' -o -name '*.cpp'`.
`-o` binds looser than juxtaposition, so the `*.cpp` clause is not limited
to `src` and `tests`. That is a separate bug in the same step. The exit
code is the honesty problem.

### Tap source-build wiring test always passes

**Severity: medium.** `tests/test_tap_source_build.cpp:167-198`.
`T17 wiring self-check` ends in `CHECK(true)`. The following case returns
on `!t17_wired()`, and when the probe is true it calls
`fetch_formula_source` and then `CHECK(true)` again. The comment says the
fetch may return empty. T17 is achieved. This file cannot go red on a
broken fetch.

Replace both `CHECK(true)` lines with an assertion on the recipe:
`CHECK(parsed.build_commands.size() > 0)` for the synthetic formula that
is already parsed above `:140`, and `REQUIRE_THROWS` or `CHECK(!src.empty())`
for the fetch the comment currently excuses.

### Source-build xcrun classification accepts either verdict

Covered with T54 above (`tests/test_shim_free_build.cpp:143-157`). The
Simple-and-contains-xcrun branch is the only failure. A parser that marks
every formula Complex stays green.

### Benchmark contract unit test checks that files exist

**Severity: low.** `tests/test_bench_suite_present.cpp` (read in full)
asserts `scripts/bench/compare-brew.sh` mentions the five op names,
`compare-results.sh` is executable, `bench/results/` contains some
`bench-*.json`, and `bench.yml` exists. It does not read the means.
`scripts/bench/compare-results.sh:35-36` owns `MEANINGFUL_FACTOR=1.5` and
`MAX_REGRESSION_PCT=25`. With a single snapshot the regression half is
skipped (`:64-73`); `bench/results/` has one pair,
`bench-20260622T083929Z.json`. The weekly job (`bench.yml`) runs the
checker before it commits a new snapshot (`:66-84`), so the baseline is the
previous file, not the file just written. That order is sound. The unit
test would stay green on a hand-written json.

### Quarantined suites that never fail a gate

These match targets that are still unachieved. They are listed so a green
`den_tests` is not read as covering them.

| Location | Mechanism | Target |
|---|---|---|
| `tests/test_telemetry_optin.cpp:93`, `test_telemetry_payload_visible.cpp:197`, `test_telemetry_categories.cpp:124` | `doctest::skip(true)` on the suite, so the bodies do not run. If that decorator is removed, an empty payload still passes: `test_telemetry_categories.cpp:185-188` (`CHECK(true)` on an empty `ruby_triggers` object), `:244-258` (no JSONL, or an empty trigger object, is `CHECK(true)`), `:290-293` (no payload is `CHECK(true)`). `says_on` in `test_telemetry_optin.cpp:137-139` is `find("on")`, which matches the substring inside `only`. | T32, T70 |
| `tests/test_supervisor_e2e.cpp:575-594` | `doctest::skip(true)` | T34, T52 |
| `tests/test_search_e2e.cpp:229-233`, `:247-249` | `WARN_MESSAGE(false, ...)`. Doctest warnings do not fail the test. Two further cases at `:292` and `:312` are `skip(true)`. The keyword cases above them are the separate finding. | T24, T62 |
| `tests/test_cas_cellar_layout.cpp:78-83`, `test_cas_migration.cpp:80-82`, `test_popularity_tier1_smoke.cpp:171-173` | header absent, one `WARN` case, the real cases are `#if`'d out. Inside the compiled-out tier-1 uniqueness case, a missing `cas_lookup` is `continue` (`test_popularity_tier1_smoke.cpp:274-276`); one successful lookup satisfies `CHECK(!shas.empty())` at `:283`. | T26 |
| `tests/test_binding_spec.cpp:86-88` | same for `store/binding_spec.h`. The compiled-out alias case at `:234-253` catches every exception and passes when no symlink was created. | T28 |
| `tests/test_sat_solver_corpus.cpp` header comments `:24` and `:490` | comments still say every case is `skip` until T29. The decorators are gone and the cases run. Stale comment, not a skip. | T29 |

`den tap` is implemented (`src/cli/cli.cpp:1087`). The `tap_subcommand_exists`
guard is a real probe and, by reading the bare-tap output, it does not skip.
The install-resolution hole is the finding above.

### macOS soak and its driver pass on skips, and the driver writes `~/.den`

**Severity: medium.** `tests/harness/macos/soak.sh` is not `set -e` (`:19`)
and exits 0 when `_fail` is 0 (`:341-344`). `step_pip_provider` turns a
non-zero install into `SKIP` (`:255`). `step_multi_version` passes when
either version switch returns 0 (`:239`). `step_settings_safe` skips when
the output lacks `auto_upgrade` (`:117-118`). `step_selfupdate_check`
skips on a non-zero `self-update --check` (`:262-264`).
`step_doctor_no_errors` fails only on an `[error]` line that matches
`.den/(config|manifests|bin)` (`:94-99`); any other doctor error passes.
The default `DEN_HOME` is `$HOME/.den` (`:27`).
`tests/harness/macos/run-soak.sh:81-88` copies the binary to
`$HOME/.den/bin/den` and then runs the soak with that home. A log of skips
is `RESULT: PASS` (`:111-114`). `tests/harness/macos/run.sh:364-375` does
the same for `smoke.sh`: exit 0 and a zero `FAIL` count is `RESULT: PASS`
when every step was `SKIP`. `scripts/remote-check.sh:49-65` treats both of
those as the conviction loop. This audit did not run any of them.

`scripts/migrate-smoke.sh` is `set -euo pipefail` and fails when a Cellar
formula is missing from `ROOT.json` (`:199-204`). Two exits stay 0 anyway:
an empty Cellar (`:148-150`), and a second run whose output has no
`N added` line (`:252-253`, then `PASSED` at `:274`). The trailer at
`:265-268` prints cask, tap, and service checks as skipped and then
prints `PASSED`. The unit tests in `test_migration_fixture.cpp` do assert
casks and taps. This script does not, and it is not a CI job.

### `self-update --check` passes on the offline sentence

**Severity: low.** `tests/test_cli.cpp:304-324` (file read in full) passes
when the output contains `den` and any of `is the latest version`,
`is available`, or `Unable to determine the latest version.` It also
requires that `Downloading` is absent. A network miss is a pass.
`--dry-run` (`:326-332`) passes when `unknown option` and `Downloading`
are both absent, which an empty capture satisfies. The blocked-Cellar
install at `:370-424` requires a non-zero exit other than 134 and an
error phrase. That one can fail.

### Output stability compares two captures and ignores the status

**Severity: low.** `tests/test_output_stability.cpp` (read in full) checks
`out1 == out2` for `doctor`, `config`, `daemon status` (after dropping
`Last check:`), and `list`. `run_den` (`:66-81`) ignores `pclose`. Two
identical failures compare equal. `tests/test_doctor_output.cpp:95-100`
accepts `finding(s)` or `All checks passed` or `Your system is ready`.
The next case (`:106-111`) requires `finding(s)` on a fresh home, so a
doctor that prints nothing fails that one. The Homebrew parity case
(`:181-188`) accepts `HOMEBREW_VERSION:` or `brew not found`.

### Formula oracles compare the parser to a frozen input when the corpus is there

`tests/test_oracle.cpp` (read in full) returns with no assertion when
`corpus_root()` is empty (`:172-177`, `:184-185`, `:234-235`, `:304-305`).
CI checks the submodule out (`ci.yml:17-19` and `:54-56`, `submodules:
recursive`), so the CI job reaches the comparisons. Those comparisons
scrape `url` / `sha256` from the formula text and compare build commands
to `tests/corpus/golden/*.json`. A missing golden is `REQUIRE` (`:250-252`).
`scripts/update-oracle-golden.rb` regenerates the goldens; no workflow
runs it in the job that checks them.

`tests/test_dep_oracle.cpp` (read in full) pins the snapshot and the sample
list by SHA-256 (`:31-32`, `:55`, `:70`) and requires the exact-match counts
to equal `tests/corpus/dep_oracle/baseline.txt`, which is `397 9`. A
dependency mismatch on a formula the parser still calls Simple fails the
`CHECK_MESSAGE` at `:175-177`. A mismatch on a Complex formula only drops
the match count, and the count has to stay on the baseline. That is a
ratchet. It can fail.

`tests/test_formula_parser.cpp` (read in full) asserts complexity, markers,
and dependency groups on synthetic sources. Those checks can fail.

`tests/test_migration_idempotent.cpp:124-145` checks that two migrate runs
produce the same package map. Two empty maps compare equal, so that one
case passes when migrate writes nothing. The next cases require `tree` at
`2.1.1` and `wget` at `1.24.5`, so the file as a whole can fail.

## Ranked untested paths

Impact is how bad a silent failure is. "Untested" includes a path whose
only checks cannot go red.

1. **Daemon maintenance tick** (`src/daemon/daemon.cpp:403-416`). A daemon
   with `auto_upgrade` on records nothing and downloads nothing. No test
   calls it.
2. **Upgrade pour** (`src/daemon/upgrade_pass.cpp:71-76`). The activity log
   and `den outdated` can say the upgrade happened. The keg bytes are the
   ones already on disk.
3. **Cask install**. No test, no flag. `den install firefox` takes the
   bottle path.
4. **Ruby before the native parser** (`src/build/source_build.cpp:227-295`).
   The no-Ruby workflow never watches the process, and its cron is off.
5. **Replica coverage on the install path** (`homebrew_provider.cpp:69-94`
   together with `data/known_hashes.json`). Disagreement is tested as a
   pure function. The install call and the shipped key set are not.
6. **macOS harness as an input to the prerelease** (`release-candidate.yml:230-232`).
7. **`resolve_request` explanations for a package that is in the index**
   (`src/cli/cli.cpp:132-137`). The CLI test and the smoke step both hit
   the demo universe.
8. **Service restart after upgrade** (`tests/test_supervisor_e2e.cpp:589-594`,
   `skip(true)`). T52 is unachieved. `run_upgrade_pass` never calls the
   supervisor. A green supervisor suite leaves this out.
9. **Provider install failure in the release harness**
   (`tests/harness/smoke.sh:634-637`). A non-zero `den install --provider`
   is a skip. The prerelease can publish on that log. The unit harness
   does the same on purpose (`tests/test_multi_provider_e2e.cpp:130-134`).
10. **Telemetry** (`tests/test_telemetry_*.cpp`, suite skip). No `den
    telemetry` command. The skip matches the unachieved targets. A reader
    of CTest output still sees a green binary. The bodies, once unskipped,
    still pass on an empty payload.
11. **`den search`** (`src/cli/cli.cpp:625-648`). The keyword suite calls a
    copy in the test file.
12. **`den::env_slug` for ordinary paths** (`src/env/manifest.cpp:56-86`).
    The slug file tests a private copy. The security case covers `..` only.

## Coverage

Read in full, every `tests/test_*.cpp`, plus the harness and gate scripts
named below. Line counts are the files as they are in this tree.

Unit tests: `test_bench_suite_present.cpp`, `test_binding_spec.cpp`,
`test_cas_cellar_layout.cpp`, `test_cas_migration.cpp`, `test_cli.cpp`,
`test_dep_oracle.cpp`, `test_doctor_output.cpp`, `test_doctor_trust.cpp`,
`test_environment.cpp`, `test_explain.cpp`, `test_formula_parser.cpp`,
`test_inuse_detection.cpp`, `test_list_cellar.cpp`, `test_main.cpp`,
`test_manifest.cpp`, `test_manifest_schema.cpp`, `test_migration_fixture.cpp`,
`test_migration_idempotent.cpp`, `test_migration_non_destructive.cpp`,
`test_multi_provider_e2e.cpp`, `test_oracle.cpp`,
`test_outdated_reports_deferral.cpp`, `test_output_stability.cpp`,
`test_platform.cpp`, `test_popularity_tier1_smoke.cpp`,
`test_portable_ruby.cpp`, `test_provider_registry.cpp`, `test_relocate.cpp`,
`test_replica_diff_verify.cpp`, `test_sat_solver_corpus.cpp` (loader
`:1-441` and the scenario cases through `:860`), `test_search_e2e.cpp`,
`test_security_fable.cpp`, `test_settings.cpp`, `test_sha256.cpp`,
`test_shim_free_build.cpp`, `test_source_build_smoke.cpp`, `test_store.cpp`,
`test_stub_provider.cpp`, `test_supervisor_e2e.cpp`, `test_tap_install.cpp`,
`test_tap_management.cpp`, `test_tap_remove_unresolves.cpp`,
`test_tap_source_build.cpp`, `test_telemetry_categories.cpp`,
`test_telemetry_optin.cpp`, `test_telemetry_payload_visible.cpp`,
`test_trust_model.cpp`, `test_upgrade_deferral.cpp`.

Harness and scripts: `tests/harness/smoke.sh` (`:1-823`),
`tests/harness/linux/run.sh` (exit path), `tests/harness/linux/Dockerfile`,
`tests/harness/macos/run.sh`, `soak.sh`, `run-soak.sh`,
`scripts/replica_verify.py`, `scripts/migrate-smoke.sh`,
`scripts/remote-check.sh`, `scripts/update-oracle-golden.rb` (through the
Formula stub that records `system` and `depends_on`),
`scripts/bench/compare-results.sh` through the per-op loop.

Workflows: `.github/workflows/ci.yml`, `replica-verify.yml`, `bench.yml`,
`harness-linux.yml`, `release-candidate.yml` through the publish job's
`needs`, `promote-rc.yml` through the checkbox, `simple-install-cron.yml`,
`source-build-smoke.yml` through the macOS xcrun check and the Linux job
header. `Makefile` and the `CMakeLists.txt` test section.

Product sites cited above, read at the cited lines: `upgrade_pass.cpp`,
`daemon.cpp` tick, `daemon.h` deferred flag, `source_build.cpp` Ruby paths,
`homebrew_provider.cpp` `install_one` trust block, `trust_model.cpp`
replica load and `verify_diff_entry`, `trust_checks.cpp` layer push,
`cli.cpp` explain demo, search callback, tap subcommand, and
`replica-verify`, `manifest.cpp` `env_slug`, `index.cpp` `load_index` and
`package_from_json`, `config.cpp` cache path, `data/known_hashes.json`.

Skimmed, not line-by-line past the cited region: `release-candidate.yml`
after the publish `needs`, `source-build-smoke.yml` after the Linux job
header, `scripts/bench/compare-brew.sh` (the unit test checks that its
text names five ops; the checker thresholds are in `compare-results.sh`),
`scripts/update-oracle-golden.rb` after the stub's `depends_on`. The
homebrew-core tree under `tests/corpus/homebrew-core/` is fixture input,
not a test.

Nothing in `tests/*.cpp` remains unread. The files that can fail, and were
read for that reason, with no separate finding: `test_sha256.cpp` (known
digests), `test_platform.cpp` (bottle tags), `test_environment.cpp`
(materialise symlinks), `test_manifest_schema.cpp` (real `read_manifest`),
`test_provider_registry.cpp`, `test_stub_provider.cpp` (installs the stub
and checks the symlink), `test_store.cpp`, `test_relocate.cpp` (placeholder
expansion, and on Apple a clang/`otool`/`codesign` case),
`test_security_fable.cpp`, `test_migration_fixture.cpp` and
`test_migration_non_destructive.cpp` (real `migrate_from_homebrew` against
a temp Cellar; cask cases record tokens, they do not stage an `.app`).
