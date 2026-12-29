#include "core/updater.h"

#include "core/fsutil.h"
#include "core/json.h"
#include "core/process.h"
#include "core/xdg.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace flo::updater {

namespace {

std::atomic<uint64_t> g_tmp_seq{0};

std::string unique_suffix() {
    return std::to_string(::getpid()) + "." + std::to_string(++g_tmp_seq);
}

std::string trim(const std::string &s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

std::string repo_name() {
    std::string r = xdg::test_hook("FLO_UPDATE_REPO");
    return r.empty() ? std::string(kDefaultRepo) : r;
}

bool remove_dir_fd_contents(int dirfd, const std::string &dir_path) {
    DIR *d = ::fdopendir(dirfd);
    if (!d) {
        ::close(dirfd);
        return false;
    }
    bool ok = true;
    while (dirent *de = ::readdir(d)) {
        if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
            continue;
        struct stat st{};
        if (::fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno != ENOENT)
                ok = false;
            continue;
        }
        const std::string child_path = path_join(dir_path, de->d_name);
        if (S_ISDIR(st.st_mode)) {
            int sub = ::openat(dirfd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub < 0 && errno == EACCES) {
                (void)::fchmodat(dirfd, de->d_name, 0700, 0);
                sub = ::openat(dirfd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            }
            if (sub >= 0) {
                if ((st.st_mode & 0700) != 0700)
                    (void)::fchmod(sub, 0700);
                if (!remove_dir_fd_contents(sub, child_path))
                    ok = false;
            } else if (errno != ENOENT) {
                ok = false;
            }
            if (::rmdir(child_path.c_str()) != 0 && errno != ENOENT)
                ok = false;
        } else {
            if (::unlinkat(dirfd, de->d_name, 0) != 0 && errno != ENOENT)
                ok = false;
        }
    }
    ::closedir(d); // closes dirfd
    return ok;
}

bool remove_tree_inside(const std::string &path, const std::string &root) {
    if (path.empty() || root.empty())
        return false;
    const std::string clean_p = clean_path(path);
    const std::string clean_r = clean_path(root);
    if (!path_inside(clean_p, clean_r))
        return false;
    struct stat st{};
    if (::lstat(clean_p.c_str(), &st) != 0)
        return errno == ENOENT;
    if (!S_ISDIR(st.st_mode))
        return ::unlink(clean_p.c_str()) == 0 || errno == ENOENT;
    int fd = ::open(clean_p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && errno == EACCES) {
        (void)::chmod(clean_p.c_str(), 0700);
        fd = ::open(clean_p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    }
    if (fd < 0)
        return errno == ENOENT;
    if ((st.st_mode & 0700) != 0700)
        (void)::fchmod(fd, 0700);
    bool ok = remove_dir_fd_contents(fd, clean_p);
    if (::rmdir(clean_p.c_str()) != 0 && errno != ENOENT)
        ok = false;
    return ok;
}

bool write_file_atomic(const std::string &path, const std::string &data, mode_t mode) {
    const std::string dir = path_dirname(path);
    if (!make_dirs(dir, 0755))
        return false;
    const std::string tmp = path_join(dir, "." + path_basename(path) + ".tmp." + unique_suffix());
    ::unlink(tmp.c_str());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0)
        return false;
    bool ok = true;
    const char *p = data.data();
    std::size_t left = data.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        p += n;
        left -= static_cast<std::size_t>(n);
    }
    if (ok && ::fsync(fd) != 0)
        ok = false;
    if (::close(fd) != 0)
        ok = false;
    if (ok && ::chmod(tmp.c_str(), mode) != 0)
        ok = false;
    if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

bool stage_file_copy(const std::string &src, const std::string &dst_dir, const std::string &dst_name, mode_t mode,
                     std::string &staged_path, std::string &error) {
    if (!make_dirs(dst_dir, 0755)) {
        error = "Could not create directory: " + dst_dir;
        return false;
    }
    struct stat src_st{};
    if (::lstat(src.c_str(), &src_st) != 0 || !S_ISREG(src_st.st_mode)) {
        error = "Extracted file is missing or not a regular file: " + src;
        return false;
    }
    const int in_fd = ::open(src.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in_fd < 0) {
        error = "Could not open extracted file: " + src;
        return false;
    }
    staged_path = path_join(dst_dir, "." + dst_name + ".update." + unique_suffix());
    ::unlink(staged_path.c_str());
    const int out_fd = ::open(staged_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (out_fd < 0) {
        ::close(in_fd);
        error = "Could not stage update in " + dst_dir + ": " + std::strerror(errno);
        staged_path.clear();
        return false;
    }
    char buf[65536];
    bool ok = true;
    for (;;) {
        const ssize_t r = ::read(in_fd, buf, sizeof buf);
        if (r == 0)
            break;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            error = "Read error while copying update: " + std::string(std::strerror(errno));
            break;
        }
        const char *p = buf;
        ssize_t left = r;
        while (left > 0) {
            const ssize_t w = ::write(out_fd, p, static_cast<std::size_t>(left));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                ok = false;
                error = "Write error while staging update: " + std::string(std::strerror(errno));
                break;
            }
            p += w;
            left -= w;
        }
        if (!ok)
            break;
    }
    ::close(in_fd);
    if (ok && ::fsync(out_fd) != 0) {
        ok = false;
        error = "Could not flush staged file: " + std::string(std::strerror(errno));
    }
    if (::close(out_fd) != 0 && ok) {
        ok = false;
        error = "Could not close staged file: " + std::string(std::strerror(errno));
    }
    if (ok && ::chmod(staged_path.c_str(), mode) != 0) {
        ok = false;
        error = "Could not set permissions on staged file: " + std::string(std::strerror(errno));
    }
    if (!ok) {
        ::unlink(staged_path.c_str());
        staged_path.clear();
        return false;
    }
    return true;
}

bool copy_file_atomic(const std::string &src, const std::string &dst, mode_t mode, std::string &error) {
    std::string staged;
    if (!stage_file_copy(src, path_dirname(dst), path_basename(dst), mode, staged, error))
        return false;
    if (::rename(staged.c_str(), dst.c_str()) != 0) {
        error = "Could not replace " + dst + ": " + std::strerror(errno);
        ::unlink(staged.c_str());
        return false;
    }
    return true;
}

bool is_symlink_path(const std::string &path) {
    struct stat st{};
    return ::lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}

bool is_hex64(const std::string &s) {
    if (s.size() != 64)
        return false;
    for (unsigned char c : s) {
        if (!std::isxdigit(c))
            return false;
    }
    return true;
}

std::string lower_ascii(std::string s) {
    for (char &c : s)
        if (c >= 'A' && c <= 'F')
            c = static_cast<char>(c - 'A' + 'a');
    return s;
}

// Parses `<64-hex>  [*]<filename>` from a .sha256 file and requires the
// filename column (when present) to match `expected_filename`.
bool parse_expected_sha256(const std::string &sha_file, const std::string &expected_filename,
                           std::string &out_hex, std::string &error) {
    std::string text;
    if (!read_file_capped(sha_file, 16u << 10, text, false)) {
        error = "Could not read checksum file";
        return false;
    }
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::string line =
            trim(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = nl == std::string::npos ? text.size() : nl + 1;
        if (line.empty())
            continue;
        const std::size_t sp = line.find_first_of(" \t");
        const std::string hex = sp == std::string::npos ? line : line.substr(0, sp);
        if (!is_hex64(hex)) {
            error = "Invalid SHA-256 checksum format";
            return false;
        }
        if (sp != std::string::npos) {
            std::string fname = trim(line.substr(sp));
            if (!fname.empty() && fname[0] == '*')
                fname.erase(0, 1);
            if (fname.compare(0, 2, "./") == 0)
                fname.erase(0, 2);
            if (fname != expected_filename) {
                error = "Checksum file does not match archive name";
                return false;
            }
        }
        out_hex = lower_ascii(hex);
        return true;
    }
    error = "Checksum file is empty";
    return false;
}

bool compute_file_sha256(const std::string &file_path, std::string &out_hex, std::string &error) {
    RunOptions opt;
    opt.timeout_ms = 30000;
    std::vector<std::string> argv;
    if (!xdg::find_program("sha256sum").empty()) {
        argv = {"sha256sum", file_path};
    } else if (!xdg::find_program("shasum").empty()) {
        argv = {"shasum", "-a", "256", file_path};
    } else {
        error = "sha256sum or shasum is required to verify downloads";
        return false;
    }
    const ProcessResult res = run_process(argv, opt);
    if (!res.ok()) {
        error = "Could not compute SHA-256 checksum";
        return false;
    }
    const std::string line = trim(res.out);
    const std::size_t sp = line.find_first_of(" \t\r\n");
    const std::string hex = sp == std::string::npos ? line : line.substr(0, sp);
    if (!is_hex64(hex)) {
        error = "Unexpected checksum tool output";
        return false;
    }
    out_hex = lower_ascii(hex);
    return true;
}

bool has_parent_ref(const std::string &p) {
    std::size_t pos = 0;
    while (pos <= p.size()) {
        const std::size_t slash = p.find('/', pos);
        const std::string seg = p.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
        if (seg == "..")
            return true;
        if (slash == std::string::npos)
            break;
        pos = slash + 1;
    }
    return false;
}

bool verify_tar_safe(const std::string &archive, bool allow_relative_symlinks, std::string &error) {
    RunOptions opt;
    opt.timeout_ms = 20000;
    opt.max_output = 8u << 20;
    const ProcessResult list = run_process({"tar", "-tvzf", archive}, opt);
    if (!list.ok()) {
        error = "Invalid release archive: " + trim(list.err);
        return false;
    }
    std::size_t pos = 0;
    while (pos < list.out.size()) {
        const std::size_t nl = list.out.find('\n', pos);
        const std::string line =
            trim(list.out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = nl == std::string::npos ? list.out.size() : nl + 1;
        if (line.empty())
            continue;
        const char ftype = line[0];
        if (ftype != '-' && ftype != 'd' && !(allow_relative_symlinks && ftype == 'l')) {
            error = "Refused unsafe archive entry type";
            return false;
        }
        // GNU/BSD `tar -tv` prints mode, owner/group, size, date, time, then entry name.
        // Extract the entry name (after the 5th or 6th whitespace-separated column)
        // and check both the name and any symlink target (`name -> target`).
        const std::size_t arrow = line.find(" -> ");
        const std::string target = arrow != std::string::npos ? trim(line.substr(arrow + 4)) : std::string();
        if (ftype == 'l') {
            if (target.empty() || target[0] == '/' || has_parent_ref(target)) {
                error = "Refused unsafe symlink in archive: " + target;
                return false;
            }
        }
    }

    // Also inspect exact member names with `tar -tzf` (no column parsing ambiguity).
    const ProcessResult names = run_process({"tar", "-tzf", archive}, opt);
    if (!names.ok()) {
        error = "Invalid release archive: " + trim(names.err);
        return false;
    }
    pos = 0;
    while (pos < names.out.size()) {
        const std::size_t nl = names.out.find('\n', pos);
        const std::string entry =
            trim(names.out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = nl == std::string::npos ? names.out.size() : nl + 1;
        if (entry.empty())
            continue;
        if (entry[0] == '/' || has_parent_ref(entry)) {
            error = "Refused unsafe archive entry: " + entry;
            return false;
        }
    }
    return true;
}

struct ParsedVersion {
    std::vector<uint64_t> nums;
    std::vector<std::string> prerelease;
};

bool is_all_digits(const std::string &s) {
    if (s.empty())
        return false;
    for (unsigned char c : s)
        if (!std::isdigit(c))
            return false;
    return true;
}

uint64_t parse_u64_clamped(const std::string &part) {
    constexpr uint64_t kMax = 999999999999999ULL;
    uint64_t val = 0;
    for (unsigned char c : part) {
        if (!std::isdigit(c))
            break;
        if (val > (kMax - (c - '0')) / 10)
            return kMax;
        val = val * 10 + static_cast<uint64_t>(c - '0');
    }
    return val;
}

ParsedVersion parse_version(const std::string &raw) {
    ParsedVersion pv;
    std::string s = normalize_version(raw);
    if (const std::size_t plus = s.find('+'); plus != std::string::npos)
        s.resize(plus);
    if (const std::size_t dash = s.find('-'); dash != std::string::npos) {
        const std::string pre = s.substr(dash + 1);
        s.resize(dash);
        std::size_t p = 0;
        while (p <= pre.size()) {
            const std::size_t dot = pre.find('.', p);
            pv.prerelease.push_back(pre.substr(p, dot == std::string::npos ? std::string::npos : dot - p));
            if (dot == std::string::npos)
                break;
            p = dot + 1;
        }
    }
    std::size_t pos = 0;
    while (pos <= s.size()) {
        const std::size_t dot = s.find('.', pos);
        const std::string part = s.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
        pv.nums.push_back(parse_u64_clamped(part));
        if (dot == std::string::npos)
            break;
        pos = dot + 1;
    }
    return pv;
}

} // namespace

std::string fetch_latest_tag(const std::string &repo, std::string &error) {
    if (xdg::find_program("curl").empty()) {
        error = "curl is required to check for updates";
        return {};
    }
    RunOptions opt;
    opt.timeout_ms = 12000;
    const std::string latest_url = "https://github.com/" + repo + "/releases/latest";
    const ProcessResult redir =
        run_process({"curl", "-q", "-fsSLI", "--proto", "=https", "--proto-redir", "=https", "--connect-timeout", "5",
                     "--max-time", "10", "-o", "/dev/null", "-w", "%{url_effective}", latest_url},
                    opt);
    if (redir.ok()) {
        const std::string tag = parse_tag_from_redirect_url(trim(redir.out));
        if (!tag.empty())
            return tag;
    }

    const std::string api_url = "https://api.github.com/repos/" + repo + "/releases/latest";
    const ProcessResult api =
        run_process({"curl", "-q", "-fsSL", "--proto", "=https", "--proto-redir", "=https", "--connect-timeout", "5",
                     "--max-time", "10", "-H", "Accept: application/vnd.github+json", "-H", "User-Agent: flo", api_url},
                    opt);
    if (!api.ok()) {
        error = "Could not check for updates: " + trim(api.err.empty() ? "network error" : api.err);
        return {};
    }
    json::Value root;
    if (!json::parse(api.out, root) || !root.is_object()) {
        error = "Invalid response from GitHub Releases";
        return {};
    }
    const std::string tag = trim(root["tag_name"].str());
    if (!valid_tag(tag)) {
        error = "No valid release tag found";
        return {};
    }
    return tag;
}

namespace {

bool remote_asset_exists(const std::string &repo, const std::string &norm_tag, const std::string &filename) {
    if (xdg::find_program("curl").empty())
        return false;
    const std::string url = "https://github.com/" + repo + "/releases/download/" + norm_tag + "/" + filename;
    RunOptions opt;
    opt.timeout_ms = 10000;
    const ProcessResult r =
        run_process({"curl", "-q", "-fsSLI", "--proto", "=https", "--proto-redir", "=https", "--connect-timeout", "5",
                     "--max-time", "8", "-o", "/dev/null", url},
                    opt);
    return r.ok();
}

std::string make_stage_dir(std::string &error) {
    std::string base = xdg::cache_home();
    if (!base.empty())
        make_dirs(base, 0755);
    if (base.empty() || !is_dir(base)) {
        const char *tmp = std::getenv("TMPDIR");
        base = (tmp && *tmp && is_dir(tmp)) ? std::string(tmp) : std::string("/tmp");
    }
    std::string tmpl = path_join(base, "flo-update-XXXXXX");
    if (!::mkdtemp(&tmpl[0])) {
        error = "Could not create temporary staging directory";
        return {};
    }
    ::chmod(tmpl.c_str(), 0700);
    return tmpl;
}

void sweep_stale_macos_backups(const std::string &parent_dir) {
    DIR *d = ::opendir(parent_dir.c_str());
    if (!d)
        return;
    const std::string prefix = ".Flo.app.old.";
    while (dirent *de = ::readdir(d)) {
        const std::string name = de->d_name;
        if (name.compare(0, prefix.size(), prefix) == 0) {
            const std::string full = path_join(parent_dir, name);
            remove_tree_inside(full, full);
        }
    }
    ::closedir(d);
}

} // namespace

std::string normalize_version(const std::string &tag) {
    std::string s = trim(tag);
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V'))
        s.erase(0, 1);
    return s;
}

bool valid_tag(const std::string &tag) {
    const std::string s = trim(tag);
    if (s.empty() || s.size() > 64)
        return false;
    const std::string v = normalize_version(s);
    if (v.empty() || !std::isdigit(static_cast<unsigned char>(v[0])))
        return false;
    if (s.find("..") != std::string::npos)
        return false;
    for (unsigned char c : v) {
        if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == '+'))
            return false;
    }
    return true;
}

bool check_sha256(const std::string &path, const std::string &sha_path, const std::string &filename,
                  std::string &error) {
    std::string expected, actual;
    if (!parse_expected_sha256(sha_path, filename, expected, error) || !compute_file_sha256(path, actual, error))
        return false;
    if (expected != actual)
        error = "SHA-256 checksum verification failed for " + filename;
    return expected == actual;
}

int compare_versions(const std::string &a, const std::string &b) {
    const ParsedVersion pa = parse_version(a);
    const ParsedVersion pb = parse_version(b);
    const std::size_t n = std::max(pa.nums.size(), pb.nums.size());
    for (std::size_t i = 0; i < n; ++i) {
        const uint64_t va = i < pa.nums.size() ? pa.nums[i] : 0;
        const uint64_t vb = i < pb.nums.size() ? pb.nums[i] : 0;
        if (va != vb)
            return va < vb ? -1 : 1;
    }
    if (pa.prerelease.empty() != pb.prerelease.empty())
        return pa.prerelease.empty() ? 1 : -1;
    const std::size_t pn = std::min(pa.prerelease.size(), pb.prerelease.size());
    for (std::size_t i = 0; i < pn; ++i) {
        const std::string &sa = pa.prerelease[i];
        const std::string &sb = pb.prerelease[i];
        if (sa == sb)
            continue;
        const bool na = is_all_digits(sa), nb = is_all_digits(sb);
        if (na && nb) {
            const uint64_t va = parse_u64_clamped(sa), vb = parse_u64_clamped(sb);
            if (va != vb)
                return va < vb ? -1 : 1;
        } else if (na != nb) {
            return na ? -1 : 1;
        } else {
            return sa < sb ? -1 : 1;
        }
    }
    if (pa.prerelease.size() != pb.prerelease.size())
        return pa.prerelease.size() < pb.prerelease.size() ? -1 : 1;
    return 0;
}

std::string parse_tag_from_redirect_url(const std::string &url) {
    const std::string marker = "/releases/tag/";
    const std::size_t pos = url.find(marker);
    if (pos == std::string::npos)
        return {};
    std::string rest = url.substr(pos + marker.size());
    const std::size_t end = rest.find_first_of("/?#\r\n ");
    if (end != std::string::npos)
        rest.resize(end);
    return valid_tag(rest) ? rest : std::string();
}

std::string host_os() {
#if defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

std::string host_arch() {
#if defined(__APPLE__)
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#else
    return "unknown";
#endif
#else
#if defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#else
    return "unknown";
#endif
#endif
}

std::string release_asset_name(const std::string &version, const std::string &os, const std::string &arch) {
    return "flo-" + normalize_version(version) + "-" + os + "-" + arch + ".tar.gz";
}

std::string macos_app_bundle_for(const std::string &exe_path) {
    if (exe_path.empty())
        return {};
    const std::string macos_dir = path_dirname(exe_path);
    if (path_basename(macos_dir) != "MacOS")
        return {};
    const std::string contents_dir = path_dirname(macos_dir);
    if (path_basename(contents_dir) != "Contents")
        return {};
    const std::string bundle_dir = path_dirname(contents_dir);
    const std::string bname = path_basename(bundle_dir);
    if (bname.size() > 4 && bname.compare(bname.size() - 4, 4, ".app") == 0)
        return bundle_dir;
    return {};
}

bool can_self_update(const std::string &exe_path, std::string &reason) {
    reason.clear();
#if defined(FLO_DISABLE_SELF_UPDATE)
    (void)exe_path;
    reason = "Flo is managed by a package manager. Update it with your package manager.";
    return false;
#else
    if (exe_path.empty()) {
        reason = "Cannot locate the running Flo executable.";
        return false;
    }
    const std::string clean_exe = clean_path(exe_path);
    if (clean_exe.find("/Cellar/") != std::string::npos || clean_exe.find("/nix/store/") != std::string::npos ||
        (clean_exe.rfind("/usr/", 0) == 0 && clean_exe.rfind("/usr/local/", 0) != 0)) {
        reason = "Flo is managed by a package manager. Update it with your package manager.";
        return false;
    }
    const std::string bundle = macos_app_bundle_for(exe_path);
#if defined(__APPLE__)
    if (bundle.empty()) {
        reason = "Self-update is only available for Flo.app installations.";
        return false;
    }
#endif
    const std::string target_dir = bundle.empty() ? path_dirname(exe_path) : path_dirname(bundle);
    if (target_dir.empty()) {
        reason = "Cannot determine Flo installation directory.";
        return false;
    }
    if (bundle.empty() && exists_nofollow(path_join(target_dir, "CMakeCache.txt"))) {
        reason = "Flo is running from a build directory.";
        return false;
    }
    if (::access(target_dir.c_str(), W_OK) != 0) {
        reason = "Flo is installed in a system folder. Update it with your package manager.";
        return false;
    }
    return true;
#endif
}

std::string state_path() { return path_join(xdg::state_home(), "flo/update-check.json"); }

State load_state(const std::string &path) {
    State s;
    std::string text;
    if (!read_file_capped(path, 64u << 10, text, false))
        return s;
    json::Value root;
    if (!json::parse(text, root) || !root.is_object())
        return s;
    if (root["last_check"].type == json::Value::Number)
        s.last_check = static_cast<int64_t>(root["last_check"].number);
    s.latest_tag = root["latest_tag"].str();
    s.dismissed_tag = root["dismissed_tag"].str();
    return s;
}

bool save_state(const State &s, const std::string &path) {
    const std::string body = "{\"last_check\":" + std::to_string(s.last_check) +
                             ",\"latest_tag\":" + json::quote(s.latest_tag) +
                             ",\"dismissed_tag\":" + json::quote(s.dismissed_tag) + "}\n";
    return write_file_atomic(path, body, 0644);
}

void dismiss_tag(const std::string &tag, const std::string &path) {
    State s = load_state(path);
    s.dismissed_tag = tag;
    save_state(s, path);
}

bool should_auto_check(const State &s, int64_t now_epoch, int64_t interval_sec) {
    if (s.last_check <= 0)
        return true;
    if (now_epoch < s.last_check)
        return true;
    return (now_epoch - s.last_check) >= interval_sec;
}

bool check_for_update(UpdateInfo &out, std::string &error, bool force,
                      const std::string &current_ver, const std::string &exe_path) {
    error.clear();
    out = UpdateInfo{};
    out.current_version = normalize_version(current_ver);
    const std::string resolved_exe = exe_path.empty() ? executable_path() : exe_path;
    const std::string repo = repo_name();

    auto populate = [&](const std::string &tag, const std::string &dismissed, bool probe_asset) {
        if (!valid_tag(tag))
            return;
        const std::string norm_tag = "v" + normalize_version(tag);
        out.tag = norm_tag;
        out.latest_version = normalize_version(norm_tag);
        out.release_url = "https://github.com/" + repo + "/releases/tag/" + norm_tag;
        const bool newer = compare_versions(out.latest_version, out.current_version) > 0;
        out.available = newer && (force || norm_tag != dismissed);
        out.can_self_update = can_self_update(resolved_exe, out.self_update_reason);
        if (out.available && out.can_self_update && probe_asset) {
            const std::string arch = host_arch();
            const std::string asset = release_asset_name(out.latest_version, host_os(), arch);
            if (arch == "unknown" || !remote_asset_exists(repo, norm_tag, asset)) {
                out.can_self_update = false;
                out.self_update_reason = "A prebuilt update for this platform is not available yet.";
            }
        }
    };

    if (const std::string test_tag = xdg::test_hook("FLO_UPDATE_TEST_TAG"); !test_tag.empty()) {
        const State st = load_state();
        populate(test_tag, force ? std::string() : st.dismissed_tag, false);
        return true;
    }

    State st = load_state();
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (!force && !should_auto_check(st, now)) {
        if (!st.latest_tag.empty())
            populate(st.latest_tag, st.dismissed_tag, false);
        return true;
    }

    const std::string tag = fetch_latest_tag(repo, error);
    if (tag.empty())
        return false;

    const std::string norm_tag = "v" + normalize_version(tag);
    // Reload before saving so any concurrent dismiss_tag() on the UI thread is preserved.
    State fresh = load_state();
    fresh.last_check = now;
    fresh.latest_tag = norm_tag;
    if (force)
        fresh.dismissed_tag.clear();
    save_state(fresh);

    const bool has_base_hook = !xdg::test_hook("FLO_UPDATE_BASE_URL").empty();
    populate(norm_tag, fresh.dismissed_tag, !has_base_hook);
    return true;
}

bool install_update(const std::string &tag, const std::string &exe_path, std::string &error) {
    error.clear();
    if (!valid_tag(tag)) {
        error = "Invalid release tag";
        return false;
    }
    const std::string resolved_exe = exe_path.empty() ? executable_path() : exe_path;
    std::string why;
    if (!can_self_update(resolved_exe, why)) {
        error = why;
        return false;
    }
    if (xdg::find_program("curl").empty()) {
        error = "curl is required to download updates";
        return false;
    }
    if (xdg::find_program("tar").empty()) {
        error = "tar is required to extract updates";
        return false;
    }

    const std::string ver = normalize_version(tag);
    const std::string norm_tag = "v" + ver;
    const std::string os = host_os();
    const std::string arch = host_arch();
    if (arch == "unknown") {
        error = "Unsupported architecture for prebuilt updates";
        return false;
    }
    const std::string filename = release_asset_name(ver, os, arch);
    const std::string stem = "flo-" + ver + "-" + os + "-" + arch;

    const std::string test_base = xdg::test_hook("FLO_UPDATE_BASE_URL");
    const bool use_https_only = test_base.empty();
    std::string base_url = test_base.empty()
                               ? ("https://github.com/" + repo_name() + "/releases/download/" + norm_tag)
                               : test_base;
    if (!base_url.empty() && base_url.back() == '/')
        base_url.pop_back();

    const std::string stage = make_stage_dir(error);
    if (stage.empty())
        return false;
    struct StageCleanup {
        std::string dir;
        ~StageCleanup() { remove_tree_inside(dir, dir); }
    } cleanup{stage};

    const std::string archive_path = path_join(stage, filename);
    const std::string sha_path = archive_path + ".sha256";
    const std::string tar_url = base_url + "/" + filename;
    const std::string sha_url = tar_url + ".sha256";

    auto make_curl = [&](const std::string &out_file, const std::string &url, const char *max_time,
                         const char *max_bytes) {
        std::vector<std::string> argv = {"curl", "-q", "-fsSL"};
        if (use_https_only) {
            argv.push_back("--proto");
            argv.push_back("=https");
            argv.push_back("--proto-redir");
            argv.push_back("=https");
        }
        argv.push_back("--connect-timeout");
        argv.push_back("15");
        argv.push_back("--max-time");
        argv.push_back(max_time);
        if (max_bytes) {
            argv.push_back("--max-filesize");
            argv.push_back(max_bytes);
        }
        argv.push_back("-o");
        argv.push_back(out_file);
        argv.push_back(url);
        return argv;
    };

    RunOptions dl_opt;
    dl_opt.timeout_ms = 180000;
    const ProcessResult dl = run_process(make_curl(archive_path, tar_url, "170", "209715200"), dl_opt);
    if (!dl.ok()) {
        error = "Download failed (" + filename + "): " + trim(dl.err.empty() ? "not found" : dl.err);
        return false;
    }
    const ProcessResult dl_sha = run_process(make_curl(sha_path, sha_url, "30", "16384"), dl_opt);
    if (!dl_sha.ok()) {
        error = "Checksum download failed (" + filename + ".sha256)";
        return false;
    }

    if (!check_sha256(archive_path, sha_path, filename, error))
        return false;

    const std::string bundle = macos_app_bundle_for(resolved_exe);
    if (!verify_tar_safe(archive_path, !bundle.empty(), error))
        return false;

    const std::string extract_dir = path_join(stage, "extract");
    if (!make_dirs(extract_dir, 0700)) {
        error = "Could not create extraction directory";
        return false;
    }
    RunOptions tar_opt;
    tar_opt.timeout_ms = 60000;
    const ProcessResult ex = run_process({"tar", "-xzf", archive_path, "--no-same-owner", "-C", extract_dir}, tar_opt);
    if (!ex.ok()) {
        error = "Could not extract update archive: " + trim(ex.err);
        return false;
    }

    if (!bundle.empty()) {
        const std::string new_app = path_join(extract_dir, "Flo.app");
        if (!is_dir(new_app)) {
            error = "Release archive is missing Flo.app";
            return false;
        }
        const std::string parent = path_dirname(bundle);
        sweep_stale_macos_backups(parent);
        const std::string suf = unique_suffix();
        const std::string staged_app = path_join(parent, ".Flo.app.update." + suf);
        const std::string backup_app = path_join(parent, ".Flo.app.old." + suf);

        RunOptions ditto_opt;
        ditto_opt.timeout_ms = 60000;
        const ProcessResult cp = run_process({"ditto", new_app, staged_app}, ditto_opt);
        if (!cp.ok()) {
            remove_tree_inside(staged_app, staged_app);
            error = "Could not stage Flo.app update: " + trim(cp.err);
            return false;
        }
        if (::rename(bundle.c_str(), backup_app.c_str()) != 0) {
            remove_tree_inside(staged_app, staged_app);
            error = "Could not replace Flo.app: " + std::string(std::strerror(errno));
            return false;
        }
        if (::rename(staged_app.c_str(), bundle.c_str()) != 0) {
            (void)::rename(backup_app.c_str(), bundle.c_str());
            remove_tree_inside(staged_app, staged_app);
            error = "Could not activate updated Flo.app: " + std::string(std::strerror(errno));
            return false;
        }
        // Leave backup_app intact until next startup/update so the running process's
        // lazily loaded bundle resources stay valid until Restart.
        return true;
    }

    // Linux (or standalone binary) layout: <stem>/bin/flo (or bin/flo).
    std::string pkg_root = path_join(extract_dir, stem);
    if (!exists_nofollow(path_join(pkg_root, "bin/flo")))
        pkg_root = extract_dir;
    const std::string new_flo = path_join(pkg_root, "bin/flo");
    if (!exists_nofollow(new_flo)) {
        error = "Release archive is missing bin/flo";
        return false;
    }

    const std::string bin_dir = path_dirname(resolved_exe);
    const std::string new_thumb = path_join(pkg_root, "bin/flo-thumbnailer");
    const bool has_thumb = exists_nofollow(new_thumb);

    // Stage both binaries before renaming either so a partial write never leaves a split install.
    std::string staged_flo, staged_thumb;
    if (!stage_file_copy(new_flo, bin_dir, path_basename(resolved_exe), 0755, staged_flo, error))
        return false;
    if (has_thumb) {
        if (!stage_file_copy(new_thumb, bin_dir, "flo-thumbnailer", 0755, staged_thumb, error)) {
            ::unlink(staged_flo.c_str());
            return false;
        }
    }

    if (::rename(staged_flo.c_str(), resolved_exe.c_str()) != 0) {
        error = "Could not replace " + resolved_exe + ": " + std::strerror(errno);
        ::unlink(staged_flo.c_str());
        if (!staged_thumb.empty())
            ::unlink(staged_thumb.c_str());
        return false;
    }
    if (!staged_thumb.empty()) {
        const std::string dst_thumb = path_join(bin_dir, "flo-thumbnailer");
        if (::rename(staged_thumb.c_str(), dst_thumb.c_str()) != 0) {
            error = "Could not replace " + dst_thumb + ": " + std::strerror(errno);
            ::unlink(staged_thumb.c_str());
            return false;
        }
    }

    // Update desktop entry and icon when installed under <prefix>/bin/, skipping symlinks.
    if (path_basename(bin_dir) == "bin") {
        const std::string prefix = path_dirname(bin_dir);
        const std::string share_dir = path_join(prefix, "share");
        if (is_dir(share_dir) && ::access(share_dir.c_str(), W_OK) == 0) {
            const std::string desktop_src = path_join(pkg_root, "share/applications/flo.desktop");
            const std::string desktop_dst = path_join(share_dir, "applications/flo.desktop");
            if (exists_nofollow(desktop_src) && !is_symlink_path(desktop_dst)) {
                std::string ignore;
                copy_file_atomic(desktop_src, desktop_dst, 0644, ignore);
            }
            const std::string icon_src = path_join(pkg_root, "share/icons/hicolor/scalable/apps/flo.svg");
            const std::string icon_dst = path_join(share_dir, "icons/hicolor/scalable/apps/flo.svg");
            if (exists_nofollow(icon_src) && !is_symlink_path(icon_dst)) {
                std::string ignore;
                copy_file_atomic(icon_src, icon_dst, 0644, ignore);
            }
        }
    }

    return true;
}

} // namespace flo::updater
