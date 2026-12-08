#include "core/ws_discovery.h"
#include "platform/platform.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <sstream>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace flo {

namespace {

std::string random_uuid() {
    std::random_device rd;
    uint32_t a = rd(), b = rd(), c = rd(), d = rd();
    char buf[40];
    std::snprintf(buf, sizeof buf, "%08x-%04x-%04x-%04x-%04x%08x", a, (b >> 16) & 0xffffu,
                  0x4000u | (b & 0x0fffu), 0x8000u | ((c >> 16) & 0x3fffu), c & 0xffffu, d);
    return buf;
}

bool valid_host_text(const std::string &s) {
    if (s.empty() || s.size() > 255)
        return false;
    for (unsigned char c : s) {
        if (c < 0x20 || c == '/' || c == '@' || c == '?' || c == '#' || c == ' ' || c == '\t')
            return false;
    }
    return true;
}

std::string uri_host_literal(const std::string &host) {
    return host.find(':') != std::string::npos && host.front() != '[' ? "[" + host + "]" : host;
}

// Extracts the text inside the first XML element whose local name matches
// `local_name` (ignoring any namespace prefix like "wsd:", "pub:", "wsa:"),
// starting at `from`. Advances `from` past the closing tag when found.
bool next_xml_element(const std::string &xml, const char *local_name, std::size_t &from, std::string &body) {
    const std::size_t nlen = std::strlen(local_name);
    while (from < xml.size()) {
        const std::size_t lt = xml.find('<', from);
        if (lt == std::string::npos)
            return false;
        if (lt + 1 < xml.size() && (xml[lt + 1] == '/' || xml[lt + 1] == '?' || xml[lt + 1] == '!')) {
            from = lt + 1;
            continue;
        }
        const std::size_t gt = xml.find('>', lt + 1);
        if (gt == std::string::npos)
            return false;
        // Parse tag name: optional prefix:local
        std::size_t name_end = lt + 1;
        while (name_end < gt && !std::isspace(static_cast<unsigned char>(xml[name_end])) && xml[name_end] != '/')
            ++name_end;
        const std::string full_tag = xml.substr(lt + 1, name_end - (lt + 1));
        const std::size_t colon = full_tag.rfind(':');
        const std::size_t local_pos = (colon == std::string::npos) ? 0 : colon + 1;
        const bool match = (full_tag.size() - local_pos == nlen) &&
                           std::equal(local_name, local_name + nlen, full_tag.begin() + static_cast<std::ptrdiff_t>(local_pos),
                                      [](char a, char b) {
                                          return std::tolower(static_cast<unsigned char>(a)) ==
                                                 std::tolower(static_cast<unsigned char>(b));
                                      });
        if (!match || (gt > lt + 1 && xml[gt - 1] == '/')) {
            from = gt + 1;
            continue;
        }
        // Find matching closing tag </...local_name>
        std::size_t search = gt + 1;
        while (search < xml.size()) {
            const std::size_t clt = xml.find("</", search);
            if (clt == std::string::npos)
                return false;
            const std::size_t cgt = xml.find('>', clt + 2);
            if (cgt == std::string::npos)
                return false;
            std::string ctag = xml.substr(clt + 2, cgt - (clt + 2));
            while (!ctag.empty() && std::isspace(static_cast<unsigned char>(ctag.back())))
                ctag.pop_back();
            const std::size_t ccolon = ctag.rfind(':');
            const std::size_t clocal = (ccolon == std::string::npos) ? 0 : ccolon + 1;
            const bool cmatch =
                (ctag.size() - clocal == nlen) &&
                std::equal(local_name, local_name + nlen, ctag.begin() + static_cast<std::ptrdiff_t>(clocal),
                           [](char a, char b) {
                               return std::tolower(static_cast<unsigned char>(a)) ==
                                      std::tolower(static_cast<unsigned char>(b));
                           });
            if (cmatch) {
                body = xml.substr(gt + 1, clt - (gt + 1));
                from = cgt + 1;
                return true;
            }
            search = cgt + 1;
        }
        return false;
    }
    return false;
}

std::string trim_ws(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
        s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.pop_back();
    return s;
}

// Extracts the host from an XAddr URL such as "http://192.168.1.20:5357/..."
// or "http://[fe80::1]:5357/...".
std::string host_from_xaddr(const std::string &url) {
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos)
        return {};
    std::size_t p = scheme + 3;
    if (p >= url.size())
        return {};
    if (url[p] == '[') {
        const std::size_t close = url.find(']', p + 1);
        if (close == std::string::npos)
            return {};
        return url.substr(p + 1, close - (p + 1));
    }
    std::size_t end = url.find_first_of(":/", p);
    if (end == std::string::npos)
        end = url.size();
    return url.substr(p, end - p);
}

bool looks_like_computer_types(const std::string &types) {
    if (types.empty())
        return true; // some NAS daemons omit Types in ProbeMatch
    std::string low = types;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return low.find("computer") != std::string::npos || low.find("device") != std::string::npos;
}

std::string reverse_dns_name(const std::string &ip) {
    struct sockaddr_in sa4{};
    struct sockaddr_in6 sa6{};
    const struct sockaddr *sa = nullptr;
    socklen_t salen = 0;
    if (::inet_pton(AF_INET, ip.c_str(), &sa4.sin_addr) == 1) {
        sa4.sin_family = AF_INET;
        sa = reinterpret_cast<const struct sockaddr *>(&sa4);
        salen = sizeof sa4;
    } else if (::inet_pton(AF_INET6, ip.c_str(), &sa6.sin6_addr) == 1) {
        sa6.sin6_family = AF_INET6;
        sa = reinterpret_cast<const struct sockaddr *>(&sa6);
        salen = sizeof sa6;
    } else {
        return {};
    }
    char host[NI_MAXHOST];
    if (::getnameinfo(sa, salen, host, sizeof host, nullptr, 0, NI_NAMEREQD) == 0 && host[0] != '\0') {
        std::string name = host;
        const std::size_t dot = name.find('.');
        if (dot != std::string::npos && dot > 0)
            name.resize(dot);
        return name;
    }
    return {};
}

} // namespace

std::string build_ws_discovery_probe(const std::string &message_id) {
    std::ostringstream out;
    out << "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        << "<soap:Envelope"
        << " xmlns:soap=\"http://www.w3.org/2003/05/soap-envelope\""
        << " xmlns:wsa=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\""
        << " xmlns:wsd=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\""
        << " xmlns:wsdp=\"http://schemas.xmlsoap.org/ws/2006/02/devprof\""
        << " xmlns:pub=\"http://schemas.microsoft.com/windows/pub/2012/04\">"
        << "<soap:Header>"
        << "<wsa:To>urn:schemas-xmlsoap-org:ws:2005:04:discovery</wsa:To>"
        << "<wsa:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</wsa:Action>"
        << "<wsa:MessageID>urn:uuid:" << message_id << "</wsa:MessageID>"
        << "</soap:Header>"
        << "<soap:Body>"
        << "<wsd:Probe><wsd:Types>wsdp:Device pub:Computer</wsd:Types></wsd:Probe>"
        << "</soap:Body>"
        << "</soap:Envelope>";
    return out.str();
}

std::vector<FoundServer> parse_ws_discovery_response(const std::string &xml, const std::string &sender_ip) {
    std::vector<FoundServer> out;
    std::size_t pos = 0;
    std::string match;
    while (next_xml_element(xml, "ProbeMatch", pos, match)) {
        std::size_t tp = 0;
        std::string types;
        next_xml_element(match, "Types", tp, types);
        if (!looks_like_computer_types(types))
            continue;

        std::string host;
        std::size_t xp = 0;
        std::string xaddrs;
        if (next_xml_element(match, "XAddrs", xp, xaddrs)) {
            std::istringstream xs(xaddrs);
            std::string url;
            while (xs >> url) {
                const std::string h = host_from_xaddr(url);
                if (valid_host_text(h)) {
                    // Prefer IPv4 or hostname over link-local IPv6 when multiple XAddrs exist.
                    if (host.empty() || (host.find(':') != std::string::npos && h.find(':') == std::string::npos))
                        host = h;
                }
            }
        }
        if (host.empty() && valid_host_text(sender_ip))
            host = sender_ip;
        if (host.empty())
            continue;

        std::string name;
        std::size_t cp = 0;
        if (next_xml_element(match, "Computer", cp, name)) {
            name = trim_ws(name);
            const std::size_t slash = name.find('/');
            if (slash != std::string::npos)
                name.resize(slash);
        }
        if (name.empty()) {
            std::size_t fp = 0;
            if (next_xml_element(match, "FriendlyName", fp, name))
                name = trim_ws(name);
        }
        if (name.empty())
            name = host;

        FoundServer s;
        s.name = name;
        s.protocol = "SMB";
        s.uri = "smb://" + uri_host_literal(host) + "/";
        s.detail = host;
        if (std::find(out.begin(), out.end(), s) == out.end())
            out.push_back(std::move(s));
    }
    return out;
}

std::vector<FoundServer> discover_ws_servers(int timeout_ms, const CancelToken *cancel) {
    std::vector<FoundServer> found;
    const int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0)
        return found;
    platform::set_cloexec(sock);
    platform::set_nonblock(sock);

    unsigned char ttl = 2;
    ::setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    unsigned char loop = 0;
    ::setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);

    struct sockaddr_in mcast{};
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(3702);
    ::inet_pton(AF_INET, "239.255.255.250", &mcast.sin_addr);

    const std::string probe = build_ws_discovery_probe(random_uuid());
    if (::sendto(sock, probe.data(), probe.size(), 0, reinterpret_cast<const struct sockaddr *>(&mcast),
                 sizeof mcast) < 0) {
        ::close(sock);
        return found;
    }

    const auto start = std::chrono::steady_clock::now();
    const auto end = start + std::chrono::milliseconds(std::max(100, timeout_ms));
    bool resent = false;
    char buf[16384];
    while (std::chrono::steady_clock::now() < end) {
        if (cancel && cancel->cancelled())
            break;
        const auto now = std::chrono::steady_clock::now();
        if (!resent && now - start > std::chrono::milliseconds(250)) {
            resent = true;
            (void)::sendto(sock, probe.data(), probe.size(), 0, reinterpret_cast<const struct sockaddr *>(&mcast),
                           sizeof mcast);
        }
        const int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count());
        if (rem <= 0)
            break;
        pollfd pfd{sock, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, std::min(rem, 100));
        if (pr <= 0 || !(pfd.revents & POLLIN))
            continue;
        struct sockaddr_in from{};
        socklen_t fromlen = sizeof from;
        const ssize_t n = ::recvfrom(sock, buf, sizeof buf, 0, reinterpret_cast<struct sockaddr *>(&from), &fromlen);
        if (n <= 0)
            continue;
        char ip[INET_ADDRSTRLEN] = {};
        ::inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
        auto parsed = parse_ws_discovery_response(std::string(buf, static_cast<std::size_t>(n)), ip);
        for (auto &s : parsed) {
            if (s.name == s.detail) {
                const std::string rdns = reverse_dns_name(s.detail);
                if (!rdns.empty())
                    s.name = rdns;
            }
        }
        merge_servers(found, parsed);
    }
    ::close(sock);
    return found;
}

} // namespace flo
