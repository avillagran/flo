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

// Current OS mount table rows.
std::vector<MountInfo> read_os_mountinfo();

// True if `fd` resides on a remote or FUSE filesystem where reading file
// contents is slow.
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

// Coarse wall-clock timestamp in nanoseconds used for undo fences.
int64_t realtime_coarse_ns();

// Converts a GIO content type to an interned MIME string, or nullptr if unknown.
const char *mime_from_content_type(const char *content_type);

// Mount filters for sidebar physical drives.
bool is_ignored_drive_mount(const MountInfo &m);
bool is_removable_mount_path(const std::string &path);

} // namespace platform
} // namespace flo
