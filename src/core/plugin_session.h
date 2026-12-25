// Generic streaming session host for long-lived interactive plugins
// (e.g. Phone transfer). Speaks newline-delimited JSON (NDJSON) over a
// socketpair (stdin/stdout of the child process). Zero FLTK dependencies so
// flo-core and flo-tests stay headless.
#pragma once

#include "core/plugins.h"
#include "core/process.h"

#include <cstdint>
#include <string>
#include <vector>

namespace flo::plugins {

struct SessionTheme {
    std::string bg;
    std::string fg;
    std::string muted;
    std::string accent;
    std::string card;
    std::string error;
};

struct SessionStartOptions {
    std::vector<std::string> paths; // selected files/folders to send (may be empty)
    std::string dest;               // pinned destination folder for incoming uploads (empty = receive disabled)
    std::string dest_reason;        // why receiving is disabled (optional)
    std::string bind_ip;            // empty = auto-detect LAN IP
    int port = 0;                   // 0 = plugin default (e.g. 8420), -1 = ephemeral (tests)
    SessionTheme theme;
    std::vector<std::string> extra_env;
};

struct SessionInterface {
    std::string name; // e.g. "Wi-Fi", "Ethernet", "Tailscale"
    std::string ip;
    std::string kind; // "lan" | "tailscale" | "other"
};

struct SessionEvent {
    enum class Type {
        Unknown,
        Ready,
        Connected,
        Progress,
        Saved,
        Text,
        Notice,
        Closed,
    };

    Type type = Type::Unknown;
    // Ready
    std::string mode; // "qr" | "omarchy-link"
    std::string url;
    std::vector<std::string> qr; // rows of '0'/'1'
    std::vector<SessionInterface> interfaces;
    std::string active_ip;
    int port = 0;
    int expires_s = 0;
    std::string peer_name;
    bool ufw_active = false;
    std::string ufw_hint;
    int send_count = 0;
    uint64_t send_bytes = 0;
    bool can_receive = false;

    // Connected
    std::string peer_ip;
    std::string user_agent;

    // Progress
    std::string transfer_id;
    std::string name;
    std::string direction; // "send" | "receive"
    uint64_t bytes = 0;
    uint64_t total = 0;
    bool done = false;
    std::string error;

    // Saved
    std::string saved_path;

    // Text / Notice / Closed
    std::string level; // "info" | "warn" | "error"
    std::string command; // what the user can run to solve it; shown, never run
    std::string text;
    std::string reason;
};

// Parses one NDJSON line emitted by a plugin session. Returns false on
// malformed JSON or non-object payload.
bool parse_session_event(const std::string &line, SessionEvent &out);

class PluginSession {
public:
    PluginSession() = default;
    ~PluginSession();

    PluginSession(const PluginSession &) = delete;
    PluginSession &operator=(const PluginSession &) = delete;

    // Starts `<entry_path> session <session_id>` and writes the v1 init payload.
    // Call from a long-lived thread (e.g. main UI thread) so PR_SET_PDEATHSIG
    // tracks the Flo process cleanly.
    bool start(const std::string &entry_path, const std::string &session_id,
               const SessionStartOptions &opts, std::string &error);

    bool running() const { return child_.pid > 0; }
    int fd() const { return child_.from_child; }

    // Sends a JSON command line to the child (e.g. switch interface).
    bool send_bind(const std::string &ip);

    // Non-blocking drain of any readable NDJSON events from the child.
    // Sets `eof` to true when the child closes stdout.
    bool drain_events(std::vector<SessionEvent> &out, bool &eof);

    // Blocking helper for tests: waits up to `timeout_ms` for at least one
    // parsed event (or EOF).
    bool wait_event(SessionEvent &out, int timeout_ms);

    // Gracefully requests stop via {"cmd":"stop"} + stdin EOF, waits up to
    // `grace_ms` for clean exit, then falls back to SIGKILL of the child group.
    void stop(int grace_ms = 2000);

private:
    static constexpr std::size_t kMaxLineBytes = 64u << 10;

    void consume_buffer(std::vector<SessionEvent> &out);

    PipeChild child_;
    std::string buf_;
    std::vector<SessionEvent> pending_;
    bool discard_oversized_ = false;
    bool eof_ = false;
};

} // namespace flo::plugins
