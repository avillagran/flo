#include "ui/util.h"

#include "core/fsutil.h"
#include "core/terminal.h"
#include "core/xdg.h"

#include <gio/gio.h>

#include <cctype>
#include <cstdlib>
#include <map>

namespace flo::ui {

namespace {

bool app_bundle_installed(const std::string &app_name) {
    const std::string bundle = app_name + ".app";
    return is_dir(path_join("/Applications", bundle)) ||
           is_dir(path_join(path_join(xdg::home(), "Applications"), bundle));
}

} // namespace

std::string type_description(const std::string &mime) {
    static std::map<std::string, std::string> cache;
    if (mime.empty())
        return {};
    auto it = cache.find(mime);
    if (it != cache.end())
        return it->second;
    std::string out;
    gchar *ct = g_content_type_from_mime_type(mime.c_str());
    gchar *d = g_content_type_get_description(ct ? ct : mime.c_str());
    if (d) {
        out = d;
        g_free(d);
    }
    g_free(ct);
    if (!out.empty())
        out[0] = char(std::toupper(static_cast<unsigned char>(out[0])));
    cache[mime] = out;
    return out;
}

void open_default(const std::string &path) {
    const std::string parent = path_dirname(path);
    const std::string cwd = (!parent.empty() && parent[0] == '/' && is_dir(parent)) ? parent : xdg::home();
    spawn_detached({"/usr/bin/open", path}, cwd);
}

static bool launch_macos_terminal_app(const std::string &app, const std::string &dir) {
    if (app == "Alacritty")
        return spawn_detached({"/usr/bin/open", "-na", app, "--args", "--working-directory", dir}, dir);
    if (app == "WezTerm")
        return spawn_detached({"/usr/bin/open", "-na", app, "--args", "start", "--cwd", dir}, dir);
    return spawn_detached({"/usr/bin/open", "-a", app, dir}, dir);
}

bool open_terminal(const std::string &folder) {
    const std::string dir = terminal::resolve_dir(folder);
    if (const char *t = std::getenv("TERMINAL"); t && *t) {
        if (std::string prog = xdg::find_program(t); !prog.empty())
            return spawn_detached(terminal::command_for(prog, dir), dir);
        if (app_bundle_installed(t))
            return launch_macos_terminal_app(t, dir);
    }
    for (const char *app : {"Ghostty", "iTerm", "Warp", "Alacritty", "kitty", "WezTerm"}) {
        if (app_bundle_installed(app))
            return launch_macos_terminal_app(app, dir);
    }
    return spawn_detached({"/usr/bin/open", "-a", "Terminal", dir}, dir);
}

std::vector<AppChoice> apps_for(const std::string &) { return {}; }

bool launch_app(const std::string &id, const std::vector<std::string> &paths) {
    if (id.empty() || paths.empty())
        return false;
    std::vector<std::string> argv = {"/usr/bin/open", "-a", id};
    for (const auto &p : paths)
        argv.push_back(p);
    return spawn_detached(argv, path_dirname(paths.front()));
}

std::string set_default_app(const std::string &mime, const std::string &id) {
    if (mime.empty() || id.empty())
        return "No type to set a default for.";
    return "Changing default applications is not supported on macOS.";
}

std::string app_display_name(const std::string &id) { return id; }

std::string default_app_id(const std::string &) { return {}; }

} // namespace flo::ui
