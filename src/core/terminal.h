// Terminal launching helpers: normalize the target folder and build explicit
// working-directory arguments so single-instance terminals (Ghostty, WezTerm,
// GNOME Terminal, Konsole, etc.) open in the requested folder.
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace flo::terminal {

// Normalizes `folder` into an existing local directory: converts file:// URIs,
// steps up to the parent directory for regular files, and falls back to $HOME
// for virtual locations (recent://, starred://) or missing paths.
std::string resolve_dir(const std::string &folder);

// Builds argv for launching `program` in `dir`, appending the program's
// working-directory option when known.
std::vector<std::string> command_for(const std::string &program, const std::string &dir);

// Chooses the best Linux terminal command for `dir` using `find_program`
// (typically xdg::find_program), `env_terminal` ($TERMINAL), and whether an
// Omarchy graphical session is active.
std::vector<std::string> linux_command(const std::string &dir,
                                       const std::function<std::string(const std::string &)> &find_program,
                                       const std::string &env_terminal, bool omarchy_session);

// Rewrites an `xdg-terminal-exec --dir=<dir> --print-cmd` command when it
// invokes Ghostty with `--gtk-single-instance=true`, which drops
// `--working-directory=` when a Ghostty daemon is already running.
// Returns the rewritten argv, or empty if no rewrite is needed.
std::vector<std::string> rewrite_ghostty_single_instance(const std::vector<std::string> &printed_cmd,
                                                         const std::string &dir);

} // namespace flo::terminal
