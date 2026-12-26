#include "ui/settings_sheet.h"

#include "ui/commands.h"

#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/icons.h"
#include "fltk-omarchy/menu.h"
#include "fltk-omarchy/paint.h"
#include "fltk-omarchy/text.h"
#include "fltk-omarchy/theme.h"
#include "fltk-omarchy/wheel.h"
#include "fltk-omarchy/widgets.h"

#include <FL/Fl.H>
#include <FL/fl_draw.H>

#include <algorithm>

namespace flo::ui {

namespace {

const int kPad = 14, kTop = 50, kFieldH = 30, kPagesW = 184, kPageRowH = 34;
const int kInset = 10;    // a row's own margin
const int kHeadingH = 28; // a group's name
const int kLabelLine = 18, kDetailLine = 16;
const int kControlH = 26, kSwitchW = 34, kSwitchH = 18;
const int kGap = 8;
const int kBullet = 14; // a list entry's dot and the space after it

SettingsSheet *g_open = nullptr;

int tag_width(const std::string &tag) { return int(fo::text::width(tag, fo::text::REGULAR, 10)) + 12; }

int pill_width(const std::string &label) {
    return std::max(48, int(fo::text::width(label, fo::text::REGULAR, 11)) + 20);
}

int options_width(const std::vector<std::string> &options) {
    int w = 0;
    for (const auto &o : options)
        w += pill_width(o);
    return w;
}

std::string page_key(const std::string &page, const SettingRow &r) {
    return page + "/" + (r.id.empty() ? r.group + "/" + r.label : r.id);
}

} // namespace

SettingsSheet *SettingsSheet::open(fo::Window *win, Build build, const std::string &page) {
    if (!win || !build)
        return nullptr;
    close_open();
    auto *s = new SettingsSheet();
    g_open = s;
    s->build_ = std::move(build);
    s->pages_ = s->build_();
    s->begin();
    s->field_ = new fo::TextField(0, 0, 100, kFieldH);
    s->end();
    s->field_->placeholder(fo::tr("Search preferences\xE2\x80\xA6"));
    s->field_->on_change([s] { s->search_changed(); });
    s->field_->on_escape([s] { s->key(FL_Escape); });
    s->field_->on_enter([s] {
        if (s->searching() && !s->placed_.empty())
            s->focus_zone(Zone::Rows);
    });
    s->field_->on_key([s](int k) {
        if (k == FL_Down || k == FL_Tab || (k == ',' && (Fl::event_state() & FL_CTRL)))
            return s->key(k);
        return false;
    });
    s->fo::Layer::open(win);
    s->relayout();
    s->at_list_ = s->narrow() && page.empty();
    const auto list = s->listed();
    s->page_ = s->page(page) ? page : list.empty() ? std::string() : list.front()->id;
    s->refresh();
    s->focus_zone(s->at_list_ ? Zone::Pages : Zone::Rows);
    s->fade_in();
    return s;
}

void SettingsSheet::refresh_open() {
    if (g_open)
        g_open->refresh();
}

void SettingsSheet::close_open() {
    if (g_open)
        g_open->close();
}

std::string SettingsSheet::open_page() { return g_open ? g_open->page_ : std::string(); }

// A window closing with the panel open deletes it without close().
SettingsSheet::~SettingsSheet() {
    if (g_open == this)
        g_open = nullptr;
}

void SettingsSheet::closing() {
    if (g_open == this)
        g_open = nullptr;
}

const SettingPage *SettingsSheet::page(const std::string &id) const {
    for (const auto &p : pages_)
        if (p.id == id)
            return &p;
    return nullptr;
}

std::vector<const SettingPage *> SettingsSheet::listed() const {
    std::vector<const SettingPage *> out;
    for (const auto &p : pages_)
        if (p.parent.empty())
            out.push_back(&p);
    return out;
}

bool SettingsSheet::selectable(const SettingRow &r) {
    if (r.text || !r.enabled)
        return false;
    return r.has_switch || !r.options.empty() || !r.pills.empty() || !r.open.empty() || r.act;
}

int SettingsSheet::mx(int x, int w) const { return fo::rtl() ? 2 * cx_ + cw_ - x - w : x; }

// --- State ---------------------------------------------------------------------

void SettingsSheet::refresh() {
    if (!build_)
        return;
    const std::string keep = sel_ >= 0 && sel_ < int(placed_.size()) ? placed_[size_t(sel_)].key : std::string();
    std::string parent;
    if (const SettingPage *p = page(page_))
        parent = p->parent;
    placed_.clear(); // points into pages_
    pages_ = build_();
    if (!page(page_)) {
        const auto list = listed();
        page_ = page(parent) ? parent : list.empty() ? std::string() : list.front()->id;
    }
    place_rows();
    int found = -1;
    for (int i = 0; i < int(placed_.size()); ++i)
        if (!keep.empty() && placed_[size_t(i)].key == keep && selectable(*placed_[size_t(i)].row))
            found = i;
    if (found < 0) // the row went, or can't be chosen now: the nearest one
        for (int i = std::max(0, sel_); i < int(placed_.size()) && found < 0; ++i)
            if (selectable(*placed_[size_t(i)].row))
                found = i;
    if (found < 0)
        for (int i = 0; i < int(placed_.size()) && found < 0; ++i)
            if (selectable(*placed_[size_t(i)].row))
                found = i;
    if (found != sel_)
        pill_ = 0;
    sel_ = found;
    if (sel_ >= 0)
        pill_ = std::max(0, std::min(pill_, int(placed_[size_t(sel_)].row->pills.size()) - 1));
    redraw();
}

void SettingsSheet::go(const std::string &id, bool into_rows) {
    const SettingPage *p = page(id);
    if (!p)
        return;
    if (sel_ >= 0 && sel_ < int(placed_.size()) && !searching())
        kept_[page_] = {scroller_.target(), placed_[size_t(sel_)].key};
    if (searching()) {
        query_.clear();
        field_->value("");
    }
    page_ = id;
    at_list_ = false;
    sel_ = -1;
    pill_ = 0;
    scroller_.jump(0);
    refresh();
    relayout();
    if (into_rows)
        focus_zone(Zone::Rows);
    if (page_shown_)
        page_shown_(id);
}

bool SettingsSheet::back() {
    const SettingPage *p = page(page_);
    if (p && !p->parent.empty()) {
        const std::string parent = p->parent;
        go(parent, true);
        auto it = kept_.find(parent);
        if (it != kept_.end()) {
            for (int i = 0; i < int(placed_.size()); ++i)
                if (placed_[size_t(i)].key == it->second.second)
                    sel_ = i;
            scroller_.jump(it->second.first);
            redraw();
        }
        return true;
    }
    if (narrow() && !at_list_) {
        at_list_ = true;
        relayout();
        focus_zone(Zone::Pages);
        return true;
    }
    return false;
}

void SettingsSheet::search_changed() {
    query_ = field_->value();
    if (query_.find_first_not_of(' ') == std::string::npos)
        query_.clear();
    sel_ = -1;
    scroller_.jump(0);
    relayout();
    refresh();
}

// --- Layout --------------------------------------------------------------------

void SettingsSheet::relayout() {
    if (!host())
        return;
    resize(0, 0, host()->w(), host()->h());
    const int margin = w() < 620 ? 16 : 48;
    cw_ = std::max(240, std::min(w() - margin, 860));
    ch_ = std::max(200, std::min(h() - margin, 620));
    cx_ = (w() - cw_) / 2;
    cy_ = (h() - ch_) / 2;
    lx_ = cx_ + kPad - 4;
    if (narrow()) {
        field_->resize(mx(cx_ + kPad, cw_ - 2 * kPad), cy_ + kTop, cw_ - 2 * kPad, kFieldH);
        lw_ = cw_ - 2 * kPad + 8;
        ly_ = cy_ + kTop + kFieldH + 10;
        rx_ = lx_;
        rw_ = lw_;
        ry_ = ly_;
    } else {
        lw_ = kPagesW;
        field_->resize(mx(lx_, lw_), cy_ + kTop, lw_, kFieldH);
        ly_ = cy_ + kTop + kFieldH + 10;
        rx_ = lx_ + lw_ + kPad;
        rw_ = cx_ + cw_ - kPad + 4 - rx_;
        ry_ = cy_ + kTop;
    }
    rh_ = cy_ + ch_ - kPad - ry_;
    bar_.place(mx(cx_ + cw_ - 9, 8), ry_, 8, rh_);
    place_rows();
}

void SettingsSheet::place_rows() {
    placed_.clear();
    hits_.clear();
    std::vector<std::pair<const SettingPage *, const SettingRow *>> rows;
    if (searching()) {
        for (const auto &p : pages_)
            for (const auto &r : p.rows)
                if (!r.text && command_matches(query_, r.label + " " + r.group + " " + r.detail + " " + r.words +
                                                           " " + r.value + " " + r.keys + " " + p.title))
                    rows.emplace_back(&p, &r);
    } else if (const SettingPage *p = page(page_)) {
        for (const auto &r : p->rows)
            rows.emplace_back(p, &r);
    }
    int y = 0;
    std::string group;
    for (const auto &pr : rows) {
        const SettingRow &r = *pr.second;
        Placed pl;
        pl.row = &r;
        pl.key = page_key(pr.first->id, r);
        const std::string g = searching() ? pr.first->title : r.group;
        if (g != group && !g.empty()) {
            pl.heading = g;
            pl.heading_y = y + (y ? 8 : 0);
            y = pl.heading_y + kHeadingH;
        } else if (g != group) {
            y += 10;
        }
        group = g;

        const int i = int(placed_.size());
        const int left = kInset + (r.icon.empty() ? 0 : 28) + (r.bullet ? kBullet : 0);
        const int inner = rw_ - 2 * kInset;
        // What sits at the end of the row, from the end.
        int pills_w = 0;
        for (const auto &p : r.pills)
            pills_w += pill_width(p.label) + 6;
        const int opts_w = options_width(r.options);
        const bool menu = !r.options.empty() && (r.options.size() > 4 || opts_w > inner * 6 / 10);
        const bool below = pills_w > inner * 55 / 100;
        int right = rw_ - kInset;
        std::vector<Hit> own;
        if (!r.open.empty() || (r.act && r.pills.empty()))
            right -= 14 + kGap;
        if (r.busy) {
            right -= kSwitchH + kGap;
        } else if (r.has_switch) {
            own.push_back({i, Part::Switch, 0, right - kSwitchW, 0, kSwitchW, kSwitchH});
            right -= kSwitchW + kGap;
        }
        if (menu) {
            const std::string now = r.selected >= 0 && r.selected < int(r.options.size())
                                        ? r.options[size_t(r.selected)]
                                        : std::string();
            const int w = std::min(inner / 2, pill_width(now) + 16);
            own.push_back({i, Part::Choice, 0, right - w, 0, w, kControlH});
            right -= w + kGap;
        } else if (!r.options.empty()) {
            int x = right - opts_w;
            right = x - kGap;
            for (int k = 0; k < int(r.options.size()); ++k) {
                const int w = pill_width(r.options[size_t(k)]);
                own.push_back({i, Part::Option, k, x, 0, w, kControlH});
                x += w;
            }
        }
        if (!r.pills.empty() && !below) {
            int x = right - pills_w + 6;
            right -= pills_w + kGap;
            for (int k = 0; k < int(r.pills.size()); ++k) {
                const int w = pill_width(r.pills[size_t(k)].label);
                own.push_back({i, Part::Pill, k, x, 0, w, kControlH});
                x += w + 6;
            }
        }
        if (!r.value.empty() || !r.keys.empty()) {
            const std::string &v = r.value.empty() ? r.keys : r.value;
            right -= std::min(inner / 2, int(fo::text::width(v, fo::text::REGULAR, 12)) + 4) + kGap;
        }
        pl.text_w = std::max(60, right - left);
        const int tag_w = r.tag.empty() ? 0 : tag_width(r.tag) + 8;
        pl.label = r.label.empty() ? std::vector<std::string>()
                                   : fo::text::wrap(r.label, std::max(40, pl.text_w - tag_w),
                                                    fo::text::fltk_measure(fo::text::MEDIUM, 13), 3);
        pl.detail = r.detail.empty() ? std::vector<std::string>()
                                     : fo::text::wrap(r.detail, pl.text_w,
                                                      fo::text::fltk_measure(fo::text::REGULAR, 11), r.text ? 14 : 4);
        const int text_h = int(pl.label.size()) * kLabelLine + int(pl.detail.size()) * kDetailLine;
        pl.y = y;
        pl.h = std::max(r.text ? 0 : 38, text_h + (r.bullet ? 4 : r.text ? 12 : 16));
        pl.controls_y = y + pl.h / 2;
        for (auto &h : own)
            h.y = pl.controls_y - h.h / 2;
        if (!r.pills.empty() && below) {
            int x = left, top = y + pl.h - 4;
            for (int k = 0; k < int(r.pills.size()); ++k) {
                const int w = std::min(rw_ - kInset - left, pill_width(r.pills[size_t(k)].label));
                if (x > left && x + w > rw_ - kInset) {
                    x = left;
                    top += kControlH + 6;
                }
                own.push_back({i, Part::Pill, k, x, top, w, kControlH});
                x += w + 6;
            }
            pl.h = top + kControlH + 8 - y;
        }
        hits_.insert(hits_.end(), own.begin(), own.end());
        hits_.push_back({i, Part::Row, 0, 0, pl.y, rw_, pl.h});
        y += pl.h + 2;
        placed_.push_back(std::move(pl));
    }
    content_h_ = y + 6;
}

// --- Moving and choosing ---------------------------------------------------------

void SettingsSheet::focus_zone(Zone z) {
    if (z == Zone::Pages && !list_shown())
        z = Zone::Rows;
    if (z == Zone::Rows && !rows_shown())
        z = Zone::Pages;
    zone_ = z;
    if (z == Zone::Search)
        field_->take_focus();
    else
        Fl::focus(this);
    if (z == Zone::Rows && sel_ < 0)
        step(1);
    redraw();
}

void SettingsSheet::select(int row, bool reveal) {
    if (row < 0 || row >= int(placed_.size()))
        return;
    if (row != sel_)
        pill_ = 0;
    sel_ = row;
    if (reveal) {
        const Placed &p = placed_[size_t(row)];
        const double max = std::max(0, content_h_ - rh_);
        double pos = scroller_.target();
        const int top = p.heading.empty() ? p.y : p.heading_y;
        if (top < pos)
            pos = row == 0 ? 0 : top;
        else if (p.y + p.h > pos + rh_)
            pos = p.y + p.h - rh_;
        if (pos != scroller_.target())
            scroller_.scroll_to(std::max(0.0, std::min(max, pos)), max);
    }
    redraw();
}

void SettingsSheet::step(int by) {
    for (int i = sel_ + by; i >= 0 && i < int(placed_.size()); i += by)
        if (selectable(*placed_[size_t(i)].row)) {
            select(i);
            return;
        }
    // Nothing more to choose: what is left to read scrolls in.
    const double max = std::max(0, content_h_ - rh_);
    scroller_.scroll_to(std::max(0.0, std::min(max, scroller_.target() + by * 60)), max);
    bar_.poke(this);
    redraw();
}

void SettingsSheet::toggle(int row) {
    if (row < 0 || row >= int(placed_.size()))
        return;
    const SettingRow &r = *placed_[size_t(row)].row;
    if (!r.has_switch || r.busy || !r.enabled || !r.change)
        return;
    const auto change = r.change; // the rows are built again under it
    const int to = r.on ? 0 : 1;
    change(to);
    refresh_open();
}

void SettingsSheet::choose(int row, int option) {
    if (row < 0 || row >= int(placed_.size()))
        return;
    const SettingRow &r = *placed_[size_t(row)].row;
    if (!r.enabled || !r.change || option < 0 || option >= int(r.options.size()) || option == r.selected)
        return;
    const auto change = r.change;
    change(option);
    refresh_open();
}

void SettingsSheet::choice_menu(int row, const Hit &h) {
    const SettingRow &r = *placed_[size_t(row)].row;
    std::vector<fo::MenuItem> items;
    for (int k = 0; k < int(r.options.size()); ++k) {
        const auto change = r.change;
        items.push_back(fo::MenuItem(r.options[size_t(k)], "", [change, k] {
                            if (change)
                                change(k);
                            refresh_open();
                        }).check(k == r.selected));
    }
    const int y = ry_ + h.y - int(scroller_.position(std::max(0, content_h_ - rh_)));
    fo::PopupMenu::open_below(host(), mx(rx_ + h.x, h.w), y, h.w, h.h, std::move(items), true);
}

void SettingsSheet::activate(int row) {
    if (row < 0 || row >= int(placed_.size()))
        return;
    const SettingRow &r = *placed_[size_t(row)].row;
    if (!selectable(r))
        return;
    if (!r.open.empty()) {
        const std::string to = r.open;
        go(to, true);
    } else if (!r.pills.empty()) {
        const SettingPill &p = r.pills[size_t(std::min(pill_, int(r.pills.size()) - 1))];
        const auto run = p.run;
        if (p.enabled && !r.busy && run) {
            run();
            refresh_open();
        }
    } else if (r.has_switch) {
        toggle(row);
    } else if (!r.options.empty()) {
        for (const Hit &h : hits_)
            if (h.row == row && h.part == Part::Choice) {
                const Hit copy = h;
                choice_menu(row, copy);
                return;
            }
        choose(row, (r.selected + 1) % int(r.options.size()));
    } else if (r.act && !r.busy) {
        const auto act = r.act;
        act();
        refresh_open();
    }
}

void SettingsSheet::press(const Hit &h) {
    if (!selectable(*placed_[size_t(h.row)].row))
        return;
    select(h.row, false);
    switch (h.part) {
    case Part::Switch: toggle(h.row); break;
    case Part::Option: choose(h.row, h.index); break;
    case Part::Choice: choice_menu(h.row, h); break;
    case Part::Pill:
        pill_ = h.index;
        {
            const SettingRow &r = *placed_[size_t(h.row)].row;
            const auto run = r.pills[size_t(h.index)].run;
            if (r.pills[size_t(h.index)].enabled && !r.busy && run) {
                run();
                refresh_open();
            }
        }
        break;
    case Part::Row: {
        // A plain row with buttons only marks itself: a button is a choice.
        const SettingRow &r = *placed_[size_t(h.row)].row;
        if (!r.open.empty() || (r.pills.empty() && !r.switch_only))
            activate(h.row);
        break;
    }
    }
}

// --- Events ----------------------------------------------------------------------

int SettingsSheet::hit_at(int x, int y) const {
    if (!rows_shown() || y < ry_ || y >= ry_ + rh_)
        return -1;
    if (fo::rtl())
        x = 2 * cx_ + cw_ - 1 - x;
    x -= rx_;
    y += int(scroller_.target()) - ry_;
    for (int i = 0; i < int(hits_.size()); ++i) {
        const Hit &h = hits_[size_t(i)];
        if (x >= h.x && x < h.x + h.w && y >= h.y && y < h.y + h.h)
            return i;
    }
    return -1;
}

int SettingsSheet::page_at(int x, int y) const {
    if (!list_shown())
        return -1;
    if (fo::rtl())
        x = 2 * cx_ + cw_ - 1 - x;
    if (x < lx_ || x >= lx_ + lw_ || y < ly_ || y >= cy_ + ch_ - 4)
        return -1;
    const int i = (y - ly_) / kPageRowH;
    return i < int(listed().size()) ? i : -1;
}

bool SettingsSheet::key(int k) {
    const bool ctrl = Fl::event_state() & (FL_CTRL | FL_META), alt = Fl::event_state() & FL_ALT;
    if (ctrl && k == ',') {
        close();
        return true;
    }
    if (ctrl && k == 'f') {
        focus_zone(Zone::Search);
        return true;
    }
    if (ctrl || (alt && k != FL_Left))
        return false;
    if (fo::rtl() && (k == FL_Left || k == FL_Right))
        k = k == FL_Left ? FL_Right : FL_Left;
    const auto list = listed();
    switch (k) {
    case FL_Escape:
        if (searching()) {
            query_.clear();
            field_->value("");
            search_changed();
            focus_zone(Zone::Rows);
        } else if (!back()) {
            close();
        }
        return true;
    case FL_Tab: {
        std::vector<Zone> order = {Zone::Search};
        if (list_shown())
            order.push_back(Zone::Pages);
        if (rows_shown())
            order.push_back(Zone::Rows);
        const auto at = std::find(order.begin(), order.end(), zone_) - order.begin();
        const int n = int(order.size());
        focus_zone(order[size_t((int(at) + (Fl::event_state() & FL_SHIFT ? n - 1 : 1)) % n)]);
        return true;
    }
    default: break;
    }
    if (zone_ == Zone::Search) {
        if (k == FL_Down) {
            focus_zone(rows_shown() ? Zone::Rows : Zone::Pages);
            return true;
        }
        return false;
    }
    if (zone_ == Zone::Pages) {
        std::string top = page_;
        if (const SettingPage *p = page(page_); p && !p->parent.empty())
            top = p->parent;
        int at = 0;
        for (int i = 0; i < int(list.size()); ++i)
            if (list[size_t(i)]->id == top)
                at = i;
        if (k == FL_Up || k == FL_Down || k == FL_Home || k == FL_End) {
            const int n = int(list.size());
            const int to = k == FL_Home ? 0 : k == FL_End ? n - 1 : at + (k == FL_Down ? 1 : -1);
            if (to < 0) {
                focus_zone(Zone::Search);
            } else if (to < n) {
                const bool stay = at_list_;
                const std::string id = list[size_t(to)]->id;
                go(id, false);
                if (stay) { // narrow: choosing is not opening
                    at_list_ = true;
                    relayout();
                }
            }
            return true;
        }
        if (k == FL_Right || k == FL_Enter || k == FL_KP_Enter || k == ' ') {
            if (narrow())
                go(top, true);
            else
                focus_zone(Zone::Rows);
            return true;
        }
    } else {
        const SettingRow *r = sel_ >= 0 && sel_ < int(placed_.size()) ? placed_[size_t(sel_)].row : nullptr;
        switch (k) {
        case FL_Down: step(1); return true;
        case FL_Up: step(-1); return true;
        case FL_Home:
            sel_ = -1;
            scroller_.scroll_to(0, std::max(0, content_h_ - rh_));
            step(1);
            return true;
        case FL_End:
            sel_ = int(placed_.size());
            step(-1);
            return true;
        case FL_Page_Down:
        case FL_Page_Up: {
            const double max = std::max(0, content_h_ - rh_);
            scroller_.scroll_to(scroller_.target() + (k == FL_Page_Down ? rh_ - 40 : 40 - rh_), max);
            bar_.poke(this);
            redraw();
            return true;
        }
        case ' ':
            if (r && r->has_switch)
                toggle(sel_);
            else
                activate(sel_);
            return true;
        case FL_Enter:
        case FL_KP_Enter: activate(sel_); return true;
        case FL_Right:
        case FL_Left: {
            const int by = k == FL_Right ? 1 : -1;
            if (r && !alt && !r->options.empty() && r->selected + by >= 0 &&
                r->selected + by < int(r->options.size())) {
                choose(sel_, r->selected + by);
                return true;
            }
            if (r && !alt && r->options.empty() && pill_ + by >= 0 && pill_ + by < int(r->pills.size())) {
                pill_ += by;
                redraw();
                return true;
            }
            if (by > 0) {
                if (r && !r->open.empty())
                    activate(sel_);
                return true;
            }
            if (searching())
                return true;
            if (!back())
                focus_zone(Zone::Pages);
            return true;
        }
        case FL_BackSpace:
            back();
            return true;
        default: break;
        }
    }
    // Typing searches.
    const char *text = Fl::event_text();
    if (!alt && text && Fl::event_length() > 0 && static_cast<unsigned char>(text[0]) > ' ' && text[0] != 127) {
        const std::string typed = k == '/' || text[0] == '/' ? std::string() : std::string(text, size_t(Fl::event_length()));
        focus_zone(Zone::Search);
        if (!typed.empty()) {
            field_->set_text(typed, int(typed.size()), int(typed.size()));
            search_changed();
        }
        return true;
    }
    return false;
}

int SettingsSheet::handle(int event) {
    const int ex = Fl::event_x(), ey = Fl::event_y();
    const double max = std::max(0, content_h_ - rh_);
    switch (event) {
    case FL_FOCUS:
    case FL_UNFOCUS: return 1;
    case FL_KEYDOWN: key(Fl::event_key()); return 1;
    case FL_MOUSEWHEEL:
        if (rows_shown()) {
            scroller_.wheel(fo::wheel::dy(48), max);
            bar_.poke(this);
            redraw();
        }
        return 1;
    case FL_ENTER:
    case FL_MOVE:
    case FL_LEAVE: {
        double pos = scroller_.target();
        if (rows_shown() && event == FL_MOVE)
            bar_.handle(event, this, pos, max, rh_);
        const bool in = event != FL_LEAVE;
        const int hit = in ? hit_at(ex, ey) : -1, pg = in ? page_at(ex, ey) : -1;
        const int lx = fo::rtl() ? 2 * cx_ + cw_ - 1 - ex : ex;
        const bool head = in && ey >= cy_ + 6 && ey < cy_ + kTop - 4;
        const bool close_hot = head && lx >= cx_ + cw_ - 84 && lx < cx_ + cw_;
        const bool back_hot = head && !close_hot && lx >= (narrow() ? cx_ : rx_) && lx < cx_ + cw_ - 84;
        if (hit != hover_ || pg != hover_page_ || close_hot != hover_close_ || back_hot != hover_back_) {
            hover_ = hit;
            hover_page_ = pg;
            hover_close_ = close_hot;
            hover_back_ = back_hot;
            redraw();
        }
        if (Fl::event_inside(field_))
            break; // the field's own cursor
        return 1;
    }
    case FL_PUSH: {
        if (Fl::event_inside(field_)) {
            zone_ = Zone::Search;
            redraw();
            break;
        }
        if (Fl::event_button() == FL_BACK_MOUSE) {
            back();
            return 1;
        }
        if (Fl::event_button() != FL_LEFT_MOUSE)
            return 1;
        const int lx = fo::rtl() ? 2 * cx_ + cw_ - 1 - ex : ex;
        if (ex < cx_ || ex >= cx_ + cw_ || ey < cy_ || ey >= cy_ + ch_ ||
            (ey < cy_ + kTop - 4 && lx >= cx_ + cw_ - 84)) {
            close();
            return 1;
        }
        double pos = scroller_.position(max);
        if (rows_shown() && bar_.handle(event, this, pos, max, rh_)) {
            scroller_.jump(pos);
            redraw();
            return 1;
        }
        if (ey < cy_ + kTop - 4) {
            if (lx >= (narrow() ? cx_ : rx_))
                back();
            return 1;
        }
        if (const int pg = page_at(ex, ey); pg >= 0) {
            const std::string id = listed()[size_t(pg)]->id;
            go(id, true);
            return 1;
        }
        const int hit = hit_at(ex, ey);
        zone_ = Zone::Rows;
        Fl::focus(this);
        if (hit >= 0) {
            const Hit h = hits_[size_t(hit)];
            press(h);
        }
        redraw();
        return 1;
    }
    case FL_DRAG:
    case FL_RELEASE: {
        double pos = scroller_.position(max);
        if (bar_.handle(event, this, pos, max, rh_)) {
            scroller_.jump(pos);
            redraw();
            return 1;
        }
        break;
    }
    default: break;
    }
    const int r = fo::Layer::handle(event);
    return r ? r : 1;
}

// --- Drawing ---------------------------------------------------------------------

void SettingsSheet::draw() {
    const fo::Theme &t = fo::theme();
    const double a = presence();
    fo::paint::fill(x(), y(), w(), h(), fo::Rgb(0, 0, 0), 0.55 * a);
    fo::paint::push_opacity();
    const int r = t.radius() > 0 ? 10 : 0;
    const Fl_Align start = fo::rtl() ? FL_ALIGN_RIGHT : FL_ALIGN_LEFT;
    const Fl_Align end = fo::rtl() ? FL_ALIGN_LEFT : FL_ALIGN_RIGHT;
    fo::paint::round_fill(cx_, cy_, cw_, ch_, r, t.accent());
    fo::paint::round_fill(cx_ + 1, cy_ + 1, cw_ - 2, ch_ - 2, r, t.background());

    const SettingPage *p = page(page_);
    const bool sub = p && !p->parent.empty();
    if (!narrow()) {
        fo::text::draw(fo::tr("Preferences"), mx(lx_ + kInset, lw_ - kInset), cy_ + 12, lw_ - kInset, 28,
                       t.bright_foreground(), fo::text::BOLD, 15, start);
        fo::paint::vline(mx(lx_ + lw_ + kPad / 2, 1), cy_ + 1, ch_ - 2, t.card());
    }
    // The page's name, with the way back when there is one.
    {
        const bool can_back = !searching() && (sub || (narrow() && !at_list_));
        int x = (narrow() ? cx_ + kPad - 4 : rx_) + kInset;
        const int w = cx_ + cw_ - 90 - x;
        std::string title = searching()                 ? fo::tr("Search")
                            : narrow() && at_list_ ? fo::tr("Preferences")
                            : p                      ? p->title
                                                     : std::string();
        int used = 0;
        if (can_back) {
            fo::icon::draw(fo::rtl() ? "chevron-right" : "chevron-left", mx(x - 4, 16), cy_ + 18, 16,
                           hover_back_ ? t.accent() : t.dim());
            used = 18;
        }
        fo::text::draw(title, mx(x + used, w - used), cy_ + 12, w - used, 28, t.bright_foreground(),
                       narrow() || sub ? fo::text::BOLD : fo::text::MEDIUM, 15, start);
    }
    fo::text::draw("\xC3\x97 Esc", mx(cx_ + cw_ - kPad - 66, 62), cy_ + 12, 62, 28,
                   hover_close_ ? t.bright_foreground() : t.accent(), fo::text::REGULAR, 12, end);

    if (list_shown())
        draw_pages();
    if (rows_shown())
        draw_rows();
    draw_children();
    fo::paint::pop_opacity(a, card_scale(a), cx_ + cw_ / 2.0, cy_ + ch_ / 2.0);
}

void SettingsSheet::draw_pages() {
    const fo::Theme &t = fo::theme();
    const Fl_Align start = fo::rtl() ? FL_ALIGN_RIGHT : FL_ALIGN_LEFT;
    const int r = t.radius() > 0 ? 6 : 0;
    std::string top = page_;
    if (const SettingPage *p = page(page_); p && !p->parent.empty())
        top = p->parent;
    int y = ly_, i = 0;
    for (const SettingPage *p : listed()) {
        const bool here = p->id == top && !searching();
        const bool focused = here && zone_ == Zone::Pages;
        if (here || i == hover_page_)
            fo::paint::round_fill(mx(lx_, lw_), y + 1, lw_, kPageRowH - 2, r, focused ? t.selection() : t.card());
        if (focused)
            fo::paint::round_frame(mx(lx_, lw_), y + 1, lw_, kPageRowH - 2, r, 1, t.accent());
        fo::icon::draw(p->icon, mx(lx_ + kInset, 16), y + (kPageRowH - 16) / 2, 16, here ? t.accent() : t.dim());
        const int tx = lx_ + kInset + 26, tw = lw_ - kInset - 26 - (narrow() ? 26 : 6);
        fo::text::draw(p->title, mx(tx, tw), y, tw, kPageRowH, here ? t.bright_foreground() : t.foreground(),
                       here ? fo::text::MEDIUM : fo::text::REGULAR, 13, start);
        if (narrow())
            fo::icon::draw(fo::rtl() ? "chevron-left" : "chevron-right", mx(lx_ + lw_ - 24, 14),
                           y + (kPageRowH - 14) / 2, 14, t.dim());
        y += kPageRowH;
        ++i;
    }
}

void SettingsSheet::draw_rows() {
    const fo::Theme &t = fo::theme();
    const Fl_Align start = fo::rtl() ? FL_ALIGN_RIGHT : FL_ALIGN_LEFT;
    const double max = std::max(0, content_h_ - rh_);
    const int top = ry_ - int(scroller_.position(max));
    if (scroller_.running())
        fo::anim::request_frame(this);
    if (placed_.empty() && searching())
        fo::text::draw(fo::tr("No preference matches"), mx(rx_ + kInset, rw_ - 2 * kInset), ry_, rw_ - 2 * kInset, 30,
                       t.dim(), fo::text::REGULAR, 12, start);
    fl_push_clip(cx_ + 1, ry_, cw_ - 2, rh_);
    const int r = t.radius() > 0 ? 6 : 0;
    const int hover_row = hover_ >= 0 && hover_ < int(hits_.size()) ? hits_[size_t(hover_)].row : -1;
    for (int i = 0; i < int(placed_.size()); ++i) {
        const Placed &p = placed_[size_t(i)];
        const SettingRow &s = *p.row;
        if (top + p.y + p.h < ry_)
            continue;
        if (top + (p.heading.empty() ? p.y : p.heading_y) >= ry_ + rh_)
            break;
        if (!p.heading.empty())
            fo::text::draw(fo::text::upper(p.heading), mx(rx_ + kInset, rw_ - 2 * kInset), top + p.heading_y,
                           rw_ - 2 * kInset, kHeadingH, t.dim(), fo::text::SEMIBOLD, 11, start);
        const bool can = selectable(s);
        const bool selected = i == sel_ && zone_ == Zone::Rows && can;
        if (selected || (i == hover_row && can))
            fo::paint::round_fill(mx(rx_, rw_), top + p.y, rw_, p.h, r, t.card(), selected ? 1.0 : 0.6);
        if (selected)
            fo::paint::round_frame(mx(rx_, rw_), top + p.y, rw_, p.h, r, 1, t.accent(), 0.7);
        int left = kInset;
        const int text_h = int(p.label.size()) * kLabelLine + int(p.detail.size()) * kDetailLine;
        int y = top + p.controls_y - text_h / 2;
        if (!s.icon.empty()) {
            fo::icon::draw(s.icon, mx(rx_ + left, 18), top + p.controls_y - 9, 18, selected ? t.accent() : t.dim());
            left += 28;
        }
        if (s.bullet) {
            fo::paint::round_fill(mx(rx_ + left + 1, 4), y + kDetailLine / 2 - 2, 4, 4, t.radius() > 0 ? 2 : 0, t.dim());
            left += kBullet;
        }
        const bool plain = s.enabled || s.text;
        for (const auto &line : p.label) {
            fo::text::draw(line, mx(rx_ + left, p.text_w), y, p.text_w, kLabelLine,
                           plain ? t.bright_foreground() : t.muted(), fo::text::MEDIUM, 13, start);
            if (!s.tag.empty() && &line == &p.label.front()) {
                const int w = tag_width(s.tag), x = left + int(fo::text::width(line, fo::text::MEDIUM, 13)) + 8;
                fo::paint::round_frame(mx(rx_ + x, w), y + 1, w, kLabelLine - 3, t.radius() > 0 ? 4 : 0, 1, t.accent(), 0.7);
                fo::text::draw(s.tag, mx(rx_ + x, w), y + 1, w, kLabelLine - 3, t.accent(), fo::text::REGULAR, 10,
                               FL_ALIGN_CENTER);
            }
            y += kLabelLine;
        }
        for (const auto &line : p.detail) {
            fo::text::draw(line, mx(rx_ + left, p.text_w), y, p.text_w, kDetailLine,
                           s.problem ? t.red() : s.text && s.label.empty() ? t.foreground() : t.dim(),
                           fo::text::REGULAR, 11, start);
            y += kDetailLine;
        }
        draw_controls(i, top);
    }
    fl_pop_clip();
    bar_.draw(this, scroller_.position(max), max, rh_);
}

void SettingsSheet::draw_controls(int i, int top) {
    const fo::Theme &t = fo::theme();
    const Placed &p = placed_[size_t(i)];
    const SettingRow &s = *p.row;
    const bool selected = i == sel_ && zone_ == Zone::Rows;
    const Fl_Align end = fo::rtl() ? FL_ALIGN_LEFT : FL_ALIGN_RIGHT;
    const int r = t.radius() > 0 ? 5 : 0;
    const int mid = top + p.controls_y;
    int right = rw_ - kInset;
    if (!s.open.empty() || (s.act && s.pills.empty())) {
        const char *icon = s.link ? "external-link" : fo::rtl() ? "chevron-left" : "chevron-right";
        fo::icon::draw(icon, mx(rx_ + right - 14, 14), mid - 7, 14, s.enabled ? t.dim() : t.muted());
        right -= 14 + kGap;
    }
    if (s.busy) {
        fo::paint::spinner(mx(rx_ + right - kSwitchH, kSwitchH) + kSwitchH / 2, mid, 7, t.accent(), t.background());
        if (fo::anim::enabled())
            fo::anim::request_frame(this);
        right -= kSwitchH + kGap;
    }
    int leftmost = right;
    for (int k = 0; k < int(hits_.size()); ++k) {
        const Hit &h = hits_[size_t(k)];
        if (h.row != i || h.part == Part::Row)
            continue;
        const int x = mx(rx_ + h.x, h.w), y = top + h.y;
        const bool hot = k == hover_ && s.enabled;
        if (h.y <= p.controls_y)
            leftmost = std::min(leftmost, h.x - kGap);
        if (h.part == Part::Switch) {
            auto &knob = knobs_[p.key];
            knob.set(s.on ? 1.0 : 0.0, fo::anim::ms::INDICATOR);
            const double on = knob.get(this);
            const int round = t.radius() > 0 ? h.h / 2 : 0;
            const fo::Rgb off = fo::mix(t.background(), t.foreground(), hot ? 0.28 : 0.2);
            const fo::Rgb track = fo::mix(off, s.enabled ? t.accent() : t.muted(), on);
            fo::paint::round_fill(x, y, h.w, h.h, round, track);
            const int side = h.h - 6;
            const double travel = (h.w - side - 6) * (fo::rtl() ? 1 - on : on);
            fo::paint::round_fill(x + 3 + int(travel + 0.5), y + 3, side, side, round ? side / 2 : 0,
                                  fo::mix(t.foreground(), t.accent_foreground(), on));
        } else if (h.part == Part::Option) {
            const bool here = h.index == s.selected;
            fo::paint::fill(x, y, h.w, h.h, here ? t.accent() : hot ? t.tint(t.foreground(), 0.16) : t.card());
            fo::text::draw(s.options[size_t(h.index)], x + 4, y, h.w - 8, h.h,
                           here ? t.accent_foreground() : t.foreground(), here ? fo::text::MEDIUM : fo::text::REGULAR,
                           11, FL_ALIGN_CENTER);
        } else if (h.part == Part::Choice) {
            fo::paint::round_fill(x, y, h.w, h.h, r, hot ? t.tint(t.foreground(), 0.16) : t.card());
            fo::paint::round_frame(x, y, h.w, h.h, r, 1, t.muted());
            const std::string now = s.selected >= 0 && s.selected < int(s.options.size())
                                        ? s.options[size_t(s.selected)]
                                        : std::string();
            fo::text::draw(now, mx(rx_ + h.x + 8, h.w - 28), y, h.w - 28, h.h, t.bright_foreground(),
                           fo::text::REGULAR, 11, fo::rtl() ? FL_ALIGN_RIGHT : FL_ALIGN_LEFT);
            fo::icon::draw("chevron-down", mx(rx_ + h.x + h.w - 18, 12), y + 7, 12, t.dim());
        } else if (h.part == Part::Pill) {
            const SettingPill &pill = s.pills[size_t(h.index)];
            const bool live = pill.enabled && s.enabled && !s.busy;
            const bool aimed = selected && h.index == pill_ && live;
            const fo::Rgb ink = !live ? t.muted() : pill.danger ? t.red() : t.bright_foreground();
            fo::paint::round_fill(x, y, h.w, h.h, r, (hot && live) || aimed ? t.tint(t.foreground(), 0.18) : t.card());
            fo::paint::round_frame(x, y, h.w, h.h, r, 1,
                                   aimed ? t.accent() : pill.danger && live ? t.red() : t.muted());
            fo::text::draw(pill.label, x + 6, y, h.w - 12, h.h, ink, fo::text::REGULAR, 11, FL_ALIGN_CENTER);
        }
    }
    const std::string &v = s.value.empty() ? s.keys : s.value;
    if (!v.empty()) {
        const int w = std::min((rw_ - 2 * kInset) / 2, int(fo::text::width(v, fo::text::REGULAR, 12)) + 4);
        fo::text::draw(v, mx(rx_ + leftmost - w, w), mid - 10, w, 20, t.dim(), fo::text::REGULAR, 12, end);
    }
}

} // namespace flo::ui
