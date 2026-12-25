// Small OS abstraction layer shared by the core and UI.
// Implementations live in src/platform/linux/ and src/platform/macos/.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <vector>

namespace flo {

struct MountInfo;

namespace platform {

const struct timespec &stat_mtim(const struct stat &st);
const struct timespec &stat_atim(const struct stat &st);
const struct timespec &stat_ctim(const struct stat &st);

bool set_cloexec(int fd);
bool set_nonblock(int fd);

int make_pipe_cloexec(int fds[2], bool nonblock = false);
int make_socketpair_cloexec(int sv[2]);
ssize_t send_no_signal(int fd, const void *buf, std::size_t len);
// Async-signal-safe: closes every open descriptor >= `lowest` in a forked child.
void close_fds_from(int lowest);

// A pollable wake-up descriptor: eventfd on Linux, a non-blocking pipe on macOS.
class WakeFd {
public:
    WakeFd() = default;
    ~WakeFd();
    WakeFd(const WakeFd &) = delete;
    WakeFd &operator=(const WakeFd &) = delete;

    bool open();
    void close();
    bool valid() const;
    int read_fd() const;
    void signal() const;
    void drain() const;

private:
    int fds_[2] = {-1, -1};
};

// Full path of the running executable, or "" if unknown.
std::string executable_path();

// Atomic rename that refuses to replace an existing destination.
// Returns 0 on success, -1 with errno set on failure (ENOSYS/EINVAL/ENOTSUP
// means the caller may fall back to linkat/unlinkat).
int rename_noreplace(int old_dirfd, const char *old_name, int new_dirfd, const char *new_name);

// Fast in-kernel file copy (copy_file_range on Linux; ENOSYS on macOS).
ssize_t copy_file_fast(int src_fd, int dst_fd, std::size_t max_bytes);

// Copy-on-write clone of a regular file (ioctl FICLONE on Linux Btrfs/XFS;
// returns false when unsupported or cross-filesystem).
bool clone_file_fd(int src_fd, int dst_fd);

// Copy-on-write clone creating a new regular file at `dst` without following
// symlinks (clonefile on macOS APFS; returns false on Linux or unsupported FS).
bool clone_file_path(const std::string &src, const std::string &dst);

// Adaptive writeback pacing profile for a destination file descriptor.
// `pace_limit == 0` means an unpaced local internal disk.
struct WritebackProfile {
    std::size_t pace_limit = 0;
    bool is_fuse = false;
};
WritebackProfile writeback_profile_fd(int fd);

// Flushes written data for range `[offset, offset + len)` on paced targets
// (sync_file_range on Linux block devices, fdatasync on Linux FUSE, fsync on macOS).
int flush_file_range(int fd, uint64_t offset, uint64_t len, bool is_fuse);

// Flushes file data to storage (fdatasync on Linux, fsync on macOS).
int sync_fd_data(int fd);

// Storage hardware class for choosing tree-walk concurrency.
enum class StorageKind : uint8_t { Unknown, SolidState, Spinning };
StorageKind parse_rotational_flag(const std::string &text);
StorageKind storage_kind(const std::string &path);

// Async-signal-safe: arranges for a forked child to terminate if `expected_parent`
// dies (PR_SET_PDEATHSIG on Linux; no-op on macOS where pipe EOF notifies the child).
void set_child_death_signal(pid_t expected_parent);

// Hardens a worker process (flo-thumbnailer) with lower priority, rlimits,
// parent-death signal, and rotating CPU affinity so decoder thread pools stay
// within their memory budget. Zero means leave that limit unchanged.
void harden_worker_process(uint64_t mem_bytes, uint64_t file_bytes, unsigned cpu_seconds,
                           unsigned max_cpus, unsigned worker_slot);

// Current OS mount table rows.
std::vector<MountInfo> read_os_mountinfo();

// True if `fd` resides on a remote or non-block FUSE filesystem where reading
// file contents is slow.
bool is_remote_fd(int fd);

// Reads the creation/birth time of `path` (without following a final symlink)
// as nanoseconds since the Unix epoch. Returns false if unavailable.
bool read_birth_time_ns(const std::string &path, int64_t &out_ns);

// Changes permissions of `path` without following a final symlink, verifying
// the opened object with `verify` (when non-empty) before applying.
// Returns true on success; sets `error` on failure.
bool chmod_nofollow(const std::string &path, mode_t mode,
                    const std::function<bool(const struct stat &)> &verify, std::string &error);

// Physical memory footprint (PSS on Linux, physical footprint on macOS) in KiB, or 0.
uint64_t process_memory_kb(pid_t pid);

// Live footer memory label for the current process, or "".
std::string self_memory_label();

// Returns the first line from /proc/self/status starting with `prefix` on Linux,
// or "" on platforms without /proc.
std::string self_status_line(const char *prefix);

// Allocator tuning for long-running GUI sessions (glibc on Linux; no-op on macOS).
void configure_allocator();
void trim_heap();

// Early display-environment setup before FLTK opens a display connection.
// On Linux Wayland, prefers libdecor's lightweight Cairo plugin over GTK3 so
// GTK/GDK/glycin-svg are not pulled into the process. No-op on macOS.
void prepare_gui_env();

// High-throughput batch directory scanner taking ownership of an open
// directory fd. Linux uses SYS_getdents64 with a stack buffer (zero heap
// allocations per directory); macOS wraps fdopendir/readdir.
class DirScanner {
public:
    explicit DirScanner(int dir_fd, bool own_fd = true);
    ~DirScanner();
    DirScanner(const DirScanner &) = delete;
    DirScanner &operator=(const DirScanner &) = delete;

    // Advances to the next entry (skipping "." and "..").
    bool next(const char *&name, std::size_t &len, unsigned char &d_type);

private:
    int fd_ = -1;
    bool own_fd_ = true;
    void *impl_ = nullptr;
    std::size_t pos_ = 0;
    std::size_t end_ = 0;
    alignas(8) char buf_[32768];
};

// Coarse wall-clock timestamp in nanoseconds used for undo fences.
int64_t realtime_coarse_ns();

// Converts a GIO content type to an interned MIME string, or nullptr if unknown.
const char *mime_from_content_type(const char *content_type);

// Mount filters for sidebar physical drives.
bool is_ignored_drive_mount(const MountInfo &m);
bool is_removable_mount_path(const std::string &path);

// OS tag used in native release plugin archive names ("linux" or "macos").
const char *plugin_os();

// Platform-native network mounting (Linux delegates to GIO/GVfs; macOS mounts
// sftp:// / ssh:// via rclone nfsmount or sshfs and smb:// via mount_smbfs).
struct NativeMountPrompt {
    std::string message;
    std::string user;
    bool needs_user = false;
};
struct NativeMountReply {
    bool accepted = false;
    std::string user;
    std::string password;
};
using NativeMountAskPassword = std::function<NativeMountReply(const NativeMountPrompt &)>;

struct NativeMountResult {
    bool handled = false;
    std::string local_path;
    std::string landing;
    std::string error;
};

bool has_native_network_mounter();
NativeMountResult mount_network_uri(const std::string &uri, bool trusted_host,
                                    const NativeMountAskPassword &ask_password);
std::string network_mounts_root();
bool is_network_mount_active(const std::string &path);
std::string unmount_network_share(const std::string &uri, const std::string &path);

} // namespace platform
} // namespace flo
