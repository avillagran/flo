// gvfsd-fuse, the bridge that shows GVfs locations as ordinary paths under
// $XDG_RUNTIME_DIR/gvfs, keeps a node for every file looked up there (about
// 70 bytes each) until the kernel lets it go: a recursive walk of a mounted
// server (`find /` crossing the bridge) took it to 115 MB, and minutes after
// a walk it still holds several times the 3 MB it starts with. Flo restarts
// it once it has grown and nothing is using it. The connections themselves live in their backends
// (gvfsd-sftp, gvfsd-smb...), so they stay mounted; the new bridge shows them
// again at once.
#pragma once

#include "core/event_queue.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <sys/types.h>

namespace flo::gvfs_fuse {

struct Bridge {
    pid_t pid = 0;
    std::string exe;        // the program to start again (argv[0])
    std::string mountpoint; // its mount point
    uint64_t pss_kb = 0;    // its proportional memory (smaps_rollup)
};

// The memory a smaps_rollup text reports ("Pss:" in kB; 0 when absent).
uint64_t pss_kb(const std::string &smaps_rollup);

// A process's memory, from its smaps_rollup (0 when unreadable).
uint64_t process_pss_kb(pid_t pid, const std::string &proc = "/proc");

// The calling user's gvfsd-fuse serving `mountpoint`, read from `proc`.
bool find(const std::string &mountpoint, Bridge &out, const std::string &proc = "/proc");

// Processes of the calling user, other than `self` and `bridge`, whose
// working directory, root or an open file lies inside `mountpoint`. Only
// link targets are read (readlink): nothing inside the bridge is touched.
std::vector<pid_t> users(const std::string &mountpoint, pid_t self, pid_t bridge, const std::string &proc = "/proc");

// Whether `mountpoint` is a mount point in a mountinfo text.
bool mounted(const std::string &mountpoint, const std::string &mountinfo);

// Stops the bridge, waits for its mount to go and starts it again as a
// transient user service (systemd-run), or detached when there is no
// systemd. True when the new bridge serves the mount point again.
bool restart(const Bridge &bridge);

enum class Outcome { None, Small, InUse, Restarted, Failed };
struct Check {
    Outcome outcome = Outcome::None;
    uint64_t before_kb = 0, after_kb = 0;
};

// On a worker thread: finds the bridge for `mountpoint` and restarts it when
// it uses more than `limit_kb` and nothing is inside it. `done` runs through
// the poster.
void check_async(const std::string &mountpoint, uint64_t limit_kb, EventQueue::Poster poster,
                 std::function<void(Check)> done);

} // namespace flo::gvfs_fuse
