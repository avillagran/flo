// Flo's icon in Omarchy's icon sets.
//
// Omarchy draws app icons in the theme's colors: an icon set is a folder of
// <Icon= name>.svg.tpl templates, and the user's ~/.config/omarchy/icons/<set>
// is laid over the built-in set of that name, icon by icon. The drawings are
// linked into $XDG_DATA_HOME/icons/hicolor/scalable/apps, but an icon already
// there is the user's own and is kept, so Flo's packaged icon installed in
// ~/.local would hide them.
//
// Flo's package installs its templates beside Omarchy's built-in ones, and Flo
// then writes nothing: missing_drawing() only tells when Omarchy hasn't drawn
// Flo yet. Installed any other way it has no such place, and
// sync() gives Omarchy a Flo template for each of its sets and moves Flo's
// packaged icon out of the way, to hicolor/512x512, where it still shows when
// no set draws Flo (Omarchy's "Original") but never wins over a drawing at the
// sizes launchers and bars ask for.
#pragma once

#include <string>
#include <vector>

namespace flo::omarchy_icons {

struct Template {
    std::string set; // "papercraft", "arcade"
    std::string svg; // the template, with the {{ icon_* }} roles
};

// The templates compiled in (packaging/omarchy-icons) and Flo's own icon
// (packaging/flo.svg).
const std::vector<Template> &templates();
const std::string &packaged_icon();

// The line that marks a template as Flo's: one without it is the user's own
// drawing and is never replaced.
extern const char *const kMarker;

// Whether Omarchy draws icon sets on this system.
bool available();

// Whether Omarchy's built-in set in use has a template of Flo that wasn't drawn
// yet, as after installing the package: omarchy-theme-set-icons, which every
// theme change runs, draws it. `omarchy_path` is $OMARCHY_PATH.
bool missing_drawing(const std::string &omarchy_path, const std::string &home);

// Writes each template to <config_home>/omarchy/icons/<set>/flo.svg.tpl, but
// for the sets of `omarchy_path` that already have Flo, when it is missing or is Flo's and out of date, and moves a packaged flo.svg in
// <data_home>/icons/hicolor/scalable/apps (only Flo's own, byte for byte) to
// hicolor/512x512/apps. True when anything changed: the icons are then drawn
// again (omarchy-theme-set-icons).
bool sync(const std::string &config_home, const std::string &data_home, const std::string &omarchy_path = {});

} // namespace flo::omarchy_icons
