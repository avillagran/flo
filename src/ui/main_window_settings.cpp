// The settings panel's pages (ui/settings_sheet.h): one list of rows that
// the panel shows, its search reads and the commands palette runs. Each row
// reads its state here and changes it here; nothing else holds settings UI.
#include "ui/main_window.h"

#include "core/changelog.h"
#include "core/default_apps.h"
#include "core/folder_views.h"
#include "core/network.h"
#include "core/plugins.h"
#include "core/process.h"
#include "core/settings.h"
#include "core/shortcuts.h"
#include "core/updater.h"
#include "core/xdg.h"
#include "platform/platform.h"
#include "ui/app.h"
#include "ui/commands.h"
#include "ui/details.h"
#include "ui/pane.h"
#include "ui/plugin_center.h"
#include "ui/settings_sheet.h"
#include "ui/util.h"

#include "fltk-omarchy/dialog.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/sidebar.h"

#include <cctype>
#include <cstdlib>

namespace flo::ui {

namespace {

const char *const kPluginPage = "plugin:";

SettingRow row(const char *id, const char *group, std::string label, std::string detail = {}) {
    SettingRow r;
    r.id = id;
    r.group = group;
    r.label = std::move(label);
    r.detail = std::move(detail);
    return r;
}

SettingRow switch_row(const char *id, const char *group, std::string label, std::string detail, bool on,
                      std::function<void(int)> change) {
    SettingRow r = row(id, group, std::move(label), std::move(detail));
    r.has_switch = true;
    r.on = on;
    r.change = std::move(change);
    return r;
}

// A switch over one bool of the settings; `then` applies it.
SettingRow bool_row(const char *id, const char *group, std::string label, std::string detail, bool Settings::*field,
                    std::function<void()> then = {}) {
    return switch_row(id, group, std::move(label), std::move(detail), App::get().settings().*field,
                      [field, then](int on) {
                          App::get().settings().*field = on != 0;
                          App::get().save_settings();
                          if (then)
                              then();
                      });
}

void redraw_windows() {
    for (MainWindow *w : App::get().windows())
        w->redraw();
}

} // namespace

void MainWindow::open_settings(const std::string &page) {
    if (field_mode_ != Field::None)
        end_field(false);
    App::get().plugins().reload();
    auto *sheet = SettingsSheet::open(this, [this] { return settings_pages(); }, page);
    if (!sheet)
        return;
    auto shown = [](const std::string &id) {
        PluginCenter &pc = App::get().plugins();
        if (id == "plugins") {
            pc.query_all();
            pc.refresh();
        }
        else if (id.compare(0, 7, kPluginPage) == 0)
            pc.query(id.substr(7));
    };
    sheet->on_page(shown);
    shown(page);
}

void MainWindow::open_plugins(const std::string &select_id) {
    open_settings(select_id.empty() ? std::string("plugins") : kPluginPage + select_id);
}

// The palette runs every setting by name, as Files' does.
void MainWindow::add_settings_commands(std::vector<Command> &out) {
    App::get().plugins().reload();
    for (const auto &p : settings_pages()) {
        if (p.parent.empty())
            out.push_back({fo::i18n::arg(fo::tr("Preferences: %1"), p.title), {}, p.icon,
                           [this, id = p.id] { open_settings(id); }, true});
        for (const auto &r : p.rows) {
            if (r.text || r.label.empty())
                continue;
            const std::string icon = r.icon.empty() ? p.icon : r.icon;
            if (!r.options.empty()) {
                for (int k = 0; k < int(r.options.size()); ++k)
                    out.push_back({r.label + ": " + r.options[size_t(k)], {}, icon,
                                   [change = r.change, k] { change(k); }, r.enabled && k != r.selected});
            } else if (r.has_switch) {
                out.push_back({r.label + " \xC2\xB7 " + (r.on ? fo::tr("On") : fo::tr("Off")), r.keys, icon,
                               [change = r.change, on = r.on] { change(on ? 0 : 1); }, r.enabled && !r.busy});
            } else if (r.act) {
                out.push_back({r.label, r.keys, icon, r.act, r.enabled});
            } else {
                for (const auto &pill : r.pills)
                    out.push_back({r.label + ": " + pill.label, r.keys, icon, pill.run, r.enabled && pill.enabled});
            }
        }
    }
}

std::vector<SettingPage> MainWindow::settings_pages() {
    App &app = App::get();
    Settings &s = app.settings();
    std::vector<SettingPage> pages;

    // --- View
    {
        SettingPage p{"view", fo::tr("View"), "eye", {}, {}};
        const char *files = fo::tr("Files and folders"), *parts = fo::tr("Window parts");
        auto hidden = switch_row("hidden", files, fo::tr("Show hidden files"), {}, active_pane()->show_hidden(),
                                 [this](int) { active_pane()->toggle_hidden(); });
        hidden.keys = key(Cmd::Hidden);
        p.rows.push_back(hidden);
        p.rows.push_back(bool_row("thumbnails", files, fo::tr("Show thumbnails of pictures and videos"), {},
                                  &Settings::thumbnails, redraw_windows));
        p.rows.push_back(bool_row("sizes", files, fo::tr("Calculate sizes automatically"),
                                  fo::tr("Measures the folders on screen in the background."), &Settings::auto_sizes,
                                  [this] {
                                      if (App::get().settings().auto_sizes)
                                          active_pane()->measure_listed();
                                      redraw_windows();
                                  }));
        const int saved = int(app.folder_views().all().size());
        auto views = row("views", files, fo::tr("Saved folder views"),
                         fo::tr("Folders that keep their own view, sort and zoom (Actions \xE2\x86\x92 View)."));
        views.value = std::to_string(saved);
        views.enabled = saved > 0;
        views.pills = {{fo::tr("Forget all"), [this] {
                            fo::Dialog::confirm(this, fo::tr("Forget every saved folder view?"),
                                                fo::tr("The folders themselves are untouched."), fo::tr("Forget all"),
                                                [this](bool yes) {
                                                    if (!yes)
                                                        return;
                                                    FolderViews &fv = App::get().folder_views();
                                                    const auto all = fv.all();
                                                    for (const auto &v : all)
                                                        fv.forget(v.path);
                                                    if (!fv.save())
                                                        fo::Toast::show(this, fo::tr("The folder views can't be saved."),
                                                                        3, fo::Toast::Error);
                                                    SettingsSheet::refresh_open();
                                                });
                        }}};
        p.rows.push_back(views);
        auto inspector = switch_row("inspector", parts, fo::tr("Inspector"),
                                    fo::tr("Details and actions of what is selected, on the side."), details_on_,
                                    [this](int) { toggle_details(); });
        inspector.keys = key(Cmd::Inspector);
        p.rows.push_back(inspector);
        auto rail = switch_row("rail", parts, fo::tr("Keep the sidebar open"), {}, rail_->pinned(),
                               [this](int) { toggle_rail_pin(); });
        rail.keys = key(Cmd::RailToggle);
        p.rows.push_back(rail);
        auto bar = switch_row("opbar", parts, fo::tr("MC operation bar"),
                              fo::tr("The function keys F1 to F10 along the bottom."), s.operation_bar,
                              [this](int) { toggle_operation_bar(); });
        bar.keys = key(Cmd::OperationBar);
        p.rows.push_back(bar);
        auto order = row("order", parts, fo::tr("Sidebar order"), fo::tr("Drag places and drives to arrange them."));
        order.enabled = !s.rail_order.empty();
        order.pills = {{fo::tr("Reset"), [] {
                            App::get().settings().rail_order.clear();
                            App::get().save_settings();
                            App::get().refresh_places();
                        }}};
        p.rows.push_back(order);
        pages.push_back(std::move(p));
    }

    // --- Appearance (Files' "Interface borders" and "Theme")
    {
        SettingPage p{"look", fo::tr("Appearance"), "tag", {}, {}};
        auto theme = row("theme", "", fo::tr("Theme"),
                         fo::tr("System follows Omarchy's theme live; Tokyo Night changes Flo only."));
        theme.options = {fo::tr("System"), "Tokyo Night"};
        theme.selected = s.local_theme ? 1 : 0;
        theme.words = "color dark light";
        theme.change = [](int k) {
            Settings &st = App::get().settings();
            st.local_theme = k == 1;
            App::get().save_settings();
            apply_look(st);
        };
        p.rows.push_back(theme);
        static const char *const corners[] = {"omarchy", "square", "rounded"};
        auto borders = row("corners", "", fo::tr("Borders"), {});
        borders.options = {"Omarchy", fo::tr("Square"), fo::tr("Rounded")};
        borders.selected = s.corners == "square" ? 1 : s.corners == "rounded" ? 2 : 0;
        borders.change = [](int k) {
            Settings &st = App::get().settings();
            st.corners = corners[k];
            App::get().save_settings();
            apply_look(st);
        };
        p.rows.push_back(borders);
        auto motion = row("motion", "", fo::tr("Animations"), fo::tr("System follows Hyprland's own setting."));
        motion.options = {fo::tr("System"), fo::tr("On"), fo::tr("Off")};
        motion.selected = s.animations < 0 ? 0 : s.animations ? 1 : 2;
        motion.change = [](int k) {
            Settings &st = App::get().settings();
            st.animations = k == 0 ? -1 : k == 1 ? 1 : 0;
            App::get().save_settings();
            apply_look(st);
        };
        p.rows.push_back(motion);
        pages.push_back(std::move(p));
    }

    // --- Shortcuts (Files: two profiles, applied live to every window)
    {
        SettingPage p{"keys", fo::tr("Shortcuts"), "keyboard", {}, {}};
        auto profile = row("profile", "", fo::tr("Shortcuts"),
                           fo::tr("Nautilus uses the keys of GNOME's file manager."));
        profile.options = {"Files", "Nautilus"};
        profile.words = "keyboard gnome profile";
        profile.selected = s.shortcuts == ShortcutProfile::Nautilus ? 1 : 0;
        profile.change = [this](int k) {
            set_shortcut_profile(k == 1 ? ShortcutProfile::Nautilus : ShortcutProfile::Files);
        };
        p.rows.push_back(profile);
        auto help = row("help", "", fo::tr("Shortcut help"), fo::tr("Every key of the chosen profile."));
        help.keys = key(Cmd::Help);
        help.act = [this] { show_help(); };
        p.rows.push_back(help);
        pages.push_back(std::move(p));
    }

    add_plugin_pages(pages);
    add_system_page(pages);

    // --- Changelog
    {
        SettingPage p{"changelog", fo::tr("Changelog"), "recent", {}, {}};
        for (const auto &v : changelog::versions()) {
            std::string group = "Flo " + v.number;
            if (v.date)
                group += " \xC2\xB7 " + fo::i18n::format_date(v.date);
            for (const auto &section : v.sections) {
                auto title = row("", group.c_str(), fo::tr(section.title.c_str()));
                title.text = true;
                p.rows.push_back(title);
                for (const auto &entry : section.entries) {
                    auto line = row("", group.c_str(), {}, fo::tr(entry.c_str()));
                    line.text = line.bullet = true;
                    p.rows.push_back(line);
                }
            }
        }
        auto all = row("releases", "", fo::tr("Every version on GitHub"));
        all.words = "changelog news releases";
        all.link = true;
        all.act = [] { open_default("https://github.com/avillagran/flo/releases"); };
        p.rows.push_back(all);
        pages.push_back(std::move(p));
    }

    // --- About
    {
        SettingPage p{"about", fo::tr("About Flo"), "info", {}, {}};
        auto name = row("flo", "", "Flo " + std::string(FLO_VERSION), fo::tr("File manager, Light, lOw memory"));
        name.icon = "folder-open";
        name.text = true;
        p.rows.push_back(name);
        auto body = row("body", "", {},
                        fo::tr("Built to be the fastest, lightest everyday file manager \xE2\x80\x94 native, "
                               "multi-language, and made to measure for me. It is not trying to replace anyone else's "
                               "file manager."));
        body.text = true;
        p.rows.push_back(body);
        auto by = row("by", "", fo::tr("Developed by"));
        by.value = "Andr\xC3\xA9s Villagr\xC3\xA1n";
        by.text = true;
        p.rows.push_back(by);
        auto memory = row("memory", "", fo::tr("Memory in use"));
        memory.value = platform::self_memory_label();
        memory.text = true;
        p.rows.push_back(memory);
        auto x = row("x", "", "X");
        x.value = "@avillagran";
        x.link = true;
        x.act = [] { open_default("https://x.com/avillagran"); };
        p.rows.push_back(x);
        auto repo = row("github", "", "GitHub");
        repo.value = "github.com/avillagran/flo";
        repo.link = true;
        repo.act = [] { open_default("https://github.com/avillagran/flo"); };
        p.rows.push_back(repo);
        pages.push_back(std::move(p));
    }
    return pages;
}

// --- Plugins ------------------------------------------------------------------------

void MainWindow::add_plugin_pages(std::vector<SettingPage> &pages) {
    PluginCenter &pc = App::get().plugins();
    Settings &s = App::get().settings();
    SettingPage list{"plugins", fo::tr("Plugins"), "layers", {}, {}};
    std::vector<SettingPage> own;
    const auto section = [](const std::string &group) {
        return group == "cloud"    ? fo::tr("Cloud drives")
               : group == "share"  ? fo::tr("Share")
               : group == "device" ? fo::tr("Devices and servers")
               : group == "tool"   ? fo::tr("File tools")
                                   : fo::tr("Others");
    };
    // What Flo speaks with on its own when the app is on this computer, until
    // the plugin of the same name takes its place.
    struct Uses {
        const char *id, *program, *detail;
    };
    const Uses uses[] = {
        {"localsend", "localsend", fo::tr("Share with nearby devices from the Share menu.")},
        {"tailscale", "tailscale", fo::tr("Your tailnet's machines in the sidebar, and Taildrop in the Share menu.")},
    };
    // What a plugin says, translated when it is one of its fixed sentences;
    // the command that installs something stays as it is.
    const auto words = [](const std::string &s) {
        const std::string with = "Install it with: ";
        const auto at = s.find(with);
        const std::string first = at == std::string::npos ? s : s.substr(0, at > 0 ? at - 1 : 0);
        std::string out = first.empty() ? first : std::string(fo::tr(first.c_str()));
        if (at != std::string::npos)
            out += (out.empty() ? "" : " ") + fo::i18n::arg(fo::tr("Install it with: %1"), s.substr(at + with.size()));
        return out;
    };
    const auto open_place = [this](const std::string &path) {
        SettingsSheet::close_open();
        if (path.find("://") != std::string::npos)
            active_pane()->open_uri(path);
        else
            active_pane()->navigate(path);
    };
    for (const char *group : {"cloud", "share", "device", "tool", ""})
    for (const auto &info : pc.list()) {
        const std::string known = info.group == "cloud" || info.group == "share" || info.group == "device" ||
                                          info.group == "tool"
                                      ? info.group
                                      : std::string();
        if (known != group)
            continue;
        const std::string id = info.id, busy = pc.busy(id), error = pc.error(id);
        const plugins::PluginStatus *st = info.enabled ? pc.status(id) : nullptr;
        const Uses *own_way = nullptr;
        for (const Uses &u : uses)
            if (!info.installed && id == u.id && !xdg::find_program(u.program).empty())
                own_way = &u;
        if (!info.offered && !own_way)
            continue;
        const bool on = own_way ? s.plugin_on(id) : info.installed && info.enabled;
        const std::string about = words(info.description), name = words(info.name);
        SettingRow r = switch_row(("plugin-" + id).c_str(), section(known), name,
                                  own_way ? std::string(own_way->detail) : about, on, [this, id, own = own_way != nullptr](int to) {
                                      if (own)
                                          App::get().set_plugin_on(id, to != 0);
                                      else
                                          App::get().plugins().set_on(this, id, to != 0);
                                  });
        r.icon = info.icon.empty() ? "layers" : info.icon;
        r.words = "plugin " + id;
        if (info.beta && !own_way)
            r.tag = fo::tr("Beta");
        r.switch_only = !info.installed && !own_way;
        if (!busy.empty()) {
            r.busy = true;
            r.detail = busy;
        } else if (!error.empty()) {
            r.problem = true;
            r.detail = words(error);
        } else if (st && !st->dependency_missing.empty()) {
            r.problem = true;
            r.detail = words(st->dependency_missing);
        } else if (st && !st->ok && !st->error.empty()) {
            r.problem = true;
            r.detail = words(st->error);
        } else if (st && !st->summary.empty()) {
            r.detail = words(st->summary);
        }

        if (info.installed || (own_way && info.offered)) {
            SettingPage p{kPluginPage + id, name, r.icon, "plugins", {}};
            SettingRow head = r;
            head.id = "on";
            head.group.clear();
            head.label = fo::i18n::arg(fo::tr("Use %1"), name);
            head.icon.clear();
            p.rows.push_back(head);
            const bool idle = busy.empty();
            if (!idle && pc.cancellable(id)) {
                SettingRow stop = row("cancel", "", fo::tr("Cancel"), busy);
                stop.act = [id] { App::get().plugins().cancel(id); };
                p.rows.push_back(stop);
            }
            if (st) {
                for (const auto &m : st->mounts) {
                    SettingRow mr = row(("mount-" + m.id).c_str(), fo::tr("Connected"), m.label, tilde(m.path));
                    mr.icon = m.icon.empty() ? "server" : m.icon;
                    mr.pills.push_back({fo::tr("Open"), [open_place, path = m.path] { open_place(path); }});
                    if (!m.disconnect_action.empty()) {
                        plugins::PluginAction off;
                        off.id = m.disconnect_action;
                        off.label = fo::tr("Disconnect");
                        off.payload_json = m.disconnect_payload;
                        mr.pills.push_back({off.label, [this, id, off] { App::get().plugins().run(this, id, off); },
                                            false, idle});
                    }
                    p.rows.push_back(mr);
                }
                int n = 0;
                for (const auto &it : st->items) {
                    SettingRow ir = row(("item-" + std::to_string(n++)).c_str(), fo::tr("Set up"), words(it.title),
                                        words(it.detail));
                    ir.icon = it.icon.empty() ? "refresh" : it.icon;
                    ir.text = it.actions.empty() && it.open_path.empty();
                    if (!it.open_path.empty())
                        ir.pills.push_back({fo::tr("Open"), [open_place, path = it.open_path] { open_place(path); }});
                    for (const auto &a : it.actions)
                        ir.pills.push_back({words(a.label), [this, id, a] { App::get().plugins().run(this, id, a); },
                                            a.danger, idle});
                    p.rows.push_back(ir);
                }
                for (const auto &a : st->actions) {
                    SettingRow ar = row(("action-" + a.id).c_str(), fo::tr("Actions"), words(a.label));
                    ar.enabled = idle;
                    ar.act = [this, id, a] { App::get().plugins().run(this, id, a); };
                    p.rows.push_back(ar);
                }
            }
            if (info.installed) {
                SettingRow gone = row("remove", fo::tr("Installed"),
                                      info.version.empty() ? name : name + " " + info.version, about);
                if (info.outdated())
                    gone.pills.push_back({fo::tr("Update"), [this, id] { App::get().plugins().update(this, id); },
                                          false, idle});
                gone.pills.push_back({fo::tr("Remove"), [this, id] { App::get().plugins().remove(this, id); }, true,
                                      idle});
                p.rows.push_back(gone);
            } else {
                SettingRow get = row("install", fo::tr("Plugin"), fo::i18n::arg(fo::tr("Download the %1 plugin"), name), about);
                get.enabled = idle;
                if (info.beta)
                    get.tag = fo::tr("Beta");
                get.act = [this, id] { App::get().plugins().install(this, id); };
                p.rows.push_back(get);
            }
            own.push_back(std::move(p));
            r.open = kPluginPage + id;
        }
        list.rows.push_back(std::move(r));
    }
    pages.push_back(std::move(list));
    for (auto &p : own)
        pages.push_back(std::move(p));
}

// --- System > Default applications -------------------------------------------
//
// Flo as the desktop's file manager (inode/directory in mimeapps.list) and
// file chooser (xdg-desktop-portal's FileChooser). Each shows its state;
// each change is confirmed first, remembers what it replaced and can put
// it back. Nothing here runs unless the user picks it.

namespace {

std::string file_manager_id() {
    std::string id = default_apps::user_default(default_apps::mimeapps_path(), default_apps::kDirectoryMime);
    return id.empty() ? default_app_id(default_apps::kDirectoryMime) : id;
}

std::string app_label(const std::string &id) {
    if (id.empty())
        return fo::tr("none");
    std::string name = app_display_name(id);
    return name.empty() ? id : name;
}

std::string backend_label(const std::string &backend) {
    if (backend.empty())
        return fo::tr("none");
    if (backend == default_apps::kPortalName)
        return "Flo";
    if (backend == "gtk")
        return "GTK";
    if (backend == "gnome")
        return "GNOME";
    if (backend == "kde")
        return "KDE";
    std::string b = backend;
    b[0] = char(std::toupper(static_cast<unsigned char>(b[0])));
    return b;
}

std::string self_exe() { return executable_path(); }

// What the shortcut runs: "flo" when that is on the PATH, else this binary.
std::string flo_command() {
    return xdg::find_program("flo").empty() ? self_exe() : std::string("flo");
}

std::string short_home(const std::string &file) {
    const std::string home = xdg::home();
    if (file.compare(0, home.size() + 1, home + "/") == 0)
        return "~" + file.substr(home.size());
    return file;
}

// Every %1 and %2 of `text` (fo::i18n::arg() fills one at a time, so a
// sentence that names something twice needs this).
std::string fill(std::string text, const std::string &one, const std::string &two = {}) {
    for (std::size_t p = 0; (p = text.find('%', p)) != std::string::npos;) {
        const char d = p + 1 < text.size() ? text[p + 1] : 0;
        if (d != '1' && d != '2') {
            ++p;
            continue;
        }
        const std::string &v = d == '1' ? one : two;
        text.replace(p, 2, v);
        p += v.size();
    }
    return text;
}

// Hyprland picks up the new bindings (it may already watch the file).
void reload_hyprland() {
    if (!std::getenv("HYPRLAND_INSTANCE_SIGNATURE"))
        return;
    const std::string hyprctl = xdg::find_program("hyprctl");
    if (hyprctl.empty())
        return;
    RunOptions ro;
    ro.timeout_ms = 3000;
    run_process({hyprctl, "reload"}, ro);
}

} // namespace

void MainWindow::use_flo_for_everything() {
    fo::Dialog::confirm(
        this, fo::tr("Use Flo for everything"),
        fo::tr("Flo will open folders, pick files for apps and open with Super+Shift+F. Each part can be "
               "restored from here. Restart xdg-desktop-portal or log in again for apps to pick files with Flo."),
        fo::tr("Use Flo"), [this](bool ok) {
            if (!ok)
                return;
            Settings &s = App::get().settings();
            std::string err;
            if (file_manager_id() != default_apps::kFloDesktopId) {
                default_apps::Previous prev;
                err = default_apps::set_default(default_apps::mimeapps_path(), default_apps::kDirectoryMime,
                                                default_apps::kFloDesktopId, &prev);
                if (err.empty())
                    s.previous_file_manager = prev.encode();
            }
            const auto desk = default_apps::current_desktops();
            if (err.empty() && default_apps::file_chooser_backend(desk) != default_apps::kPortalName) {
                err = default_apps::install_portal_backend(self_exe());
                default_apps::Previous prev;
                if (err.empty())
                    err = default_apps::set_file_chooser(desk, default_apps::kPortalName, &prev);
                if (err.empty())
                    s.previous_file_chooser = prev.encode();
            }
            if (err.empty() && !default_apps::omarchy_bindings_path().empty() &&
                !default_apps::omarchy_shortcut_is_flo()) {
                err = default_apps::set_omarchy_shortcut(flo_command());
                if (err.empty())
                    reload_hyprland();
            }
            App::get().save_settings();
            if (!err.empty()) {
                fo::Toast::show(this, fo::tr(err.c_str()), 4, fo::Toast::Error);
                return;
            }
            fo::Toast::show(this, fo::tr("Flo is used for everything now \xC2\xB7 restart xdg-desktop-portal to apply"), 4);
        });
}

void MainWindow::toggle_omarchy_shortcut() {
    const std::string file = default_apps::omarchy_bindings_path();
    if (file.empty())
        return;
    if (default_apps::omarchy_shortcut_is_flo()) {
        fo::Dialog::confirm(
            this, fo::tr("Open Flo with Super+Shift+F"),
            fo::i18n::arg(fo::tr("Super+Shift+F will open the previous file manager again: the block Flo added "
                                 "to %1 is removed."),
                          short_home(file)),
            fo::tr("Restore"), [this](bool ok) {
                if (!ok)
                    return;
                std::string err = default_apps::remove_omarchy_shortcut();
                if (!err.empty()) {
                    fo::Toast::show(this, fo::tr(err.c_str()), 4, fo::Toast::Error);
                    return;
                }
                reload_hyprland();
                SettingsSheet::refresh_open();
                fo::Toast::show(this, fo::tr("Super+Shift+F opens the previous file manager again"), 3);
            });
        return;
    }
    fo::Dialog::confirm(
        this, fo::tr("Open Flo with Super+Shift+F"),
        fo::i18n::arg(fo::tr("Flo will add a marked block for Super+Shift+F at the end of %1; the rest stays. "
                             "Unchecking removes it and the previous shortcut comes back."),
                      short_home(file)),
        fo::tr("Use Flo"), [this](bool ok) {
            if (!ok)
                return;
            std::string err = default_apps::set_omarchy_shortcut(flo_command());
            if (!err.empty()) {
                fo::Toast::show(this, fo::tr(err.c_str()), 4, fo::Toast::Error);
                return;
            }
            reload_hyprland();
            SettingsSheet::refresh_open();
            fo::Toast::show(this, fo::tr("Super+Shift+F opens Flo now"), 3);
        });
}

void MainWindow::use_flo_as_file_manager() {
    const std::string fm = file_manager_id();
    if (fm == default_apps::kFloDesktopId) {
        fo::Toast::show(this, fo::tr("Flo already opens folders"), 2.5);
        return;
    }
    const std::string msg = fill(
        fo::tr("Folders open with %1 now. Flo will open them instead: only the inode/directory entry of "
               "~/.config/mimeapps.list changes. You can restore %1 from Preferences \xE2\x86\x92 Default applications."),
        app_label(fm));
    fo::Dialog::confirm(this, fo::tr("Use Flo as the default file manager"), msg, fo::tr("Use Flo"), [this](bool ok) {
        if (!ok)
            return;
        default_apps::Previous prev;
        std::string err = default_apps::set_default(default_apps::mimeapps_path(), default_apps::kDirectoryMime,
                                                    default_apps::kFloDesktopId, &prev);
        if (!err.empty()) {
            fo::Toast::show(this, fo::tr(err.c_str()), 4, fo::Toast::Error);
            return;
        }
        App::get().settings().previous_file_manager = prev.encode();
        App::get().save_settings();
        fo::Toast::show(this, fo::tr("Flo is now the default file manager"), 3);
    });
}

void MainWindow::restore_file_manager() {
    const auto prev = default_apps::Previous::decode(App::get().settings().previous_file_manager);
    if (!prev.valid)
        return;
    const std::string name = app_label(prev.had ? prev.value : std::string());
    fo::Dialog::confirm(this, fo::tr("Restore the previous file manager"),
                        fo::i18n::arg(fo::tr("Folders will open with %1 again, as before Flo was chosen."), name),
                        fo::tr("Restore"), [this, prev](bool ok) {
                            if (!ok)
                                return;
                            std::string err = default_apps::restore_default(default_apps::mimeapps_path(),
                                                                            default_apps::kDirectoryMime, prev);
                            if (!err.empty()) {
                                fo::Toast::show(this, fo::tr(err.c_str()), 4, fo::Toast::Error);
                                return;
                            }
                            App::get().settings().previous_file_manager.clear();
                            App::get().save_settings();
                            fo::Toast::show(this, fo::tr("The previous file manager is back"), 3);
                        });
}

void MainWindow::use_flo_as_file_chooser() {
    const auto desk = default_apps::current_desktops();
    const std::string fc = default_apps::file_chooser_backend(desk);
    if (fc == default_apps::kPortalName) {
        fo::Toast::show(this, fo::tr("Flo is already the file chooser"), 2.5);
        return;
    }
    std::string file = default_apps::portal_config_path(desk);
    const std::string home = xdg::home();
    if (file.compare(0, home.size() + 1, home + "/") == 0)
        file = "~" + file.substr(home.size());
    const std::string msg = fill(
        fo::tr("Apps that ask the desktop portal for files use %1 now. Flo will be registered as a "
                             "portal backend for your user and named as the file chooser in %2; the other lines "
                             "stay. Restart xdg-desktop-portal (systemctl --user restart xdg-desktop-portal) or log "
                             "in again for apps to use it. You can restore %1 from here."),
        backend_label(fc), file);
    fo::Dialog::confirm(this, fo::tr("Use Flo as the file chooser"), msg, fo::tr("Use Flo"), [this, desk](bool ok) {
        if (!ok)
            return;
        std::string err = default_apps::install_portal_backend(self_exe());
        default_apps::Previous prev;
        if (err.empty())
            err = default_apps::set_file_chooser(desk, default_apps::kPortalName, &prev);
        if (!err.empty()) {
            fo::Toast::show(this, fo::tr(err.c_str()), 4, fo::Toast::Error);
            return;
        }
        App::get().settings().previous_file_chooser = prev.encode();
        App::get().save_settings();
        fo::Toast::show(this, fo::tr("Flo is the file chooser now \xC2\xB7 restart xdg-desktop-portal to apply"), 4);
    });
}

void MainWindow::restore_file_chooser() {
    const auto prev = default_apps::Previous::decode(App::get().settings().previous_file_chooser);
    if (!prev.valid)
        return;
    const std::string name = backend_label(prev.had ? prev.value : std::string());
    fo::Dialog::confirm(
        this, fo::tr("Restore the previous file chooser"),
        fo::i18n::arg(fo::tr("Apps will pick files with %1 again after xdg-desktop-portal restarts."), name),
        fo::tr("Restore"), [this, prev](bool ok) {
            if (!ok)
                return;
            std::string err = default_apps::restore_file_chooser(default_apps::current_desktops(), prev);
            if (!err.empty()) {
                fo::Toast::show(this, fo::tr(err.c_str()), 4, fo::Toast::Error);
                return;
            }
            App::get().settings().previous_file_chooser.clear();
            App::get().save_settings();
            fo::Toast::show(this, fo::tr("The previous file chooser is back \xC2\xB7 restart xdg-desktop-portal to apply"), 4);
        });
}


void MainWindow::add_system_page(std::vector<SettingPage> &pages) {
    App &app = App::get();
    const Settings &s = app.settings();
    SettingPage p{"system", fo::tr("System"), "monitor", {}, {}};
#if !defined(__APPLE__)
    const char *defaults = fo::tr("Default applications");
    const std::string fm = file_manager_id();
    const bool fm_flo = fm == default_apps::kFloDesktopId;
    const bool fm_back = default_apps::Previous::decode(s.previous_file_manager).valid;
    const std::string fc = default_apps::file_chooser_backend(default_apps::current_desktops());
    const bool fc_flo = fc == default_apps::kPortalName;
    const bool fc_back = default_apps::Previous::decode(s.previous_file_chooser).valid;
    const bool omarchy = !default_apps::omarchy_bindings_path().empty();
    const bool key_flo = omarchy && default_apps::omarchy_shortcut_is_flo();
    if (!(fm_flo && fc_flo && (key_flo || !omarchy))) {
        auto all = row("everything", defaults, fo::tr("Use Flo for everything"),
                       fo::tr("Open folders, pick files for other apps and answer Super+Shift+F."));
        all.pills = {{fo::tr("Use Flo"), [this] { use_flo_for_everything(); }}};
        p.rows.push_back(all);
    }
    // Turning one off puts back what it replaced; without a record of that
    // there is nothing to go back to, so the switch rests.
    auto manager = switch_row("manager", defaults, fo::tr("Use Flo as the default file manager"),
                              fo::i18n::arg(fo::tr("Folders open with: %1"), app_label(fm)), fm_flo,
                              [this](int on) { on ? use_flo_as_file_manager() : restore_file_manager(); });
    manager.enabled = !fm_flo || fm_back;
    p.rows.push_back(manager);
    auto chooser = switch_row("chooser", defaults, fo::tr("Use Flo as the file chooser"),
                              fo::i18n::arg(fo::tr("File chooser: %1"), backend_label(fc)), fc_flo,
                              [this](int on) { on ? use_flo_as_file_chooser() : restore_file_chooser(); });
    chooser.enabled = !fc_flo || fc_back;
    p.rows.push_back(chooser);
    if (omarchy)
        p.rows.push_back(switch_row("shortcut", defaults, fo::tr("Open Flo with Super+Shift+F"), {}, key_flo,
                                    [this](int) { toggle_omarchy_shortcut(); }));
#endif

    const char *session = fo::tr("Session");
    p.rows.push_back(bool_row("restore", session, fo::tr("Restore the last session when Flo starts"),
                              fo::tr("Its tabs come back when Flo opens without a folder."),
                              &Settings::restore_session));
    auto save = row("save", session, dual_ ? fo::tr("Save only this group") : fo::tr("Save session"),
                    fo::tr("Keeps this window's tabs as the session."));
    save.act = [this] { App::get().save_session(this); };
    p.rows.push_back(save);
    auto servers = row("servers", session, fo::tr("Recent servers"), fo::tr("The ones the Connect dialog offers."));
    servers.value = std::to_string(s.recent_servers.size());
    servers.enabled = !s.recent_servers.empty();
    servers.pills = {{fo::tr("Clear"), [] {
                          App::get().settings().recent_servers.clear();
                          App::get().save_settings();
                      }}};
    p.rows.push_back(servers);

    if (updater::self_update_enabled()) {
        const char *updates = fo::tr("Updates");
        p.rows.push_back(bool_row("updates", updates, fo::tr("Look for updates automatically"), {},
                                  &Settings::auto_updates));
        auto check = row("check", updates, fo::tr("Check for updates\xE2\x80\xA6"));
        check.act = [this] {
            SettingsSheet::close_open(); // the update bar shows under it
            App::get().check_for_updates(true, this);
        };
        p.rows.push_back(check);
    }
    pages.push_back(std::move(p));
}

} // namespace flo::ui
