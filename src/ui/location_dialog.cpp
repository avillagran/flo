#include "ui/location_dialog.h"

#include "core/fsutil.h"
#include "core/natural_sort.h"
#include "ui/app.h"

#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/icons.h"
#include "fltk-omarchy/paint.h"
#include "fltk-omarchy/shell.h"
#include "fltk-omarchy/text.h"
#include "fltk-omarchy/widgets.h"

#include <FL/Fl.H>
#include <FL/fl_draw.H>

#include <algorithm>
#include <thread>

#include <dirent.h>

namespace flo::ui {

namespace {
// The toolkit's dialog metrics (Files' sheets), with rows for the looks and
// a short folder list.
const int kPad = 28, kTitleH = 22, kFieldH = 38, kButtonH = 36, kGap = 14, kLabelH = 24;
const int kTile = 36, kTileGap = 6, kSwatch = 26, kSwatchGap = 10, kPathH = 34, kDirH = 30;
const int kMaxDirs = 2000; // a huge folder lists its first ones

std::vector<std::string> list_dirs(const std::string &folder, bool &ok) {
    std::vector<std::string> out;
    DIR *d = ::opendir(folder.c_str());
    ok = d != nullptr;
    if (!d)
        return out;
    while (dirent *e = ::readdir(d)) {
        const std::string name = e->d_name;
        if (name.empty() || name[0] == '.')
            continue;
        bool dir = e->d_type == DT_DIR;
        if (e->d_type == DT_UNKNOWN || e->d_type == DT_LNK)
            dir = is_dir(folder + "/" + name);
        if (dir)
            out.push_back(name);
        if (int(out.size()) >= kMaxDirs)
            break;
    }
    ::closedir(d);
    std::sort(out.begin(), out.end(), natural_less);
    return out;
}
} // namespace

bool look_rgb(const std::string &name, fo::Rgb &out) {
    const fo::Theme &t = fo::theme();
    if (name == "accent")
        out = t.accent();
    else if (name == "red")
        out = t.red();
    else if (name == "orange")
        out = t.orange();
    else if (name == "yellow")
        out = t.yellow();
    else if (name == "green")
        out = t.green();
    else if (name == "cyan")
        out = t.cyan();
    else if (name == "blue")
        out = t.blue();
    else if (name == "magenta")
        out = t.magenta();
    else
        return false;
    return true;
}

LocationDialog *LocationDialog::open(fo::Window *win, bool editing, const Answer &start, const GvfsShare *share,
                                     std::function<void(const Answer &)> done) {
    if (!win)
        return nullptr;
    auto *d = new LocationDialog();
    d->done_ = std::move(done);
    d->editing_ = editing;
    for (int i = 0; i < int(std::size(kLookIcons)); ++i)
        if (start.icon == kLookIcons[i].icon)
            d->icon_ = i;
    for (int i = 0; i < int(std::size(kLookColors)); ++i)
        if (start.color == kLookColors[i].name)
            d->color_ = i;
    std::string from;
    if (share) {
        d->share_ = *share;
        from = share_local_of(*share, start.uri);
        d->has_share_ = true;
    }
    d->begin();
    d->name_ = new fo::TextField(0, 0, 100, kFieldH);
    if (!d->has_share_)
        d->addr_ = new fo::TextField(0, 0, 100, kFieldH);
    d->cancel_ = new fo::Button(0, 0, 100, kButtonH);
    d->ok_ = new fo::Button(0, 0, 100, kButtonH);
    d->end();
    d->cancel_->copy_label(fo::tr("Cancel"));
    d->ok_->copy_label(fo::tr("Save"));
    d->ok_->primary(true);
    d->name_->placeholder(fo::tr("Name"));
    d->name_->set_text(start.name, 0, -1);
    d->name_->on_enter([d] { d->submit(); });
    d->name_->on_escape([d] { d->close(); });
    if (d->addr_) {
        d->addr_->placeholder(fo::tr("Address"));
        d->addr_->set_text(start.uri, int(start.uri.size()), -1);
        d->addr_->on_enter([d] { d->submit(); });
        d->addr_->on_escape([d] { d->close(); });
    }
    d->cancel_->on_click([d] { d->close(); });
    d->ok_->on_click([d] { d->submit(); });
    d->fo::Layer::open(win);
    d->relayout();
    if (d->has_share_)
        d->enter(from.empty() ? d->share_.path : from);
    d->name_->take_focus();
    d->fade_in();
    return d;
}

void LocationDialog::closing() { alive_.reset(); }

std::string LocationDialog::address() const {
    if (!has_share_)
        return addr_ ? std::string(addr_->value()) : std::string();
    return share_uri_of(share_, folder_);
}

// Lists the folder off the UI thread: a slow server never freezes the window.
void LocationDialog::enter(const std::string &folder) {
    folder_ = folder;
    dirs_.clear();
    top_ = 0;
    hover_dir_ = -1;
    loading_ = true;
    failed_ = false;
    const unsigned gen = ++listing_;
    std::weak_ptr<char> weak = alive_;
    auto poster = App::get().queue().poster();
    std::thread([folder, gen, weak, poster, this] {
        bool ok = false;
        auto dirs = list_dirs(folder, ok);
        poster.post([folder, gen, weak, this, dirs = std::move(dirs), ok]() mutable {
            if (weak.expired() || gen != listing_)
                return;
            listed(folder, std::move(dirs), ok);
        });
    }).detach();
    redraw();
}

void LocationDialog::listed(const std::string &folder, std::vector<std::string> dirs, bool ok) {
    if (folder != folder_)
        return;
    loading_ = false;
    failed_ = !ok;
    dirs_ = std::move(dirs);
    redraw();
}

void LocationDialog::submit() {
    Answer a;
    a.name = name_->value();
    a.uri = address();
    a.icon = kLookIcons[icon_].icon;
    a.color = color_ >= 0 ? kLookColors[color_].name : "";
    auto fn = done_;
    close();
    if (fn)
        fn(a);
}

void LocationDialog::relayout() {
    if (!host())
        return;
    cw_ = std::min(w() - 32, 580);
    const int inner = cw_ - 2 * kPad;
    per_row_ = std::max(1, (inner + kTileGap) / (kTile + kTileGap));
    const int n_icons = int(std::size(kLookIcons));
    const int icon_rows = (n_icons + per_row_ - 1) / per_row_;
    // Title, message, name, icons, colors, folder (or address), buttons.
    visible_ = std::max(2, std::min(6, (h() - 420 - icon_rows * (kTile + kTileGap)) / kDirH));
    box_h_ = browsing() ? kPathH + visible_ * kDirH + 18 + 6 : kFieldH;
    ch_ = 2 * kPad + kTitleH + 8 + 18 + kGap + kFieldH + kGap + kLabelH + icon_rows * (kTile + kTileGap) - kTileGap +
          kGap + kLabelH + kSwatch + kGap + kLabelH + box_h_ + kGap + kButtonH;
    cx_ = (w() - cw_) / 2;
    cy_ = std::max(8, (h() - ch_) / 2);
    int y = cy_ + kPad + kTitleH + 8 + 18 + kGap;
    name_->resize(cx_ + kPad, y, inner, kFieldH);
    y += kFieldH + kGap + kLabelH;
    icons_y_ = y;
    y += icon_rows * (kTile + kTileGap) - kTileGap + kGap + kLabelH;
    colors_y_ = y;
    y += kSwatch + kGap + kLabelH;
    box_y_ = y;
    if (addr_)
        addr_->resize(cx_ + kPad, y, inner, kFieldH);
    const int by = cy_ + ch_ - kPad - kButtonH;
    int right = cx_ + cw_ - kPad;
    const int ow = std::max(100, ok_->preferred_width());
    ok_->resize(right - ow, by, ow, kButtonH);
    right -= ow + 8;
    const int cbw = std::max(100, cancel_->preferred_width());
    cancel_->resize(right - cbw, by, cbw, kButtonH);
}

int LocationDialog::icon_at(int ex, int ey) const {
    for (int i = 0; i < int(std::size(kLookIcons)); ++i) {
        const int x = cx_ + kPad + (i % per_row_) * (kTile + kTileGap);
        const int y = icons_y_ + (i / per_row_) * (kTile + kTileGap);
        if (ex >= x && ex < x + kTile && ey >= y && ey < y + kTile)
            return i;
    }
    return -2;
}

// -1 is the theme text swatch, then the colors.
int LocationDialog::color_at(int ex, int ey) const {
    if (ey < colors_y_ || ey >= colors_y_ + kSwatch)
        return -2;
    for (int i = -1; i < int(std::size(kLookColors)); ++i) {
        const int x = cx_ + kPad + (i + 1) * (kSwatch + kSwatchGap);
        if (ex >= x && ex < x + kSwatch)
            return i;
    }
    return -2;
}

// -1 is the "up" row (the path line); then the folders from top_.
int LocationDialog::dir_at(int ex, int ey) const {
    if (!browsing() || ex < cx_ + kPad || ex >= cx_ + cw_ - kPad)
        return -2;
    if (ey >= box_y_ && ey < box_y_ + kPathH)
        return folder_ != share_.path ? -1 : -2;
    const int ly = box_y_ + kPathH;
    if (ey < ly || ey >= ly + visible_ * kDirH)
        return -2;
    const int i = top_ + (ey - ly) / kDirH;
    return i < int(dirs_.size()) ? i : -2;
}

int LocationDialog::handle(int event) {
    const int ex = Fl::event_x(), ey = Fl::event_y();
    switch (event) {
    case FL_PUSH: {
        if (ex < cx_ || ex >= cx_ + cw_ || ey < cy_ || ey >= cy_ + ch_) {
            close(); // a click on the scrim cancels
            return 1;
        }
        if (int i = icon_at(ex, ey); i >= 0) {
            icon_ = i;
            redraw();
            return 1;
        }
        if (int c = color_at(ex, ey); c >= -1) {
            color_ = c;
            redraw();
            return 1;
        }
        if (int d = dir_at(ex, ey); d >= -1) {
            enter(d == -1 ? path_dirname(folder_) : folder_ + "/" + dirs_[size_t(d)]);
            return 1;
        }
        break;
    }
    case FL_MOVE:
    case FL_ENTER: {
        const int hi = icon_at(ex, ey), hd = dir_at(ex, ey);
        if (hi != hover_icon_ || hd != hover_dir_) {
            hover_icon_ = hi;
            hover_dir_ = hd;
            redraw();
        }
        break;
    }
    case FL_MOUSEWHEEL:
        if (browsing() && ey >= box_y_ && ey < box_y_ + box_h_) {
            top_ = std::max(0, std::min(std::max(0, int(dirs_.size()) - visible_), top_ + Fl::event_dy() * 2));
            hover_dir_ = dir_at(ex, ey);
            redraw();
            return 1;
        }
        break;
    case FL_KEYBOARD:
        if (Fl::event_key() == FL_Escape) {
            close();
            return 1;
        }
        if (Fl::event_key() == FL_Enter || Fl::event_key() == FL_KP_Enter) {
            submit();
            return 1;
        }
        if (Fl::event_key() == FL_BackSpace && browsing() && Fl::focus() != name_ && folder_ != share_.path) {
            enter(path_dirname(folder_));
            return 1;
        }
        break;
    }
    int r = fo::Layer::handle(event);
    return r ? r : 1; // modal: nothing below gets the event
}

void LocationDialog::draw() {
    const fo::Theme &t = fo::theme();
    if (cw_ == 0)
        relayout();
    const double a = presence();
    fo::paint::fill(x(), y(), w(), h(), fo::Rgb(0, 0, 0), 0.55 * a);
    fo::paint::push_opacity();
    const int r = t.radius() > 0 ? 10 : 0, sr = t.radius() > 0 ? 6 : 0;
    fo::paint::round_fill(cx_, cy_, cw_, ch_, r, t.accent());
    fo::paint::round_fill(cx_ + 1, cy_ + 1, cw_ - 2, ch_ - 2, r, t.background());
    const int inner = cw_ - 2 * kPad, lx = cx_ + kPad;
    fo::text::draw(editing_ ? fo::tr("Edit the saved location") : fo::tr("Save in the sidebar"), lx, cy_ + kPad, inner,
                   kTitleH, t.bright_foreground(), fo::text::SEMIBOLD, fo::text::size::HEADING);
    fo::text::draw(browsing() ? fo::tr("Passwords are not saved here.")
                              : fo::tr("Not connected: type the address, or connect first to pick the folder."),
                   lx, cy_ + kPad + kTitleH + 8, inner, 18, t.dim(),
                   fo::text::REGULAR, 12);
    fo::Rgb tint = t.bright_foreground();
    if (color_ >= 0)
        look_rgb(kLookColors[color_].name, tint);
    // Icons, drawn in the chosen color; the name of the one under the pointer
    // (or the chosen one) beside the label.
    const int shown = hover_icon_ >= 0 ? hover_icon_ : icon_;
    fo::draw_section_label(fo::tr("Icon") + std::string(" \xC2\xB7 ") + fo::tr(kLookIcons[shown].label), lx,
                           icons_y_ - kLabelH, inner, kLabelH);
    for (int i = 0; i < int(std::size(kLookIcons)); ++i) {
        const int x = lx + (i % per_row_) * (kTile + kTileGap), y = icons_y_ + (i / per_row_) * (kTile + kTileGap);
        if (i == icon_)
            fo::paint::round_fill(x, y, kTile, kTile, sr, t.selection());
        else if (i == hover_icon_)
            fo::paint::round_fill(x, y, kTile, kTile, sr, t.card());
        if (i == icon_)
            fo::paint::round_frame(x, y, kTile, kTile, sr, 2, t.accent());
        fo::icon::draw(kLookIcons[i].icon, x + (kTile - 18) / 2, y + (kTile - 18) / 2, 18,
                       i == icon_ ? tint : t.dim());
    }
    // Colors: the theme's text first, then the theme's colors.
    std::string color_name = color_ >= 0 ? fo::tr(kLookColors[color_].label) : fo::tr("Theme text");
    fo::draw_section_label(fo::tr("Color") + std::string(" \xC2\xB7 ") + color_name, lx, colors_y_ - kLabelH, inner,
                           kLabelH);
    for (int i = -1; i < int(std::size(kLookColors)); ++i) {
        const double ccx = lx + (i + 1) * (kSwatch + kSwatchGap) + kSwatch / 2.0, ccy = colors_y_ + kSwatch / 2.0;
        fo::Rgb c = t.bright_foreground();
        if (i >= 0)
            look_rgb(kLookColors[i].name, c);
        if (i == color_)
            fo::paint::circle(ccx, ccy, kSwatch / 2.0, t.accent());
        fo::paint::circle(ccx, ccy, kSwatch / 2.0 - (i == color_ ? 3 : 1), i == color_ ? t.background() : t.hairline());
        fo::paint::circle(ccx, ccy, kSwatch / 2.0 - (i == color_ ? 5 : 2), c);
    }
    // Where it opens.
    fo::draw_section_label(fo::tr("Opens in"), lx, box_y_ - kLabelH, inner, kLabelH);
    if (browsing()) {
        const int list_h = visible_ * kDirH;
        fo::paint::round_fill(lx, box_y_, inner, kPathH + list_h, sr, t.card());
        // The path line: up, the location and the folder inside it.
        const bool can_up = folder_ != share_.path;
        if (can_up && hover_dir_ == -1)
            fo::paint::round_fill(lx, box_y_, inner, kPathH, sr, t.selection());
        fo::icon::draw("arrow-up", lx + 10, box_y_ + (kPathH - 16) / 2, 16, can_up ? t.foreground() : t.muted());
        std::string rel = folder_.size() > share_.path.size() ? folder_.substr(share_.path.size()) : "/";
        fo::text::draw(share_.title + "  " + rel, lx + 36, box_y_, inner - 46, kPathH, t.bright_foreground(),
                       fo::text::SEMIBOLD, 13, FL_ALIGN_LEFT, fo::text::Elide::Middle);
        fo::paint::hline(lx, box_y_ + kPathH - 1, inner, t.hairline());
        const int ly = box_y_ + kPathH;
        fl_push_clip(lx, ly, inner, list_h);
        for (int i = top_, k = 0; i < int(dirs_.size()) && k < visible_; ++i, ++k) {
            const int y = ly + k * kDirH;
            if (i == hover_dir_)
                fo::paint::round_fill(lx + 4, y + 2, inner - 8, kDirH - 4, sr, t.selection());
            fo::icon::draw("folder", lx + 12, y + (kDirH - 16) / 2, 16, t.accent());
            fo::text::draw(dirs_[size_t(i)], lx + 38, y, inner - 70, kDirH, t.foreground(), fo::text::REGULAR, 13);
            fo::icon::draw("chevron-right", lx + inner - 26, y + (kDirH - 14) / 2, 14, t.muted());
        }
        if (loading_) {
            fo::paint::spinner(lx + 20, ly + kDirH / 2, 7, t.accent(), t.card());
            fo::text::draw(fo::tr("Loading\xE2\x80\xA6"), lx + 38, ly, inner - 48, kDirH, t.dim(), fo::text::REGULAR, 12);
        } else if (failed_) {
            fo::text::draw(fo::tr("This folder can't be read."), lx + 12, ly, inner - 24, kDirH, t.red(),
                           fo::text::REGULAR, 12);
        } else if (dirs_.empty()) {
            fo::text::draw(fo::tr("No folders inside; it opens here."), lx + 12, ly, inner - 24, kDirH, t.dim(),
                           fo::text::REGULAR, 12);
        }
        fl_pop_clip();
        // The address it keeps (never a password).
        fo::text::draw(address(), lx, ly + list_h + 6, inner, 18, t.dim(), fo::text::REGULAR, 11, FL_ALIGN_LEFT,
                       fo::text::Elide::Middle);
    }
    draw_children();
    fo::paint::pop_opacity(a, card_scale(a), cx_ + cw_ / 2.0, cy_ + ch_ / 2.0);
}

} // namespace flo::ui
