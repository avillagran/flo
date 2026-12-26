#include "core/plugin_session.h"

#include "core/json.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace flo::plugins {

namespace {

uint64_t json_u64(const json::Value &v) {
    if (v.type != json::Value::Number || v.number <= 0.0)
        return 0;
    return static_cast<uint64_t>(v.number);
}

int json_int(const json::Value &v) {
    if (v.type != json::Value::Number)
        return 0;
    return static_cast<int>(v.number);
}

std::string build_init_payload(const SessionStartOptions &opts) {
    std::string s = "{\"v\":1,\"paths\":[";
    for (std::size_t i = 0; i < opts.paths.size(); ++i) {
        if (i)
            s += ',';
        s += json::quote(opts.paths[i]);
    }
    s += "],\"dest\":" + json::quote(opts.dest);
    if (!opts.dest_reason.empty())
        s += ",\"dest_reason\":" + json::quote(opts.dest_reason);
    if (!opts.bind_ip.empty())
        s += ",\"bind\":" + json::quote(opts.bind_ip);
    else
        s += ",\"bind\":null";
    if (opts.port > 0)
        s += ",\"port\":" + std::to_string(opts.port);
    else if (opts.port < 0)
        s += ",\"port\":0";
    else
        s += ",\"port\":null";

    s += ",\"theme\":{";
    s += "\"bg\":" + json::quote(opts.theme.bg);
    s += ",\"fg\":" + json::quote(opts.theme.fg);
    s += ",\"muted\":" + json::quote(opts.theme.muted);
    s += ",\"accent\":" + json::quote(opts.theme.accent);
    s += ",\"card\":" + json::quote(opts.theme.card);
    s += ",\"error\":" + json::quote(opts.theme.error);
    s += "}}\n";
    return s;
}

} // namespace

bool parse_session_event(const std::string &line, SessionEvent &out) {
    out = SessionEvent{};
    json::Value root;
    if (!json::parse(line, root) || !root.is_object())
        return false;
    const std::string ev = root["event"].str();
    if (ev == "ready") {
        out.type = SessionEvent::Type::Ready;
        out.mode = root["mode"].str();
        if (out.mode.empty())
            out.mode = "qr";
        out.url = root["url"].str();
        out.active_ip = root["active_ip"].str();
        out.port = json_int(root["port"]);
        out.expires_s = json_int(root["expires_s"]);
        out.peer_name = root["peer_name"].str();
        out.ufw_active = root["ufw_active"].truthy();
        out.ufw_hint = root["ufw_hint"].str();
        out.send_count = json_int(root["send_count"]);
        out.send_bytes = json_u64(root["send_bytes"]);
        out.can_receive = root["can_receive"].truthy();
        const json::Value &qr = root["qr"];
        if (qr.is_array()) {
            out.qr.reserve(qr.array.size());
            for (const auto &row : qr.array) {
                if (row.type == json::Value::String)
                    out.qr.push_back(row.string);
            }
        }
        const json::Value &ifaces = root["interfaces"];
        if (ifaces.is_array()) {
            for (const auto &iv : ifaces.array) {
                if (!iv.is_object())
                    continue;
                SessionInterface si;
                si.name = iv["name"].str();
                si.ip = iv["ip"].str();
                si.kind = iv["kind"].str();
                if (!si.ip.empty()) {
                    if (si.name.empty())
                        si.name = si.ip;
                    out.interfaces.push_back(std::move(si));
                }
            }
        }
        return true;
    }
    if (ev == "connected") {
        out.type = SessionEvent::Type::Connected;
        out.peer_ip = root["peer_ip"].str();
        out.user_agent = root["user_agent"].str();
        return true;
    }
    if (ev == "progress") {
        out.type = SessionEvent::Type::Progress;
        out.transfer_id = root["id"].str();
        out.name = root["name"].str();
        out.direction = root["direction"].str();
        out.bytes = json_u64(root["bytes"]);
        out.total = json_u64(root["total"]);
        out.done = root["done"].truthy();
        out.error = root["error"].str();
        return true;
    }
    if (ev == "saved") {
        out.type = SessionEvent::Type::Saved;
        out.saved_path = root["path"].str();
        out.name = root["name"].str();
        out.bytes = json_u64(root["bytes"]);
        return true;
    }
    if (ev == "text") {
        out.type = SessionEvent::Type::Text;
        out.text = root["text"].str();
        return true;
    }
    if (ev == "notice") {
        out.type = SessionEvent::Type::Notice;
        out.level = root["level"].str();
        if (out.level.empty())
            out.level = "info";
        out.text = root["text"].str();
        out.command = root["command"].str();
        return true;
    }
    if (ev == "closed") {
        out.type = SessionEvent::Type::Closed;
        out.reason = root["reason"].str();
        return true;
    }
    out.type = SessionEvent::Type::Unknown;
    return true;
}

PluginSession::~PluginSession() { stop(1000); }

bool PluginSession::start(const std::string &entry_path, const std::string &session_id,
                          const SessionStartOptions &opts, std::string &error) {
    error.clear();
    stop(500);
    buf_.clear();
    pending_.clear();
    discard_oversized_ = false;
    eof_ = false;

    if (entry_path.empty() || session_id.empty()) {
        error = "Invalid plugin session entry or id";
        return false;
    }
    ProcessLimits lim;
    lim.no_core = true;
    if (!spawn_pipe_child({entry_path, "session", session_id}, lim, child_, opts.extra_env)) {
        error = "Could not start plugin session process";
        return false;
    }
    const std::string init = build_init_payload(opts);
    if (!write_to_child(child_, init)) {
        kill_pipe_child(child_);
        error = "Could not send session configuration to plugin";
        return false;
    }
    // Only now: a long selection doesn't fit in the socket at once.
    const int flags = ::fcntl(child_.from_child, F_GETFL, 0);
    if (flags >= 0)
        ::fcntl(child_.from_child, F_SETFL, flags | O_NONBLOCK);
    return true;
}

bool PluginSession::send_bind(const std::string &ip) {
    if (child_.pid <= 0 || child_.to_child < 0 || ip.empty())
        return false;
    const std::string cmd = "{\"cmd\":\"bind\",\"ip\":" + json::quote(ip) + "}\n";
    return write_to_child(child_, cmd);
}

void PluginSession::consume_buffer(std::vector<SessionEvent> &out) {
    while (true) {
        const std::size_t nl = buf_.find('\n');
        if (nl == std::string::npos) {
            if (buf_.size() > kMaxLineBytes) {
                buf_.clear();
                discard_oversized_ = true;
            }
            break;
        }
        std::string line = buf_.substr(0, nl);
        buf_.erase(0, nl + 1);
        if (discard_oversized_) {
            discard_oversized_ = false;
            continue;
        }
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line.size() > kMaxLineBytes)
            continue;
        SessionEvent ev;
        if (parse_session_event(line, ev) && ev.type != SessionEvent::Type::Unknown)
            out.push_back(std::move(ev));
    }
}

bool PluginSession::drain_events(std::vector<SessionEvent> &out, bool &eof) {
    eof = eof_;
    if (!pending_.empty()) {
        for (auto &ev : pending_)
            out.push_back(std::move(ev));
        pending_.clear();
    }
    if (child_.from_child < 0 || eof_)
        return !out.empty();

    char chunk[4096];
    for (;;) {
        const ssize_t n = ::read(child_.from_child, chunk, sizeof chunk);
        if (n > 0) {
            if (discard_oversized_) {
                const void *nl = std::memchr(chunk, '\n', static_cast<std::size_t>(n));
                if (nl) {
                    const char *after = static_cast<const char *>(nl) + 1;
                    const std::size_t rem = static_cast<std::size_t>((chunk + n) - after);
                    discard_oversized_ = false;
                    buf_.append(after, rem);
                    consume_buffer(out);
                }
            } else {
                buf_.append(chunk, static_cast<std::size_t>(n));
                consume_buffer(out);
            }
            continue;
        }
        if (n == 0) {
            eof_ = true;
            eof = true;
            // Flush any trailing line without newline.
            if (!discard_oversized_ && !buf_.empty() && buf_.size() <= kMaxLineBytes) {
                SessionEvent ev;
                if (parse_session_event(buf_, ev) && ev.type != SessionEvent::Type::Unknown)
                    out.push_back(std::move(ev));
            }
            buf_.clear();
            break;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            break;
        eof_ = true;
        eof = true;
        break;
    }
    return !out.empty();
}

bool PluginSession::wait_event(SessionEvent &out, int timeout_ms) {
    if (!pending_.empty()) {
        out = std::move(pending_.front());
        pending_.erase(pending_.begin());
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        std::vector<SessionEvent> batch;
        bool eof = false;
        drain_events(batch, eof);
        if (!batch.empty()) {
            out = std::move(batch.front());
            for (std::size_t i = 1; i < batch.size(); ++i)
                pending_.push_back(std::move(batch[i]));
            return true;
        }
        if (eof || child_.from_child < 0)
            return false;
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        const int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        pollfd pfd{};
        pfd.fd = child_.from_child;
        pfd.events = POLLIN | POLLHUP;
        const int rc = ::poll(&pfd, 1, rem > 0 ? rem : 1);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc <= 0)
            return false;
    }
}

void PluginSession::stop(int grace_ms) {
    if (child_.pid <= 0) {
        if (child_.to_child >= 0)
            ::close(child_.to_child);
        if (child_.from_child >= 0 && child_.from_child != child_.to_child)
            ::close(child_.from_child);
        child_ = PipeChild{};
        return;
    }
    // 1. Ask cleanly via JSON command + half-close write side (stdin EOF).
    if (child_.to_child >= 0) {
        write_to_child(child_, "{\"cmd\":\"stop\"}\n");
        ::shutdown(child_.to_child, SHUT_WR);
    }
    // 2. Wait up to grace_ms for graceful cleanup and exit.
    bool reaped = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(grace_ms > 0 ? grace_ms : 0);
    for (;;) {
        int status = 0;
        const pid_t r = ::waitpid(child_.pid, &status, WNOHANG);
        if (r == child_.pid || (r < 0 && errno == ECHILD)) {
            reaped = true;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline)
            break;
        ::usleep(15000);
    }
    if (reaped) {
        if (child_.to_child >= 0)
            ::close(child_.to_child);
        if (child_.from_child >= 0 && child_.from_child != child_.to_child)
            ::close(child_.from_child);
        child_ = PipeChild{};
    } else {
        kill_pipe_child(child_);
    }
}

} // namespace flo::plugins
