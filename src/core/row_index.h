// Finds listing rows by path or name without building every row's path.
#pragma once

#include "core/entry.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace flo {

// The row whose full path is `path`, or -1. A row's path is its name when
// that is absolute (Recents, Starred), else `base` joined with its name.
// Allocates nothing; O(rows).
int find_row_by_path(const std::vector<Entry> &entries, const std::string &base, const std::string &path);
// The row with this name, or with this last path component. O(rows).
int find_row_by_name(const std::vector<Entry> &entries, std::string_view name);

// Many lookups over one listing: O(rows + lookups) instead of O(rows x
// lookups). Few lookups scan instead of building the table. It keeps views
// into `entries`: use it on the spot, before the rows move, are sorted or
// are replaced. With duplicate names the first row wins, as in a scan.
class RowIndex {
public:
    RowIndex(const std::vector<Entry> &entries, const std::string &base, std::size_t lookups);
    int path(const std::string &path) const;
    int name(std::string_view name) const;

private:
    const std::vector<Entry> &entries_;
    std::string base_;
    bool hashed_ = false;
    bool nested_ = false; // some name holds a folder ("sub/file")
    std::unordered_map<std::string_view, int> rows_; // by Entry::name
};

} // namespace flo
