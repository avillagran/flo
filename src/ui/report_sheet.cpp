#include "ui/report_sheet.h"

#include "ui/app.h"

#include "fltk-omarchy/dialog.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/paint.h"
#include "fltk-omarchy/text.h"
#include "fltk-omarchy/theme.h"
#include "fltk-omarchy/widgets.h"

#include <FL/Fl.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace flo::ui {

namespace {
constexpr int kPad = 20, kTitle = 30, kButton = 32, kLine = 18;
}

ReportSheet *ReportSheet::open(fo::Window *win, const std::string &title, const std::string &text,
                               const std::string &copy) {
    if (!win)
        return nullptr;
    auto *d = new ReportSheet();
    d->title_ = title;
    d->text_ = text;
    d->copied_ = copy.empty() ? text : copy;
    d->begin();
    d->buffer_ = new Fl_Text_Buffer();
    d->buffer_->text(text.c_str());
    d->view_ = new Fl_Text_Display(0, 0, 10, 10);
    d->view_->buffer(d->buffer_);
    d->view_->box(FL_FLAT_BOX);
    d->view_->textfont(FL_COURIER);
    d->view_->textsize(12);
    d->view_->scrollbar_width(8);
    d->view_->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    d->copy_ = new fo::Button(0, 0, 100, kButton);
    d->copy_->copy_label(fo::tr("Copy"));
    d->copy_->on_click([d] { d->copy(); });
    d->close_ = new fo::Button(0, 0, 100, kButton);
    d->close_->copy_label(fo::tr("Close"));
    d->close_->primary(true);
    d->close_->on_click([d] { d->close(); });
    d->end();
    d->fo::Layer::open(win);
    d->relayout();
    d->close_->take_focus();
    d->fade_in();
    return d;
}

ReportSheet::~ReportSheet() {
    if (view_)
        view_->buffer(nullptr);
    delete buffer_;
}

void ReportSheet::copy() {
    // What is marked, or else what the plugin meant to be copied.
    std::string text = copied_;
    if (buffer_->selected()) {
        char *marked = buffer_->selection_text();
        text = marked ? marked : "";
        std::free(marked);
    }
    App::get().copy_text(text);
    if (host())
        fo::Toast::show(host(), fo::tr("Text copied."), 2);
}

void ReportSheet::relayout() {
    if (!window())
        return;
    resize(0, 0, window()->w(), window()->h());
    std::vector<int> lengths(1, 0);
    for (char c : text_) {
        if (c == '\n')
            lengths.push_back(0);
        else if ((static_cast<unsigned char>(c) & 0xC0) != 0x80)
            ++lengths.back();
    }
    const int widest = *std::max_element(lengths.begin(), lengths.end());
    cw_ = std::clamp(widest * 8 + 2 * kPad + 24, 360, 760);
    cw_ = std::max(200, std::min(cw_, w() - 32));
    const int around = 2 * kPad + kTitle + kButton + 24;
    const int columns = std::max(10, (cw_ - 2 * kPad - 24) / 8);
    int lines = 1;
    for (int n : lengths)
        lines += std::max(1, (n + columns - 1) / columns);
    ch_ = std::max(180, std::min({around + lines * kLine + 16, 600, h() - 48}));
    cx_ = (w() - cw_) / 2;
    cy_ = (h() - ch_) / 2;
    view_->resize(cx_ + kPad, cy_ + kPad + kTitle, cw_ - 2 * kPad, ch_ - around);
    const int by = cy_ + ch_ - kPad - kButton;
    close_->resize(cx_ + cw_ - kPad - 100, by, 100, kButton);
    copy_->resize(close_->x() - 108, by, 100, kButton);
    redraw();
}

void ReportSheet::draw() {
    const fo::Theme &t = fo::theme();
    const double p = presence();
    fo::paint::fill(0, 0, w(), h(), t.background(), 0.55 * p);
    const int r = t.radius() > 0 ? 12 : 0;
    fo::paint::round_fill(cx_, cy_, cw_, ch_, r, t.accent(), p);
    fo::paint::round_fill(cx_ + 1, cy_ + 1, cw_ - 2, ch_ - 2, r, t.background(), p);
    if (p < 0.6)
        return;
    fo::text::draw(title_, cx_ + kPad, cy_ + kPad - 4, cw_ - 2 * kPad, 24, t.bright_foreground(), fo::text::SEMIBOLD,
                   fo::text::size::TITLE, FL_ALIGN_LEFT, fo::text::Elide::Middle);
    view_->color(t.background().fl());
    view_->textcolor(t.foreground().fl());
    view_->selection_color(t.accent().fl());
    view_->cursor_color(t.accent().fl());
    draw_children();
}

int ReportSheet::handle(int event) {
    if (event == FL_KEYDOWN) {
        const int k = Fl::event_key();
        if (k == FL_Escape) {
            close();
            return 1;
        }
        if (k == 'c' && (Fl::event_state() & (FL_CTRL | FL_COMMAND))) {
            copy();
            return 1;
        }
        const int step = k == FL_Down ? 1 : k == FL_Up ? -1 : k == FL_Page_Down ? 10 : k == FL_Page_Up ? -10 : 0;
        if (step) {
            Fl_Text_Buffer *b = buffer_;
            const int last = b->count_lines(0, b->length()) + 1;
            top_ = std::clamp(top_ + step, 1, std::max(1, last));
            view_->scroll(top_, 0);
            return 1;
        }
    }
    if (event == FL_PUSH && !Fl::event_inside(cx_, cy_, cw_, ch_)) {
        close();
        return 1;
    }
    return fo::Layer::handle(event) || event == FL_PUSH || event == FL_MOUSEWHEEL;
}

} // namespace flo::ui
