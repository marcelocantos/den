// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#include "inuse.h"
#include "inuse_detail.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>

#if defined(__APPLE__)
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#elif defined(__linux__)
#include <cctype>
#include <fstream>
#endif

namespace den {

namespace {

// Resolve a path to its canonical form for comparison. Falls back to a
// lexically-normal absolute form if the file vanished mid-scan (transient
// kegs/symlinks) so we still produce a stable key.
fs::path canonical_or_normal(const fs::path& p) {
    std::error_code ec;
    fs::path c = fs::weakly_canonical(p, ec);
    if (!ec && !c.empty())
        return c;
    return p.lexically_normal();
}

// Collect every regular file (following the directory tree, not symlinks out
// of it) under a keg root. nullopt means the keg's tree could not be listed,
// which is not the same as an empty keg.
std::optional<std::vector<fs::path>> regular_files_under(const fs::path& keg_root) {
    std::vector<fs::path> files;
    std::error_code ec;
    const bool exists = fs::exists(keg_root, ec);
    if (ec)
        return std::nullopt;
    if (!exists)
        return files;

    fs::recursive_directory_iterator it(keg_root, ec);
    fs::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec))
            files.push_back(it->path());
        if (ec == std::errc::no_such_file_or_directory) {
            std::error_code link_error;
            if (it->is_symlink(link_error))
                ec.clear(); // a dangling link has no file to probe
        }
        if (ec)
            break;
    }
    if (ec) {
        SPDLOG_DEBUG("inuse: cannot list all files under {}: {}", keg_root.string(), ec.message());
        return std::nullopt;
    }
    return files;
}

#if defined(__APPLE__)

// Run lsof over a batch of file paths and return the set of canonical paths it
// reports as open by at least one live process. lsof field output (`-F n`)
// emits one record per open file; we only care about the `n` (name) field.
//
// Defensive notes:
//   - Failed setup, incomplete output or uncertain completion → nullopt,
//     unless an earlier batch already proved a file is open.
//   - lsof's no-match exit code also covers errors. Capture diagnostics too;
//     only a complete, empty no-match result proves nothing is open.
//   - We cap argument count per invocation to stay well under ARG_MAX.
std::optional<std::set<fs::path>> lsof_open_names(const std::vector<fs::path>& paths) {
    std::set<fs::path> open;
    if (paths.empty())
        return open;

    constexpr size_t kBatch = 512; // well under typical ARG_MAX
    constexpr auto kLsof = "/usr/sbin/lsof";

    for (size_t base = 0; base < paths.size(); base += kBatch) {
        size_t end = std::min(base + kBatch, paths.size());

        // Build argv: lsof -n -P -w -F n -- <paths...>
        //   -n: no host resolution, -P: no port names (faster, irrelevant here)
        //   -w: suppress warning messages
        //   -F n: machine-readable, name field only
        std::vector<std::string> argstore;
        argstore.reserve((end - base) + 6);
        argstore.emplace_back(kLsof);
        argstore.emplace_back("-n");
        argstore.emplace_back("-P");
        argstore.emplace_back("-w");
        argstore.emplace_back("-Fn");
        argstore.emplace_back("--");
        for (size_t i = base; i < end; ++i)
            argstore.push_back(paths[i].string());

        std::vector<char*> argv;
        argv.reserve(argstore.size() + 1);
        for (auto& s : argstore)
            argv.push_back(s.data());
        argv.push_back(nullptr);

        int pipefd[2];
        if (::pipe(pipefd) != 0) {
            SPDLOG_WARN("inuse: pipe() failed: {}", std::strerror(errno));
            return open.empty() ? std::nullopt : std::optional{open};
        }

        posix_spawn_file_actions_t actions;
        int rc = posix_spawn_file_actions_init(&actions);
        const bool actions_initialized = rc == 0;
        // Capture stdout and diagnostics together. Ignoring stderr would make
        // an error with exit code 1 indistinguishable from no matching files.
        if (rc == 0)
            rc = posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
        if (rc == 0)
            rc = posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
        if (rc == 0)
            rc = posix_spawn_file_actions_addclose(&actions, pipefd[0]);
        if (rc == 0)
            rc = posix_spawn_file_actions_addclose(&actions, pipefd[1]);
        if (rc != 0) {
            SPDLOG_WARN("inuse: cannot configure lsof: {}", std::strerror(rc));
            if (actions_initialized)
                posix_spawn_file_actions_destroy(&actions);
            ::close(pipefd[0]);
            ::close(pipefd[1]);
            return open.empty() ? std::nullopt : std::optional{open};
        }

        pid_t pid = 0;
        rc = ::posix_spawn(&pid, kLsof, &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        ::close(pipefd[1]); // parent never writes

        if (rc != 0) {
            SPDLOG_WARN("inuse: cannot spawn lsof: {}", std::strerror(rc));
            ::close(pipefd[0]);
            return open.empty() ? std::nullopt : std::optional{open};
        }

        // Drain child stdout.
        std::string out;
        std::array<char, 4096> buf{};
        bool read_complete = false;
        for (;;) {
            ssize_t n = ::read(pipefd[0], buf.data(), buf.size());
            if (n > 0) {
                out.append(buf.data(), static_cast<size_t>(n));
            } else if (n == 0) {
                read_complete = true;
                break; // EOF
            } else if (errno == EINTR) {
                continue;
            } else {
                SPDLOG_DEBUG("inuse: read from lsof failed: {}", std::strerror(errno));
                break;
            }
        }
        ::close(pipefd[0]);

        int status = 0;
        pid_t waited;
        do {
            waited = ::waitpid(pid, &status, 0);
        } while (waited < 0 && errno == EINTR);
        if (waited < 0)
            SPDLOG_DEBUG("inuse: cannot reap lsof: {}", std::strerror(errno));

        auto batch = inuse_detail::classify_lsof_result(
            out, std::span<const fs::path>(paths).subspan(base, end - base), read_complete,
            waited == pid, status);
        if (!batch) {
            SPDLOG_DEBUG("inuse: lsof did not establish a complete result");
            return open.empty() ? std::nullopt : std::optional{open};
        }
        open.insert(batch->begin(), batch->end());
    }
    return open;
}

#elif defined(__linux__)

// On Linux, scan /proc/<pid>/maps and /proc/<pid>/fd for references to the
// requested files. Returns the set of canonical paths held open by any pid.
//
// Defensive notes:
//   - /proc may be unreadable for processes owned by other users; those pids
//     are skipped, not fatal.
//   - PIDs are transient: a directory may vanish between listing and reading.
std::optional<std::set<fs::path>> proc_open_names(const std::set<fs::path>& targets) {
    std::set<fs::path> open;
    if (targets.empty())
        return open;

    std::error_code ec;
    fs::directory_iterator proc("/proc", ec);
    if (ec) {
        SPDLOG_WARN("inuse: cannot read /proc: {}", ec.message());
        return std::nullopt;
    }
    fs::directory_iterator end;
    for (; proc != end; proc.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        const std::string fname = proc->path().filename().string();
        if (fname.empty() || !std::all_of(fname.begin(), fname.end(),
                                          [](unsigned char c) { return std::isdigit(c); }))
            continue; // not a pid directory

        // 1) /proc/<pid>/maps — mmap'd files (shared libraries, binaries).
        {
            std::ifstream maps(proc->path() / "maps");
            std::string line;
            while (std::getline(maps, line)) {
                // Format: addr perms offset dev inode pathname
                // pathname starts after the inode column; find the first '/'.
                size_t slash = line.find(" /");
                if (slash == std::string::npos)
                    continue;
                std::string path = line.substr(slash + 1);
                if (path.empty())
                    continue;
                fs::path canon = canonical_or_normal(fs::path(path));
                if (targets.count(canon))
                    open.insert(canon);
            }
        }

        // 2) /proc/<pid>/fd/* — open file descriptors (symlinks to files).
        std::error_code fec;
        fs::directory_iterator fds(proc->path() / "fd", fec);
        if (fec)
            continue;
        fs::directory_iterator fend;
        for (; fds != fend; fds.increment(fec)) {
            if (fec) {
                fec.clear();
                continue;
            }
            std::error_code lec;
            fs::path tgt = fs::read_symlink(fds->path(), lec);
            if (lec)
                continue;
            fs::path canon = canonical_or_normal(tgt);
            if (targets.count(canon))
                open.insert(canon);
        }
    }
    return open;
}

#endif

} // namespace

#if defined(__APPLE__)
std::optional<std::set<fs::path>>
inuse_detail::classify_lsof_result(std::string_view output, std::span<const fs::path> requested,
                                   bool read_complete, bool wait_complete, int wait_status) {
    std::set<fs::path> targets;
    for (const auto& path : requested)
        targets.insert(canonical_or_normal(path));

    std::set<fs::path> open;
    size_t pos = 0;
    while (pos < output.size()) {
        const size_t end = output.find('\n', pos);
        if (end == std::string_view::npos)
            break; // an incomplete name record cannot establish which file was open
        const auto line = output.substr(pos, end - pos);
        pos = end + 1;
        if (line.size() > 1 && line.front() == 'n') {
            auto path = canonical_or_normal(fs::path(line.substr(1)));
            if (targets.contains(path))
                open.insert(std::move(path));
        }
    }
    if (!open.empty())
        return open; // definite open-file evidence survives an incomplete probe

    // lsof uses 1 for both no matches and errors. A diagnostic or partial
    // output therefore cannot establish a negative result, even with code 1.
    constexpr int kLsofNoMatches = 1;
    if (read_complete && wait_complete && WIFEXITED(wait_status) &&
        WEXITSTATUS(wait_status) == kLsofNoMatches && output.empty())
        return open;
    return std::nullopt;
}
#endif

bool is_file_in_use(const fs::path& file) {
    std::error_code ec;
    if (!fs::exists(file, ec) || ec)
        return false;

    fs::path canon = canonical_or_normal(file);

#if defined(__APPLE__)
    auto open = lsof_open_names({file});
    if (!open)
        return false;
    return open->count(canon) > 0;
#elif defined(__linux__)
    auto open = proc_open_names({canon});
    if (!open)
        return false;
    return open->count(canon) > 0;
#else
    SPDLOG_DEBUG("inuse: no in-use detector for this platform — assuming not in use");
    return false;
#endif
}

FilesInUse files_in_use_under(const fs::path& keg_root) {
    FilesInUse result;
    auto files = regular_files_under(keg_root);
    if (!files) {
        result.probe = InUseProbe::Unknown;
        return result;
    }
    if (files->empty())
        return result;

    // Map canonical → original path so we can return the caller's view.
    std::vector<std::pair<fs::path, fs::path>> canon_to_orig;
    canon_to_orig.reserve(files->size());
    for (const auto& f : *files)
        canon_to_orig.emplace_back(canonical_or_normal(f), f);

#if defined(__APPLE__)
    auto open = lsof_open_names(*files);
#elif defined(__linux__)
    std::set<fs::path> targets;
    for (const auto& [canon, orig] : canon_to_orig)
        targets.insert(canon);
    auto open = proc_open_names(targets);
#else
    std::optional<std::set<fs::path>> open = std::set<fs::path>{};
#endif

    if (!open) {
        result.probe = InUseProbe::Unknown;
        return result;
    }
    if (open->empty())
        return result;

    result.probe = InUseProbe::InUse;
    std::set<fs::path> seen;
    for (const auto& [canon, orig] : canon_to_orig) {
        if (open->count(canon) && seen.insert(orig).second)
            result.files.push_back(orig);
    }
    return result;
}

} // namespace den
