// gvfsd-fuse's restart (core/gvfs_fuse.h), read from a fixture /proc: no
// process is signalled and nothing is mounted or unmounted here.
#include "harness.h"

#include "core/gvfs_fuse.h"

#include <set>
#include <sys/stat.h>
#include <unistd.h>

using namespace flo;
using namespace flo_test;

namespace {

// One fixture process: its cmdline (NUL-separated), cwd and open files.
void fake_process(const std::string &proc, int pid, const std::string &cmdline, const std::string &cwd,
                  const std::vector<std::string> &fds, const std::string &smaps = {}) {
    const std::string d = proc + "/" + std::to_string(pid);
    ::mkdir(d.c_str(), 0700);
    write_file(d + "/cmdline", cmdline);
    if (!smaps.empty())
        write_file(d + "/smaps_rollup", smaps);
    if (!cwd.empty())
        CHECK(::symlink(cwd.c_str(), (d + "/cwd").c_str()) == 0);
    ::mkdir((d + "/fd").c_str(), 0700);
    for (size_t i = 0; i < fds.size(); ++i)
        CHECK(::symlink(fds[i].c_str(), (d + "/fd/" + std::to_string(i)).c_str()) == 0);
}

const std::string kMount = "/run/user/1001/gvfs";

} // namespace

TEST(gvfs_fuse_reads_pss_and_mountinfo) {
    CHECK_EQ(gvfs_fuse::pss_kb("Rss:  120000 kB\nPss:  115330 kB\nPss_Dirty: 9 kB\n"), uint64_t(115330));
    CHECK_EQ(gvfs_fuse::pss_kb("Rss: 1 kB\n"), uint64_t(0));
    const std::string info = "22 1 0:21 / /proc rw - proc proc rw\n"
                             "98 30 0:55 / /run/user/1001/gvfs rw,nosuid - fuse.gvfsd-fuse gvfsd-fuse rw\n"
                             "99 30 0:56 / /media/My\\040Disk rw - ext4 /dev/sdb1 rw\n";
    CHECK(gvfs_fuse::mounted(kMount, info));
    CHECK(gvfs_fuse::mounted("/run/user/1001/gvfs/", info));
    CHECK(gvfs_fuse::mounted("/media/My Disk", info));
    CHECK(!gvfs_fuse::mounted("/run/user/1001", info));
    CHECK(!gvfs_fuse::mounted("/media/My", info));
}

// The real /proc reports a size of 0 for these files: they are read to
// the end, not by their size.
TEST(gvfs_fuse_reads_the_real_proc) {
    CHECK(gvfs_fuse::process_pss_kb(::getpid()) > 0);
}

TEST(gvfs_fuse_finds_the_bridge_for_its_mount_point) {
    const std::string proc = private_dir("gvfs-proc");
    using std::string;
    fake_process(proc, 2715, string("/usr/lib/gvfsd\0", 15), "/", {});
    fake_process(proc, 2722, string("/usr/lib/gvfsd-fuse\0/run/user/1001/gvfs\0-f\0", 43), "/", {},
                 "Rss: 124144 kB\nPss: 115330 kB\n");
    fake_process(proc, 3000, string("/usr/lib/gvfsd-fuse\0/elsewhere\0-f\0", 34), "/", {});
    write_file(proc + "/self", ""); // not a pid: skipped
    gvfs_fuse::Bridge b;
    CHECK(gvfs_fuse::find(kMount, b, proc));
    CHECK_EQ(int(b.pid), 2722);
    CHECK_EQ(b.exe, std::string("/usr/lib/gvfsd-fuse"));
    CHECK_EQ(b.mountpoint, kMount);
    CHECK_EQ(b.pss_kb, uint64_t(115330));
    gvfs_fuse::Bridge none;
    CHECK(!gvfs_fuse::find("/run/user/1001/other", none, proc));
}

TEST(gvfs_fuse_sees_who_is_inside_the_bridge) {
    const std::string proc = private_dir("gvfs-users");
    using std::string;
    const string bridge_cmd("/usr/lib/gvfsd-fuse\0/run/user/1001/gvfs\0-f\0", 43);
    fake_process(proc, 2722, bridge_cmd, "/", {"/dev/fuse"});
    fake_process(proc, 10, string("bash\0", 5), "/run/user/1001/gvfs/sftp:host=node/home", {"/dev/pts/1"});
    fake_process(proc, 11, string("mpv\0", 4), "/home/me", {"/dev/null", "/run/user/1001/gvfs/smb-share:server=nas/v.mkv"});
    fake_process(proc, 12, string("flo\0", 4), "/run/user/1001/gvfs", {});
    fake_process(proc, 13, string("vim\0", 4), "/home/me", {"/run/user/1001/gvfsx/notes", "anon_inode:inotify"});
    const std::vector<pid_t> in = gvfs_fuse::users(kMount, 12, 2722, proc);
    CHECK(std::set<pid_t>(in.begin(), in.end()) == std::set<pid_t>({10, 11}));
    CHECK(gvfs_fuse::users(kMount, 10, 11, proc).size() == 1); // 12, flo, then counts
}
