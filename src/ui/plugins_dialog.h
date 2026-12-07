// Modal dialog for managing Flo's downloadable plugins (Preferences -> Plugins...).
// Lists official and installed plugins, installs/removes them from GitHub
// Releases, displays active mounts and sync rules, and opens dynamic action
// forms declared by each plugin.
#pragma once

#include "core/plugins.h"
#include "fltk-omarchy/window.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace fo {
class Button;
}

namespace flo::ui {

class PluginsDialog : public fo::Layer {
public:
    static PluginsDialog *open(fo::Window *win, std::function<void(const std::string &)> open_path,
                               const std::string &select_id = {});

    void draw() override;
    int handle(int event) override;
    void relayout() override;

protected:
    void closing() override;

private:
    struct HitPill {
        int x = 0, y = 0, w = 0, h = 0;
        std::string label;
        bool danger = false;
        std::function<void()> on_click;
    };

    PluginsDialog() = default;
    void reload_all(const std::string &select_id = {});
    void rebuild_buttons();
    void start_install(const plugins::PluginInfo &p);
    void start_remove(const plugins::PluginInfo &p);
    void trigger_action(const plugins::PluginInfo &p, const plugins::PluginAction &act);
    void exec_action(const plugins::PluginInfo &p, const plugins::PluginAction &act,
                     const std::string &payload_json);
    void set_busy(const std::string &text);
    static void spin(void *data);
    bool spinning_ = false;
    const plugins::PluginInfo *selected_plugin() const;
    const plugins::PluginStatus *selected_status() const;

    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    std::function<void(const std::string &)> open_path_;
    std::vector<plugins::PluginInfo> plugins_;
    std::vector<plugins::PluginStatus> statuses_;
    int sel_ = 0;
    int hover_plugin_ = -1;
    int hover_pill_ = -1;
    std::string busy_;
    std::string error_;
    std::vector<HitPill> pills_;

    std::vector<fo::Button *> action_btns_;
    fo::Button *remove_btn_ = nullptr;
    fo::Button *refresh_btn_ = nullptr;
    fo::Button *close_btn_ = nullptr;

    int cx_ = 0, cy_ = 0, cw_ = 0, ch_ = 0;
    int list_y_ = 0, list_h_ = 0;
    int detail_y_ = 0, detail_h_ = 0;
};

} // namespace flo::ui
