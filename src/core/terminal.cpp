#include "core/terminal.h"

#include "core/fsutil.h"
#include "core/uri.h"
#include "core/xdg.h"

#include <cctype>
#include <cstdlib>

namespace flo::terminal {

namespace {

std::vector<std::string> split_ws(const std::string &s) {
    std::vector<std::string> out;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])))
            ++i;
        if (i >= s.size())
            break;
        const std::size_t start = i;
        while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i])))
            ++i;
        out.push_back(s.substr(start, i - start));
    }
    return out;
}

bool xdg_terminal_exec_supports_dir(const std::string &program_path) {
    // Only probe when `program_path` is a readable script on disk; virtual
    // test paths default to supporting --dir=.
    std::string text;
    if (!read_file_capped(program_path, 64u << 10, text, false) || text.empty())
        return true;
    return text.find("--dir") != std::string::npos;
}

} // namespace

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
    if (base == "omarchy-launch-terminal")
        return {program, "--dir=" + dir};
    if (base == "xdg-terminal-exec") {
        if (xdg_terminal_exec_supports_dir(program))
            return {program, "--dir=" + dir};
        return {program};
    }
    if (base == "ghostty")
        return {program, "--gtk-single-instance=false", "--working-directory=" + dir};
    if (base == "gnome-terminal" || base == "gnome-terminal-wrapper" ||
        base == "xfce4-terminal" || base == "tilix" || base == "terminator" || base == "kgx")
        return {program, "--working-directory=" + dir};
    if (base == "ptyxis")
        return {program, "--new-window", "--working-directory", dir};
    if (base == "alacritty" || base == "foot" || base == "footclient" || base == "blackbox" ||
        base == "blackbox-terminal")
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
        std::vector<std::string> candidates = {"omarchy-launch-terminal"};
        if (const char *op = std::getenv("OMARCHY_PATH"); op && *op)
            candidates.push_back(path_join(op, "bin/omarchy-launch-terminal"));
        if (const std::string home = xdg::home(); !home.empty())
            candidates.push_back(path_join(home, ".local/share/omarchy/bin/omarchy-launch-terminal"));
        candidates.push_back("/usr/share/omarchy/bin/omarchy-launch-terminal");
        for (const auto &c : candidates) {
            if (std::string omarchy = find_program(c); !omarchy.empty())
                return command_for(omarchy, dir);
        }
    }

    if (std::string xte = find_program("xdg-terminal-exec"); !xte.empty())
        return command_for(xte, dir);

    if (!env_terminal.empty()) {
        const std::vector<std::string> parts = split_ws(env_terminal);
        if (!parts.empty()) {
            if (std::string t = find_program(parts[0]); !t.empty()) {
                std::vector<std::string> cmd = command_for(t, dir);
                if (parts.size() > 1)
                    cmd.insert(cmd.begin() + 1, parts.begin() + 1, parts.end());
                return cmd;
            }
        }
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

std::vector<std::string> rewrite_ghostty_single_instance(const std::vector<std::string> &printed_cmd,
                                                         const std::string &dir) {
    if (printed_cmd.empty() || path_basename(printed_cmd[0]) != "ghostty")
        return {};
    bool has_single_instance = false;
    bool has_workdir = false;
    std::vector<std::string> out;
    out.reserve(printed_cmd.size() + 2);
    for (const auto &arg : printed_cmd) {
        if (arg == "--gtk-single-instance=true" || arg == "--gtk-single-instance=detect" ||
            arg == "--gtk-single-instance") {
            has_single_instance = true;
            out.push_back("--gtk-single-instance=false");
            continue;
        }
        if (arg.compare(0, 20, "--working-directory=") == 0 || arg == "--working-directory")
            has_workdir = true;
        out.push_back(arg);
    }
    if (!has_single_instance)
        return {};
    if (!has_workdir)
        out.push_back("--working-directory=" + dir);
    return out;
}

} // namespace flo::terminal
