#include "harness.h"

#include "core/fsutil.h"
#include "core/plugin_session.h"
#include "core/plugins.h"
#include "core/process.h"

#include <arpa/inet.h>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace flo;
using namespace flo_test;

namespace {

struct HttpResp {
    int status = 0;
    std::string raw_headers;
    std::string body;
};

int connect_local(int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(uint16_t(port));
    ::inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    if (::connect(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof sa) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

HttpResp http_raw(int port, const std::string &req) {
    HttpResp r;
    int fd = connect_local(port);
    if (fd < 0)
        return r;
    size_t sent = 0;
    while (sent < req.size()) {
        ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, 0);
        if (n <= 0)
            break;
        sent += size_t(n);
    }
    std::string raw;
    char buf[8192];
    for (;;) {
        struct pollfd pfd = {fd, POLLIN, 0};
        if (::poll(&pfd, 1, 4000) <= 0)
            break;
        ssize_t n = ::recv(fd, buf, sizeof buf, 0);
        if (n <= 0)
            break;
        raw.append(buf, size_t(n));
    }
    ::close(fd);

    size_t sep = raw.find("\r\n\r\n");
    if (sep == std::string::npos)
        return r;
    r.raw_headers = raw.substr(0, sep);
    r.body = raw.substr(sep + 4);
    size_t sp1 = r.raw_headers.find(' ');
    if (sp1 != std::string::npos)
        r.status = std::atoi(r.raw_headers.c_str() + sp1 + 1);
    return r;
}

std::string extract_set_cookie(const std::string &headers, const std::string &name) {
    std::string needle = "Set-Cookie: " + name + "=";
    size_t pos = headers.find(needle);
    if (pos == std::string::npos)
        return {};
    pos += needle.size();
    size_t end = headers.find_first_of(";\r\n", pos);
    return headers.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
}

std::string decode_chunked(const std::string &in) {
    std::string out;
    size_t pos = 0;
    while (pos < in.size()) {
        size_t eol = in.find("\r\n", pos);
        if (eol == std::string::npos)
            break;
        size_t len = std::strtoull(in.substr(pos, eol - pos).c_str(), nullptr, 16);
        pos = eol + 2;
        if (len == 0)
            break;
        if (pos + len > in.size())
            break;
        out.append(in, pos, len);
        pos += len + 2;
    }
    return out;
}

} // namespace

TEST(phone_catalog_and_session_manifest) {
    const std::string sandbox = private_dir("phone-manifest");
    const std::string old_xdg = std::getenv("XDG_DATA_HOME") ? std::getenv("XDG_DATA_HOME") : "";
    ::setenv("XDG_DATA_HOME", sandbox.c_str(), 1);

    bool saw_phone = false;
    for (const auto &p : plugins::list_plugins()) {
        if (p.id == "phone") {
            saw_phone = true;
            CHECK(p.official);
            CHECK(p.arch_specific);
            CHECK(!p.installed);
        }
    }
    CHECK(saw_phone);
    CHECK(plugins::installed_sessions().empty());

    // Install a fake session-only plugin (mounts: false) and verify
    // query_all_mounts() NEVER executes it, while installed_sessions() skips
    // protocol != 1.
    const std::string pdir = path_join(sandbox, "flo/plugins/fake-phone");
    CHECK(make_dirs(pdir, 0755));
    const std::string marker = path_join(sandbox, "status-was-called");
    const std::string entry = path_join(pdir, "entry.sh");
    write_file(entry, "#!/bin/sh\necho called > " + marker + "\nprintf '{\"mounts\":[]}\\n'\n");
    ::chmod(entry.c_str(), 0755);
    write_file(path_join(pdir, "manifest.json"),
               "{\"id\":\"fake-phone\",\"name\":\"Fake Phone\",\"description\":\"Test\","
               "\"version\":\"1.0.0\",\"entry\":\"entry.sh\",\"icon\":\"smartphone\",\"mounts\":false,"
               "\"sessions\":["
               "{\"id\":\"transfer\",\"label\":\"Phone\",\"menu_label\":\"Phone transfer\",\"on\":\"both\",\"protocol\":1},"
               "{\"id\":\"future\",\"label\":\"Future\",\"on\":\"both\",\"protocol\":2}"
               "]}");

    CHECK(plugins::query_all_mounts().empty());
    CHECK(!exists_nofollow(marker));

    const auto sessions = plugins::installed_sessions();
    CHECK_EQ(sessions.size(), std::size_t(1));
    if (!sessions.empty()) {
        CHECK_EQ(sessions[0].plugin.id, std::string("fake-phone"));
        CHECK_EQ(sessions[0].session.id, std::string("transfer"));
        CHECK_EQ(sessions[0].session.on, std::string("both"));
        CHECK_EQ(sessions[0].session.protocol, 1);
    }

    if (!old_xdg.empty())
        ::setenv("XDG_DATA_HOME", old_xdg.c_str(), 1);
    else
        ::unsetenv("XDG_DATA_HOME");
}

TEST(phone_session_event_parser) {
    plugins::SessionEvent ev;
    CHECK(!plugins::parse_session_event("not json", ev));
    CHECK(plugins::parse_session_event(
        "{\"event\":\"ready\",\"mode\":\"qr\",\"url\":\"http://127.0.0.1:8420/s/abc\",\"active_ip\":\"127.0.0.1\","
        "\"port\":8420,\"can_receive\":true,\"send_count\":2,\"send_bytes\":1024,\"qr\":[\"10\",\"01\"],"
        "\"interfaces\":[{\"name\":\"Wi-Fi\",\"ip\":\"192.168.1.5\"}]}",
        ev));
    CHECK(ev.type == plugins::SessionEvent::Type::Ready);
    CHECK_EQ(ev.port, 8420);
    CHECK_EQ(ev.send_count, 2);
    CHECK_EQ(ev.send_bytes, uint64_t(1024));
    CHECK(ev.can_receive);
    CHECK_EQ(ev.qr.size(), std::size_t(2));
    CHECK_EQ(ev.interfaces.size(), std::size_t(1));

    CHECK(plugins::parse_session_event("{\"event\":\"text\",\"text\":\"hello world\"}", ev));
    CHECK(ev.type == plugins::SessionEvent::Type::Text);
    CHECK_EQ(ev.text, std::string("hello world"));
}

TEST(phone_plugin_end_to_end_loopback) {
    const char *bin_env = std::getenv("FLO_PHONE_PLUGIN");
    CHECK(bin_env != nullptr && *bin_env != '\0');
    if (!bin_env || !*bin_env)
        return;

    const std::string sandbox = private_dir("phone-e2e");
    const std::string src_dir = path_join(sandbox, "src");
    const std::string dst_dir = path_join(sandbox, "dst");
    CHECK(make_dirs(src_dir, 0755));
    CHECK(make_dirs(dst_dir, 0755));

    const std::string f1_content = "0123456789abcdefghijklmnopqrstuvwxyz";
    const std::string f2_content = "Second file payload for ZIP test!\n";
    const std::string f1 = write_file(path_join(src_dir, "report.html"), f1_content);
    const std::string f2 = write_file(path_join(src_dir, "notes.txt"), f2_content);

    plugins::PluginSession sess;
    plugins::SessionStartOptions opts;
    opts.paths = {f1, f2};
    opts.dest = dst_dir;
    opts.bind_ip = "127.0.0.1";
    opts.port = -1; // Ephemeral port 0 for isolated test
    opts.theme.bg = "#112233";
    opts.theme.accent = "#44aaff";
    opts.extra_env = {"FLO_PHONE_MIN_FREE_BYTES=0"};

    std::string err;
    CHECK(sess.start(bin_env, "transfer", opts, err));

    // Wait for ready event
    plugins::SessionEvent ready_ev;
    bool got_ready = false;
    for (int i = 0; i < 10 && !got_ready; ++i) {
        plugins::SessionEvent e;
        if (!sess.wait_event(e, 500))
            break;
        if (e.type == plugins::SessionEvent::Type::Ready) {
            ready_ev = e;
            got_ready = true;
        }
    }
    CHECK(got_ready);
    CHECK_EQ(ready_ev.mode, std::string("qr"));
    CHECK(ready_ev.port > 0);
    CHECK(ready_ev.can_receive);
    CHECK_EQ(ready_ev.send_count, 2);
    CHECK_EQ(ready_ev.send_bytes, uint64_t(f1_content.size() + f2_content.size()));
    CHECK(!ready_ev.qr.empty());
    if (!ready_ev.qr.empty()) {
        // QR matrix must be square and have 7x7 finder pattern border in top-left.
        CHECK_EQ(ready_ev.qr.size(), ready_ev.qr[0].size());
        CHECK(ready_ev.qr[0].compare(0, 7, "1111111") == 0);
    }

    const int port = ready_ev.port;
    const std::string host = "127.0.0.1:" + std::to_string(port);
    const size_t spos = ready_ev.url.find("/s/");
    CHECK(spos != std::string::npos);
    const std::string token = ready_ev.url.substr(spos + 3);
    CHECK(token.size() >= 20);

    // 1. Security checks: bad token, bad Host, foreign Origin, OPTIONS,
    // silent close on /omarchy/* and TLS ClientHello (0x16)
    CHECK_EQ(http_raw(port, "GET /s/wrongtoken HTTP/1.1\r\nHost: " + host + "\r\n\r\n").status, 403);
    CHECK_EQ(http_raw(port, "GET /s/" + token + " HTTP/1.1\r\nHost: evil.example:8420\r\n\r\n").status, 403);
    CHECK_EQ(http_raw(port, "GET /s/" + token + " HTTP/1.1\r\nHost: " + host +
                                "\r\nOrigin: http://evil.example\r\n\r\n")
                 .status,
             403);
    CHECK_EQ(http_raw(port, "OPTIONS /s/" + token + " HTTP/1.1\r\nHost: " + host + "\r\n\r\n").status, 405);
    CHECK_EQ(http_raw(port, "GET /omarchy/link HTTP/1.1\r\nHost: " + host +
                                "\r\nX-Omarchy-Link-Token: leaked-token\r\n\r\n")
                 .status,
             0);
    CHECK_EQ(http_raw(port, std::string("\x16\x03\x01\x00\x05hello", 10)).status, 0);

    // 2. First claim succeeds and sets HttpOnly SameSite=Strict cookie + Omarchy theme colors
    const HttpResp claim = http_raw(port, "GET /s/" + token + " HTTP/1.1\r\nHost: " + host + "\r\n\r\n");
    CHECK_EQ(claim.status, 200);
    CHECK(claim.raw_headers.find("HttpOnly; SameSite=Strict") != std::string::npos);
    CHECK(claim.raw_headers.find("Content-Security-Policy:") != std::string::npos);
    CHECK(claim.body.find("#112233") != std::string::npos);
    CHECK(claim.body.find("#44aaff") != std::string::npos);
    const std::string cookie = extract_set_cookie(claim.raw_headers, "flo_s");
    CHECK(cookie.size() >= 20);

    // 3. Second claim WITHOUT cookie must be rejected with 403 (single-claim pairing!)
    CHECK_EQ(http_raw(port, "GET /s/" + token + " HTTP/1.1\r\nHost: " + host + "\r\n\r\n").status, 403);
    // With cookie succeeds:
    CHECK_EQ(http_raw(port, "GET /s/" + token + " HTTP/1.1\r\nHost: " + host + "\r\nCookie: flo_s=" + cookie +
                                "\r\n\r\n")
                 .status,
             200);

    // 4. Download single file (.html MUST be served as application/octet-stream + attachment!)
    const HttpResp dl = http_raw(port, "GET /d/" + token + "/0 HTTP/1.1\r\nHost: " + host +
                                           "\r\nCookie: flo_s=" + cookie + "\r\n\r\n");
    CHECK_EQ(dl.status, 200);
    CHECK(dl.raw_headers.find("Content-Type: application/octet-stream") != std::string::npos);
    CHECK(dl.raw_headers.find("Content-Disposition: attachment;") != std::string::npos);
    CHECK(dl.raw_headers.find("Accept-Ranges: bytes") != std::string::npos);
    CHECK_EQ(dl.body, f1_content);

    // 5. Byte Range 206 & 416
    const HttpResp rng = http_raw(port, "GET /d/" + token + "/0 HTTP/1.1\r\nHost: " + host +
                                            "\r\nCookie: flo_s=" + cookie + "\r\nRange: bytes=2-7\r\n\r\n");
    CHECK_EQ(rng.status, 206);
    CHECK_EQ(rng.body, f1_content.substr(2, 6));
    const HttpResp bad_rng = http_raw(port, "GET /d/" + token + "/0 HTTP/1.1\r\nHost: " + host +
                                                "\r\nCookie: flo_s=" + cookie + "\r\nRange: bytes=99999-\r\n\r\n");
    CHECK_EQ(bad_rng.status, 416);

    // 6. Streaming uncompressed ZIP download
    const HttpResp zip_r = http_raw(port, "GET /zip/" + token + " HTTP/1.1\r\nHost: " + host +
                                              "\r\nCookie: flo_s=" + cookie + "\r\n\r\n");
    CHECK_EQ(zip_r.status, 200);
    const std::string zip_bytes = decode_chunked(zip_r.body);
    CHECK(zip_bytes.size() > f1_content.size() + f2_content.size());
    CHECK(zip_bytes.compare(0, 4, "PK\x03\x04") == 0);
    CHECK(zip_bytes.find(f1_content) != std::string::npos);
    CHECK(zip_bytes.find(f2_content) != std::string::npos);
    CHECK(zip_bytes.find("PK\x05\x06") != std::string::npos);

    // 7. Raw PUT upload + no-overwrite conflict suffix + traversal/dotfile sanitization
    const std::string up1_data = "First upload body";
    const HttpResp up1 = http_raw(port, "PUT /u/" + token + " HTTP/1.1\r\nHost: " + host +
                                            "\r\nCookie: flo_s=" + cookie +
                                            "\r\nX-Filename: hello.txt\r\nContent-Length: " +
                                            std::to_string(up1_data.size()) + "\r\n\r\n" + up1_data);
    CHECK_EQ(up1.status, 200);
    CHECK_EQ(flo_test::read_file(path_join(dst_dir, "hello.txt")), up1_data);

    const std::string up2_data = "Second upload must not clobber first";
    const HttpResp up2 = http_raw(port, "PUT /u/" + token + " HTTP/1.1\r\nHost: " + host +
                                            "\r\nCookie: flo_s=" + cookie +
                                            "\r\nX-Filename: hello.txt\r\nContent-Length: " +
                                            std::to_string(up2_data.size()) + "\r\n\r\n" + up2_data);
    CHECK_EQ(up2.status, 200);
    CHECK_EQ(flo_test::read_file(path_join(dst_dir, "hello.txt")), up1_data);
    CHECK_EQ(flo_test::read_file(path_join(dst_dir, "hello (copy).txt")), up2_data);

    const std::string up3_data = "Sanitized payload";
    const HttpResp up3 = http_raw(port, "PUT /u/" + token + " HTTP/1.1\r\nHost: " + host +
                                            "\r\nCookie: flo_s=" + cookie +
                                            "\r\nX-Filename: ..%2F..%2F.%E2%80%AEsecret.txt\r\nContent-Length: " +
                                            std::to_string(up3_data.size()) + "\r\n\r\n" + up3_data);
    CHECK_EQ(up3.status, 200);
    CHECK_EQ(flo_test::read_file(path_join(dst_dir, "_secret.txt")), up3_data);
    CHECK(!exists_nofollow(path_join(dst_dir, ".secret.txt")));

    // 8. Truncated upload leaves ZERO temp/partial files behind
    {
        int fd = connect_local(port);
        CHECK(fd >= 0);
        const std::string partial = "PUT /u/" + token + " HTTP/1.1\r\nHost: " + host +
                                    "\r\nCookie: flo_s=" + cookie +
                                    "\r\nX-Filename: aborted.bin\r\nContent-Length: 50000\r\n\r\nonly-a-few-bytes";
        (void)::send(fd, partial.data(), partial.size(), 0);
        ::close(fd);
    }

    // 9. Phone -> Flo text note
    const std::string note = "https://omarchy.org/flo";
    const HttpResp txt = http_raw(port, "POST /t/" + token + "/text HTTP/1.1\r\nHost: " + host +
                                            "\r\nCookie: flo_s=" + cookie +
                                            "\r\nContent-Length: " + std::to_string(note.size()) + "\r\n\r\n" + note);
    CHECK_EQ(txt.status, 200);

    bool saw_text = false, saw_connected = false, saw_saved = false;
    for (int i = 0; i < 32 && (!saw_text || !saw_saved || !saw_connected); ++i) {
        plugins::SessionEvent e;
        if (!sess.wait_event(e, 300))
            break;
        if (e.type == plugins::SessionEvent::Type::Connected)
            saw_connected = true;
        if (e.type == plugins::SessionEvent::Type::Saved)
            saw_saved = true;
        if (e.type == plugins::SessionEvent::Type::Text && e.text == note)
            saw_text = true;
    }
    CHECK(saw_connected);
    CHECK(saw_saved);
    CHECK(saw_text);

    // Confirm aborted.bin and any .flo-upload-*.part do NOT exist in dst_dir
    for (const auto &nm : list_folder_names(dst_dir)) {
        CHECK(nm != "aborted.bin");
        CHECK(nm.find(".flo-upload-") == std::string::npos);
    }

    // 10. Clean stop closes child and releases port
    sess.stop(1500);
    CHECK(!sess.running());
    CHECK_EQ(connect_local(port), -1);
}

namespace {

// Stands in for Omarchy Link: holds a TCP port and answers web.open on a
// control socket in a private runtime directory.
struct FakeLink {
    int tcp = -1, local = -1, session = -1, port = 0;
    std::string runtime, request;

    bool start() {
        tcp = ::socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in sa = {};
        sa.sin_family = AF_INET;
        ::inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        socklen_t len = sizeof sa;
        CHECK_EQ(::bind(tcp, reinterpret_cast<struct sockaddr *>(&sa), sizeof sa), 0);
        CHECK_EQ(::listen(tcp, 8), 0);
        CHECK_EQ(::getsockname(tcp, reinterpret_cast<struct sockaddr *>(&sa), &len), 0);
        port = ntohs(sa.sin_port);
        runtime = private_dir("rt");
        CHECK(make_dirs(path_join(runtime, "omarchy-link"), 0700));
        ::chmod(path_join(runtime, "omarchy-link").c_str(), 0700);
        const std::string path = path_join(runtime, "omarchy-link/control.sock");
        struct sockaddr_un ua = {};
        ua.sun_family = AF_UNIX;
        if (path.size() >= sizeof ua.sun_path) {
            // A deep build directory: no socket fits there, for the test or for Flo.
            std::printf("  skipped: %s is too long for a socket\n", path.c_str());
            return false;
        }
        std::memcpy(ua.sun_path, path.c_str(), path.size() + 1);
        local = ::socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK_EQ(::bind(local, reinterpret_cast<struct sockaddr *>(&ua), sizeof ua), 0);
        CHECK_EQ(::listen(local, 2), 0);
        return true;
    }
    static bool readable(int fd) {
        struct pollfd p = {fd, POLLIN, 0};
        return ::poll(&p, 1, 3000) > 0;
    }
    void answer(const std::string &reply) {
        if (!readable(local))
            return;
        session = ::accept(local, nullptr, nullptr);
        char buf[256];
        const ssize_t n = readable(session) ? ::recv(session, buf, sizeof buf, 0) : 0;
        request.assign(buf, n > 0 ? size_t(n) : 0);
        (void)::send(session, reply.data(), reply.size(), 0);
    }
    // Accepts one connection and gives it away, as Link does.
    void hand_over() {
        if (!readable(tcp))
            return;
        const int c = ::accept(tcp, nullptr, nullptr);
        char byte = 'c';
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
        struct cmsghdr *head = CMSG_FIRSTHDR(&msg);
        head->cmsg_level = SOL_SOCKET;
        head->cmsg_type = SCM_RIGHTS;
        head->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(head), &c, sizeof c);
        CHECK_EQ(::sendmsg(session, &msg, 0), ssize_t(1));
        ::close(c);
    }
    void close_all() {
        for (int *fd : {&tcp, &local, &session}) {
            if (*fd >= 0)
                ::close(*fd);
            *fd = -1;
        }
    }
    ~FakeLink() { close_all(); }
};

plugins::SessionStartOptions link_options(const FakeLink &link) {
    plugins::SessionStartOptions opts;
    opts.bind_ip = "127.0.0.1";
    opts.port = link.port;
    opts.extra_env = {"XDG_RUNTIME_DIR=" + link.runtime, "FLO_PHONE_MIN_FREE_BYTES=0"};
    return opts;
}

} // namespace

TEST(phone_plugin_shares_the_port_of_omarchy_link) {
    const char *bin = std::getenv("FLO_PHONE_PLUGIN");
    CHECK(bin != nullptr && *bin != '\0');
    FakeLink link;
    if (!bin || !*bin || !link.start())
        return;
    const std::string dest = private_dir("link-dst");
    plugins::SessionStartOptions opts = link_options(link);
    opts.dest = dest;
    std::thread server([&] {
        link.answer("{\"ok\":true,\"result\":{\"port\":" + std::to_string(link.port) + "}}\n");
        link.hand_over();
        link.hand_over();
    });
    plugins::PluginSession sess;
    std::string err;
    CHECK(sess.start(bin, "transfer", opts, err));
    plugins::SessionEvent ev;
    CHECK(sess.wait_event(ev, 3000));
    CHECK(ev.type == plugins::SessionEvent::Type::Ready);
    CHECK_EQ(ev.port, link.port);
    CHECK_EQ(link.request, std::string("{\"op\":\"web.open\"}\n"));

    const std::string token = ev.url.substr(ev.url.rfind('/') + 1);
    const std::string host = "127.0.0.1:" + std::to_string(link.port);
    const HttpResp page = http_raw(link.port, "GET /s/" + token + " HTTP/1.1\r\nHost: " + host + "\r\n\r\n");
    CHECK_EQ(page.status, 200);
    CHECK(sess.wait_event(ev, 3000));
    CHECK(ev.type == plugins::SessionEvent::Type::Connected);
    CHECK_EQ(ev.peer_ip, std::string("127.0.0.1"));
    CHECK_EQ(http_raw(link.port, "GET /s/wrong HTTP/1.1\r\nHost: " + host + "\r\n\r\n").status, 403);
    server.join();

    // Link going away ends the session, and says why.
    link.close_all();
    std::string notice, reason;
    while (reason.empty() && sess.wait_event(ev, 3000)) {
        if (ev.type == plugins::SessionEvent::Type::Notice)
            notice = ev.text;
        else if (ev.type == plugins::SessionEvent::Type::Closed)
            reason = ev.reason;
    }
    CHECK(notice.find("Omarchy Link stopped") != std::string::npos);
    CHECK_EQ(reason, std::string("Omarchy Link stopped"));
}

TEST(phone_plugin_explains_when_omarchy_link_cannot_share) {
    const char *bin = std::getenv("FLO_PHONE_PLUGIN");
    CHECK(bin != nullptr && *bin != '\0');
    if (!bin || !*bin)
        return;
    for (const char *error : {"bad_request", "busy"}) {
        FakeLink link;
        if (!link.start())
            return;
        std::thread server([&] { link.answer(std::string("{\"ok\":false,\"error\":\"") + error + "\"}\n"); });
        plugins::PluginSession sess;
        std::string err;
        CHECK(sess.start(bin, "transfer", link_options(link), err));
        plugins::SessionEvent ev;
        CHECK(sess.wait_event(ev, 3000));
        server.join();
        CHECK(ev.type == plugins::SessionEvent::Type::Notice);
        const bool old = std::string(error) == "bad_request";
        CHECK_EQ(ev.command, std::string(old ? "systemctl --user stop omarchy-link" : ""));
        CHECK(ev.text.find(old ? "Update Omarchy Link" : "Another phone transfer") != std::string::npos);
        CHECK(sess.wait_event(ev, 3000));
        CHECK_EQ(ev.reason, std::string("Port in use by Omarchy Link"));
    }
}

namespace {

// Starts a loopback session with the given ufw files and returns its notice
// (level "" when there was none) and the hint of the ready event.
struct FirewallAnswer {
    int port = 0;
    std::string hint, level, text, command;
};

FirewallAnswer ask_firewall(const char *bin, const std::string &rules, int port, bool enabled = true,
                            const std::string &policy = "DROP") {
    const std::string dir = private_dir("ufw");
    write_file(path_join(dir, "ufw.conf"), enabled ? "ENABLED=yes\n" : "ENABLED=no\n");
    write_file(path_join(dir, "default"), "DEFAULT_INPUT_POLICY=\"" + policy + "\"\n");
    if (rules != "unreadable")
        write_file(path_join(dir, "user.rules"), "*filter\n" + rules);
    plugins::PluginSession sess;
    plugins::SessionStartOptions opts;
    opts.bind_ip = "127.0.0.1";
    opts.port = port;
    opts.extra_env = {"FLO_PHONE_UFW_DIR=" + dir};
    std::string err;
    FirewallAnswer out;
    CHECK(sess.start(bin, "transfer", opts, err));
    plugins::SessionEvent ev;
    while (sess.wait_event(ev, out.port ? 150 : 3000)) {
        if (ev.type == plugins::SessionEvent::Type::Ready) {
            out.port = ev.port;
            out.hint = ev.ufw_hint;
        } else if (ev.type == plugins::SessionEvent::Type::Notice) {
            out.level = ev.level;
            out.text = ev.text;
            out.command = ev.command;
            break;
        } else if (ev.type == plugins::SessionEvent::Type::Closed) {
            break;
        }
    }
    sess.stop(1000);
    return out;
}

} // namespace

TEST(phone_plugin_says_when_ufw_blocks_the_port) {
    const char *bin = std::getenv("FLO_PHONE_PLUGIN");
    CHECK(bin != nullptr && *bin != '\0');
    if (!bin || !*bin)
        return;
    const std::string t = "### tuple ### ";

    // No rule for the port: a warning with the exact command.
    FirewallAnswer a = ask_firewall(bin, t + "allow tcp 22 0.0.0.0/0 any 0.0.0.0/0 in\n", -1);
    CHECK(a.port > 0);
    CHECK_EQ(a.level, std::string("warn"));
    CHECK_EQ(a.command, "sudo ufw allow " + std::to_string(a.port) + "/tcp");

    // Every rule that lets the local network in keeps it quiet. The port is
    // not known before the session starts, so the rules name ranges.
    for (const char *rule : {"allow any 1024:65535 0.0.0.0/0 any 0.0.0.0/0 in\n",
                             "allow tcp 22,1024:65535 0.0.0.0/0 any 0.0.0.0/0 in comment=61\n",
                             "limit tcp 1024:65535 127.0.0.1 any 127.0.0.0/8 in\n",
                             "allow any any 0.0.0.0/0 any 127.0.0.0/24 in\n",
                             "allow tcp 1024:65535 0.0.0.0/0 any 0.0.0.0/0 Flo - in\n"}) {
        a = ask_firewall(bin, t + rule, -1);
        CHECK(a.port > 0);
        CHECK_EQ(a.level, std::string());
        CHECK(a.hint.find("ufw") == std::string::npos);
    }

    // Rules that do not help: UDP, another address, another card, outgoing.
    for (const char *rule : {"allow udp 1024:65535 0.0.0.0/0 any 0.0.0.0/0 in\n",
                             "allow tcp 1024:65535 10.0.0.9 any 0.0.0.0/0 in\n",
                             "allow tcp 1024:65535 0.0.0.0/0 any 0.0.0.0/0 in_eth7\n",
                             "allow tcp 1024:65535 0.0.0.0/0 any 0.0.0.0/0 out\n"})
        CHECK_EQ(ask_firewall(bin, t + rule, -1).level, std::string("warn"));

    // The first match decides.
    CHECK_EQ(ask_firewall(bin, t + "deny tcp any 0.0.0.0/0 any 0.0.0.0/0 in\n" + t +
                                   "allow tcp any 0.0.0.0/0 any 0.0.0.0/0 in\n", -1).level,
             std::string("warn"));

    // One phone allowed, or rules that cannot be read: no claim, only a hint.
    for (const std::string &rules : {t + "allow tcp any 0.0.0.0/0 any 127.0.0.7 in\n", std::string("unreadable")}) {
        a = ask_firewall(bin, rules, -1);
        CHECK_EQ(a.level, std::string());
        CHECK(a.hint.find("sudo ufw allow " + std::to_string(a.port) + "/tcp") != std::string::npos);
    }

    // ufw off, or a policy that lets everything in.
    CHECK_EQ(ask_firewall(bin, "", -1, false).level, std::string());
    CHECK_EQ(ask_firewall(bin, "", -1, true, "ACCEPT").level, std::string());
}

TEST(phone_plugin_keeps_its_port_and_says_when_it_is_busy) {
    const char *bin = std::getenv("FLO_PHONE_PLUGIN");
    CHECK(bin != nullptr && *bin != '\0');
    if (!bin || !*bin)
        return;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    ::inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    CHECK_EQ(::bind(fd, reinterpret_cast<struct sockaddr *>(&sa), sizeof sa), 0);
    CHECK_EQ(::listen(fd, 1), 0);
    socklen_t len = sizeof sa;
    CHECK_EQ(::getsockname(fd, reinterpret_cast<struct sockaddr *>(&sa), &len), 0);
    const int port = ntohs(sa.sin_port);

    const FirewallAnswer busy = ask_firewall(bin, "", port, false);
    CHECK_EQ(busy.port, 0); // never another port
    CHECK_EQ(busy.level, std::string("error"));
    CHECK(busy.text.find(std::to_string(port)) != std::string::npos);
    CHECK(!busy.command.empty());

    ::close(fd);
    CHECK_EQ(ask_firewall(bin, "", port, false).port, port); // "Try again"
}

TEST(phone_plugin_says_when_files_are_left_out) {
    const char *bin = std::getenv("FLO_PHONE_PLUGIN");
    CHECK(bin != nullptr && *bin != '\0');
    if (!bin || !*bin)
        return;
    const std::string dir = private_dir("phone-many");
    plugins::SessionStartOptions opts;
    for (int i = 0; i < 1100; ++i)
        opts.paths.push_back(write_file(path_join(dir, "a-file-with-a-long-name-to-fill-the-first-line-" + std::to_string(i)), "x"));
    opts.bind_ip = "127.0.0.1";
    opts.port = -1;
    plugins::PluginSession sess;
    std::string err;
    CHECK(sess.start(bin, "transfer", opts, err));
    plugins::SessionEvent ev;
    CHECK(sess.wait_event(ev, 5000));
    CHECK(ev.type == plugins::SessionEvent::Type::Ready);
    CHECK_EQ(ev.send_count, 1024);
    CHECK(sess.wait_event(ev, 3000));
    CHECK(ev.type == plugins::SessionEvent::Type::Notice && ev.text.rfind("Only 1024 files", 0) == 0);
}
