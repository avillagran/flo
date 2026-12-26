// A pane's tools in a row above the listing: those of the folder, then
// those of the selection. Each is an icon and its text with its key; when
// the pane is narrow the keys go first and then the texts, from the last
// tool on, and resting on a tool shows what it no longer says. The
// row belongs to the listing: it moves away with it when it scrolls down
// and comes back as soon as it scrolls up (Pane::scroll_tools).
#pragma once

#include <FL/Fl_Widget.H>

#include <functional>
#include <string>
#include <vector>

namespace flo::ui {

class ContextBar : public Fl_Widget {
public:
    static constexpr int kHeight = 36;
    struct Tool {
        std::string icon, label, shortcut; // "Create folder", "F7" ("" none)
        std::function<void()> action;
        bool card = false;  // on a card, as a button of its own
        bool apart = false; // starts a new group: a line before it
    };

    ContextBar(int x, int y, int w);
    ~ContextBar() override;
    void tools(std::vector<Tool> t);
    // Places the row at `y` with its first `hidden` pixels scrolled away
    // under what is above it. Does not ask for a redraw: the pane places it
    // while it draws.
    void place(int x, int y, int w, int hidden);

    void draw() override;
    int handle(int event) override;

private:
    struct Cell {
        int x = 0, w = 0; // from the row's start
        std::string text; // "" when only the icon fits
    };
    void arrange();
    // Tool `i`'s button in window coordinates.
    void rect(int i, int &x, int &y, int &w, int &h) const;
    int at(int ex, int ey) const;
    void hover(int i);
    static void rest(void *);
    std::vector<Tool> tools_;
    std::vector<Cell> cells_; // the tools that fit
    int hidden_ = 0, hover_ = -1, pressed_ = -1;
};

} // namespace flo::ui
