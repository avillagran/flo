// Modal dialog hosting a long-lived interactive plugin session (e.g. Phone
// transfer). Draws the QR module matrix sent by the plugin, shows the URL,
// network switcher (Wi-Fi / Tailscale), live transfer progress, received text,
// and stops the child process cleanly when closed.
#pragma once

#include "core/plugin_session.h"
#include "fltk-omarchy/window.h"

#include <functional>
#include <string>
#include <vector>

namespace fo {
class Button;
}

namespace flo::ui {

class PluginSessionDialog : public fo::Layer {
public:
    static PluginSessionDialog *open(fo::Window *win, const plugins::PluginInfo &plugin,
                                     const plugins::PluginSessionDecl &decl,
                                     const std::vector<std::string> &paths, const std::string &dest_folder,
                                     std::function<void(const std::string &)> on_saved);

    ~PluginSessionDialog() override;
    // Closes the open session of that plugin (it was switched off).
    static void close_for(const std::string &plugin_id);

    void draw() override;
    int handle(int event) override;
    void relayout() override;

protected:
    void closing() override;

private:
    void end_session();
    struct TransferRow {
        std::string id;
        std::string name;
        std::string direction;
        uint64_t bytes = 0;
        uint64_t total = 0;
        bool done = false;
        std::string error;
    };

    struct HitPill {
        int x = 0, y = 0, w = 0, h = 0;
        std::string label;
        bool active = false;
        std::function<void()> on_click;
    };

    PluginSessionDialog() = default;
    static void on_fd(FL_SOCKET fd, void *data);
    static void on_connect_nudge(void *data);
    void start_session();
    void handle_events();
    void apply_event(const plugins::SessionEvent &ev);
    void request_close();
    bool has_active_transfer() const;
    void update_buttons();
    bool failed_to_start() const { return ended_ && !ready_; }
    bool shows_qr() const { return mode_ == "qr" && !failed_to_start(); }
    std::string hint_text() const;

    plugins::PluginInfo plugin_;
    plugins::PluginSessionDecl decl_;
    plugins::PluginSession session_;
    std::function<void(const std::string &)> on_saved_;
    int watched_fd_ = -1;

    std::string dest_folder_;
    std::string dest_reason_;
    std::vector<std::string> send_paths_;

    bool ready_ = false;
    bool ended_ = false;
    bool show_nudge_ = false;
    std::string mode_ = "qr";
    std::string url_;
    std::vector<std::string> qr_;
    std::vector<plugins::SessionInterface> interfaces_;
    std::string active_ip_;
    int port_ = 8420;
    std::string peer_name_;
    bool ufw_active_ = false;
    std::string ufw_hint_;
    int send_count_ = 0;
    uint64_t send_bytes_ = 0;
    bool can_receive_ = false;

    std::string connected_peer_;
    std::string notice_level_;
    std::string notice_text_;
    std::string notice_command_;
    std::vector<std::string> hint_lines_; // the notice or the nudge, wrapped
    int hint_y_ = 0;
    std::string received_text_;
    std::vector<TransferRow> transfers_;
    std::vector<HitPill> pills_;
    int hover_pill_ = -1;

    fo::Button *copy_url_btn_ = nullptr;
    fo::Button *copy_text_btn_ = nullptr;
    fo::Button *copy_command_btn_ = nullptr;
    fo::Button *retry_btn_ = nullptr;
    fo::Button *stop_btn_ = nullptr;

    int cx_ = 0, cy_ = 0, cw_ = 0, ch_ = 0;
};

} // namespace flo::ui
