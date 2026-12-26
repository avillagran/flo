// The settings panel (Ctrl+, or the header's gear): one sheet over the
// window with the pages on the left, the page's rows on the right and a
// search over all of them. Narrow windows show the page list first and
// each page after it.
//
// The sheet only draws and drives rows; what they say and do comes from the
// `build` function (MainWindow::settings_pages()), which runs again after
// every change, so a row never shows anything but the current state. The
// commands palette is fed by the same rows.
//
// Keys: Up/Down move, Space switches, Enter opens or runs, Left/Right
// change a choice or move between a row's buttons, Tab goes search, pages,
// rows; "/", Ctrl+F or just typing searches; Esc steps back and closes.
#pragma once

#include "fltk-omarchy/anim.h"
#include "fltk-omarchy/scroll.h"
#include "fltk-omarchy/window.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace fo {
class TextField;
}

namespace flo::ui {

struct SettingPill {
    std::string label;
    std::function<void()> run;
    bool danger = false;
    bool enabled = true;
};

struct SettingRow {
    std::string id;    // stays the same while label and state change
    std::string group; // printed above the first row that has it
    std::string label, detail;
    std::string tag;   // a word in a frame after the label ("Beta")
    std::string value; // plain text at the end of the row
    std::string keys;  // its shortcut
    std::string icon;
    std::string words; // more words the search finds it by
    bool enabled = true;
    bool busy = false;    // a spinner instead of the switch
    bool problem = false; // the detail tells what is wrong
    bool text = false;    // a paragraph: nothing to choose
    bool bullet = false;  // with a dot before it: an entry of a list
    bool has_switch = false, on = false;
    bool switch_only = false; // a click beside the switch does nothing (downloads)
    std::vector<std::string> options; // a choice between these...
    int selected = -1;                // ...and the current one
    std::vector<SettingPill> pills;   // buttons at the end of the row
    std::string open;                 // the page it leads to
    bool link = false;                // `act` leaves for the browser
    std::function<void(int)> change;  // switch: 0 or 1; choice: its index
    std::function<void()> act;        // Enter or a click on the row
};

struct SettingPage {
    std::string id, title, icon;
    std::string parent; // a page reached from a row of `parent`, not listed
    std::vector<SettingRow> rows;
};

class SettingsSheet : public fo::Layer {
public:
    using Build = std::function<std::vector<SettingPage>()>;
    // Opens at `page` ("" for the first one).
    static SettingsSheet *open(fo::Window *win, Build build, const std::string &page = {});
    // The open sheet, in any window, reads its rows again.
    static void refresh_open();
    static void close_open();
    // The page on screen ("" when no sheet is open).
    static std::string open_page();
    // Called when a page comes on screen (plugins ask their state then).
    void on_page(std::function<void(const std::string &)> fn) { page_shown_ = std::move(fn); }

    ~SettingsSheet() override;
    void draw() override;
    int handle(int event) override;
    void relayout() override;

protected:
    void closing() override;

private:
    enum class Zone { Search, Pages, Rows };
    enum class Part { Row, Switch, Option, Choice, Pill };
    struct Hit {
        int row = 0;
        Part part = Part::Row;
        int index = 0;
        int x = 0, y = 0, w = 0, h = 0; // y in the page, x left to right
    };
    struct Placed {
        const SettingRow *row = nullptr;
        std::string key;     // knob and selection identity
        std::string heading; // printed at heading_y
        int heading_y = 0;
        int y = 0, h = 0;
        std::vector<std::string> label, detail;
        int text_w = 0, controls_y = 0;
    };

    SettingsSheet() = default;
    void refresh();
    void place_rows();
    const SettingPage *page(const std::string &id) const;
    std::vector<const SettingPage *> listed() const;
    void go(const std::string &id, bool into_rows);
    bool back(); // to the parent page or the page list; false at the top
    void search_changed();
    bool searching() const { return !query_.empty(); }
    bool narrow() const { return cw_ < 600; }
    bool list_shown() const { return !narrow() || (at_list_ && !searching()); }
    bool rows_shown() const { return !narrow() || !at_list_ || searching(); }
    static bool selectable(const SettingRow &r);
    void select(int row, bool reveal = true);
    void step(int by);
    void focus_zone(Zone z);
    bool key(int k);
    void toggle(int row);
    void activate(int row);
    void choose(int row, int option);
    void choice_menu(int row, const Hit &h);
    void press(const Hit &h);
    int hit_at(int x, int y) const;
    int page_at(int x, int y) const;
    // Mirrors a left-to-right x for right-to-left languages.
    int mx(int x, int w) const;
    void draw_pages();
    void draw_rows();
    void draw_controls(int i, int top);

    Build build_;
    std::function<void(const std::string &)> page_shown_;
    std::vector<SettingPage> pages_;
    std::string page_;
    bool at_list_ = false;
    std::string query_;
    Zone zone_ = Zone::Rows;
    std::vector<Placed> placed_;
    std::vector<Hit> hits_;
    int content_h_ = 0;
    int sel_ = -1, pill_ = 0;
    int hover_ = -1, hover_page_ = -1;
    bool hover_back_ = false, hover_close_ = false;
    std::map<std::string, fo::Anim<double>> knobs_;
    std::map<std::string, std::pair<double, std::string>> kept_; // scroll and row of each page left
    fo::Scroller scroller_;
    fo::ScrollBar bar_;
    fo::TextField *field_ = nullptr;
    int cx_ = 0, cy_ = 0, cw_ = 0, ch_ = 0;     // the card
    int lx_ = 0, ly_ = 0, lw_ = 0;              // the page list
    int rx_ = 0, ry_ = 0, rw_ = 0, rh_ = 0;     // the rows
};

} // namespace flo::ui
