// Folder entries, their kinds and Folio's sort orders.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <sys/types.h>

namespace flo {

// An 8-byte nullable heap string for fields that are empty on almost every
// Entry (such as symlink targets), saving 24 bytes per Entry compared to
// std::string.
class CompactString {
public:
    CompactString() = default;
    ~CompactString() { delete[] ptr_; }
    CompactString(const CompactString &o) { assign(o.c_str(), o.size()); }
    CompactString(CompactString &&o) noexcept : ptr_(o.ptr_) { o.ptr_ = nullptr; }
    CompactString &operator=(const CompactString &o) {
        if (this != &o)
            assign(o.c_str(), o.size());
        return *this;
    }
    CompactString &operator=(CompactString &&o) noexcept {
        if (this != &o) {
            delete[] ptr_;
            ptr_ = o.ptr_;
            o.ptr_ = nullptr;
        }
        return *this;
    }
    CompactString &operator=(const std::string &s) {
        assign(s.data(), s.size());
        return *this;
    }
    CompactString &operator=(const char *s) {
        assign(s ? s : "", s ? std::strlen(s) : 0);
        return *this;
    }

    void clear() {
        delete[] ptr_;
        ptr_ = nullptr;
    }
    void assign(const char *s, std::size_t n) {
        delete[] ptr_;
        if (!s || n == 0) {
            ptr_ = nullptr;
            return;
        }
        ptr_ = new char[n + 1];
        std::memcpy(ptr_, s, n);
        ptr_[n] = '\0';
    }
    bool empty() const { return !ptr_ || ptr_[0] == '\0'; }
    const char *c_str() const { return ptr_ ? ptr_ : ""; }
    std::size_t size() const { return ptr_ ? std::strlen(ptr_) : 0; }
    operator std::string() const { return ptr_ ? std::string(ptr_) : std::string(); }

    bool operator==(const CompactString &o) const { return std::strcmp(c_str(), o.c_str()) == 0; }
    bool operator!=(const CompactString &o) const { return !(*this == o); }
    bool operator==(const char *s) const { return std::strcmp(c_str(), s ? s : "") == 0; }
    bool operator!=(const char *s) const { return !(*this == s); }
    bool operator==(const std::string &s) const { return s == c_str(); }
    bool operator!=(const std::string &s) const { return s != c_str(); }

private:
    char *ptr_ = nullptr;
};

// Folio's coarse kinds (FolderModel::kindForMime), used for icons and the
// "kind" sort.
enum class Kind : uint8_t { Folder, Pdf, Image, Video, Audio, Text, Archive, Other };
const char *kind_name(Kind k); // "folder", "pdf", "image", ...
Kind kind_for_mime(const char *mime);

// Folio's sort modes. "modified" is Folio's saved name for newest first.
// Files' sort criteria and directions: clicking the active column flips it
// (Name A→Z / Z→A, Kind, Newest / Oldest, Size biggest / smallest first).
enum class SortMode : uint8_t { Name, Kind, Newest, Oldest, Size, NameDesc, KindDesc, SizeAsc };
// "name", "kind", "modified", "oldest", "size", "name-desc", "kind-desc", "size-asc"
const char *sort_mode_name(SortMode m);
bool parse_sort_mode(const std::string &s, SortMode &out); // also accepts "newest"

struct Entry {
    std::string name;          // file name; for search results the path relative to the root
    CompactString link_target; // readlink() of a symlink, else empty (8 bytes)
    const char *mime = "";     // interned (g_intern_string), never freed
    int64_t size = 0;        // bytes (0 for folders)
    int64_t mtime_ns = 0;    // modification time, ns since the epoch
    uint32_t mode = 0;       // st_mode of the entry itself (lstat)
    int32_t item_count = -1; // folders: entries inside, -1 = not counted yet
    Kind kind = Kind::Other;
    bool is_dir = false;      // a folder, following symlinks
    bool is_link = false;
    bool broken_link = false; // a symlink whose target is missing
    bool hidden = false;      // name starts with '.'

    // The extension Folio sorts "kind" by, upper case ("TAR.GZ", "PNG").
    std::string extension() const;
};

struct EntryOptions {
    // Sniff the first bytes when the name doesn't tell the type (files
    // without a known extension). Off for remote filesystems.
    bool sniff = true;
};

// Fills `e` for `name` inside the directory open as `dirfd` (lstat, then stat
// for symlinks). Returns false when the entry vanished.
bool stat_entry(int dirfd, const char *name, std::size_t name_len, Entry &e, const EntryOptions &opt);
bool stat_entry(int dirfd, const std::string &name, Entry &e, const EntryOptions &opt);
// The same for an absolute path.
bool stat_path(const std::string &path, Entry &e, const EntryOptions &opt);

// Content type by name, and by content when uncertain and allowed. Interned.
const char *mime_for_name_sv(std::string_view name, bool *uncertain = nullptr);
const char *mime_for_name(const std::string &name, bool *uncertain = nullptr);
const char *mime_for_file(int dirfd, const char *name, std::size_t name_len, const struct stat &st, bool sniff);
const char *mime_for_file(int dirfd, const std::string &name, const struct stat &st, bool sniff);

// Folders first, then by `mode`, ties by natural name order (stable).
void sort_entries(std::vector<Entry> &entries, SortMode mode);
// The same when the first `sorted` entries are already in that order.
void sort_entries_from(std::vector<Entry> &entries, std::size_t sorted, SortMode mode);
bool entry_less(const Entry &a, const Entry &b, SortMode mode);

} // namespace flo
