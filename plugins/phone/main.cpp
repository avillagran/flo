// flo-plugin-phone: standalone C++17 2-way LAN phone transfer plugin for Flo.
//
// Zero runtime dependencies beyond libc/libstdc++ and POSIX sockets.
// Shared port: TCP 8420 (override via FLO_PHONE_PORT or OMARCHY_LINK_PORT;
// tests may pass "port": 0 in init JSON). While Omarchy Link runs it owns the
// port and hands us each plain HTTP connection, unread, over its local socket.
//
// Security highlights:
// - 128-bit CSPRNG URL token + single-claim HttpOnly SameSite=Strict cookie + IP pin
// - Exact Host and Origin validation, OPTIONS -> 405, strict CSP & headers
// - Pre-opened regular-file FDs (O_NOFOLLOW) and destination dirfd before Landlock
// - Raw PUT streaming upload with fstatvfs guard, basename sanitization,
//   O_CREAT|O_EXCL temp file, atomic no-overwrite rename, unlink on abort
// - Primary shutdown on stdin EOF (POLLHUP) + graceful {"cmd":"stop"} + idle timeout

#include "page.h"
#include "qrcodegen.h"
#include "zip_stream.h"

#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <map>
#include <memory>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#ifdef __linux__
#include <linux/landlock.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/sendfile.h>
#include <sys/syscall.h>
#endif

#ifdef __APPLE__
#include <sys/stdio.h>
#endif

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kDefaultPort = 8420;
constexpr size_t kMaxHeaderBytes = 16 * 1024;
constexpr uint64_t kMaxUploadBytes = 64ULL * 1024 * 1024 * 1024; // 64 GiB
constexpr size_t kMaxTextBytes = 256 * 1024;                     // 256 KiB
constexpr size_t kMaxClients = 16;
constexpr int kMaxSharedFiles = 1024;
constexpr int kIdleTimeoutSec = 600;
constexpr int kMaxLifetimeSec = 3600;

// ===========================================================================
// Minimal exception-free JSON value + parser + writer
// ===========================================================================
struct JVal {
    enum class Type { Null, Bool, Int, Str, Arr, Obj };
    Type type = Type::Null;
    bool b = false;
    int64_t i = 0;
    std::string s;
    std::vector<JVal> arr;
    std::map<std::string, JVal> obj;

    const JVal *get(const std::string &k) const {
        if (type != Type::Obj)
            return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
    std::string str(const std::string &k, const std::string &def = {}) const {
        const JVal *v = get(k);
        return (v && v->type == Type::Str) ? v->s : def;
    }
    bool boolean(const std::string &k, bool def = false) const {
        const JVal *v = get(k);
        return (v && v->type == Type::Bool) ? v->b : def;
    }
    int64_t integer(const std::string &k, int64_t def = 0) const {
        const JVal *v = get(k);
        return (v && v->type == Type::Int) ? v->i : def;
    }
};

class JParser {
public:
    explicit JParser(const std::string &in) : s_(in) {}
    bool parse(JVal &out) {
        skip();
        if (!parse_val(out, 0))
            return false;
        skip();
        return p_ == s_.size();
    }

private:
    void skip() {
        while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\t' || s_[p_] == '\r' || s_[p_] == '\n'))
            ++p_;
    }
    bool parse_val(JVal &out, int depth) {
        if (depth > 16 || p_ >= s_.size())
            return false;
        skip();
        if (p_ >= s_.size())
            return false;
        char c = s_[p_];
        if (c == '"') {
            out.type = JVal::Type::Str;
            return parse_str(out.s);
        }
        if (c == '{')
            return parse_obj(out, depth + 1);
        if (c == '[')
            return parse_arr(out, depth + 1);
        if (s_.compare(p_, 4, "true") == 0) {
            p_ += 4;
            out.type = JVal::Type::Bool;
            out.b = true;
            return true;
        }
        if (s_.compare(p_, 5, "false") == 0) {
            p_ += 5;
            out.type = JVal::Type::Bool;
            out.b = false;
            return true;
        }
        if (s_.compare(p_, 4, "null") == 0) {
            p_ += 4;
            out.type = JVal::Type::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            size_t start = p_;
            if (s_[p_] == '-')
                ++p_;
            while (p_ < s_.size() && s_[p_] >= '0' && s_[p_] <= '9')
                ++p_;
            if (p_ < s_.size() && (s_[p_] == '.' || s_[p_] == 'e' || s_[p_] == 'E')) {
                while (p_ < s_.size() &&
                       (std::isdigit(static_cast<unsigned char>(s_[p_])) || s_[p_] == '.' || s_[p_] == 'e' ||
                        s_[p_] == 'E' || s_[p_] == '+' || s_[p_] == '-'))
                    ++p_;
            }
            out.type = JVal::Type::Int;
            out.i = std::strtoll(s_.substr(start, p_ - start).c_str(), nullptr, 10);
            return true;
        }
        return false;
    }
    bool parse_str(std::string &out) {
        if (p_ >= s_.size() || s_[p_] != '"')
            return false;
        ++p_;
        out.clear();
        while (p_ < s_.size()) {
            char c = s_[p_++];
            if (c == '"')
                return true;
            if (c == '\\') {
                if (p_ >= s_.size())
                    return false;
                char e = s_[p_++];
                switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    if (p_ + 4 > s_.size())
                        return false;
                    unsigned cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        char h = s_[p_++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9')
                            cp |= unsigned(h - '0');
                        else if (h >= 'a' && h <= 'f')
                            cp |= unsigned(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F')
                            cp |= unsigned(h - 'A' + 10);
                        else
                            return false;
                    }
                    if (cp < 0x80) {
                        out.push_back(char(cp));
                    } else if (cp < 0x800) {
                        out.push_back(char(0xC0 | (cp >> 6)));
                        out.push_back(char(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back(char(0xE0 | (cp >> 12)));
                        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(char(0x80 | (cp & 0x3F)));
                    }
                    break;
                }
                default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }
    bool parse_arr(JVal &out, int depth) {
        ++p_;
        out.type = JVal::Type::Arr;
        skip();
        if (p_ < s_.size() && s_[p_] == ']') {
            ++p_;
            return true;
        }
        while (p_ < s_.size()) {
            JVal item;
            if (!parse_val(item, depth))
                return false;
            out.arr.push_back(std::move(item));
            skip();
            if (p_ < s_.size() && s_[p_] == ',') {
                ++p_;
                continue;
            }
            if (p_ < s_.size() && s_[p_] == ']') {
                ++p_;
                return true;
            }
            return false;
        }
        return false;
    }
    bool parse_obj(JVal &out, int depth) {
        ++p_;
        out.type = JVal::Type::Obj;
        skip();
        if (p_ < s_.size() && s_[p_] == '}') {
            ++p_;
            return true;
        }
        while (p_ < s_.size()) {
            skip();
            std::string key;
            if (!parse_str(key))
                return false;
            skip();
            if (p_ >= s_.size() || s_[p_] != ':')
                return false;
            ++p_;
            JVal val;
            if (!parse_val(val, depth))
                return false;
            out.obj[std::move(key)] = std::move(val);
            skip();
            if (p_ < s_.size() && s_[p_] == ',') {
                ++p_;
                continue;
            }
            if (p_ < s_.size() && s_[p_] == '}') {
                ++p_;
                return true;
            }
            return false;
        }
        return false;
    }

    const std::string &s_;
    size_t p_ = 0;
};

std::string json_quote(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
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
                out.push_back(char(c));
            }
        }
    }
    out.push_back('"');
    return out;
}

void emit_line(const std::string &json_line) {
    std::string line = json_line + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t n = ::write(STDOUT_FILENO, line.data() + off, line.size() - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        off += size_t(n);
    }
}

// `command`: what the user can run in a terminal to solve it. Flo shows it
// with a copy button and never runs it.
void emit_notice(const std::string &level, const std::string &text, const std::string &command = {}) {
    std::string j = "{\"event\":\"notice\",\"level\":" + json_quote(level) + ",\"text\":" + json_quote(text);
    if (!command.empty())
        j += ",\"command\":" + json_quote(command);
    emit_line(j + "}");
}

void emit_progress(const std::string &id, const std::string &name, const std::string &dir, uint64_t bytes,
                   uint64_t total, bool done, const std::string &error = {}) {
    std::string j = "{\"event\":\"progress\",\"id\":" + json_quote(id) + ",\"name\":" + json_quote(name) +
                    ",\"direction\":" + json_quote(dir) + ",\"bytes\":" + std::to_string(bytes) +
                    ",\"total\":" + std::to_string(total) + ",\"done\":" + (done ? "true" : "false");
    if (!error.empty())
        j += ",\"error\":" + json_quote(error);
    j += "}";
    emit_line(j);
}

void emit_closed(const std::string &reason) {
    emit_line("{\"event\":\"closed\",\"reason\":" + json_quote(reason) + "}");
}

// ===========================================================================
// Crypto / token / encoding helpers
// ===========================================================================
bool fill_random(uint8_t *buf, size_t len) {
#ifdef __APPLE__
    arc4random_buf(buf, len);
    return true;
#elif defined(__linux__)
    size_t got = 0;
    while (got < len) {
        ssize_t n = ::getrandom(buf + got, len - got, 0);
        if (n > 0) {
            got += size_t(n);
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        break;
    }
    if (got == len)
        return true;
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    while (got < len) {
        ssize_t n = ::read(fd, buf + got, len - got);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            ::close(fd);
            return false;
        }
        got += size_t(n);
    }
    ::close(fd);
    return true;
#else
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    size_t got = 0;
    while (got < len) {
        ssize_t n = ::read(fd, buf + got, len - got);
        if (n <= 0) {
            ::close(fd);
            return false;
        }
        got += size_t(n);
    }
    ::close(fd);
    return true;
#endif
}

std::string random_token_b64url() {
    static const char kTab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    uint8_t raw[16] = {};
    if (!fill_random(raw, sizeof raw))
        return {};
    std::string out;
    out.reserve(22);
    for (size_t i = 0; i < sizeof raw; i += 3) {
        uint32_t v = uint32_t(raw[i]) << 16;
        if (i + 1 < sizeof raw)
            v |= uint32_t(raw[i + 1]) << 8;
        if (i + 2 < sizeof raw)
            v |= uint32_t(raw[i + 2]);
        out.push_back(kTab[(v >> 18) & 63]);
        out.push_back(kTab[(v >> 12) & 63]);
        if (i + 1 < sizeof raw)
            out.push_back(kTab[(v >> 6) & 63]);
        if (i + 2 < sizeof raw)
            out.push_back(kTab[v & 63]);
    }
    return out;
}

bool ct_eq(const std::string &a, const std::string &b) {
    if (a.size() != b.size())
        return false;
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < a.size(); ++i)
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

std::string to_lower_ascii(std::string s) {
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    }
    return s;
}

std::string trim_ws(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
        ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
        --b;
    return s.substr(a, b - a);
}

std::string pct_decode(const std::string &in) {
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex(in[i + 1]);
            int lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(char((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string pct_encode_rfc5987(const std::string &in) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() * 2);
    for (unsigned char c : in) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            out.push_back(char(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 15]);
        }
    }
    return out;
}

std::string ascii_fallback_filename(const std::string &name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        if (c >= 0x20 && c < 0x7F && c != '"' && c != '\\' && c != '/' && c != ';')
            out.push_back(char(c));
        else
            out.push_back('_');
    }
    return out.empty() ? "download.bin" : out;
}

std::string sanitize_upload_filename(const std::string &raw) {
    std::string decoded = pct_decode(raw);
    // Keep only last segment after '/' or '\'.
    size_t slash = decoded.find_last_of("/\\");
    if (slash != std::string::npos)
        decoded = decoded.substr(slash + 1);

    // Strip NUL and control characters, validate UTF-8 bytes minimally.
    std::string clean;
    clean.reserve(decoded.size());
    for (size_t i = 0; i < decoded.size();) {
        unsigned char c = static_cast<unsigned char>(decoded[i]);
        if (c < 0x20 || c == 0x7F) {
            ++i;
            continue;
        }
        if (c < 0x80) {
            clean.push_back(char(c));
            ++i;
            continue;
        }
        // Check multi-byte UTF-8 sequence length.
        size_t need = 0;
        if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        bool valid = (need > 0 && i + need <= decoded.size());
        for (size_t k = 1; valid && k < need; ++k) {
            if ((static_cast<unsigned char>(decoded[i + k]) & 0xC0) != 0x80)
                valid = false;
        }
        if (valid) {
            uint32_t cp = 0;
            if (need == 2)
                cp = ((c & 0x1FU) << 6) | (static_cast<unsigned char>(decoded[i + 1]) & 0x3FU);
            else if (need == 3)
                cp = ((c & 0x0FU) << 12) | ((static_cast<unsigned char>(decoded[i + 1]) & 0x3FU) << 6) |
                     (static_cast<unsigned char>(decoded[i + 2]) & 0x3FU);
            else if (need == 4)
                cp = ((c & 0x07U) << 18) | ((static_cast<unsigned char>(decoded[i + 1]) & 0x3FU) << 12) |
                     ((static_cast<unsigned char>(decoded[i + 2]) & 0x3FU) << 6) |
                     (static_cast<unsigned char>(decoded[i + 3]) & 0x3FU);
            // Strip Unicode bidi overrides/isolates/marks (prevents RLO extension spoofing).
            const bool is_bidi = (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069) ||
                                 cp == 0x200E || cp == 0x200F || cp == 0x061C;
            if (!is_bidi)
                clean.append(decoded, i, need);
            i += need;
        } else {
            clean.push_back('_');
            ++i;
        }
    }

    clean = trim_ws(clean);
    // Reject "." / ".." / empty and neutralize hidden dotfiles.
    if (clean.empty() || clean == "." || clean == "..")
        return "upload.bin";
    if (clean[0] == '.')
        clean[0] = '_';

    // Cap at 240 bytes (leaves room for " (copy 9999)" within 255-byte NAME_MAX).
    constexpr size_t kMaxName = 240;
    if (clean.size() > kMaxName) {
        size_t dot = clean.rfind('.');
        std::string ext;
        if (dot != std::string::npos && dot > 0 && clean.size() - dot <= 24)
            ext = clean.substr(dot);
        size_t keep = kMaxName - ext.size();
        // Don't split a UTF-8 codepoint.
        while (keep > 0 && (static_cast<unsigned char>(clean[keep]) & 0xC0) == 0x80)
            --keep;
        clean = clean.substr(0, keep) + ext;
        if (clean.empty() || clean == "." || clean == "..")
            return "upload.bin";
    }
    return clean;
}

std::string basename_of(const std::string &path) {
    size_t end = path.size();
    while (end > 1 && path[end - 1] == '/')
        --end;
    size_t slash = path.rfind('/', end - 1);
    return slash == std::string::npos ? path.substr(0, end) : path.substr(slash + 1, end - slash - 1);
}

// ===========================================================================
// Network interface discovery + ufw check + Omarchy-Link interop
// ===========================================================================
struct NetIface {
    std::string label;
    std::string ip;
    int priority = 99;
    std::string dev; // kernel name, e.g. "wlan0"
    int prefix = 24; // of the local network
};

bool starts_with(const std::string &s, const char *p) {
    size_t n = std::strlen(p);
    return s.size() >= n && s.compare(0, n, p) == 0;
}

std::vector<NetIface> discover_interfaces() {
    std::vector<NetIface> list;
    struct ifaddrs *ifaddr = nullptr;
    if (::getifaddrs(&ifaddr) != 0 || !ifaddr)
        return list;

    for (struct ifaddrs *ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK))
            continue;
        std::string name = ifa->ifa_name ? ifa->ifa_name : "";
        if (name.empty() || name == "lo" || starts_with(name, "docker") || starts_with(name, "br-") ||
            starts_with(name, "veth") || starts_with(name, "virbr") || starts_with(name, "podman") ||
            starts_with(name, "cni") || starts_with(name, "flannel") || starts_with(name, "lxc"))
            continue;

        const auto *sa = reinterpret_cast<const struct sockaddr_in *>(ifa->ifa_addr);
        uint32_t addr = ntohl(sa->sin_addr.s_addr);
        // Skip link-local 169.254.0.0/16 and loopback 127.0.0.0/8.
        if ((addr & 0xFFFF0000U) == 0xA9FE0000U || (addr & 0xFF000000U) == 0x7F000000U)
            continue;

        char ipbuf[INET_ADDRSTRLEN] = {};
        if (!::inet_ntop(AF_INET, &sa->sin_addr, ipbuf, sizeof ipbuf))
            continue;

        bool is_tailscale = ((addr & 0xFFC00000U) == 0x64400000U) || starts_with(name, "tailscale");
        if (starts_with(name, "utun") && !is_tailscale)
            continue;

        bool is_rfc1918 = ((addr & 0xFF000000U) == 0x0A000000U) ||
                          ((addr & 0xFFF00000U) == 0xAC100000U) ||
                          ((addr & 0xFFFF0000U) == 0xC0A80000U);

        NetIface ni;
        ni.ip = ipbuf;
        ni.dev = name;
        if (ifa->ifa_netmask)
            ni.prefix = __builtin_popcount(
                reinterpret_cast<const struct sockaddr_in *>(ifa->ifa_netmask)->sin_addr.s_addr);
        if (is_tailscale) {
            ni.label = "Tailscale";
            ni.priority = 4;
        } else if (starts_with(name, "wl") || name == "en0") {
            ni.label = "Wi-Fi";
            ni.priority = is_rfc1918 ? 1 : 3;
        } else if (starts_with(name, "en") || starts_with(name, "eth")) {
            ni.label = "Ethernet";
            ni.priority = is_rfc1918 ? 2 : 3;
        } else {
            ni.label = name;
            ni.priority = is_rfc1918 ? 3 : 5;
        }

        // Deduplicate by IP.
        bool dup = false;
        for (const auto &e : list) {
            if (e.ip == ni.ip) {
                dup = true;
                break;
            }
        }
        if (!dup)
            list.push_back(std::move(ni));
    }
    ::freeifaddrs(ifaddr);

    std::sort(list.begin(), list.end(), [](const NetIface &a, const NetIface &b) {
        if (a.priority != b.priority)
            return a.priority < b.priority;
        return a.ip < b.ip;
    });
    return list;
}

// What ufw does with a phone that connects to our port. Its files are
// readable by everyone on the usual distributions; nothing here needs root.
enum class Firewall { Open, Blocked, Unknown };

struct UfwState {
    bool enabled = false;
    bool readable = false;      // the rules could be read
    bool default_allow = false; // DEFAULT_INPUT_POLICY="ACCEPT"
    std::vector<std::string> rules; // "allow tcp 8420 0.0.0.0/0 any 0.0.0.0/0 in ..."
};

std::vector<std::string> read_lines(const std::string &path, bool &ok) {
    std::vector<std::string> out;
    FILE *f = std::fopen(path.c_str(), "re");
    ok = f != nullptr;
    if (!f)
        return out;
    char line[1024];
    while (out.size() < 20000 && std::fgets(line, sizeof line, f))
        out.push_back(trim_ws(line));
    std::fclose(f);
    return out;
}

// Read once, before the sandbox closes the file system.
UfwState read_ufw() {
    UfwState u;
#ifdef __linux__
    std::string conf = "/etc/ufw/ufw.conf", rules = "/etc/ufw/user.rules", defaults = "/etc/default/ufw";
    if (const char *dir = std::getenv("FLO_PHONE_UFW_DIR"); dir && *dir) { // tests
        conf = std::string(dir) + "/ufw.conf";
        rules = std::string(dir) + "/user.rules";
        defaults = std::string(dir) + "/default";
    }
    bool ok = false;
    for (const auto &l : read_lines(conf, ok))
        u.enabled = u.enabled || l == "ENABLED=yes";
    if (!u.enabled)
        return u;
    static const std::string mark = "### tuple ### ";
    for (const auto &l : read_lines(rules, u.readable))
        if (starts_with(l, mark.c_str()))
            u.rules.push_back(l.substr(mark.size()));
    for (const auto &l : read_lines(defaults, ok))
        u.default_allow = u.default_allow || l == "DEFAULT_INPUT_POLICY=\"ACCEPT\"";
#endif
    return u;
}

// True when `cidr` ("any", "10.0.0.0/8", "10.0.0.7") covers the whole
// network `ip`/`prefix`.
bool cidr_covers(const std::string &cidr, uint32_t ip, int prefix) {
    if (cidr == "any")
        return true;
    const size_t slash = cidr.find('/');
    const int bits = slash == std::string::npos ? 32 : std::atoi(cidr.c_str() + slash + 1);
    struct in_addr a = {};
    if (bits < 0 || bits > prefix || ::inet_pton(AF_INET, cidr.substr(0, slash).c_str(), &a) != 1)
        return false;
    const uint32_t mask = bits == 0 ? 0U : ~0U << (32 - bits);
    return (ntohl(a.s_addr) & mask) == (ip & mask);
}

// "8420", "8000:9000", "80,8420" or "any".
bool ports_cover(const std::string &spec, int port) {
    if (spec == "any")
        return true;
    size_t i = 0;
    while (i < spec.size()) {
        size_t e = spec.find(',', i);
        if (e == std::string::npos)
            e = spec.size();
        const std::string part = spec.substr(i, e - i);
        const size_t colon = part.find(':');
        const int lo = std::atoi(part.c_str());
        const int hi = colon == std::string::npos ? lo : std::atoi(part.c_str() + colon + 1);
        if (port >= lo && port <= hi)
            return true;
        i = e + 1;
    }
    return false;
}

Firewall firewall_for(const UfwState &u, const NetIface &on, int port) {
    // Tailscale accepts its own interface ahead of ufw.
    if (!u.enabled || on.label == "Tailscale")
        return Firewall::Open;
    struct in_addr a = {};
    if (!u.readable || ::inet_pton(AF_INET, on.ip.c_str(), &a) != 1)
        return Firewall::Unknown;
    const uint32_t ip = ntohl(a.s_addr);
    bool some_devices = false;
    for (const auto &rule : u.rules) { // ufw: the first match decides
        std::vector<std::string> f;
        for (size_t i = 0; i < rule.size();) {
            const size_t e = std::min(rule.find(' ', i), rule.size());
            if (e > i)
                f.push_back(rule.substr(i, e - i));
            i = e + 1;
        }
        // action proto dport dst sport src [dapp sapp] direction
        if (f.size() < 7 || (f[1] != "tcp" && f[1] != "any") || f[4] != "any" || !ports_cover(f[2], port) ||
            !cidr_covers(f[3], ip, 32))
            continue;
        const std::string &dir = f.size() >= 9 && !starts_with(f[6], "in") && !starts_with(f[6], "out") ? f[8] : f[6];
        if (dir != "in" && (on.dev.empty() || dir != "in_" + on.dev))
            continue;
        const bool allows = starts_with(f[0], "allow") || starts_with(f[0], "limit");
        if (cidr_covers(f[5], ip, on.prefix))
            return allows ? Firewall::Open : Firewall::Blocked;
        some_devices = some_devices || allows;
    }
    if (u.default_allow)
        return Firewall::Open;
    return some_devices ? Firewall::Unknown : Firewall::Blocked;
}

// Connects to Omarchy Link's local socket. -1 when it is not running, or when
// the socket is not this user's own.
int connect_omarchy_link() {
    const char *rt = std::getenv("XDG_RUNTIME_DIR");
    if (!rt || *rt != '/')
        return -1;
    const uid_t my_uid = ::geteuid();
    const std::string dir = std::string(rt) + "/omarchy-link";
    const std::string sock_path = dir + "/control.sock";

    struct stat dst = {};
    if (::lstat(dir.c_str(), &dst) != 0 || !S_ISDIR(dst.st_mode) || dst.st_uid != my_uid || (dst.st_mode & 0077) != 0)
        return -1;
    struct stat sst = {};
    if (::lstat(sock_path.c_str(), &sst) != 0 || !S_ISSOCK(sst.st_mode) || sst.st_uid != my_uid)
        return -1;

    struct sockaddr_un sa = {};
    if (sock_path.size() >= sizeof(sa.sun_path))
        return -1;
    sa.sun_family = AF_UNIX;
    std::memcpy(sa.sun_path, sock_path.c_str(), sock_path.size() + 1);

    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    int fl = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);

    if (::connect(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof sa) != 0) {
        if (errno != EINPROGRESS) {
            ::close(fd);
            return -1;
        }
        struct pollfd pfd = {fd, POLLOUT, 0};
        int so_err = 0;
        socklen_t slen = sizeof so_err;
        if (::poll(&pfd, 1, 300) <= 0 || ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            ::close(fd);
            return -1;
        }
    }

    // Verify peer UID matches current user before sending or trusting anything.
#ifdef __linux__
    struct ucred cred = {};
    socklen_t clen = sizeof cred;
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 || cred.uid != my_uid) {
        ::close(fd);
        return -1;
    }
#elif defined(__APPLE__)
    uid_t euid = 0;
    gid_t egid = 0;
    if (::getpeereid(fd, &euid, &egid) != 0 || euid != my_uid) {
        ::close(fd);
        return -1;
    }
#endif

    return fd;
}

struct LinkWeb {
    bool running = false;
    int fd = -1; // open while Link gives us its web connections
    int port = 0;
    std::string error; // "busy", or "bad_request" from a Link without web sessions
};

// Asks Link for the plain HTTP connections of its port. The session lasts as
// long as the socket stays open, so a crash here ends it too.
LinkWeb open_link_web() {
    LinkWeb res;
    const int fd = connect_omarchy_link();
    if (fd < 0)
        return res;
    static const char kReq[] = "{\"op\":\"web.open\"}\n";
    std::string line;
    if (::send(fd, kReq, sizeof(kReq) - 1, 0) == ssize_t(sizeof(kReq) - 1)) {
        // One byte at a time: the next message already carries a connection.
        char ch = 0;
        while (line.size() < 4096) {
            struct pollfd pfd = {fd, POLLIN, 0};
            if (::poll(&pfd, 1, 1500) <= 0)
                break;
            const ssize_t n = ::recv(fd, &ch, 1, 0);
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (n <= 0 || ch == '\n')
                break;
            line.push_back(ch);
        }
    }
    JVal j;
    if (JParser(line).parse(j) && j.type == JVal::Type::Obj) {
        res.running = true;
        const JVal *r = j.get("result");
        const JVal *port = r ? r->get("port") : nullptr;
        if (j.boolean("ok", false) && port && port->type == JVal::Type::Int && port->i > 0 && port->i <= 65535) {
            res.fd = fd;
            res.port = int(port->i);
            return res;
        }
        res.error = j.str("error");
    }
    ::close(fd);
    return res;
}

// The next connection Link handed over: its descriptor, -1 when there is none
// now, -2 when Link is gone.
int receive_connection(int link_fd) {
    for (;;) {
        char byte = 0;
        struct iovec part = {&byte, 1};
        union {
            struct cmsghdr align;
            char room[CMSG_SPACE(sizeof(int))];
        } control = {};
        struct msghdr msg = {};
        msg.msg_iov = &part;
        msg.msg_iovlen = 1;
        msg.msg_control = control.room;
        msg.msg_controllen = sizeof control.room;
        const ssize_t n = ::recvmsg(link_fd, &msg, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return -1;
        if (n <= 0)
            return -2;
        const struct cmsghdr *head = CMSG_FIRSTHDR(&msg);
        if (head && head->cmsg_level == SOL_SOCKET && head->cmsg_type == SCM_RIGHTS &&
            head->cmsg_len == CMSG_LEN(sizeof(int))) {
            int fd = -1;
            std::memcpy(&fd, CMSG_DATA(head), sizeof fd);
            return fd;
        }
    }
}

// Link listens on IPv6 too, where a phone's address reads ::ffff:192.168.1.5.
std::string address_of_peer(int fd) {
    struct sockaddr_storage ss = {};
    socklen_t len = sizeof ss;
    char out[INET6_ADDRSTRLEN] = {};
    if (::getpeername(fd, reinterpret_cast<struct sockaddr *>(&ss), &len) != 0)
        return {};
    if (ss.ss_family == AF_INET) {
        ::inet_ntop(AF_INET, &reinterpret_cast<struct sockaddr_in *>(&ss)->sin_addr, out, sizeof out);
    } else if (ss.ss_family == AF_INET6) {
        const auto &a = reinterpret_cast<struct sockaddr_in6 *>(&ss)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&a))
            ::inet_ntop(AF_INET, a.s6_addr + 12, out, sizeof out);
        else
            ::inet_ntop(AF_INET6, &a, out, sizeof out);
    }
    return out;
}

// ===========================================================================
// Pre-opened shared items & sandbox
// ===========================================================================
struct SharedFile {
    int fd = -1;
    std::string display_name; // Shown in list
    std::string arc_name;     // Path inside ZIP
    uint64_t size = 0;
};

bool g_left_out = false; // files that were not opened, for the user to know

void walk_dir_nofollow(int dirfd, const std::string &prefix, std::vector<SharedFile> &out) {
    int dupfd = ::dup(dirfd);
    if (dupfd < 0)
        return;
    DIR *d = ::fdopendir(dupfd);
    if (!d) {
        ::close(dupfd);
        return;
    }
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0)
            continue;
        if (int(out.size()) >= kMaxSharedFiles) {
            g_left_out = true;
            break;
        }
        std::string name = ent->d_name;
        struct stat st = {};
        if (::fstatat(dirfd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
            continue;
        if (S_ISREG(st.st_mode)) {
            int ffd = ::openat(dirfd, ent->d_name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
            if (ffd >= 0) {
                struct stat fst = {};
                if (::fstat(ffd, &fst) == 0 && S_ISREG(fst.st_mode)) {
                    SharedFile sf;
                    sf.fd = ffd;
                    sf.display_name = prefix + "/" + name;
                    sf.arc_name = prefix + "/" + name;
                    sf.size = uint64_t(fst.st_size);
                    out.push_back(std::move(sf));
                } else {
                    ::close(ffd);
                }
            } else {
                g_left_out = true;
            }
        } else if (S_ISDIR(st.st_mode)) {
            int sub = ::openat(dirfd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) {
                walk_dir_nofollow(sub, prefix + "/" + name, out);
                ::close(sub);
            } else {
                g_left_out = true;
            }
        }
    }
    ::closedir(d);
}

void apply_linux_sandbox(int dest_dirfd) {
#ifdef __linux__
    (void)::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);

    // Landlock ABI v1 filesystem restriction: allow writes only inside dest_dirfd.
    // Gracefully skipped on kernels without Landlock.
    struct landlock_ruleset_attr attr = {};
    attr.handled_access_fs =
        LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_READ_FILE |
        LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_REMOVE_DIR | LANDLOCK_ACCESS_FS_REMOVE_FILE |
        LANDLOCK_ACCESS_FS_MAKE_CHAR | LANDLOCK_ACCESS_FS_MAKE_DIR | LANDLOCK_ACCESS_FS_MAKE_REG |
        LANDLOCK_ACCESS_FS_MAKE_SOCK | LANDLOCK_ACCESS_FS_MAKE_FIFO | LANDLOCK_ACCESS_FS_MAKE_BLOCK |
        LANDLOCK_ACCESS_FS_MAKE_SYM;

    int ruleset_fd = int(::syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0));
    if (ruleset_fd < 0)
        return;

    if (dest_dirfd >= 0) {
        struct landlock_path_beneath_attr rule = {};
        rule.allowed_access = LANDLOCK_ACCESS_FS_READ_DIR | LANDLOCK_ACCESS_FS_READ_FILE |
                              LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_MAKE_REG |
                              LANDLOCK_ACCESS_FS_REMOVE_FILE;
        rule.parent_fd = dest_dirfd;
        (void)::syscall(SYS_landlock_add_rule, ruleset_fd, LANDLOCK_RULE_PATH_BENEATH, &rule, 0);
    }

    (void)::syscall(SYS_landlock_restrict_self, ruleset_fd, 0);
    ::close(ruleset_fd);
#else
    (void)dest_dirfd;
#endif
}

bool check_free_space(int dirfd, uint64_t incoming_bytes) {
    struct statvfs st = {};
    if (::fstatvfs(dirfd, &st) != 0)
        return true;
    const uint64_t bsz = st.f_frsize ? uint64_t(st.f_frsize) : uint64_t(st.f_bsize);
    const uint64_t total = uint64_t(st.f_blocks) * bsz;
    const uint64_t avail = uint64_t(st.f_bavail) * bsz;

    // Keep 1 GiB free, or 5 % on small disks. A share of a big disk would
    // refuse every upload while many GiB are still free.
    uint64_t reserve = std::min<uint64_t>(1ULL << 30, total / 20);
    if (const char *env = std::getenv("FLO_PHONE_MIN_FREE_BYTES")) {
        if (*env)
            reserve = std::strtoull(env, nullptr, 10);
    }
    return avail > incoming_bytes && (avail - incoming_bytes) >= reserve;
}

bool rename_noreplace(int dirfd, const std::string &src, const std::string &dst) {
#ifdef __linux__
    if (::syscall(SYS_renameat2, dirfd, src.c_str(), dirfd, dst.c_str(), 1U /*RENAME_NOREPLACE*/) == 0)
        return true;
    if (errno == EEXIST)
        return false;
    // Fallback if filesystem doesn't support renameat2(RENAME_NOREPLACE): linkat + unlinkat.
    if (::linkat(dirfd, src.c_str(), dirfd, dst.c_str(), 0) == 0) {
        (void)::unlinkat(dirfd, src.c_str(), 0);
        return true;
    }
    return false;
#elif defined(__APPLE__)
    if (::renameatx_np(dirfd, src.c_str(), dirfd, dst.c_str(), RENAME_EXCL) == 0)
        return true;
    if (errno == EEXIST)
        return false;
    if (::linkat(dirfd, src.c_str(), dirfd, dst.c_str(), 0) == 0) {
        (void)::unlinkat(dirfd, src.c_str(), 0);
        return true;
    }
    return false;
#else
    if (::linkat(dirfd, src.c_str(), dirfd, dst.c_str(), 0) == 0) {
        (void)::unlinkat(dirfd, src.c_str(), 0);
        return true;
    }
    return false;
#endif
}

std::string commit_upload_file(int dirfd, const std::string &tmp_name, const std::string &desired_name) {
    if (rename_noreplace(dirfd, tmp_name, desired_name))
        return desired_name;

    std::string stem = desired_name;
    std::string ext;
    size_t dot = desired_name.rfind('.');
    if (dot != std::string::npos && dot > 0 && desired_name.size() - dot <= 24) {
        stem = desired_name.substr(0, dot);
        ext = desired_name.substr(dot);
    }

    for (int n = 1; n <= 9999; ++n) {
        std::string cand = (n == 1) ? (stem + " (copy)" + ext) : (stem + " (copy " + std::to_string(n) + ")" + ext);
        if (rename_noreplace(dirfd, tmp_name, cand))
            return cand;
    }
    return {};
}

// ===========================================================================
// Server & Connection state machine
// ===========================================================================
struct ServerState {
    std::vector<SharedFile> files;
    std::vector<flo_phone::PageItem> page_items;
    bool has_folder = false;
    bool has_zip = false;
    uint64_t total_send_bytes = 0;

    int dest_dirfd = -1;
    std::string dest_path;
    std::string dest_reason;
    bool can_receive = false;

    flo_phone::PageTheme theme;
    std::string host_label;

    std::vector<NetIface> ifaces;
    std::string active_ip;
    int active_port = kDefaultPort;
    int listen_fd = -1;    // our own listener, or Link's local socket
    bool via_link = false; // listen_fd is Link's

    UfwState ufw;

    std::string token;
    bool paired = false;
    std::string paired_ip;
    std::string claim_secret;

    uint64_t transfer_seq = 0;
    Clock::time_point start_time = Clock::now();
    Clock::time_point last_activity = Clock::now();
};

struct ClientConn {
    enum class Mode { ReadHeaders, ReadUpload, ReadText, SendBuf, SendFile, SendZip, Done };

    int fd = -1;
    std::string peer_ip;
    Mode mode = Mode::ReadHeaders;
    Clock::time_point created = Clock::now();
    Clock::time_point last_progress = Clock::now();

    std::string inbuf;
    std::string outbuf;
    size_t out_pos = 0;

    // Upload state
    std::string transfer_id;
    std::string upload_name;
    std::string tmp_name;
    int tmp_fd = -1;
    int dest_dirfd = -1;
    uint64_t body_expected = 0;
    uint64_t body_received = 0;

    // Download file state
    int src_fd = -1;
    off_t src_off = 0;
    uint64_t src_remaining = 0;
    uint64_t src_total = 0;
    std::string dl_name;

    // ZIP streaming state
    std::unique_ptr<flo_phone::ZipStreamer> zip;
    bool zip_eof_sent = false;
    uint64_t zip_sent_bytes = 0;

    ~ClientConn() { cleanup_temp(); if (fd >= 0) ::close(fd); }

    void cleanup_temp() {
        if (tmp_fd >= 0) {
            ::close(tmp_fd);
            tmp_fd = -1;
        }
        if (!tmp_name.empty() && dest_dirfd >= 0) {
            (void)::unlinkat(dest_dirfd, tmp_name.c_str(), 0);
            tmp_name.clear();
        }
    }
};

std::string http_common_headers() {
    return "Referrer-Policy: no-referrer\r\n"
           "Cache-Control: no-store\r\n"
           "X-Content-Type-Options: nosniff\r\n"
           "X-Frame-Options: DENY\r\n"
           "Connection: close\r\n";
}

void queue_response(ClientConn &c, int status, const char *reason, const std::string &content_type,
                    const std::string &body, const std::string &extra_headers = {}) {
    c.outbuf = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n" +
               "Content-Type: " + content_type + "\r\n" +
               "Content-Length: " + std::to_string(body.size()) + "\r\n" +
               http_common_headers() + extra_headers + "\r\n" + body;
    c.out_pos = 0;
    c.mode = ClientConn::Mode::SendBuf;
}

std::string extract_cookie(const std::string &cookie_hdr, const std::string &name) {
    size_t pos = 0;
    while (pos < cookie_hdr.size()) {
        size_t semi = cookie_hdr.find(';', pos);
        std::string part = trim_ws(cookie_hdr.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos));
        size_t eq = part.find('=');
        if (eq != std::string::npos && trim_ws(part.substr(0, eq)) == name)
            return trim_ws(part.substr(eq + 1));
        if (semi == std::string::npos)
            break;
        pos = semi + 1;
    }
    return {};
}

bool parse_byte_range(const std::string &hdr, uint64_t total, uint64_t &start, uint64_t &end, bool &unsatisfiable) {
    unsatisfiable = false;
    if (hdr.empty())
        return false;
    if (hdr.compare(0, 6, "bytes=") != 0)
        return false;
    std::string spec = trim_ws(hdr.substr(6));
    if (spec.find(',') != std::string::npos)
        return false; // Single range only.
    size_t dash = spec.find('-');
    if (dash == std::string::npos)
        return false;
    std::string a = spec.substr(0, dash);
    std::string b = spec.substr(dash + 1);
    if (total == 0) {
        unsatisfiable = true;
        return true;
    }
    if (a.empty()) {
        // Suffix range: -N
        if (b.empty()) {
            unsatisfiable = true;
            return true;
        }
        uint64_t suf = std::strtoull(b.c_str(), nullptr, 10);
        if (suf == 0) {
            unsatisfiable = true;
            return true;
        }
        start = (suf >= total) ? 0 : (total - suf);
        end = total - 1;
        return true;
    }
    start = std::strtoull(a.c_str(), nullptr, 10);
    if (start >= total) {
        unsatisfiable = true;
        return true;
    }
    if (b.empty()) {
        end = total - 1;
    } else {
        end = std::strtoull(b.c_str(), nullptr, 10);
        if (end < start) {
            unsatisfiable = true;
            return true;
        }
        if (end >= total)
            end = total - 1;
    }
    return true;
}

bool check_paired_cookie(const ServerState &st, const ClientConn &c, const std::map<std::string, std::string> &hdrs) {
    if (!st.paired || c.peer_ip != st.paired_ip)
        return false;
    auto it = hdrs.find("cookie");
    if (it == hdrs.end())
        return false;
    std::string got = extract_cookie(it->second, "flo_s");
    return !got.empty() && ct_eq(got, st.claim_secret);
}

void handle_headers(ServerState &st, ClientConn &c, size_t hdr_end) {
    st.last_activity = Clock::now();
    std::string raw_hdr = c.inbuf.substr(0, hdr_end);
    std::string leftover = c.inbuf.substr(hdr_end + 4);
    c.inbuf.clear();

    // Parse request line.
    size_t eol = raw_hdr.find("\r\n");
    std::string req_line = raw_hdr.substr(0, eol);
    size_t sp1 = req_line.find(' ');
    size_t sp2 = sp1 == std::string::npos ? std::string::npos : req_line.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) {
        queue_response(c, 400, "Bad Request", "text/plain", "Bad request");
        return;
    }
    std::string method = req_line.substr(0, sp1);
    std::string path = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t qpos = path.find('?');
    if (qpos != std::string::npos)
        path.resize(qpos);

    // Silently close any legacy /omarchy/* request without inspecting or
    // logging headers (an older paired phone may send a bearer token here).
    if (path == "/omarchy" || starts_with(path, "/omarchy/")) {
        c.mode = ClientConn::Mode::Done;
        return;
    }

    std::map<std::string, std::string> hdrs;
    if (eol != std::string::npos) {
        size_t pos = eol + 2;
        while (pos < raw_hdr.size()) {
            size_t next = raw_hdr.find("\r\n", pos);
            std::string line = raw_hdr.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
            size_t col = line.find(':');
            if (col != std::string::npos) {
                std::string k = to_lower_ascii(trim_ws(line.substr(0, col)));
                std::string v = trim_ws(line.substr(col + 1));
                hdrs[k] = v;
            }
            if (next == std::string::npos)
                break;
            pos = next + 2;
        }
    }

    if (method == "OPTIONS") {
        queue_response(c, 405, "Method Not Allowed", "text/plain", "Method not allowed");
        return;
    }

    // Strict Host validation (prevents DNS rebinding).
    const std::string expected_host = st.active_ip + ":" + std::to_string(st.active_port);
    auto host_it = hdrs.find("host");
    if (host_it == hdrs.end() || host_it->second != expected_host) {
        queue_response(c, 403, "Forbidden", "text/plain", "Invalid host");
        return;
    }

    // Strict Origin validation when present (prevents CSRF from other tabs).
    auto orig_it = hdrs.find("origin");
    if (orig_it != hdrs.end()) {
        const std::string expected_origin = "http://" + expected_host;
        if (orig_it->second != expected_origin) {
            queue_response(c, 403, "Forbidden", "text/plain", "Invalid origin");
            return;
        }
    }

    // Route: GET /s/<token>
    if (method == "GET" && starts_with(path, "/s/")) {
        std::string tok = path.substr(3);
        if (!ct_eq(tok, st.token)) {
            queue_response(c, 403, "Forbidden", "text/plain", "Invalid session token");
            return;
        }
        std::string extra;
        if (!st.paired) {
            st.claim_secret = random_token_b64url();
            st.paired = true;
            st.paired_ip = c.peer_ip;
            extra = "Set-Cookie: flo_s=" + st.claim_secret + "; Path=/; HttpOnly; SameSite=Strict\r\n";
            emit_line("{\"event\":\"connected\",\"peer_ip\":" + json_quote(c.peer_ip) + "}");
        } else if (!check_paired_cookie(st, c, hdrs)) {
            queue_response(c, 403, "Forbidden", "text/plain", "Session already claimed by another device");
            return;
        }
        extra += "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; "
                 "script-src 'unsafe-inline'; connect-src 'self'; img-src 'none'; "
                 "frame-ancestors 'none'; form-action 'none'\r\n";
        std::string html = flo_phone::render_phone_page(st.token, st.host_label, st.dest_path, st.dest_reason,
                                                        st.can_receive, st.has_zip, st.page_items, st.theme);
        queue_response(c, 200, "OK", "text/html; charset=utf-8", html, extra);
        return;
    }

    // Route: GET /d/<token>/<idx>
    if (method == "GET" && starts_with(path, "/d/")) {
        size_t sl = path.find('/', 3);
        if (sl == std::string::npos) {
            queue_response(c, 404, "Not Found", "text/plain", "Not found");
            return;
        }
        std::string tok = path.substr(3, sl - 3);
        std::string idx_s = path.substr(sl + 1);
        if (!ct_eq(tok, st.token) || !check_paired_cookie(st, c, hdrs)) {
            queue_response(c, 403, "Forbidden", "text/plain", "Forbidden");
            return;
        }
        char *endp = nullptr;
        long idx = std::strtol(idx_s.c_str(), &endp, 10);
        if (idx_s.empty() || (endp && *endp != '\0') || idx < 0 || size_t(idx) >= st.files.size()) {
            queue_response(c, 404, "Not Found", "text/plain", "File not found");
            return;
        }

        const SharedFile &sf = st.files[size_t(idx)];
        uint64_t rstart = 0, rend = sf.size > 0 ? sf.size - 1 : 0;
        bool is_range = false, unsat = false;
        auto rit = hdrs.find("range");
        if (rit != hdrs.end())
            is_range = parse_byte_range(rit->second, sf.size, rstart, rend, unsat);

        if (unsat) {
            queue_response(c, 416, "Range Not Satisfiable", "text/plain", "Range not satisfiable",
                           "Content-Range: bytes */" + std::to_string(sf.size) + "\r\n");
            return;
        }

        uint64_t send_len = (sf.size == 0) ? 0 : (rend - rstart + 1);
        std::string base = basename_of(sf.display_name);
        std::string disp = "Content-Disposition: attachment; filename=\"" + ascii_fallback_filename(base) +
                           "\"; filename*=UTF-8''" + pct_encode_rfc5987(base) + "\r\n";

        c.outbuf = std::string("HTTP/1.1 ") + (is_range ? "206 Partial Content" : "200 OK") + "\r\n" +
                   "Content-Type: application/octet-stream\r\n" +
                   disp +
                   "Accept-Ranges: bytes\r\n" +
                   "Content-Length: " + std::to_string(send_len) + "\r\n";
        if (is_range) {
            c.outbuf += "Content-Range: bytes " + std::to_string(rstart) + "-" + std::to_string(rend) + "/" +
                        std::to_string(sf.size) + "\r\n";
        }
        c.outbuf += http_common_headers() + "\r\n";
        c.out_pos = 0;
        c.src_fd = sf.fd;
        c.src_off = static_cast<off_t>(rstart);
        c.src_remaining = send_len;
        c.src_total = send_len;
        c.dl_name = base;
        c.transfer_id = "dl-" + std::to_string(++st.transfer_seq);
        c.last_progress = Clock::now();
        c.mode = ClientConn::Mode::SendFile;
        emit_progress(c.transfer_id, c.dl_name, "send", 0, send_len, send_len == 0);
        return;
    }

    // Route: GET /zip/<token>
    if (method == "GET" && starts_with(path, "/zip/")) {
        std::string tok = path.substr(5);
        if (!ct_eq(tok, st.token) || !check_paired_cookie(st, c, hdrs)) {
            queue_response(c, 403, "Forbidden", "text/plain", "Forbidden");
            return;
        }
        if (st.files.empty()) {
            queue_response(c, 404, "Not Found", "text/plain", "No files shared");
            return;
        }
        std::vector<flo_phone::ZipEntrySpec> specs;
        specs.reserve(st.files.size());
        for (const auto &sf : st.files)
            specs.push_back({sf.arc_name, sf.fd, sf.size});
        c.zip = std::make_unique<flo_phone::ZipStreamer>(std::move(specs));
        c.zip_eof_sent = false;
        c.zip_sent_bytes = 0;
        c.dl_name = "flo-transfer.zip";
        c.transfer_id = "zip-" + std::to_string(++st.transfer_seq);
        c.outbuf = "HTTP/1.1 200 OK\r\n"
                   "Content-Type: application/octet-stream\r\n"
                   "Content-Disposition: attachment; filename=\"flo-transfer.zip\"\r\n"
                   "Transfer-Encoding: chunked\r\n" +
                   http_common_headers() + "\r\n";
        c.out_pos = 0;
        c.mode = ClientConn::Mode::SendZip;
        emit_progress(c.transfer_id, c.dl_name, "send", 0, st.total_send_bytes, false);
        return;
    }

    // Route: PUT /u/<token>
    if (method == "PUT" && starts_with(path, "/u/")) {
        std::string tok = path.substr(3);
        if (!ct_eq(tok, st.token) || !check_paired_cookie(st, c, hdrs)) {
            queue_response(c, 403, "Forbidden", "text/plain", "Forbidden");
            return;
        }
        if (!st.can_receive || st.dest_dirfd < 0) {
            queue_response(c, 403, "Forbidden", "text/plain", "Receiving is disabled");
            return;
        }
        if (hdrs.count("transfer-encoding")) {
            queue_response(c, 411, "Length Required", "text/plain", "Content-Length required");
            return;
        }
        auto cl_it = hdrs.find("content-length");
        if (cl_it == hdrs.end() || cl_it->second.empty()) {
            queue_response(c, 411, "Length Required", "text/plain", "Content-Length required");
            return;
        }
        char *endp = nullptr;
        uint64_t cl = std::strtoull(cl_it->second.c_str(), &endp, 10);
        if (endp && *endp != '\0') {
            queue_response(c, 400, "Bad Request", "text/plain", "Invalid Content-Length");
            return;
        }
        if (cl > kMaxUploadBytes) {
            queue_response(c, 413, "Payload Too Large", "text/plain", "File exceeds maximum size");
            return;
        }
        if (!check_free_space(st.dest_dirfd, cl)) {
            queue_response(c, 507, "Insufficient Storage", "text/plain", "Not enough free disk space");
            return;
        }

        auto fn_it = hdrs.find("x-filename");
        c.upload_name = sanitize_upload_filename(fn_it != hdrs.end() ? fn_it->second : "upload.bin");
        c.dest_dirfd = st.dest_dirfd;
        c.body_expected = cl;
        c.body_received = 0;
        c.transfer_id = "up-" + std::to_string(++st.transfer_seq);

        // Create private temporary file inside dest_dirfd (mode 0600, O_EXCL|O_NOFOLLOW).
        int tfd = -1;
        std::string tname;
        for (int attempt = 0; attempt < 8; ++attempt) {
            tname = ".flo-upload-" + random_token_b64url() + ".part";
            tfd = ::openat(st.dest_dirfd, tname.c_str(), O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600);
            if (tfd >= 0)
                break;
        }
        if (tfd < 0) {
            queue_response(c, 500, "Internal Server Error", "text/plain", "Could not create file in destination");
            return;
        }
        c.tmp_fd = tfd;
        c.tmp_name = tname;
        c.last_progress = Clock::now();
        c.mode = ClientConn::Mode::ReadUpload;
        emit_progress(c.transfer_id, c.upload_name, "receive", 0, cl, false);

        if (!leftover.empty()) {
            size_t take = size_t(std::min<uint64_t>(leftover.size(), cl));
            size_t off = 0;
            while (off < take) {
                ssize_t w = ::write(c.tmp_fd, leftover.data() + off, take - off);
                if (w < 0) {
                    if (errno == EINTR)
                        continue;
                    c.cleanup_temp();
                    emit_progress(c.transfer_id, c.upload_name, "receive", c.body_received, cl, false, "Write failed");
                    queue_response(c, 500, "Internal Server Error", "text/plain", "Write error");
                    return;
                }
                off += size_t(w);
            }
            c.body_received += take;
        }
        if (c.body_received >= c.body_expected) {
            ::close(c.tmp_fd);
            c.tmp_fd = -1;
            std::string final_name = commit_upload_file(st.dest_dirfd, c.tmp_name, c.upload_name);
            if (final_name.empty()) {
                c.cleanup_temp();
                emit_progress(c.transfer_id, c.upload_name, "receive", c.body_received, cl, false, "Could not save file");
                queue_response(c, 500, "Internal Server Error", "text/plain", "Could not save file");
                return;
            }
            c.tmp_name.clear();
            emit_progress(c.transfer_id, final_name, "receive", c.body_received, cl, true);
            std::string saved = st.dest_path + "/" + final_name;
            emit_line("{\"event\":\"saved\",\"path\":" + json_quote(saved) + "}");
            queue_response(c, 200, "OK", "text/plain; charset=utf-8", "Saved as " + final_name);
        }
        return;
    }

    // Route: POST /t/<token>/text
    if (method == "POST" && starts_with(path, "/t/") && path.size() > 8 &&
        path.compare(path.size() - 5, 5, "/text") == 0) {
        std::string tok = path.substr(3, path.size() - 8);
        if (!ct_eq(tok, st.token) || !check_paired_cookie(st, c, hdrs)) {
            queue_response(c, 403, "Forbidden", "text/plain", "Forbidden");
            return;
        }
        auto cl_it = hdrs.find("content-length");
        if (cl_it == hdrs.end()) {
            queue_response(c, 411, "Length Required", "text/plain", "Content-Length required");
            return;
        }
        char *endp = nullptr;
        uint64_t cl = std::strtoull(cl_it->second.c_str(), &endp, 10);
        if (cl_it->second.empty() || (endp && *endp != '\0')) {
            queue_response(c, 400, "Bad Request", "text/plain", "Invalid Content-Length");
            return;
        }
        if (cl > kMaxTextBytes) {
            queue_response(c, 413, "Payload Too Large", "text/plain", "Text exceeds 256 KB limit");
            return;
        }
        c.body_expected = cl;
        c.inbuf = leftover.substr(0, size_t(std::min<uint64_t>(leftover.size(), cl)));
        c.mode = ClientConn::Mode::ReadText;
        if (c.inbuf.size() >= c.body_expected) {
            std::string txt = c.inbuf;
            txt.erase(std::remove(txt.begin(), txt.end(), '\0'), txt.end());
            emit_line("{\"event\":\"text\",\"text\":" + json_quote(txt) + "}");
            queue_response(c, 200, "OK", "text/plain; charset=utf-8", "Received");
        }
        return;
    }

    queue_response(c, 404, "Not Found", "text/plain", "Not found");
}

bool flush_outbuf(ClientConn &c) {
    while (c.out_pos < c.outbuf.size()) {
        ssize_t n = ::send(c.fd, c.outbuf.data() + c.out_pos, c.outbuf.size() - c.out_pos, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return true;
            return false;
        }
        if (n == 0)
            return false;
        c.out_pos += size_t(n);
    }
    c.outbuf.clear();
    c.out_pos = 0;
    return true;
}

void pump_client_read(ServerState &st, ClientConn &c) {
    char buf[65536];
    ssize_t n = ::recv(c.fd, buf, sizeof buf, 0);
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        if (c.mode == ClientConn::Mode::ReadUpload) {
            c.cleanup_temp();
            emit_progress(c.transfer_id, c.upload_name, "receive", c.body_received, c.body_expected, false, "Interrupted");
        }
        c.mode = ClientConn::Mode::Done;
        return;
    }
    if (n == 0) {
        if (c.mode == ClientConn::Mode::ReadUpload && c.body_received < c.body_expected) {
            c.cleanup_temp();
            emit_progress(c.transfer_id, c.upload_name, "receive", c.body_received, c.body_expected, false, "Aborted");
        }
        c.mode = ClientConn::Mode::Done;
        return;
    }
    st.last_activity = Clock::now();

    if (c.mode == ClientConn::Mode::ReadHeaders) {
        // Silently drop TLS ClientHello (0x16) probes from paired Omarchy Link
        // phones while Flo holds port 8420.
        if (c.inbuf.empty() && static_cast<unsigned char>(buf[0]) == 0x16) {
            c.mode = ClientConn::Mode::Done;
            return;
        }
        c.inbuf.append(buf, size_t(n));
        size_t sep = c.inbuf.find("\r\n\r\n");
        if (sep != std::string::npos) {
            handle_headers(st, c, sep);
        } else if (c.inbuf.size() > kMaxHeaderBytes) {
            queue_response(c, 431, "Request Header Fields Too Large", "text/plain", "Headers too large");
        }
        return;
    }

    if (c.mode == ClientConn::Mode::ReadUpload) {
        size_t take = size_t(std::min<uint64_t>(uint64_t(n), c.body_expected - c.body_received));
        size_t off = 0;
        while (off < take) {
            ssize_t w = ::write(c.tmp_fd, buf + off, take - off);
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                c.cleanup_temp();
                emit_progress(c.transfer_id, c.upload_name, "receive", c.body_received, c.body_expected, false,
                              "Write failed");
                queue_response(c, 500, "Internal Server Error", "text/plain", "Disk write error");
                return;
            }
            off += size_t(w);
        }
        c.body_received += take;

        auto now = Clock::now();
        if (c.body_received >= c.body_expected) {
            ::close(c.tmp_fd);
            c.tmp_fd = -1;
            std::string final_name = commit_upload_file(st.dest_dirfd, c.tmp_name, c.upload_name);
            if (final_name.empty()) {
                c.cleanup_temp();
                emit_progress(c.transfer_id, c.upload_name, "receive", c.body_received, c.body_expected, false,
                              "Could not save file");
                queue_response(c, 500, "Internal Server Error", "text/plain", "Could not save file");
                return;
            }
            c.tmp_name.clear();
            emit_progress(c.transfer_id, final_name, "receive", c.body_received, c.body_expected, true);
            std::string saved = st.dest_path + "/" + final_name;
            emit_line("{\"event\":\"saved\",\"path\":" + json_quote(saved) + "}");
            queue_response(c, 200, "OK", "text/plain; charset=utf-8", "Saved as " + final_name);
        } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - c.last_progress).count() >= 120) {
            c.last_progress = now;
            emit_progress(c.transfer_id, c.upload_name, "receive", c.body_received, c.body_expected, false);
        }
        return;
    }

    if (c.mode == ClientConn::Mode::ReadText) {
        size_t take = size_t(std::min<uint64_t>(uint64_t(n), c.body_expected - c.inbuf.size()));
        c.inbuf.append(buf, take);
        if (c.inbuf.size() >= c.body_expected) {
            std::string txt = c.inbuf;
            txt.erase(std::remove(txt.begin(), txt.end(), '\0'), txt.end());
            emit_line("{\"event\":\"text\",\"text\":" + json_quote(txt) + "}");
            queue_response(c, 200, "OK", "text/plain; charset=utf-8", "Received");
        }
    }
}

void pump_client_write(ServerState &st, ClientConn &c) {
    if (!c.outbuf.empty()) {
        if (!flush_outbuf(c)) {
            c.mode = ClientConn::Mode::Done;
            return;
        }
        if (!c.outbuf.empty())
            return; // Still buffered, wait for next POLLOUT.
    }
    st.last_activity = Clock::now();

    if (c.mode == ClientConn::Mode::SendBuf) {
        c.mode = ClientConn::Mode::Done;
        return;
    }

    if (c.mode == ClientConn::Mode::SendFile) {
        if (c.src_remaining == 0) {
            emit_progress(c.transfer_id, c.dl_name, "send", c.src_total, c.src_total, true);
            c.mode = ClientConn::Mode::Done;
            return;
        }
#ifdef __linux__
        const size_t chunk = size_t(std::min<uint64_t>(c.src_remaining, 1ULL << 20)); // 1 MiB per poll tick
        ssize_t n = ::sendfile(c.fd, c.src_fd, &c.src_off, chunk);
        if (n > 0) {
            c.src_remaining -= uint64_t(n);
            auto now = Clock::now();
            if (c.src_remaining == 0) {
                emit_progress(c.transfer_id, c.dl_name, "send", c.src_total, c.src_total, true);
                c.mode = ClientConn::Mode::Done;
            } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - c.last_progress).count() >= 120) {
                c.last_progress = now;
                emit_progress(c.transfer_id, c.dl_name, "send", c.src_total - c.src_remaining, c.src_total, false);
            }
            return;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            return;
        if (n < 0 && errno != EINVAL && errno != ENOSYS) {
            c.mode = ClientConn::Mode::Done;
            return;
        }
#endif
        // Fallback pread + outbuf (macOS or non-sendfile FD).
        const size_t want = size_t(std::min<uint64_t>(c.src_remaining, 65536));
        std::string tmp(want, '\0');
        ssize_t r = ::pread(c.src_fd, tmp.data(), want, c.src_off);
        if (r <= 0) {
            c.mode = ClientConn::Mode::Done;
            return;
        }
        c.src_off += r;
        c.src_remaining -= uint64_t(r);
        c.outbuf.assign(tmp.data(), size_t(r));
        c.out_pos = 0;
        if (!flush_outbuf(c)) {
            c.mode = ClientConn::Mode::Done;
            return;
        }
        auto now = Clock::now();
        if (c.src_remaining == 0 && c.outbuf.empty()) {
            emit_progress(c.transfer_id, c.dl_name, "send", c.src_total, c.src_total, true);
            c.mode = ClientConn::Mode::Done;
        } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - c.last_progress).count() >= 120) {
            c.last_progress = now;
            emit_progress(c.transfer_id, c.dl_name, "send", c.src_total - c.src_remaining, c.src_total, false);
        }
        return;
    }

    if (c.mode == ClientConn::Mode::SendZip) {
        if (c.zip_eof_sent) {
            emit_progress(c.transfer_id, c.dl_name, "send", c.zip_sent_bytes, c.zip_sent_bytes, true);
            c.mode = ClientConn::Mode::Done;
            return;
        }
        std::string chunk;
        if (c.zip && c.zip->next_chunk(chunk, 65536)) {
            char hdr[32];
            std::snprintf(hdr, sizeof hdr, "%zx\r\n", chunk.size());
            c.outbuf = std::string(hdr) + chunk + "\r\n";
            c.out_pos = 0;
            c.zip_sent_bytes += chunk.size();
            if (!flush_outbuf(c)) {
                c.mode = ClientConn::Mode::Done;
                return;
            }
            auto now = Clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - c.last_progress).count() >= 120) {
                c.last_progress = now;
                emit_progress(c.transfer_id, c.dl_name, "send", c.zip_sent_bytes, st.total_send_bytes, false);
            }
        } else {
            c.outbuf = "0\r\n\r\n";
            c.out_pos = 0;
            c.zip_eof_sent = true;
            if (!flush_outbuf(c)) {
                c.mode = ClientConn::Mode::Done;
                return;
            }
            if (c.outbuf.empty()) {
                emit_progress(c.transfer_id, c.dl_name, "send", c.zip_sent_bytes, c.zip_sent_bytes, true);
                c.mode = ClientConn::Mode::Done;
            }
        }
    }
}

int bind_listener(const std::string &ip, int desired_port, int &bound_port, int &out_errno) {
    out_errno = 0;
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        out_errno = errno;
        return -1;
    }
    int yes = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);

    struct sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(uint16_t(desired_port));
    if (::inet_pton(AF_INET, ip.c_str(), &sa.sin_addr) != 1) {
        out_errno = EINVAL;
        ::close(fd);
        return -1;
    }
    if (::bind(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof sa) != 0) {
        out_errno = errno;
        ::close(fd);
        return -1;
    }
    if (::listen(fd, 16) != 0) {
        out_errno = errno;
        ::close(fd);
        return -1;
    }
    socklen_t slen = sizeof sa;
    if (::getsockname(fd, reinterpret_cast<struct sockaddr *>(&sa), &slen) == 0)
        bound_port = ntohs(sa.sin_port);
    else
        bound_port = desired_port;
    return fd;
}

void emit_ready_qr(const ServerState &st) {
    const std::string port = std::to_string(st.active_port);
    const std::string allow = "sudo ufw allow " + port + "/tcp";
    Firewall fw = Firewall::Unknown;
    for (const auto &iface : st.ifaces)
        if (iface.ip == st.active_ip)
            fw = firewall_for(st.ufw, iface, st.active_port);
    const std::string hint = fw == Firewall::Unknown
                                 ? "Not loading? The firewall may block port " + port + ". To allow it: " + allow
                                 : "Not loading? Check that the phone is on the same network.";
    const std::string url = "http://" + st.active_ip + ":" + std::to_string(st.active_port) + "/s/" + st.token;
    const auto qr = flo_phone::encode_qr(url);

    std::string j = "{\"event\":\"ready\",\"mode\":\"qr\",\"url\":" + json_quote(url) +
                    ",\"active_ip\":" + json_quote(st.active_ip) +
                    ",\"port\":" + std::to_string(st.active_port) +
                    ",\"ufw_active\":" + (st.ufw.enabled ? "true" : "false") +
                    ",\"ufw_hint\":" + json_quote(hint) +
                    ",\"send_count\":" + std::to_string(st.files.size()) +
                    ",\"send_bytes\":" + std::to_string(st.total_send_bytes) +
                    ",\"can_receive\":" + (st.can_receive ? "true" : "false") +
                    ",\"qr\":[";
    for (size_t i = 0; i < qr.size(); ++i) {
        if (i)
            j.push_back(',');
        j += json_quote(qr[i]);
    }
    j += "],\"interfaces\":[";
    for (size_t i = 0; i < st.ifaces.size(); ++i) {
        if (i)
            j.push_back(',');
        j += "{\"name\":" + json_quote(st.ifaces[i].label) + ",\"ip\":" + json_quote(st.ifaces[i].ip) + "}";
    }
    j += "]}";
    emit_line(j);
    if (g_left_out)
        emit_notice("warn", "Only " + std::to_string(st.files.size()) + " files are shared: the others can't be read, "
                            "or are too many at a time. Compress them to send them all.");
    if (fw == Firewall::Blocked)
        emit_notice("warn", "The firewall (ufw) does not allow port " + port + ", so the phone cannot connect. "
                            "Run this in a terminal:", allow);
}

int run_session() {
    ::signal(SIGPIPE, SIG_IGN);
    struct rlimit rl = {0, 0};
    (void)::setrlimit(RLIMIT_CORE, &rl);
    // Every shared file is open at once, and the usual limit is 1024.
    if (::getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < 4096 && rl.rlim_max > rl.rlim_cur) {
        rl.rlim_cur = std::min<rlim_t>(4096, rl.rlim_max);
        (void)::setrlimit(RLIMIT_NOFILE, &rl);
    }

    // Read single init JSON line from stdin (up to 4 MiB: a long selection).
    std::string init_line;
    {
        char ch = 0;
        while (init_line.size() < (4u << 20)) {
            ssize_t n = ::read(STDIN_FILENO, &ch, 1);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (n == 0)
                break;
            if (ch == '\n')
                break;
            init_line.push_back(ch);
        }
    }
    JVal init;
    if (!JParser(init_line).parse(init) || init.type != JVal::Type::Obj) {
        emit_notice("error", "Invalid session init payload.");
        emit_closed("Invalid init");
        return 1;
    }

    ServerState st;
    char hbuf[128] = {};
    if (::gethostname(hbuf, sizeof hbuf - 1) == 0)
        st.host_label = hbuf;

    // Theme
    if (const JVal *th = init.get("theme")) {
        st.theme.bg = th->str("bg", st.theme.bg);
        st.theme.fg = th->str("fg", st.theme.fg);
        st.theme.muted = th->str("muted", st.theme.muted);
        st.theme.accent = th->str("accent", st.theme.accent);
        st.theme.card = th->str("card", st.theme.card);
        st.theme.error = th->str("error", st.theme.error);
    }

    // Destination dirfd (opened before Landlock)
    st.dest_path = init.str("dest");
    st.dest_reason = init.str("dest_reason");
    if (!st.dest_path.empty() && st.dest_path[0] == '/') {
        int dfd = ::open(st.dest_path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dfd >= 0) {
            st.dest_dirfd = dfd;
            st.can_receive = true;
        } else {
            st.dest_reason = "Destination folder is not writable";
        }
    }

    // Pre-open shared files & folders (before Landlock)
    if (const JVal *paths = init.get("paths"); paths && paths->type == JVal::Type::Arr) {
        for (const auto &pv : paths->arr) {
            if (pv.type != JVal::Type::Str || pv.s.empty())
                continue;
            if (int(st.files.size()) >= kMaxSharedFiles) {
                g_left_out = true;
                break;
            }
            struct stat lst = {};
            if (::lstat(pv.s.c_str(), &lst) != 0)
                continue;
            if (S_ISREG(lst.st_mode)) {
                int ffd = ::open(pv.s.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
                if (ffd < 0) {
                    g_left_out = true;
                    continue;
                }
                struct stat fst = {};
                if (::fstat(ffd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
                    ::close(ffd);
                    continue;
                }
                SharedFile sf;
                sf.fd = ffd;
                sf.display_name = basename_of(pv.s);
                sf.arc_name = sf.display_name;
                sf.size = uint64_t(fst.st_size);
                st.total_send_bytes += sf.size;
                int idx = int(st.files.size());
                st.files.push_back(std::move(sf));
                st.page_items.push_back({idx, st.files.back().display_name, st.files.back().size, false});
            } else if (S_ISDIR(lst.st_mode)) {
                int dfd = ::open(pv.s.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (dfd < 0)
                    continue;
                st.has_folder = true;
                size_t before = st.files.size();
                std::string dname = basename_of(pv.s);
                walk_dir_nofollow(dfd, dname, st.files);
                ::close(dfd);
                uint64_t folder_bytes = 0;
                for (size_t k = before; k < st.files.size(); ++k)
                    folder_bytes += st.files[k].size;
                st.total_send_bytes += folder_bytes;
                if (st.files.size() > before)
                    st.page_items.push_back({-1, dname + " (" + std::to_string(st.files.size() - before) + " files, .zip)",
                                             folder_bytes, true});
            }
        }
    }
    st.has_zip = st.has_folder || (st.files.size() > 1);

    // Resolve port (explicit init JSON > FLO_PHONE_PORT > OMARCHY_LINK_PORT > 8420).
    int desired_port = kDefaultPort;
    if (const JVal *pv = init.get("port"); pv && pv->type == JVal::Type::Int) {
        desired_port = int(pv->i);
    } else if (const char *ep = std::getenv("FLO_PHONE_PORT"); ep && *ep) {
        desired_port = std::atoi(ep);
    } else if (const char *ep = std::getenv("OMARCHY_LINK_PORT"); ep && *ep) {
        desired_port = std::atoi(ep);
    }
    if (desired_port < 0 || desired_port > 65535)
        desired_port = kDefaultPort;

    // Discover interfaces (or use explicit bind IP from init JSON).
    std::string forced_ip = init.str("bind");
    if (forced_ip.empty())
        forced_ip = init.str("bind_ip");
    if (!forced_ip.empty()) {
        NetIface ni;
        ni.label = "Local";
        ni.ip = forced_ip;
        ni.priority = 0;
        st.ifaces.push_back(std::move(ni));
    } else {
        st.ifaces = discover_interfaces();
    }
    if (st.ifaces.empty()) {
        emit_notice("error", "No Wi-Fi, Ethernet, or Tailscale network interface found.");
        emit_closed("No network interface");
        return 1;
    }

    st.active_ip = st.ifaces[0].ip;
    if (forced_ip != "127.0.0.1" || std::getenv("FLO_PHONE_UFW_DIR"))
        st.ufw = read_ufw();

    // Try binding listener on selected IP:port.
    int bind_err = 0;
    st.listen_fd = bind_listener(st.active_ip, desired_port, st.active_port, bind_err);
    if (st.listen_fd < 0 && bind_err == EADDRINUSE && desired_port > 0) {
        const LinkWeb link = open_link_web();
        if (link.fd >= 0) {
            st.listen_fd = link.fd;
            st.active_port = link.port;
            st.via_link = true;
        } else if (link.running) {
            const bool busy = link.error == "busy";
            emit_notice("warn", busy ? "Another phone transfer is open. Close it, then try again."
                                     : "Port " + std::to_string(desired_port) + " belongs to Omarchy Link, and this "
                                       "version of it cannot share it. Update Omarchy Link, or stop it and try again:",
                        busy ? "" : "systemctl --user stop omarchy-link");
            emit_closed("Port in use by Omarchy Link");
            return 1;
        } else {
            const std::string port = std::to_string(desired_port);
            std::string find_it = "lsof -nP -iTCP:" + port + " -sTCP:LISTEN";
#ifdef __linux__
            find_it = "ss -ltnp 'sport = :" + port + "'";
#endif
            emit_notice("error", "Port " + port + " is in use by another program. Close it, then try again. To see which one:",
                        find_it);
            emit_closed("Port in use");
            return 1;
        }
    }
    if (st.listen_fd < 0) {
        emit_notice("error", "Could not listen on " + st.active_ip + ":" + std::to_string(desired_port) + " (" +
                                 std::strerror(bind_err) + ")");
        emit_closed("Bind failed");
        return 1;
    }

    // Generate 128-bit CSPRNG token and lock down filesystem via Landlock.
    st.token = random_token_b64url();
    if (st.token.empty()) {
        emit_notice("error", "Could not generate session token.");
        emit_closed("RNG failed");
        return 1;
    }
    apply_linux_sandbox(st.dest_dirfd);

    // Put stdin into non-blocking mode for poll loop.
    int sflags = ::fcntl(STDIN_FILENO, F_GETFL, 0);
    ::fcntl(STDIN_FILENO, F_SETFL, sflags | O_NONBLOCK);

    emit_ready_qr(st);

    std::vector<std::unique_ptr<ClientConn>> clients;
    std::string stdin_buf;
    bool running = true;

    while (running) {
        std::vector<struct pollfd> pfds;
        pfds.reserve(2 + clients.size());
        pfds.push_back({STDIN_FILENO, POLLIN, 0});
        pfds.push_back({st.listen_fd, POLLIN, 0});
        for (const auto &c : clients) {
            short ev = 0;
            if (c->mode == ClientConn::Mode::ReadHeaders || c->mode == ClientConn::Mode::ReadUpload ||
                c->mode == ClientConn::Mode::ReadText)
                ev = POLLIN;
            else if (c->mode == ClientConn::Mode::SendBuf || c->mode == ClientConn::Mode::SendFile ||
                     c->mode == ClientConn::Mode::SendZip)
                ev = POLLOUT;
            pfds.push_back({c->fd, ev, 0});
        }

        int rc = ::poll(pfds.data(), nfds_t(pfds.size()), 1000);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            break;
        }

        // 1. Stdin EOF or command
        if (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            running = false;
            break;
        }
        if (pfds[0].revents & POLLIN) {
            char tmp[1024];
            ssize_t n = ::read(STDIN_FILENO, tmp, sizeof tmp);
            if (n == 0) {
                running = false;
                break;
            }
            if (n > 0) {
                stdin_buf.append(tmp, size_t(n));
                size_t nl = 0;
                while ((nl = stdin_buf.find('\n')) != std::string::npos) {
                    std::string line = stdin_buf.substr(0, nl);
                    stdin_buf.erase(0, nl + 1);
                    JVal cmd;
                    if (!JParser(line).parse(cmd))
                        continue;
                    const std::string ctype = cmd.str("cmd");
                    if (ctype == "stop") {
                        running = false;
                        break;
                    }
                    if (ctype == "bind") {
                        const std::string nip = cmd.str("ip");
                        bool allowed = false;
                        for (const auto &iface : st.ifaces) {
                            if (iface.ip == nip)
                                allowed = true;
                        }
                        if (allowed && nip != st.active_ip) {
                            int nport = desired_port;
                            int berr = 0;
                            // Link already listens on every network.
                            int nfd = st.via_link ? st.listen_fd : bind_listener(nip, desired_port, nport, berr);
                            if (nfd >= 0) {
                                if (!st.via_link) {
                                    ::close(st.listen_fd);
                                    st.listen_fd = nfd;
                                    st.active_port = nport;
                                }
                                st.active_ip = nip;
                                st.paired = false;
                                st.paired_ip.clear();
                                st.claim_secret.clear();
                                st.token = random_token_b64url();
                                emit_ready_qr(st);
                            } else {
                                emit_notice("warn", "Could not switch to " + nip + " (" + std::strerror(berr) + ")");
                            }
                        }
                    }
                }
            }
        }
        if (!running)
            break;

        // 2. Accept new connections
        if (pfds[1].revents & (POLLIN | POLLHUP)) {
            for (;;) {
                const int cfd = st.via_link ? receive_connection(st.listen_fd) : ::accept(st.listen_fd, nullptr, nullptr);
                if (cfd == -2) { // Link stopped; transfers under way go on
                    ::close(st.listen_fd);
                    st.listen_fd = -1;
                    emit_notice("warn", "Omarchy Link stopped, so no new phone can connect. Try again.");
                }
                if (cfd < 0)
                    break;
                if (clients.size() >= kMaxClients) {
                    ::close(cfd);
                    continue;
                }
                int cf = ::fcntl(cfd, F_GETFL, 0);
                ::fcntl(cfd, F_SETFL, cf | O_NONBLOCK);
                ::fcntl(cfd, F_SETFD, FD_CLOEXEC);
                auto cc = std::make_unique<ClientConn>();
                cc->fd = cfd;
                cc->peer_ip = address_of_peer(cfd);
                clients.push_back(std::move(cc));
            }
        }

        // 3. Pump active clients
        const auto now = Clock::now();
        for (size_t i = 0; i < clients.size() && (2 + i) < pfds.size(); ++i) {
            auto &c = *clients[i];
            short rev = pfds[2 + i].revents;
            if (rev & (POLLERR | POLLNVAL)) {
                if (c.mode == ClientConn::Mode::ReadUpload)
                    c.cleanup_temp();
                c.mode = ClientConn::Mode::Done;
                continue;
            }
            if ((rev & (POLLIN | POLLHUP)) &&
                (c.mode == ClientConn::Mode::ReadHeaders || c.mode == ClientConn::Mode::ReadUpload ||
                 c.mode == ClientConn::Mode::ReadText)) {
                pump_client_read(st, c);
            }
            if ((rev & POLLOUT) &&
                (c.mode == ClientConn::Mode::SendBuf || c.mode == ClientConn::Mode::SendFile ||
                 c.mode == ClientConn::Mode::SendZip)) {
                pump_client_write(st, c);
            }
            if (c.mode == ClientConn::Mode::ReadHeaders &&
                std::chrono::duration_cast<std::chrono::seconds>(now - c.created).count() > 15) {
                c.mode = ClientConn::Mode::Done;
            }
        }

        clients.erase(std::remove_if(clients.begin(), clients.end(),
                                     [](const std::unique_ptr<ClientConn> &c) { return c->mode == ClientConn::Mode::Done; }),
                      clients.end());

        if (st.listen_fd < 0 && clients.empty()) {
            emit_closed("Omarchy Link stopped");
            running = false;
        }

        // 4. Idle & max lifetime timeouts (never interrupt active transfers)
        bool active_xfer = false;
        for (const auto &c : clients) {
            if (c->mode == ClientConn::Mode::ReadUpload || c->mode == ClientConn::Mode::SendFile ||
                c->mode == ClientConn::Mode::SendZip) {
                active_xfer = true;
                break;
            }
        }
        const auto idle_s = std::chrono::duration_cast<std::chrono::seconds>(now - st.last_activity).count();
        const auto life_s = std::chrono::duration_cast<std::chrono::seconds>(now - st.start_time).count();
        // Past the limit, a transfer that still moves is let finish.
        const bool over = life_s >= kMaxLifetimeSec && (!active_xfer || idle_s >= kIdleTimeoutSec);
        if ((!active_xfer && idle_s >= kIdleTimeoutSec) || over) {
            emit_closed(over ? "Session time limit reached" : "Session timed out");
            running = false;
        }
    }

    // Explicit cleanup of any active upload temp files and sockets.
    clients.clear();
    if (st.listen_fd >= 0)
        ::close(st.listen_fd);
    for (auto &sf : st.files) {
        if (sf.fd >= 0)
            ::close(sf.fd);
    }
    if (st.dest_dirfd >= 0)
        ::close(st.dest_dirfd);
    emit_closed("Stopped");
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: flo-plugin-phone <status|cleanup|session transfer>\n");
        return 2;
    }
    const std::string cmd = argv[1];
    if (cmd == "status") {
        emit_line("{\"mounts\":[]}");
        return 0;
    }
    if (cmd == "cleanup") {
        emit_line("{}");
        return 0;
    }
    if (cmd == "session" && argc >= 3 && std::string(argv[2]) == "transfer") {
        return run_session();
    }
    if (cmd == "action") {
        emit_line("{\"ok\":false,\"error\":\"Use session transfer\"}");
        return 1;
    }
    std::fprintf(stderr, "Unknown command: %s\n", argv[1]);
    return 2;
}
