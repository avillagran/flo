#include "core/gvfs_fuse.h"

#include "core/fsutil.h"
#include "core/process.h"
#include "core/xdg.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/resource.h>
#endif

namespace flo::gvfs_fuse {

namespace {

// /proc files report a size of 0: read until the end (up to `cap`).
std::string slurp(const std::string &path, std::size_t cap = 1 << 20) {
    std::string out;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return out;
    char buf[8192];
    while (out.size() < cap) {
        const ssize_t r = ::read(fd, buf, sizeof buf);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        out.append(buf, size_t(r));
    }
    ::close(fd);
    if (out.size() > cap)
        out.resize(cap);
    return out;
}

std::string link_target(const std::string &path) {
    char buf[4096];
    const ssize_t n = ::readlink(path.c_str(), buf, sizeof buf);
    return n > 0 ? std::string(buf, size_t(n)) : std::string();
}

// The calling user's processes listed in `proc`.
std::vector<pid_t> own_pids(const std::string &proc) {
    std::vector<pid_t> out;
    DIR *d = ::opendir(proc.c_str());
    if (!d)
        return out;
    const uid_t me = ::getuid();
    while (dirent *e = ::readdir(d)) {
        char *end = nullptr;
        const long pid = std::strtol(e->d_name, &end, 10);
        if (pid <= 0 || *end)
            continue;
        struct stat st {};
        if (::stat((proc + "/" + e->d_name).c_str(), &st) == 0 && st.st_uid == me)
            out.push_back(pid_t(pid));
    }
    ::closedir(d);
    return out;
}

std::vector<std::string> cmdline(const std::string &proc, pid_t pid) {
    const std::string raw = slurp(proc + "/" + std::to_string(pid) + "/cmdline", 64 * 1024);
    std::vector<std::string> args;
    size_t start = 0;
    for (size_t i = 0; i < raw.size(); ++i)
        if (raw[i] == '\0') {
            args.push_back(raw.substr(start, i - start));
            start = i + 1;
        }
    if (start < raw.size())
        args.push_back(raw.substr(start));
    return args;
}

// mountinfo escapes space, tab, newline and backslash as \ooo.
std::string unescape(const std::string &s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 3 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '3') {
            out += char((s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0'));
            i += 3;
        } else {
            out += s[i];
        }
    }
    return out;
}

bool alive(pid_t pid) { return ::kill(pid, 0) == 0 || errno == EPERM; }

bool is_mounted(const std::string &mountpoint) { return mounted(mountpoint, slurp("/proc/self/mountinfo", 4 << 20)); }

// Waits up to `ms` for `ready`, checking every 50 ms.
template <typename F> bool wait_for(int ms, F ready) {
    for (int t = 0; t < ms; t += 50) {
        if (ready())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return ready();
}

// The bridge in its own session, out of Flo's process group (when there is
// no systemd --user to give it a service of its own).
bool spawn_detached(const std::vector<std::string> &argv) {
    std::vector<char *> args;
    for (const auto &a : argv)
        args.push_back(const_cast<char *>(a.c_str()));
    args.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0)
        return false;
    if (pid == 0) {
        if (::fork() != 0)
            ::_exit(0);
        ::setsid();
        ::signal(SIGPIPE, SIG_DFL);
        const int null = ::open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null >= 0) {
            ::dup2(null, 0);
            ::dup2(null, 1);
        }
        for (int fd = 3; fd < 1024; ++fd)
            ::close(fd);
        ::execv(args[0], args.data());
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

} // namespace

uint64_t pss_kb(const std::string &smaps_rollup) {
    std::istringstream in(smaps_rollup);
    std::string line;
    while (std::getline(in, line))
        if (line.compare(0, 4, "Pss:") == 0)
            return std::strtoull(line.c_str() + 4, nullptr, 10);
    return 0;
}

uint64_t process_pss_kb(pid_t pid, const std::string &proc) {
#if defined(__APPLE__)
    if (proc == "/proc") {
        rusage_info_v4 info{};
        if (::proc_pid_rusage(pid, RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t *>(&info)) == 0 &&
            info.ri_phys_footprint > 0)
            return info.ri_phys_footprint / 1024;
        return 0;
    }
#endif
    return pss_kb(slurp(proc + "/" + std::to_string(pid) + "/smaps_rollup", 64 * 1024));
}

bool find(const std::string &mountpoint, Bridge &out, const std::string &proc) {
    const std::string mp = clean_path(mountpoint);
    for (pid_t pid : own_pids(proc)) {
        const std::vector<std::string> args = cmdline(proc, pid);
        if (args.empty() || path_basename(args[0]) != "gvfsd-fuse")
            continue;
        bool serves = false;
        for (size_t i = 1; i < args.size(); ++i)
            serves = serves || (!args[i].empty() && args[i][0] == '/' && clean_path(args[i]) == mp);
        if (!serves)
            continue;
        out.pid = pid;
        out.exe = args[0][0] == '/' ? args[0] : link_target(proc + "/" + std::to_string(pid) + "/exe");
        out.mountpoint = mp;
        out.pss_kb = process_pss_kb(pid, proc);
        return !out.exe.empty();
    }
    return false;
}

std::vector<pid_t> users(const std::string &mountpoint, pid_t self, pid_t bridge, const std::string &proc) {
    std::vector<pid_t> out;
    const std::string mp = clean_path(mountpoint);
    auto inside = [&](const std::string &target) { return !target.empty() && target[0] == '/' && path_inside(target, mp); };
    for (pid_t pid : own_pids(proc)) {
        if (pid == self || pid == bridge)
            continue;
        const std::string base = proc + "/" + std::to_string(pid);
        bool uses = inside(link_target(base + "/cwd")) || inside(link_target(base + "/root"));
        if (!uses) {
            if (DIR *d = ::opendir((base + "/fd").c_str())) {
                while (dirent *e = ::readdir(d)) {
                    if (e->d_name[0] == '.')
                        continue;
                    if (inside(link_target(base + "/fd/" + e->d_name))) {
                        uses = true;
                        break;
                    }
                }
                ::closedir(d);
            }
        }
        if (uses)
            out.push_back(pid);
    }
    return out;
}

bool mounted(const std::string &mountpoint, const std::string &mountinfo) {
    const std::string mp = clean_path(mountpoint);
    std::istringstream in(mountinfo);
    std::string line;
    while (std::getline(in, line)) {
        // id parent major:minor root MOUNTPOINT ...
        std::istringstream f(line);
        std::string id, parent, dev, root, point;
        if (f >> id >> parent >> dev >> root >> point && unescape(point) == mp)
            return true;
    }
    return false;
}

bool restart(const Bridge &b) {
    if (b.pid <= 0 || b.exe.empty() || b.mountpoint.empty())
        return false;
    if (::kill(b.pid, SIGTERM) != 0 && errno != ESRCH)
        return false;
    // gvfsd-fuse unmounts on SIGTERM; a bridge that died without it leaves
    // a dead mount behind, which fusermount takes away.
    wait_for(5000, [&] { return !alive(b.pid); });
    if (!wait_for(2000, [&] { return !is_mounted(b.mountpoint); })) {
        RunOptions opt;
        opt.timeout_ms = 5000;
        if (!run_process({"fusermount3", "-u", "-z", b.mountpoint}, opt).ok())
            run_process({"fusermount", "-u", "-z", b.mountpoint}, opt);
        if (is_mounted(b.mountpoint))
            return false;
    }
    // A transient service of its own, as gvfsd's was: it outlives Flo and
    // whatever scope Flo was started in.
    bool started = false;
    if (!xdg::find_program("systemd-run").empty()) {
        RunOptions opt;
        opt.timeout_ms = 10000;
        const std::string unit = "flo-gvfsd-fuse-" + std::to_string(::time(nullptr));
        started = run_process({"systemd-run", "--user", "--quiet", "--collect", "--unit=" + unit,
                               "--description=GVfs FUSE bridge (restarted by Flo)", b.exe, b.mountpoint, "-f"},
                              opt)
                      .ok();
    }
    if (!started && !spawn_detached({b.exe, b.mountpoint, "-f"}))
        return false;
    return wait_for(5000, [&] { return is_mounted(b.mountpoint); });
}

void check_async(const std::string &mountpoint, uint64_t limit_kb, EventQueue::Poster poster,
                 std::function<void(Check)> done) {
    std::thread([mountpoint, limit_kb, poster, done] {
        Check c;
        Bridge b;
        if (find(mountpoint, b)) {
            c.before_kb = c.after_kb = b.pss_kb;
            if (b.pss_kb <= limit_kb) {
                c.outcome = Outcome::Small;
            } else if (!users(mountpoint, ::getpid(), b.pid).empty()) {
                c.outcome = Outcome::InUse;
            } else if (restart(b)) {
                c.outcome = Outcome::Restarted;
                Bridge now;
                if (wait_for(2000, [&] { return find(mountpoint, now); }))
                    c.after_kb = now.pss_kb;
            } else {
                c.outcome = Outcome::Failed;
            }
        }
        poster.post([done, c] { done(c); });
    }).detach();
}

} // namespace flo::gvfs_fuse
