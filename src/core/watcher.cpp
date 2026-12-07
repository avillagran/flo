#include "core/watcher.h"
#include "core/compat.h"
#include "core/fsutil.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#include <poll.h>
#include <sys/inotify.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#include <sys/event.h>
#include <sys/time.h>
#endif

namespace flo {

namespace {
#if defined(__linux__)
constexpr uint32_t kFolderMask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE |
                                 IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_MODIFY;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
constexpr unsigned int kVnodeMask = NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_LINK | NOTE_RENAME |
                                    NOTE_DELETE | NOTE_REVOKE;

struct FileStamp {
    bool exists = false;
    dev_t dev = 0;
    ino_t ino = 0;
    off_t size = 0;
    int64_t mtime_ns = 0;
    int64_t ctime_ns = 0;

    bool operator!=(const FileStamp &o) const {
        return exists != o.exists || dev != o.dev || ino != o.ino || size != o.size || mtime_ns != o.mtime_ns ||
               ctime_ns != o.ctime_ns;
    }
};

FileStamp stamp_file(const std::string &path) {
    FileStamp s;
    struct stat st;
    if (::lstat(path.c_str(), &st) == 0) {
        s.exists = true;
        s.dev = st.st_dev;
        s.ino = st.st_ino;
        s.size = st.st_size;
        s.mtime_ns = timespec_ns(stat_mtim(st));
        s.ctime_ns = timespec_ns(stat_ctim(st));
    }
    return s;
}
#endif
} // namespace

struct Watcher::State {
    using clock = std::chrono::steady_clock;
    struct Sub {
#if defined(__linux__)
        int wd = -1;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
        int fd = -1;
        std::string dir;
        FileStamp file_stamp;
#endif
        std::string name; // watch_file: only events about this name
        std::function<void()> callback;
        bool pending = false;
        clock::time_point due;
    };

    std::mutex mutex;
    std::map<int, Sub> subs;
    int next_id = 1;
#if defined(__linux__)
    int inotify_fd = -1;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    int kq_fd = -1;
#endif
    WakeFd wake;
    bool stop = false;
    int debounce_ms = 250;
    EventQueue::Poster poster;
    std::thread thread;
    std::weak_ptr<State> self_ref;

    void mark_pending(Sub &s, clock::time_point now) const {
        // Debounced: each event pushes the callback back, up to four times
        // the delay for a steady stream.
        if (!s.pending) {
            s.pending = true;
            s.due = now + std::chrono::milliseconds(debounce_ms);
        } else {
            s.due = std::min(now + std::chrono::milliseconds(debounce_ms),
                             s.due + std::chrono::milliseconds(debounce_ms * 3));
        }
    }

    int next_timeout_ms_locked(clock::time_point now) const {
        int timeout = -1;
        for (const auto &kv : subs) {
            if (!kv.second.pending)
                continue;
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(kv.second.due - now).count();
            const int ms = left < 0 ? 0 : static_cast<int>(left);
            if (timeout < 0 || ms < timeout)
                timeout = ms;
        }
        return timeout;
    }

    void fire_due_locked(clock::time_point now) {
        for (auto &kv : subs) {
            Sub &s = kv.second;
            if (s.pending && s.due <= now) {
                s.pending = false;
                const int id = kv.first;
                auto self_weak = std::weak_ptr<State>(self_ref);
                poster.post([self_weak, id] {
                    auto self = self_weak.lock();
                    if (!self)
                        return;
                    std::function<void()> cb;
                    {
                        std::lock_guard<std::mutex> l(self->mutex);
                        auto it = self->subs.find(id);
                        if (it == self->subs.end())
                            return;
                        cb = it->second.callback;
                    }
                    if (cb)
                        cb();
                });
            }
        }
    }

#if defined(__linux__)
    void run() {
        char buf[16384] __attribute__((aligned(__alignof__(inotify_event))));
        for (;;) {
            int timeout = -1;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (stop)
                    return;
                timeout = next_timeout_ms_locked(clock::now());
            }
            pollfd fds[2] = {{inotify_fd, POLLIN, 0}, {wake.read_fd(), POLLIN, 0}};
            const int r = ::poll(fds, 2, timeout);
            if (r < 0 && errno != EINTR)
                return;
            if (fds[1].revents & POLLIN)
                wake.drain();
            std::lock_guard<std::mutex> lock(mutex);
            if (stop)
                return;
            if (fds[0].revents & POLLIN) {
                const ssize_t n = ::read(inotify_fd, buf, sizeof buf);
                for (ssize_t off = 0; n > 0 && off < n;) {
                    const auto *ev = reinterpret_cast<const inotify_event *>(buf + off);
                    const std::string name = ev->len ? std::string(ev->name) : std::string();
                    const auto now = clock::now();
                    for (auto &kv : subs) {
                        Sub &s = kv.second;
                        if (s.wd != ev->wd && !(ev->mask & IN_Q_OVERFLOW))
                            continue;
                        if (!s.name.empty() && name != s.name && !(ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF)))
                            continue;
                        mark_pending(s, now);
                    }
                    off += static_cast<ssize_t>(sizeof(inotify_event) + ev->len);
                }
            }
            fire_due_locked(clock::now());
        }
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    void run() {
        struct kevent events[32];
        for (;;) {
            int timeout = -1;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (stop)
                    return;
                timeout = next_timeout_ms_locked(clock::now());
            }
            struct timespec ts{};
            struct timespec *tsp = nullptr;
            if (timeout >= 0) {
                ts.tv_sec = timeout / 1000;
                ts.tv_nsec = (timeout % 1000) * 1000000L;
                tsp = &ts;
            }
            const int n = ::kevent(kq_fd, nullptr, 0, events, 32, tsp);
            if (n < 0 && errno != EINTR)
                return;
            for (int i = 0; i < n; ++i) {
                if (events[i].filter == EVFILT_READ &&
                    static_cast<int>(events[i].ident) == wake.read_fd()) {
                    wake.drain();
                }
            }
            std::lock_guard<std::mutex> lock(mutex);
            if (stop)
                return;
            const auto now = clock::now();
            for (int i = 0; i < n; ++i) {
                if (events[i].filter != EVFILT_VNODE)
                    continue;
                const int id = static_cast<int>(reinterpret_cast<intptr_t>(events[i].udata));
                auto it = subs.find(id);
                if (it == subs.end())
                    continue;
                Sub &s = it->second;
                if (!s.name.empty() && !(events[i].fflags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE))) {
                    const FileStamp cur = stamp_file(path_join(s.dir, s.name));
                    if (!(cur != s.file_stamp))
                        continue;
                    s.file_stamp = cur;
                }
                mark_pending(s, now);
            }
            fire_due_locked(clock::now());
        }
    }
#endif
};

Watcher::Watcher(EventQueue &queue, int debounce_ms) : state_(std::make_shared<State>()) {
    state_->poster = queue.poster();
    state_->debounce_ms = debounce_ms;
    state_->self_ref = state_;
    state_->wake.open();
#if defined(__linux__)
    state_->inotify_fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (state_->inotify_fd >= 0 && state_->wake.valid()) {
        State *s = state_.get();
        state_->thread = std::thread([s] { s->run(); });
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    state_->kq_fd = ::kqueue();
    if (state_->kq_fd >= 0)
        set_cloexec(state_->kq_fd);
    if (state_->kq_fd >= 0 && state_->wake.valid()) {
        struct kevent ev{};
        EV_SET(&ev, state_->wake.read_fd(), EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        if (::kevent(state_->kq_fd, &ev, 1, nullptr, 0, nullptr) == 0) {
            State *s = state_.get();
            state_->thread = std::thread([s] { s->run(); });
        }
    }
#endif
}

Watcher::~Watcher() {
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->stop = true;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
        for (auto &kv : state_->subs)
            if (kv.second.fd >= 0)
                ::close(kv.second.fd);
#endif
        state_->subs.clear();
    }
    state_->wake.signal();
    if (state_->thread.joinable())
        state_->thread.join();
#if defined(__linux__)
    if (state_->inotify_fd >= 0)
        ::close(state_->inotify_fd);
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    if (state_->kq_fd >= 0)
        ::close(state_->kq_fd);
#endif
    state_->wake.close();
}

static int add(const std::shared_ptr<Watcher::State> &, const std::string &, const std::string &,
               std::function<void()>);

int Watcher::watch_folder(const std::string &folder, std::function<void()> on_change) {
    return add(state_, folder, {}, std::move(on_change));
}

int Watcher::watch_file(const std::string &file, std::function<void()> on_change) {
    return add(state_, path_dirname(file), path_basename(file), std::move(on_change));
}

static int add(const std::shared_ptr<Watcher::State> &s, const std::string &dir, const std::string &name,
               std::function<void()> cb) {
#if defined(__linux__)
    if (s->inotify_fd < 0)
        return 0;
    const int wd = ::inotify_add_watch(s->inotify_fd, dir.c_str(), kFolderMask | IN_ONLYDIR);
    if (wd < 0)
        return 0;
    std::lock_guard<std::mutex> lock(s->mutex);
    const int id = s->next_id++;
    Watcher::State::Sub sub;
    sub.wd = wd;
    sub.name = name;
    sub.callback = std::move(cb);
    s->subs[id] = std::move(sub);
    return id;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    if (s->kq_fd < 0)
        return 0;
    int flags = O_CLOEXEC;
#ifdef O_EVTONLY
    flags |= O_EVTONLY;
#else
    flags |= O_RDONLY;
#endif
    const int fd = ::open(dir.c_str(), flags);
    if (fd < 0)
        return 0;
    struct stat st;
    if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        ::close(fd);
        return 0;
    }
    int id = 0;
    {
        std::lock_guard<std::mutex> lock(s->mutex);
        id = s->next_id++;
        Watcher::State::Sub sub;
        sub.fd = fd;
        sub.dir = dir;
        sub.name = name;
        if (!name.empty())
            sub.file_stamp = stamp_file(path_join(dir, name));
        sub.callback = std::move(cb);
        struct kevent ev{};
        EV_SET(&ev, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, kVnodeMask, 0,
               reinterpret_cast<void *>(static_cast<intptr_t>(id)));
        if (::kevent(s->kq_fd, &ev, 1, nullptr, 0, nullptr) != 0) {
            ::close(fd);
            return 0;
        }
        s->subs[id] = std::move(sub);
    }
    s->wake.signal();
    return id;
#else
    (void)s;
    (void)dir;
    (void)name;
    (void)cb;
    return 0;
#endif
}

void Watcher::unwatch(int id) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->subs.find(id);
    if (it == state_->subs.end())
        return;
#if defined(__linux__)
    const int wd = it->second.wd;
    state_->subs.erase(it);
    // inotify shares one wd per inode; remove it only when nobody uses it.
    for (const auto &kv : state_->subs)
        if (kv.second.wd == wd)
            return;
    ::inotify_rm_watch(state_->inotify_fd, wd);
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    const int fd = it->second.fd;
    state_->subs.erase(it);
    if (fd >= 0)
        ::close(fd); // closing the fd removes its EVFILT_VNODE registration
#endif
}

} // namespace flo
