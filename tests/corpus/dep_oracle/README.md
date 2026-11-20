# Homebrew dependency oracle

`formula.json.gz` contains the unmodified response from
https://formulae.brew.sh/api/formula.json, compressed with `gzip -n -9`.
The response was fetched on 2026-11-20 and records homebrew-core commit
`2c03794c90e4b4506ac0381072064840e5b2ccf6`. The test verifies the uncompressed
SHA-256 and each Ruby file's SHA-256 from the corresponding API record.
The 409 committed Ruby files all match this snapshot byte for byte.

The existing homebrew-core submodule serves the separate build-command
oracle at its own revision. Keeping these fixtures beside the pinned API
response makes this dependency comparison reproducible offline without
changing that submodule's pin.

The 400 primary names are
`random.Random(20261120).sample(sorted(f["name"] for f in snapshot), 400)`
with Python 3's `random` module. The full sorted population has 8,734 names.
It is identical to the population at the original draw's tap commit
`1985de828309fb51c176f1faf5aaf83e72eadae8`. The primary names and nine legacy
smoke formulae in `sample.txt` are unchanged from the original oracle, and
the test locks their combined list by digest. Supplemental results are
reported separately.

A formula matches when its stable, direct dependency declarations agree on
the top-level Apple Silicon Golden Gate view and every platform tag
published in the snapshot. Homebrew's `variations` object replaces
individual fields for that tag. Unspecified fields inherit the top-level
value. Comparison covers the five phase sets, no-linkage
dependencies, and macOS-provided dependencies with their version bounds.
HEAD dependencies and non-package requirements such as Xcode are separate
Homebrew fields outside this stable formula comparison.

[Homebrew's API generator](https://docs.brew.sh/rubydoc/Homebrew/DevCmd/GenerateFormulaApi.html)
defines the platform used for the top-level record.

Run from a configured build directory with
`./den_tests --test-suite=formula_dependency_oracle`.
Set `DEN_DEP_ORACLE_VERBOSE=1` to print each mismatching formula, platform,
and field. The two counts in `baseline.txt` are enforced in both directions.
