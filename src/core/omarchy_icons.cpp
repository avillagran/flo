#include "core/omarchy_icons.h"

#include "core/fsutil.h"
#include "core/xdg.h"

#include <algorithm>
#include <cstdio>
#include <sys/stat.h>

namespace flo::omarchy_icons {

const char *const kMarker = "<!-- flo-icon:";

bool available() { return !xdg::find_program("omarchy-theme-set-icons").empty(); }

namespace {

enum class Kind { Missing, File, Other };

Kind kind_of(const std::string &path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0)
        return Kind::Missing;
    return S_ISREG(st.st_mode) ? Kind::File : Kind::Other;
}

bool read(const std::string &path, std::string &out) { return read_file_capped(path, 1 << 20, out, false); }

std::string built_in(const std::string &omarchy_path, const std::string &set) {
    return omarchy_path + "/icons/" + set + "/flo.svg.tpl";
}

} // namespace

bool missing_drawing(const std::string &omarchy_path, const std::string &home) {
    // Where Omarchy keeps them, whatever XDG_STATE_HOME says.
    const std::string current = home + "/.local/state/omarchy/current";
    std::string set;
    read(current + "/icons.name", set);
    set.erase(std::min(set.find('\n'), set.size()));
    if (set.empty())
        set = "papercraft";
    return !omarchy_path.empty() && set.find('/') == std::string::npos &&
           kind_of(built_in(omarchy_path, set)) == Kind::File && kind_of(current + "/icons/flo.svg") == Kind::Missing;
}

bool sync(const std::string &config_home, const std::string &data_home, const std::string &omarchy_path) {
    bool changed = false;
    for (const Template &t : templates()) {
        if (!omarchy_path.empty() && kind_of(built_in(omarchy_path, t.set)) == Kind::File)
            continue;
        const std::string dir = config_home + "/omarchy/icons/" + t.set;
        const std::string file = dir + "/flo.svg.tpl";
        const Kind k = kind_of(file);
        std::string now;
        // A link (a set kept in a dotfiles repository) or a drawing without
        // the marker is the user's.
        if (k == Kind::Other || (k == Kind::File && (!read(file, now) || now.find(kMarker) == std::string::npos ||
                                                      now == t.svg)))
            continue;
        if (make_dirs(dir, 0755) && atomic_write_file(file, t.svg, 0644))
            changed = true;
    }
    // Flo's packaged icon, installed in ~/.local, would hide Omarchy's
    // drawing: it moves to 512x512, never over a file already there.
    const std::string apps = data_home + "/icons/hicolor";
    const std::string icon = apps + "/scalable/apps/flo.svg", aside = apps + "/512x512/apps/flo.svg";
    std::string current;
    if (kind_of(icon) == Kind::File && read(icon, current) && current == packaged_icon() &&
        kind_of(aside) == Kind::Missing && make_dirs(path_dirname(aside), 0755) &&
        std::rename(icon.c_str(), aside.c_str()) == 0)
        changed = true;
    return changed;
}

} // namespace flo::omarchy_icons
