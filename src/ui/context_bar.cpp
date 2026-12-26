#include "ui/context_bar.h"

#include "ui/util.h"

#include "fltk-omarchy/dialog.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/icons.h"
#include "fltk-omarchy/paint.h"
#include "fltk-omarchy/text.h"
#include "fltk-omarchy/theme.h"
#include "fltk-omarchy/window.h"

#include <FL/Fl.H>
#include <FL/fl_draw.H>

#include <algorithm>

namespace flo::ui {

namespace {
constexpr int kButton = 28, kGap = 4, kApart = 13, kPad = 10, kIcon = 14, kTextSize = 12;
constexpr double kRest = 0.6; // seconds on a tool before its hint

std::string full_text(const ContextBar::Tool &t) {
    return t.shortcut.empty() ? t.label : t.label + " \xC2\xB7 " + t.shortcut;
}
int cell_width(const std::string &text) {
    return text.empty() ? kButton + 6
                        : 2 * kPad + kIcon + 8 + int(fo::text::width(text, fo::text::REGULAR, kTextSize)) + 1;
}
} // namespace

ContextBar::ContextBar(int x, int y, int w) : Fl_Widget(x, y, w, kHeight) {}

ContextBar::~ContextBar() { Fl::remove_timeout(rest, this); }

void ContextBar::tools(std::vector<Tool> t) {
    // The same tools again (a new layout, another language) keep the pointer's.
    if (!std::equal(t.begin(), t.end(), tools_.begin(), tools_.end(),
                    [](const Tool &a, const Tool &b) { return a.icon == b.icon; })) {
        hover(-1);
        pressed_ = -1;
    }
    tools_ = std::move(t);
    arrange();
    redraw();
}

void ContextBar::place(int X, int Y, int W, int hidden) {
    const bool again = W != w();
    hidden_ = std::clamp(hidden, 0, kHeight);
    Fl_Widget::resize(X, Y, W, kHeight - hidden_);
    if (again)
        arrange();
}

void ContextBar::arrange() {
    const int n = int(tools_.size());
    cells_.assign(size_t(n), Cell{});
    // Every text with its key, every text, then one text less at a time.
    for (int step = 0; step <= n + 1; ++step) {
        int at = 0;
        for (int i = 0; i < n; ++i) {
            const Tool &t = tools_[size_t(i)];
            Cell &c = cells_[size_t(i)];
            c.text = step == 0 ? full_text(t) : i <= n - step ? t.label : std::string();
            c.w = cell_width(c.text);
            at += i == 0 ? 0 : t.apart ? kApart : kGap;
            c.x = at;
            at += c.w;
        }
        if (at <= w())
            return;
    }
    // Not even the icons: the last tools stay out.
    while (!cells_.empty() && cells_.back().x + cells_.back().w > w())
        cells_.pop_back();
    if (hover_ >= int(cells_.size()))
        hover_ = -1;
}

void ContextBar::rect(int i, int &X, int &Y, int &W, int &H) const {
    const Cell &c = cells_[size_t(i)];
    W = c.w;
    X = fo::rtl() ? x() + w() - c.x - c.w : x() + c.x; // mirrored, as the listing below is
    Y = y() - hidden_ + 2;
    H = kButton;
}

int ContextBar::at(int ex, int ey) const {
    if (ex < x() || ex >= x() + w() || ey < y() || ey >= y() + h())
        return -1;
    for (int i = 0; i < int(cells_.size()); ++i) {
        int bx, by, bw, bh;
        rect(i, bx, by, bw, bh);
        if (ex >= bx && ex < bx + bw && ey >= by && ey < by + bh)
            return i;
    }
    return -1;
}

void ContextBar::hover(int i) {
    if (i == hover_)
        return;
    hover_ = i;
    Fl::remove_timeout(rest, this);
    fo::Tooltip::close_all();
    if (i >= 0 && cells_[size_t(i)].text != full_text(tools_[size_t(i)]))
        Fl::add_timeout(kRest, rest, this);
    redraw();
}

void ContextBar::rest(void *data) {
    auto *b = static_cast<ContextBar *>(data);
    fo::Window *win = fo::Window::of(b);
    if (!win || b->hover_ < 0 || b->hover_ >= int(b->cells_.size()) || !b->visible_r())
        return;
    int X, Y, W, H;
    b->rect(b->hover_, X, Y, W, H);
    fo::Tooltip::open_at(win, X, Y, W, H, full_text(b->tools_[size_t(b->hover_)]));
}

void ContextBar::draw() {
    const fo::Theme &t = fo::theme();
    fl_push_clip(x(), y(), w(), h());
    fo::paint::fill(x(), y(), w(), h(), t.background());
    const bool rtl = fo::rtl();
    const int r = t.radius() > 0 ? 7 : 0;
    for (int i = 0; i < int(cells_.size()); ++i) {
        const Tool &tool = tools_[size_t(i)];
        const std::string &text = cells_[size_t(i)].text;
        int bx, by, bw, bh;
        rect(i, bx, by, bw, bh);
        const bool hot = i == hover_;
        if (tool.apart && i > 0)
            fo::paint::vline(rtl ? bx + bw + kApart / 2 : bx - kApart / 2 - 1, by + 6, bh - 12, t.selection());
        if (hot || tool.card)
            fo::paint::round_fill(bx, by, bw, bh, r, hot && tool.card ? t.selection() : t.card());
        const int ix = text.empty() ? bx + (bw - kIcon) / 2 : rtl ? bx + bw - kPad - kIcon : bx + kPad;
        fo::icon::draw(tool.icon, ix, by + (bh - kIcon) / 2, kIcon, hot || tool.card ? t.accent() : t.dim());
        if (!text.empty())
            fo::text::draw(text, rtl ? bx + kPad : ix + kIcon + 8, by, bw - 2 * kPad - kIcon - 8, bh,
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
        hover(i);
        return 1;
    case FL_PUSH:
        Fl::remove_timeout(rest, this);
        fo::Tooltip::close_all();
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
