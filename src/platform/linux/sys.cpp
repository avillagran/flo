#include "platform/platform.h"

#include "core/fsutil.h"

#include <gio/gio.h>

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>

#include <fcntl.h>
#include <linux/fs.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452 // the same number on every Linux architecture
#endif

namespace flo::platform {

const struct timespec &stat_mtim(const struct stat &st) { return st.st_mtim; }
const struct timespec &stat_atim(const struct stat &st) { return st.st_atim; }
const struct timespec &stat_ctim(const struct stat &st) { return st.st_ctim; }

bool set_cloexec(int fd) {
    const int flags = ::fcntl(fd, F_GETFD);
    return flags >= 0 && ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

bool set_nonblock(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

int make_pipe_cloexec(int fds[2], bool nonblock) {
    return ::pipe2(fds, O_CLOEXEC | (nonblock ? O_NONBLOCK : 0));
}

int make_socketpair_cloexec(int sv[2]) {
    return ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv);
}

ssize_t send_no_signal(int fd, const void *buf, std::size_t len) {
    return ::send(fd, buf, len, MSG_NOSIGNAL);
}

void close_fds_from(int lowest) {
#ifdef SYS_close_range
    if (::syscall(SYS_close_range, lowest, ~0U, 0) == 0)
        return;
#endif
    for (int fd = lowest; fd < 1024; ++fd)
        ::close(fd);
}

WakeFd::~WakeFd() { close(); }

bool WakeFd::open() {
    close();
    fds_[0] = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    return fds_[0] >= 0;
}

void WakeFd::close() {
    if (fds_[0] >= 0) {
        ::close(fds_[0]);
        fds_[0] = -1;
    }
}

bool WakeFd::valid() const { return fds_[0] >= 0; }

int WakeFd::read_fd() const { return fds_[0]; }

void WakeFd::signal() const {
    if (fds_[0] < 0)
        return;
    const uint64_t one = 1;
    ssize_t ignored = ::write(fds_[0], &one, sizeof one);
    (void)ignored;
}

void WakeFd::drain() const {
    if (fds_[0] < 0)
        return;
    uint64_t value = 0;
    ssize_t ignored = ::read(fds_[0], &value, sizeof value);
    (void)ignored;
}

std::string executable_path() {
    char buf[PATH_MAX];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0)
        return {};
    return std::string(buf, static_cast<std::size_t>(n));
}

int rename_noreplace(int old_dirfd, const char *old_name, int new_dirfd, const char *new_name) {
#ifdef SYS_renameat2
    return static_cast<int>(::syscall(SYS_renameat2, old_dirfd, old_name, new_dirfd, new_name, RENAME_NOREPLACE));
#else
    (void)old_dirfd;
    (void)old_name;
    (void)new_dirfd;
    (void)new_name;
    errno = ENOSYS;
    return -1;
#endif
}

ssize_t copy_file_fast(int src_fd, int dst_fd, std::size_t max_bytes) {
    return ::copy_file_range(src_fd, nullptr, dst_fd, nullptr, max_bytes, 0);
}

std::vector<MountInfo> read_os_mountinfo() {
    // /proc files report size 0; read in a loop instead of read_file_capped.
    FILE *f = std::fopen("/proc/self/mountinfo", "re");
    if (!f)
        return {};
    std::string text;
    char buf[8192];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && text.size() < (8u << 20))
        text.append(buf, n);
    std::fclose(f);
    return parse_mountinfo(text);
}

bool is_remote_fd(int fd) {
    struct statfs sf;
    if (::fstatfs(fd, &sf) != 0)
        return false;
    switch (static_cast<unsigned long>(sf.f_type)) {
    case 0x65735546UL: // FUSE
    case 0x6969UL:     // NFS
    case 0xFF534D42UL: // CIFS
    case 0xFE534D42UL: // SMB2
    case 0x517BUL:     // SMB
    case 0x01021997UL: // 9p
    case 0x73757245UL: // Coda
    case 0x5346414FUL: // AFS
    case 0x00C36400UL: // Ceph
        return true;
    default:
        return false;
    }
}

bool read_birth_time_ns(const std::string &path, int64_t &out_ns) {
    struct statx sx;
    if (::statx(AT_FDCWD, path.c_str(), AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, STATX_BTIME, &sx) == 0 &&
        (sx.stx_mask & STATX_BTIME)) {
        out_ns = static_cast<int64_t>(sx.stx_btime.tv_sec) * 1000000000LL + sx.stx_btime.tv_nsec;
        return true;
    }
    return false;
}

bool chmod_nofollow(const std::string &path, mode_t mode,
                    const std::function<bool(const struct stat &)> &verify, std::string &error) {
    error.clear();
    const int fd = ::open(path.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        error = std::strerror(errno);
        return false;
    }
    struct stat st;
    if (::fstat(fd, &st) != 0) {
        error = std::strerror(errno);
    } else if (verify && !verify(st)) {
        error = "The object changed since it was read; reload before applying.";
    } else {
        int r = int(::syscall(SYS_fchmodat2, fd, "", mode, AT_EMPTY_PATH));
        if (r != 0 && (errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP)) {
            // Older kernels: the descriptor's /proc link names this very inode
            // (it was checked above to be a file or folder, not a link).
            std::string proc = "/proc/self/fd/" + std::to_string(fd);
            r = ::chmod(proc.c_str(), mode);
        }
        if (r != 0)
            error = std::strerror(errno);
    }
    ::close(fd);
    return error.empty();
}

uint64_t process_memory_kb(pid_t pid) {
    const std::string path = "/proc/" + std::to_string(pid) + "/smaps_rollup";
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    std::string text;
    char buf[8192];
    while (text.size() < 64 * 1024) {
        const ssize_t r = ::read(fd, buf, sizeof buf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        text.append(buf, static_cast<std::size_t>(r));
    }
    ::close(fd);
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
        if (line.compare(0, 4, "Pss:") == 0)
            return std::strtoull(line.c_str() + 4, nullptr, 10);
    return 0;
}

std::string self_memory_label() {
    std::ifstream in("/proc/self/smaps_rollup");
    std::string key;
    long kib = -1;
    while (in >> key) {
        if (key == "Pss:") {
            in >> kib;
            break;
        }
        std::string rest;
        std::getline(in, rest);
    }
    if (kib < 0)
        return {};
    char buf[32];
    std::snprintf(buf, sizeof buf, "PSS %.1f MiB", kib / 1024.0);
    return buf;
}

std::string self_status_line(const char *prefix) {
    if (!prefix || !*prefix)
        return {};
    FILE *f = std::fopen("/proc/self/status", "re");
    if (!f)
        return {};
    const std::size_t len = std::strlen(prefix);
    char line[256];
    std::string found;
    while (std::fgets(line, sizeof line, f)) {
        if (std::strncmp(line, prefix, len) == 0) {
            found = line;
            break;
        }
    }
    std::fclose(f);
    return found;
}

void configure_allocator() {
#if defined(__GLIBC__)
    // A fixed mmap threshold: glibc raises it each time a large block is
    // freed, after which every decoded thumbnail (a 256 px PNG is ~150 KB)
    // comes from the heap and leaves holes malloc_trim can't give back.
    // Fixed at 64 KB they are mapped and unmapped whole: ~0.7 MiB less PSS
    // after scrolling through a folder of photos.
    mallopt(M_MMAP_THRESHOLD, 64 * 1024);
    mallopt(M_TRIM_THRESHOLD, 64 * 1024);
    // Cap per-thread glibc malloc arenas so short-lived worker threads do not
    // accumulate separate dirty arenas.
    mallopt(M_ARENA_MAX, 2);
#endif
}

void trim_heap() {
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

int64_t realtime_coarse_ns() {
    struct timespec ts;
    ::clock_gettime(CLOCK_REALTIME_COARSE, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

const char *mime_from_content_type(const char *content_type) {
    if (!content_type || !*content_type)
        return nullptr;
    return g_intern_string(content_type);
}

bool is_ignored_drive_mount(const MountInfo &m) {
    // Where the system itself lives; a drive mounted here is the computer.
    static const char *const system_roots[] = {"/",    "/boot", "/efi", "/home", "/var", "/usr", "/opt",
                                               "/srv", "/root", "/tmp", "/nix",  "/snap", "/swap"};
    if (m.root_path.compare(0, 2, "/.") == 0)
        return true;
    for (const char *r : system_roots) {
        const std::string root = r;
        if (m.root_path == root || (root != "/" && path_inside(m.root_path, root)))
            return true;
    }
    return false;
}

bool is_removable_mount_path(const std::string &path) {
    // /run/media and /media are where udisks puts removable media.
    return path_inside(path, "/run/media") || path_inside(path, "/media");
}

} // namespace flo::platform
