// What a plugin's tool found (checksums, a repository's state, a torrent's
// files), as text that can be read, selected and copied.
#pragma once

#include "fltk-omarchy/window.h"

#include <string>

namespace fo {
class Button;
}
class Fl_Text_Buffer;
class Fl_Text_Display;

namespace flo::ui {

class ReportSheet : public fo::Layer {
public:
    static ReportSheet *open(fo::Window *win, const std::string &title, const std::string &text,
                             const std::string &copy = {});
    ~ReportSheet() override;
    void draw() override;
    int handle(int event) override;
    void relayout() override;

private:
    ReportSheet() = default;
    void copy();
    std::string title_, text_, copied_;
    Fl_Text_Buffer *buffer_ = nullptr;
    Fl_Text_Display *view_ = nullptr;
    fo::Button *copy_ = nullptr, *close_ = nullptr;
    int cx_ = 0, cy_ = 0, cw_ = 0, ch_ = 0, top_ = 1;
};

} // namespace flo::ui
