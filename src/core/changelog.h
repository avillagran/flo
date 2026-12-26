// What is new in every version, from CHANGELOG.md (built into the binary, so
// it needs no network and always belongs to this Flo).
#pragma once

#include <ctime>
#include <string>
#include <string_view>
#include <vector>

namespace flo::changelog {

struct Section {
    std::string title; // "New", "Improved", "Fixed"
    std::vector<std::string> entries;
};

struct Version {
    std::string number;     // "0.0.8"
    std::time_t date = 0;   // noon of its day, local time; 0 when unknown
    std::vector<Section> sections;
};

/// CHANGELOG.md, newest version first.
std::vector<Version> versions();

/// The format: "## <number> - <YYYY-MM-DD>", "### <section>" and "- <entry>"
/// lines; an entry goes on in the indented lines after it. Anything else,
/// such as the introduction, is skipped.
std::vector<Version> parse(std::string_view text);

} // namespace flo::changelog
