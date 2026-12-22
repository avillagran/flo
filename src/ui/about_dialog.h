// About Flo modal sheet: version, acronym meaning, philosophy, author, and
// clickable X (@avillagran) and GitHub links.
#pragma once

#include "fltk-omarchy/window.h"

#include <string>
#include <vector>

namespace fo {
class Button;
class Window;
} // namespace fo

namespace flo::ui {

class AboutDialog : public fo::Layer {
public:
    static AboutDialog *open(fo::Window *win);

    void draw() override;
    int handle(int event) override;
    void resize(int x, int y, int w, int h) override;

protected:
    void closing() override;

private:
    AboutDialog() = default;
    void relayout();
    int link_at(int mx, int my) const;

    struct LinkRect {
        int x = 0, y = 0, w = 0, h = 0;
        std::string label;
        std::string url;
    };

    int cx_ = 0, cy_ = 0, cw_ = 0, ch_ = 0;
    int hover_link_ = -1;
    std::vector<LinkRect> links_;
    std::vector<std::string> body_lines_;
    std::vector<std::string> acronym_lines_;
    fo::Button *close_btn_ = nullptr;
};

} // namespace flo::ui
