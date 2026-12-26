#include "core/fileops.h"
#include "core/fsutil.h"
#include "core/path_completion.h"
#include "core/process.h"
#include "platform/platform.h"
#include "core/trash.h"
#include "core/undo.h"
#include "core/xdg.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <unordered_set>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

namespace flo {

const char *op_kind_name(OpKind k) {
    switch (k) {
    case OpKind::Copy: return "copy";
    case OpKind::Move: return "move";
    case OpKind::Rename: return "rename";
    case OpKind::Duplicate: return "duplicate";
    case OpKind::NewFolder: return "new-folder";
    case OpKind::NewFile: return "new-file";
    case OpKind::Compress: return "compress";
    case OpKind::Extract: return "extract";
    case OpKind::Trash: return "trash";
    case OpKind::Restore: return "restore";
    case OpKind::DeletePermanently: return "delete-permanently";
    case OpKind::EmptyTrash: return "empty-trash";
    case OpKind::Undo: return "undo";
    case OpKind::Redo: return "redo";
    }
    return "?";
}

bool valid_file_name(const std::string &name) {
    return !name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos &&
           name.find('\0') == std::string::npos && name.size() <= 255;
}

std::vector<std::string> outermost_paths(const std::vector<std::string> &paths) {
    std::set<std::string> chosen;
    for (const auto &p : paths)
        chosen.insert(clean_path(absolute_path(p)));
    std::vector<std::string> beyond_links, outer;
    std::set<std::string> seen;
    for (const auto &p : paths) {
        const std::string clean = clean_path(absolute_path(p));
        if (!seen.insert(clean).second)
            continue;
        bool inside = false, beyond_link = false;
        for (std::size_t slash = clean.rfind('/'); slash != std::string::npos && slash > 0 && !inside && !beyond_link;
             slash = clean.rfind('/', slash - 1)) {
            if (!chosen.count(clean.substr(0, slash)))
                continue;
            // A link on the way up is copied as a link, not gone into.
            for (std::size_t step = clean.rfind('/'); step != std::string::npos && step >= slash && !beyond_link;
                 step = step == 0 ? std::string::npos : clean.rfind('/', step - 1)) {
                struct stat st;
                beyond_link = ::lstat(clean.substr(0, step).c_str(), &st) == 0 && S_ISLNK(st.st_mode);
            }
            inside = !beyond_link;
        }
        if (beyond_link)
            beyond_links.push_back(clean);
        else if (!inside)
            outer.push_back(clean);
    }
    beyond_links.insert(beyond_links.end(), outer.begin(), outer.end());
    return beyond_links;
}

std::string archive_name_for(const std::vector<std::string> &paths, const std::string &folder) {
    const std::string base = paths.size() == 1 ? path_basename(paths.front()) : std::string("Archive");
    return free_name(folder, base + ".zip");
}

// ---------------------------------------------------------------------------

namespace {

struct OpState {
    CancelToken cancel;
    std::mutex m;
    std::condition_variable cv;
    // Files' Pause: the worker waits at its next check (between files and
    // between chunks of a big file) until resumed or cancelled.
    std::atomic<bool> paused{false};
    std::mutex pm;
    std::condition_variable pcv;
    bool answered = false;
    ConflictChoice choice = ConflictChoice::KeepBoth;
    bool apply_all = false;
};

void wake(OpState &s) {
    { std::lock_guard<std::mutex> lock(s.pm); }
    s.pcv.notify_all();
}

std::string quoted(const std::string &path) { return "“" + path_basename(path) + "”"; }

std::string items_label(const char *verb, const std::vector<std::string> &paths) {
    if (paths.size() == 1)
        return std::string(verb) + " " + quoted(paths.front());
    return std::string(verb) + " " + std::to_string(paths.size()) + " items";
}

} // namespace

struct FileOps::Impl {
    EventQueue::Poster poster;
    FileOpsCallbacks cb;
    Executor exec;
    std::mutex mutex;
    std::map<uint64_t, std::shared_ptr<OpState>> ops;
    ResumableOp resumable;
    uint64_t next_id = 1;
    std::atomic<int> active{0};
    std::atomic<uint64_t> running{0}; // the operation the worker is on
    UndoHistory history; // only touched on the worker thread
    std::weak_ptr<Impl> self;

    void post_history() {
        const std::string u = history.can_undo() ? history.undo_label() : std::string();
        const std::string r = history.can_redo() ? history.redo_label() : std::string();
        auto cbh = cb.on_history;
        if (cbh)
            poster.post([cbh, u, r] { cbh(u, r); });
    }
};

namespace {

// Everything one running operation needs on the worker thread.
struct Ctx {
    FileOps::Impl *impl;
    uint64_t id;
    OpKind kind;
    std::shared_ptr<OpState> state;
    ConflictPolicy policy;
    OpResult result;
    UndoEntry entry;
    OpProgress progress;
    std::chrono::steady_clock::time_point last_progress{};
    std::chrono::steady_clock::time_point last_speed_t{};
    uint64_t last_speed_bytes = 0;
    double ema_speed = 0.0;
    int active_part = -1;
    bool resume_mode = false;
    bool sync_on_close = false;
    std::size_t pending_syncs = 0;

    // Waits here while the operation is paused; true once it is cancelled.
    bool cancelled() {
        if (state->paused.load()) {
            std::unique_lock<std::mutex> lock(state->pm);
            state->pcv.wait(lock, [this] { return !state->paused.load() || state->cancel.cancelled(); });
            // Reset speed baseline after pause so speed doesn't dip artificially.
            last_speed_t = std::chrono::steady_clock::now();
            last_speed_bytes = progress.bytes_done;
        }
        return state->cancel.cancelled();
    }

    void add_bytes(uint64_t n) {
        progress.bytes_done += n;
        progress.file_bytes_done += n;
        if (active_part >= 0 && static_cast<std::size_t>(active_part) < progress.parts.size()) {
            auto &pt = progress.parts[static_cast<std::size_t>(active_part)];
            pt.bytes_done += n;
            if (pt.bytes_total > 0 && pt.bytes_done > pt.bytes_total)
                pt.bytes_total = pt.bytes_done;
        }
        if (progress.bytes_total > 0 && progress.bytes_done > progress.bytes_total)
            progress.bytes_total = progress.bytes_done;
    }

    // Advances progress for skipped or already-transferred bytes without
    // skewing the live transfer speed / ETA estimate.
    void add_skipped_bytes(uint64_t n) {
        add_bytes(n);
        last_speed_bytes += n;
    }

    void add_item() {
        ++progress.items_done;
        if (active_part >= 0 && static_cast<std::size_t>(active_part) < progress.parts.size()) {
            auto &pt = progress.parts[static_cast<std::size_t>(active_part)];
            ++pt.items_done;
            if (pt.items_total > 0 && pt.items_done > pt.items_total)
                pt.items_total = pt.items_done;
        }
    }

    void report_progress(bool force = false) {
        const auto now = std::chrono::steady_clock::now();
        if (!force && now - last_progress < std::chrono::milliseconds(80))
            return;
        last_progress = now;
        if (progress.scanning || progress.checking) {
            last_speed_t = now;
            last_speed_bytes = progress.bytes_done;
            progress.eta_seconds = -1.0;
        } else if (last_speed_t.time_since_epoch().count() == 0) {
            last_speed_t = now;
            last_speed_bytes = progress.bytes_done;
        } else {
            const double dt = std::chrono::duration<double>(now - last_speed_t).count();
            if (dt >= 0.25) {
                const uint64_t delta = progress.bytes_done >= last_speed_bytes ? progress.bytes_done - last_speed_bytes : 0;
                const double inst = static_cast<double>(delta) / dt;
                ema_speed = ema_speed <= 0.0 ? inst : (0.35 * inst + 0.65 * ema_speed);
                progress.speed_bps = ema_speed;
                last_speed_t = now;
                last_speed_bytes = progress.bytes_done;
            }
        }
        if (!progress.scanning && !progress.checking && progress.bytes_total > progress.bytes_done && progress.speed_bps > 1.0)
            progress.eta_seconds = static_cast<double>(progress.bytes_total - progress.bytes_done) / progress.speed_bps;
        else
            progress.eta_seconds = -1.0;

        auto f = impl->cb.on_progress;
        if (f) {
            OpProgress p = progress;
            impl->poster.post([f, p] { f(p); });
        }
    }

    void error(const std::string &e) { result.errors.push_back(e); }
};

enum class Resolve { Proceed, Continue, Skip, Cancel };

// Picks the destination name for `source` in `folder`, asking or trashing
// the occupant as the policy says.
Resolve resolve_name(Ctx &ctx, const std::string &source, const std::string &folder, std::string &name) {
    const std::string dest = path_join(folder, name);
    struct stat dst;
    if (::lstat(dest.c_str(), &dst) != 0)
        return Resolve::Proceed;
    struct stat src{};
    const bool have_src = ::lstat(source.c_str(), &src) == 0;
    const bool same_object = have_src && src.st_dev == dst.st_dev && src.st_ino == dst.st_ino;
    ConflictPolicy policy = ctx.policy;
    if (policy == ConflictPolicy::Ask && !same_object) {
        auto f = ctx.impl->cb.on_conflict;
        if (!f) {
            policy = ConflictPolicy::KeepBoth;
        } else {
            OpConflict c;
            c.op = ctx.id;
            c.source = source;
            c.destination = dest;
            c.source_is_dir = have_src && S_ISDIR(src.st_mode);
            c.destination_is_dir = S_ISDIR(dst.st_mode);
            {
                std::lock_guard<std::mutex> lock(ctx.state->m);
                ctx.state->answered = false;
            }
            ctx.impl->poster.post([f, c] { f(c); });
            std::unique_lock<std::mutex> lock(ctx.state->m);
            while (!ctx.state->answered && !ctx.state->cancel.cancelled())
                ctx.state->cv.wait_for(lock, std::chrono::milliseconds(200));
            if (ctx.state->cancel.cancelled() || ctx.state->choice == ConflictChoice::Cancel) {
                ctx.state->cancel.cancel();
                return Resolve::Cancel;
            }
            switch (ctx.state->choice) {
            case ConflictChoice::Skip: policy = ConflictPolicy::Skip; break;
            case ConflictChoice::Replace: policy = ConflictPolicy::Replace; break;
            case ConflictChoice::Continue: policy = ConflictPolicy::Continue; break;
            default: policy = ConflictPolicy::KeepBoth; break;
            }
            if (ctx.state->apply_all)
                ctx.policy = policy;
        }
    }
    // Replacing or continuing an item onto itself (copy into its own folder) keeps both.
    if (policy == ConflictPolicy::Ask ||
        ((policy == ConflictPolicy::Replace || policy == ConflictPolicy::Continue) && same_object))
        policy = ConflictPolicy::KeepBoth;
    // Cannot rsync-merge a folder onto a regular file or vice-versa.
    if (policy == ConflictPolicy::Continue && have_src && (S_ISDIR(src.st_mode) != S_ISDIR(dst.st_mode)))
        policy = ConflictPolicy::KeepBoth;
    switch (policy) {
    case ConflictPolicy::Skip:
        return Resolve::Skip;
    case ConflictPolicy::Continue:
        return Resolve::Continue;
    case ConflictPolicy::Replace: {
        trash::Receipt receipt;
        std::string error;
        const FileId id{dst.st_dev, dst.st_ino, dst.st_mode};
        if (!trash::put(dest, receipt, error, &id)) {
            ctx.error("Couldn't replace " + quoted(dest) + ": " + error);
            return Resolve::Skip;
        }
        ctx.entry.trashed.push_back(receipt);
        return Resolve::Proceed;
    }
    default:
        name = free_name(folder, name);
        return Resolve::Proceed;
    }
}

void scan_size(Ctx &ctx, const std::string &path, uint64_t &bytes, std::size_t &items, std::size_t &budget,
               std::chrono::steady_clock::time_point deadline) {
    if (budget == 0 || ctx.state->cancel.cancelled())
        return;
    if (deadline.time_since_epoch().count() != 0 && std::chrono::steady_clock::now() >= deadline) {
        budget = 0;
        return;
    }
    --budget;
    struct stat st;
    if (::lstat(path.c_str(), &st) != 0)
        return;
    ++items;
    if (S_ISREG(st.st_mode))
        bytes += static_cast<uint64_t>(st.st_size);
    if (!S_ISDIR(st.st_mode))
        return;
    DIR *d = ::opendir(path.c_str());
    if (!d)
        return;
    while (dirent *e = ::readdir(d)) {
        const char *n = e->d_name;
        if (n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0')))
            continue;
        scan_size(ctx, path_join(path, n), bytes, items, budget, deadline);
        if (budget == 0 || ctx.state->cancel.cancelled())
            break;
    }
    ::closedir(d);
}

uint64_t fnv1a64(const std::string &s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string resume_part_path(const std::string &folder, const std::string &src, const struct stat &st) {
    const std::string key = src + "|" + std::to_string(st.st_size) + "|" + std::to_string(platform::stat_mtim(st).tv_sec);
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(fnv1a64(key)));
    return path_join(folder, std::string(".flo-resume-") + hex);
}

std::atomic<unsigned> g_part_counter{0};

// Adaptive writeback pacing for removable media and remote/FUSE mounts so
// dirty page cache stays bounded, progress stays honest, and cancel responds
// quickly instead of stalling inside close().
struct PacedWriter {
    static constexpr std::size_t kInitialWindow = 1u << 20;
    static constexpr std::size_t kMinWindow = 256u << 10;

    int fd = -1;
    platform::WritebackProfile profile{};
    std::size_t window = kInitialWindow;
    uint64_t flushed_offset = 0;
    uint64_t dirty_bytes = 0;

    PacedWriter(int out_fd, uint64_t start_offset)
        : fd(out_fd), profile(platform::writeback_profile_fd(out_fd)), flushed_offset(start_offset) {
        if (profile.pace_limit > 0 && window > profile.pace_limit)
            window = profile.pace_limit;
    }

    bool active() const { return profile.pace_limit > 0; }

    bool note_written(uint64_t n) {
        if (!active())
            return true;
        dirty_bytes += n;
        if (dirty_bytes < window)
            return true;
        const auto t0 = std::chrono::steady_clock::now();
        if (platform::flush_file_range(fd, flushed_offset, dirty_bytes, profile.is_fuse) != 0 &&
            errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
            return false;
        }
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        flushed_offset += dirty_bytes;
        dirty_bytes = 0;
        if (elapsed_ms < 100 && window < profile.pace_limit)
            window = std::min(profile.pace_limit, window * 2);
        else if (elapsed_ms > 400 && window > kMinWindow)
            window = std::max(kMinWindow, window / 2);
        return true;
    }

    bool finish(bool force_sync) {
        if (active() && dirty_bytes > 0) {
            if (platform::sync_fd_data(fd) != 0 && errno != EINVAL && errno != EROFS && errno != EOPNOTSUPP)
                return false;
            flushed_offset += dirty_bytes;
            dirty_bytes = 0;
            return true;
        }
        if (force_sync) {
            if (platform::sync_fd_data(fd) != 0 && errno != EINVAL && errno != EROFS && errno != EOPNOTSUPP)
                return false;
        }
        return true;
    }
};

// Rsync-style check used in Continue / Resume mode: skip a destination regular
// file when it already has the exact same byte size and its mtime is not older
// than the source (within 2 s tolerance for SMB/FAT/Drive). This avoids
// re-uploading already-copied files to remote mounts (like Google Drive) that
// stamp upload time, while still re-copying partial/different-size files or
// source files edited more recently than the destination.
bool file_matches_for_continue(const struct stat &src, const struct stat &dst) {
    if (!S_ISREG(dst.st_mode) || dst.st_size != src.st_size)
        return false;
    if (src.st_size == 0)
        return true;
    const long long src_s = static_cast<long long>(platform::stat_mtim(src).tv_sec);
    const long long dst_s = static_cast<long long>(platform::stat_mtim(dst).tv_sec);
    return dst_s >= src_s - 2;
}

// Publishes a completed temp file `part` to `folder/name`. In resume/continue
// mode, if a stale or different-size regular file already sits at `folder/name`,
// moves the old file to trash first (or atomically renames on remote mounts
// without a usable trash) instead of creating a duplicate "(copy)" file.
std::string publish_copied_file(Ctx &ctx, const std::string &src, const std::string &part, const std::string &folder,
                                const std::string &name) {
    std::string final_name = name;
    for (int attempt = 0; attempt < 100; ++attempt) {
        const std::string target = path_join(folder, final_name);
        if (rename_noreplace(part, target) == 0)
            return final_name;
        if (errno != EEXIST) {
            ctx.error("Couldn't place " + quoted(src) + ": " + std::strerror(errno));
            return {};
        }
        if (ctx.resume_mode && attempt == 0) {
            struct stat cur{};
            if (::lstat(target.c_str(), &cur) == 0 && S_ISREG(cur.st_mode)) {
                trash::Receipt receipt;
                std::string trash_err;
                const FileId cur_id{cur.st_dev, cur.st_ino, cur.st_mode};
                if (trash::put(target, receipt, trash_err, &cur_id)) {
                    ctx.entry.trashed.push_back(receipt);
                    if (rename_noreplace(part, target) == 0)
                        return final_name;
                } else if (::rename(part.c_str(), target.c_str()) == 0) {
                    return final_name;
                }
            }
        }
        final_name = free_name(folder, name);
    }
    return {};
}

// Copies a regular file's data into a hidden partial file in `folder`, then
// publishes it under `name` without replacing anything (or updating stale
// files in resume/continue mode). Returns the final name, or "" (error
// recorded). On a race for the name it takes the next free one.
std::string copy_file(Ctx &ctx, const std::string &src, const struct stat &st, const std::string &folder,
                      const std::string &name, bool *skipped = nullptr,
                      const std::unordered_set<std::string> *dest_existing = nullptr) {
    if (skipped)
        *skipped = false;
    const uint64_t file_total = static_cast<uint64_t>(std::max<off_t>(0, st.st_size));
    ctx.progress.file_bytes_done = 0;
    ctx.progress.file_bytes_total = file_total;

    // In continue/resume mode, skip already-finished files matching size and mtime.
    if (ctx.resume_mode && (!dest_existing || dest_existing->count(name) > 0)) {
        ctx.progress.checking = true;
        ctx.report_progress();
        struct stat existing{};
        const std::string dest_path = path_join(folder, name);
        if (::lstat(dest_path.c_str(), &existing) == 0 && file_matches_for_continue(st, existing)) {
            if (skipped)
                *skipped = true;
            ++ctx.progress.skipped_items;
            ctx.add_skipped_bytes(file_total);
            ctx.report_progress();
            return name;
        }
    }
    ctx.progress.checking = false;

    const bool keep_for_resume = ctx.kind == OpKind::Copy || ctx.kind == OpKind::Move;
    const std::string part =
        keep_for_resume ? resume_part_path(folder, src, st)
                        : path_join(folder, ".flo-part-" + std::to_string(::getpid()) + "-" +
                                                std::to_string(g_part_counter++));
    const bool part_may_exist = !dest_existing || dest_existing->count(path_basename(part)) > 0;

    // Fast path: path-based CoW clone (APFS clonefile on macOS).
    if (!ctx.resume_mode || !part_may_exist || !exists_nofollow(part)) {
        if (keep_for_resume && part_may_exist)
            ::unlink(part.c_str());
        if (platform::clone_file_path(src, part)) {
            ::chmod(part.c_str(), st.st_mode & 07777);
            const timespec times[2] = {platform::stat_atim(st), platform::stat_mtim(st)};
            ::utimensat(AT_FDCWD, part.c_str(), times, AT_SYMLINK_NOFOLLOW);
            ctx.add_bytes(file_total);
            ctx.report_progress();
            const std::string published = publish_copied_file(ctx, src, part, folder, name);
            if (!published.empty())
                return published;
            ::unlink(part.c_str());
            return {};
        }
    }

    const int in = ::open(src.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
    if (in < 0) {
        ctx.error("Couldn't read " + quoted(src) + ": " + std::strerror(errno));
        return {};
    }

    int out = -1;
    uint64_t resume_offset = 0;
    if (ctx.resume_mode && keep_for_resume && part_may_exist) {
        struct stat pst{};
        if (::lstat(part.c_str(), &pst) == 0 && S_ISREG(pst.st_mode) && pst.st_size > 0 && pst.st_size < st.st_size) {
            int fd = ::open(part.c_str(), O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC);
            if (fd >= 0 && ::lseek(in, pst.st_size, SEEK_SET) == pst.st_size) {
                out = fd;
                resume_offset = static_cast<uint64_t>(pst.st_size);
                ctx.add_skipped_bytes(resume_offset);
                ctx.report_progress();
            } else {
                if (fd >= 0)
                    ::close(fd);
                ::lseek(in, 0, SEEK_SET);
                ::unlink(part.c_str());
            }
        }
    }
    if (out < 0) {
        if (keep_for_resume && part_may_exist)
            ::unlink(part.c_str());
        out = ::open(part.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (out < 0 && errno == EEXIST && keep_for_resume) {
            ::unlink(part.c_str());
            out = ::open(part.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        }
    }
    if (out < 0) {
        ctx.error("Couldn't write in " + folder + ": " + std::strerror(errno));
        ::close(in);
        return {};
    }
    bool ok = true;
    bool was_cancelled = false;
    bool cloned = false;
    PacedWriter pacer(out, resume_offset);

    // Fast path: fd-based CoW clone (FICLONE on Linux Btrfs/XFS).
    if (resume_offset == 0 && platform::clone_file_fd(in, out)) {
        cloned = true;
        ctx.add_bytes(file_total);
        ctx.report_progress();
    }

    bool use_cfr = (resume_offset == 0);
    std::vector<char> buf;
    for (; !cloned;) {
        if (ctx.cancelled()) {
            ok = false;
            was_cancelled = true;
            break;
        }
        ssize_t n = -1;
        if (use_cfr) {
            const std::size_t chunk = pacer.active() ? std::min<std::size_t>(1u << 20, pacer.window) : (1u << 20);
            n = platform::copy_file_fast(in, out, chunk);
            if (n < 0 && (errno == EXDEV || errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP ||
                          errno == EBADF)) {
                use_cfr = false;
                continue;
            }
        } else {
            if (buf.empty())
                buf.resize(256u << 10);
            n = ::read(in, buf.data(), buf.size());
            if (n > 0) {
                ssize_t done = 0;
                while (done < n) {
                    const ssize_t w = ::write(out, buf.data() + done, static_cast<std::size_t>(n - done));
                    if (w < 0 && errno == EINTR)
                        continue;
                    if (w <= 0) {
                        n = -1;
                        break;
                    }
                    done += w;
                }
            }
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            ctx.error("Couldn't copy " + quoted(src) + ": " + std::strerror(errno));
            ok = false;
            break;
        }
        if (n == 0)
            break;
        if (!pacer.note_written(static_cast<uint64_t>(n))) {
            ctx.error("Couldn't flush " + quoted(src) + ": " + std::strerror(errno));
            ok = false;
            break;
        }
        ctx.add_bytes(static_cast<uint64_t>(n));
        ctx.report_progress();
    }
    if (ok) {
        // Folio keeps permissions; the modification time is kept too.
        ::fchmod(out, st.st_mode & 07777);
        const timespec times[2] = {platform::stat_atim(st), platform::stat_mtim(st)};
        ::futimens(out, times);
        bool force_sync = false;
        if (ctx.sync_on_close) {
            ++ctx.pending_syncs;
            if (ctx.pending_syncs >= 64) {
                force_sync = true;
                ctx.pending_syncs = 0;
            }
        }
        if (!pacer.finish(force_sync)) {
            ctx.error("Couldn't flush " + quoted(src) + ": " + std::strerror(errno));
            ok = false;
        }
    }
    if (::close(out) != 0 && ok) {
        ctx.error("Couldn't finish writing " + quoted(src) + ".");
        ok = false;
    }
    ::close(in);
    if (ok) {
        const std::string published = publish_copied_file(ctx, src, part, folder, name);
        if (!published.empty())
            return published;
    }
    // Keep partial file on cancel so Resume can continue mid-file; delete on error.
    if (!was_cancelled || !keep_for_resume)
        ::unlink(part.c_str());
    return {};
}

// Copies `src` (files, folders, links as links) to folder/name. Returns the
// created name ("" when nothing was created). `ok` turns false on any error
// or cancel inside. When `track_created_children` is true (merging into an
// existing directory in Continue/Resume mode), each newly written child is
// recorded individually for undo so Undo never trashes pre-existing files.
std::string copy_entry(Ctx &ctx, const std::string &src, const std::string &folder, const std::string &name,
                       bool &ok, int depth = 0, const std::string &rel_folder = {},
                       bool track_created_children = false, bool *reused_root = nullptr,
                       const std::unordered_set<std::string> *dest_existing = nullptr) {
    struct stat st;
    if (::lstat(src.c_str(), &st) != 0) {
        ctx.error(quoted(src) + " is no longer there.");
        ok = false;
        return {};
    }
    ctx.progress.current = path_basename(src);
    if (!rel_folder.empty())
        ctx.progress.current_folder = rel_folder;
    if (depth > 200) {
        ctx.error(quoted(src) + " is nested too deeply.");
        ok = false;
        return {};
    }
    if (S_ISLNK(st.st_mode)) {
        char target[4096];
        const ssize_t n = ::readlink(src.c_str(), target, sizeof target - 1);
        if (n < 0) {
            ctx.error("Couldn't read the link " + quoted(src) + ".");
            ok = false;
            return {};
        }
        target[n] = '\0';
        if (ctx.resume_mode && (!dest_existing || dest_existing->count(name) > 0)) {
            ctx.progress.checking = true;
            ctx.report_progress();
            if (exists_nofollow(path_join(folder, name))) {
                if (depth == 0 && reused_root)
                    *reused_root = true;
                ++ctx.progress.skipped_items;
                ctx.add_item();
                ctx.report_progress();
                return name;
            }
        }
        ctx.progress.checking = false;
        std::string final_name = name;
        for (int attempt = 0; attempt < 100; ++attempt) {
            const std::string dest_link = path_join(folder, final_name);
            if (::symlink(target, dest_link.c_str()) == 0) {
                if (track_created_children) {
                    CreatedRecord rec;
                    if (record_created(dest_link, rec))
                        ctx.entry.created.push_back(rec);
                }
                ctx.add_item();
                return final_name;
            }
            if (errno != EEXIST)
                break;
            final_name = free_name(folder, name);
        }
        ctx.error("Couldn't copy the link " + quoted(src) + ": " + std::strerror(errno));
        ok = false;
        return {};
    }
    if (S_ISREG(st.st_mode)) {
        bool skipped = false;
        const std::string made = copy_file(ctx, src, st, folder, name, &skipped, dest_existing);
        if (made.empty()) {
            ok = false;
        } else {
            if (skipped && depth == 0 && reused_root)
                *reused_root = true;
            if (!skipped && track_created_children) {
                CreatedRecord rec;
                if (record_created(path_join(folder, made), rec))
                    ctx.entry.created.push_back(rec);
            }
            ctx.add_item();
        }
        return made;
    }
    if (!S_ISDIR(st.st_mode)) {
        ctx.error(quoted(src) + " is a special file and wasn't copied.");
        ok = false;
        return {};
    }
    DIR *d = ::opendir(src.c_str());
    if (!d) {
        ctx.error("Couldn't read " + quoted(src) + ": " + std::strerror(errno));
        ok = false;
        return {};
    }
    std::vector<std::string> names;
    while (dirent *e = ::readdir(d)) {
        const char *n = e->d_name;
        if (n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0')))
            continue;
        names.emplace_back(n);
    }
    ::closedir(d);

    std::string final_name = name;
    bool made = false;
    bool reused_dir = false;
    const bool may_exist_dir = !dest_existing || dest_existing->count(name) > 0;
    if (ctx.resume_mode && may_exist_dir) {
        ctx.progress.checking = true;
        ctx.report_progress();
    }
    if (ctx.resume_mode && may_exist_dir && is_dir_nofollow(path_join(folder, name))) {
        made = true;
        reused_dir = true;
        if (depth == 0 && reused_root)
            *reused_root = true;
    } else {
        ctx.progress.checking = false;
        for (int attempt = 0; attempt < 100; ++attempt) {
            if (::mkdir(path_join(folder, final_name).c_str(), (st.st_mode & 07777) | 0700) == 0) {
                made = true;
                break;
            }
            if (errno != EEXIST)
                break;
            final_name = free_name(folder, name);
        }
    }
    if (!made) {
        ctx.error("Couldn't create " + quoted(path_join(folder, name)) + ": " + std::strerror(errno));
        ok = false;
        return {};
    }
    ctx.add_item();
    const std::string dest = path_join(folder, final_name);
    if (!reused_dir && track_created_children) {
        CreatedRecord rec;
        if (record_created(dest, rec))
            ctx.entry.created.push_back(rec);
    }
    // Pre-list an existing destination directory once so missing children skip
    // per-file remote lstat() round-trips in Continue / Resume mode.
    std::unordered_set<std::string> child_existing;
    const std::unordered_set<std::string> *child_existing_ptr = nullptr;
    if (ctx.resume_mode) {
        if (!reused_dir) {
            child_existing_ptr = &child_existing;
        } else if (DIR *dd = ::opendir(dest.c_str())) {
            while (dirent *de = ::readdir(dd)) {
                const char *dn = de->d_name;
                if (dn[0] == '.' && (dn[1] == '\0' || (dn[1] == '.' && dn[2] == '\0')))
                    continue;
                child_existing.emplace(dn);
            }
            ::closedir(dd);
            child_existing_ptr = &child_existing;
        }
    }
    const bool child_track = reused_dir;
    const std::string sub_rel = rel_folder.empty() ? final_name : (rel_folder + "/" + final_name);
    const std::string prev_folder = ctx.progress.current_folder;
    const std::size_t prev_fd = ctx.progress.folder_items_done;
    const std::size_t prev_ft = ctx.progress.folder_items_total;
    ctx.progress.current_folder = sub_rel;
    ctx.progress.folder_items_done = 0;
    ctx.progress.folder_items_total = names.size();
    ctx.report_progress();

    for (const auto &n : names) {
        if (ctx.cancelled()) {
            ok = false;
            break;
        }
        copy_entry(ctx, path_join(src, n), dest, n, ok, depth + 1, sub_rel, child_track, nullptr, child_existing_ptr);
        ++ctx.progress.folder_items_done;
        ctx.progress.current_folder = sub_rel;
        ctx.report_progress();
    }
    ctx.progress.current_folder = prev_folder;
    ctx.progress.folder_items_done = prev_fd;
    ctx.progress.folder_items_total = prev_ft;
    if (!reused_dir) {
        ::chmod(dest.c_str(), st.st_mode & 07777);
        const timespec times[2] = {platform::stat_atim(st), platform::stat_mtim(st)};
        ::utimensat(AT_FDCWD, dest.c_str(), times, AT_SYMLINK_NOFOLLOW);
    }
    return final_name;
}

// Whether `folder` is `path` or inside it, wherever links lead (a link at
// `path` itself is copied as a link, so it doesn't count).
bool folder_inside(const std::string &folder, const std::string &path) {
    struct stat st;
    if (::lstat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
        return false;
    const std::string self = real_path(path), target = real_path(folder);
    return !self.empty() && !target.empty() && path_inside(target, self);
}

bool folder_ok(Ctx &ctx, const std::string &folder) {
    if (!is_dir(folder)) {
        ctx.error(folder + " is not a folder.");
        return false;
    }
    // Only Delete puts things in the trash, with the note Restore needs.
    if (trash::in_trash(folder)) {
        ctx.error("Files can't be put in the trash this way; use Delete.");
        return false;
    }
    return true;
}

void transfer(Ctx &ctx, const std::vector<std::string> &input, const std::string &folder_in, int mode /*0 copy,1 move,2 drop*/,
              bool same_folder_copies = false, bool resume_mode = false) {
    const std::string folder = clean_path(absolute_path(folder_in));
    if (!folder_ok(ctx, folder))
        return;
    ctx.resume_mode = resume_mode;
    const auto paths = outermost_paths(input);
    const bool any_remote = !paths.empty() && network_location(paths[0]);
    std::size_t budget = any_remote ? 2500 : 100000;
    const auto deadline = any_remote ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(3000))
                                     : std::chrono::steady_clock::time_point{};
    ctx.progress.scanning = true;
    ctx.progress.items_total = 0;
    ctx.progress.bytes_total = 0;
    ctx.progress.parts.clear();
    ctx.report_progress(true);

    for (const auto &p : paths) {
        PartProgress pp;
        pp.name = path_basename(p);
        if (!ctx.state->cancel.cancelled())
            scan_size(ctx, p, pp.bytes_total, pp.items_total, budget, deadline);
        ctx.progress.bytes_total += pp.bytes_total;
        ctx.progress.items_total += pp.items_total;
        ctx.progress.parts.push_back(std::move(pp));
    }
    if (budget == 0) {
        // Remote/huge tree exceeded scan budget: start copying immediately without blocking.
        ctx.progress.bytes_total = 0;
    }
    ctx.progress.scanning = false;
    ctx.report_progress(true);

    struct stat fst;
    ::stat(folder.c_str(), &fst);
    ctx.result.folder = folder;
    for (std::size_t idx = 0; idx < paths.size(); ++idx) {
        const std::string &src = paths[idx];
        if (ctx.cancelled())
            break;
        ctx.active_part = static_cast<int>(idx);
        if (idx < ctx.progress.parts.size())
            ctx.progress.parts[idx].state = 1;
        ctx.progress.current_folder = path_basename(src);
        // A report copies every part: one per item is fine for a few items,
        // quadratic for thousands. Those follow the clock.
        ctx.report_progress(ctx.progress.parts.size() <= 16);

        struct stat st;
        if (::lstat(src.c_str(), &st) != 0) {
            ctx.error(quoted(src) + " is no longer there.");
            if (idx < ctx.progress.parts.size())
                ctx.progress.parts[idx].state = 3;
            continue;
        }
        bool move = !resume_mode && (mode == 1 || (mode == 2 && st.st_dev == fst.st_dev));
        if (move && clean_path(path_dirname(src)) == folder && !same_folder_copies) {
            if (idx < ctx.progress.parts.size())
                ctx.progress.parts[idx].state = 2;
            continue;
        }
        if (folder_inside(folder, src)) {
            ctx.error("Can't put " + quoted(src) + " inside itself.");
            if (idx < ctx.progress.parts.size())
                ctx.progress.parts[idx].state = 3;
            continue;
        }
        std::string name = path_basename(src);
        bool continue_item = resume_mode;
        if (!resume_mode) {
            const Resolve r = resolve_name(ctx, src, folder, name);
            if (r == Resolve::Cancel)
                break;
            if (r == Resolve::Skip) {
                if (idx < ctx.progress.parts.size())
                    ctx.progress.parts[idx].state = 2;
                continue;
            }
            if (r == Resolve::Continue)
                continue_item = true;
        }
        const std::string dest = path_join(folder, name);
        const FileId src_id{st.st_dev, st.st_ino, st.st_mode};
        if (move && !continue_item) {
            if (rename_noreplace(src, dest) == 0) {
                ctx.entry.moved.push_back({src, dest, src_id});
                ctx.result.created.push_back(dest);
                ctx.add_item();
                if (S_ISREG(st.st_mode))
                    ctx.add_bytes(static_cast<uint64_t>(st.st_size));
                if (idx < ctx.progress.parts.size())
                    ctx.progress.parts[idx].state = 2;
                ctx.report_progress();
                continue;
            }
            if (errno != EXDEV) {
                ctx.error("Couldn't move " + quoted(src) + ": " + std::strerror(errno));
                if (idx < ctx.progress.parts.size())
                    ctx.progress.parts[idx].state = 3;
                continue;
            }
        }
        bool ok = true;
        bool reused_root = false;
        const bool prev_resume = ctx.resume_mode;
        ctx.resume_mode = continue_item;
        ctx.progress.checking = continue_item;
        if (continue_item)
            ctx.report_progress(ctx.progress.parts.size() <= 16);
        ctx.sync_on_close = move;
        ctx.pending_syncs = 0;
        const std::string made = copy_entry(ctx, src, folder, name, ok, 0, {}, false, &reused_root);
        ctx.progress.checking = false;
        ctx.sync_on_close = false;
        ctx.resume_mode = prev_resume;
        if (!made.empty()) {
            const std::string made_path = path_join(folder, made);
            if (!reused_root) {
                CreatedRecord rec;
                if (record_created(made_path, rec))
                    ctx.entry.created.push_back(rec);
            }
            ctx.result.created.push_back(made_path);
        }
        if (idx < ctx.progress.parts.size())
            ctx.progress.parts[idx].state = (ok && !made.empty()) ? 2 : 3;
        if (!ok || made.empty()) {
            if (move && !made.empty())
                ctx.error("Copied only part of " + quoted(src) + "; the original was left where it was.");
            continue;
        }
        if (move) {
            // Ensure cross-filesystem move data is flushed before removing the original.
            const int dfd = ::open(path_join(folder, made).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (dfd >= 0) {
                (void)platform::sync_fd_data(dfd);
                ::close(dfd);
            }
            trash::Receipt receipt;
            std::string error;
            if (trash::put(src, receipt, error, &src_id))
                ctx.entry.trashed.push_back(receipt);
            else
                ctx.error("Copied " + quoted(src) + ", but couldn't move the original to the trash: " + error);
        }
    }
    ctx.active_part = -1;
    ctx.progress.checking = false;
    // Remember cancelled or interrupted (e.g. network drop) copy so the user can click Resume later.
    if ((ctx.state->cancel.cancelled() || !ctx.result.errors.empty()) && (mode == 0 || resume_mode) && !paths.empty()) {
        std::lock_guard<std::mutex> lock(ctx.impl->mutex);
        ctx.impl->resumable = ResumableOp{OpKind::Copy, paths, folder, ctx.progress.bytes_done,
                                          ctx.progress.bytes_total, ctx.progress.items_done, ctx.progress.items_total};
        ctx.result.resumable = true;
    } else if (resume_mode && !ctx.state->cancel.cancelled() && ctx.result.errors.empty()) {
        std::lock_guard<std::mutex> lock(ctx.impl->mutex);
        ctx.impl->resumable = ResumableOp{};
    }
    ctx.report_progress(true);
}

void run_compress(Ctx &ctx, const std::vector<std::string> &input) {
    const auto paths = outermost_paths(input);
    if (paths.empty())
        return;
    // Search results and Recents can span folders: the archive goes in the
    // deepest folder holding them all, with their paths from there.
    std::string folder = path_dirname(paths.front());
    for (const auto &p : paths)
        while (!path_inside(path_dirname(p), folder))
            folder = path_dirname(folder);
    const std::string bsdtar = xdg::find_program("bsdtar");
    if (bsdtar.empty()) {
        ctx.error("Compressing needs bsdtar, from the libarchive package.");
        return;
    }
    // bsdtar writes into a hidden folder of its own beside the archive, so a
    // half-written archive stays out of sight.
    std::string tmpl = path_join(folder, ".flo-compress-XXXXXX");
    if (!::mkdtemp(&tmpl[0])) {
        ctx.error("Couldn't compress in " + folder + ": " + std::strerror(errno));
        return;
    }
    const std::string archive = archive_name_for(paths, folder);
    std::vector<std::string> argv{bsdtar, "-a", "-cf", path_join(tmpl, archive), "-C", folder, "--"};
    for (const auto &p : paths)
        argv.push_back(p == folder ? "." : p.substr(folder == "/" ? 1 : folder.size() + 1));
    ctx.progress.current = archive;
    ctx.report_progress(true);
    RunOptions opt;
    opt.timeout_ms = -1;
    opt.cancel = &ctx.state->cancel;
    opt.max_output = 64 * 1024;
    const ProcessResult r = run_process(argv, opt);
    const std::string made = path_join(tmpl, archive);
    if (r.ok()) {
        std::string name = archive;
        for (int attempt = 0; attempt < 100; ++attempt) {
            if (rename_noreplace(made, path_join(folder, name)) == 0) {
                CreatedRecord rec;
                if (record_created(path_join(folder, name), rec))
                    ctx.entry.created.push_back(rec);
                ctx.result.created.push_back(path_join(folder, name));
                ctx.result.folder = folder;
                break;
            }
            if (errno != EEXIST)
                break;
            name = archive_name_for(paths, folder);
        }
    } else if (r.cancelled) {
        ctx.result.cancelled = true;
    } else {
        std::string why = r.err;
        while (!why.empty() && (why.back() == '\n' || why.back() == ' '))
            why.pop_back();
        ctx.error("Couldn't compress: " + (why.empty() ? std::string("bsdtar failed") : why));
    }
    ::unlink(made.c_str());  // a leftover partial archive this op wrote
    ::rmdir(tmpl.c_str());   // empty by now; never removed with contents
}

void run_extract(Ctx &ctx, const std::string &archive_in) {
    const std::string archive = absolute_path(archive_in);
    const std::string folder = path_dirname(archive);
    struct stat st;
    if (::stat(archive.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        ctx.error(quoted(archive) + " is not an archive file.");
        return;
    }
    if (!folder_ok(ctx, folder))
        return;
    const std::string bsdtar = xdg::find_program("bsdtar");
    if (bsdtar.empty()) {
        ctx.error("Extracting needs bsdtar, from the libarchive package.");
        return;
    }
    std::string tmpl = path_join(folder, ".flo-extract-XXXXXX");
    if (!::mkdtemp(&tmpl[0])) {
        ctx.error("Couldn't extract in " + folder + ": " + std::strerror(errno));
        return;
    }
    ctx.progress.current = path_basename(archive);
    ctx.report_progress(true);
    // bsdtar refuses absolute paths and ".." and won't write through links
    // unless told to (-P), so nothing lands outside the hidden folder.
    RunOptions opt;
    opt.timeout_ms = -1;
    opt.cancel = &ctx.state->cancel;
    opt.max_output = 64 * 1024;
    const ProcessResult r = run_process({bsdtar, "-xf", archive, "-C", tmpl, "--no-same-owner"}, opt);
    std::vector<std::string> names;
    if (DIR *d = ::opendir(tmpl.c_str())) {
        while (dirent *e = ::readdir(d)) {
            const char *n = e->d_name;
            if (!(n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0'))))
                names.emplace_back(n);
        }
        ::closedir(d);
    }
    auto discard_partial = [&] {
        // What a failed or cancelled extraction left goes to the trash, not
        // away for good; an empty folder is simply removed.
        if (names.empty()) {
            ::rmdir(tmpl.c_str());
            return;
        }
        trash::Receipt receipt;
        std::string error;
        if (!trash::put(tmpl, receipt, error))
            ctx.error("The partial extraction was left in " + tmpl + ".");
    };
    if (!r.ok()) {
        if (r.cancelled)
            ctx.result.cancelled = true;
        else
            ctx.error("Couldn't extract " + quoted(archive) + ": " +
                      (r.err.empty() ? std::string("bsdtar failed") : r.err.substr(0, r.err.find('\n'))));
        discard_partial();
        return;
    }
    std::string target;
    if (names.size() == 1) {
        const std::string inner = path_join(tmpl, names[0]);
        for (int attempt = 0; attempt < 100; ++attempt) {
            const std::string name = free_name(folder, names[0]);
            if (rename_noreplace(inner, path_join(folder, name)) == 0) {
                target = path_join(folder, name);
                break;
            }
            if (errno != EEXIST)
                break;
        }
        ::rmdir(tmpl.c_str());
    } else {
        std::string stem = path_basename(archive);
        const std::size_t dot = extension_start(stem, false);
        if (dot != std::string::npos && dot > 0)
            stem = stem.substr(0, dot);
        // mkdtemp made it 0700; a plain new folder gets the usual mode.
        ::chmod(tmpl.c_str(), 0777 & ~current_umask());
        for (int attempt = 0; attempt < 100; ++attempt) {
            const std::string name = free_name(folder, stem);
            if (rename_noreplace(tmpl, path_join(folder, name)) == 0) {
                target = path_join(folder, name);
                break;
            }
            if (errno != EEXIST)
                break;
        }
    }
    if (target.empty()) {
        ctx.error("Couldn't place what was extracted; it is in " + tmpl + ".");
        return;
    }
    CreatedRecord rec;
    if (record_created(target, rec))
        ctx.entry.created.push_back(rec);
    ctx.result.created.push_back(target);
    ctx.result.folder = folder;
}

} // namespace

// ---------------------------------------------------------------------------

FileOps::FileOps(EventQueue &queue, FileOpsCallbacks callbacks) : impl_(std::make_shared<Impl>()) {
    impl_->poster = queue.poster();
    impl_->cb = std::move(callbacks);
    impl_->self = impl_;
}

FileOps::~FileOps() { cancel_all(); }

bool FileOps::busy() const { return impl_->active.load() > 0; }

void FileOps::cancel(uint64_t op) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->ops.find(op);
    if (it == impl_->ops.end())
        return;
    it->second->cancel.cancel();
    it->second->cv.notify_all();
    wake(*it->second);
}

void FileOps::cancel_all() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (auto &kv : impl_->ops) {
        kv.second->cancel.cancel();
        kv.second->cv.notify_all();
        wake(*kv.second);
    }
}

bool FileOps::pause(uint64_t op, bool on) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->ops.find(op);
    if (it == impl_->ops.end() || impl_->running.load() != op || it->second->cancel.cancelled())
        return false;
    {
        std::lock_guard<std::mutex> plock(it->second->pm);
        it->second->paused = on;
    }
    it->second->pcv.notify_all();
    return true;
}

bool FileOps::paused(uint64_t op) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto it = impl_->ops.find(op);
    return it != impl_->ops.end() && it->second->paused.load();
}

std::size_t FileOps::pending() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::size_t n = 0;
    for (const auto &kv : impl_->ops)
        n += kv.first != impl_->running.load() && !kv.second->cancel.cancelled();
    return n;
}

std::size_t FileOps::clear_pending() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::size_t n = 0;
    for (auto &kv : impl_->ops)
        if (kv.first != impl_->running.load() && !kv.second->cancel.cancelled()) {
            kv.second->cancel.cancel();
            ++n;
        }
    return n;
}

void FileOps::resolve_conflict(uint64_t op, ConflictChoice choice, bool apply_to_all) {
    std::shared_ptr<OpState> s;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        auto it = impl_->ops.find(op);
        if (it == impl_->ops.end())
            return;
        s = it->second;
    }
    std::lock_guard<std::mutex> lock(s->m);
    s->answered = true;
    s->choice = choice;
    s->apply_all = apply_to_all;
    s->cv.notify_all();
}

// Queues `work`, which fills the context; finishing (history, result) is common.
static uint64_t enqueue(const std::shared_ptr<FileOps::Impl> &impl, OpKind kind, ConflictPolicy policy,
                        std::function<void(Ctx &)> work) {
    auto state = std::make_shared<OpState>();
    uint64_t id;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        id = impl->next_id++;
        impl->ops[id] = state;
    }
    impl->active++;
    std::weak_ptr<FileOps::Impl> weak = impl;
    impl->exec.run([weak, id, kind, policy, state, work] {
        auto self = weak.lock();
        if (!self)
            return;
        self->running = id;
        Ctx ctx{self.get(), id, kind, state, policy, {}, {}, {}, {}};
        ctx.result.op = id;
        ctx.result.kind = kind;
        ctx.progress.op = id;
        ctx.progress.kind = kind;
        if (!ctx.cancelled())
            work(ctx);
        self->running = 0;
        ctx.result.cancelled = ctx.result.cancelled || ctx.state->cancel.cancelled();
        ctx.result.ok = ctx.result.errors.empty() && !ctx.result.cancelled;
        if (!ctx.entry.empty()) {
            ctx.entry.fence_ns = take_fence();
            if (!self->history.push(std::move(ctx.entry)))
                ctx.result.errors.push_back("Too many items to undo this later.");
            self->post_history();
        }
        {
            std::lock_guard<std::mutex> lock(self->mutex);
            self->ops.erase(id);
        }
        self->active--;
        auto done = self->cb.on_done;
        if (done) {
            OpResult r = std::move(ctx.result);
            self->poster.post([done, r] { done(r); });
        }
    });
    return id;
}

uint64_t FileOps::copy(std::vector<std::string> paths, std::string folder, ConflictPolicy policy) {
    return enqueue(impl_, OpKind::Copy, policy, [paths, folder](Ctx &ctx) {
        ctx.entry.label = items_label("Copy", paths);
        transfer(ctx, paths, folder, 0);
    });
}

uint64_t FileOps::copy_resume(std::vector<std::string> paths, std::string folder) {
    return enqueue(impl_, OpKind::Copy, ConflictPolicy::Skip, [paths, folder](Ctx &ctx) {
        ctx.entry.label = items_label("Copy", paths);
        transfer(ctx, paths, folder, 0, false, true);
    });
}

ResumableOp FileOps::last_resumable() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->resumable;
}

uint64_t FileOps::resume_last() {
    ResumableOp r;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        r = impl_->resumable;
        impl_->resumable = ResumableOp{};
    }
    if (!r.valid())
        return 0;
    return copy_resume(std::move(r.paths), std::move(r.folder));
}

void FileOps::clear_resumable() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->resumable = ResumableOp{};
}

uint64_t FileOps::move(std::vector<std::string> paths, std::string folder, ConflictPolicy policy) {
    return enqueue(impl_, OpKind::Move, policy, [paths, folder](Ctx &ctx) {
        ctx.entry.label = items_label("Move", paths);
        transfer(ctx, paths, folder, 1);
    });
}

uint64_t FileOps::paste(std::vector<std::string> paths, std::string folder, bool cut, ConflictPolicy policy) {
    return cut ? move(std::move(paths), std::move(folder), policy) : copy(std::move(paths), std::move(folder), policy);
}

uint64_t FileOps::drop(std::vector<std::string> paths, std::string folder, ConflictPolicy policy) {
    return enqueue(impl_, OpKind::Move, policy, [paths, folder](Ctx &ctx) {
        ctx.entry.label = items_label("Move", paths);
        transfer(ctx, paths, folder, 2);
    });
}

uint64_t FileOps::duplicate(std::vector<std::string> paths) {
    return enqueue(impl_, OpKind::Duplicate, ConflictPolicy::KeepBoth, [paths](Ctx &ctx) {
        ctx.entry.label = items_label("Duplicate", paths);
        for (const auto &p : outermost_paths(paths)) {
            if (ctx.cancelled())
                break;
            transfer(ctx, {p}, path_dirname(p), 0, true);
        }
    });
}

uint64_t FileOps::rename(std::string path, std::string new_name) {
    return enqueue(impl_, OpKind::Rename, ConflictPolicy::KeepBoth, [path, new_name](Ctx &ctx) {
        const std::string from = absolute_path(path);
        std::string name = new_name;
        // Surrounding spaces are a typo, not part of the name (Folio).
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t'))
            name.pop_back();
        while (!name.empty() && (name.front() == ' ' || name.front() == '\t'))
            name.erase(0, 1);
        if (name.empty() || name == path_basename(from))
            return;
        if (!valid_file_name(name)) {
            ctx.error("A name can't contain \"/\".");
            return;
        }
        const std::string folder = path_dirname(from);
        const std::string to = path_join(folder, name);
        FileId id, other;
        if (!lstat_id(from, id)) {
            ctx.error(quoted(from) + " is no longer there.");
            return;
        }
        int r = rename_noreplace(from, to);
        // Changing only the case on a drive that ignores case: the "taken"
        // name is the item itself.
        if (r != 0 && errno == EEXIST && lstat_id(to, other) && other == id)
            r = ::rename(from.c_str(), to.c_str());
        if (r != 0) {
            ctx.error(errno == EEXIST ? name + " already exists here." : "Couldn't rename " + quoted(from) + ".");
            return;
        }
        ctx.entry.label = "Rename " + quoted(from) + " to " + quoted(to);
        ctx.entry.moved.push_back({from, to, id});
        ctx.result.created.push_back(to);
        ctx.result.folder = folder;
    });
}

uint64_t FileOps::new_folder(std::string folder, std::string name) {
    return enqueue(impl_, OpKind::NewFolder, ConflictPolicy::KeepBoth, [folder, name](Ctx &ctx) {
        const std::string f = absolute_path(folder);
        if (!folder_ok(ctx, f))
            return;
        if (!name.empty() && !valid_file_name(name)) {
            ctx.error("A name can't contain \"/\".");
            return;
        }
        for (int n = 1; n < 10000; ++n) {
            const std::string candidate =
                !name.empty() ? (n == 1 ? name : copy_name(name, true, n - 1))
                              : (n == 1 ? std::string("New Folder") : "New Folder " + std::to_string(n));
            const std::string path = path_join(f, candidate);
            if (::mkdir(path.c_str(), 0777) == 0) {
                CreatedRecord rec;
                if (record_created(path, rec, true))
                    ctx.entry.created.push_back(rec);
                ctx.entry.label = "New folder " + quoted(path);
                ctx.result.created.push_back(path);
                ctx.result.folder = f;
                return;
            }
            if (errno != EEXIST) {
                ctx.error("Couldn't create a folder here: " + std::string(std::strerror(errno)));
                return;
            }
        }
    });
}

uint64_t FileOps::new_folder_path(std::string path) {
    return enqueue(impl_, OpKind::NewFolder, ConflictPolicy::KeepBoth, [path](Ctx &ctx) {
        const std::string full = clean_path(absolute_path(path));
        std::vector<std::string> missing; // outermost last
        std::string at = full;
        while (!exists_nofollow(at) && path_dirname(at) != at) {
            missing.push_back(at);
            at = path_dirname(at);
        }
        if (!folder_ok(ctx, at))
            return;
        std::string outermost;
        for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
            if (::mkdir(it->c_str(), 0777) == 0) {
                if (outermost.empty())
                    outermost = *it;
            } else if (errno != EEXIST || !is_dir(*it)) {
                ctx.error("Couldn't create a folder here: " + std::string(std::strerror(errno)));
                break;
            }
        }
        if (!outermost.empty()) {
            // The outermost folder stands for all of them: undo checks that
            // nothing inside changed.
            CreatedRecord rec;
            if (record_created(outermost, rec, outermost == full))
                ctx.entry.created.push_back(rec);
            ctx.entry.label = "New folder " + quoted(full);
        }
        if (ctx.result.errors.empty())
            ctx.result.created.push_back(full);
        ctx.result.folder = path_dirname(full);
    });
}

uint64_t FileOps::new_file(std::string folder, std::string name) {
    return enqueue(impl_, OpKind::NewFile, ConflictPolicy::KeepBoth, [folder, name](Ctx &ctx) {
        const std::string f = absolute_path(folder);
        if (!folder_ok(ctx, f))
            return;
        if (!valid_file_name(name)) {
            ctx.error("A name can't contain \"/\".");
            return;
        }
        const std::string path = path_join(f, name);
        // Never replaces and never writes through a link: the name must be free.
        int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
        if (fd < 0) {
            ctx.error(errno == EEXIST ? quoted(path) + " already exists."
                                      : "Couldn't create a file here: " + std::string(std::strerror(errno)));
            return;
        }
        // The record comes from the handle the operation itself holds.
        struct stat st;
        if (::fstat(fd, &st) == 0) {
            CreatedRecord rec;
            rec.path = path;
            rec.id = FileId{st.st_dev, st.st_ino, st.st_mode};
            rec.size = static_cast<int64_t>(st.st_size);
            rec.mtime_ns = timespec_ns(platform::stat_mtim(st));
            ctx.entry.created.push_back(rec);
            ctx.entry.label = "New file " + quoted(path);
        }
        ::close(fd);
        ctx.result.created.push_back(path);
        ctx.result.folder = f;
    });
}

uint64_t FileOps::compress(std::vector<std::string> paths) {
    return enqueue(impl_, OpKind::Compress, ConflictPolicy::KeepBoth, [paths](Ctx &ctx) {
        run_compress(ctx, paths);
        if (!ctx.result.created.empty())
            ctx.entry.label = "Compress into " + quoted(ctx.result.created.front());
    });
}

uint64_t FileOps::extract(std::string archive) {
    return enqueue(impl_, OpKind::Extract, ConflictPolicy::KeepBoth, [archive](Ctx &ctx) {
        run_extract(ctx, archive);
        ctx.entry.label = "Extract " + quoted(archive);
    });
}

uint64_t FileOps::trash(std::vector<std::string> paths) {
    return enqueue(impl_, OpKind::Trash, ConflictPolicy::KeepBoth, [paths](Ctx &ctx) {
        const auto roots = outermost_paths(paths);
        ctx.progress.items_total = roots.size();
        ctx.entry.label = items_label("Trash", roots);
        for (const auto &p : roots) {
            if (ctx.cancelled())
                break;
            trash::Receipt receipt;
            std::string error;
            ctx.progress.current = path_basename(p);
            bool no_trash = false;
            if (trash::put(p, receipt, error, nullptr, &no_trash)) {
                ctx.entry.trashed.push_back(receipt);
                ctx.result.created.push_back(receipt.files_path());
            } else {
                if (no_trash)
                    ctx.result.no_trash.push_back(p);
                ctx.error(error);
            }
            ++ctx.progress.items_done;
            ctx.report_progress();
        }
        ctx.result.message = std::to_string(ctx.entry.trashed.size()) + " moved to the trash.";
    });
}

uint64_t FileOps::restore(std::vector<std::string> trashed_paths) {
    return enqueue(impl_, OpKind::Restore, ConflictPolicy::KeepBoth, [trashed_paths](Ctx &ctx) {
        for (const auto &p : trashed_paths) {
            if (ctx.cancelled())
                break;
            trash::Item item;
            if (!trash::item_for_trashed_path(p, item)) {
                ctx.error(quoted(p) + " is not an item in the trash.");
                continue;
            }
            std::string to, error;
            if (trash::restore(item, trash::OnConflict::KeepBoth, to, error)) {
                ctx.result.created.push_back(to);
                ctx.result.folder = path_dirname(to);
            } else {
                ctx.error(error);
            }
        }
        if (ctx.result.created.size() == 1)
            ctx.result.message = "Restored " + quoted(ctx.result.created.front()) + " to " + ctx.result.folder + ".";
        else if (!ctx.result.created.empty())
            ctx.result.message = "Restored " + std::to_string(ctx.result.created.size()) + " items.";
    });
}

uint64_t FileOps::delete_permanently(std::vector<std::string> trashed_paths, bool confirmed) {
    return enqueue(impl_, OpKind::DeletePermanently, ConflictPolicy::KeepBoth, [trashed_paths, confirmed](Ctx &ctx) {
        for (const auto &p : outermost_paths(trashed_paths)) {
            if (ctx.cancelled())
                break;
            std::string error;
            if (!trash::delete_permanently(p, confirmed, error))
                ctx.error(error);
        }
    });
}

uint64_t FileOps::delete_direct(std::vector<std::string> paths, bool confirmed) {
    return enqueue(impl_, OpKind::DeletePermanently, ConflictPolicy::KeepBoth, [paths, confirmed](Ctx &ctx) {
        const auto roots = outermost_paths(paths);
        ctx.progress.items_total = roots.size();
        for (const auto &p : roots) {
            if (ctx.cancelled())
                break;
            ctx.progress.current = path_basename(p);
            std::string error;
            if (!trash::delete_direct(p, confirmed, error))
                ctx.error(error);
            ++ctx.progress.items_done;
            ctx.report_progress();
        }
    });
}

uint64_t FileOps::empty_trash(bool confirmed) {
    return enqueue(impl_, OpKind::EmptyTrash, ConflictPolicy::KeepBoth, [confirmed](Ctx &ctx) {
        std::string error;
        const int n = trash::empty_all(confirmed, error);
        if (!error.empty())
            ctx.error(error);
        ctx.result.message = "Emptied the trash: " + std::to_string(n) + " items deleted.";
    });
}

uint64_t FileOps::undo() {
    return enqueue(impl_, OpKind::Undo, ConflictPolicy::KeepBoth, [](Ctx &ctx) {
        if (!ctx.impl->history.can_undo()) {
            ctx.result.message = "Nothing to undo.";
            return;
        }
        const UndoReport r = ctx.impl->history.undo();
        ctx.result.errors = r.kept;
        ctx.result.message = "Undid: " + r.label;
        ctx.impl->post_history();
    });
}

uint64_t FileOps::redo() {
    return enqueue(impl_, OpKind::Redo, ConflictPolicy::KeepBoth, [](Ctx &ctx) {
        if (!ctx.impl->history.can_redo()) {
            ctx.result.message = "Nothing to redo.";
            return;
        }
        const UndoReport r = ctx.impl->history.redo();
        ctx.result.errors = r.kept;
        ctx.result.message = "Redid: " + r.label;
        ctx.impl->post_history();
    });
}

} // namespace flo
