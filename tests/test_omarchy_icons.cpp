// Flo's templates for Omarchy's icon sets (core/omarchy_icons.h), in a
// fixture config and data home.
#include "harness.h"

#include "core/fsutil.h"
#include "core/omarchy_icons.h"

#include <sys/stat.h>
#include <unistd.h>

using namespace flo;
using namespace flo_test;

namespace {

bool is_file(const std::string &p) {
    struct stat st {};
    return ::lstat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

} // namespace

TEST(omarchy_icons_templates_draw_every_role_they_use) {
    CHECK(omarchy_icons::templates().size() == 2);
    for (const auto &t : omarchy_icons::templates()) {
        CHECK(t.svg.find(omarchy_icons::kMarker) != std::string::npos);
        CHECK(t.svg.find("{{ icon_main }}") != std::string::npos);
        CHECK(t.svg.find("<svg") == 0 && t.svg.find("</svg>") != std::string::npos);
        // Only the roles omarchy-theme-icon-palette prints.
        for (size_t at = t.svg.find("{{"); at != std::string::npos; at = t.svg.find("{{", at + 2)) {
            const std::string role = t.svg.substr(at + 3, t.svg.find(" }}", at) - at - 3);
            CHECK(role == "icon_main" || role == "icon_main_end" || role == "icon_mark" || role == "icon_paper" ||
                  role == "icon_shadow" || role == "icon_ink" || role == "icon_body" || role == "icon_edge");
        }
    }
    CHECK(omarchy_icons::packaged_icon().find("<svg") == 0);
}

TEST(omarchy_icons_sync_writes_updates_and_keeps_the_users_own) {
    const std::string root = private_dir("omarchy-icons");
    const std::string config = root + "/config", data = root + "/data";
    const std::string paper = config + "/omarchy/icons/papercraft/flo.svg.tpl";
    const std::string arcade = config + "/omarchy/icons/arcade/flo.svg.tpl";

    CHECK(omarchy_icons::sync(config, data));
    CHECK_EQ(read_file(paper), omarchy_icons::templates()[0].svg);
    CHECK_EQ(read_file(arcade), omarchy_icons::templates()[1].svg);
    CHECK(!omarchy_icons::sync(config, data)); // nothing left to do

    // An old template of Flo's is brought up to date; the user's drawing stays.
    CHECK(atomic_write_file(paper, "<svg>\n  <!-- flo-icon: old -->\n</svg>\n", 0644));
    CHECK(atomic_write_file(arcade, "<svg><!-- mine --></svg>\n", 0644));
    CHECK(omarchy_icons::sync(config, data));
    CHECK_EQ(read_file(paper), omarchy_icons::templates()[0].svg);
    CHECK_EQ(read_file(arcade), std::string("<svg><!-- mine --></svg>\n"));
}

TEST(omarchy_icons_of_the_package_need_nothing_in_the_config) {
    const std::string root = private_dir("omarchy-icons-package");
    const std::string config = root + "/config", omarchy = root + "/omarchy", home = root + "/home";
    const std::string current = home + "/.local/state/omarchy/current";
    CHECK(make_dirs(omarchy + "/icons/papercraft", 0755) && make_dirs(omarchy + "/icons/original", 0755) &&
          make_dirs(current + "/icons", 0755));
    CHECK(!omarchy_icons::missing_drawing(omarchy, home)); // no template there
    write_file(omarchy + "/icons/papercraft/flo.svg.tpl", omarchy_icons::templates()[0].svg);

    // Only the set Omarchy doesn't have yet is written for the user.
    CHECK(omarchy_icons::sync(config, root + "/data", omarchy));
    CHECK(!is_file(config + "/omarchy/icons/papercraft/flo.svg.tpl"));
    CHECK(is_file(config + "/omarchy/icons/arcade/flo.svg.tpl"));

    CHECK(omarchy_icons::missing_drawing(omarchy, home)); // Papercraft is the default
    CHECK(!omarchy_icons::missing_drawing("", home));
    write_file(current + "/icons.name", "original\n");
    CHECK(!omarchy_icons::missing_drawing(omarchy, home));
    CHECK(atomic_write_file(current + "/icons.name", "papercraft\n", 0644));
    CHECK(omarchy_icons::missing_drawing(omarchy, home));
    write_file(current + "/icons/flo.svg", "<svg/>");
    CHECK(!omarchy_icons::missing_drawing(omarchy, home));
}

TEST(omarchy_icons_sync_moves_only_flos_packaged_icon) {
    const std::string root = private_dir("omarchy-icons-data");
    const std::string config = root + "/config", data = root + "/data";
    const std::string apps = data + "/icons/hicolor/scalable/apps";
    const std::string aside = data + "/icons/hicolor/512x512/apps/flo.svg";
    CHECK(make_dirs(apps, 0755));

    // A drawing of the user's own at the name stays where it is.
    write_file(apps + "/flo.svg", "<svg>mine</svg>");
    omarchy_icons::sync(config, data);
    CHECK(is_file(apps + "/flo.svg") && !is_file(aside));
    CHECK_EQ(read_file(apps + "/flo.svg"), std::string("<svg>mine</svg>"));

    // Flo's own packaged icon moves to 512x512, where it is a fallback.
    CHECK(::unlink((apps + "/flo.svg").c_str()) == 0);
    write_file(apps + "/flo.svg", omarchy_icons::packaged_icon());
    CHECK(omarchy_icons::sync(config, data));
    CHECK(!is_file(apps + "/flo.svg"));
    CHECK_EQ(read_file(aside), omarchy_icons::packaged_icon());

    // Never over a file already in 512x512.
    write_file(apps + "/flo.svg", omarchy_icons::packaged_icon());
    CHECK(!omarchy_icons::sync(config, data));
    CHECK(is_file(apps + "/flo.svg"));
}
