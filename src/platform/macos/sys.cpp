#include "platform/platform.h"

#include "core/fsutil.h"
#include "core/xdg.h"

#include <gio/gio.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <sys/clonefile.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <unistd.h>

namespace flo::platform {

const struct timespec &stat_mtim(const struct stat &st) { return st.st_mtimespec; }
const struct timespec &stat_atim(const struct stat &st) { return st.st_atimespec; }
const struct timespec &stat_ctim(const struct stat &st) { return st.st_ctimespec; }

bool set_cloexec(int fd) {
    const int flags = ::fcntl(fd, F_GETFD);
    return flags >= 0 && ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

bool set_nonblock(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

int make_pipe_cloexec(int fds[2], bool nonblock) {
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
}

int make_socketpair_cloexec(int sv[2]) {
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
        return -1;
    if (!set_cloexec(sv[0]) || !set_cloexec(sv[1])) {
        const int saved = errno;
        ::close(sv[0]);
        ::close(sv[1]);
        errno = saved;
        return -1;
    }
    int one = 1;
    ::setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    ::setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    return 0;
}

ssize_t send_no_signal(int fd, const void *buf, std::size_t len) {
    return ::send(fd, buf, len, 0);
}

void close_fds_from(int lowest) {
    for (int fd = lowest; fd < 1024; ++fd)
        ::close(fd);
}

WakeFd::~WakeFd() { close(); }

bool WakeFd::open() {
    close();
    return make_pipe_cloexec(fds_, true) == 0;
}

void WakeFd::close() {
    if (fds_[0] >= 0) {
        ::close(fds_[0]);
        fds_[0] = -1;
    }
    if (fds_[1] >= 0) {
        ::close(fds_[1]);
        fds_[1] = -1;
    }
}

bool WakeFd::valid() const { return fds_[0] >= 0 && fds_[1] >= 0; }

int WakeFd::read_fd() const { return fds_[0]; }

void WakeFd::signal() const {
    if (fds_[1] < 0)
        return;
    const char one = 1;
    ssize_t ignored = ::write(fds_[1], &one, sizeof one);
    (void)ignored;
}

void WakeFd::drain() const {
    if (fds_[0] < 0)
        return;
    char buf[64];
    while (::read(fds_[0], buf, sizeof buf) > 0) {
    }
}

std::string executable_path() {
    uint32_t size = 0;
    ::_NSGetExecutablePath(nullptr, &size);
    if (size == 0)
        return {};
    std::string raw(size, '\0');
    if (::_NSGetExecutablePath(&raw[0], &size) != 0)
        return {};
    raw.resize(std::strlen(raw.c_str()));
    const std::string resolved = real_path(raw);
    return resolved.empty() ? clean_path(raw) : resolved;
}

int rename_noreplace(int old_dirfd, const char *old_name, int new_dirfd, const char *new_name) {
    return ::renameatx_np(old_dirfd, old_name, new_dirfd, new_name, RENAME_EXCL);
}

ssize_t copy_file_fast(int, int, std::size_t) {
    errno = ENOSYS;
    return -1;
}

bool clone_file_fd(int, int) { return false; }

bool clone_file_path(const std::string &src, const std::string &dst) {
    return ::clonefile(src.c_str(), dst.c_str(), CLONE_NOFOLLOW) == 0;
}

WritebackProfile writeback_profile_fd(int fd) {
    WritebackProfile out;
    struct statfs sf{};
    if (::fstatfs(fd, &sf) != 0)
        return out;
    constexpr std::size_t kDefaultPace = 16u << 20;
    constexpr std::size_t kSmbPace = 128u << 20;
    const std::string t = sf.f_fstypename;
    if (t == "smbfs" || t == "afpfs") {
        out.pace_limit = kSmbPace;
        return out;
    }
    if (!(sf.f_flags & MNT_LOCAL) || is_remote_fs(t) || t == "webdav" || t == "macfuse" || t == "osxfuse" ||
        t.compare(0, 4, "fuse") == 0) {
        out.pace_limit = kDefaultPace;
        out.is_fuse = true;
        return out;
    }
    if (!(sf.f_flags & MNT_ROOTFS) && path_inside(sf.f_mntonname, "/Volumes"))
        out.pace_limit = kDefaultPace;
    return out;
}

int flush_file_range(int fd, uint64_t, uint64_t, bool) { return ::fsync(fd); }

int sync_fd_data(int fd) { return ::fsync(fd); }

StorageKind parse_rotational_flag(const std::string &text) {
    for (char c : text) {
        if (c == '0')
            return StorageKind::SolidState;
        if (c == '1')
            return StorageKind::Spinning;
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
            break;
    }
    return StorageKind::Unknown;
}

StorageKind storage_kind(const std::string &path) {
    struct statfs sf{};
    if (::statfs(path.c_str(), &sf) != 0)
        return StorageKind::Unknown;
    if (!(sf.f_flags & MNT_LOCAL))
        return StorageKind::Unknown;
    const std::string t = sf.f_fstypename;
    if (t == "apfs" && !path_inside(sf.f_mntonname, "/Volumes"))
        return StorageKind::SolidState;
    return StorageKind::Unknown;
}

void set_child_death_signal(pid_t) {}

void harden_worker_process(uint64_t, uint64_t file_bytes, unsigned cpu_seconds, unsigned, unsigned) {
    errno = 0;
    const int ignored_nice = ::nice(10);
    (void)ignored_nice;

    rlimit r{};
    r.rlim_cur = r.rlim_max = 0;
    ::setrlimit(RLIMIT_CORE, &r);
    // Avoid RLIMIT_AS on macOS where dyld and CoreFoundation reserve large
    // virtual regions; bound file size and CPU time instead.
    if (file_bytes > 0 && ::getrlimit(RLIMIT_FSIZE, &r) == 0) {
        r.rlim_cur = std::min<rlim_t>(r.rlim_max, static_cast<rlim_t>(file_bytes));
        ::setrlimit(RLIMIT_FSIZE, &r);
    }
    if (cpu_seconds > 0 && ::getrlimit(RLIMIT_CPU, &r) == 0) {
        r.rlim_cur = std::min<rlim_t>(r.rlim_max, static_cast<rlim_t>(cpu_seconds));
        ::setrlimit(RLIMIT_CPU, &r);
    }
}

std::vector<MountInfo> read_os_mountinfo() {
    const int count = ::getfsstat(nullptr, 0, MNT_NOWAIT);
    if (count <= 0)
        return {};
    std::vector<struct statfs> buf(static_cast<std::size_t>(count) + 8);
    const int got = ::getfsstat(buf.data(), static_cast<int>(buf.size() * sizeof(struct statfs)), MNT_NOWAIT);
    if (got <= 0)
        return {};
    std::vector<MountInfo> rows;
    rows.reserve(static_cast<std::size_t>(got));
    for (int i = 0; i < got; ++i) {
        const struct statfs &s = buf[static_cast<std::size_t>(i)];
        MountInfo m;
        m.root_path = s.f_mntonname;
        m.fs_type = s.f_fstypename;
        m.source = s.f_mntfromname;
        m.options = (s.f_flags & MNT_RDONLY) ? "ro" : "rw";
        if (s.f_flags & MNT_DONTBROWSE)
            m.options += ",nobrowse";
        rows.push_back(std::move(m));
    }
    return rows;
}

bool is_remote_fd(int fd) {
    struct statfs sf;
    if (::fstatfs(fd, &sf) != 0)
        return false;
    if (!(sf.f_flags & MNT_LOCAL))
        return true;
    const std::string t = sf.f_fstypename;
    return is_remote_fs(t) || t == "webdav" || t == "afpfs" || t == "macfuse" || t == "osxfuse" ||
           t.compare(0, 4, "fuse") == 0;
}

bool read_birth_time_ns(const std::string &path, int64_t &out_ns) {
    struct stat st;
    if (::lstat(path.c_str(), &st) == 0 &&
        (st.st_birthtimespec.tv_sec > 0 || st.st_birthtimespec.tv_nsec > 0)) {
        out_ns = timespec_ns(st.st_birthtimespec);
        return true;
    }
    return false;
}

bool chmod_nofollow(const std::string &path, mode_t mode,
                    const std::function<bool(const struct stat &)> &verify, std::string &error) {
    error.clear();
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
        struct stat st;
        if (::fstat(fd, &st) != 0) {
            error = std::strerror(errno);
        } else if (verify && !verify(st)) {
            error = "The object changed since it was read; reload before applying.";
        } else if (::fchmod(fd, mode) != 0) {
            error = std::strerror(errno);
        }
        ::close(fd);
    } else if (errno == EACCES) {
        // An owned file with mode 0000 cannot be opened O_RDONLY: verify via
        // lstat and update without following symlinks.
        struct stat st;
        if (::lstat(path.c_str(), &st) != 0) {
            error = std::strerror(errno);
        } else if (verify && !verify(st)) {
            error = "The object changed since it was read; reload before applying.";
        } else if (::fchmodat(AT_FDCWD, path.c_str(), mode, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOTSUP || errno == EOPNOTSUPP) {
                if (::chmod(path.c_str(), mode) != 0)
                    error = std::strerror(errno);
            } else {
                error = std::strerror(errno);
            }
        }
    } else {
        error = std::strerror(errno);
    }
    return error.empty();
}

uint64_t process_memory_kb(pid_t pid) {
    rusage_info_v4 info{};
    if (::proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t *>(&info)) == 0 &&
        info.ri_phys_footprint > 0)
        return info.ri_phys_footprint / 1024;
    return 0;
}

std::string self_memory_label() {
    rusage_info_v4 info{};
    if (::proc_pid_rusage(::getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t *>(&info)) != 0 ||
        info.ri_phys_footprint == 0)
        return {};
    char buf[32];
    std::snprintf(buf, sizeof buf, "MEM %.1f MiB", info.ri_phys_footprint / (1024.0 * 1024.0));
    return buf;
}

std::string self_status_line(const char *) { return {}; }

void configure_allocator() {}
void trim_heap() {}
void prepare_gui_env() {}

DirScanner::DirScanner(int dir_fd, bool own_fd) : fd_(dir_fd), own_fd_(own_fd) {
    if (fd_ >= 0) {
        const int use_fd = own_fd ? fd_ : ::fcntl(fd_, F_DUPFD_CLOEXEC, 0);
        if (use_fd >= 0) {
            impl_ = ::fdopendir(use_fd);
            if (impl_) {
                if (own_fd)
                    fd_ = -1; // closedir() owns the fd
            } else if (!own_fd) {
                ::close(use_fd);
            }
        }
    }
}

DirScanner::~DirScanner() {
    if (impl_)
        ::closedir(static_cast<DIR *>(impl_));
    if (own_fd_ && fd_ >= 0)
        ::close(fd_);
}

bool DirScanner::next(const char *&name, std::size_t &len, unsigned char &d_type) {
    auto *dir = static_cast<DIR *>(impl_);
    if (!dir)
        return false;
    while (dirent *d = ::readdir(dir)) {
        const char *n = d->d_name;
        if (n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0')))
            continue;
        name = n;
        len = d->d_namlen;
        d_type = d->d_type;
        return true;
    }
    return false;
}

int64_t realtime_coarse_ns() {
    struct timespec ts;
    ::clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

const char *mime_from_content_type(const char *content_type) {
    if (!content_type || !*content_type)
        return nullptr;
    // On macOS GIO returns Apple UTIs (e.g. "public.plain-text", "com.adobe.pdf")
    // rather than freedesktop MIME strings; convert to standard MIME types.
    if (std::strchr(content_type, '/'))
        return g_intern_string(content_type);
    gchar *mime = g_content_type_get_mime_type(content_type);
    if (mime && *mime && std::strchr(mime, '/') && !std::strchr(mime, '*')) {
        const char *interned = g_intern_string(mime);
        g_free(mime);
        return interned;
    }
    if (mime && std::strcmp(mime, "text/*") == 0) {
        g_free(mime);
        return g_intern_static_string("text/plain");
    }
    g_free(mime);
    if (std::strcmp(content_type, "public.text") == 0 ||
        std::strcmp(content_type, "public.plain-text") == 0 ||
        std::strcmp(content_type, "public.utf8-plain-text") == 0)
        return g_intern_static_string("text/plain");
    if (std::strcmp(content_type, "public.data") == 0 ||
        std::strcmp(content_type, "public.item") == 0 ||
        std::strcmp(content_type, "public.content") == 0)
        return g_intern_static_string("application/octet-stream");
    return nullptr;
}

bool is_ignored_drive_mount(const MountInfo &m) {
    static const char *const system_roots[] = {"/",       "/boot",    "/efi",     "/home",   "/var",
                                               "/usr",    "/opt",     "/srv",     "/root",   "/tmp",
                                               "/nix",    "/snap",    "/swap",    "/System", "/Library",
                                               "/private", "/dev"};
    if (m.root_path.compare(0, 2, "/.") == 0 || m.options.find("nobrowse") != std::string::npos)
        return true;
    // Flo's own network/plugin mounts (SFTP, SMB, Google Drive, Time Capsule)
    // appear under Network, not duplicated under Devices.
    if (path_inside(m.root_path, xdg::cache_home() + "/flo/mounts"))
        return true;
    for (const char *r : system_roots) {
        const std::string root = r;
        if (m.root_path == root || (root != "/" && path_inside(m.root_path, root)))
            return true;
    }
    return false;
}

bool is_removable_mount_path(const std::string &path) {
    return path_inside(path, "/Volumes") || path_inside(path, "/run/media") || path_inside(path, "/media");
}

const char *plugin_os() { return "macos"; }

} // namespace flo::platform
