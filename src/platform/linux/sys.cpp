#include "platform/platform.h"

#include "core/fsutil.h"
#include "core/process.h"
#include "core/xdg.h"

#include <gio/gio.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <thread>

#include <dlfcn.h>
#include <fcntl.h>
#include <linux/fs.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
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
    static const std::string cached = []() -> std::string {
        char buf[PATH_MAX];
        const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
        if (n <= 0)
            return {};
        std::string p(buf, static_cast<std::size_t>(n));
        constexpr const char *kDeleted = " (deleted)";
        constexpr std::size_t kDeletedLen = 10;
        if (p.size() > kDeletedLen && p.compare(p.size() - kDeletedLen, kDeletedLen, kDeleted) == 0)
            p.resize(p.size() - kDeletedLen);
        return p;
    }();
    return cached;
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

bool clone_file_fd(int src_fd, int dst_fd) {
#ifdef FICLONE
    return ::ioctl(dst_fd, FICLONE, src_fd) == 0;
#else
    (void)src_fd;
    (void)dst_fd;
    return false;
#endif
}

bool clone_file_path(const std::string &, const std::string &) { return false; }

namespace {

std::string read_sysfs_small(const std::string &path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return {};
    char buf[64];
    const ssize_t n = ::read(fd, buf, sizeof buf - 1);
    ::close(fd);
    if (n <= 0)
        return {};
    buf[n] = '\0';
    return std::string(buf);
}

std::string sysfs_block_attr(dev_t dev, const char *attr) {
    const unsigned maj = major(dev);
    const unsigned min = minor(dev);
    if (maj == 0)
        return {};
    const std::string base = "/sys/dev/block/" + std::to_string(maj) + ":" + std::to_string(min);
    std::string val = read_sysfs_small(base + "/" + attr);
    if (!val.empty())
        return val;
    // Partitions expose removable/queue attributes on their parent whole disk.
    return read_sysfs_small(base + "/../" + attr);
}

bool is_removable_block_dev(dev_t dev) {
    const std::string val = sysfs_block_attr(dev, "removable");
    return !val.empty() && val[0] == '1';
}

} // namespace

WritebackProfile writeback_profile_fd(int fd) {
    WritebackProfile out;
    struct statfs sf{};
    if (::fstatfs(fd, &sf) != 0)
        return out;
    struct stat st{};
    const bool have_stat = (::fstat(fd, &st) == 0);
    constexpr std::size_t kDefaultPace = 16u << 20;
    constexpr std::size_t kSmbPace = 128u << 20;
    switch (static_cast<unsigned long>(sf.f_type)) {
    case 0xFF534D42UL: // CIFS
    case 0xFE534D42UL: // SMB2
    case 0x517BUL:     // SMB
        out.pace_limit = kSmbPace;
        return out;
    case 0x65735546UL: // FUSE
        if (!have_stat || major(st.st_dev) == 0) {
            out.pace_limit = kDefaultPace;
            out.is_fuse = true;
            return out;
        }
        break;
    case 0x6969UL:     // NFS
    case 0x01021997UL: // 9p
    case 0x73757245UL: // Coda
    case 0x5346414FUL: // AFS
    case 0x00C36400UL: // Ceph
        out.pace_limit = kDefaultPace;
        return out;
    default:
        break;
    }
    if (have_stat && is_removable_block_dev(st.st_dev))
        out.pace_limit = kDefaultPace;
    return out;
}

int flush_file_range(int fd, uint64_t offset, uint64_t len, bool is_fuse) {
    if (is_fuse)
        return ::fdatasync(fd);
    return ::sync_file_range(fd, static_cast<off_t>(offset), static_cast<off_t>(len),
                             SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE);
}

int sync_fd_data(int fd) { return ::fdatasync(fd); }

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
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return StorageKind::Unknown;
    const bool remote = is_remote_fd(fd);
    struct stat st{};
    const bool ok = (::fstat(fd, &st) == 0);
    ::close(fd);
    if (remote || !ok)
        return StorageKind::Unknown;
    dev_t dev = st.st_dev;
    // Btrfs and similar multi-device filesystems report major(st_dev) == 0;
    // resolve the backing block device from mountinfo when available.
    if (major(dev) == 0) {
        const auto mounts = read_os_mountinfo();
        const MountInfo *best = nullptr;
        for (const auto &m : mounts) {
            if (path == m.root_path || path_inside(path, m.root_path)) {
                if (!best || m.root_path.size() > best->root_path.size())
                    best = &m;
            }
        }
        if (best && best->source.compare(0, 5, "/dev/") == 0) {
            struct stat dst{};
            if (::stat(best->source.c_str(), &dst) == 0 && S_ISBLK(dst.st_mode))
                dev = dst.st_rdev;
        }
    }
    return parse_rotational_flag(sysfs_block_attr(dev, "queue/rotational"));
}

void set_child_death_signal(pid_t expected_parent) {
    (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (::getppid() != expected_parent)
        ::_exit(1);
}

void harden_worker_process(uint64_t mem_bytes, uint64_t file_bytes, unsigned cpu_seconds,
                           unsigned max_cpus, unsigned worker_slot) {
    (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
    errno = 0;
    const int ignored_nice = ::nice(10);
    (void)ignored_nice;

    if (max_cpus > 0) {
        cpu_set_t available, selected;
        CPU_ZERO(&available);
        if (::sched_getaffinity(0, sizeof available, &available) == 0) {
            std::array<int, CPU_SETSIZE> cpus{};
            unsigned total = 0;
            for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
                if (CPU_ISSET(cpu, &available))
                    cpus[total++] = cpu;
            }
            if (total > max_cpus) {
                CPU_ZERO(&selected);
                const unsigned first = worker_slot * max_cpus;
                for (unsigned i = 0; i < max_cpus; ++i)
                    CPU_SET(cpus[(first + i) % total], &selected);
                (void)::sched_setaffinity(0, sizeof selected, &selected);
            }
        }
    }

    rlimit r{};
    r.rlim_cur = r.rlim_max = 0;
    ::setrlimit(RLIMIT_CORE, &r);
    if (mem_bytes > 0 && ::getrlimit(RLIMIT_AS, &r) == 0) {
        r.rlim_cur = std::min<rlim_t>(r.rlim_max, static_cast<rlim_t>(mem_bytes));
        ::setrlimit(RLIMIT_AS, &r);
    }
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
    case 0x65735546UL: { // FUSE: remote only when not backed by a real block device
        struct stat st{};
        if (::fstat(fd, &st) != 0)
            return true;
        return major(st.st_dev) == 0;
    }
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

void prepare_gui_env() {
    if (std::getenv("LIBDECOR_PLUGIN_DIR"))
        return;
    const char *wl = std::getenv("WAYLAND_DISPLAY");
    if (!wl || !*wl)
        return;
    std::string run = xdg::runtime_dir();
    if (run.empty())
        run = "/tmp";
    // Check whether this binary links the host's libdecor-0.so.0 or uses FLTK's
    // statically bundled libdecor. A bundled libdecor must never dlopen host
    // plugins from /usr/lib/libdecor/plugins-1 (ABI mismatch across distros
    // causes SIGSEGV); give it an empty directory so its built-in fallback runs.
    // When host libdecor-0.so.0 IS linked, expose only libdecor-cairo.so so
    // libdecor-gtk.so does not pull GTK3/GDK/glycin-svg (+22 MiB PSS) into Flo.
    void *host_libdecor = ::dlopen("libdecor-0.so.0", RTLD_NOLOAD | RTLD_LAZY);
    if (!host_libdecor) {
        const std::string empty_dir = run + "/flo-libdecor-bundled-" + std::to_string(::getuid());
        if (::mkdir(empty_dir.c_str(), 0700) != 0 && errno != EEXIST)
            return;
        struct stat st{};
        if (::lstat(empty_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid())
            return;
        ::setenv("LIBDECOR_PLUGIN_DIR", empty_dir.c_str(), 0);
        return;
    }
    ::dlclose(host_libdecor);

    static const char *const kDirs[] = {
        "/usr/lib/libdecor/plugins-1",
        "/usr/lib64/libdecor/plugins-1",
        "/usr/lib/x86_64-linux-gnu/libdecor/plugins-1",
        "/usr/lib/aarch64-linux-gnu/libdecor/plugins-1",
    };
    std::string cairo_plugin;
    for (const char *d : kDirs) {
        const std::string p = std::string(d) + "/libdecor-cairo.so";
        if (::access(p.c_str(), R_OK) == 0) {
            cairo_plugin = p;
            break;
        }
    }
    if (cairo_plugin.empty())
        return;
    const std::string dir = run + "/flo-libdecor-" + std::to_string(::getuid());
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
        return;
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid())
        return;
    const std::string link_path = dir + "/libdecor-cairo.so";
    char target[PATH_MAX];
    const ssize_t n = ::readlink(link_path.c_str(), target, sizeof target - 1);
    if (n < 0 || std::string(target, static_cast<std::size_t>(n)) != cairo_plugin) {
        ::unlink(link_path.c_str());
        if (::symlink(cairo_plugin.c_str(), link_path.c_str()) != 0 && errno != EEXIST)
            return;
    }
    ::setenv("LIBDECOR_PLUGIN_DIR", dir.c_str(), 0);
}

namespace {
struct LinuxDirent64 {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    unsigned char d_type;
    char d_name[];
};
} // namespace

DirScanner::DirScanner(int dir_fd, bool own_fd) : fd_(dir_fd), own_fd_(own_fd) {}

DirScanner::~DirScanner() {
    if (own_fd_ && fd_ >= 0)
        ::close(fd_);
}

bool DirScanner::next(const char *&name, std::size_t &len, unsigned char &d_type) {
    if (fd_ < 0)
        return false;
    for (;;) {
        while (pos_ < end_) {
            const auto *d = reinterpret_cast<const LinuxDirent64 *>(buf_ + pos_);
            if (d->d_reclen == 0 || pos_ + d->d_reclen > end_) {
                pos_ = end_;
                break;
            }
            pos_ += d->d_reclen;
            const char *n = d->d_name;
            if (n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0')))
                continue;
            name = n;
            len = std::strlen(n);
            d_type = d->d_type;
            return true;
        }
        long nread = 0;
        do {
            nread = ::syscall(SYS_getdents64, fd_, buf_, sizeof buf_);
        } while (nread < 0 && errno == EINTR);
        if (nread <= 0)
            return false;
        pos_ = 0;
        end_ = static_cast<std::size_t>(nread);
    }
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

const char *plugin_os() { return "linux"; }

bool has_native_network_mounter() { return false; }

NativeMountResult mount_network_uri(const std::string &, bool, const NativeMountAskPassword &) {
    return {};
}

std::string network_mounts_root() {
    std::string run = xdg::runtime_dir();
    if (run.empty())
        run = "/run/user/" + std::to_string(::getuid());
    return run + "/gvfs";
}

bool is_network_mount_active(const std::string &) { return true; }

namespace {
std::string gio_reason(const ProcessResult &r) {
    std::string line;
    std::size_t start = 0;
    while (start < r.err.size()) {
        auto nl = r.err.find('\n', start);
        std::string l = r.err.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        while (!l.empty() && std::isspace(static_cast<unsigned char>(l.back())))
            l.pop_back();
        if (!l.empty())
            line = l;
        if (nl == std::string::npos)
            break;
        start = nl + 1;
    }
    if (line.compare(0, 5, "gio: ") == 0)
        line = line.substr(5);
    const auto sep = line.find(": ");
    if (sep != std::string::npos) {
        const std::string head = line.substr(0, sep);
        if (head.find("://") != std::string::npos || (!head.empty() && head[0] == '/'))
            line = line.substr(sep + 2);
    }
    if (line.size() > 300)
        line.resize(300);
    if (line.empty())
        line = r.timed_out ? "gio didn't answer in time" : "gio failed";
    return line;
}
} // namespace

std::string unmount_network_share(const std::string &uri, const std::string &) {
    if (xdg::find_program("gio").empty())
        return "gio isn't installed";
    for (int tries = 0;; ++tries) {
        RunOptions opt;
        opt.timeout_ms = 20000;
        opt.max_output = 16 * 1024;
        opt.set_env = {"LC_ALL=C"};
        const ProcessResult r = run_process({"gio", "mount", "-u", uri}, opt);
        if (r.ok())
            return {};
        const std::string reason = gio_reason(r);
        if (reason.find("busy") == std::string::npos)
            return reason;
        if (tries >= 5)
            return "The location is still in use: close the files open in it";
        std::this_thread::sleep_for(std::chrono::milliseconds(300 * (tries + 1)));
    }
}

} // namespace flo::platform
