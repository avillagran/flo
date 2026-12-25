#include "core/search.h"
#include "core/fsutil.h"
#include "core/name_filter.h"
#include "core/natural_sort.h"
#include "core/path_completion.h"
#include "core/process.h"
#include "core/xdg.h"
#include "platform/platform.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace flo {

namespace {

// Precomputed ASCII lowercase table and 32-bit character-presence bitmask:
//   bits  0..25 : 'a'..'z' (case-folded)
//   bits 26..30 : digits '0'..'9' paired into 5 buckets (01, 23, 45, 67, 89)
//   bit  31     : '.' (accelerates extension queries like ".pdf", ".svg")
constexpr std::array<unsigned char, 256> make_lower_table() {
    std::array<unsigned char, 256> t{};
    for (int i = 0; i < 256; ++i)
        t[static_cast<std::size_t>(i)] = static_cast<unsigned char>((i >= 'A' && i <= 'Z') ? (i + 32) : i);
    return t;
}

constexpr std::array<uint32_t, 256> make_mask_table() {
    std::array<uint32_t, 256> t{};
    for (int i = 0; i < 256; ++i) {
        if (i >= 'a' && i <= 'z')
            t[static_cast<std::size_t>(i)] = 1u << (i - 'a');
        else if (i >= 'A' && i <= 'Z')
            t[static_cast<std::size_t>(i)] = 1u << (i - 'A');
        else if (i >= '0' && i <= '9')
            t[static_cast<std::size_t>(i)] = 1u << (26 + ((i - '0') >> 1));
        else if (i == '.')
            t[static_cast<std::size_t>(i)] = 1u << 31;
        else
            t[static_cast<std::size_t>(i)] = 0u;
    }
    return t;
}

constexpr auto kLower = make_lower_table();
constexpr auto kMask = make_mask_table();

inline uint32_t compute_name_mask(const char *s, std::size_t len) {
    uint32_t m = 0;
    for (std::size_t i = 0; i < len; ++i)
        m |= kMask[static_cast<unsigned char>(s[i])];
    return m;
}

inline bool is_all_ascii(std::string_view sv) {
    for (unsigned char c : sv)
        if (c >= 0x80)
            return false;
    return true;
}

inline bool contains_ascii_icase(const char *hay, std::size_t hlen, const char *needle_lower, std::size_t nlen) {
    if (nlen == 0)
        return true;
    if (nlen > hlen)
        return false;
    const unsigned char first = static_cast<unsigned char>(needle_lower[0]);
    const std::size_t last = hlen - nlen;
    for (std::size_t i = 0; i <= last; ++i) {
        if (kLower[static_cast<unsigned char>(hay[i])] != first)
            continue;
        std::size_t j = 1;
        while (j < nlen && kLower[static_cast<unsigned char>(hay[i + j])] ==
                               static_cast<unsigned char>(needle_lower[j]))
            ++j;
        if (j == nlen)
            return true;
    }
    return false;
}

struct QueryMatcher {
    std::string raw;
    std::string folded;
    bool is_glob = false;
    bool ascii = true;
    uint32_t req_mask = 0;

    explicit QueryMatcher(const std::string &q) : raw(q), is_glob(query_is_glob(q)) {
        if (!is_glob) {
            ascii = is_all_ascii(q);
            if (ascii) {
                folded.resize(q.size());
                for (std::size_t i = 0; i < q.size(); ++i)
                    folded[i] = static_cast<char>(kLower[static_cast<unsigned char>(q[i])]);
            } else {
                folded = fold_case(q);
            }
            req_mask = compute_name_mask(q.data(), q.size());
        } else {
            // Only require bits for literal characters outside [...] classes and not '*' / '?'.
            bool in_class = false;
            for (std::size_t i = 0; i < q.size(); ++i) {
                const char c = q[i];
                if (in_class) {
                    if (c == ']')
                        in_class = false;
                    continue;
                }
                if (c == '[') {
                    in_class = true;
                    continue;
                }
                if (c == '*' || c == '?')
                    continue;
                req_mask |= kMask[static_cast<unsigned char>(c)];
            }
        }
    }

    inline bool matches(const char *name, std::size_t len) const {
        if (is_glob)
            return glob_match(raw, std::string(name, len));
        if (ascii)
            return contains_ascii_icase(name, len, folded.data(), folded.size());
        return contains_folded(std::string(name, len), folded);
    }
};

std::size_t choose_walk_threads(const std::string &root) {
    if (network_location(root))
        return 1;
    const platform::StorageKind kind = platform::storage_kind(root);
    if (kind == platform::StorageKind::Spinning)
        return 2;
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned target = hw >= 16 ? 8u : (hw >= 8 ? 6u : (hw >= 4 ? 4u : 2u));
    return std::max<std::size_t>(2, target);
}

inline bool is_dir_entry(int dir_fd, const char *name, unsigned char d_type) {
    if (d_type == DT_DIR)
        return true;
    if (d_type != DT_UNKNOWN)
        return false;
    struct stat st{};
    return ::fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode);
}

} // namespace

bool query_is_glob(const std::string &query) { return query.find_first_of("*?[") != std::string::npos; }

bool query_matches(const std::string &query, const std::string &name) {
    return query_is_glob(query) ? glob_match(query, name) : contains_folded(name, fold_case(query));
}

SearchStats search_walk(const std::string &root_in, const std::string &query, const SearchOptions &opt,
                        const CancelToken *cancel, const std::function<void(std::vector<Entry> &&)> &on_batch,
                        const std::unordered_set<std::string> *skip) {
    using clock = std::chrono::steady_clock;
    SearchStats stats;
    const std::string root = clean_path(root_in);
    struct stat top{};
    if (::stat(root.c_str(), &top) != 0 || !S_ISDIR(top.st_mode))
        return stats;

    const QueryMatcher matcher(query);
    const std::size_t max_threads = choose_walk_threads(root);
    EntryOptions eopt;
    eopt.sniff = false; // names only; never read file contents while walking

    std::vector<std::string> level{""};
    std::atomic<std::size_t> total_matches{0};
    std::atomic<std::size_t> total_folders{0};
    std::atomic<bool> truncated{false};
    std::mutex emit_mtx;

    auto emit_batch = [&](std::vector<Entry> &batch) {
        if (batch.empty() || !on_batch)
            return;
        std::lock_guard<std::mutex> lock(emit_mtx);
        on_batch(std::move(batch));
        batch.clear();
    };

    auto scan_one_dir = [&](const std::string &rel, std::vector<std::string> &next_dirs, std::vector<Entry> &batch,
                            clock::time_point &last_flush) {
        if ((cancel && cancel->cancelled()) || truncated.load(std::memory_order_relaxed))
            return;
        const std::string abs = rel.empty() ? root : path_join(root, rel);
        // O_NOFOLLOW: a folder replaced by a link after it was queued is not entered.
        const int fd = ::open(abs.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0)
            return;
        struct stat here{};
        if (::fstat(fd, &here) != 0 || here.st_dev != top.st_dev) {
            ::close(fd);
            return;
        }
        total_folders.fetch_add(1, std::memory_order_relaxed);
        platform::DirScanner scanner(fd);
        const char *n = nullptr;
        std::size_t nlen = 0;
        unsigned char dtype = DT_UNKNOWN;
        while (scanner.next(n, nlen, dtype)) {
            if (cancel && cancel->cancelled())
                return;
            if (!opt.show_hidden && n[0] == '.')
                continue;
            const bool walk = is_dir_entry(fd, n, dtype);
            const bool hit = !truncated.load(std::memory_order_relaxed) && matcher.matches(n, nlen);
            if (!walk && !hit)
                continue;

            std::string child_rel;
            if (rel.empty()) {
                child_rel.assign(n, nlen);
            } else {
                child_rel.reserve(rel.size() + 1 + nlen);
                child_rel.append(rel);
                child_rel.push_back('/');
                child_rel.append(n, nlen);
            }
            if (walk)
                next_dirs.push_back(child_rel);
            if (hit && !(skip && skip->count(child_rel))) {
                const std::size_t prev = total_matches.fetch_add(1, std::memory_order_relaxed);
                if (prev >= opt.limit) {
                    total_matches.store(opt.limit, std::memory_order_relaxed);
                    truncated.store(true, std::memory_order_relaxed);
                    return;
                }
                Entry e;
                if (stat_entry(fd, n, nlen, e, eopt)) {
                    e.name = std::move(child_rel);
                    batch.push_back(std::move(e));
                } else {
                    total_matches.fetch_sub(1, std::memory_order_relaxed);
                }
                if (prev + 1 >= opt.limit) {
                    truncated.store(true, std::memory_order_relaxed);
                    return;
                }
                if (batch.size() >= opt.batch_max ||
                    (!batch.empty() && clock::now() - last_flush > std::chrono::milliseconds(opt.batch_ms))) {
                    emit_batch(batch);
                    last_flush = clock::now();
                }
            }
        }
    };

    while (!level.empty()) {
        if (cancel && cancel->cancelled()) {
            stats.cancelled = true;
            break;
        }
        if (truncated.load(std::memory_order_relaxed))
            break;

        const std::size_t n_dirs = level.size();
        const std::size_t n_threads = (n_dirs >= 4 && max_threads > 1) ? std::min(max_threads, n_dirs) : 1;

        if (n_threads == 1) {
            std::vector<std::string> next_level;
            std::vector<Entry> batch;
            auto last_flush = clock::now();
            for (const auto &rel : level) {
                scan_one_dir(rel, next_level, batch, last_flush);
                if ((cancel && cancel->cancelled()) || truncated.load(std::memory_order_relaxed))
                    break;
            }
            if (!(cancel && cancel->cancelled()))
                emit_batch(batch);
            level = std::move(next_level);
        } else {
            std::atomic<std::size_t> cursor{0};
            std::vector<std::vector<std::string>> per_thread_next(n_threads);
            std::vector<std::thread> workers;
            workers.reserve(n_threads);
            for (std::size_t tid = 0; tid < n_threads; ++tid) {
                workers.emplace_back([&, tid] {
                    auto &local_next = per_thread_next[tid];
                    std::vector<Entry> batch;
                    auto last_flush = clock::now();
                    for (;;) {
                        if ((cancel && cancel->cancelled()) || truncated.load(std::memory_order_relaxed))
                            break;
                        const std::size_t start = cursor.fetch_add(4, std::memory_order_relaxed);
                        if (start >= n_dirs)
                            break;
                        const std::size_t end = std::min(n_dirs, start + 4);
                        for (std::size_t i = start; i < end; ++i)
                            scan_one_dir(level[i], local_next, batch, last_flush);
                    }
                    if (!(cancel && cancel->cancelled()))
                        emit_batch(batch);
                });
            }
            for (auto &w : workers)
                w.join();
            std::size_t total_next = 0;
            for (const auto &v : per_thread_next)
                total_next += v.size();
            level.clear();
            level.reserve(total_next);
            for (auto &v : per_thread_next) {
                for (auto &s : v)
                    level.push_back(std::move(s));
            }
        }
    }

    stats.matches = total_matches.load(std::memory_order_relaxed);
    stats.folders_walked = total_folders.load(std::memory_order_relaxed);
    stats.truncated = truncated.load(std::memory_order_relaxed);
    stats.cancelled = stats.cancelled || (cancel && cancel->cancelled());
    return stats;
}

// ============================================================================
// Compact session-scoped SearchIndex
// ============================================================================

namespace {

constexpr std::size_t kNameSlabBytes = 256u * 1024u;
constexpr std::size_t kMaskSlabElems = 65536u;
constexpr uint16_t kBlockCap = 64u;
constexpr std::size_t kMaxIndexedEntries = 4'000'000u;

struct DirRec {
    uint32_t parent;
    uint32_t name_off;
    uint16_t name_len;
    uint16_t depth;
};

struct Block {
    uint32_t dir_id;
    uint32_t name_slab;
    uint32_t name_off;
    uint32_t mask_slab;
    uint32_t mask_off;
    uint32_t or_mask;
    uint16_t count;
    uint16_t depth;
};

struct Shard {
    std::vector<std::vector<char>> name_slabs;
    std::vector<std::vector<uint32_t>> mask_slabs;
    std::vector<Block> blocks;
    std::size_t entry_count = 0;

    void ensure_space(std::size_t name_bytes_needed, std::size_t masks_needed) {
        if (name_slabs.empty() || name_slabs.back().size() + name_bytes_needed > kNameSlabBytes) {
            name_slabs.emplace_back();
            name_slabs.back().reserve(std::max(kNameSlabBytes, name_bytes_needed));
        }
        if (mask_slabs.empty() || mask_slabs.back().size() + masks_needed > kMaskSlabElems) {
            mask_slabs.emplace_back();
            mask_slabs.back().reserve(std::max(kMaskSlabElems, masks_needed));
        }
    }

    std::size_t memory_bytes() const {
        std::size_t total = blocks.capacity() * sizeof(Block);
        for (const auto &s : name_slabs)
            total += s.capacity();
        for (const auto &s : mask_slabs)
            total += s.capacity() * sizeof(uint32_t);
        return total;
    }
};

} // namespace

struct SearchIndex::Impl {
    std::string root;
    bool show_hidden = false;
    bool ready = false;
    std::vector<DirRec> dirs;
    std::vector<char> dir_names;
    std::vector<Shard> shards;
    std::size_t total_entries = 0;
    std::size_t total_folders = 0;

    void build_dir_rel(uint32_t dir_id, std::string &out) const {
        out.clear();
        if (dir_id == 0 || dir_id >= dirs.size())
            return;
        uint32_t chain[256];
        std::size_t n = 0;
        uint32_t cur = dir_id;
        while (cur != 0 && cur < dirs.size() && n < 256) {
            chain[n++] = cur;
            cur = dirs[cur].parent;
        }
        std::size_t bytes = 0;
        for (std::size_t i = 0; i < n; ++i)
            bytes += dirs[chain[i]].name_len + (i > 0 ? 1 : 0);
        out.reserve(bytes);
        for (std::size_t i = n; i-- > 0;) {
            if (!out.empty())
                out.push_back('/');
            const DirRec &r = dirs[chain[i]];
            out.append(dir_names.data() + r.name_off, r.name_len);
        }
    }
};

SearchIndex::SearchIndex() : impl_(std::make_unique<Impl>()) {}
SearchIndex::~SearchIndex() = default;

void SearchIndex::clear() { impl_ = std::make_unique<Impl>(); }
bool SearchIndex::ready() const { return impl_ && impl_->ready; }
const std::string &SearchIndex::root() const { return impl_->root; }
bool SearchIndex::show_hidden() const { return impl_->show_hidden; }
std::size_t SearchIndex::entry_count() const { return impl_->total_entries; }
std::size_t SearchIndex::folder_count() const { return impl_->total_folders; }

std::size_t SearchIndex::memory_bytes() const {
    if (!impl_)
        return 0;
    std::size_t total = impl_->dirs.capacity() * sizeof(DirRec) + impl_->dir_names.capacity();
    for (const auto &sh : impl_->shards)
        total += sh.memory_bytes();
    return total;
}

SearchStats SearchIndex::build(const std::string &root_in, bool show_hidden, const CancelToken *cancel,
                               const std::string &initial_query, std::size_t initial_limit,
                               const std::function<void(std::vector<Entry> &&)> &on_batch,
                               const std::unordered_set<std::string> *skip) {
    using clock = std::chrono::steady_clock;
    clear();
    SearchStats stats;
    const std::string root = clean_path(root_in);
    struct stat top{};
    if (::stat(root.c_str(), &top) != 0 || !S_ISDIR(top.st_mode))
        return stats;

    impl_->root = root;
    impl_->show_hidden = show_hidden;
    impl_->dirs.push_back(DirRec{std::numeric_limits<uint32_t>::max(), 0, 0, 0});

    const bool has_query = !initial_query.empty();
    const QueryMatcher matcher(initial_query);
    const std::size_t n_threads = choose_walk_threads(root);
    impl_->shards.resize(n_threads);

    struct DirWork {
        uint32_t dir_id;
        uint16_t depth;
        std::string rel;
    };
    struct ChildSubdir {
        uint32_t parent_id;
        uint16_t depth;
        std::string name;
        std::string rel;
    };

    std::deque<DirWork> queue;
    queue.push_back(DirWork{0, 0, {}});
    std::mutex qm;
    std::condition_variable qcv;
    std::size_t active_workers = 0;

    std::atomic<std::size_t> total_entries{0};
    std::atomic<std::size_t> total_folders{0};
    std::atomic<std::size_t> total_matches{0};
    std::atomic<bool> query_truncated{false};
    std::atomic<bool> index_capped{false};
    std::mutex emit_mtx;

    EntryOptions eopt;
    eopt.sniff = false;

    auto emit_batch = [&](std::vector<Entry> &batch) {
        if (batch.empty() || !on_batch)
            return;
        std::lock_guard<std::mutex> lock(emit_mtx);
        on_batch(std::move(batch));
        batch.clear();
    };

    auto worker_fn = [&](std::size_t tid) {
        Shard &shard = impl_->shards[tid];
        std::vector<DirWork> mine;
        mine.reserve(8);
        std::vector<ChildSubdir> new_subdirs;
        new_subdirs.reserve(32);
        std::vector<Entry> batch;
        auto last_flush = clock::now();

        for (;;) {
            mine.clear();
            {
                std::unique_lock<std::mutex> lock(qm);
                qcv.wait(lock, [&] {
                    return !queue.empty() || active_workers == 0 || (cancel && cancel->cancelled()) ||
                           index_capped.load(std::memory_order_relaxed);
                });
                if ((cancel && cancel->cancelled()) || index_capped.load(std::memory_order_relaxed))
                    break;
                if (queue.empty()) {
                    if (active_workers == 0)
                        break;
                    continue;
                }
                const std::size_t take = queue.size() > n_threads * 4 ? 8 : 1;
                for (std::size_t k = 0; k < take && !queue.empty(); ++k) {
                    mine.push_back(std::move(queue.front()));
                    queue.pop_front();
                }
                ++active_workers;
            }

            new_subdirs.clear();
            for (const auto &dw : mine) {
                if ((cancel && cancel->cancelled()) || index_capped.load(std::memory_order_relaxed))
                    break;
                const std::string abs = dw.rel.empty() ? root : path_join(root, dw.rel);
                const int fd = ::open(abs.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (fd < 0)
                    continue;
                struct stat here{};
                if (::fstat(fd, &here) != 0 || here.st_dev != top.st_dev) {
                    ::close(fd);
                    continue;
                }
                total_folders.fetch_add(1, std::memory_order_relaxed);

                platform::DirScanner scanner(fd);
                const char *n = nullptr;
                std::size_t nlen = 0;
                unsigned char dtype = DT_UNKNOWN;

                Block cur_blk{};
                bool blk_open = false;
                std::size_t dir_entries = 0;
                auto flush_block = [&] {
                    if (blk_open && cur_blk.count > 0) {
                        shard.blocks.push_back(cur_blk);
                        blk_open = false;
                    }
                };

                while (scanner.next(n, nlen, dtype)) {
                    if (cancel && cancel->cancelled())
                        break;
                    if (!show_hidden && n[0] == '.')
                        continue;
                    if (nlen == 0 || nlen > 255)
                        continue;

                    const uint32_t m = compute_name_mask(n, nlen);
                    const bool is_dir = is_dir_entry(fd, n, dtype);

                    // Pack entry into shard's slab-backed block (zero realloc copies).
                    if (!blk_open || cur_blk.count >= kBlockCap ||
                        shard.name_slabs.back().size() + 1 + nlen > kNameSlabBytes ||
                        shard.mask_slabs.back().size() + 1 > kMaskSlabElems) {
                        flush_block();
                        shard.ensure_space(1 + nlen, 1);
                        cur_blk.dir_id = dw.dir_id;
                        cur_blk.name_slab = static_cast<uint32_t>(shard.name_slabs.size() - 1);
                        cur_blk.name_off = static_cast<uint32_t>(shard.name_slabs.back().size());
                        cur_blk.mask_slab = static_cast<uint32_t>(shard.mask_slabs.size() - 1);
                        cur_blk.mask_off = static_cast<uint32_t>(shard.mask_slabs.back().size());
                        cur_blk.or_mask = 0;
                        cur_blk.count = 0;
                        cur_blk.depth = dw.depth;
                        blk_open = true;
                    }
                    auto &ns = shard.name_slabs.back();
                    ns.push_back(static_cast<char>(static_cast<uint8_t>(nlen)));
                    ns.insert(ns.end(), n, n + nlen);
                    shard.mask_slabs.back().push_back(m);
                    cur_blk.or_mask |= m;
                    ++cur_blk.count;
                    ++shard.entry_count;
                    ++dir_entries;

                    const bool hit = has_query && !query_truncated.load(std::memory_order_relaxed) &&
                                     ((m & matcher.req_mask) == matcher.req_mask) && matcher.matches(n, nlen);

                    if (is_dir || hit) {
                        std::string child_rel;
                        if (dw.rel.empty()) {
                            child_rel.assign(n, nlen);
                        } else {
                            child_rel.reserve(dw.rel.size() + 1 + nlen);
                            child_rel.append(dw.rel);
                            child_rel.push_back('/');
                            child_rel.append(n, nlen);
                        }
                        if (is_dir && dw.depth < 250) {
                            new_subdirs.push_back(
                                ChildSubdir{dw.dir_id, static_cast<uint16_t>(dw.depth + 1), std::string(n, nlen),
                                            hit ? child_rel : std::move(child_rel)});
                        }
                        if (hit) {
                            const std::string &rel_ref = (is_dir && dw.depth < 250) ? new_subdirs.back().rel : child_rel;
                            if (!(skip && skip->count(rel_ref))) {
                                const std::size_t prev = total_matches.fetch_add(1, std::memory_order_relaxed);
                                if (prev >= initial_limit) {
                                    total_matches.store(initial_limit, std::memory_order_relaxed);
                                    query_truncated.store(true, std::memory_order_relaxed);
                                } else {
                                    Entry e;
                                    if (stat_entry(fd, n, nlen, e, eopt)) {
                                        e.name = rel_ref;
                                        batch.push_back(std::move(e));
                                        if (batch.size() >= 32 ||
                                            clock::now() - last_flush >= std::chrono::milliseconds(15)) {
                                            emit_batch(batch);
                                            last_flush = clock::now();
                                        }
                                    } else {
                                        total_matches.fetch_sub(1, std::memory_order_relaxed);
                                    }
                                    if (prev + 1 >= initial_limit)
                                        query_truncated.store(true, std::memory_order_relaxed);
                                }
                            }
                        }
                    }
                }
                flush_block();

                if (dir_entries > 0 &&
                    total_entries.fetch_add(dir_entries, std::memory_order_relaxed) + dir_entries >=
                        kMaxIndexedEntries) {
                    index_capped.store(true, std::memory_order_relaxed);
                    break;
                }
            }

            // Flush any matched entries quickly so first-result latency stays minimal.
            if (!batch.empty() && !(cancel && cancel->cancelled())) {
                emit_batch(batch);
                last_flush = clock::now();
            }

            {
                std::lock_guard<std::mutex> lock(qm);
                --active_workers;
                if (!new_subdirs.empty() && !(cancel && cancel->cancelled()) &&
                    !index_capped.load(std::memory_order_relaxed)) {
                    for (auto &sd : new_subdirs) {
                        const uint32_t id = static_cast<uint32_t>(impl_->dirs.size());
                        const uint32_t off = static_cast<uint32_t>(impl_->dir_names.size());
                        impl_->dir_names.insert(impl_->dir_names.end(), sd.name.begin(), sd.name.end());
                        impl_->dirs.push_back(
                            DirRec{sd.parent_id, off, static_cast<uint16_t>(sd.name.size()), sd.depth});
                        queue.push_back(DirWork{id, sd.depth, std::move(sd.rel)});
                    }
                    if (new_subdirs.size() > 1)
                        qcv.notify_all();
                    else
                        qcv.notify_one();
                } else if (queue.empty() && active_workers == 0) {
                    qcv.notify_all();
                } else if (index_capped.load(std::memory_order_relaxed)) {
                    qcv.notify_all();
                }
            }
        }
        if (!batch.empty() && !(cancel && cancel->cancelled()))
            emit_batch(batch);
    };

    if (n_threads == 1) {
        worker_fn(0);
    } else {
        std::vector<std::thread> workers;
        workers.reserve(n_threads);
        for (std::size_t tid = 0; tid < n_threads; ++tid)
            workers.emplace_back(worker_fn, tid);
        for (auto &w : workers)
            w.join();
    }

    std::size_t entries = 0;
    for (const auto &sh : impl_->shards)
        entries += sh.entry_count;
    impl_->total_entries = entries;
    impl_->total_folders = total_folders.load(std::memory_order_relaxed);
    const bool was_cancelled = cancel && cancel->cancelled();
    impl_->ready = !was_cancelled && !index_capped.load(std::memory_order_relaxed);

    stats.matches = total_matches.load(std::memory_order_relaxed);
    stats.folders_walked = impl_->total_folders;
    stats.entries_indexed = entries;
    stats.truncated = query_truncated.load(std::memory_order_relaxed);
    stats.cancelled = was_cancelled;
    return stats;
}

SearchStats SearchIndex::query(const std::string &query_str, std::size_t limit, const CancelToken *cancel,
                               const std::function<void(std::vector<Entry> &&)> &on_batch,
                               const std::unordered_set<std::string> *skip) const {
    SearchStats stats;
    if (!impl_ || !impl_->ready || query_str.empty() || limit == 0)
        return stats;

    const QueryMatcher matcher(query_str);
    const uint32_t qmask = matcher.req_mask;

    struct RawHit {
        uint32_t dir_id;
        uint16_t depth;
        const char *name;
        uint16_t len;
    };

    const std::size_t n_shards = impl_->shards.size();
    std::size_t total_blocks = 0;
    for (const auto &sh : impl_->shards)
        total_blocks += sh.blocks.size();

    // Collect up to 4x limit raw hits per shard so nearest-first sorting across
    // depths stays accurate while capping work on broad queries like "a".
    const std::size_t collect_cap = std::max<std::size_t>(limit * 2, 4096);
    std::vector<std::vector<RawHit>> per_shard(n_shards);
    std::atomic<bool> hit_cap{false};

    auto scan_shard = [&](std::size_t sid) {
        const Shard &sh = impl_->shards[sid];
        auto &out = per_shard[sid];
        for (const Block &b : sh.blocks) {
            if (cancel && cancel->cancelled())
                return;
            if ((b.or_mask & qmask) != qmask)
                continue;
            const char *p = sh.name_slabs[b.name_slab].data() + b.name_off;
            const uint32_t *masks = sh.mask_slabs[b.mask_slab].data() + b.mask_off;
            const uint16_t cnt = b.count;
            for (uint16_t i = 0; i < cnt; ++i) {
                const uint8_t len = static_cast<uint8_t>(*p++);
                if ((masks[i] & qmask) == qmask && matcher.matches(p, len)) {
                    out.push_back(RawHit{b.dir_id, b.depth, p, len});
                    if (out.size() >= collect_cap) {
                        hit_cap.store(true, std::memory_order_relaxed);
                        return;
                    }
                }
                p += len;
            }
        }
    };

    if (n_shards > 1 && total_blocks >= 2048) {
        std::vector<std::thread> workers;
        workers.reserve(n_shards);
        for (std::size_t sid = 0; sid < n_shards; ++sid)
            workers.emplace_back(scan_shard, sid);
        for (auto &w : workers)
            w.join();
    } else {
        for (std::size_t sid = 0; sid < n_shards; ++sid)
            scan_shard(sid);
    }

    if (cancel && cancel->cancelled()) {
        stats.cancelled = true;
        return stats;
    }

    std::size_t total_raw = 0;
    for (const auto &v : per_shard)
        total_raw += v.size();
    std::vector<RawHit> hits;
    hits.reserve(total_raw);
    for (auto &v : per_shard)
        hits.insert(hits.end(), v.begin(), v.end());

    if (hits.size() > limit) {
        std::nth_element(hits.begin(), hits.begin() + static_cast<std::ptrdiff_t>(limit), hits.end(),
                         [](const RawHit &a, const RawHit &b) { return a.depth < b.depth; });
        hits.resize(limit);
        stats.truncated = true;
    }
    stats.truncated = stats.truncated || hit_cap.load(std::memory_order_relaxed);
    std::stable_sort(hits.begin(), hits.end(), [](const RawHit &a, const RawHit &b) {
        if (a.depth != b.depth)
            return a.depth < b.depth;
        return natural_less(std::string_view(a.name, a.len), std::string_view(b.name, b.len));
    });

    EntryOptions eopt;
    eopt.sniff = false;
    std::vector<Entry> batch;
    batch.reserve(hits.size());
    std::string dir_rel;
    uint32_t cached_dir = std::numeric_limits<uint32_t>::max();
    int cached_dir_fd = -1;
    struct FdCloser {
        int &fd;
        ~FdCloser() {
            if (fd >= 0)
                ::close(fd);
        }
    } closer{cached_dir_fd};

    for (const RawHit &h : hits) {
        if (cancel && cancel->cancelled()) {
            stats.cancelled = true;
            return stats;
        }
        if (h.dir_id != cached_dir) {
            impl_->build_dir_rel(h.dir_id, dir_rel);
            cached_dir = h.dir_id;
            if (cached_dir_fd >= 0)
                ::close(cached_dir_fd);
            const std::string abs_dir = dir_rel.empty() ? impl_->root : path_join(impl_->root, dir_rel);
            cached_dir_fd = ::open(abs_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        }
        if (cached_dir_fd < 0)
            continue;
        std::string rel;
        if (dir_rel.empty()) {
            rel.assign(h.name, h.len);
        } else {
            rel.reserve(dir_rel.size() + 1 + h.len);
            rel.append(dir_rel);
            rel.push_back('/');
            rel.append(h.name, h.len);
        }
        if (skip && skip->count(rel))
            continue;
        const char *base_cstr = rel.c_str() + (rel.size() - h.len);
        Entry e;
        if (!stat_entry(cached_dir_fd, base_cstr, h.len, e, eopt))
            continue;
        e.name = std::move(rel);
        batch.push_back(std::move(e));
        ++stats.matches;
        if (stats.matches >= limit) {
            if (hits.size() > stats.matches)
                stats.truncated = true;
            break;
        }
    }
    if (!batch.empty() && on_batch)
        on_batch(std::move(batch));
    stats.folders_walked = impl_->total_folders;
    stats.entries_indexed = impl_->total_entries;
    return stats;
}

// ============================================================================
// plocate integration
// ============================================================================

std::string locate_pattern(const std::string &root, const std::string &query) {
    auto escape = [](const std::string &t) {
        std::string o;
        for (char c : t) {
            if (std::strchr(".[]{}()\\*+?^$|", c))
                o += '\\';
            o += c;
        }
        return o;
    };
    std::string r = clean_path(root);
    if (r != "/")
        r += "/";
    if (!query_is_glob(query))
        return "^" + escape(r) + "(.*/)?[^/]*" + escape(query) + "[^/]*$";
    // The glob as a regular expression over the last component; an unclosed
    // "[" stays a literal, as in glob_match.
    std::string g;
    for (size_t i = 0; i < query.size(); ++i) {
        const char c = query[i];
        if (c == '*') {
            g += "[^/]*";
        } else if (c == '?') {
            g += "[^/]";
        } else if (c == '[') {
            size_t j = i + 1;
            if (j < query.size() && (query[j] == '!' || query[j] == '^'))
                ++j;
            if (j < query.size() && query[j] == ']')
                ++j;
            while (j < query.size() && query[j] != ']')
                ++j;
            if (j >= query.size()) {
                g += "\\[";
                continue;
            }
            std::string body = query.substr(i + 1, j - i - 1);
            if (!body.empty() && body[0] == '!')
                body[0] = '^';
            std::string cls;
            for (char b : body)
                if (b != '/' && b != '\\')
                    cls += b;
            g += "[" + cls + "]";
            i = j;
        } else {
            g += escape(std::string(1, c));
        }
    }
    return "^" + escape(r) + "(.*/)?" + g + "$";
}

bool search_locate(const std::string &root_in, const std::string &query, const SearchOptions &opt,
                   const CancelToken *cancel, std::vector<Entry> &out, std::unordered_set<std::string> &found) {
    if (opt.locate_program.empty() || query.empty())
        return false;
    const std::string program = opt.locate_program.find('/') != std::string::npos
                                    ? opt.locate_program
                                    : xdg::find_program(opt.locate_program);
    if (program.empty() || ::access(program.c_str(), X_OK) != 0)
        return false;
    const std::string root = clean_path(root_in);
    struct stat top{};
    if (::stat(root.c_str(), &top) != 0 || !S_ISDIR(top.st_mode))
        return false;
    const std::string prefix = root == "/" ? "/" : root + "/";
    std::vector<std::string> argv = {program, "--ignore-case", "--null", "--limit",
                                     std::to_string(std::max<std::size_t>(1, opt.limit) * 2)};
    if (!opt.locate_db.empty())
        argv.insert(argv.end(), {"--database", opt.locate_db});
    // Literal substring queries use plocate's trigram index (~4 ms vs ~225 ms
    // for --regex); globs or paths containing glob metacharacters use --regex.
    const bool use_trigram = !query_is_glob(query) && query.find('\\') == std::string::npos &&
                             prefix.find_first_of("*?[\\") == std::string::npos;
    if (use_trigram) {
        argv.push_back("--");
        if (prefix != "/")
            argv.push_back(prefix);
        argv.push_back(query);
    } else {
        argv.insert(argv.end(), {"--regex", "--", locate_pattern(root, query)});
    }
    RunOptions ro;
    ro.timeout_ms = 5000;
    ro.max_output = 8u << 20;
    ro.cancel = cancel;
    // No address-space cap: plocate starts a thread per CPU for --regex and
    // aborts under one; the timeout and the output cap bound it instead.
    ProcessResult r = run_process(argv, ro);
    // plocate exits 1 for "no matches" too; only a missing database is a
    // failure (it says so on stderr and prints nothing).
    if (!r.started || r.timed_out || r.cancelled || r.term_signal != 0)
        return false;
    if (r.exit_code != 0 && (r.exit_code != 1 || !r.err.empty()))
        return false;
    EntryOptions eopt;
    eopt.sniff = false;
    std::size_t pos = 0;
    while (pos < r.out.size() && out.size() < opt.limit) {
        if (cancel && cancel->cancelled())
            return true;
        std::size_t end = r.out.find('\0', pos);
        if (end == std::string::npos)
            end = r.out.size();
        std::string path = r.out.substr(pos, end - pos);
        pos = end + 1;
        if (path.size() <= prefix.size() || path.compare(0, prefix.size(), prefix) != 0)
            continue; // plocate's -i also folds the folder's own name
        std::string rel = path.substr(prefix.size());
        const std::string name = path_basename(path);
        if (!query_matches(query, name) || found.count(rel))
            continue;
        if (!opt.show_hidden) {
            bool hidden = rel[0] == '.' || rel.find("/.") != std::string::npos;
            if (hidden)
                continue;
        }
        // The database may be old: what's gone, moved to another
        // filesystem, or under a folder that is now a link is left out.
        const std::string parent = path_dirname(path);
        struct stat ps{};
        if (::lstat(parent.c_str(), &ps) != 0 || !S_ISDIR(ps.st_mode) || ps.st_dev != top.st_dev)
            continue;
        if (parent.size() > root.size()) {
            bool linked = false;
            for (std::string p = parent; p.size() > root.size(); p = path_dirname(p)) {
                struct stat ls{};
                if (::lstat(p.c_str(), &ls) != 0 || S_ISLNK(ls.st_mode)) {
                    linked = true;
                    break;
                }
            }
            if (linked)
                continue;
        }
        Entry e;
        if (!stat_path(path, e, eopt))
            continue;
        e.name = rel;
        found.insert(rel);
        out.push_back(std::move(e));
    }
    // Nearest first, as the walk orders them.
    std::stable_sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) {
        auto depth = [](const std::string &s) { return std::count(s.begin(), s.end(), '/'); };
        auto da = depth(a.name), db = depth(b.name);
        return da != db ? da < db : natural_less(a.name, b.name);
    });
    return true;
}

// ============================================================================
// Asynchronous Searcher with session-scoped SearchIndex
// ============================================================================

Searcher::Searcher(EventQueue &queue) : poster_(queue.poster()) {}

Searcher::~Searcher() { close_session(); }

void Searcher::cancel() {
    cancel_.cancel();
    exec_.clear();
}

void Searcher::close_session() {
    cancel();
    {
        std::lock_guard<std::mutex> lock(index_mutex_);
        index_.reset();
    }
    platform::trim_heap();
}

uint64_t Searcher::start(const std::string &root, const std::string &query, const SearchOptions &options,
                         BatchCallback on_batch, DoneCallback on_done) {
    cancel();
    cancel_ = CancelToken();
    const uint64_t gen = ++generation_;
    auto token = cancel_;
    auto poster = poster_;
    auto weak = alive_.weak();
    const std::string clean_root = clean_path(root);

    exec_.run([this, weak, token, poster, clean_root, query, options, on_batch = std::move(on_batch),
               on_done = std::move(on_done)]() mutable {
        if (token.cancelled())
            return;
        auto deliver = [&](std::vector<Entry> &&batch) {
            poster.post([weak, token, on_batch, b = std::move(batch)]() mutable {
                if (!weak.expired() && !token.cancelled() && on_batch)
                    on_batch(std::move(b));
            });
        };
        SearchOptions o = options;
        if (const char *p = std::getenv("FLO_PLOCATE"))
            o.locate_program = p;
        if (const char *d = std::getenv("FLO_PLOCATE_DB"))
            o.locate_db = d;

        // Fast path: reuse the session-scoped in-memory index for follow-up
        // keystrokes in the same local folder (< 1 ms on 1M files).
        std::shared_ptr<SearchIndex> existing;
        {
            std::lock_guard<std::mutex> lock(index_mutex_);
            if (index_ && index_->ready() && index_->root() == clean_root && index_->show_hidden() == o.show_hidden)
                existing = index_;
        }
        if (existing) {
            SearchStats stats = existing->query(query, o.limit, &token, deliver);
            poster.post([weak, token, on_done, stats] {
                if (!weak.expired() && !token.cancelled() && on_done)
                    on_done(stats);
            });
            return;
        }

        std::vector<Entry> located;
        std::unordered_set<std::string> found;
        search_locate(clean_root, query, o, &token, located, found);
        const std::size_t n_located = located.size();
        if (!located.empty())
            deliver(std::move(located));

        SearchStats stats;
        if (o.walk && !token.cancelled() && n_located < o.limit) {
            if (!network_location(clean_root)) {
                auto idx = std::make_shared<SearchIndex>();
                stats = idx->build(clean_root, o.show_hidden, &token, query, o.limit - n_located, deliver, &found);
                if (idx->ready() && !token.cancelled()) {
                    std::lock_guard<std::mutex> lock(index_mutex_);
                    index_ = std::move(idx);
                }
            } else {
                SearchOptions rest = o;
                rest.limit = o.limit - n_located;
                stats = search_walk(clean_root, query, rest, &token, deliver, &found);
            }
        }
        stats.located = n_located;
        stats.matches += n_located;
        stats.truncated = stats.truncated || n_located >= o.limit;
        poster.post([weak, token, on_done, stats] {
            if (!weak.expired() && !token.cancelled() && on_done)
                on_done(stats);
        });
    });
    return gen;
}

} // namespace flo
