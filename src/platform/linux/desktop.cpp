#include "ui/util.h"

#include "core/fsutil.h"
#include "core/process.h"
#include "core/terminal.h"
#include "core/xdg.h"

#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>

namespace flo::ui {

std::string type_description(const std::string &mime) {
    static std::map<std::string, std::string> cache;
    if (mime.empty())
        return {};
    auto it = cache.find(mime);
    if (it != cache.end())
        return it->second;
    std::string out;
    if (gchar *d = g_content_type_get_description(mime.c_str())) {
        out = d;
        g_free(d);
    }
    if (!out.empty())
        out[0] = char(std::toupper(static_cast<unsigned char>(out[0])));
    cache[mime] = out;
    return out;
}

void open_default(const std::string &path) {
    const std::string parent = path_dirname(path);
    const std::string cwd = (!parent.empty() && parent[0] == '/' && is_dir(parent)) ? parent : xdg::home();
    if (!xdg::find_program("xdg-open").empty())
        spawn_detached({"xdg-open", path}, cwd);
    else
        spawn_detached({"gio", "open", path}, cwd);
}

bool open_terminal(const std::string &folder) {
    const std::string dir = terminal::resolve_dir(folder);
    const char *env_t = std::getenv("TERMINAL");
    const bool omarchy_session =
        !std::getenv("FLO_TEST_RUN") &&
        (std::getenv("HYPRLAND_INSTANCE_SIGNATURE") || std::getenv("WAYLAND_DISPLAY"));

    // Ghostty's --gtk-single-instance=true ignores --working-directory= when
    // connecting to an existing daemon, opening in $HOME instead of `dir`.
    // Detect that via `xdg-terminal-exec --print-cmd` and launch Ghostty with
    // `--gtk-single-instance=false` (preserving uwsm-app OOMPolicy on Omarchy).
    if (!std::getenv("FLO_TEST_RUN")) {
        if (std::string xte = xdg::find_program("xdg-terminal-exec"); !xte.empty()) {
            RunOptions ro;
            ro.timeout_ms = 2000;
            const ProcessResult pr = run_process({xte, "--dir=" + dir, "--print-cmd"}, ro);
            if (pr.ok() && !pr.out.empty()) {
                std::vector<std::string> printed;
                std::size_t pos = 0;
                while (pos < pr.out.size()) {
                    std::size_t nl = pr.out.find('\n', pos);
                    std::string line = pr.out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    if (!line.empty())
                        printed.push_back(std::move(line));
                    if (nl == std::string::npos)
                        break;
                    pos = nl + 1;
                }
                std::vector<std::string> rewritten = terminal::rewrite_ghostty_single_instance(printed, dir);
                if (!rewritten.empty()) {
                    if (omarchy_session) {
                        if (std::string uwsm = xdg::find_program("uwsm-app"); !uwsm.empty()) {
                            std::vector<std::string> wrapped = {uwsm, "-p", "OOMPolicy=continue", "--"};
                            wrapped.insert(wrapped.end(), rewritten.begin(), rewritten.end());
                            return spawn_detached(wrapped, dir);
                        }
                    }
                    return spawn_detached(rewritten, dir);
                }
            }
        }
    }

    const std::vector<std::string> argv =
        terminal::linux_command(dir, xdg::find_program, env_t ? std::string(env_t) : std::string(), omarchy_session);
    if (argv.empty())
        return false;
    return spawn_detached(argv, dir);
}

std::vector<AppChoice> apps_for(const std::string &mime) {
    std::vector<AppChoice> out;
    if (mime.empty())
        return out;
    GAppInfo *def = g_app_info_get_default_for_type(mime.c_str(), FALSE);
    std::string def_id = def && g_app_info_get_id(def) ? g_app_info_get_id(def) : "";
    GList *all = g_app_info_get_all_for_type(mime.c_str());
    for (GList *l = all; l; l = l->next) {
        auto *info = G_APP_INFO(l->data);
        if (!g_app_info_should_show(info))
            continue;
        AppChoice c;
        c.id = g_app_info_get_id(info) ? g_app_info_get_id(info) : "";
        c.name = g_app_info_get_display_name(info) ? g_app_info_get_display_name(info) : c.id;
        c.is_default = !def_id.empty() && c.id == def_id;
        if (c.id.empty())
            continue;
        if (c.is_default)
            out.insert(out.begin(), c);
        else
            out.push_back(c);
    }
    g_list_free_full(all, g_object_unref);
    if (def)
        g_object_unref(def);
    return out;
}

bool launch_app(const std::string &id, const std::vector<std::string> &paths) {
    GDesktopAppInfo *info = g_desktop_app_info_new(id.c_str());
    if (!info)
        return false;
    GList *files = nullptr;
    for (const auto &p : paths)
        files = g_list_append(files, g_file_new_for_path(p.c_str()));
    GAppLaunchContext *ctx = g_app_launch_context_new();
    if (const char *ld = std::getenv("LIBDECOR_PLUGIN_DIR"); ld && std::strstr(ld, "/flo-libdecor-") != nullptr)
        g_app_launch_context_unsetenv(ctx, "LIBDECOR_PLUGIN_DIR");
    GError *err = nullptr;
    bool ok = g_app_info_launch(G_APP_INFO(info), files, ctx, &err);
    if (err)
        g_error_free(err);
    g_object_unref(ctx);
    g_list_free_full(files, g_object_unref);
    g_object_unref(info);
    return ok;
}

std::string set_default_app(const std::string &mime, const std::string &id) {
    if (mime.empty() || id.empty())
        return "No type to set a default for.";
    if (!xdg::find_program("xdg-mime").empty()) {
        RunOptions o;
        o.timeout_ms = 10000;
        ProcessResult r = run_process({"xdg-mime", "default", id, mime}, o);
        if (r.ok())
            return {};
        std::string why = r.err;
        while (!why.empty() && (why.back() == '\n' || why.back() == ' '))
            why.pop_back();
        return why.empty() ? "xdg-mime failed." : why;
    }
    GDesktopAppInfo *info = g_desktop_app_info_new(id.c_str());
    if (!info)
        return "That application is no longer installed.";
    GError *err = nullptr;
    bool ok = g_app_info_set_as_default_for_type(G_APP_INFO(info), mime.c_str(), &err);
    std::string why = err && err->message ? err->message : "";
    if (err)
        g_error_free(err);
    g_object_unref(info);
    return ok ? std::string() : (why.empty() ? std::string("The default couldn't be changed.") : why);
}

std::string app_display_name(const std::string &id) {
    if (id.empty())
        return {};
    GDesktopAppInfo *info = g_desktop_app_info_new(id.c_str());
    if (!info)
        return {};
    const char *n = g_app_info_get_display_name(G_APP_INFO(info));
    std::string name = n ? n : "";
    g_object_unref(info);
    return name;
}

std::string default_app_id(const std::string &mime) {
    GAppInfo *def = g_app_info_get_default_for_type(mime.c_str(), FALSE);
    std::string id = def && g_app_info_get_id(def) ? g_app_info_get_id(def) : "";
    if (def)
        g_object_unref(def);
    return id;
}

} // namespace flo::ui
