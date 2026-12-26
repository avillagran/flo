// A pane's tools for the folder it shows, in a row above the listing: an
// icon and its text per tool, only the icons when the pane is narrow. The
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
    };

    ContextBar(int x, int y, int w);
    void tools(std::vector<Tool> t);
    // Places the row at `y` with its first `hidden` pixels scrolled away
    // under what is above it. Does not ask for a redraw: the pane places it
    // while it draws.
    void place(int x, int y, int w, int hidden);

    void draw() override;
    int handle(int event) override;

private:
    std::string text(const Tool &t) const;
    bool with_text() const;
    // Tool `i`'s button in window coordinates.
    void rect(int i, int &x, int &y, int &w, int &h) const;
    int at(int ex, int ey) const;
    std::vector<Tool> tools_;
    int hidden_ = 0, hover_ = -1, pressed_ = -1;
};

} // namespace flo::ui
