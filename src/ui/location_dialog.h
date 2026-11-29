// "Save in the sidebar" and "Edit the saved location" for a network
// location: its name, an icon and a color from the theme, and the folder it
// opens in, chosen by walking the connected location's folders (typed as an
// address only when it is not connected, so there is nothing to walk).
//
// Keys: Enter saves, Esc closes; Backspace (outside the name) goes up.
#pragma once

#include "core/network.h"

#include "fltk-omarchy/theme.h"
#include "fltk-omarchy/window.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace fo {
class Button;
class TextField;
} // namespace fo

namespace flo::ui {

// What a saved location can look like in the rail: icons of the toolkit's
// set and the theme's own colors, so they follow the theme.
struct LookIcon {
    const char *icon, *label;
};
inline const LookIcon kLookIcons[] = {{"globe", "Globe"},       {"server", "Server"},   {"cloud", "Cloud"},
                                      {"laptop", "Laptop"},     {"monitor", "Computer"}, {"database", "Database"},
                                      {"terminal", "Terminal"}, {"folder", "Folder"},   {"archive", "Archive"},
                                      {"code", "Code"},         {"home", "Home"},       {"lock", "Lock"}};
struct LookColor {
    const char *name, *label;
};
inline const LookColor kLookColors[] = {{"accent", "Accent"}, {"red", "Red"},   {"orange", "Orange"},
                                        {"yellow", "Yellow"}, {"green", "Green"}, {"cyan", "Cyan"},
                                        {"blue", "Blue"},     {"magenta", "Magenta"}};
// The theme's color for a look color name; false for "" (the theme text).
bool look_rgb(const std::string &name, fo::Rgb &out);

class LocationDialog : public fo::Layer {
public:
    struct Answer {
        std::string name, uri, icon, color; // icon "globe" and color "" are the defaults
    };
    // `share` is the connected location holding `uri` (nullptr: not
    // connected, so the address is typed).
    static LocationDialog *open(fo::Window *win, bool editing, const Answer &start, const GvfsShare *share,
                                std::function<void(const Answer &)> done);
    void draw() override;
    int handle(int event) override;
    void relayout() override;
    // For tests and screenshots.
    const std::string &folder() const { return folder_; }
    int folders() const { return int(dirs_.size()); }
    std::string address() const;

protected:
    void closing() override;

private:
    LocationDialog() = default;
    void enter(const std::string &folder);
    void listed(const std::string &folder, std::vector<std::string> dirs, bool ok);
    void submit();
    int icon_at(int ex, int ey) const;
    int color_at(int ex, int ey) const;
    int dir_at(int ex, int ey) const;
    bool browsing() const { return has_share_; }
    std::function<void(const Answer &)> done_;
    bool editing_ = false, has_share_ = false, loading_ = false, failed_ = false;
    GvfsShare share_;
    std::string folder_;
    std::vector<std::string> dirs_;
    int icon_ = 0, color_ = -1; // color -1: the theme text
    int hover_icon_ = -1, hover_dir_ = -1, top_ = 0, visible_ = 5;
    std::shared_ptr<char> alive_ = std::make_shared<char>(0);
    unsigned listing_ = 0;
    fo::TextField *name_ = nullptr, *addr_ = nullptr;
    fo::Button *cancel_ = nullptr, *ok_ = nullptr;
    int cx_ = 0, cy_ = 0, cw_ = 0, ch_ = 0;
    int icons_y_ = 0, colors_y_ = 0, box_y_ = 0, box_h_ = 0, per_row_ = 12;
};

} // namespace flo::ui
