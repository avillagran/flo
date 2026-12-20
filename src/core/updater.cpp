#include "core/updater.h"

#include "core/fsutil.h"
#include "core/json.h"
#include "core/process.h"
#include "core/xdg.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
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
        return ::unlink(clean_p.c_str()) == 0;
    DIR *d = ::opendir(clean_p.c_str());
    if (!d)
        return false;
    bool ok = true;
    while (dirent *de = ::readdir(d)) {
        if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
            continue;
        if (!remove_tree_inside(path_join(clean_p, de->d_name), clean_r))
            ok = false;
    }
    ::closedir(d);
    if (::rmdir(clean_p.c_str()) != 0)
        ok = false;
    return ok;
}

bool write_file_atomic(const std::string &path, const std::string &data, mode_t mode) {
    const std::string dir = path_dirname(path);
    if (!make_dirs(dir, 0755))
        return false;
    const std::string tmp =
        path_join(dir, "." + path_basename(path) + ".tmp." + std::to_string(::getpid()));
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

bool copy_file_atomic(const std::string &src, const std::string &dst, mode_t mode, std::string &error) {
    const std::string dir = path_dirname(dst);
    if (!make_dirs(dir, 0755)) {
        error = "Could not create directory: " + dir;
        return false;
    }
    const int in_fd = ::open(src.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in_fd < 0) {
        error = "Could not open extracted file: " + src;
        return false;
    }
    const std::string tmp =
        path_join(dir, "." + path_basename(dst) + ".update." + std::to_string(::getpid()));
    ::unlink(tmp.c_str());
    const int out_fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (out_fd < 0) {
        ::close(in_fd);
        error = "Could not stage update in " + dir + ": " + std::strerror(errno);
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
    if (ok && ::chmod(tmp.c_str(), mode) != 0) {
        ok = false;
        error = "Could not set permissions on staged file: " + std::string(std::strerror(errno));
    }
    if (!ok) {
        ::unlink(tmp.c_str());
        return false;
    }
    if (::rename(tmp.c_str(), dst.c_str()) != 0) {
        error = "Could not replace " + dst + ": " + std::strerror(errno);
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}

bool verify_tar_safe(const std::string &archive, std::string &error) {
    RunOptions opt;
    opt.timeout_ms = 15000;
    const ProcessResult list = run_process({"tar", "-tzf", archive}, opt);
    if (!list.ok()) {
        error = "Invalid release archive: " + trim(list.err);
        return false;
    }
    std::size_t pos = 0;
    while (pos < list.out.size()) {
        const std::size_t nl = list.out.find('\n', pos);
        const std::string entry =
            trim(list.out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = nl == std::string::npos ? list.out.size() : nl + 1;
        if (entry.empty())
            continue;
        if (entry[0] == '/' || entry.find("..") != std::string::npos) {
            error = "Refused unsafe archive entry: " + entry;
            return false;
        }
    }
    return true;
}

struct ParsedVersion {
    std::vector<int> nums;
    std::string prerelease;
};

ParsedVersion parse_version(const std::string &raw) {
    ParsedVersion pv;
    std::string s = normalize_version(raw);
    const std::size_t dash = s.find('-');
    if (dash != std::string::npos) {
        pv.prerelease = s.substr(dash + 1);
        s = s.substr(0, dash);
    }
    std::size_t pos = 0;
    while (pos <= s.size()) {
        const std::size_t dot = s.find('.', pos);
        const std::string part = s.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
        int val = 0;
        for (unsigned char c : part) {
            if (!std::isdigit(c))
                break;
            val = val * 10 + (c - '0');
        }
        pv.nums.push_back(val);
        if (dot == std::string::npos)
            break;
        pos = dot + 1;
    }
    return pv;
}

std::string fetch_latest_tag(const std::string &repo, std::string &error) {
    if (xdg::find_program("curl").empty()) {
        error = "curl is required to check for updates";
        return {};
    }
    RunOptions opt;
    opt.timeout_ms = 12000;
    const std::string latest_url = "https://github.com/" + repo + "/releases/latest";
    const ProcessResult redir =
        run_process({"curl", "-fsSLI", "--connect-timeout", "5", "--max-time", "10", "-o", "/dev/null", "-w",
                     "%{url_effective}", latest_url},
                    opt);
    if (redir.ok()) {
        const std::string tag = parse_tag_from_redirect_url(trim(redir.out));
        if (!tag.empty())
            return tag;
    }

    const std::string api_url = "https://api.github.com/repos/" + repo + "/releases/latest";
    const ProcessResult api =
        run_process({"curl", "-fsSL", "--connect-timeout", "5", "--max-time", "10", "-H",
                     "Accept: application/vnd.github+json", "-H", "User-Agent: flo", api_url},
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
        if (!(std::isalnum(c) || c == '.' || c == '-' || c == '_'))
            return false;
    }
    return true;
}

int compare_versions(const std::string &a, const std::string &b) {
    const ParsedVersion pa = parse_version(a);
    const ParsedVersion pb = parse_version(b);
    const std::size_t n = std::max(pa.nums.size(), pb.nums.size());
    for (std::size_t i = 0; i < n; ++i) {
        const int va = i < pa.nums.size() ? pa.nums[i] : 0;
        const int vb = i < pb.nums.size() ? pb.nums[i] : 0;
        if (va != vb)
            return va < vb ? -1 : 1;
    }
    if (pa.prerelease.empty() != pb.prerelease.empty())
        return pa.prerelease.empty() ? 1 : -1;
    if (pa.prerelease != pb.prerelease)
        return pa.prerelease < pb.prerelease ? -1 : 1;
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
    if (exe_path.empty()) {
        reason = "Cannot locate the running Flo executable.";
        return false;
    }
    const std::string bundle = macos_app_bundle_for(exe_path);
    const std::string target_dir = bundle.empty() ? path_dirname(exe_path) : path_dirname(bundle);
    if (target_dir.empty() || ::access(target_dir.c_str(), W_OK) != 0) {
        reason = "Flo is installed in a system folder. Update it with your package manager.";
        return false;
    }
    return true;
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

    auto populate = [&](const std::string &tag, const std::string &dismissed) {
        if (!valid_tag(tag))
            return;
        const std::string norm_tag = (tag[0] == 'v' || tag[0] == 'V') ? ("v" + normalize_version(tag)) : ("v" + tag);
        out.tag = norm_tag;
        out.latest_version = normalize_version(norm_tag);
        out.release_url = "https://github.com/" + repo + "/releases/tag/" + norm_tag;
        const bool newer = compare_versions(out.latest_version, out.current_version) > 0;
        out.available = newer && (force || norm_tag != dismissed);
        out.can_self_update = can_self_update(resolved_exe, out.self_update_reason);
    };

    if (const std::string test_tag = xdg::test_hook("FLO_UPDATE_TEST_TAG"); !test_tag.empty()) {
        const State st = load_state();
        populate(test_tag, force ? std::string() : st.dismissed_tag);
        return true;
    }

    State st = load_state();
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (!force && !should_auto_check(st, now)) {
        if (!st.latest_tag.empty())
            populate(st.latest_tag, st.dismissed_tag);
        return true;
    }

    const std::string tag = fetch_latest_tag(repo, error);
    if (tag.empty())
        return false;

    const std::string norm_tag = (tag[0] == 'v' || tag[0] == 'V') ? ("v" + normalize_version(tag)) : ("v" + tag);
    st.last_check = now;
    st.latest_tag = norm_tag;
    if (force)
        st.dismissed_tag.clear();
    save_state(st);

    populate(norm_tag, st.dismissed_tag);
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

    std::string base_url = xdg::test_hook("FLO_UPDATE_BASE_URL");
    if (base_url.empty()) {
        base_url = "https://github.com/" + repo_name() + "/releases/download/" + norm_tag;
    } else if (base_url.back() == '/') {
        base_url.pop_back();
    }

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

    RunOptions dl_opt;
    dl_opt.timeout_ms = 180000;
    const ProcessResult dl =
        run_process({"curl", "-fsSL", "--connect-timeout", "15", "--max-time", "170", "-o", archive_path, tar_url},
                    dl_opt);
    if (!dl.ok()) {
        error = "Download failed (" + filename + "): " + trim(dl.err.empty() ? "not found" : dl.err);
        return false;
    }
    const ProcessResult dl_sha =
        run_process({"curl", "-fsSL", "--connect-timeout", "15", "--max-time", "30", "-o", sha_path, sha_url},
                    dl_opt);
    if (!dl_sha.ok()) {
        error = "Checksum download failed (" + filename + ".sha256)";
        return false;
    }

    RunOptions chk_opt;
    chk_opt.cwd = stage;
    chk_opt.timeout_ms = 20000;
    std::vector<std::string> chk_argv;
    if (!xdg::find_program("sha256sum").empty()) {
        chk_argv = {"sha256sum", "-c", sha_path};
    } else if (!xdg::find_program("shasum").empty()) {
        chk_argv = {"shasum", "-a", "256", "-c", sha_path};
    } else {
        error = "sha256sum or shasum is required to verify updates";
        return false;
    }
    if (!run_process(chk_argv, chk_opt).ok()) {
        error = "SHA-256 checksum verification failed";
        return false;
    }

    if (!verify_tar_safe(archive_path, error))
        return false;

    const std::string extract_dir = path_join(stage, "extract");
    if (!make_dirs(extract_dir, 0700)) {
        error = "Could not create extraction directory";
        return false;
    }
    RunOptions tar_opt;
    tar_opt.timeout_ms = 60000;
    const ProcessResult ex = run_process({"tar", "-xzf", archive_path, "-C", extract_dir}, tar_opt);
    if (!ex.ok()) {
        error = "Could not extract update archive: " + trim(ex.err);
        return false;
    }

    const std::string bundle = macos_app_bundle_for(resolved_exe);
    if (!bundle.empty()) {
        const std::string new_app = path_join(extract_dir, "Flo.app");
        if (!is_dir(new_app)) {
            error = "Release archive is missing Flo.app";
            return false;
        }
        const std::string parent = path_dirname(bundle);
        const std::string staged_app = path_join(parent, ".Flo.app.update." + std::to_string(::getpid()));
        const std::string backup_app = path_join(parent, ".Flo.app.old." + std::to_string(::getpid()));
        remove_tree_inside(staged_app, staged_app);
        remove_tree_inside(backup_app, backup_app);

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
        remove_tree_inside(backup_app, backup_app);
        return true;
    }

    // Linux (or standalone CLI binary) layout: <stem>/bin/flo (or bin/flo).
    std::string pkg_root = path_join(extract_dir, stem);
    if (!exists_nofollow(path_join(pkg_root, "bin/flo")))
        pkg_root = extract_dir;
    const std::string new_flo = path_join(pkg_root, "bin/flo");
    if (!exists_nofollow(new_flo)) {
        error = "Release archive is missing bin/flo";
        return false;
    }

    const std::string bin_dir = path_dirname(resolved_exe);
    if (!copy_file_atomic(new_flo, resolved_exe, 0755, error))
        return false;

    const std::string new_thumb = path_join(pkg_root, "bin/flo-thumbnailer");
    if (exists_nofollow(new_thumb)) {
        std::string thumb_err;
        if (!copy_file_atomic(new_thumb, path_join(bin_dir, "flo-thumbnailer"), 0755, thumb_err)) {
            error = thumb_err;
            return false;
        }
    }

    // Update desktop entry and icon when installed under <prefix>/bin/.
    if (path_basename(bin_dir) == "bin") {
        const std::string prefix = path_dirname(bin_dir);
        const std::string share_dir = path_join(prefix, "share");
        if (is_dir(share_dir) && ::access(share_dir.c_str(), W_OK) == 0) {
            const std::string desktop_src = path_join(pkg_root, "share/applications/flo.desktop");
            if (exists_nofollow(desktop_src)) {
                std::string ignore;
                copy_file_atomic(desktop_src, path_join(share_dir, "applications/flo.desktop"), 0644, ignore);
            }
            const std::string icon_src = path_join(pkg_root, "share/icons/hicolor/scalable/apps/flo.svg");
            if (exists_nofollow(icon_src)) {
                std::string ignore;
                copy_file_atomic(icon_src, path_join(share_dir, "icons/hicolor/scalable/apps/flo.svg"), 0644, ignore);
            }
        }
    }

    return true;
}

} // namespace flo::updater
