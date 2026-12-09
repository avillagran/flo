// macOS native network mounting for Flo.
//
// GLib/GIO on macOS ships without GVfs daemons, so g_file_mount_enclosing_volume
// fails with G_IO_ERROR_NOT_SUPPORTED ("volume doesn't implement mount").
// This implementation mounts:
//   - sftp:// and ssh:// via rclone nfsmount (uses macOS's built-in NFSv3
//     kernel client — no macFUSE kext required) with sshfs fallback, and
//   - smb:// via macOS's built-in /sbin/mount_smbfs.
// Mounts live inside $XDG_CACHE_HOME/flo/mounts/net using GVfs directory
// names (sftp:host=..., smb-share:server=...,share=...) so Flo's sidebar,
// breadcrumbs, Tailscale matching and Disconnect work identically to Linux.

#include "platform/platform.h"

#include "core/fsutil.h"
#include "core/process.h"
#include "core/uri.h"
#include "core/xdg.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <pwd.h>
#include <sstream>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace flo::platform {

namespace {

std::string trim(const std::string &s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

std::string lower_ascii(std::string s) {
    for (char &c : s)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string last_error_line(const ProcessResult &r, const std::string &fallback) {
    const std::string &src = !r.err.empty() ? r.err : r.out;
    std::string line;
    std::size_t start = 0;
    while (start < src.size()) {
        const auto nl = src.find('\n', start);
        std::string cur = trim(src.substr(start, nl == std::string::npos ? std::string::npos : nl - start));
        if (!cur.empty())
            line = cur;
        if (nl == std::string::npos)
            break;
        start = nl + 1;
    }
    if (line.size() > 300)
        line.resize(300);
    if (line.empty())
        return r.timed_out ? "Connection timed out" : fallback;
    return line;
}

std::string find_tool(const char *name) {
    std::string found = xdg::find_program(name);
    if (!found.empty())
        return found;
    // Finder-launched GUI apps on macOS do not inherit Homebrew's PATH.
    const std::string candidates[] = {
        std::string("/opt/homebrew/bin/") + name,
        std::string("/usr/local/bin/") + name,
    };
    for (const auto &c : candidates) {
        if (::access(c.c_str(), X_OK) == 0)
            return c;
    }
    return {};
}

std::string current_username() {
    if (const char *u = std::getenv("USER"); u && *u)
        return u;
    if (const passwd *pw = ::getpwuid(::getuid()))
        if (pw->pw_name && *pw->pw_name)
            return pw->pw_name;
    return {};
}

std::string expand_tilde(const std::string &p) {
    if (p == "~")
        return xdg::home();
    if (p.size() >= 2 && p[0] == '~' && p[1] == '/')
        return xdg::home() + p.substr(1);
    return p;
}

std::string realpath_or_clean(const std::string &path) {
    char buf[PATH_MAX];
    if (::realpath(path.c_str(), buf))
        return clean_path(buf);
    return clean_path(path);
}

bool valid_token(const std::string &s, bool allow_colon = false) {
    if (s.empty() || s[0] == '-')
        return false;
    for (unsigned char c : s) {
        if (c < 0x21 || c == 0x7f || c == '/' || c == '\\' || c == ',')
            return false;
        if (!allow_colon && c == ':')
            return false;
    }
    return true;
}

bool valid_port(const std::string &p) {
    if (p.empty() || p.size() > 5)
        return false;
    int v = 0;
    for (unsigned char c : p) {
        if (!std::isdigit(c))
            return false;
        v = v * 10 + (c - '0');
    }
    return v >= 1 && v <= 65535;
}

std::string percent_encode_userinfo(const std::string &s) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(char(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0f]);
        }
    }
    return out;
}

struct ParsedUri {
    std::string scheme;
    std::string user;
    std::string password;
    std::string host;
    std::string port;
    std::string path; // decoded path starting with '/' or empty
};

bool parse_uri(const std::string &raw, ParsedUri &out) {
    const auto sep = raw.find("://");
    if (sep == std::string::npos || sep == 0)
        return false;
    out.scheme = lower_ascii(raw.substr(0, sep));
    std::string rest = raw.substr(sep + 3);
    const auto slash = rest.find('/');
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string raw_path = slash == std::string::npos ? std::string() : rest.substr(slash);

    if (const auto at = authority.rfind('@'); at != std::string::npos) {
        std::string userinfo = authority.substr(0, at);
        authority = authority.substr(at + 1);
        const auto colon = userinfo.find(':');
        std::string u_enc = colon == std::string::npos ? userinfo : userinfo.substr(0, colon);
        std::string p_enc = colon == std::string::npos ? std::string() : userinfo.substr(colon + 1);
        if (!percent_decode(u_enc, out.user))
            out.user = u_enc;
        if (!p_enc.empty() && !percent_decode(p_enc, out.password))
            out.password = p_enc;
    }

    if (!authority.empty() && authority[0] == '[') {
        const auto close = authority.find(']');
        if (close == std::string::npos)
            return false;
        out.host = authority.substr(1, close - 1);
        if (close + 1 < authority.size() && authority[close + 1] == ':')
            out.port = authority.substr(close + 2);
    } else if (const auto colon = authority.rfind(':'); colon != std::string::npos) {
        out.host = authority.substr(0, colon);
        out.port = authority.substr(colon + 1);
    } else {
        out.host = authority;
    }

    if (!valid_token(out.host, true))
        return false;
    if (!out.user.empty() && !valid_token(out.user))
        return false;
    if (!out.port.empty() && !valid_port(out.port))
        return false;

    if (!raw_path.empty()) {
        std::string decoded;
        if (!percent_decode(raw_path, decoded) || decoded.find('\0') != std::string::npos)
            return false;
        out.path = decoded;
    }
    return true;
}

struct SshConfig {
    std::string hostname;
    std::string user;
    std::string port;
    std::vector<std::string> identity_files;
};

SshConfig resolve_ssh_config(const std::string &host, const std::string &uri_user, const std::string &uri_port) {
    SshConfig cfg;
    cfg.hostname = host;
    cfg.user = uri_user;
    cfg.port = uri_port.empty() ? "22" : uri_port;

    std::vector<std::string> argv = {"/usr/bin/ssh", "-G"};
    if (!uri_user.empty()) {
        argv.push_back("-l");
        argv.push_back(uri_user);
    }
    if (!uri_port.empty()) {
        argv.push_back("-p");
        argv.push_back(uri_port);
    }
    argv.push_back("--");
    argv.push_back(host);

    RunOptions opt;
    opt.timeout_ms = 3000;
    opt.max_output = 64 * 1024;
    const ProcessResult r = run_process(argv, opt);
    if (!r.ok())
        return cfg;

    std::istringstream in(r.out);
    std::string line;
    while (std::getline(in, line)) {
        const auto sp = line.find(' ');
        if (sp == std::string::npos)
            continue;
        const std::string k = lower_ascii(line.substr(0, sp));
        const std::string v = trim(line.substr(sp + 1));
        if (v.empty())
            continue;
        if (k == "hostname")
            cfg.hostname = v;
        else if (k == "user" && uri_user.empty())
            cfg.user = v;
        else if (k == "port" && uri_port.empty() && valid_port(v))
            cfg.port = v;
        else if (k == "identityfile")
            cfg.identity_files.push_back(expand_tilde(v));
    }
    return cfg;
}

std::string pick_ssh_key_file(const SshConfig &cfg) {
    auto exists_regular = [](const std::string &p) {
        struct stat st {};
        return !p.empty() && ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
    };
    for (const auto &f : cfg.identity_files) {
        if (exists_regular(f))
            return f;
    }
    const std::string ssh_dir = xdg::home() + "/.ssh/";
    for (const char *name : {"id_ed25519", "id_ecdsa", "id_rsa"}) {
        if (exists_regular(ssh_dir + name))
            return ssh_dir + name;
    }
    return {};
}

bool looks_like_auth_failure(const std::string &err) {
    const std::string low = lower_ascii(err);
    return low.find("unable to authenticate") != std::string::npos ||
           low.find("permission denied") != std::string::npos ||
           low.find("no supported methods remain") != std::string::npos ||
           low.find("authentication failed") != std::string::npos ||
           low.find("passphrase") != std::string::npos ||
           low.find("auth") != std::string::npos;
}

std::string sftp_landing(const std::string &mount_dir, const std::string &user, const std::string &subpath) {
    if (!subpath.empty() && subpath != "/") {
        std::string sub = subpath;
        while (sub.size() > 1 && sub.back() == '/')
            sub.pop_back();
        if (sub.find("..") == std::string::npos) {
            const std::string target = mount_dir + sub;
            if (is_dir(target))
                return target;
        }
    }
    if (!user.empty()) {
        const std::string linux_home = mount_dir + "/home/" + user;
        if (is_dir(linux_home))
            return linux_home;
        const std::string mac_home = mount_dir + "/Users/" + user;
        if (is_dir(mac_home))
            return mac_home;
    }
    return mount_dir;
}

bool wait_for_mount(const std::string &mount_dir, int timeout_ms) {
    const int steps = std::max(1, timeout_ms / 150);
    for (int i = 0; i < steps; ++i) {
        if (is_network_mount_active(mount_dir))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
    return is_network_mount_active(mount_dir);
}

std::string obscure_rclone_password(const std::string &rclone_bin, const std::string &password) {
    RunOptions opt;
    opt.timeout_ms = 5000;
    opt.stdin_data = password + "\n";
    const ProcessResult r = run_process({rclone_bin, "obscure", "-"}, opt);
    if (!r.ok())
        return {};
    return trim(r.out);
}

NativeMountResult mount_sftp_rclone(const std::string &rclone_bin, const ParsedUri &u,
                                    const std::string &mount_dir,
                                    const NativeMountAskPassword &ask_password) {
    NativeMountResult out;
    out.handled = true;

    const SshConfig cfg = resolve_ssh_config(u.host, u.user, u.port);
    std::string eff_user = !cfg.user.empty() ? cfg.user : current_username();
    const std::string eff_host = !cfg.hostname.empty() ? cfg.hostname : u.host;
    const std::string eff_port = !cfg.port.empty() ? cfg.port : "22";
    const std::string key_file = pick_ssh_key_file(cfg);

    auto make_env = [&](const std::string &user, const std::string &obscured_pass) {
        std::vector<std::string> env = {
            "RCLONE_SFTP_HOST=" + eff_host,
            "RCLONE_SFTP_PORT=" + eff_port,
            "RCLONE_SFTP_KEY_USE_AGENT=true",
        };
        if (!user.empty())
            env.push_back("RCLONE_SFTP_USER=" + user);
        if (!key_file.empty() && obscured_pass.empty())
            env.push_back("RCLONE_SFTP_KEY_FILE=" + key_file);
        if (!obscured_pass.empty())
            env.push_back("RCLONE_SFTP_PASS=" + obscured_pass);
        return env;
    };

    auto probe = [&](const std::vector<std::string> &env) {
        RunOptions opt;
        opt.timeout_ms = 12000;
        opt.max_output = 64 * 1024;
        opt.set_env = env;
        return run_process(
            {rclone_bin, "--config", "/dev/null", "lsd", ":sftp:/", "--contimeout", "8s", "--retries", "1",
             "--low-level-retries", "1"},
            opt);
    };

    std::string obscured_pass;
    if (!u.password.empty())
        obscured_pass = obscure_rclone_password(rclone_bin, u.password);

    std::vector<std::string> env = make_env(eff_user, obscured_pass);
    ProcessResult pr = probe(env);

    for (int tries = 0; !pr.ok() && tries < 3; ++tries) {
        const std::string reason = last_error_line(pr, "SFTP authentication failed");
        if (!looks_like_auth_failure(reason) || !ask_password) {
            out.error = reason;
            ::rmdir(mount_dir.c_str());
            return out;
        }
        NativeMountPrompt prompt;
        prompt.message = "Enter password for SFTP on " + u.host;
        prompt.user = eff_user;
        prompt.needs_user = u.user.empty();
        const NativeMountReply rep = ask_password(prompt);
        if (!rep.accepted) {
            ::rmdir(mount_dir.c_str());
            return out; // cancelled (empty error)
        }
        if (!rep.user.empty())
            eff_user = rep.user;
        obscured_pass = obscure_rclone_password(rclone_bin, rep.password);
        if (obscured_pass.empty()) {
            out.error = "Could not prepare password for rclone";
            ::rmdir(mount_dir.c_str());
            return out;
        }
        env = make_env(eff_user, obscured_pass);
        pr = probe(env);
    }

    if (!pr.ok()) {
        out.error = last_error_line(pr, "SFTP authentication failed");
        ::rmdir(mount_dir.c_str());
        return out;
    }

    RunOptions mopt;
    mopt.timeout_ms = 15000;
    mopt.max_output = 64 * 1024;
    mopt.set_env = env;
    mopt.keep_group = true; // keep background rclone nfsmount daemon alive

    const ProcessResult mr = run_process(
        {rclone_bin, "--config", "/dev/null", "nfsmount", ":sftp:/", mount_dir, "--vfs-cache-mode", "writes",
         "--vfs-cache-max-age", "30m", "--dir-cache-time", "5m", "--attr-timeout", "1m", "--daemon"},
        mopt);
    if (!mr.ok()) {
        out.error = last_error_line(mr, "rclone nfsmount failed");
        ::rmdir(mount_dir.c_str());
        return out;
    }
    if (!wait_for_mount(mount_dir, 6000)) {
        out.error = "SFTP mount did not come online in time";
        ::rmdir(mount_dir.c_str());
        return out;
    }

    out.local_path = mount_dir;
    out.landing = sftp_landing(mount_dir, eff_user, u.path);
    return out;
}

NativeMountResult mount_sftp_sshfs(const std::string &sshfs_bin, const ParsedUri &u,
                                   const std::string &mount_dir,
                                   const NativeMountAskPassword &ask_password) {
    NativeMountResult out;
    out.handled = true;

    const SshConfig cfg = resolve_ssh_config(u.host, u.user, u.port);
    std::string eff_user = !cfg.user.empty() ? cfg.user : current_username();
    const std::string eff_port = !cfg.port.empty() ? cfg.port : "22";

    auto try_mount = [&](const std::string &user, const std::string &password, bool batch) {
        const std::string target = (user.empty() ? u.host : (user + "@" + u.host)) + ":/";
        std::vector<std::string> argv = {
            sshfs_bin, target, mount_dir, "-p", eff_port, "-o",
            batch ? "BatchMode=yes,reconnect,StrictHostKeyChecking=accept-new"
                  : "password_stdin,reconnect,StrictHostKeyChecking=accept-new",
        };
        RunOptions opt;
        opt.timeout_ms = 15000;
        opt.max_output = 64 * 1024;
        opt.keep_group = true;
        if (!batch)
            opt.stdin_data = password + "\n";
        return run_process(argv, opt);
    };

    ProcessResult r = u.password.empty() ? try_mount(eff_user, {}, true) : try_mount(eff_user, u.password, false);
    for (int tries = 0; !r.ok() && tries < 3; ++tries) {
        const std::string reason = last_error_line(r, "sshfs mount failed");
        if (!looks_like_auth_failure(reason) || !ask_password) {
            out.error = reason;
            ::rmdir(mount_dir.c_str());
            return out;
        }
        NativeMountPrompt prompt;
        prompt.message = "Enter password for SFTP on " + u.host;
        prompt.user = eff_user;
        prompt.needs_user = u.user.empty();
        const NativeMountReply rep = ask_password(prompt);
        if (!rep.accepted) {
            ::rmdir(mount_dir.c_str());
            return out;
        }
        if (!rep.user.empty())
            eff_user = rep.user;
        r = try_mount(eff_user, rep.password, false);
    }

    if (!r.ok() || !wait_for_mount(mount_dir, 4000)) {
        out.error = last_error_line(r, "sshfs mount failed");
        ::rmdir(mount_dir.c_str());
        return out;
    }
    out.local_path = mount_dir;
    out.landing = sftp_landing(mount_dir, eff_user, u.path);
    return out;
}

NativeMountResult mount_smb_macos(const ParsedUri &u, const NativeMountAskPassword &ask_password) {
    NativeMountResult out;
    out.handled = true;

    std::string path = u.path;
    while (!path.empty() && path.front() == '/')
        path.erase(path.begin());
    const auto slash = path.find('/');
    const std::string share = slash == std::string::npos ? path : path.substr(0, slash);
    const std::string subpath = slash == std::string::npos ? std::string() : path.substr(slash);
    if (share.empty() || !valid_token(share)) {
        out.error = "Enter an SMB share name (e.g. smb://host/Share)";
        return out;
    }

    const std::string root = network_mounts_root();
    if (!make_dirs(root, 0700)) {
        out.error = "Could not create mount directory";
        return out;
    }
    std::string dir_name = "smb-share:server=" + u.host + ",share=" + share;
    if (!u.user.empty())
        dir_name += ",user=" + u.user;
    if (!u.port.empty())
        dir_name += ",port=" + u.port;
    const std::string mount_dir = root + "/" + dir_name;
    if (!make_dirs(mount_dir, 0700)) {
        out.error = "Could not create SMB mount point";
        return out;
    }
    if (is_network_mount_active(mount_dir)) {
        out.local_path = mount_dir;
        out.landing = (!subpath.empty() && is_dir(mount_dir + subpath)) ? (mount_dir + subpath) : mount_dir;
        return out;
    }

    auto try_smb = [&](const std::string &user, const std::string &password) {
        std::string url = "//";
        if (!user.empty()) {
            url += percent_encode_userinfo(user);
            if (!password.empty())
                url += ":" + percent_encode_userinfo(password);
            url += "@";
        } else {
            url += "guest:@";
        }
        url += u.host;
        if (!u.port.empty())
            url += ":" + u.port;
        url += "/" + percent_encode_userinfo(share);
        RunOptions opt;
        opt.timeout_ms = 15000;
        opt.max_output = 64 * 1024;
        return run_process({"/sbin/mount_smbfs", "-N", url, mount_dir}, opt);
    };

    std::string eff_user = u.user;
    ProcessResult r = try_smb(eff_user, u.password);
    for (int tries = 0; !r.ok() && tries < 3 && ask_password; ++tries) {
        NativeMountPrompt prompt;
        prompt.message = "Enter credentials for SMB share " + u.host + "/" + share;
        prompt.user = eff_user.empty() ? current_username() : eff_user;
        prompt.needs_user = true;
        const NativeMountReply rep = ask_password(prompt);
        if (!rep.accepted) {
            ::rmdir(mount_dir.c_str());
            return out;
        }
        eff_user = rep.user;
        r = try_smb(eff_user, rep.password);
    }

    if (!r.ok() || !is_network_mount_active(mount_dir)) {
        out.error = last_error_line(r, "SMB mount failed");
        ::rmdir(mount_dir.c_str());
        return out;
    }
    out.local_path = mount_dir;
    out.landing = (!subpath.empty() && is_dir(mount_dir + subpath)) ? (mount_dir + subpath) : mount_dir;
    return out;
}

} // namespace

bool has_native_network_mounter() { return true; }

std::string network_mounts_root() { return xdg::cache_home() + "/flo/mounts/net"; }

bool is_network_mount_active(const std::string &path) {
    if (path.empty())
        return false;
    struct statfs st {};
    if (::statfs(path.c_str(), &st) != 0)
        return false;
    return realpath_or_clean(st.f_mntonname) == realpath_or_clean(path);
}

NativeMountResult mount_network_uri(const std::string &uri, bool, const NativeMountAskPassword &ask_password) {
    NativeMountResult out;
    out.handled = true;

    ParsedUri u;
    if (!parse_uri(uri, u)) {
        out.error = "Invalid network address: " + uri;
        return out;
    }

    if (u.scheme == "sftp" || u.scheme == "ssh") {
        const std::string root = network_mounts_root();
        if (!make_dirs(root, 0700)) {
            out.error = "Could not create mount directory";
            return out;
        }
        std::string dir_name = "sftp:host=" + u.host;
        if (!u.user.empty())
            dir_name += ",user=" + u.user;
        if (!u.port.empty())
            dir_name += ",port=" + u.port;
        const std::string mount_dir = root + "/" + dir_name;
        if (!make_dirs(mount_dir, 0700)) {
            out.error = "Could not create SFTP mount point";
            return out;
        }
        if (is_network_mount_active(mount_dir)) {
            const SshConfig cfg = resolve_ssh_config(u.host, u.user, u.port);
            const std::string eff_user = !cfg.user.empty() ? cfg.user : current_username();
            out.local_path = mount_dir;
            out.landing = sftp_landing(mount_dir, eff_user, u.path);
            return out;
        }

        const std::string rclone_bin = find_tool("rclone");
        if (!rclone_bin.empty())
            return mount_sftp_rclone(rclone_bin, u, mount_dir, ask_password);

        const std::string sshfs_bin = find_tool("sshfs");
        if (!sshfs_bin.empty())
            return mount_sftp_sshfs(sshfs_bin, u, mount_dir, ask_password);

        ::rmdir(mount_dir.c_str());
        out.error = "SFTP on macOS requires rclone (brew install rclone) or sshfs";
        return out;
    }

    if (u.scheme == "smb")
        return mount_smb_macos(u, ask_password);

    out.error = "Unsupported network protocol on macOS: " + u.scheme;
    return out;
}

std::string unmount_network_share(const std::string &, const std::string &path) {
    if (path.empty())
        return "Nothing to disconnect";
    const std::string root = network_mounts_root();
    const bool inside_net = path_inside(path, root) && clean_path(path) != clean_path(root);
    const bool inside_vol = path_inside(path, "/Volumes") && clean_path(path) != "/Volumes";
    if (!inside_net && !inside_vol)
        return "Refusing to unmount outside Flo network mounts";

    for (int tries = 0; tries < 5; ++tries) {
        if (!is_network_mount_active(path)) {
            if (inside_net)
                ::rmdir(path.c_str());
            return {};
        }
        RunOptions opt;
        opt.timeout_ms = 15000;
        opt.max_output = 16 * 1024;
        ProcessResult r = run_process({"/sbin/umount", path}, opt);
        if (!r.ok())
            r = run_process({"/usr/sbin/diskutil", "unmount", path}, opt);
        if (r.ok() || !is_network_mount_active(path)) {
            if (inside_net)
                ::rmdir(path.c_str());
            return {};
        }
        const std::string reason = last_error_line(r, "Could not disconnect");
        if (lower_ascii(reason).find("busy") == std::string::npos)
            return reason;
        std::this_thread::sleep_for(std::chrono::milliseconds(300 * (tries + 1)));
    }
    return "The location is still in use: close the files open in it";
}

} // namespace flo::platform
