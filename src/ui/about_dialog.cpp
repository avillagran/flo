#include "ui/about_dialog.h"

#include "ui/util.h"

#include "fltk-omarchy/anim.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/icons.h"
#include "fltk-omarchy/paint.h"
#include "fltk-omarchy/shell.h"
#include "fltk-omarchy/text.h"
#include "fltk-omarchy/theme.h"
#include "fltk-omarchy/widgets.h"
#include "fltk-omarchy/window.h"

#include <FL/Fl.H>
#include <FL/fl_draw.H>

#include <algorithm>

namespace flo::ui {

namespace {

constexpr int kPad = 28;
constexpr int kButtonH = 36;
constexpr int kLineH = 20;
constexpr int kInfoRowH = 30;
constexpr const char *kAuthorName = "Andr\xC3\xA9s Villagr\xC3\xA1n";
constexpr const char *kXHandle = "@avillagran";
constexpr const char *kXUrl = "https://x.com/avillagran";
constexpr const char *kRepoLabel = "github.com/avillagran/flo";
constexpr const char *kRepoUrl = "https://github.com/avillagran/flo";

AboutDialog *g_open = nullptr;

} // namespace

AboutDialog *AboutDialog::open(fo::Window *win) {
    if (!win)
        return nullptr;
    if (g_open)
        g_open->close();
    auto *d = new AboutDialog();
    g_open = d;
    d->begin();
    d->close_btn_ = new fo::Button(0, 0, 96, kButtonH);
    d->close_btn_->primary(true);
    d->close_btn_->copy_label(fo::tr("Close"));
    d->close_btn_->on_click([d] { d->close(); });
    d->end();
    d->fo::Layer::open(win);
    d->relayout();
    d->take_focus();
    d->fade_in();
    return d;
}

void AboutDialog::closing() {
    if (window())
        window()->cursor(FL_CURSOR_DEFAULT);
    if (g_open == this)
        g_open = nullptr;
}

void AboutDialog::relayout() {
    cw_ = std::min(520, std::max(360, w() - 48));
    const int inner = cw_ - 2 * kPad;

    acronym_lines_ = fo::text::wrap(
        fo::tr("File manager, Light, lOw memory"), double(inner - 56),
        fo::text::fltk_measure(fo::text::MEDIUM, 12), 2);
    body_lines_ = fo::text::wrap(
        fo::tr("Built to be the fastest, lightest everyday file manager \xE2\x80\x94 native, multi-language, "
               "and made to measure for me. It is not trying to replace anyone else's file manager."),
        double(inner), fo::text::fltk_measure(fo::text::REGULAR, 13), 6);

    const int header_h = std::max(44, 24 + int(acronym_lines_.size()) * 17);
    const int body_h = int(body_lines_.size()) * kLineH;
    const int card_h = 3 * kInfoRowH + 16;

    ch_ = kPad + header_h + 18 + body_h + 18 + card_h + 20 + kButtonH + kPad;
    ch_ = std::min(ch_, std::max(260, h() - 36));
    cx_ = x() + (w() - cw_) / 2;
    cy_ = y() + (h() - ch_) / 2;

    if (close_btn_) {
        const int bw = std::max(92, close_btn_->preferred_width());
        close_btn_->resize(cx_ + cw_ - kPad - bw, cy_ + ch_ - kPad - kButtonH, bw, kButtonH);
    }
}

void AboutDialog::resize(int X, int Y, int W, int H) {
    fo::Layer::resize(X, Y, W, H);
    relayout();
}

int AboutDialog::link_at(int mx, int my) const {
    for (int i = 0; i < int(links_.size()); ++i) {
        const auto &l = links_[size_t(i)];
        if (mx >= l.x && mx < l.x + l.w && my >= l.y && my < l.y + l.h)
            return i;
    }
    return -1;
}

int AboutDialog::handle(int event) {
    if (event == FL_KEYDOWN) {
        const int k = Fl::event_key();
        if (k == FL_Escape || k == FL_Enter || k == FL_KP_Enter) {
            close();
            return 1;
        }
    }
    if (event == FL_MOVE) {
        const int h = link_at(Fl::event_x(), Fl::event_y());
        if (h != hover_link_) {
            hover_link_ = h;
            if (window())
                window()->cursor(hover_link_ >= 0 ? FL_CURSOR_HAND : FL_CURSOR_DEFAULT);
            redraw();
        }
        return 1;
    }
    if (event == FL_LEAVE) {
        if (hover_link_ >= 0) {
            hover_link_ = -1;
            if (window())
                window()->cursor(FL_CURSOR_DEFAULT);
            redraw();
        }
        return 1;
    }
    if (event == FL_PUSH) {
        const int mx = Fl::event_x(), my = Fl::event_y();
        if (Fl::event_button() == FL_LEFT_MOUSE) {
            if (mx < cx_ || mx >= cx_ + cw_ || my < cy_ || my >= cy_ + ch_) {
                close();
                return 1;
            }
            const int hit = link_at(mx, my);
            if (hit >= 0) {
                open_default(links_[size_t(hit)].url);
                return 1;
            }
        }
        const int r = fo::Layer::handle(event);
        return r ? r : 1;
    }
    const int r = fo::Layer::handle(event);
    return r ? r : 1;
}

void AboutDialog::draw() {
    const fo::Theme &t = fo::theme();
    if (cw_ == 0)
        relayout();
    const double a = presence();
    links_.clear();

    fo::paint::fill(x(), y(), w(), h(), fo::Rgb(0, 0, 0), 0.55 * a);
    fo::paint::push_opacity();
    const int r = t.radius() > 0 ? 10 : 0;
    fo::paint::round_fill(cx_, cy_, cw_, ch_, r, t.accent());
    fo::paint::round_fill(cx_ + 1, cy_ + 1, cw_ - 2, ch_ - 2, r, t.background());

    const int inner = cw_ - 2 * kPad;
    int ycur = cy_ + kPad;

    // App badge + title + version pill + acronym
    const int badge = 44;
    fo::paint::round_fill(cx_ + kPad, ycur, badge, badge, t.radius() > 0 ? 8 : 0, t.card());
    fo::icon::draw("folder-open", cx_ + kPad + (badge - 22) / 2, ycur + (badge - 22) / 2, 22, t.accent());

    const int tx = cx_ + kPad + badge + 14;
    const std::string title = "Flo";
    fo::text::draw(title, tx, ycur, 80, 24, t.bright_foreground(), fo::text::BOLD, 20, FL_ALIGN_LEFT,
                   fo::text::Elide::None);
    const int tw = int(fo::text::width(title, fo::text::BOLD, 20));
    const std::string ver = "v" + std::string(FLO_VERSION);
    const int vw = int(fo::text::width(ver, fo::text::MEDIUM, 11)) + 16;
    const int vx = tx + tw + 10;
    fo::paint::round_fill(vx, ycur + 2, vw, 20, t.radius() > 0 ? 5 : 0, t.card());
    fo::text::draw(ver, vx, ycur + 2, vw, 20, t.accent(), fo::text::MEDIUM, 11, FL_ALIGN_CENTER,
                   fo::text::Elide::None);

    int ay = ycur + 26;
    for (const auto &line : acronym_lines_) {
        fo::text::draw(line, tx, ay, cx_ + cw_ - kPad - tx, 17, t.dim(), fo::text::MEDIUM, 12, FL_ALIGN_LEFT,
                       fo::text::Elide::End);
        ay += 17;
    }
    ycur = std::max(ycur + badge, ay) + 18;

    // Description / philosophy
    for (const auto &line : body_lines_) {
        fo::text::draw(line, cx_ + kPad, ycur, inner, kLineH, t.foreground(), fo::text::REGULAR, 13, FL_ALIGN_LEFT,
                       fo::text::Elide::None);
        ycur += kLineH;
    }
    ycur += 18;

    // Author & links card
    const int card_h = 3 * kInfoRowH + 16;
    fo::paint::round_fill(cx_ + kPad, ycur, inner, card_h, t.radius() > 0 ? 7 : 0, t.card());
    const std::string dev_label = fo::tr("Developed by");
    const int row_x = cx_ + kPad + 14;
    const int label_w = std::min(inner / 2, std::max(120, int(fo::text::width(dev_label, fo::text::REGULAR, 12)) + 20));
    const int val_x = row_x + label_w;
    const int val_w = cx_ + cw_ - kPad - 14 - val_x;
    int ry = ycur + 8;

    auto draw_row = [&](const std::string &label, const std::string &value, const char *url) {
        fo::text::draw(label, row_x, ry, label_w - 8, kInfoRowH, t.dim(), fo::text::REGULAR, 12, FL_ALIGN_LEFT,
                       fo::text::Elide::End);
        if (!url) {
            fo::text::draw(value, val_x, ry, val_w, kInfoRowH, t.bright_foreground(), fo::text::MEDIUM, 12,
                           FL_ALIGN_LEFT, fo::text::Elide::End);
        } else {
            const int idx = int(links_.size());
            const int lw = std::min(val_w, int(fo::text::width(value, fo::text::MEDIUM, 12)) + 4);
            const bool hov = (idx == hover_link_);
            fo::Rgb col = hov ? t.bright_foreground() : t.accent();
            fo::text::draw(value, val_x, ry, lw, kInfoRowH, col, fo::text::MEDIUM, 12, FL_ALIGN_LEFT,
                           fo::text::Elide::End);
            if (hov)
                fo::paint::hline(val_x, ry + kInfoRowH - 6, lw - 4, col);
            links_.push_back(LinkRect{val_x, ry, lw, kInfoRowH, value, url});
        }
        ry += kInfoRowH;
    };

    draw_row(dev_label, kAuthorName, nullptr);
    draw_row("X", kXHandle, kXUrl);
    draw_row("GitHub", kRepoLabel, kRepoUrl);

    draw_children();
    fo::paint::pop_opacity(a, card_scale(a), cx_ + cw_ / 2.0, cy_ + ch_ / 2.0);
}

} // namespace flo::ui
