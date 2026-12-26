#include "ui/plugin_center.h"

#include "ui/app.h"
#include "ui/main_window.h"
#include "ui/pane.h"
#include "ui/settings_sheet.h"

#include "fltk-omarchy/dialog.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/process.h"

#include <algorithm>
#include <memory>

namespace flo::ui {

namespace {

// The window that asked, or any other one when it has closed since.
MainWindow *alive(MainWindow *win) {
    const auto &all = App::get().windows();
    if (std::find(all.begin(), all.end(), win) != all.end())
        return win;
    return all.empty() ? nullptr : all.front();
}

void toast(MainWindow *win, const std::string &text) {
    if (MainWindow *w = alive(win))
        fo::Toast::show(w, text, 3);
}

} // namespace

void PluginCenter::reload() { list_ = plugins::list_plugins(); }

const plugins::PluginInfo *PluginCenter::find(const std::string &id) const {
    for (const auto &p : list_)
        if (p.id == id)
            return &p;
    return nullptr;
}

const plugins::PluginStatus *PluginCenter::status(const std::string &id) const {
    auto it = status_.find(id);
    return it == status_.end() ? nullptr : &it->second;
}

std::string PluginCenter::busy(const std::string &id) const {
    auto it = busy_.find(id);
    return it == busy_.end() ? std::string() : it->second;
}

std::string PluginCenter::error(const std::string &id) const {
    auto it = error_.find(id);
    return it == error_.end() ? std::string() : it->second;
}

void PluginCenter::start(const std::string &id, const std::string &what) {
    busy_[id] = what;
    error_.erase(id);
    SettingsSheet::refresh_open();
}

void PluginCenter::done(const std::string &id, const std::string &error) {
    busy_.erase(id);
    if (error.empty())
        error_.erase(id);
    else
        error_[id] = error;
    reload();
    query(id);
    App::get().refresh_plugin_mounts();
    SettingsSheet::refresh_open();
}

void PluginCenter::query(const std::string &id) {
    const plugins::PluginInfo *p = find(id);
    if (!p || !p->installed || !p->enabled) {
        status_.erase(id);
        ++asked_[id];
        return;
    }
    const unsigned turn = ++asked_[id];
    auto out = std::make_shared<plugins::PluginStatus>();
    fo::tasks::run([info = *p, out] { *out = plugins::query_status(info, 8000); },
                   [this, id, turn, out] {
                       if (asked_[id] != turn)
                           return;
                       status_[id] = std::move(*out);
                       SettingsSheet::refresh_open();
                   });
}

void PluginCenter::query_all() {
    for (const auto &p : list_)
        query(p.id);
}

void PluginCenter::set_on(MainWindow *win, const std::string &id, bool on) {
    const plugins::PluginInfo *p = find(id);
    if (!p || !busy(id).empty())
        return;
    if (!p->installed) {
        if (on)
            install(win, id);
        return;
    }
    if (!on)
        if (const auto *st = status(id))
            for (const auto &m : st->mounts)
                MainWindow::leave_folder(m.path);
    start(id, fo::i18n::arg(on ? fo::tr("Turning on %1\xE2\x80\xA6") : fo::tr("Turning off %1\xE2\x80\xA6"), p->name));
    auto ok = std::make_shared<bool>(false);
    auto err = std::make_shared<std::string>();
    fo::tasks::run([info = *p, on, ok, err] { *ok = plugins::switch_plugin(info, on, *err); },
                   [this, id, on, ok, err] {
                       if (*ok)
                           App::get().set_plugin_on(id, on);
                       done(id, *ok ? std::string() : *err);
                   });
}

void PluginCenter::install(MainWindow *win, const std::string &id) {
    const std::string name = find(id)->name;
    start(id, fo::i18n::arg(fo::tr("Installing %1\xE2\x80\xA6"), name));
    auto ok = std::make_shared<bool>(false);
    auto err = std::make_shared<std::string>();
    fo::tasks::run([id, ok, err] { *ok = plugins::install_plugin(id, "", *err); },
                   [this, win, ok, err, id, name] {
                       if (*ok) {
                           App::get().set_plugin_on(id, true);
                           toast(win, fo::i18n::arg(fo::tr("Installed %1"), name));
                       }
                       done(id, *ok ? std::string() : err->empty() ? fo::tr("Plugin action failed") : *err);
                   });
}

void PluginCenter::remove(MainWindow *win, const std::string &id) {
    const plugins::PluginInfo *p = find(id);
    if (!p || !busy(id).empty())
        return;
    const std::string name = p->name;
    fo::Dialog::confirm(
        win, fo::i18n::arg(fo::tr("Remove %1?"), name),
        fo::tr("Active mounts from this plugin will be disconnected."), fo::tr("Remove"),
        [this, win, id, name](bool yes) {
            if (!yes)
                return;
            if (const auto *st = status(id))
                for (const auto &m : st->mounts)
                    MainWindow::leave_folder(m.path);
            start(id, fo::i18n::arg(fo::tr("Removing %1\xE2\x80\xA6"), name));
            auto ok = std::make_shared<bool>(false);
            auto err = std::make_shared<std::string>();
            fo::tasks::run([id, ok, err] { *ok = plugins::remove_plugin(id, *err); },
                           [this, win, ok, err, id, name] {
                               if (*ok) {
                                   App::get().set_plugin_on(id, true); // a new install starts on
                                   toast(win, fo::i18n::arg(fo::tr("Removed %1"), name));
                               }
                               done(id, *ok ? std::string() : *err);
                           });
        },
        true);
}

void PluginCenter::run(MainWindow *win, const std::string &id, const plugins::PluginAction &act) {
    if (!busy(id).empty())
        return;
    if (act.fields.empty()) {
        if (!act.danger) {
            exec(win, id, act, act.payload_json);
            return;
        }
        fo::Dialog::confirm(
            win, act.title, act.message, act.submit,
            [this, win, id, act](bool yes) {
                if (yes)
                    exec(win, id, act, act.payload_json);
            },
            true);
        return;
    }
    fo::DialogSpec spec;
    spec.title = act.title;
    spec.message = act.message;
    spec.danger = act.danger;
    spec.buttons = {fo::tr("Cancel"), act.submit};
    std::string bool_name;
    for (const auto &f : act.fields) {
        if (f.is_bool && spec.check.empty()) {
            spec.check = f.label;
            spec.checked = f.initial_bool;
            bool_name = f.name;
        } else {
            fo::DialogField df;
            df.placeholder = f.label;
            df.initial = f.initial;
            df.secret = f.secret;
            spec.fields.push_back(std::move(df));
        }
    }
    fo::Dialog::ask(win, spec, [this, win, id, act, bool_name](const fo::DialogAnswer &ans) {
        if (ans.button != 1)
            return;
        std::vector<std::pair<std::string, std::string>> strs;
        std::vector<std::pair<std::string, bool>> bools;
        std::size_t idx = 0;
        for (const auto &f : act.fields) {
            if (f.is_bool && f.name == bool_name)
                bools.emplace_back(f.name, ans.checked);
            else if (idx < ans.values.size())
                strs.emplace_back(f.name, ans.values[idx++]);
        }
        exec(win, id, act, plugins::build_action_payload(act.payload_json, strs, bools));
    });
}

void PluginCenter::exec(MainWindow *win, const std::string &id, const plugins::PluginAction &act,
                        const std::string &payload) {
    const plugins::PluginInfo *p = find(id);
    if (!p || !p->installed)
        return;
    // Leaving a mount's folder first keeps Flo itself from holding it.
    if (const auto *st = status(id))
        for (const auto &m : st->mounts)
            if (m.disconnect_action == act.id && m.disconnect_payload == payload)
                MainWindow::leave_folder(m.path);
    start(id, act.label + "\xE2\x80\xA6");
    auto res = std::make_shared<plugins::ActionResult>();
    fo::tasks::run([info = *p, act, payload, res] { *res = plugins::run_action(info, act.id, payload, act.timeout_ms); },
                   [this, win, id, res] {
                       if (!res->ok) {
                           done(id, res->error.empty() ? fo::tr("Plugin action failed") : res->error);
                           return;
                       }
                       done(id);
                       MainWindow *w = alive(win);
                       if (!w)
                           return;
                       if (!res->message.empty())
                           fo::Toast::show(w, res->message, 3);
                       // Only for someone still looking at the panel: the
                       // window doesn't jump under other work.
                       if (!res->open_path.empty() && !SettingsSheet::open_page().empty()) {
                           SettingsSheet::close_open();
                           w->active_pane()->navigate(res->open_path);
                       }
                   });
}

} // namespace flo::ui
