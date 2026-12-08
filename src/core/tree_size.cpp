#include "core/tree_size.h"
#include "platform/platform.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace flo {

namespace {

TreeSize walk_serial(int root_fd, dev_t dev, const std::atomic<bool> &cancel, uint64_t max_entries) {
    TreeSize out;
    std::vector<DIR *> stack;
    DIR *d = ::fdopendir(root_fd);
    if (!d) {
        ::close(root_fd);
        return out;
    }
    stack.push_back(d);
    uint64_t seen = 0;
    bool stopped = false;
    while (!stack.empty()) {
        if (cancel.load(std::memory_order_relaxed) || seen > max_entries) {
            stopped = true;
            break;
        }
        DIR *cur = stack.back();
        struct dirent *de = ::readdir(cur);
        if (!de) {
            ::closedir(cur);
            stack.pop_back();
            continue;
        }
        if (!std::strcmp(de->d_name, ".") || !std::strcmp(de->d_name, ".."))
            continue;
        ++seen;
        struct stat st;
        if (::fstatat(::dirfd(cur), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            continue;
        out.bytes += uint64_t(st.st_size);
        if (S_ISDIR(st.st_mode)) {
            ++out.folders;
            if (st.st_dev != dev)
                continue; // another filesystem: counted, not entered
            int cfd = ::openat(::dirfd(cur), de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (cfd < 0) {
                ++out.unreadable;
                continue;
            }
            DIR *child = ::fdopendir(cfd);
            if (!child) {
                ::close(cfd);
                ++out.unreadable;
                continue;
            }
            stack.push_back(child);
        } else {
            ++out.files;
        }
    }
    for (DIR *s : stack)
        ::closedir(s);
    out.complete = !stopped;
    return out;
}

// Parallel SSD tree walker using pinned parent directory descriptors so
// concurrent threads never rely on mutable absolute paths or follow symlinks.
struct OpenDir {
    int fd = -1;
    explicit OpenDir(int d) : fd(d) {}
    ~OpenDir() {
        if (fd >= 0)
            ::close(fd);
    }
    OpenDir(const OpenDir &) = delete;
    OpenDir &operator=(const OpenDir &) = delete;
};

struct DirTask {
    std::shared_ptr<const OpenDir> parent;
    std::string name;
};

TreeSize walk_parallel_ssd(int root_fd, dev_t dev, const std::atomic<bool> &cancel, uint64_t max_entries,
                           unsigned threads) {
    struct Shared {
        std::mutex mu;
        std::condition_variable cv;
        std::deque<DirTask> queue;
        std::size_t active = 0;
        std::atomic<uint64_t> seen{0};
        std::atomic<bool> stopped{false};
        std::atomic<uint64_t> bytes{0};
        std::atomic<uint64_t> files{0};
        std::atomic<uint64_t> folders{0};
        std::atomic<uint64_t> unreadable{0};
    } s;

    auto list_dir = [&](int dfd) {
        auto pinned = std::make_shared<OpenDir>(dfd);
        // Duplicate fd for fdopendir so OpenDir owns the original descriptor cleanly.
        int dup_fd = ::fcntl(dfd, F_DUPFD_CLOEXEC, 0);
        if (dup_fd < 0) {
            s.unreadable.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        DIR *d = ::fdopendir(dup_fd);
        if (!d) {
            ::close(dup_fd);
            s.unreadable.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        uint64_t local_bytes = 0, local_files = 0, local_folders = 0;
        std::vector<DirTask> subdirs;
        while (struct dirent *de = ::readdir(d)) {
            if (cancel.load(std::memory_order_relaxed) || s.stopped.load(std::memory_order_relaxed)) {
                s.stopped.store(true, std::memory_order_relaxed);
                break;
            }
            if (!std::strcmp(de->d_name, ".") || !std::strcmp(de->d_name, ".."))
                continue;
            if (s.seen.fetch_add(1, std::memory_order_relaxed) + 1 > max_entries) {
                s.stopped.store(true, std::memory_order_relaxed);
                break;
            }
            struct stat st{};
            if (::fstatat(dfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
                continue;
            local_bytes += uint64_t(st.st_size);
            if (S_ISDIR(st.st_mode)) {
                ++local_folders;
                if (st.st_dev == dev)
                    subdirs.push_back(DirTask{pinned, de->d_name});
            } else {
                ++local_files;
            }
        }
        ::closedir(d);
        s.bytes.fetch_add(local_bytes, std::memory_order_relaxed);
        s.files.fetch_add(local_files, std::memory_order_relaxed);
        s.folders.fetch_add(local_folders, std::memory_order_relaxed);
        if (!subdirs.empty() && !s.stopped.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lock(s.mu);
            for (auto &sub : subdirs)
                s.queue.push_back(std::move(sub));
            s.cv.notify_all();
        }
    };

    // Seed the queue by scanning root first; small folders finish without spawning threads.
    list_dir(root_fd);
    if (s.queue.empty() || s.stopped.load(std::memory_order_relaxed)) {
        TreeSize out;
        out.bytes = s.bytes.load();
        out.files = s.files.load();
        out.folders = s.folders.load();
        out.unreadable = s.unreadable.load();
        out.complete = !s.stopped.load() && !cancel.load(std::memory_order_relaxed);
        return out;
    }

    const unsigned worker_count = std::min<unsigned>(threads, static_cast<unsigned>(s.queue.size()));
    std::vector<std::thread> pool;
    pool.reserve(worker_count);
    for (unsigned i = 0; i < worker_count; ++i) {
        pool.emplace_back([&] {
            for (;;) {
                DirTask task;
                {
                    std::unique_lock<std::mutex> lock(s.mu);
                    s.cv.wait(lock, [&] {
                        return !s.queue.empty() || s.active == 0 || s.stopped.load(std::memory_order_relaxed) ||
                               cancel.load(std::memory_order_relaxed);
                    });
                    if (s.stopped.load(std::memory_order_relaxed) || cancel.load(std::memory_order_relaxed)) {
                        s.stopped.store(true, std::memory_order_relaxed);
                        s.cv.notify_all();
                        return;
                    }
                    if (s.queue.empty()) {
                        if (s.active == 0)
                            return;
                        continue;
                    }
                    task = std::move(s.queue.front());
                    s.queue.pop_front();
                    ++s.active;
                }
                const int cfd = ::openat(task.parent->fd, task.name.c_str(),
                                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                task.parent.reset();
                if (cfd < 0)
                    s.unreadable.fetch_add(1, std::memory_order_relaxed);
                else
                    list_dir(cfd);
                {
                    std::lock_guard<std::mutex> lock(s.mu);
                    --s.active;
                    if (s.queue.empty() && s.active == 0)
                        s.cv.notify_all();
                }
            }
        });
    }
    for (auto &t : pool)
        t.join();

    TreeSize out;
    out.bytes = s.bytes.load();
    out.files = s.files.load();
    out.folders = s.folders.load();
    out.unreadable = s.unreadable.load();
    out.complete = !s.stopped.load() && !cancel.load(std::memory_order_relaxed);
    return out;
}

} // namespace

TreeSize tree_size(const std::string &root, const std::atomic<bool> &cancel, uint64_t max_entries) {
    TreeSize out;
    int fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return out;
    struct stat rst;
    if (::fstat(fd, &rst) != 0) {
        ::close(fd);
        return out;
    }
    if (platform::storage_kind(root) == platform::StorageKind::SolidState) {
        const unsigned hw = std::thread::hardware_concurrency();
        const unsigned threads = std::min<unsigned>(4, std::max<unsigned>(2, hw / 2));
        if (threads > 1)
            return walk_parallel_ssd(fd, rst.st_dev, cancel, max_entries, threads);
    }
    return walk_serial(fd, rst.st_dev, cancel, max_entries);
}

std::string si_size(uint64_t bytes) {
    if (bytes < 1000)
        return std::to_string(bytes) + " B";
    const char *units[] = {"kB", "MB", "GB", "TB", "PB"};
    double v = double(bytes);
    int u = -1;
    while (v >= 1000 && u < 4) {
        v /= 1000;
        ++u;
    }
    char buf[32];
    std::snprintf(buf, sizeof buf, v < 100 ? "%.1f %s" : "%.0f %s", v, units[u]);
    return buf;
}

} // namespace flo
