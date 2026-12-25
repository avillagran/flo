#include "core/row_index.h"

namespace flo {

namespace {

// `path` inside `base` as an entry of that listing is named; false when the
// path can't be a relative row of it. Mirrors path_join().
bool relative_name(const std::string &base, const std::string &path, std::string_view &out) {
    std::string_view p(path);
    if (base.empty()) {
        out = p;
        return true;
    }
    if (p.size() <= base.size() || p.compare(0, base.size(), base) != 0)
        return false;
    p.remove_prefix(base.size());
    if (base.back() != '/') {
        if (p.front() != '/')
            return false;
        p.remove_prefix(1);
    }
    out = p;
    return true;
}

bool absolute(std::string_view name) { return !name.empty() && name.front() == '/'; }

} // namespace

int find_row_by_path(const std::vector<Entry> &entries, const std::string &base, const std::string &path) {
    if (path.empty())
        return -1;
    std::string_view rel;
    const bool relative = relative_name(base, path, rel) && !absolute(rel);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::string &n = entries[i].name;
        if ((relative && rel == n) || (absolute(n) && n == path))
            return static_cast<int>(i);
    }
    return -1;
}

int find_row_by_name(const std::vector<Entry> &entries, std::string_view name) {
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::string_view n(entries[i].name);
        if (n == name)
            return static_cast<int>(i);
        const std::size_t slash = n.rfind('/');
        if (slash != std::string_view::npos && n.substr(slash + 1) == name)
            return static_cast<int>(i);
    }
    return -1;
}

RowIndex::RowIndex(const std::vector<Entry> &entries, const std::string &base, std::size_t lookups)
    : entries_(entries), base_(base), hashed_(lookups > 8) {
    if (!hashed_)
        return;
    rows_.reserve(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        rows_.emplace(entries[i].name, static_cast<int>(i));
        nested_ = nested_ || entries[i].name.find('/') != std::string::npos;
    }
}

int RowIndex::path(const std::string &path) const {
    if (path.empty())
        return -1;
    if (!hashed_)
        return find_row_by_path(entries_, base_, path);
    int at = -1;
    std::string_view rel;
    if (relative_name(base_, path, rel) && !absolute(rel))
        if (auto it = rows_.find(rel); it != rows_.end())
            at = it->second;
    if (absolute(path))
        if (auto it = rows_.find(path); it != rows_.end() && (at < 0 || it->second < at))
            at = it->second;
    return at;
}

int RowIndex::name(std::string_view name) const {
    // Rows named "folder/file" also match by their last component.
    if (!hashed_ || nested_)
        return find_row_by_name(entries_, name);
    auto it = rows_.find(name);
    return it != rows_.end() ? it->second : -1;
}

} // namespace flo
