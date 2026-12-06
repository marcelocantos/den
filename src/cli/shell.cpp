// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

#include "shell.h"

#include "../core/self_exe.h"
#include "../env/environment.h"
#include "../env/manifest.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace den {

namespace {

// ---------------------------------------------------------------------------
// Shell-escape a path for use inside a double-quoted string.
// Characters that need escaping: \ " $ ` !
// ---------------------------------------------------------------------------
std::string shell_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        switch (c) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '$':
            out += "\\$";
            break;
        case '`':
            out += "\\`";
            break;
        case '!':
            out += "\\!";
            break;
        default:
            out += c;
            break;
        }
    }
    return out;
}

// Quote a path for POSIX shells: wrap in double-quotes after escaping.
std::string dquote(const fs::path& p) {
    return "\"" + shell_escape(p.string()) + "\"";
}

// Quote a path for fish: wrap in single-quotes (no escaping needed for
// common paths; backslash and single-quote are escaped explicitly).
std::string fish_quote(const fs::path& p) {
    std::string s = p.string();
    std::string out;
    out.reserve(s.size() + 2);
    out += '\'';
    for (char c : s) {
        if (c == '\'')
            out += "\\'";
        else if (c == '\\')
            out += "\\\\";
        else
            out += c;
    }
    out += '\'';
    return out;
}

// Repeated activation must not grow search paths, including the compiler and
// documentation variables. Preserve the existing order and empty components.
std::string prepend_paths(const char* variable, std::vector<std::string> paths) {
    const char* inherited = std::getenv(variable);
    const std::string previous = inherited ? inherited : "";
    size_t start = 0;
    do {
        const auto end = previous.find(':', start);
        const auto part = previous.substr(start, end == std::string::npos ? end : end - start);
        if (std::find(paths.begin(), paths.end(), part) == paths.end())
            paths.push_back(part);
        if (end == std::string::npos)
            break;
        start = end + 1;
    } while (true);
    std::string result;
    for (size_t i = 0; i < paths.size(); ++i) {
        if (i)
            result += ':';
        result += paths[i];
    }
    return result;
}

std::string build_path_posix(const fs::path& env_bin, const fs::path& env_sbin,
                             const fs::path& den_bin) {
    std::vector<std::string> paths{env_bin.string()};
    if (!env_sbin.empty())
        paths.push_back(env_sbin.string());
    paths.push_back(den_bin.string());
    return shell_escape(prepend_paths("PATH", std::move(paths)));
}

std::string build_path_fish(const fs::path& env_bin, const fs::path& env_sbin,
                            const fs::path& den_bin) {
    std::vector<std::string> paths{env_bin.string()};
    if (!env_sbin.empty())
        paths.push_back(env_sbin.string());
    paths.push_back(den_bin.string());
    const auto value = prepend_paths("PATH", std::move(paths));
    std::string out;
    size_t start = 0;
    do {
        const auto end = value.find(':', start);
        if (!out.empty())
            out += ' ';
        out += fish_quote(value.substr(start, end == std::string::npos ? end : end - start));
        if (end == std::string::npos)
            break;
        start = end + 1;
    } while (true);
    return out;
}

// Where an environment's links live: the prefix itself for the root env
// (linked brew-style; see materialise), envs/<slug> for named envs. The
// root env also puts <prefix>/sbin on PATH, as `brew shellenv` does.
struct EnvLayout {
    fs::path root;
    fs::path sbin;
};

EnvLayout env_layout(const Config& config, const std::string& env_slug) {
    if (env_slug == "ROOT") {
        auto prefix = config.store.parent_path();
        return {prefix, prefix / "sbin"};
    }
    return {config.den_home / "envs" / env_slug, {}};
}

// ---------------------------------------------------------------------------
// POSIX (bash/zsh) init script
// ---------------------------------------------------------------------------
void emit_posix_init(const Config& config, const std::string& shell) {
    const auto executable = current_executable_path().value_or(config.den_home / "bin" / "den");
    const std::string den_bin = dquote(executable.parent_path());

    // Ensure den's own binary is on PATH before defining the wrapper
    // function. shell-env will later prepend the active environment's bin/
    // as well, but we need den itself to be findable first.
    std::cout << "# den shell integration (" << shell << ")\nexport DEN_SHELL=" << dquote(shell)
              << "\n"
                 "export PATH="
              << den_bin
              << ":\"$PATH\"\n"
                 "\n"
                 "den() {\n"
                 "  if [ \"$1\" = \"env\" ] && [ \"$2\" = \"use\" ]; then\n"
                 "    command den env use \"${3:-/}\" || return\n"
                 "    eval \"$(command den shell-env \"${3:-/}\")\"\n"
                 "  else\n"
                 "    command den \"$@\"\n"
                 "  fi\n"
                 "}\n"
                 "\n"
                 "# Restore the inherited environment after login PATH setup.\n"
                 "eval \"$("
              << dquote(executable)
              << " shell-env)\"\n"
                 "# Later startup code (for example a venv) may prepend PATH.\n"
                 "_den_restore_environment() {\n"
                 "  case \"$PATH:\" in\n"
                 "    \"${_DEN_PATH_PREFIX:-}:\"*) ;;\n"
                 "    *) eval \"$("
              << dquote(executable)
              << " shell-env)\" ;;\n"
                 "  esac\n"
                 "}\n";
    if (shell == "zsh") {
        std::cout << "typeset -ga precmd_functions\n"
                     "if (( ! ${precmd_functions[(Ie)_den_restore_environment]} )); then\n"
                     "  precmd_functions+=(_den_restore_environment)\n"
                     "fi\n";
    } else {
        // Preserve both the traditional string and bash's array form.
        std::cout
            << "case \"$(declare -p PROMPT_COMMAND 2>/dev/null)\" in\n"
               "  'declare -a '*)\n"
               "    _den_hook_found=\n"
               "    for _den_hook in \"${PROMPT_COMMAND[@]}\"; do\n"
               "      [ \"$_den_hook\" != _den_restore_environment ] || _den_hook_found=1\n"
               "    done\n"
               "    [ -n \"$_den_hook_found\" ] || PROMPT_COMMAND+=(_den_restore_environment)\n"
               "    unset _den_hook _den_hook_found\n"
               "    ;;\n"
               "  *)\n"
               "    case \";${PROMPT_COMMAND:-};\" in\n"
               "      *';_den_restore_environment;'*) ;;\n"
               "      *) "
               "PROMPT_COMMAND=\"${PROMPT_COMMAND:+${PROMPT_COMMAND};}_den_restore_environment\" "
               ";;\n"
               "    esac\n"
               "    ;;\n"
               "esac\n";
    }
}

// ---------------------------------------------------------------------------
// Fish init script
// ---------------------------------------------------------------------------
void emit_fish_init(const Config& config) {
    const auto executable = current_executable_path().value_or(config.den_home / "bin" / "den");
    std::cout
        << "# den shell integration (fish)\n"
           "set -gx DEN_SHELL fish\n"
           "set -gx PATH "
        << fish_quote(executable.parent_path())
        << " $PATH\n"
           "\n"
           "function den\n"
           "    if test (count $argv) -ge 2 -a \"$argv[1]\" = \"env\" -a \"$argv[2]\" = \"use\"\n"
           "        command den env use (count $argv -ge 3 && echo $argv[3] || echo /)\n"
           "        eval (command den shell-env (count $argv -ge 3 && echo $argv[3] || echo /))\n"
           "    else\n"
           "        command den $argv\n"
           "    end\n"
           "end\n"
           "\n"
           "# Restore the inherited environment after login PATH setup.\n"
           "eval ("
        << fish_quote(executable)
        << " shell-env)\n"
           "function _den_restore_environment --on-event fish_prompt\n"
           "    if test \"$PATH[1]\" != \"$_DEN_ENV_BIN\"\n"
           "        eval ("
        << fish_quote(executable)
        << " shell-env)\n"
           "    end\n"
           "end\n";
}

// ---------------------------------------------------------------------------
// POSIX env-switch output
// ---------------------------------------------------------------------------
void emit_posix_env(const Config& config, const std::string& env_slug) {
    const auto layout = env_layout(config, env_slug);
    fs::path env_dir = layout.root;
    fs::path env_bin = env_dir / "bin";
    fs::path env_lib = env_dir / "lib";
    fs::path env_inc = env_dir / "include";
    fs::path env_pc = env_dir / "lib" / "pkgconfig";
    fs::path env_cmake = env_dir;
    fs::path env_man = env_dir / "share" / "man";
    fs::path env_info = env_dir / "share" / "info";
    fs::path den_bin =
        current_executable_path().value_or(config.den_home / "bin" / "den").parent_path();

    auto path_value = [](const char* name, const fs::path& p) {
        return shell_escape(prepend_paths(name, {p.string()}));
    };

    std::cout << "export DEN_HOME=" << dquote(config.den_home) << "\n"
              << "export DEN_ENV=" << dquote(env_slug) << "\n"
              << "_DEN_PATH_PREFIX="
              << dquote(env_bin.string() + ":" +
                        (layout.sbin.empty() ? "" : layout.sbin.string() + ":") + den_bin.string())
              << "\n"
              << "export PATH=\"" << build_path_posix(env_bin, layout.sbin, den_bin) << "\"\n"
              << "export LIBRARY_PATH=\"" << path_value("LIBRARY_PATH", env_lib)
              << "\"\n"
#ifdef __APPLE__
              // Bottles often load via absolute /opt/homebrew/opt paths; when
              // den pours a newer keg than brew's opt link, fall back to the
              // env's lib/ (and the Cellar) so dyld can still resolve.
              << "export DYLD_FALLBACK_LIBRARY_PATH=\""
              << shell_escape(prepend_paths("DYLD_FALLBACK_LIBRARY_PATH",
                                            {env_lib.string(), "/opt/homebrew/lib"}))
              << "\"\n"
#endif
              << "export CPATH=\"" << path_value("CPATH", env_inc) << "\"\n"
              << "export PKG_CONFIG_PATH=\"" << path_value("PKG_CONFIG_PATH", env_pc) << "\"\n"
              << "export CMAKE_PREFIX_PATH=\"" << path_value("CMAKE_PREFIX_PATH", env_cmake)
              << "\"\n"
              << "export MANPATH=\"" << path_value("MANPATH", env_man) << "\"\n"
              << "export INFOPATH=\"" << path_value("INFOPATH", env_info) << "\"\n";
}

// ---------------------------------------------------------------------------
// Fish env-switch output
// ---------------------------------------------------------------------------
void emit_fish_env(const Config& config, const std::string& env_slug) {
    const auto layout = env_layout(config, env_slug);
    fs::path env_dir = layout.root;
    fs::path env_bin = env_dir / "bin";
    fs::path env_lib = env_dir / "lib";
    fs::path env_inc = env_dir / "include";
    fs::path env_pc = env_dir / "lib" / "pkgconfig";
    fs::path env_cmake = env_dir;
    fs::path env_man = env_dir / "share" / "man";
    fs::path env_info = env_dir / "share" / "info";
    fs::path den_bin =
        current_executable_path().value_or(config.den_home / "bin" / "den").parent_path();

    auto path_value = [](const char* name, const fs::path& path) {
        return fish_quote(prepend_paths(name, {path.string()}));
    };
    std::cout << "set -gx DEN_HOME " << fish_quote(config.den_home) << "\n"
              << "set -gx DEN_ENV " << fish_quote(env_slug) << "\n"
              << "set -g _DEN_ENV_BIN " << fish_quote(env_bin) << "\n"
              << "set -gx PATH " << build_path_fish(env_bin, layout.sbin, den_bin) << "\n"
              << "set -gx LIBRARY_PATH " << path_value("LIBRARY_PATH", env_lib) << "\n"
              << "set -gx CPATH " << path_value("CPATH", env_inc) << "\n"
              << "set -gx PKG_CONFIG_PATH " << path_value("PKG_CONFIG_PATH", env_pc) << "\n"
              << "set -gx CMAKE_PREFIX_PATH " << path_value("CMAKE_PREFIX_PATH", env_cmake) << "\n"
              << "set -gx MANPATH " << path_value("MANPATH", env_man) << "\n"
              << "set -gx INFOPATH " << path_value("INFOPATH", env_info) << "\n";
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void print_shell_init(const Config& config, const std::string& shell) {
    SPDLOG_DEBUG("emitting shell init for {}", shell);
    if (shell == "zsh" || shell == "bash") {
        emit_posix_init(config, shell);
    } else if (shell == "fish") {
        emit_fish_init(config);
    } else {
        throw std::invalid_argument("unsupported shell: " + shell +
                                    " (supported: zsh, bash, fish)");
    }
}

void print_env_switch(const Config& config, const std::string& env_arg) {
    // Resolve env path → filesystem slug under ~/.den/envs/.
    //   (empty)|default → active env (usually "/")
    //   /path            → env_slug(path)
    //   ROOT             → root env
    //   bare name        → env_slug("/" + name)
    std::string path;
    const char* inherited = std::getenv("DEN_ENV");
    if (inherited && *inherited && env_arg.empty()) {
        // DEN_ENV is an exported filesystem slug, not an environment path.
        // Validate its canonical encoding before using it under envs/.
        const std::string slug = inherited;
        path = slug == "/" ? "/" : slug_to_path(slug);
        if ((slug != "/" && env_slug(path) != slug) ||
            std::any_of(path.begin(), path.end(),
                        [](unsigned char c) { return c < ' ' || c == '\x7f'; }))
            throw std::invalid_argument("DEN_ENV is not a canonical environment slug");
    } else if (env_arg.empty() || env_arg == "default") {
        path = active_env_path(config.den_home);
    } else if (env_arg == "ROOT" || env_arg == "/") {
        path = "/";
    } else if (!env_arg.empty() && env_arg[0] == '/') {
        path = env_arg;
    } else {
        path = "/" + env_arg;
    }
    const std::string slug = env_slug(path);

    // Detect active shell from DEN_SHELL env var (set by shell-init wrapper),
    // falling back to SHELL.
    const char* shell_env = std::getenv("DEN_SHELL");
    if (!shell_env)
        shell_env = std::getenv("SHELL");
    std::string shell = shell_env ? shell_env : "";

    // Strip path prefix, e.g. "/bin/zsh" → "zsh".
    auto slash = shell.rfind('/');
    if (slash != std::string::npos)
        shell = shell.substr(slash + 1);

    SPDLOG_DEBUG("emitting env switch for path={} slug={} shell={}", path, slug, shell);

    if (shell == "fish") {
        emit_fish_env(config, slug);
    } else {
        // Default to POSIX-compatible output for zsh/bash and unknown shells.
        emit_posix_env(config, slug);
    }
}

} // namespace den
