// Small OS compatibility helpers shared by the core and UI.
#pragma once

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/eventfd.h>
#endif

namespace flo {

inline const struct timespec &stat_mtim(const struct stat &st) {
#if defined(__APPLE__)
    return st.st_mtimespec;
#else
    return st.st_mtim;
#endif
}

inline const struct timespec &stat_atim(const struct stat &st) {
#if defined(__APPLE__)
    return st.st_atimespec;
#else
    return st.st_atim;
#endif
}

inline const struct timespec &stat_ctim(const struct stat &st) {
#if defined(__APPLE__)
    return st.st_ctimespec;
#else
    return st.st_ctim;
#endif
}

inline bool set_cloexec(int fd) {
    const int flags = ::fcntl(fd, F_GETFD);
    return flags >= 0 && ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

inline bool set_nonblock(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

inline int make_pipe_cloexec(int fds[2], bool nonblock = false) {
#if defined(__linux__)
    return ::pipe2(fds, O_CLOEXEC | (nonblock ? O_NONBLOCK : 0));
#else
    if (::pipe(fds) != 0)
        return -1;
    if (!set_cloexec(fds[0]) || !set_cloexec(fds[1]) ||
        (nonblock && (!set_nonblock(fds[0]) || !set_nonblock(fds[1])))) {
        const int saved = errno;
        ::close(fds[0]);
        ::close(fds[1]);
        errno = saved;
        return -1;
    }
    return 0;
#endif
}

inline int make_socketpair_cloexec(int sv[2]) {
#if defined(__linux__) && defined(SOCK_CLOEXEC)
    return ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv);
#else
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
        return -1;
    if (!set_cloexec(sv[0]) || !set_cloexec(sv[1])) {
        const int saved = errno;
        ::close(sv[0]);
        ::close(sv[1]);
        errno = saved;
        return -1;
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    ::setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    ::setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    return 0;
#endif
}

#ifdef MSG_NOSIGNAL
constexpr int kSendNoSignal = MSG_NOSIGNAL;
#else
constexpr int kSendNoSignal = 0;
#endif

// A pollable wake-up descriptor: eventfd on Linux, a non-blocking pipe elsewhere.
class WakeFd {
public:
    WakeFd() = default;
    ~WakeFd() { close(); }
    WakeFd(const WakeFd &) = delete;
    WakeFd &operator=(const WakeFd &) = delete;

    bool open() {
        close();
#if defined(__linux__)
        fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        return fd_ >= 0;
#else
        return make_pipe_cloexec(fds_, true) == 0;
#endif
    }

    void close() {
#if defined(__linux__)
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#else
        if (fds_[0] >= 0) {
            ::close(fds_[0]);
            fds_[0] = -1;
        }
        if (fds_[1] >= 0) {
            ::close(fds_[1]);
            fds_[1] = -1;
        }
#endif
    }

    bool valid() const {
#if defined(__linux__)
        return fd_ >= 0;
#else
        return fds_[0] >= 0 && fds_[1] >= 0;
#endif
    }

    int read_fd() const {
#if defined(__linux__)
        return fd_;
#else
        return fds_[0];
#endif
    }

    void signal() const {
#if defined(__linux__)
        if (fd_ < 0)
            return;
        const uint64_t one = 1;
        ssize_t ignored = ::write(fd_, &one, sizeof one);
        (void)ignored;
#else
        if (fds_[1] < 0)
            return;
        const char one = 1;
        ssize_t ignored = ::write(fds_[1], &one, sizeof one);
        (void)ignored;
#endif
    }

    void drain() const {
#if defined(__linux__)
        if (fd_ < 0)
            return;
        uint64_t value = 0;
        ssize_t ignored = ::read(fd_, &value, sizeof value);
        (void)ignored;
#else
        if (fds_[0] < 0)
            return;
        char buf[64];
        while (::read(fds_[0], buf, sizeof buf) > 0) {
        }
#endif
    }

private:
#if defined(__linux__)
    int fd_ = -1;
#else
    int fds_[2] = {-1, -1};
#endif
};

} // namespace flo
