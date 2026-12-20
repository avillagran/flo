#include "core/terminal.h"

#include "core/fsutil.h"
#include "core/uri.h"
#include "core/xdg.h"

namespace flo::terminal {

std::string resolve_dir(const std::string &folder) {
    std::string p = folder;
    if (p.compare(0, 7, "file://") == 0) {
        std::string decoded = uri_to_path(p);
        if (!decoded.empty())
            p = std::move(decoded);
    }
    if (!p.empty() && p[0] == '/') {
        if (is_dir(p))
            return clean_path(p);
        if (exists_nofollow(p)) {
            std::string parent = path_dirname(p);
            if (is_dir(parent))
                return clean_path(parent);
        }
    }
    std::string home = xdg::home();
    if (!home.empty() && is_dir(home))
        return clean_path(home);
    return "/";
}

std::vector<std::string> command_for(const std::string &program, const std::string &dir) {
    if (program.empty())
        return {};
    const std::string base = path_basename(program);
    if (base == "omarchy-launch-terminal" || base == "xdg-terminal-exec")
        return {program, "--dir=" + dir};
    if (base == "ghostty" || base == "gnome-terminal" || base == "gnome-terminal-wrapper" ||
        base == "xfce4-terminal" || base == "tilix" || base == "terminator" || base == "kgx")
        return {program, "--working-directory=" + dir};
    if (base == "alacritty" || base == "foot" || base == "footclient" || base == "ptyxis" ||
        base == "blackbox" || base == "blackbox-terminal")
        return {program, "--working-directory", dir};
    if (base == "kitty")
        return {program, "--directory", dir};
    if (base == "wezterm")
        return {program, "start", "--cwd", dir};
    if (base == "konsole")
        return {program, "--workdir", dir};
    if (base == "rio")
        return {program, "--working-dir", dir};
    return {program};
}

std::vector<std::string> linux_command(const std::string &dir,
                                       const std::function<std::string(const std::string &)> &find_program,
                                       const std::string &env_terminal, bool omarchy_session) {
    if (!find_program)
        return {};

    if (omarchy_session && !find_program("uwsm-app").empty()) {
        std::string omarchy = find_program("omarchy-launch-terminal");
        if (omarchy.empty())
            omarchy = find_program("/usr/share/omarchy/bin/omarchy-launch-terminal");
        if (!omarchy.empty())
            return command_for(omarchy, dir);
    }

    if (std::string xte = find_program("xdg-terminal-exec"); !xte.empty())
        return command_for(xte, dir);

    if (!env_terminal.empty()) {
        if (std::string t = find_program(env_terminal); !t.empty())
            return command_for(t, dir);
    }

    static const char *const kFallbacks[] = {
        "ghostty", "alacritty", "kitty",          "foot",    "wezterm", "ptyxis",
        "kgx",     "gnome-terminal", "konsole", "xfce4-terminal", "xterm",
    };
    for (const char *name : kFallbacks) {
        if (std::string p = find_program(name); !p.empty())
            return command_for(p, dir);
    }
    return {};
}

} // namespace flo::terminal
