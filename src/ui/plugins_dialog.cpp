#include "ui/plugins_dialog.h"

#include "core/fsutil.h"
#include "ui/app.h"
#include "ui/util.h"

#include "fltk-omarchy/anim.h"
#include "fltk-omarchy/dialog.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/icons.h"
#include "fltk-omarchy/paint.h"
#include "fltk-omarchy/process.h"
#include "fltk-omarchy/shell.h"
#include "fltk-omarchy/text.h"
#include "fltk-omarchy/theme.h"
#include "fltk-omarchy/widgets.h"

#include <FL/Fl.H>
#include <FL/fl_draw.H>

#include <algorithm>

namespace flo::ui {

namespace {
const int kPad = 28, kTitleH = 22, kSubH = 18, kButtonH = 36, kGap = 14, kPluginRowH = 54, kItemRowH = 40;
PluginsDialog *g_open = nullptr;

} // namespace

PluginsDialog *PluginsDialog::open(fo::Window *win, std::function<void(const std::string &)> open_path,
                                   const std::string &select_id) {
    if (!win)
        return nullptr;
    if (g_open)
        g_open->close();
    auto *d = new PluginsDialog();
    g_open = d;
    d->open_path_ = std::move(open_path);
    d->begin();
    d->remove_btn_ = new fo::Button(0, 0, 90, kButtonH);
    d->refresh_btn_ = new fo::Button(0, 0, 90, kButtonH);
    d->close_btn_ = new fo::Button(0, 0, 90, kButtonH);
    d->end();
    d->remove_btn_->copy_label(fo::tr("Remove"));
    d->refresh_btn_->copy_label(fo::tr("Refresh"));
    d->close_btn_->copy_label(fo::tr("Close"));
    d->remove_btn_->on_click([d] {
        if (const auto *p = d->selected_plugin())
            d->start_remove(*p);
    });
    d->refresh_btn_->on_click([d] {
        const std::string keep = d->selected_plugin() ? d->selected_plugin()->id : std::string();
        d->reload_all(keep);
    });
    d->close_btn_->on_click([d] { d->close(); });
    d->fo::Layer::open(win);
    d->relayout();
    d->take_focus();
    d->fade_in();
    d->reload_all(select_id);
    return d;
}

void PluginsDialog::closing() {
    Fl::remove_timeout(spin, this);
    spinning_ = false;
    *alive_ = false;
    if (g_open == this)
        g_open = nullptr;
}

const plugins::PluginInfo *PluginsDialog::selected_plugin() const {
    if (sel_ < 0 || sel_ >= int(plugins_.size()))
        return nullptr;
    return &plugins_[size_t(sel_)];
}

const plugins::PluginStatus *PluginsDialog::selected_status() const {
    if (sel_ < 0 || sel_ >= int(statuses_.size()))
        return nullptr;
    return &statuses_[size_t(sel_)];
}

void PluginsDialog::spin(void *data) {
    auto *d = static_cast<PluginsDialog *>(data);
    if (d->busy_.empty() || !fo::anim::enabled()) {
        d->spinning_ = false;
        return;
    }
    d->redraw();
    Fl::repeat_timeout(1.0 / 30, spin, data);
}

void PluginsDialog::set_busy(const std::string &text) {
    busy_ = text;
    const bool en = busy_.empty();
    for (auto *b : action_btns_)
        en ? b->activate() : b->deactivate();
    if (remove_btn_)
        en ? remove_btn_->activate() : remove_btn_->deactivate();
    if (refresh_btn_)
        en ? refresh_btn_->activate() : refresh_btn_->deactivate();
    if (!en && !spinning_ && fo::anim::enabled()) {
        spinning_ = true;
        Fl::add_timeout(1.0 / 30, spin, this);
    } else if (en && spinning_) {
        Fl::remove_timeout(spin, this);
        spinning_ = false;
    }
    redraw();
}

void PluginsDialog::reload_all(const std::string &select_id) {
    error_.clear();
    set_busy(fo::tr("Checking plugins\xE2\x80\xA6"));
    auto alive = alive_;
    auto out_plugins = std::make_shared<std::vector<plugins::PluginInfo>>();
    auto out_statuses = std::make_shared<std::vector<plugins::PluginStatus>>();
    fo::tasks::run(
        [out_plugins, out_statuses] {
            *out_plugins = plugins::list_plugins();
            out_statuses->resize(out_plugins->size());
            for (std::size_t i = 0; i < out_plugins->size(); ++i) {
                if ((*out_plugins)[i].installed)
                    (*out_statuses)[i] = plugins::query_status((*out_plugins)[i], 8000);
            }
        },
        [this, alive, out_plugins, out_statuses, select_id] {
            if (!*alive)
                return;
            std::string keep = !select_id.empty() ? select_id
                                                  : (selected_plugin() ? selected_plugin()->id : std::string());
            plugins_ = std::move(*out_plugins);
            statuses_ = std::move(*out_statuses);
            sel_ = 0;
            for (std::size_t i = 0; i < plugins_.size(); ++i)
                if (!keep.empty() && plugins_[i].id == keep)
                    sel_ = int(i);
            set_busy("");
            rebuild_buttons();
            relayout();
            redraw();
            App::get().refresh_plugin_mounts();
        });
}

void PluginsDialog::rebuild_buttons() {
    for (auto *b : action_btns_) {
        remove(b);
        delete b;
    }
    action_btns_.clear();

    const auto *p = selected_plugin();
    const auto *st = selected_status();
    const bool enabled = busy_.empty();

    begin();
    if (p && !p->installed) {
        auto *b = new fo::Button(0, 0, 100, kButtonH);
        b->copy_label(fo::tr("Install"));
        b->primary(true);
        const plugins::PluginInfo copy = *p;
        b->on_click([this, copy] { start_install(copy); });
        if (!enabled)
            b->deactivate();
        action_btns_.push_back(b);
    } else if (p && st) {
        int count = 0;
        for (const auto &act : st->actions) {
            if (count >= 3)
                break;
            auto *b = new fo::Button(0, 0, 100, kButtonH);
            b->copy_label(act.label.c_str());
            if (act.primary)
                b->primary(true);
            const plugins::PluginInfo pcopy = *p;
            const plugins::PluginAction acopy = act;
            b->on_click([this, pcopy, acopy] { trigger_action(pcopy, acopy); });
            if (!enabled)
                b->deactivate();
            action_btns_.push_back(b);
            ++count;
        }
    }
    end();

    if (remove_btn_) {
        if (p && p->installed)
            remove_btn_->show();
        else
            remove_btn_->hide();
        enabled ? remove_btn_->activate() : remove_btn_->deactivate();
    }
}

void PluginsDialog::start_install(const plugins::PluginInfo &p) {
    error_.clear();
    set_busy(fo::i18n::arg(fo::tr("Installing %1\xE2\x80\xA6"), p.name));
    auto alive = alive_;
    auto ok = std::make_shared<bool>(false);
    auto err = std::make_shared<std::string>();
    const std::string id = p.id, name = p.name;
    fo::tasks::run(
        [id, ok, err] { *ok = plugins::install_plugin(id, "", *err); },
        [this, alive, ok, err, id, name] {
            if (!*alive)
                return;
            if (*ok) {
                fo::Toast::show(host(), fo::i18n::arg(fo::tr("Installed %1"), name), 3);
                reload_all(id);
            } else {
                set_busy("");
                error_ = *err;
                redraw();
            }
        });
}

void PluginsDialog::start_remove(const plugins::PluginInfo &p) {
    fo::Dialog::confirm(
        host(), fo::i18n::arg(fo::tr("Remove %1?"), p.name),
        fo::tr("Active mounts from this plugin will be disconnected."), fo::tr("Remove"),
        [this, p](bool yes) {
            if (!yes)
                return;
            error_.clear();
            set_busy(fo::i18n::arg(fo::tr("Removing %1\xE2\x80\xA6"), p.name));
            auto alive = alive_;
            auto ok = std::make_shared<bool>(false);
            auto err = std::make_shared<std::string>();
            fo::tasks::run(
                [id = p.id, ok, err] { *ok = plugins::remove_plugin(id, *err); },
                [this, alive, ok, err, p] {
                    if (!*alive)
                        return;
                    if (*ok) {
                        fo::Toast::show(host(), fo::i18n::arg(fo::tr("Removed %1"), p.name), 3);
                        reload_all(p.id);
                    } else {
                        set_busy("");
                        error_ = *err;
                        redraw();
                    }
                });
        },
        true);
}

void PluginsDialog::trigger_action(const plugins::PluginInfo &p, const plugins::PluginAction &act) {
    if (!busy_.empty())
        return;
    if (act.fields.empty()) {
        if (act.danger) {
            fo::Dialog::confirm(
                host(), act.title, act.message, act.submit,
                [this, p, act](bool yes) {
                    if (yes)
                        exec_action(p, act, act.payload_json);
                },
                true);
        } else {
            exec_action(p, act, act.payload_json);
        }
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
    fo::Dialog::ask(host(), spec, [this, p, act, bool_name](const fo::DialogAnswer &ans) {
        if (ans.button != 1)
            return;
        std::vector<std::pair<std::string, std::string>> strs;
        std::vector<std::pair<std::string, bool>> bools;
        std::size_t idx = 0;
        for (const auto &f : act.fields) {
            if (f.is_bool && f.name == bool_name) {
                bools.emplace_back(f.name, ans.checked);
            } else if (idx < ans.values.size()) {
                strs.emplace_back(f.name, ans.values[idx++]);
            }
        }
        const std::string payload = plugins::build_action_payload(act.payload_json, strs, bools);
        exec_action(p, act, payload);
    });
}

void PluginsDialog::exec_action(const plugins::PluginInfo &p, const plugins::PluginAction &act,
                                const std::string &payload_json) {
    error_.clear();
    set_busy(act.label + "\xE2\x80\xA6");
    auto alive = alive_;
    auto res = std::make_shared<plugins::ActionResult>();
    fo::tasks::run(
        [p, act, payload_json, res] { *res = plugins::run_action(p, act.id, payload_json, act.timeout_ms); },
        [this, alive, p, res] {
            if (!*alive)
                return;
            App::get().refresh_plugin_mounts();
            if (!res->ok) {
                set_busy("");
                error_ = res->error.empty() ? fo::tr("Plugin action failed") : res->error;
                redraw();
                return;
            }
            if (!res->message.empty())
                fo::Toast::show(host(), res->message, 3);
            if (!res->open_path.empty() && open_path_) {
                const std::string dest = res->open_path;
                auto cb = open_path_;
                close();
                cb(dest);
                return;
            }
            reload_all(p.id);
        });
}

void PluginsDialog::relayout() {
    if (!host())
        return;
    resize(0, 0, host()->w(), host()->h());
    cw_ = std::min(w() - 48, 660);
    const int n_plugins = std::max(1, int(plugins_.size()));
    list_h_ = std::min(n_plugins * kPluginRowH, 190);
    detail_h_ = 160;
    ch_ = std::min(h() - 56, kPad + kTitleH + 4 + kSubH + kGap + list_h_ + kGap + detail_h_ + kGap + kButtonH + kPad);
    cx_ = (w() - cw_) / 2;
    cy_ = (h() - ch_) / 2;

    list_y_ = cy_ + kPad + kTitleH + 4 + kSubH + kGap;
    detail_y_ = list_y_ + list_h_ + kGap;
    const int btn_y = cy_ + ch_ - kPad - kButtonH;
    detail_h_ = std::max(60, btn_y - kGap - detail_y_);

    int rx = cx_ + cw_ - kPad;
    if (close_btn_) {
        const int bw = close_btn_->preferred_width();
        rx -= bw;
        close_btn_->resize(rx, btn_y, bw, kButtonH);
        rx -= 8;
    }
    if (refresh_btn_) {
        const int bw = refresh_btn_->preferred_width();
        rx -= bw;
        refresh_btn_->resize(rx, btn_y, bw, kButtonH);
        rx -= 8;
    }
    if (remove_btn_ && remove_btn_->visible()) {
        const int bw = remove_btn_->preferred_width();
        rx -= bw;
        remove_btn_->resize(rx, btn_y, bw, kButtonH);
    }

    int lx = cx_ + kPad;
    for (auto *b : action_btns_) {
        const int bw = b->preferred_width();
        b->resize(lx, btn_y, bw, kButtonH);
        lx += bw + 8;
    }
}

int PluginsDialog::handle(int event) {
    if (event == FL_KEYDOWN) {
        const int k = Fl::event_key();
        if (k == FL_Escape) {
            close();
            return 1;
        }
        if ((k == FL_Down || k == FL_Up) && !plugins_.empty()) {
            sel_ = std::max(0, std::min(int(plugins_.size()) - 1, sel_ + (k == FL_Down ? 1 : -1)));
            error_.clear();
            rebuild_buttons();
            relayout();
            redraw();
            return 1;
        }
    }
    if (event == FL_MOVE) {
        const int mx = Fl::event_x(), my = Fl::event_y();
        int hp = -1;
        if (mx >= cx_ + kPad - 8 && mx <= cx_ + cw_ - kPad + 8 && my >= list_y_ && my < list_y_ + list_h_) {
            const int idx = (my - list_y_) / kPluginRowH;
            if (idx >= 0 && idx < int(plugins_.size()))
                hp = idx;
        }
        int hpill = -1;
        for (int i = 0; i < int(pills_.size()); ++i) {
            const auto &pl = pills_[size_t(i)];
            if (mx >= pl.x && mx < pl.x + pl.w && my >= pl.y && my < pl.y + pl.h) {
                hpill = i;
                break;
            }
        }
        if (hp != hover_plugin_ || hpill != hover_pill_) {
            hover_plugin_ = hp;
            hover_pill_ = hpill;
            redraw();
        }
    }
    if (event == FL_PUSH && Fl::event_button() == FL_LEFT_MOUSE) {
        const int mx = Fl::event_x(), my = Fl::event_y();
        if (mx < cx_ || mx >= cx_ + cw_ || my < cy_ || my >= cy_ + ch_) {
            close();
            return 1;
        }
        for (const auto &pl : pills_) {
            if (mx >= pl.x && mx < pl.x + pl.w && my >= pl.y && my < pl.y + pl.h) {
                if (pl.on_click)
                    pl.on_click();
                return 1;
            }
        }
        if (mx >= cx_ + kPad - 8 && mx <= cx_ + cw_ - kPad + 8 && my >= list_y_ && my < list_y_ + list_h_) {
            const int idx = (my - list_y_) / kPluginRowH;
            if (idx >= 0 && idx < int(plugins_.size()) && idx != sel_) {
                sel_ = idx;
                error_.clear();
                rebuild_buttons();
                relayout();
                redraw();
            }
            return 1;
        }
    }
    const int r = fo::Layer::handle(event);
    return r ? r : 1;
}

void PluginsDialog::draw() {
    const fo::Theme &t = fo::theme();
    if (cw_ == 0)
        relayout();
    const double a = presence();
    pills_.clear();

    fo::paint::fill(x(), y(), w(), h(), fo::Rgb(0, 0, 0), 0.55 * a);
    fo::paint::push_opacity();
    const int r = t.radius() > 0 ? 10 : 0;
    fo::paint::round_fill(cx_, cy_, cw_, ch_, r, t.accent());
    fo::paint::round_fill(cx_ + 1, cy_ + 1, cw_ - 2, ch_ - 2, r, t.background());

    const int inner = cw_ - 2 * kPad;
    fo::text::draw(fo::tr("Plugins"), cx_ + kPad, cy_ + kPad, inner, kTitleH, t.bright_foreground(), fo::text::BOLD, 18);
    const std::string sub = !busy_.empty()
                                ? busy_
                                : fo::tr("Optional extensions downloaded from GitHub Releases");
    if (!busy_.empty()) {
        fo::paint::spinner(cx_ + kPad + 7, cy_ + kPad + kTitleH + 4 + kSubH / 2, 6, t.accent(), t.background());
        fo::text::draw(sub, cx_ + kPad + 20, cy_ + kPad + kTitleH + 4, inner - 20, kSubH, t.accent(),
                       fo::text::REGULAR, 12);
    } else {
        fo::text::draw(sub, cx_ + kPad, cy_ + kPad + kTitleH + 4, inner, kSubH, t.dim(), fo::text::REGULAR, 12);
    }

    // Plugin list
    fl_push_clip(cx_ + kPad - 10, list_y_, inner + 20, list_h_);
    int y = list_y_;
    for (int i = 0; i < int(plugins_.size()); ++i) {
        const auto &p = plugins_[size_t(i)];
        const bool selected = (i == sel_);
        const bool hovered = (i == hover_plugin_);
        if (selected || hovered) {
            fo::paint::round_fill(cx_ + kPad - 8, y + 2, inner + 16, kPluginRowH - 4, t.radius() > 0 ? 6 : 0,
                                  selected ? t.selection() : t.card());
        }
        fo::icon::draw(p.icon.empty() ? "server" : p.icon.c_str(), cx_ + kPad + 2, y + (kPluginRowH - 18) / 2, 18,
                       selected ? t.accent() : t.dim());
        const int lx = cx_ + kPad + 30;
        const int badge_w = 108;
        const int lw = inner - 30 - badge_w;
        fo::text::draw(p.name, lx, y + 7, lw, 19, t.bright_foreground(), fo::text::BOLD, 13);
        std::string line2 = p.description;
        if (p.installed && i < int(statuses_.size()) && !statuses_[size_t(i)].summary.empty())
            line2 = statuses_[size_t(i)].summary;
        fo::text::draw(line2, lx, y + 27, lw, 17, t.dim(), fo::text::REGULAR, 11, FL_ALIGN_LEFT,
                       fo::text::Elide::End);
        const std::string badge = p.installed
                                      ? (p.version.empty() ? fo::tr("Installed") : "v" + p.version)
                                      : fo::tr("Not installed");
        fo::text::draw(badge, cx_ + cw_ - kPad - badge_w, y, badge_w, kPluginRowH,
                       p.installed ? t.accent() : t.muted(), fo::text::REGULAR, 11, FL_ALIGN_RIGHT);
        y += kPluginRowH;
    }
    fl_pop_clip();

    // Detail area for the selected plugin
    fo::paint::hline(cx_ + kPad, detail_y_ - kGap / 2, inner, t.muted());
    fl_push_clip(cx_ + kPad - 8, detail_y_, inner + 16, detail_h_);
    int dy = detail_y_;
    const auto *p = selected_plugin();
    const auto *st = selected_status();
    if (!error_.empty()) {
        fo::text::draw(error_, cx_ + kPad, dy, inner, 20, t.red(), fo::text::REGULAR, 12, FL_ALIGN_LEFT,
                       fo::text::Elide::End);
        dy += 22;
    }
    if (p && !p->installed) {
        fo::text::draw(fo::tr("Not installed yet. Click Install to download it from GitHub Releases."), cx_ + kPad, dy,
                       inner, 22, t.dim(), fo::text::REGULAR, 12);
    } else if (p && st) {
        if (!st->dependency_missing.empty()) {
            fo::text::draw(st->dependency_missing, cx_ + kPad, dy, inner, 22, t.red(), fo::text::REGULAR, 12,
                           FL_ALIGN_LEFT, fo::text::Elide::End);
            dy += 24;
        }
        for (const auto &m : st->mounts) {
            if (dy + kItemRowH > detail_y_ + detail_h_)
                break;
            fo::icon::draw(m.icon.empty() ? "server" : m.icon.c_str(), cx_ + kPad, dy + 11, 16, t.accent());
            int right_x = cx_ + cw_ - kPad;
            if (!m.disconnect_action.empty()) {
                const std::string lbl = fo::tr("Disconnect");
                const int pw = std::max(72, int(fo::text::width(lbl, fo::text::REGULAR, 11)) + 18);
                right_x -= pw;
                HitPill hp{right_x, dy + 7, pw, 26, lbl, false, [this, pcopy = *p, m] {
                               plugins::PluginAction a;
                               a.id = m.disconnect_action;
                               a.label = fo::tr("Disconnect");
                               a.payload_json = m.disconnect_payload;
                               exec_action(pcopy, a, m.disconnect_payload);
                           }};
                pills_.push_back(std::move(hp));
                right_x -= 6;
            }
            {
                const std::string lbl = fo::tr("Open");
                const int pw = std::max(54, int(fo::text::width(lbl, fo::text::REGULAR, 11)) + 18);
                right_x -= pw;
                HitPill hp{right_x, dy + 7, pw, 26, lbl, false, [this, path = m.path] {
                               if (open_path_) {
                                   auto cb = open_path_;
                                   close();
                                   cb(path);
                               }
                           }};
                pills_.push_back(std::move(hp));
                right_x -= 8;
            }
            const int tw = std::max(40, right_x - (cx_ + kPad + 24));
            fo::text::draw(m.label, cx_ + kPad + 24, dy + 3, tw, 17, t.bright_foreground(), fo::text::REGULAR, 12,
                           FL_ALIGN_LEFT, fo::text::Elide::End);
            fo::text::draw(tilde(m.path), cx_ + kPad + 24, dy + 20, tw, 16, t.dim(), fo::text::REGULAR, 11,
                           FL_ALIGN_LEFT, fo::text::Elide::Middle);
            dy += kItemRowH;
        }
        for (const auto &it : st->items) {
            if (dy + kItemRowH > detail_y_ + detail_h_)
                break;
            fo::icon::draw(it.icon.empty() ? "refresh" : it.icon.c_str(), cx_ + kPad, dy + 11, 15, t.dim());
            int right_x = cx_ + cw_ - kPad;
            for (int k = int(it.actions.size()) - 1; k >= 0; --k) {
                const auto &a = it.actions[size_t(k)];
                const int pw = std::max(58, int(fo::text::width(a.label, fo::text::REGULAR, 11)) + 18);
                right_x -= pw;
                HitPill hp{right_x, dy + 7, pw, 26, a.label, a.danger,
                           [this, pcopy = *p, acopy = a] { trigger_action(pcopy, acopy); }};
                pills_.push_back(std::move(hp));
                right_x -= 6;
            }
            const int tw = std::max(40, right_x - (cx_ + kPad + 24));
            fo::text::draw(it.title, cx_ + kPad + 24, dy + 3, tw, 17, t.bright_foreground(), fo::text::REGULAR, 12,
                           FL_ALIGN_LEFT, fo::text::Elide::End);
            fo::text::draw(it.detail, cx_ + kPad + 24, dy + 20, tw, 16, t.dim(), fo::text::REGULAR, 11,
                           FL_ALIGN_LEFT, fo::text::Elide::End);
            dy += kItemRowH;
        }
        if (st->mounts.empty() && st->items.empty() && st->dependency_missing.empty() && error_.empty()) {
            fo::text::draw(st->summary.empty() ? fo::tr("Ready. Use the actions below to connect or configure.")
                                               : st->summary,
                           cx_ + kPad, dy, inner, 22, t.dim(), fo::text::REGULAR, 12, FL_ALIGN_LEFT,
                           fo::text::Elide::End);
        }
    }

    // Draw inline action pills
    for (int i = 0; i < int(pills_.size()); ++i) {
        const auto &pl = pills_[size_t(i)];
        const bool hov = (i == hover_pill_);
        fo::paint::round_fill(pl.x, pl.y, pl.w, pl.h, t.radius() > 0 ? 5 : 0, hov ? t.selection() : t.card());
        fo::paint::round_frame(pl.x, pl.y, pl.w, pl.h, t.radius() > 0 ? 5 : 0, 1, pl.danger ? t.red() : t.muted());
        fo::text::draw(pl.label, pl.x, pl.y, pl.w, pl.h, pl.danger ? t.red() : t.bright_foreground(),
                       fo::text::REGULAR, 11, FL_ALIGN_CENTER);
    }
    fl_pop_clip();

    draw_children();
    fo::paint::pop_opacity(a, card_scale(a), cx_ + cw_ / 2.0, cy_ + ch_ / 2.0);
}

} // namespace flo::ui
