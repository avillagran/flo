// CHANGELOG.md, as Preferences shows it.
#include "harness.h"

#include "core/changelog.h"
#include "core/updater.h"

using namespace flo;

TEST(changelog_parses_versions_sections_and_entries) {
    const auto v = changelog::parse("# Changelog\n\n- not an entry\n\n## 1.2.0 - 2026-12-26\n\n### New\n- One\n"
                                    "- Two that\n  goes on\n\nloose text\n### Fixed\n- Three\r\n## 1.1.0\n### New\n- Four");
    CHECK_EQ(v.size(), size_t(2));
    CHECK_EQ(v[0].number, "1.2.0");
    CHECK_EQ(v[0].sections.size(), size_t(2));
    CHECK_EQ(v[0].sections[0].entries.size(), size_t(2));
    CHECK_EQ(v[0].sections[0].entries[1], "Two that goes on");
    CHECK_EQ(v[0].sections[1].title, "Fixed");
    CHECK_EQ(v[0].sections[1].entries[0], "Three");
    const std::tm *day = std::localtime(&v[0].date);
    CHECK(day && day->tm_year == 126 && day->tm_mon == 11 && day->tm_mday == 26);
    CHECK_EQ(v[1].number, "1.1.0");
    CHECK_EQ(v[1].date, std::time_t(0));
    CHECK_EQ(v[1].sections[0].entries[0], "Four");
    CHECK(changelog::parse("").empty());
}

// A release without its notes, or with a section Flo can't translate, stops here.
TEST(changelog_has_this_version_first) {
    const auto all = changelog::versions();
    CHECK(!all.empty());
    if (all.empty())
        return;
    CHECK_EQ(all.front().number, std::string(FLO_VERSION));
    for (size_t i = 0; i < all.size(); ++i) {
        CHECK(all[i].date > 0);
        CHECK(!all[i].sections.empty());
        if (i)
            CHECK(updater::compare_versions(all[i - 1].number, all[i].number) > 0);
        for (const auto &s : all[i].sections) {
            CHECK(s.title == "New" || s.title == "Improved" || s.title == "Fixed");
            CHECK(!s.entries.empty());
        }
    }
}
