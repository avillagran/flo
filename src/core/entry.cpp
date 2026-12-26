#include "core/entry.h"
#include "core/fsutil.h"
#include "core/natural_sort.h"
#include "platform/platform.h"

#include <algorithm>
#include <cstring>
#include <string_view>
#include <unordered_map>

#include <fcntl.h>
#include <gio/gio.h>
#include <sys/stat.h>
#include <unistd.h>

namespace flo {

namespace {

inline unsigned char ascii_lower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + 32) : c;
}

inline bool iequals_lit(std::string_view s, const char *lit, std::size_t n) {
    if (s.size() != n)
        return false;
    for (std::size_t i = 0; i < n; ++i)
        if (ascii_lower(static_cast<unsigned char>(s[i])) != static_cast<unsigned char>(lit[i]))
            return false;
    return true;
}

inline bool istarts_with_lit(std::string_view s, const char *lit, std::size_t n) {
    if (s.size() < n)
        return false;
    for (std::size_t i = 0; i < n; ++i)
        if (ascii_lower(static_cast<unsigned char>(s[i])) != static_cast<unsigned char>(lit[i]))
            return false;
    return true;
}

// Names without a dot that shared-mime-info may know: a superset of its rules,
// which ignores case. Any other such name can only be told by its content, and
// asking GIO for it means a scan of every glob under a global lock.
bool is_special_dotless_mime(std::string_view base) {
    if (base.empty())
        return false;
    const char back = base.back();
    if (back == '~' || back == '%' || back == '#')
        return true;
    if (base.size() >= 2 && base[base.size() - 2] == ',' && back == 'v')
        return true;
    if (istarts_with_lit(base, "readme", 6))
        return true;
    static constexpr const char *kExact[] = {
        "makefile", "gnumakefile", "dockerfile", "cmakelists", "sconstruct", "sconscript", "meson",
        "authors", "changelog", "copying", "credits", "install", "core", "cacerts", "dicomdir", "rmail",
        "uapi16manifest"};
    for (const char *s : kExact)
        if (iequals_lit(base, s, std::strlen(s)))
            return true;
    return false;
}

// Zero-allocation extension view matching Entry::extension() semantics.
std::string_view extension_view(const Entry &e) {
    if (e.is_dir)
        return {};
    std::string_view base(e.name);
    while (base.size() > 1 && base.back() == '/')
        base.remove_suffix(1);
    const std::size_t slash = base.rfind('/');
    if (slash != std::string_view::npos)
        base.remove_prefix(slash + 1);
    std::size_t dot = base.rfind('.');
    if (dot == std::string_view::npos || dot == 0)
        return {};
    if (dot > 4 && iequals_lit(base.substr(dot - 4, 4), ".tar", 4))
        dot -= 4;
    return base.substr(dot + 1);
}

// Alphabetical rank of kind_name(k):
//   Archive(0), Audio(1), Folder(2), Image(3), Other(4), Pdf(5), Text(6), Video(7)
inline uint8_t kind_sort_rank(Kind k) {
    switch (k) {
    case Kind::Archive: return 0;
    case Kind::Audio:   return 1;
    case Kind::Folder:  return 2;
    case Kind::Image:   return 3;
    case Kind::Other:   return 4;
    case Kind::Pdf:     return 5;
    case Kind::Text:    return 6;
    case Kind::Video:   return 7;
    }
    return 4;
}

// Names whose MIME type in shared-mime-info depends on the stem, not only on
// the extension (e.g. CMakeLists.txt, Makefile.*, thumbs.db, pom.xml).
bool is_special_mime_stem(std::string_view stem) {
    if (stem.size() == 3 && stem[0] >= '0' && stem[0] <= '9' && stem[1] >= '0' && stem[1] <= '9' && stem[2] >= '0' &&
        stem[2] <= '9')
        return true; // [0-9][0-9][0-9].vdr
    static constexpr const char *kSpecial[] = {
        "cmakelists", "cmakecache", "meson", "meson_options", "todo", "pom", "settings", "makefile",
        "dockerfile", "sconscript", "thumbs", "ehthumbs", "ehthumbs_vista", "image", "video",
        "tvthumb", "musicthumbs", "perf", "gmon", "cachegrind", "callgrind", "winmail", "project",
        "uapi16manifest"};
    for (const char *s : kSpecial)
        if (iequals_lit(stem, s, std::strlen(s)))
            return true;
    return false;
}

struct CachedMime {
    const char *mime;
    bool uncertain;
};

} // namespace

const char *kind_name(Kind k) {
    switch (k) {
    case Kind::Folder: return "folder";
    case Kind::Pdf: return "pdf";
    case Kind::Image: return "image";
    case Kind::Video: return "video";
    case Kind::Audio: return "audio";
    case Kind::Text: return "text";
    case Kind::Archive: return "archive";
    case Kind::Other: break;
    }
    return "other";
}

static bool starts_with(const char *s, const char *prefix) {
    return std::strncmp(s, prefix, std::strlen(prefix)) == 0;
}

Kind kind_for_mime(const char *mime) {
    if (!mime)
        return Kind::Other;
    if (!std::strcmp(mime, "inode/directory")) return Kind::Folder;
    if (!std::strcmp(mime, "application/pdf")) return Kind::Pdf;
    if (starts_with(mime, "image/")) return Kind::Image;
    if (starts_with(mime, "video/")) return Kind::Video;
    if (starts_with(mime, "audio/")) return Kind::Audio;
    static const char *const text[] = {"application/json", "application/x-shellscript", "application/toml",
                                       "application/xml", "application/x-yaml"};
    if (starts_with(mime, "text/"))
        return Kind::Text;
    for (const char *t : text)
        if (!std::strcmp(mime, t))
            return Kind::Text;
    static const char *const archives[] = {
        "application/zip", "application/x-tar", "application/gzip", "application/x-xz", "application/zstd",
        "application/x-7z-compressed", "application/x-compressed-tar", "application/x-zstd-compressed-tar",
        "application/vnd.rar", "application/x-iso9660-image", "application/x-bzip2-compressed-tar",
        "application/x-xz-compressed-tar"};
    for (const char *a : archives)
        if (!std::strcmp(mime, a))
            return Kind::Archive;
    return Kind::Other;
}

const char *sort_mode_name(SortMode m) {
    switch (m) {
    case SortMode::Name: return "name";
    case SortMode::Kind: return "kind";
    case SortMode::Newest: return "modified";
    case SortMode::Oldest: return "oldest";
    case SortMode::Size: return "size";
    case SortMode::NameDesc: return "name-desc";
    case SortMode::KindDesc: return "kind-desc";
    case SortMode::SizeAsc: return "size-asc";
    }
    return "name";
}

bool parse_sort_mode(const std::string &s, SortMode &out) {
    if (s == "name") out = SortMode::Name;
    else if (s == "kind") out = SortMode::Kind;
    else if (s == "modified" || s == "newest") out = SortMode::Newest;
    else if (s == "oldest") out = SortMode::Oldest;
    else if (s == "size") out = SortMode::Size;
    else if (s == "name-desc") out = SortMode::NameDesc;
    else if (s == "kind-desc") out = SortMode::KindDesc;
    else if (s == "size-asc") out = SortMode::SizeAsc;
    else return false;
    return true;
}

std::string Entry::extension() const {
    if (is_dir)
        return {};
    const std::string base = path_basename(name);
    const std::size_t dot = extension_start(base, false);
    if (dot == std::string::npos)
        return {};
    std::string ext = base.substr(dot + 1);
    for (char &c : ext)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 32);
    return ext;
}

const char *mime_for_name_sv(std::string_view name, bool *uncertain) {
    // Fast path: cache single-extension names per thread and short-circuit
    // ordinary dotless names so listing large folders avoids repeating
    // g_content_type_guess(), GLib allocations and global xdgmime lock contention.
    std::string_view base(name);
    const std::size_t slash = base.rfind('/');
    if (slash != std::string_view::npos)
        base.remove_prefix(slash + 1);
    const std::size_t dot = base.rfind('.');
    if (dot == std::string_view::npos) {
        if (!is_special_dotless_mime(base)) {
            if (uncertain)
                *uncertain = true;
            return g_intern_static_string("application/octet-stream");
        }
    } else if (dot > 0 && base.find('.') == dot) {
        const std::string_view ext = base.substr(dot + 1);
        const std::string_view stem = base.substr(0, dot);
        if (ext.size() >= 1 && ext.size() <= 8 && !is_special_mime_stem(stem)) {
            char key_buf[12];
            bool simple = true;
            for (std::size_t i = 0; i < ext.size(); ++i) {
                const unsigned char c = static_cast<unsigned char>(ext[i]);
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
                    simple = false;
                    break;
                }
                key_buf[i] = static_cast<char>(ascii_lower(c));
            }
            if (simple) {
                thread_local std::unordered_map<std::string, CachedMime> cache;
                std::string key(key_buf, ext.size());
                auto it = cache.find(key);
                if (it != cache.end()) {
                    if (uncertain)
                        *uncertain = it->second.uncertain;
                    return it->second.mime;
                }
                gboolean unsure = FALSE;
                std::string probe = "f." + key;
                gchar *type = g_content_type_guess(probe.c_str(), nullptr, 0, &unsure);
                const char *mime = platform::mime_from_content_type(type);
                const char *interned = mime ? mime : g_intern_static_string("application/octet-stream");
                g_free(type);
                if (cache.size() >= 512)
                    cache.clear();
                cache.emplace(std::move(key), CachedMime{interned, unsure != FALSE});
                if (uncertain)
                    *uncertain = unsure != FALSE;
                return interned;
            }
        }
    }
    std::string owned(name);
    gboolean unsure = FALSE;
    gchar *type = g_content_type_guess(owned.c_str(), nullptr, 0, &unsure);
    const char *mime = platform::mime_from_content_type(type);
    const char *interned = mime ? mime : g_intern_static_string("application/octet-stream");
    g_free(type);
    if (uncertain)
        *uncertain = unsure != FALSE;
    return interned;
}

const char *mime_for_name(const std::string &name, bool *uncertain) {
    return mime_for_name_sv(std::string_view(name), uncertain);
}

const char *mime_for_file(int dirfd, const char *name, std::size_t name_len, const struct stat &st, bool sniff) {
    if (S_ISDIR(st.st_mode))
        return g_intern_static_string("inode/directory");
    if (!S_ISREG(st.st_mode)) {
        if (S_ISCHR(st.st_mode)) return g_intern_static_string("inode/chardevice");
        if (S_ISBLK(st.st_mode)) return g_intern_static_string("inode/blockdevice");
        if (S_ISFIFO(st.st_mode)) return g_intern_static_string("inode/fifo");
        if (S_ISSOCK(st.st_mode)) return g_intern_static_string("inode/socket");
        return g_intern_static_string("application/octet-stream");
    }
    bool uncertain = false;
    const char *by_name = mime_for_name_sv(std::string_view(name, name_len), &uncertain);
    if (st.st_size == 0)
        return std::strcmp(by_name, "application/octet-stream") == 0 ? g_intern_static_string("application/x-zerosize")
                                                                     : by_name;
    if (!uncertain || !sniff)
        return by_name;
    // Unknown by name (no or an unknown extension): look at the first bytes,
    // without following links and without blocking on a FIFO swapped in.
    const int fd = ::openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY);
    if (fd < 0)
        return by_name;
    unsigned char buf[1024];
    struct stat check;
    ssize_t n = -1;
    if (::fstat(fd, &check) == 0 && S_ISREG(check.st_mode))
        n = ::read(fd, buf, sizeof buf);
    ::close(fd);
    if (n <= 0)
        return by_name;
    gboolean unsure = FALSE;
    gchar *type = g_content_type_guess(name, buf, static_cast<gsize>(n), &unsure);
    const char *mime = platform::mime_from_content_type(type);
    const char *interned = mime ? mime : by_name;
    g_free(type);
    return interned;
}

const char *mime_for_file(int dirfd, const std::string &name, const struct stat &st, bool sniff) {
    return mime_for_file(dirfd, name.c_str(), name.size(), st, sniff);
}

bool stat_entry(int dirfd, const char *name, std::size_t name_len, Entry &e, const EntryOptions &opt) {
    struct stat st;
    if (::fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
        return false;
    e.name.assign(name, name_len);
    e.mode = st.st_mode;
    e.hidden = name_len > 0 && name[0] == '.';
    e.is_link = S_ISLNK(st.st_mode);
    struct stat target = st;
    if (e.is_link) {
        char buf[4096];
        const ssize_t n = ::readlinkat(dirfd, name, buf, sizeof buf - 1);
        if (n >= 0)
            e.link_target.assign(buf, static_cast<std::size_t>(n));
        if (::fstatat(dirfd, name, &target, 0) != 0) {
            e.broken_link = true;
            target = st;
        }
    }
    e.is_dir = S_ISDIR(target.st_mode);
    e.size = e.is_dir ? 0 : static_cast<int64_t>(target.st_size);
    e.mtime_ns = timespec_ns(platform::stat_mtim(target));
    if (e.broken_link)
        e.mime = g_intern_static_string("inode/symlink");
    else
        e.mime = mime_for_file(dirfd, name, name_len, target, opt.sniff && !e.is_link);
    e.kind = kind_for_mime(e.mime);
    return true;
}

bool stat_entry(int dirfd, const std::string &name, Entry &e, const EntryOptions &opt) {
    return stat_entry(dirfd, name.c_str(), name.size(), e, opt);
}

bool stat_path(const std::string &path, Entry &e, const EntryOptions &opt) {
    const std::string clean = clean_path(path);
    if (clean == "/") {
        struct stat st{};
        if (::lstat("/", &st) != 0)
            return false;
        e = Entry{};
        e.name = "/";
        e.mode = st.st_mode;
        e.is_dir = S_ISDIR(st.st_mode);
        e.mtime_ns = timespec_ns(platform::stat_mtim(st));
        e.mime = g_intern_static_string("inode/directory");
        e.kind = Kind::Folder;
        return true;
    }
    const std::string dir = path_dirname(clean);
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return false;
    const std::string base = path_basename(clean);
    const bool ok = stat_entry(fd, base.c_str(), base.size(), e, opt);
    ::close(fd);
    return ok;
}

bool entry_less(const Entry &a, const Entry &b, SortMode mode) {
    // Folders first in every order, as everywhere else on the desktop.
    if (a.is_dir != b.is_dir)
        return a.is_dir;
    switch (mode) {
    case SortMode::Newest:
        if (a.mtime_ns != b.mtime_ns)
            return a.mtime_ns > b.mtime_ns;
        break;
    case SortMode::Oldest:
        if (a.mtime_ns != b.mtime_ns)
            return a.mtime_ns < b.mtime_ns;
        break;
    case SortMode::Size:
    case SortMode::SizeAsc:
        // Biggest (or smallest) first; folders have no size of their own
        // and stay by name.
        if (!a.is_dir && a.size != b.size)
            return mode == SortMode::Size ? a.size > b.size : a.size < b.size;
        break;
    case SortMode::Kind:
    case SortMode::KindDesc:
        // Files reverses the type order only; names stay A→Z within a type.
        if (!a.is_dir) {
            const bool desc = mode == SortMode::KindDesc;
            if (a.kind != b.kind)
                return (kind_sort_rank(a.kind) < kind_sort_rank(b.kind)) != desc;
            const std::string_view ea = extension_view(a), eb = extension_view(b);
            const int ec = natural_compare_ci(ea, eb);
            if (ec != 0)
                return (ec < 0) != desc;
        }
        break;
    case SortMode::NameDesc:
        return natural_compare(b.name, a.name) < 0;
    case SortMode::Name:
        break;
    }
    return natural_compare(a.name, b.name) < 0;
}

void sort_entries_from(std::vector<Entry> &entries, std::size_t sorted, SortMode mode) {
    const auto less = [mode](const Entry &a, const Entry &b) { return entry_less(a, b, mode); };
    const auto tail = entries.begin() + static_cast<std::ptrdiff_t>(std::min(sorted, entries.size()));
    std::stable_sort(tail, entries.end(), less);
    if (tail != entries.begin())
        std::inplace_merge(entries.begin(), tail, entries.end(), less);
}

void sort_entries(std::vector<Entry> &entries, SortMode mode) { sort_entries_from(entries, 0, mode); }

} // namespace flo
