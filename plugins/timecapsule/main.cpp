// Flo external plugin: Apple Time Capsule (SMB1/NT1 via libsmbclient + FUSE3).
//
// Keeps legacy SMB1/NT1 isolated inside a per-mount 0700 private smb.conf so
// Flo never requires sudo, never weakens system /etc/samba/smb.conf, and adds
// zero dependencies or bytes to the main flo binary.
#define FUSE_USE_VERSION 31
#include <fuse3/fuse.h>
#include <libsmbclient.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

// --- Minimal JSON helpers (self-contained, zero extra deps) -----------------

std::string json_quote(const std::string &s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    out.push_back('"');
    return out;
}

// Extracts a flat string field from a simple JSON object (handles escapes).
std::string json_get_string(const std::string &doc, const std::string &key) {
    const std::string needle = "\"" + key + "\"";
    std::size_t pos = 0;
    while ((pos = doc.find(needle, pos)) != std::string::npos) {
        pos += needle.size();
        while (pos < doc.size() && std::isspace(static_cast<unsigned char>(doc[pos])))
            ++pos;
        if (pos >= doc.size() || doc[pos] != ':')
            continue;
        ++pos;
        while (pos < doc.size() && std::isspace(static_cast<unsigned char>(doc[pos])))
            ++pos;
        if (pos >= doc.size() || doc[pos] != '"')
            return {};
        ++pos;
        std::string out;
        while (pos < doc.size() && doc[pos] != '"') {
            if (doc[pos] == '\\' && pos + 1 < doc.size()) {
                ++pos;
                switch (doc[pos]) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                default: out.push_back(doc[pos]); break;
                }
            } else {
                out.push_back(doc[pos]);
            }
            ++pos;
        }
        return out;
    }
    return {};
}

std::string read_stdin_all() {
    std::ostringstream ss;
    ss << std::cin.rdbuf();
    return ss.str();
}

std::string read_file_all(const std::string &path) {
    std::ifstream f(path);
    if (!f)
        return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool write_file_mode(const std::string &path, const std::string &data, mode_t mode) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0)
        return false;
    std::size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::write(fd, data.data() + off, data.size() - off);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            ::close(fd);
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    ::fchmod(fd, mode);
    ::close(fd);
    return true;
}

bool mkdirs(const std::string &path, mode_t mode) {
    if (path.empty())
        return false;
    std::string cur;
    for (std::size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 1) {
            if (::mkdir(cur.c_str(), mode) != 0 && errno != EEXIST)
                return false;
        }
    }
    return ::mkdir(cur.c_str(), mode) == 0 || errno == EEXIST;
}

void remove_tree(const std::string &path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0)
        return;
    if (!S_ISDIR(st.st_mode)) {
        ::unlink(path.c_str());
        return;
    }
    if (DIR *d = ::opendir(path.c_str())) {
        while (dirent *de = ::readdir(d)) {
            if (std::strcmp(de->d_name, ".") == 0 || std::strcmp(de->d_name, "..") == 0)
                continue;
            remove_tree(path + "/" + de->d_name);
        }
        ::closedir(d);
    }
    ::rmdir(path.c_str());
}

std::string cache_root() {
    if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg)
        return std::string(xdg) + "/flo/mounts/timecapsule";
    const char *home = std::getenv("HOME");
    return std::string(home ? home : "/tmp") + "/.cache/flo/mounts/timecapsule";
}

std::string sanitize_slug(const std::string &s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.')
            out.push_back(static_cast<char>(c));
        else
            out.push_back('_');
    }
    if (out.empty())
        out = "share";
    return out;
}

bool valid_field(const std::string &s) {
    if (s.empty() || s.size() > 128)
        return false;
    if (s.find("..") != std::string::npos || s.find('/') != std::string::npos || s.find('\\') != std::string::npos)
        return false;
    for (unsigned char c : s)
        if (c < 0x20)
            return false;
    return true;
}

bool is_mounted(const std::string &mountpoint) {
    std::ifstream f("/proc/mounts");
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream ls(line);
        std::string dev, mp;
        if (ls >> dev >> mp) {
            // Unescape \040 spaces in /proc/mounts
            std::string unesc;
            for (std::size_t i = 0; i < mp.size(); ++i) {
                if (mp[i] == '\\' && i + 3 < mp.size() && mp.compare(i, 4, "\\040") == 0) {
                    unesc.push_back(' ');
                    i += 3;
                } else {
                    unesc.push_back(mp[i]);
                }
            }
            if (unesc == mountpoint)
                return true;
        }
    }
    return false;
}

int run_cmd_capture(const std::vector<std::string> &argv, std::string &out, int timeout_ms = 2000) {
    int pfd[2];
    if (::pipe(pfd) != 0)
        return -1;
    pid_t pid = ::fork();
    if (pid == 0) {
        ::close(pfd[0]);
        ::dup2(pfd[1], 1);
        int dn = ::open("/dev/null", O_RDWR);
        if (dn >= 0) {
            ::dup2(dn, 0);
            ::dup2(dn, 2);
            ::close(dn);
        }
        ::close(pfd[1]);
        std::vector<char *> cargv;
        for (const auto &a : argv)
            cargv.push_back(const_cast<char *>(a.c_str()));
        cargv.push_back(nullptr);
        ::execvp(cargv[0], cargv.data());
        ::_exit(127);
    }
    ::close(pfd[1]);
    if (pid < 0) {
        ::close(pfd[0]);
        return -1;
    }
    ::fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    int waited = 0;
    char buf[4096];
    while (waited < timeout_ms) {
        ssize_t n = ::read(pfd[0], buf, sizeof buf);
        if (n > 0) {
            out.append(buf, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0)
            break;
        int st = 0;
        if (::waitpid(pid, &st, WNOHANG) == pid) {
            while ((n = ::read(pfd[0], buf, sizeof buf)) > 0)
                out.append(buf, static_cast<std::size_t>(n));
            ::close(pfd[0]);
            return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        }
        ::usleep(20000);
        waited += 20;
    }
    ::kill(pid, SIGKILL);
    int st = 0;
    ::waitpid(pid, &st, 0);
    ::close(pfd[0]);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

struct DiscoveredCapsule {
    std::string name;
    std::string host;
    std::string share;
};

// Parses `avahi-browse -rtp _adisk._tcp` to discover Apple Time Capsules and
// their advertised volume name (`adVN=<share>`).
std::vector<DiscoveredCapsule> discover_capsules() {
    std::vector<DiscoveredCapsule> found;
    std::string out;
    run_cmd_capture({"avahi-browse", "-rtp", "_adisk._tcp"}, out, 1800);
    std::istringstream ss(out);
    std::string line;
    while (std::getline(ss, line)) {
        if (line.empty() || line[0] != '=')
            continue;
        std::vector<std::string> cols;
        std::size_t start = 0;
        while (start <= line.size()) {
            std::size_t sc = line.find(';', start);
            if (sc == std::string::npos) {
                cols.push_back(line.substr(start));
                break;
            }
            cols.push_back(line.substr(start, sc - start));
            start = sc + 1;
        }
        if (cols.size() < 10)
            continue;
        const std::string &host = cols[6];
        const std::string &txt = cols[9];
        if (host.empty())
            continue;
        std::string share;
        std::size_t pos = txt.find("adVN=");
        if (pos != std::string::npos) {
            pos += 5;
            // "Time Capsule" has a space, plain or as avahi's \032.
            std::size_t end = txt.find_first_of(",\"", pos);
            share = txt.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            for (std::size_t p = 0; (p = share.find("\\032", p)) != std::string::npos; ++p)
                share.replace(p, 4, " ");
        }
        if (share.empty())
            share = "Data";
        bool dup = false;
        for (const auto &f : found)
            if (f.host == host && f.share == share)
                dup = true;
        if (!dup) {
            std::string display = cols[3];
            // Unescape avahi \032 spaces
            std::size_t p = 0;
            while ((p = display.find("\\032", p)) != std::string::npos)
                display.replace(p, 4, " ");
            found.push_back({display, host, share});
        }
    }
    return found;
}

// --- SMB1 / FUSE3 bridge ----------------------------------------------------

struct SmbBridge {
    std::string base_url; // smb://<host>/<share>
    std::string user;
    std::string password;
    SMBCCTX *ctx = nullptr;
};

SmbBridge g_smb;

void smb_auth_cb(SMBCCTX *, const char *, const char *, char *wg, int wglen,
                 char *un, int unlen, char *pw, int pwlen) {
    std::snprintf(wg, static_cast<std::size_t>(wglen), "%s", "WORKGROUP");
    const char *eff_user = !g_smb.user.empty() ? g_smb.user.c_str()
                                               : (g_smb.password.empty() ? "guest" : "user");
    std::snprintf(un, static_cast<std::size_t>(unlen), "%s", eff_user);
    std::snprintf(pw, static_cast<std::size_t>(pwlen), "%s", g_smb.password.c_str());
}

// Percent-encodes path segments for libsmbclient URLs (keeps '/').
std::string smb_url_for(const char *fuse_path) {
    std::string out = g_smb.base_url;
    if (!fuse_path || fuse_path[0] == '\0' || std::strcmp(fuse_path, "/") == 0)
        return out;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(fuse_path); *p; ++p) {
        const unsigned char c = *p;
        if (c == '/' || std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char hex[4];
            std::snprintf(hex, sizeof hex, "%%%02X", c);
            out += hex;
        }
    }
    return out;
}

bool setup_isolated_smb_conf(const std::string &state_dir, std::string &err) {
    const std::string smb_dir = state_dir + "/.smb";
    if (!mkdirs(state_dir, 0700) || !mkdirs(smb_dir, 0700)) {
        err = "Could not create private SMB state directory";
        return false;
    }
    const std::string conf =
        "[global]\n"
        "client min protocol = NT1\n"
        "client max protocol = NT1\n"
        "client use spnego = no\n"
        "client ntlmv2 auth = no\n"
        "client lanman auth = yes\n"
        "name resolve order = host bcast\n";
    if (!write_file_mode(smb_dir + "/smb.conf", conf, 0600)) {
        err = "Could not write private smb.conf";
        return false;
    }
    ::setenv("HOME", state_dir.c_str(), 1);
    return true;
}

bool init_smb_context(std::string &err) {
    g_smb.ctx = smbc_new_context();
    if (!g_smb.ctx) {
        err = "smbc_new_context failed";
        return false;
    }
    smbc_setDebug(g_smb.ctx, 0);
    smbc_setFunctionAuthDataWithContext(g_smb.ctx, smb_auth_cb);
    smbc_setOptionUseKerberos(g_smb.ctx, 0);
    smbc_setOptionFallbackAfterKerberos(g_smb.ctx, 1);
    smbc_setOptionOneSharePerServer(g_smb.ctx, 1);
    if (!smbc_init_context(g_smb.ctx)) {
        err = std::string("smbc_init_context failed: ") + std::strerror(errno);
        smbc_free_context(g_smb.ctx, 1);
        g_smb.ctx = nullptr;
        return false;
    }
    smbc_set_context(g_smb.ctx);
    return true;
}

int tc_getattr(const char *path, struct stat *st, struct fuse_file_info *) {
    std::memset(st, 0, sizeof(*st));
    const bool is_root = !path || path[0] == '\0' || std::strcmp(path, "/") == 0;
    const std::string url = smb_url_for(path);
    if (smbc_stat(url.c_str(), st) != 0) {
        if (is_root) {
            st->st_mode = S_IFDIR | 0755;
            st->st_nlink = 2;
            st->st_uid = ::getuid();
            st->st_gid = ::getgid();
            return 0;
        }
        return -errno;
    }
    if (is_root || S_ISDIR(st->st_mode)) {
        const mode_t perms = (st->st_mode & 0777) ? ((st->st_mode & 0777) | 0500) : 0755;
        st->st_mode = S_IFDIR | perms;
        if (st->st_nlink < 2)
            st->st_nlink = 2;
    } else {
        const mode_t perms = (st->st_mode & 0777) ? (st->st_mode & 0777) : 0644;
        st->st_mode = (S_ISLNK(st->st_mode) ? S_IFLNK : S_IFREG) | perms;
        if (st->st_nlink < 1)
            st->st_nlink = 1;
    }
    st->st_uid = ::getuid();
    st->st_gid = ::getgid();
    return 0;
}

void normalize_smb_stat(struct stat *st, bool is_root) {
    if (is_root || S_ISDIR(st->st_mode)) {
        const mode_t perms = (st->st_mode & 0777) ? ((st->st_mode & 0777) | 0500) : 0755;
        st->st_mode = S_IFDIR | perms;
        if (st->st_nlink < 2)
            st->st_nlink = 2;
    } else {
        const mode_t perms = (st->st_mode & 0777) ? (st->st_mode & 0777) : 0644;
        st->st_mode = (S_ISLNK(st->st_mode) ? S_IFLNK : S_IFREG) | perms;
        if (st->st_nlink < 1)
            st->st_nlink = 1;
    }
    st->st_uid = ::getuid();
    st->st_gid = ::getgid();
}

int tc_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t,
               struct fuse_file_info *, enum fuse_readdir_flags flags) {
    const std::string url = smb_url_for(path);
    int dh = smbc_opendir(url.c_str());
    if (dh < 0)
        return -errno;
    const bool plus = (flags & FUSE_READDIR_PLUS) != 0;
    const enum fuse_fill_dir_flags fill_flag = plus ? FUSE_FILL_DIR_PLUS : static_cast<fuse_fill_dir_flags>(0);
    filler(buf, ".", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
    filler(buf, "..", nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
    while (true) {
        struct stat st{};
        const struct libsmb_file_info *fi = smbc_readdirplus2(static_cast<unsigned int>(dh), &st);
        if (!fi)
            break;
        if (!fi->name || fi->name[0] == '\0' || std::strcmp(fi->name, ".") == 0 || std::strcmp(fi->name, "..") == 0)
            continue;
        if (plus) {
            normalize_smb_stat(&st, false);
            if (filler(buf, fi->name, &st, 0, fill_flag) != 0)
                break;
        } else {
            if (filler(buf, fi->name, nullptr, 0, static_cast<fuse_fill_dir_flags>(0)) != 0)
                break;
        }
    }
    smbc_closedir(dh);
    return 0;
}

int tc_open(const char *path, struct fuse_file_info *fi) {
    const std::string url = smb_url_for(path);
    int fd = smbc_open(url.c_str(), fi->flags & (O_ACCMODE | O_TRUNC | O_APPEND), 0644);
    if (fd < 0)
        return -errno;
    fi->fh = static_cast<uint64_t>(fd);
    return 0;
}

int tc_create(const char *path, mode_t mode, struct fuse_file_info *fi) {
    const std::string url = smb_url_for(path);
    int fd = smbc_open(url.c_str(), O_RDWR | O_CREAT | O_TRUNC, mode);
    if (fd < 0)
        return -errno;
    fi->fh = static_cast<uint64_t>(fd);
    return 0;
}

int tc_read(const char *, char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    int fd = static_cast<int>(fi->fh);
    if (smbc_lseek(fd, offset, SEEK_SET) < 0)
        return -errno;
    ssize_t n = smbc_read(fd, buf, size);
    return n < 0 ? -errno : static_cast<int>(n);
}

int tc_write(const char *, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi) {
    int fd = static_cast<int>(fi->fh);
    if (smbc_lseek(fd, offset, SEEK_SET) < 0)
        return -errno;
    ssize_t n = smbc_write(fd, buf, size);
    return n < 0 ? -errno : static_cast<int>(n);
}

int tc_release(const char *, struct fuse_file_info *fi) {
    smbc_close(static_cast<int>(fi->fh));
    return 0;
}

int tc_truncate(const char *path, off_t size, struct fuse_file_info *fi) {
    if (fi) {
        if (smbc_ftruncate(static_cast<int>(fi->fh), size) != 0)
            return -errno;
        return 0;
    }
    const std::string url = smb_url_for(path);
    int fd = smbc_open(url.c_str(), O_RDWR, 0644);
    if (fd < 0)
        return -errno;
    int r = smbc_ftruncate(fd, size);
    int e = errno;
    smbc_close(fd);
    return r == 0 ? 0 : -e;
}

int tc_unlink(const char *path) {
    return smbc_unlink(smb_url_for(path).c_str()) == 0 ? 0 : -errno;
}

int tc_mkdir(const char *path, mode_t mode) {
    return smbc_mkdir(smb_url_for(path).c_str(), mode) == 0 ? 0 : -errno;
}

int tc_rmdir(const char *path) {
    return smbc_rmdir(smb_url_for(path).c_str()) == 0 ? 0 : -errno;
}

int tc_rename(const char *from, const char *to, unsigned int flags) {
    if (flags != 0)
        return -EINVAL;
    return smbc_rename(smb_url_for(from).c_str(), smb_url_for(to).c_str()) == 0 ? 0 : -errno;
}

int tc_utimens(const char *path, const struct timespec tv[2], struct fuse_file_info *) {
    struct timeval tbuf[2];
    for (int i = 0; i < 2; ++i) {
        tbuf[i].tv_sec = tv[i].tv_sec;
        tbuf[i].tv_usec = tv[i].tv_nsec / 1000;
    }
    return smbc_utimes(smb_url_for(path).c_str(), tbuf) == 0 ? 0 : -errno;
}

int tc_statfs(const char *path, struct statvfs *st) {
    std::memset(st, 0, sizeof(*st));
    return smbc_statvfs(const_cast<char *>(smb_url_for(path).c_str()), st) == 0 ? 0 : -errno;
}

// --- Active mount bookkeeping -----------------------------------------------

struct MountRecord {
    std::string id;
    std::string host;
    std::string share;
    std::string label;
    std::string path;
    std::string state_dir;
};

std::vector<MountRecord> list_active_mounts() {
    std::vector<MountRecord> out;
    const std::string states = cache_root() + "/.state";
    DIR *d = ::opendir(states.c_str());
    if (!d)
        return out;
    while (dirent *de = ::readdir(d)) {
        if (de->d_name[0] == '.')
            continue;
        const std::string sdir = states + "/" + de->d_name;
        const std::string meta = read_file_all(sdir + "/meta.json");
        if (meta.empty())
            continue;
        MountRecord r;
        r.id = json_get_string(meta, "id");
        r.host = json_get_string(meta, "host");
        r.share = json_get_string(meta, "share");
        r.label = json_get_string(meta, "label");
        r.path = json_get_string(meta, "path");
        r.state_dir = sdir;
        if (!r.path.empty() && is_mounted(r.path))
            out.push_back(std::move(r));
    }
    ::closedir(d);
    return out;
}

bool unmount_record(const MountRecord &r, std::string &err) {
    std::string out;
    int rc = run_cmd_capture({"fusermount3", "-u", r.path}, out, 8000);
    if (rc != 0)
        rc = run_cmd_capture({"fusermount", "-u", r.path}, out, 8000);
    if (rc != 0 && is_mounted(r.path)) {
        err = "Could not unmount " + r.path + " (close open files first)";
        return false;
    }
    ::rmdir(r.path.c_str());
    remove_tree(r.state_dir);
    return true;
}

// --- Plugin commands --------------------------------------------------------

int cmd_status(bool mounts_only) {
    const auto mounts = list_active_mounts();
    const std::vector<DiscoveredCapsule> found = mounts_only ? std::vector<DiscoveredCapsule>{} : discover_capsules();

    std::string summary;
    if (!mounts.empty()) {
        summary = "Connected: " + mounts[0].label;
        if (mounts.size() > 1)
            summary += " (+" + std::to_string(mounts.size() - 1) + ")";
    } else if (!found.empty()) {
        summary = "Found " + found[0].host + " (" + found[0].share + ")";
    } else {
        summary = "Ready to connect to Apple Time Capsule (SMB1/NT1)";
    }

    const std::string def_host = !found.empty() ? found[0].host : "";
    const std::string def_share = !found.empty() ? found[0].share : "Data";
    const std::string msg = !found.empty()
                                ? ("Detected " + found[0].name + " (" + found[0].host + " / " + found[0].share + ")")
                                : "Enter your Time Capsule hostname or IP and share name. Leave user blank for disk password or guest access.";

    std::string json = "{\"summary\":" + json_quote(summary) + ",\"mounts\":[";
    for (std::size_t i = 0; i < mounts.size(); ++i) {
        if (i)
            json += ',';
        json += "{\"id\":" + json_quote(mounts[i].id) +
                ",\"label\":" + json_quote(mounts[i].label) +
                ",\"path\":" + json_quote(mounts[i].path) +
                ",\"icon\":\"server\",\"disconnect_action\":\"disconnect\"" +
                ",\"disconnect_payload\":{\"mount_id\":" + json_quote(mounts[i].id) + "}}";
    }
    json += "],\"actions\":[{\"id\":\"connect\",\"label\":\"Connect\xE2\x80\xA6\",\"primary\":true"
            ",\"title\":\"Connect to Apple Time Capsule\""
            ",\"message\":" + json_quote(msg) +
            ",\"submit\":\"Connect\",\"timeout_ms\":30000,\"fields\":["
            "{\"name\":\"host\",\"label\":\"Server (e.g. VQ-TimeCapsule.local)\",\"initial\":" + json_quote(def_host) + "},"
            "{\"name\":\"share\",\"label\":\"Share name\",\"initial\":" + json_quote(def_share) + "},"
            "{\"name\":\"user\",\"label\":\"User (optional)\",\"initial\":\"\"},"
            "{\"name\":\"password\",\"label\":\"Password (optional for guest)\",\"secret\":true}"
            "]}]}\n";
    std::fwrite(json.data(), 1, json.size(), stdout);
    return 0;
}

int cmd_connect(const std::string &payload) {
    const std::string host = json_get_string(payload, "host");
    std::string share = json_get_string(payload, "share");
    const std::string user = json_get_string(payload, "user");
    const std::string password = json_get_string(payload, "password");

    if (!valid_field(host)) {
        std::printf("{\"ok\":false,\"error\":\"Enter a valid Time Capsule hostname or IP.\"}\n");
        return 1;
    }
    if (!share.empty() && !valid_field(share)) {
        std::printf("{\"ok\":false,\"error\":\"Enter a valid share name.\"}\n");
        return 1;
    }

    const std::string root = cache_root();
    const std::string probe_state = root + "/.state/.probe-" + std::to_string(::getpid());
    std::string err;
    if (!setup_isolated_smb_conf(probe_state, err)) {
        std::printf("{\"ok\":false,\"error\":%s}\n", json_quote(err).c_str());
        return 1;
    }

    g_smb.user = user;
    g_smb.password = password;
    if (!init_smb_context(err)) {
        remove_tree(probe_state);
        std::printf("{\"ok\":false,\"error\":%s}\n", json_quote(err).c_str());
        return 1;
    }

    auto list_file_shares = [&]() -> std::vector<std::string> {
        std::vector<std::string> shares;
        int sh = smbc_opendir(("smb://" + host + "/").c_str());
        if (sh < 0)
            return shares;
        while (struct smbc_dirent *de = smbc_readdir(sh)) {
            if (de->smbc_type == SMBC_FILE_SHARE && de->name[0] != '\0') {
                std::string n = de->name;
                if (n.back() != '$')
                    shares.push_back(std::move(n));
            }
        }
        smbc_closedir(sh);
        return shares;
    };

    if (share.empty()) {
        const auto shares = list_file_shares();
        if (!shares.empty())
            share = shares[0];
        else
            share = "Data";
    }

    g_smb.base_url = "smb://" + host + "/" + share;
    // Verify connectivity and credentials synchronously before spawning FUSE.
    int dh = smbc_opendir(g_smb.base_url.c_str());
    if (dh < 0) {
        const int e = errno;
        std::vector<std::string> avail;
        if (e == ENOENT)
            avail = list_file_shares();
        smbc_free_context(g_smb.ctx, 1);
        g_smb.ctx = nullptr;
        remove_tree(probe_state);
        std::string msg;
        if (e == EACCES || e == EPERM)
            msg = "Authentication failed: check the Time Capsule user or password.";
        else if (e == ENOENT) {
            if (!avail.empty()) {
                msg = "Share '" + share + "' not found. Available shares: ";
                for (std::size_t i = 0; i < avail.size(); ++i)
                    msg += (i ? ", " : "") + avail[i];
            } else if (password.empty()) {
                msg = "Share '" + share + "' not found or requires a password (Time Capsule hides disks from guest sessions).";
            } else {
                msg = "Share '" + share + "' not found on " + host + ".";
            }
        } else {
            msg = "Could not connect to " + host + ": " + std::strerror(e);
        }
        std::printf("{\"ok\":false,\"error\":%s}\n", json_quote(msg).c_str());
        return 1;
    }
    smbc_closedir(dh);
    smbc_free_context(g_smb.ctx, 1);
    g_smb.ctx = nullptr;
    remove_tree(probe_state);

    const std::string slug = sanitize_slug(host) + "-" + sanitize_slug(share);
    const std::string mountpoint = root + "/" + slug;
    const std::string state_dir = root + "/.state/" + slug;

    if (is_mounted(mountpoint)) {
        std::printf("{\"ok\":true,\"message\":%s,\"open_path\":%s}\n",
                    json_quote("Already connected to " + share).c_str(), json_quote(mountpoint).c_str());
        return 0;
    }

    if (!mkdirs(mountpoint, 0755)) {
        std::printf("{\"ok\":false,\"error\":\"Could not create mount directory\"}\n");
        return 1;
    }
    if (!setup_isolated_smb_conf(state_dir, err)) {
        std::printf("{\"ok\":false,\"error\":%s}\n", json_quote(err).c_str());
        return 1;
    }

    std::string short_host = host;
    if (short_host.size() > 6 && short_host.compare(short_host.size() - 6, 6, ".local") == 0)
        short_host.resize(short_host.size() - 6);
    const std::string label = share + " on " + short_host;

    int ready_pipe[2];
    if (::pipe(ready_pipe) != 0) {
        std::printf("{\"ok\":false,\"error\":\"pipe failed\"}\n");
        return 1;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(ready_pipe[0]);
        ::close(ready_pipe[1]);
        std::printf("{\"ok\":false,\"error\":\"fork failed\"}\n");
        return 1;
    }

    if (pid == 0) {
        ::close(ready_pipe[0]);
        ::setsid();
        int dn = ::open("/dev/null", O_RDWR);
        if (dn >= 0) {
            ::dup2(dn, 0);
            ::dup2(dn, 1);
            ::close(dn);
        }
        const std::string fuse_log = state_dir + "/fuse.err";
        int errfd = ::open(fuse_log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (errfd >= 0) {
            ::dup2(errfd, 2);
            if (errfd > 2)
                ::close(errfd);
        }

        std::string cerr;
        if (!init_smb_context(cerr)) {
            std::string m = "ERR:" + cerr;
            ssize_t ignored = ::write(ready_pipe[1], m.data(), m.size());
            (void)ignored;
            ::close(ready_pipe[1]);
            ::_exit(1);
        }

        static struct fuse_operations ops{};
        ops.getattr = tc_getattr;
        ops.readdir = tc_readdir;
        ops.open = tc_open;
        ops.create = tc_create;
        ops.read = tc_read;
        ops.write = tc_write;
        ops.release = tc_release;
        ops.truncate = tc_truncate;
        ops.unlink = tc_unlink;
        ops.mkdir = tc_mkdir;
        ops.rmdir = tc_rmdir;
        ops.rename = tc_rename;
        ops.utimens = tc_utimens;
        ops.statfs = tc_statfs;

        // fuse_new() only accepts FUSE/mount options (not -f/-s from fuse_main).
        // Single-threaded foreground loop is driven directly by fuse_loop().
        char arg0[] = "flo-plugin-timecapsule";
        char arg1[] = "-o";
        char arg2[] = "subtype=timecapsule,attr_timeout=30,entry_timeout=30,negative_timeout=15";
        char *fargv[] = {arg0, arg1, arg2, nullptr};
        struct fuse_args args = FUSE_ARGS_INIT(3, fargv);
        struct fuse *fuse = fuse_new(&args, &ops, sizeof(ops), nullptr);
        fuse_opt_free_args(&args);
        if (!fuse || fuse_mount(fuse, mountpoint.c_str()) != 0) {
            const int saved = errno;
            if (fuse)
                fuse_destroy(fuse);
            std::string detail = read_file_all(fuse_log);
            while (!detail.empty() && (detail.back() == '\n' || detail.back() == '\r'))
                detail.pop_back();
            std::string m = "ERR:FUSE mount failed at " + mountpoint;
            if (!detail.empty())
                m += " (" + detail + ")";
            else if (saved != 0)
                m += std::string(" (") + std::strerror(saved) + ")";
            ssize_t ignored = ::write(ready_pipe[1], m.data(), m.size());
            (void)ignored;
            ::close(ready_pipe[1]);
            ::_exit(1);
        }
        int dn2 = ::open("/dev/null", O_RDWR);
        if (dn2 >= 0) {
            ::dup2(dn2, 2);
            if (dn2 > 2)
                ::close(dn2);
        }
        ::unlink(fuse_log.c_str());

        const std::string meta = "{\"id\":" + json_quote(slug) + ",\"host\":" + json_quote(host) +
                                 ",\"share\":" + json_quote(share) + ",\"label\":" + json_quote(label) +
                                 ",\"path\":" + json_quote(mountpoint) + "}\n";
        write_file_mode(state_dir + "/meta.json", meta, 0600);

        const char ok[] = "OK";
        ssize_t ignored = ::write(ready_pipe[1], ok, 2);
        (void)ignored;
        ::close(ready_pipe[1]);

        fuse_loop(fuse);
        fuse_unmount(fuse);
        fuse_destroy(fuse);
        if (g_smb.ctx)
            smbc_free_context(g_smb.ctx, 1);
        ::rmdir(mountpoint.c_str());
        remove_tree(state_dir);
        ::_exit(0);
    }

    ::close(ready_pipe[1]);
    char rbuf[512] = {};
    ssize_t n = ::read(ready_pipe[0], rbuf, sizeof(rbuf) - 1);
    ::close(ready_pipe[0]);
    const std::string reply(rbuf, n > 0 ? static_cast<std::size_t>(n) : 0);
    if (reply != "OK") {
        std::string msg = reply.compare(0, 4, "ERR:") == 0 ? reply.substr(4) : "Mount daemon exited unexpectedly";
        std::printf("{\"ok\":false,\"error\":%s}\n", json_quote(msg).c_str());
        return 1;
    }

    std::printf("{\"ok\":true,\"message\":%s,\"open_path\":%s}\n",
                json_quote("Connected to " + label).c_str(), json_quote(mountpoint).c_str());
    return 0;
}

int cmd_disconnect(const std::string &payload) {
    const std::string id = json_get_string(payload, "mount_id");
    for (const auto &m : list_active_mounts()) {
        if (id.empty() || m.id == id) {
            std::string err;
            if (!unmount_record(m, err)) {
                std::printf("{\"ok\":false,\"error\":%s}\n", json_quote(err).c_str());
                return 1;
            }
            std::printf("{\"ok\":true,\"message\":%s}\n", json_quote("Disconnected " + m.label).c_str());
            return 0;
        }
    }
    std::printf("{\"ok\":true,\"message\":\"Already disconnected\"}\n");
    return 0;
}

// Switched off in Flo: disconnects everything, or says what is in use.
int cmd_disable() {
    for (const auto &m : list_active_mounts()) {
        std::string err;
        if (!unmount_record(m, err)) {
            std::printf("{\"ok\":false,\"error\":%s}\n", json_quote(err.empty() ? "Could not disconnect" : err).c_str());
            return 1;
        }
    }
    std::printf("{\"ok\":true}\n");
    return 0;
}

int cmd_cleanup() {
    for (const auto &m : list_active_mounts()) {
        std::string err;
        unmount_record(m, err);
    }
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: flo-plugin-timecapsule status|action <id>|enable|disable|cleanup\n");
        return 2;
    }
    const std::string cmd = argv[1];
    if (cmd == "status") {
        bool mounts_only = (argc >= 3 && std::strcmp(argv[2], "--mounts-only") == 0);
        return cmd_status(mounts_only);
    }
    if (cmd == "cleanup")
        return cmd_cleanup();
    if (cmd == "disable")
        return cmd_disable();
    if (cmd == "enable")
        return 0; // nothing connects on its own
    if (cmd == "action" && argc >= 3) {
        const std::string act = argv[2];
        const std::string payload = read_stdin_all();
        if (act == "connect")
            return cmd_connect(payload);
        if (act == "disconnect")
            return cmd_disconnect(payload);
        std::printf("{\"ok\":false,\"error\":%s}\n", json_quote("Unknown action: " + act).c_str());
        return 1;
    }
    std::fprintf(stderr, "flo-plugin-timecapsule: unknown command\n");
    return 2;
}
