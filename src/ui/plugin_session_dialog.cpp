#include "ui/plugin_session_dialog.h"

#include "core/fsutil.h"
#include "ui/app.h"
#include "ui/util.h"

#include "fltk-omarchy/dialog.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/paint.h"
#include "fltk-omarchy/text.h"
#include "fltk-omarchy/theme.h"
#include "fltk-omarchy/widgets.h"

#include <FL/Fl.H>
#include <FL/fl_draw.H>

#include <algorithm>
#include <cstdio>
#include <unistd.h>

namespace flo::ui {

namespace {

const int kPad = 24, kButtonH = 34, kGap = 12, kHintLine = 17;
PluginSessionDialog *g_session_open = nullptr;

std::string fmt_bytes(uint64_t b) {
    char buf[48];
    if (b >= (1ULL << 30))
        std::snprintf(buf, sizeof buf, "%.1f GB", double(b) / double(1ULL << 30));
    else if (b >= (1ULL << 20))
        std::snprintf(buf, sizeof buf, "%.1f MB", double(b) / double(1ULL << 20));
    else if (b >= (1ULL << 10))
        std::snprintf(buf, sizeof buf, "%.0f KB", double(b) / double(1ULL << 10));
    else
        std::snprintf(buf, sizeof buf, "%llu B", static_cast<unsigned long long>(b));
    return buf;
}

bool is_writable_local_dir(const std::string &path, std::string &reason) {
    reason.clear();
    if (path.empty() || path[0] != '/') {
        reason = "Receiving disabled in virtual folders";
        return false;
    }
    if (!is_dir_nofollow(path)) {
        reason = "Destination is not a local folder";
        return false;
    }
    if (::access(path.c_str(), W_OK | X_OK) != 0) {
        reason = "Destination folder is read-only";
        return false;
    }
    return true;
}

} // namespace

PluginSessionDialog *PluginSessionDialog::open(fo::Window *win, const plugins::PluginInfo &plugin,
                                               const plugins::PluginSessionDecl &decl,
                                               const std::vector<std::string> &paths, const std::string &dest_folder,
                                               std::function<void(const std::string &)> on_saved) {
    if (!win)
        return nullptr;
    if (g_session_open)
        g_session_open->close();

    auto *d = new PluginSessionDialog();
    g_session_open = d;
    d->plugin_ = plugin;
    d->decl_ = decl;
    d->on_saved_ = std::move(on_saved);
    d->send_paths_ = paths;

    if (is_writable_local_dir(dest_folder, d->dest_reason_)) {
        d->dest_folder_ = dest_folder;
    } else {
        d->dest_folder_.clear();
    }

    d->begin();
    d->copy_url_btn_ = new fo::Button(0, 0, 84, 28);
    d->copy_text_btn_ = new fo::Button(0, 0, 84, 28);
    d->copy_command_btn_ = new fo::Button(0, 0, 84, 28);
    d->retry_btn_ = new fo::Button(0, 0, 96, kButtonH);
    d->stop_btn_ = new fo::Button(0, 0, 96, kButtonH);
    d->end();

    d->copy_url_btn_->copy_label(fo::tr("Copy URL"));
    d->copy_text_btn_->copy_label(fo::tr("Copy text"));
    d->stop_btn_->copy_label(fo::tr("Stop"));
    d->stop_btn_->primary(true);
    d->copy_url_btn_->hide();
    d->copy_text_btn_->hide();
    d->copy_command_btn_->copy_label(fo::tr("Copy"));
    d->copy_command_btn_->hide();
    d->retry_btn_->copy_label(fo::tr("Try again"));
    d->retry_btn_->hide();

    d->copy_url_btn_->on_click([d] {
        if (!d->url_.empty()) {
            App::get().copy_text(d->url_);
            if (auto *w = dynamic_cast<fo::Window *>(d->window()))
                fo::Toast::show(w, fo::tr("URL copied."), 2);
        }
    });
    d->copy_text_btn_->on_click([d] {
        if (!d->received_text_.empty()) {
            App::get().copy_text(d->received_text_);
            if (auto *w = dynamic_cast<fo::Window *>(d->window()))
                fo::Toast::show(w, fo::tr("Text copied."), 2);
        }
    });
    d->copy_command_btn_->on_click([d] {
        if (!d->notice_command_.empty()) {
            App::get().copy_text(d->notice_command_);
            if (auto *w = dynamic_cast<fo::Window *>(d->window()))
                fo::Toast::show(w, fo::tr("Command copied."), 2);
        }
    });
    d->retry_btn_->on_click([d] { d->start_session(); });
    d->stop_btn_->on_click([d] { d->request_close(); });

    d->fo::Layer::open(win);
    d->relayout();
    d->take_focus();
    d->fade_in();

    d->start_session();
    return d;
}

void PluginSessionDialog::start_session() {
    Fl::remove_timeout(on_connect_nudge, this);
    if (watched_fd_ >= 0) {
        Fl::remove_fd(watched_fd_);
        watched_fd_ = -1;
    }
    ready_ = ended_ = show_nudge_ = false;
    notice_level_.clear();
    notice_text_.clear();
    notice_command_.clear();
    connected_peer_.clear();
    url_.clear();
    qr_.clear();

    // Start plugin session on main thread so PR_SET_PDEATHSIG tracks Flo.
    plugins::SessionStartOptions opts;
    opts.paths = send_paths_;
    opts.dest = dest_folder_;
    opts.dest_reason = dest_reason_;
    const fo::Theme &t = fo::theme();
    opts.theme.bg = fo::to_hex(t.background());
    opts.theme.fg = fo::to_hex(t.foreground());
    opts.theme.muted = fo::to_hex(t.dim());
    opts.theme.accent = fo::to_hex(t.accent());
    opts.theme.card = fo::to_hex(t.card());
    opts.theme.error = fo::to_hex(t.red());

    std::string err;
    if (!session_.start(plugin_.entry_path, decl_.id, opts, err)) {
        notice_level_ = "error";
        notice_text_ = err.empty() ? "Could not start transfer session." : err;
        ended_ = true;
    } else {
        watched_fd_ = session_.fd();
        if (watched_fd_ >= 0)
            Fl::add_fd(watched_fd_, FL_READ, on_fd, this);
        Fl::add_timeout(10.0, on_connect_nudge, this);
    }
    update_buttons();
    relayout();
    redraw();
}

// A window closed with its dialog open deletes it without closing().
PluginSessionDialog::~PluginSessionDialog() { end_session(); }

void PluginSessionDialog::closing() { end_session(); }

void PluginSessionDialog::close_for(const std::string &plugin_id) {
    if (g_session_open && g_session_open->plugin_.id == plugin_id)
        g_session_open->close();
}

void PluginSessionDialog::end_session() {
    Fl::remove_timeout(on_connect_nudge, this);
    if (watched_fd_ >= 0) {
        Fl::remove_fd(watched_fd_);
        watched_fd_ = -1;
    }
    session_.stop(1500);
    if (g_session_open == this)
        g_session_open = nullptr;
}

bool PluginSessionDialog::has_active_transfer() const {
    for (const auto &tr : transfers_) {
        if (!tr.done && tr.error.empty())
            return true;
    }
    return false;
}

void PluginSessionDialog::request_close() {
    if (!ended_ && has_active_transfer()) {
        if (auto *w = dynamic_cast<fo::Window *>(window())) {
            fo::Dialog::confirm(
                w, fo::tr("Stop transfer?"),
                fo::tr("A file transfer is still in progress. Stopping now will cancel unfinished transfers."),
                fo::tr("Stop"), [this](bool ok) {
                    if (ok)
                        close();
                });
            return;
        }
    }
    close();
}

void PluginSessionDialog::on_connect_nudge(void *data) {
    auto *d = static_cast<PluginSessionDialog *>(data);
    if (!d || d->ended_ || !d->connected_peer_.empty() || d->mode_ != "qr")
        return;
    d->show_nudge_ = true;
    d->relayout();
    d->redraw();
}

void PluginSessionDialog::on_fd(FL_SOCKET, void *data) {
    auto *d = static_cast<PluginSessionDialog *>(data);
    if (d)
        d->handle_events();
}

void PluginSessionDialog::handle_events() {
    std::vector<plugins::SessionEvent> evs;
    bool eof = false;
    session_.drain_events(evs, eof);
    for (const auto &ev : evs)
        apply_event(ev);
    if (eof) {
        if (watched_fd_ >= 0) {
            Fl::remove_fd(watched_fd_);
            watched_fd_ = -1;
        }
        ended_ = true;
        if (notice_text_.empty() && !ready_) {
            notice_level_ = "error";
            notice_text_ = "Transfer helper exited unexpectedly.";
        }
        update_buttons();
    }
    relayout();
    redraw();
}

void PluginSessionDialog::apply_event(const plugins::SessionEvent &ev) {
    switch (ev.type) {
    case plugins::SessionEvent::Type::Ready:
        ready_ = true;
        mode_ = ev.mode;
        url_ = ev.url;
        qr_ = ev.qr;
        interfaces_ = ev.interfaces;
        active_ip_ = ev.active_ip;
        port_ = ev.port > 0 ? ev.port : 8420;
        peer_name_ = ev.peer_name;
        ufw_active_ = ev.ufw_active;
        ufw_hint_ = ev.ufw_hint;
        send_count_ = ev.send_count;
        send_bytes_ = ev.send_bytes;
        can_receive_ = ev.can_receive;
        show_nudge_ = false;
        // A firewall warning was about the previous network.
        notice_level_.clear();
        notice_text_.clear();
        notice_command_.clear();
        Fl::remove_timeout(on_connect_nudge, this);
        if (mode_ == "qr" && connected_peer_.empty())
            Fl::add_timeout(10.0, on_connect_nudge, this);
        update_buttons();
        break;
    case plugins::SessionEvent::Type::Connected:
        connected_peer_ = ev.peer_ip;
        show_nudge_ = false;
        if (!notice_command_.empty()) { // solved: the phone got through
            notice_text_.clear();
            notice_command_.clear();
            update_buttons();
        }
        break;
    case plugins::SessionEvent::Type::Progress: {
        bool found = false;
        for (auto &r : transfers_) {
            if (r.id == ev.transfer_id && !ev.transfer_id.empty()) {
                r.bytes = ev.bytes;
                r.total = ev.total;
                r.done = ev.done;
                r.error = ev.error;
                if (!ev.name.empty())
                    r.name = ev.name;
                found = true;
                break;
            }
        }
        if (!found) {
            TransferRow r;
            r.id = ev.transfer_id;
            r.name = ev.name;
            r.direction = ev.direction;
            r.bytes = ev.bytes;
            r.total = ev.total;
            r.done = ev.done;
            r.error = ev.error;
            transfers_.insert(transfers_.begin(), std::move(r));
            if (transfers_.size() > 6)
                transfers_.resize(6);
        }
        break;
    }
    case plugins::SessionEvent::Type::Saved:
        if (on_saved_ && !ev.saved_path.empty())
            on_saved_(ev.saved_path);
        break;
    case plugins::SessionEvent::Type::Text:
        received_text_ = ev.text;
        update_buttons();
        break;
    case plugins::SessionEvent::Type::Notice:
        notice_level_ = ev.level;
        notice_text_ = ev.text;
        notice_command_ = ev.command;
        update_buttons();
        break;
    case plugins::SessionEvent::Type::Closed:
        ended_ = true;
        url_.clear(); // nothing answers there any more
        qr_.clear();
        if (!ev.reason.empty() && notice_text_.empty()) {
            notice_level_ = "info";
            notice_text_ = ev.reason;
        }
        update_buttons();
        break;
    case plugins::SessionEvent::Type::Unknown:
        break;
    }
}

void PluginSessionDialog::update_buttons() {
    if (copy_url_btn_) {
        if (!url_.empty() && shows_qr())
            copy_url_btn_->show();
        else
            copy_url_btn_->hide();
    }
    if (copy_text_btn_) {
        if (!received_text_.empty())
            copy_text_btn_->show();
        else
            copy_text_btn_->hide();
    }
    if (copy_command_btn_) {
        if (!notice_command_.empty())
            copy_command_btn_->show();
        else
            copy_command_btn_->hide();
    }
    if (retry_btn_) {
        if (ended_)
            retry_btn_->show();
        else
            retry_btn_->hide();
    }
    if (stop_btn_)
        stop_btn_->copy_label(ended_ ? fo::tr("Close") : fo::tr("Stop"));
}

std::string PluginSessionDialog::hint_text() const {
    if (!notice_text_.empty())
        return notice_text_;
    if (!show_nudge_)
        return {};
    return !ufw_hint_.empty() ? ufw_hint_
                              : "Not loading? Check same Wi-Fi or firewall port " + std::to_string(port_);
}

void PluginSessionDialog::relayout() {
    cw_ = std::min(680, std::max(480, w() - 48));
    ch_ = std::min(560, std::max(380, h() - 48));
    cx_ = (w() - cw_) / 2;
    cy_ = (h() - ch_) / 2;

    const int qr_box = 200;
    const int info_x = cx_ + kPad + (shows_qr() ? qr_box + 20 : 0);
    const int right = cx_ + cw_ - kPad;

    if (copy_url_btn_)
        copy_url_btn_->resize(right - 84, cy_ + kPad + 54, 84, 28);
    if (copy_text_btn_)
        copy_text_btn_->resize(right - 84, cy_ + ch_ - kPad - kButtonH - 54, 84, 28);
    if (stop_btn_)
        stop_btn_->resize(right - 96, cy_ + ch_ - kPad - kButtonH, 96, kButtonH);

    if (retry_btn_)
        retry_btn_->resize(right - 96 - 8 - 96, cy_ + ch_ - kPad - kButtonH, 96, kButtonH);

    pills_.clear();
    if (interfaces_.size() > 1 && mode_ == "qr" && !ended_) {
        int px = info_x;
        const int py = cy_ + kPad + 92;
        for (const auto &iface : interfaces_) {
            const int pw = std::max(68, int(iface.name.size()) * 8 + 22);
            if (px + pw > right)
                break;
            HitPill hp;
            hp.x = px;
            hp.y = py;
            hp.w = pw;
            hp.h = 26;
            hp.label = iface.name;
            hp.active = (iface.ip == active_ip_);
            std::string ip = iface.ip;
            hp.on_click = [this, ip] {
                if (ip != active_ip_)
                    session_.send_bind(ip);
            };
            pills_.push_back(std::move(hp));
            px += pw + 8;
        }
    }

    // The notice, its command and the button that copies it. draw() puts
    // the lines above it at the same heights.
    hint_y_ = cy_ + kPad + 48;
    if (!failed_to_start()) {
        hint_y_ += 38 + (pills_.empty() ? 0 : 38) + (send_count_ > 0 ? 22 : 0);
        hint_y_ += (can_receive_ && !dest_folder_.empty()) || !dest_reason_.empty() ? 22 : 0;
    }
    hint_lines_.clear();
    if (const std::string hint = hint_text(); !hint.empty())
        hint_lines_ = fo::text::wrap(hint, right - info_x,
                                     fo::text::fltk_measure(fo::text::REGULAR, fo::text::size::SMALL), 4);
    if (copy_command_btn_)
        copy_command_btn_->resize(right - 84, hint_y_ + int(hint_lines_.size()) * kHintLine + 9, 84, 28);
}

void PluginSessionDialog::draw() {
    const fo::Theme &t = fo::theme();
    fo::paint::fill(0, 0, w(), h(), t.background(), 0.55);
    fo::paint::round_fill(cx_, cy_, cw_, ch_, t.radius(), t.background());
    fo::paint::round_frame(cx_, cy_, cw_, ch_, t.radius(), 1, t.accent(), 0.35);

    const int left = cx_ + kPad;
    const int right = cx_ + cw_ - kPad;
    int y = cy_ + kPad;

    // Header
    const std::string title = plugin_.name.empty() ? "Phone transfer" : plugin_.name;
    fo::text::draw(title, left, y, right - left, 22, t.foreground(), fo::text::BOLD, fo::text::size::HEADING);

    std::string sub;
    if (!ready_ && !ended_)
        sub = "Starting transfer session\xE2\x80\xA6";
    else if (failed_to_start())
        sub = "The transfer did not start";
    else if (mode_ == "omarchy-link")
        sub = peer_name_.empty() ? "Connected via Omarchy Link (port " + std::to_string(port_) + ")"
                                 : "Sending via Omarchy Link to " + peer_name_;
    else if (!connected_peer_.empty())
        sub = "Phone connected (" + connected_peer_ + ")";
    else
        sub = "Scan with your phone's camera \xE2\x80\x94 no app required";
    fo::text::draw(sub, left, y + 22, right - left, 18, t.dim(), fo::text::REGULAR, fo::text::size::SMALL);
    y += 48;

    const int qr_box = 200;
    const int body_top = y;
    if (shows_qr()) {
        // Pure white card + 4-module quiet zone + pure black modules (always dark-on-white).
        fo::paint::round_fill(left, y, qr_box, qr_box, 8, fo::Rgb(255, 255, 255));
        if (!qr_.empty()) {
            const int n = int(qr_.size());
            const int quiet = 4;
            const int cells = n + 2 * quiet;
            const int cell = std::max(1, qr_box / cells);
            const int draw_sz = cell * cells;
            const int ox = left + (qr_box - draw_sz) / 2;
            const int oy = y + (qr_box - draw_sz) / 2;
            fl_color(fl_rgb_color(0, 0, 0));
            for (int r = 0; r < n; ++r) {
                const std::string &row = qr_[size_t(r)];
                for (int c = 0; c < int(row.size()); ++c) {
                    if (row[size_t(c)] == '1')
                        fl_rectf(ox + (c + quiet) * cell, oy + (r + quiet) * cell, cell, cell);
                }
            }
        } else {
            fo::text::draw(ended_ ? "Stopped" : "Loading QR\xE2\x80\xA6", left, y, qr_box, qr_box, fo::Rgb(90, 90, 90),
                           fo::text::REGULAR, fo::text::size::SMALL, FL_ALIGN_CENTER);
        }
    }

    // Right column metadata
    const int info_x = left + (shows_qr() ? qr_box + 20 : 0);
    const int info_w = right - info_x;
    int iy = body_top;

    if (!url_.empty() && shows_qr()) {
        fo::text::draw(url_, info_x, iy + 6, std::max(60, info_w - 94), 24, t.accent(), fo::text::REGULAR,
                       fo::text::size::SMALL, FL_ALIGN_LEFT, fo::text::Elide::Middle);
    }
    iy += 38;

    // Network switcher pills
    if (!pills_.empty()) {
        for (int i = 0; i < int(pills_.size()); ++i) {
            const auto &p = pills_[size_t(i)];
            const bool hi = p.active || i == hover_pill_;
            fo::paint::round_fill(p.x, p.y, p.w, p.h, 6, p.active ? t.accent() : t.card(),
                                  p.active ? 0.25 : (hi ? 1.0 : 0.6));
            if (p.active)
                fo::paint::round_frame(p.x, p.y, p.w, p.h, 6, 1, t.accent(), 0.8);
            fo::text::draw(p.label, p.x, p.y, p.w, p.h, p.active ? t.accent() : t.foreground(), fo::text::REGULAR,
                           fo::text::size::SMALL, FL_ALIGN_CENTER);
        }
        iy += 38;
    }

    if (send_count_ > 0) {
        char sb[128];
        std::snprintf(sb, sizeof sb, "Sending: %d %s (%s)", send_count_, send_count_ == 1 ? "item" : "items",
                      fmt_bytes(send_bytes_).c_str());
        fo::text::draw(sb, info_x, iy, info_w, 20, t.foreground(), fo::text::REGULAR, fo::text::size::LABEL);
        iy += 22;
    }
    if (can_receive_ && !dest_folder_.empty()) {
        fo::text::draw("Receiving into: " + dest_folder_, info_x, iy, info_w, 20, t.foreground(), fo::text::REGULAR,
                       fo::text::size::LABEL, FL_ALIGN_LEFT, fo::text::Elide::Middle);
        iy += 22;
    } else if (!dest_reason_.empty()) {
        fo::text::draw(dest_reason_, info_x, iy, info_w, 20, t.dim(), fo::text::REGULAR, fo::text::size::LABEL);
        iy += 22;
    }

    iy = hint_y_;
    if (!hint_lines_.empty()) {
        const fo::Rgb col = notice_text_.empty() || notice_level_ == "warn" ? t.yellow()
                            : notice_level_ == "error"                      ? t.red()
                                                                            : t.dim();
        for (const auto &line : hint_lines_) {
            fo::text::draw(line, info_x, iy + 2, info_w, kHintLine, col, fo::text::REGULAR, fo::text::size::SMALL);
            iy += kHintLine;
        }
        if (!notice_command_.empty()) {
            fo::paint::round_fill(info_x, iy + 8, info_w - 94, 30, 6, t.card());
            fo::text::draw(notice_command_, info_x + 10, iy + 8, info_w - 114, 30, t.foreground(), fo::text::REGULAR,
                           fo::text::size::SMALL);
            iy += 42;
        }
    }

    // Transfer progress list below QR
    int ty = std::max(body_top + (shows_qr() ? qr_box + 16 : 90), iy + 12);
    const int footer_top = cy_ + ch_ - kPad - kButtonH - (received_text_.empty() ? 14 : 62);
    if (!transfers_.empty()) {
        fo::paint::hline(left, ty - 6, right - left, t.card());
        for (const auto &tr : transfers_) {
            if (ty + 22 > footer_top)
                break;
            const std::string arrow = (tr.direction == "receive") ? "\xE2\x86\x93 " : "\xE2\x86\x91 ";
            fo::text::draw(arrow + tr.name, left, ty, std::max(80, right - left - 155), 20, t.foreground(),
                           fo::text::REGULAR, fo::text::size::SMALL, FL_ALIGN_LEFT, fo::text::Elide::Middle);

            std::string status;
            fo::Rgb scol = t.dim();
            if (!tr.error.empty()) {
                status = tr.error;
                scol = t.red();
            } else if (tr.done) {
                status = "Done (" + fmt_bytes(tr.bytes) + ")";
                scol = t.green();
            } else if (tr.total > 0) {
                const int pct = int((tr.bytes * 100ULL) / tr.total);
                status = std::to_string(pct) + "% \xC2\xB7 " + fmt_bytes(tr.bytes);
                scol = t.accent();
            } else {
                status = fmt_bytes(tr.bytes);
                scol = t.accent();
            }
            fo::text::draw(status, right - 150, ty, 150, 20, scol, fo::text::REGULAR, fo::text::size::SMALL,
                           FL_ALIGN_RIGHT);
            ty += 22;
        }
    }

    // Received text card (phone -> Flo)
    if (!received_text_.empty()) {
        const int ry = cy_ + ch_ - kPad - kButtonH - 58;
        fo::paint::round_fill(left, ry, right - left - 94, 36, 6, t.card());
        std::string flat = received_text_;
        for (char &ch : flat)
            if (ch == '\n' || ch == '\r' || ch == '\t')
                ch = ' ';
        fo::text::draw("From phone: " + flat, left + 10, ry, std::max(80, right - left - 114), 36, t.foreground(),
                       fo::text::REGULAR, fo::text::size::SMALL);
    }

    // Privacy footer
    const std::string priv = "Trusted networks only (plain HTTP) \xE2\x80\x94 stops automatically when closed.";
    fo::text::draw(priv, left, cy_ + ch_ - kPad - kButtonH, std::max(100, right - left - (ended_ ? 214 : 110)), kButtonH, t.dim(),
                   fo::text::REGULAR, 10);

    draw_children();
}

int PluginSessionDialog::handle(int event) {
    if (event == FL_KEYDOWN && Fl::event_key() == FL_Escape) {
        request_close();
        return 1;
    }
    if (event == FL_MOVE) {
        const int mx = Fl::event_x(), my = Fl::event_y();
        int hit = -1;
        for (int i = 0; i < int(pills_.size()); ++i) {
            const auto &p = pills_[size_t(i)];
            if (mx >= p.x && mx < p.x + p.w && my >= p.y && my < p.y + p.h) {
                hit = i;
                break;
            }
        }
        if (hit != hover_pill_) {
            hover_pill_ = hit;
            redraw();
        }
        return 1;
    }
    if (event == FL_PUSH) {
        if (fo::Layer::handle(event))
            return 1;
        const int mx = Fl::event_x(), my = Fl::event_y();
        for (const auto &p : pills_) {
            if (mx >= p.x && mx < p.x + p.w && my >= p.y && my < p.y + p.h) {
                if (p.on_click)
                    p.on_click();
                return 1;
            }
        }
        // Outside click closes cleanly (or asks if active transfer)
        if (mx < cx_ || mx >= cx_ + cw_ || my < cy_ || my >= cy_ + ch_) {
            request_close();
            return 1;
        }
        return 1;
    }
    if (fo::Layer::handle(event))
        return 1;
    return (event == FL_SHORTCUT || event == FL_KEYDOWN || event == FL_KEYUP || event == FL_MOUSEWHEEL ||
            event == FL_RELEASE || event == FL_DRAG)
               ? 1
               : 0;
}

} // namespace flo::ui
