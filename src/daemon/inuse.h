// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <filesystem>
#include <vector>

namespace den {

namespace fs = std::filesystem;

// In-use file detection for the upgrade-deferral path (🎯T51 / 🎯T72).
//
// The daemon must not replace a keg whose files are currently held open by a
// live process. These helpers probe the OS for open file handles:
//   - macOS: parses `lsof` output.
//   - Linux: scans /proc/<pid>/maps (and the per-pid fd table).
//
// is_file_in_use stays a bool: a missing tool or a probe that did not run
// returns false. files_in_use_under does not. An upgrade must tell "nothing
// is open" apart from "the probe did not complete", or it will replace a keg it
// could not check.

/// Result of a keg-wide in-use probe.
enum class InUseProbe {
    NotInUse, // the probe ran and found nothing open
    InUse,    // the probe ran and found open files
    Unknown,  // the probe could not establish a result (setup, listing or completion failure)
};

struct FilesInUse {
    InUseProbe probe = InUseProbe::NotInUse;
    std::vector<fs::path> files;
};

/// Return true if any live process currently holds the given file open.
/// Returns false for a nonexistent path or when detection is unavailable.
bool is_file_in_use(const fs::path& file);

/// Scan a Cellar keg root (e.g. <cellar>/openssl/3.2.0).
/// A missing keg or a keg with no regular files is NotInUse. A keg that
/// exists but cannot be listed, or a detector that cannot establish a complete
/// result, is Unknown. Positive open-file evidence still returns InUse after
/// a partial probe. Skipping another user's unreadable process is not Unknown.
FilesInUse files_in_use_under(const fs::path& keg_root);

} // namespace den
