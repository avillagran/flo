#include "ui/update_bar.h"

#include "fltk-omarchy/anim.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/icons.h"
#include "fltk-omarchy/paint.h"
#include "fltk-omarchy/text.h"
#include "fltk-omarchy/theme.h"
#include "fltk-omarchy/widgets.h"

#include <FL/Fl.H>
#include <FL/fl_draw.H>

#include <algorithm>
#include <cmath>

namespace flo::ui {

UpdateBar::UpdateBar(int x, int y, int w, int h) : Fl_Group(x, y, w, h) {
    box(FL_NO_BOX);
    action_btn_ = new fo::Button(x, y, 96, 26);
    action_btn_->primary(true);
    dismiss_btn_ = new fo::IconButton(x, y, 26, 26, "x", nullptr);
    end();

    action_btn_->on_click([this] {
        if (on_action_)
            on_action_();
    });
    dismiss_btn_->on_click([this] {
        if (on_dismiss_)
            on_dismiss_();
    });
    relabel();
    hide();
}

UpdateBar::~UpdateBar() {
    if (spinning_) {
        Fl::remove_timeout(spin_tick, this);
        spinning_ = false;
    }
}

void UpdateBar::spin_tick(void *data) {
    auto *bar = static_cast<UpdateBar *>(data);
    if (!bar->visible() || bar->state_.status != UpdateStatus::Downloading || !fo::anim::enabled()) {
        bar->spinning_ = false;
        return;
    }
    bar->phase_ = (bar->phase_ + 1) % 36;
    bar->redraw();
    Fl::repeat_timeout(1.0 / 30.0, spin_tick, data);
}

void UpdateBar::update_spinner() {
    const bool want = visible() && state_.status == UpdateStatus::Downloading && fo::anim::enabled();
    if (want && !spinning_) {
        spinning_ = true;
        Fl::add_timeout(1.0 / 30.0, spin_tick, this);
    } else if (!want && spinning_) {
        Fl::remove_timeout(spin_tick, this);
        spinning_ = false;
    }
}

void UpdateBar::sync(const UpdateBannerState &state) {
    state_ = state;
    if (state_.status == UpdateStatus::Hidden) {
        hide();
        update_spinner();
        return;
    }
    relabel();
    show();
    update_spinner();
    redraw();
}

void UpdateBar::relabel() {
    dismiss_btn_->tooltip_text(fo::tr("Dismiss"));
    switch (state_.status) {
    case UpdateStatus::Hidden:
        break;
    case UpdateStatus::Available:
        action_btn_->copy_label(state_.info.can_self_update ? fo::tr("Update") : fo::tr("Release notes"));
        action_btn_->primary(true);
        action_btn_->activate();
        dismiss_btn_->show();
        break;
    case UpdateStatus::Downloading:
        action_btn_->copy_label(fo::tr("Updating\xE2\x80\xA6"));
        action_btn_->primary(true);
        action_btn_->deactivate();
        dismiss_btn_->hide();
        break;
    case UpdateStatus::Ready:
        action_btn_->copy_label(fo::tr("Restart"));
        action_btn_->primary(true);
        action_btn_->activate();
        dismiss_btn_->show();
        break;
    case UpdateStatus::Error:
        action_btn_->copy_label(fo::tr("Retry"));
        action_btn_->primary(true);
        action_btn_->activate();
        dismiss_btn_->show();
        break;
    }
    layout_children();
    redraw();
}

void UpdateBar::layout_children() {
    if (state_.status == UpdateStatus::Hidden)
        return; // relabel() lays it out when it has something to show
    const int pad = 12, gap = 6, bh = 26, by = y() + (h() - bh) / 2;
    int right = x() + w() - pad;
    if (dismiss_btn_->visible()) {
        dismiss_btn_->resize(right - bh, by, bh, bh);
        right -= bh + gap;
    }
    const int aw = std::max(84, action_btn_->preferred_width());
    action_btn_->resize(std::max(x() + pad, right - aw), by, aw, bh);
}

void UpdateBar::resize(int X, int Y, int W, int H) {
    Fl_Widget::resize(X, Y, W, H);
    layout_children();
}

void UpdateBar::draw() {
    const fo::Theme &t = fo::theme();
    if (damage() & ~FL_DAMAGE_CHILD) {
        fo::paint::fill(x(), y(), w(), h(), t.dark_background());
        fo::Rgb stripe = t.accent();
        if (state_.status == UpdateStatus::Ready)
            stripe = t.green();
        else if (state_.status == UpdateStatus::Error)
            stripe = t.red();
        fo::paint::fill(x(), y(), 3, h(), stripe);
        fo::paint::hline(x(), y() + h() - 1, w(), t.lighter_background());

        const int ix = x() + 14;
        const int iy = y() + (h() - 14) / 2;
        if (state_.status == UpdateStatus::Downloading) {
            const double cx = ix + 7.0;
            const double cy = y() + h() * 0.5;
            const double a0 = double(phase_) * 10.0;
            fl_color(t.accent().fl());
            fl_line_style(FL_SOLID, 2);
            fl_arc(int(std::round(cx - 6.0)), int(std::round(cy - 6.0)), 12, 12, a0, a0 + 250.0);
            fl_line_style(0);
        } else {
            const char *icon = "download";
            fo::Rgb ic = t.accent();
            if (state_.status == UpdateStatus::Ready) {
                icon = "check";
                ic = t.green();
            } else if (state_.status == UpdateStatus::Error) {
                icon = "triangle-alert";
                ic = t.red();
            }
            fo::icon::draw(icon, ix, iy, 14, ic);
        }

        std::string msg;
        fo::Rgb fg = t.foreground();
        switch (state_.status) {
        case UpdateStatus::Hidden:
            break;
        case UpdateStatus::Available:
            if (state_.info.can_self_update)
                msg = fo::i18n::arg(fo::tr("Flo %1 is available"), state_.info.tag);
            else
                msg = fo::i18n::arg(fo::tr("Flo %1 is available (update with your package manager)"),
                                    state_.info.tag);
            break;
        case UpdateStatus::Downloading:
            msg = fo::i18n::arg(fo::tr("Updating to Flo %1\xE2\x80\xA6"), state_.info.tag);
            break;
        case UpdateStatus::Ready:
            msg = fo::i18n::arg(fo::tr("Flo %1 is installed \xC2\xB7 restart to apply"), state_.info.tag);
            break;
        case UpdateStatus::Error:
            msg = fo::i18n::arg(fo::tr("Update failed: %1"), state_.error);
            fg = t.red();
            break;
        }
        const int tx = ix + 22;
        const int tw = std::max(0, action_btn_->x() - 12 - tx);
        if (tw > 16)
            fo::text::draw(msg, tx, y(), tw, h(), fg, fo::text::MEDIUM, 12);

        draw_children();
        return;
    }
    for (int i = 0; i < children(); ++i) {
        Fl_Widget *c = child(i);
        if (!c->visible() || !c->damage())
            continue;
        update_child(*c);
    }
}

} // namespace flo::ui
