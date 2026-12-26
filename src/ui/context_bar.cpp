#include "ui/context_bar.h"

#include "ui/util.h"

#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/icons.h"
#include "fltk-omarchy/paint.h"
#include "fltk-omarchy/text.h"
#include "fltk-omarchy/theme.h"

#include <FL/Fl.H>
#include <FL/fl_draw.H>

#include <algorithm>

namespace flo::ui {

namespace {
constexpr int kButton = 28, kGap = 6, kPad = 10, kIcon = 14, kTextSize = 12;
} // namespace

ContextBar::ContextBar(int x, int y, int w) : Fl_Widget(x, y, w, kHeight) {}

void ContextBar::tools(std::vector<Tool> t) {
    if (t.size() != tools_.size())
        hover_ = pressed_ = -1;
    tools_ = std::move(t);
}

void ContextBar::place(int X, int Y, int W, int hidden) {
    hidden_ = std::clamp(hidden, 0, kHeight);
    Fl_Widget::resize(X, Y, W, kHeight - hidden_);
}

std::string ContextBar::text(const Tool &t) const {
    return t.shortcut.empty() ? t.label : t.label + " \xC2\xB7 " + t.shortcut;
}

bool ContextBar::with_text() const {
    int total = -kGap;
    for (const Tool &t : tools_)
        total += kGap + 2 * kPad + kIcon + 8 + int(fo::text::width(text(t), fo::text::REGULAR, kTextSize)) + 1;
    return total <= w();
}

void ContextBar::rect(int i, int &X, int &Y, int &W, int &H) const {
    const bool full = with_text();
    X = x();
    for (int k = 0; k <= i; ++k) {
        W = full ? 2 * kPad + kIcon + 8 + int(fo::text::width(text(tools_[size_t(k)]), fo::text::REGULAR, kTextSize)) + 1
                 : kButton + 8;
        if (k < i)
            X += W + kGap;
    }
    if (fo::rtl()) // mirrored, as the listing below is
        X = x() + w() - (X - x()) - W;
    Y = y() - hidden_ + 2;
    H = kButton;
}

int ContextBar::at(int ex, int ey) const {
    if (ex < x() || ex >= x() + w() || ey < y() || ey >= y() + h())
        return -1;
    for (int i = 0; i < int(tools_.size()); ++i) {
        int bx, by, bw, bh;
        rect(i, bx, by, bw, bh);
        if (ex >= bx && ex < bx + bw && ey >= by && ey < by + bh)
            return i;
    }
    return -1;
}

void ContextBar::draw() {
    const fo::Theme &t = fo::theme();
    fl_push_clip(x(), y(), w(), h());
    fo::paint::fill(x(), y(), w(), h(), t.background());
    const bool full = with_text(), rtl = fo::rtl();
    const int r = t.radius() > 0 ? 7 : 0;
    for (int i = 0; i < int(tools_.size()); ++i) {
        int bx, by, bw, bh;
        rect(i, bx, by, bw, bh);
        const bool hot = i == hover_;
        fo::paint::round_fill(bx, by, bw, bh, r, hot ? t.selection() : t.card());
        const int ix = !full ? bx + (bw - kIcon) / 2 : rtl ? bx + bw - kPad - kIcon : bx + kPad;
        fo::icon::draw(tools_[size_t(i)].icon, ix, by + (bh - kIcon) / 2, kIcon, t.accent());
        if (full)
            fo::text::draw(text(tools_[size_t(i)]), rtl ? bx + kPad : ix + kIcon + 8, by, bw - 2 * kPad - kIcon - 8, bh,
                           hot ? t.bright_foreground() : t.foreground(), fo::text::REGULAR, kTextSize,
                           rtl ? FL_ALIGN_RIGHT : FL_ALIGN_LEFT);
    }
    fl_pop_clip();
}

int ContextBar::handle(int event) {
    const int i = event == FL_LEAVE ? -1 : at(Fl::event_x(), Fl::event_y());
    switch (event) {
    case FL_ENTER:
    case FL_MOVE:
    case FL_LEAVE:
        if (i != hover_) {
            hover_ = i;
            redraw();
        }
        return 1;
    case FL_PUSH:
        pressed_ = Fl::event_button() == FL_LEFT_MOUSE ? i : -1;
        return pressed_ >= 0;
    case FL_DRAG:
        return 1;
    case FL_RELEASE: {
        const int was = pressed_;
        pressed_ = -1;
        if (was >= 0 && was == i && tools_[size_t(i)].action) {
            auto run = tools_[size_t(i)].action; // it may change the tools
            run();
        }
        return 1;
    }
    }
    return Fl_Widget::handle(event);
}

} // namespace flo::ui
