#include "ui/plugin_center.h"

#include "ui/app.h"
#include "ui/main_window.h"
#include "ui/pane.h"
#include "ui/plugin_session_dialog.h"
#include "ui/settings_sheet.h"

#include "core/plugin_catalog.h"
#include "core/updater.h"

#include "fltk-omarchy/dialog.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/process.h"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <thread>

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

void PluginCenter::refresh() {
    // Packages have no switch for updates: the list is asked for there too.
    if ((updater::self_update_enabled() && !App::get().settings().auto_updates) || std::getenv("FLO_NO_UPDATE_CHECK"))
        return;
    auto changed = std::make_shared<bool>(false);
    fo::tasks::run([changed] { *changed = plugins::refresh_catalog(); },
                   [this, changed] {
                       if (!*changed)
                           return;
                       reload();
                       SettingsSheet::refresh_open();
                   });
}

void PluginCenter::let_go(const std::string &id) const {
    if (const auto *st = status(id))
        for (const auto &m : st->mounts)
            MainWindow::leave_folder(m.path);
    for (const auto &m : App::get().places().plugin_mounts) // not asked yet
        if (m.plugin_id == id)
            MainWindow::leave_folder(m.path);
    PluginSessionDialog::close_for(id);
    for (MainWindow *w : App::get().windows()) {
        for (Pane *p : w->tab_panes())
            p->cancel_job_of(id);
        if (Pane *p = w->pane(1))
            p->cancel_job_of(id);
    }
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
        let_go(id);
    start(id, fo::i18n::arg(on ? fo::tr("Turning on %1\xE2\x80\xA6") : fo::tr("Turning off %1\xE2\x80\xA6"), fo::tr(p->name.c_str())));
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
    const std::string name = fo::tr(find(id)->name.c_str());
    start(id, fo::i18n::arg(fo::tr("Installing %1\xE2\x80\xA6"), name));
    auto ok = std::make_shared<bool>(false);
    auto err = std::make_shared<std::string>();
    fo::tasks::run([id, ok, err] {
                       plugins::refresh_catalog(); // it may have been withdrawn
                       *ok = plugins::install_plugin(id, "", *err);
                   },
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
    const std::string name = fo::tr(p->name.c_str());
    fo::Dialog::confirm(
        win, fo::i18n::arg(fo::tr("Remove %1?"), name),
        fo::tr("Active mounts from this plugin will be disconnected."), fo::tr("Remove"),
        [this, win, id, name](bool yes) {
            if (!yes)
                return;
            let_go(id);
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

void PluginCenter::ask(MainWindow *win, const plugins::PluginAction &act,
                       std::function<void(const std::string &)> then) {
    auto say = [](const std::string &s) { return s.empty() ? std::string() : std::string(fo::tr(s.c_str())); };
    if (act.fields.empty()) {
        fo::Dialog::confirm(
            win, say(act.title.empty() ? act.label : act.title), say(act.message),
            act.submit.empty() ? std::string(fo::tr("OK")) : say(act.submit),
            [then, payload = act.payload_json](bool yes) {
                if (yes)
                    then(payload);
            },
            act.danger);
        return;
    }
    fo::DialogSpec spec;
    spec.title = say(act.title.empty() ? act.label : act.title);
    spec.message = say(act.message);
    spec.danger = act.danger;
    spec.buttons = {fo::tr("Cancel"), act.submit.empty() ? std::string(fo::tr("OK")) : say(act.submit)};
    std::string bool_name;
    for (const auto &f : act.fields) {
        if (f.is_bool && spec.check.empty()) {
            spec.check = say(f.label);
            spec.checked = f.initial_bool;
            bool_name = f.name;
        } else if (!f.is_bool) {
            fo::DialogField df;
            df.placeholder = say(f.label);
            df.initial = f.initial;
            df.secret = f.secret;
            spec.fields.push_back(std::move(df));
        }
    }
    fo::Dialog::ask(win, spec, [act, bool_name, then](const fo::DialogAnswer &ans) {
        if (ans.button != 1)
            return;
        std::vector<std::pair<std::string, std::string>> strs;
        std::vector<std::pair<std::string, bool>> bools;
        std::size_t idx = 0;
        for (const auto &f : act.fields) {
            if (f.is_bool)
                bools.emplace_back(f.name, f.name == bool_name ? ans.checked : f.initial_bool);
            else if (idx < ans.values.size())
                strs.emplace_back(f.name, ans.values[idx++]);
        }
        then(plugins::build_action_payload(act.payload_json, strs, bools));
    });
}

void PluginCenter::run(MainWindow *win, const std::string &id, const plugins::PluginAction &act) {
    if (!busy(id).empty())
        return;
    if (act.fields.empty() && !act.danger) {
        exec(win, id, act, act.payload_json);
        return;
    }
    ask(win, act, [this, win, id, act](const std::string &payload) { exec(win, id, act, payload); });
}

void PluginCenter::cancel(const std::string &id) {
    auto it = running_.find(id);
    if (it != running_.end())
        it->second->cancel();
}

void PluginCenter::update(MainWindow *win, const std::string &id) {
    const plugins::PluginInfo *p = find(id);
    if (!p || !p->installed || !busy(id).empty())
        return;
    const std::string name = fo::tr(p->name.c_str());
    start(id, fo::i18n::arg(fo::tr("Updating %1\xE2\x80\xA6"), name));
    auto ok = std::make_shared<bool>(false);
    auto err = std::make_shared<std::string>();
    fo::tasks::run([id, ok, err] { *ok = plugins::install_plugin(id, FLO_VERSION, *err); },
                   [this, win, ok, err, id, name] {
                       plugins::forget_active_plugins();
                       if (*ok)
                           toast(win, fo::i18n::arg(fo::tr("Updated %1"), name));
                       done(id, *ok ? std::string() : err->empty() ? fo::tr("Plugin action failed") : *err);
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
    std::string doing = act.label.empty() ? act.title : act.label;
    doing = doing.empty() ? std::string() : std::string(fo::tr(doing.c_str()));
    if (doing.size() < 3 || doing.compare(doing.size() - 3, 3, "\xE2\x80\xA6") != 0)
        doing += "\xE2\x80\xA6";
    auto cancel = std::make_shared<CancelToken>();
    running_[id] = cancel; // before start(): the panel shows Cancel
    start(id, doing);
    auto res = std::make_shared<plugins::ActionResult>();
    auto poster = App::get().queue().poster();
    // Its own thread: signing in waits for a person, sometimes minutes.
    std::thread([this, info = *p, act, payload, res, cancel, poster, win, id] {
        *res = plugins::run_action(info, act.id, payload, act.timeout_ms, cancel.get());
        poster.post([this, win, id, res, cancel] {
                       running_.erase(id);
                       if (!res->ok && cancel->cancelled()) {
                           done(id);
                           return;
                       }
                       if (!res->ok) {
                           done(id, res->error.empty() ? fo::tr("Plugin action failed") : res->error);
                           return;
                       }
                       done(id);
                       MainWindow *w = alive(win);
                       if (!w)
                           return;
                       if (!res->message.empty())
                           fo::Toast::show(w, fo::tr(res->message.c_str()), 3);
                       // Only for someone still looking at the panel: the
                       // window doesn't jump under other work.
                       if (!res->open_path.empty() && !SettingsSheet::open_page().empty()) {
                           SettingsSheet::close_open();
                           if (res->open_path.find("://") != std::string::npos)
                               w->active_pane()->open_uri(res->open_path);
                           else
                               w->active_pane()->navigate(res->open_path);
                       } else if (res->has_next) {
                           run(w, id, res->next);
                       }
        });
    }).detach();
}

} // namespace flo::ui
