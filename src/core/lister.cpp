#include "core/lister.h"
#include "core/fsutil.h"
#include "core/natural_sort.h"
#include "platform/platform.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace flo {

std::string Listing::path_of(std::size_t i) const {
    if (i >= entries.size())
        return {};
    // Recents carry full paths (they span folders).
    const std::string &n = entries[i].name;
    return !n.empty() && n[0] == '/' ? n : path_join(folder, n);
}

static std::string error_text(int err) {
    switch (err) {
    case ENOENT: return "This folder no longer exists.";
    case EACCES:
    case EPERM: return "You don't have permission to open this folder.";
    case ENOTDIR: return "This is not a folder.";
    default: return std::string("Couldn't open this folder: ") + std::strerror(err);
    }
}

// FUSE (GVfs, sshfs), NFS and SMB: reading file heads would crawl.
static bool remote_fd(int fd) { return platform::is_remote_fd(fd); }

namespace {

using ProgressFn = std::function<void(Listing &&)>;

// Big folders on an SSD are read by a few threads: the time goes in one
// fstatat() per file, which the kernel answers in parallel. Below this many
// entries starting the threads costs more than they save.
constexpr std::size_t kThreadedEntries = 1024;
constexpr unsigned kListThreads = 4;
constexpr std::size_t kChunk = 256;

// The names of a folder, one after another in a single buffer.
struct NameSlab {
    std::vector<char> chars;
    std::vector<std::pair<std::size_t, std::size_t>> at; // offset, length
};

Listing list_folder_impl(const std::string &folder, const ListOptions &opt, const CancelToken *cancel,
                         const ProgressFn &progress) {
    using clock = std::chrono::steady_clock;
    Listing out;
    out.folder = clean_path(folder);
    out.sort = opt.sort;
    const int fd = ::open(out.folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        out.error_code = errno;
        out.error = error_text(errno);
        return out;
    }
    platform::DirScanner scanner(fd); // owns fd, open until the end
    const bool remote = remote_fd(fd);
    const bool sniff = opt.sniff && !remote;
    // Sniffing reads a file head; a huge folder of extensionless files
    // shouldn't turn into thousands of reads.
    std::atomic<int> sniff_budget{2000};
    const auto stopped = [&] { return cancel && cancel->cancelled(); };
    auto next_progress = clock::now() + std::chrono::milliseconds(opt.first_progress_ms);
    std::size_t sorted = 0; // entries already in order, from the last snapshot

    const auto read_entry = [&](const char *name, std::size_t len, Entry &e) {
        EntryOptions eopt;
        eopt.sniff = sniff && sniff_budget.load(std::memory_order_relaxed) > 0;
        if (!stat_entry(fd, name, len, e, eopt))
            return false; // vanished between listing and stat
        if (eopt.sniff && e.kind == Kind::Other)
            sniff_budget.fetch_sub(1, std::memory_order_relaxed);
        return true;
    };
    const auto snapshot = [&] {
        sort_entries_from(out.entries, sorted, opt.sort);
        sorted = out.entries.size();
        Listing snap;
        snap.folder = out.folder;
        snap.entries = out.entries;
        snap.complete = false;
        snap.sort = opt.sort;
        progress(std::move(snap));
        next_progress = clock::now() + std::chrono::milliseconds(opt.progress_interval_ms);
    };
    const auto read_one = [&](const char *name, std::size_t len) {
        Entry e;
        if (!read_entry(name, len, e))
            return;
        out.entries.push_back(std::move(e));
        if (progress && (out.entries.size() & 63) == 0 && clock::now() >= next_progress)
            snapshot();
    };

    // Only the first names are held back, to tell a big folder from a small
    // one; a slow or remote folder shows its rows as they are read.
    NameSlab names;
    const char *n = nullptr;
    std::size_t len = 0;
    unsigned char type = 0;
    bool more = true;
    const auto collect = [&](std::size_t limit) {
        while (names.at.size() < limit && !stopped() && (more = scanner.next(n, len, type))) {
            if (!opt.show_hidden && n[0] == '.')
                continue;
            names.at.emplace_back(names.chars.size(), len);
            names.chars.insert(names.chars.end(), n, n + len + 1);
        }
    };
    if (!remote)
        collect(kThreadedEntries);
    unsigned threads = 1;
    if (names.at.size() >= kThreadedEntries) {
        if (opt.threads > 0)
            threads = opt.threads;
        else if (platform::storage_kind(out.folder) == platform::StorageKind::SolidState)
            threads = std::min(kListThreads, std::max(1u, std::thread::hardware_concurrency()));
        if (threads > 1)
            collect(std::numeric_limits<std::size_t>::max());
    }

    const std::size_t total = names.at.size();
    out.entries.reserve(std::max<std::size_t>(total, 256));
    if (threads <= 1) {
        for (std::size_t i = 0; i < total && !stopped(); ++i)
            read_one(names.chars.data() + names.at[i].first, names.at[i].second);
        while (more && !stopped() && (more = scanner.next(n, len, type)))
            if (opt.show_hidden || n[0] != '.')
                read_one(n, len);
        sort_entries_from(out.entries, sorted, opt.sort);
        return out;
    }

    // Each round runs until every name is read or a snapshot is due.
    std::vector<char> valid(total);
    for (std::size_t from = 0; from < total && !stopped();) {
        const std::size_t base = out.entries.size();
        out.entries.resize(base + (total - from));
        std::atomic<std::size_t> cursor{from};
        const auto work = [&] {
            // A chunk taken is always finished, so what is read has no holes.
            do {
                const std::size_t a = cursor.fetch_add(kChunk, std::memory_order_relaxed);
                for (std::size_t i = a; i < std::min(total, a + kChunk); ++i)
                    valid[i] = read_entry(names.chars.data() + names.at[i].first, names.at[i].second,
                                          out.entries[base + (i - from)]);
                if (a >= total)
                    break;
            } while (!stopped() && !(progress && clock::now() >= next_progress));
        };
        std::vector<std::thread> pool;
        pool.reserve(threads);
        while (pool.size() + 1 < threads)
            pool.emplace_back(work);
        work();
        for (std::thread &t : pool)
            t.join();
        const std::size_t to = std::min(total, cursor.load());
        std::size_t kept = base;
        for (std::size_t i = from; i < to; ++i)
            if (valid[i]) {
                Entry &e = out.entries[base + (i - from)];
                if (&e != &out.entries[kept])
                    out.entries[kept] = std::move(e);
                ++kept;
            }
        out.entries.resize(kept);
        from = to;
        if (progress && from < total && !stopped())
            snapshot();
    }
    sort_entries_from(out.entries, sorted, opt.sort);
    return out;
}

} // namespace

Listing list_folder(const std::string &folder, const ListOptions &opt, const CancelToken *cancel,
                    const std::function<void(const Listing &)> &progress) {
    if (!progress)
        return list_folder_impl(folder, opt, cancel, {});
    return list_folder_impl(folder, opt, cancel, [&](Listing &&snap) { progress(snap); });
}

int count_items(const std::string &folder, bool show_hidden) {
    const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    platform::DirScanner scanner(fd, true);
    int count = 0;
    const char *n = nullptr;
    std::size_t nlen = 0;
    unsigned char dtype = 0;
    while (scanner.next(n, nlen, dtype)) {
        if (!show_hidden && n[0] == '.')
            continue;
        ++count;
    }
    return count;
}

bool is_peek_picture(const char *name) {
    const char *dot = std::strrchr(name, '.');
    if (!dot || dot == name || !dot[1] || std::strlen(dot + 1) > 4)
        return false;
    char ext[5] = {0, 0, 0, 0, 0};
    for (int i = 0; dot[1 + i]; ++i)
        ext[i] = char(dot[1 + i] >= 'A' && dot[1 + i] <= 'Z' ? dot[1 + i] + 32 : dot[1 + i]);
    for (const char *p : {"jpg", "jpeg", "png", "webp", "gif", "heic", "avif", "jxl"})
        if (std::strcmp(ext, p) == 0)
            return true;
    return false;
}

FolderSummary summarize_folder(const std::string &folder, bool show_hidden, int peek) {
    FolderSummary out;
    out.folder = folder;
    const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return out;
    if (peek > 0 && remote_fd(fd))
        peek = 0;
    // The first picture names in natural order, kept as we go, with a few
    // spare in case some turn out to be broken links or empty files.
    std::vector<std::string> first;
    const int keep = peek > 0 ? peek + 6 : 0;
    int count = 0;
    {
        platform::DirScanner scanner(fd, false);
        const char *n = nullptr;
        std::size_t nlen = 0;
        unsigned char dtype = 0;
        while (scanner.next(n, nlen, dtype)) {
            if (!show_hidden && n[0] == '.')
                continue;
            ++count;
            if (peek <= 0 || (dtype != DT_REG && dtype != DT_UNKNOWN && dtype != DT_LNK) ||
                !is_peek_picture(n))
                continue;
            std::string name(n, nlen);
            if (int(first.size()) == keep && !natural_less(name, first.back()))
                continue;
            auto at = std::upper_bound(first.begin(), first.end(), name, natural_less);
            first.insert(at, std::move(name));
            if (int(first.size()) > keep)
                first.pop_back();
        }
    }
    out.count = count;
    EntryOptions eopt;
    eopt.sniff = false;
    for (const auto &name : first) {
        if (int(out.peek.size()) == peek)
            break;
        Entry e;
        // Only regular files (a link to one is fine); a vanished name is skipped.
        if (stat_entry(fd, name.c_str(), name.size(), e, eopt) && !e.is_dir && !e.broken_link && e.size > 0)
            out.peek.push_back(std::move(e));
    }
    ::close(fd);
    return out;
}

std::string ListingCache::key(const std::string &folder, bool show_hidden, SortMode sort) {
    return folder + '\n' + (show_hidden ? "h" : "") + '\n' + sort_mode_name(sort);
}

static std::size_t weight(const CachedListing &l) {
    std::size_t n = l.entries.size();
    for (const auto &p : l.peeks)
        n += p.second.size();
    return n;
}

void ListingCache::erase(std::list<Item>::iterator it) {
    entries_ -= weight(it->listing);
    index_.erase(it->key);
    lru_.erase(it);
}

void ListingCache::put(const std::string &key, CachedListing &&l) {
    auto old = index_.find(key);
    if (old != index_.end())
        erase(old->second);
    const std::size_t w = weight(l);
    if (max_listings_ == 0 || w > max_entries_ / 2)
        return;
    lru_.push_front(Item{key, std::move(l)});
    index_[key] = lru_.begin();
    entries_ += w;
    while (!lru_.empty() && (lru_.size() > max_listings_ || entries_ > max_entries_))
        erase(std::prev(lru_.end()));
}

bool ListingCache::take(const std::string &key, CachedListing &out) {
    auto it = index_.find(key);
    if (it == index_.end())
        return false;
    auto item = it->second;
    entries_ -= weight(item->listing);
    out = std::move(item->listing);
    index_.erase(it);
    lru_.erase(item);
    return true;
}

void ListingCache::clear() {
    lru_.clear();
    index_.clear();
    entries_ = 0;
}

bool same_listing(const std::vector<Entry> &a, const std::vector<Entry> &b) {
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const Entry &x = a[i], &y = b[i];
        if (x.name != y.name || x.mtime_ns != y.mtime_ns || x.size != y.size || x.mode != y.mode ||
            x.is_dir != y.is_dir || x.link_target != y.link_target || x.mime != y.mime)
            return false;
    }
    return true;
}

Lister::Lister(EventQueue &queue) : poster_(queue.poster()) {}

Lister::~Lister() {
    list_cancel_.cancel();
    count_cancel_.cancel();
}

void Lister::cancel() {
    list_cancel_.cancel();
    list_exec_.clear();
    ++generation_;
}

uint64_t Lister::list(const std::string &folder, const ListOptions &options, Callback on_update) {
    cancel();
    list_cancel_ = CancelToken();
    const uint64_t gen = generation_;
    auto poster = poster_;
    auto token = list_cancel_;
    auto weak = alive_.weak();
    auto deliver = [poster, weak, gen, token, on_update](std::shared_ptr<Listing> l) {
        l->generation = gen;
        // A newer request cancels this token on the UI thread, so results
        // already queued for an overtaken listing are dropped there.
        poster.post([weak, token, on_update, l] {
            if (!weak.expired() && !token.cancelled())
                on_update(l);
        });
    };
    // Run each directory listing on its own detached thread so a slow or
    // sleeping external/Time Machine drive never blocks navigating elsewhere
    // or shutting down the window.
    std::thread([folder, options, token, deliver] {
        if (token.cancelled())
            return;
        Listing result = list_folder_impl(folder, options, &token, [&](Listing &&snap) {
            if (!token.cancelled())
                deliver(std::make_shared<Listing>(std::move(snap)));
        });
        if (!token.cancelled())
            deliver(std::make_shared<Listing>(std::move(result)));
    }).detach();
    return gen;
}

void Lister::cancel_counts() {
    count_cancel_.cancel();
    count_exec_.clear();
}

void Lister::count_items(std::vector<std::string> folders, bool show_hidden, CountCallback on_counts, int peek) {
    cancel_counts();
    count_cancel_ = CancelToken();
    auto token = count_cancel_;
    auto poster = poster_;
    auto weak = alive_.weak();
    count_exec_.run([folders = std::move(folders), show_hidden, token, poster, weak, on_counts, peek] {
        using clock = std::chrono::steady_clock;
        std::vector<FolderSummary> batch;
        auto flush = [&] {
            if (batch.empty() || token.cancelled())
                return;
            poster.post([weak, token, on_counts, b = std::move(batch)]() mutable {
                if (!weak.expired() && !token.cancelled())
                    on_counts(std::move(b));
            });
            batch.clear();
        };
        auto last = clock::now();
        for (const auto &f : folders) {
            if (token.cancelled())
                return;
            batch.push_back(summarize_folder(f, show_hidden, peek));
            if (clock::now() - last > std::chrono::milliseconds(40)) {
                flush();
                last = clock::now();
            }
        }
        flush();
    });
}

} // namespace flo
