// Slim theme-aware banner shown below the tab strip when a newer Flo release
// is available, while downloading/verifying it, or when ready to restart.
#pragma once

#include "core/updater.h"

#include <FL/Fl_Group.H>

#include <functional>
#include <string>

namespace fo {
class Button;
class IconButton;
} // namespace fo

namespace flo::ui {

enum class UpdateStatus { Hidden, Available, Downloading, Ready, Error };

struct UpdateBannerState {
    UpdateStatus status = UpdateStatus::Hidden;
    updater::UpdateInfo info;
    std::string error;
};

class UpdateBar : public Fl_Group {
public:
    static constexpr int kHeight = 36;

    UpdateBar(int x, int y, int w, int h);
    ~UpdateBar() override;

    void sync(const UpdateBannerState &state);
    void relabel();
    void on_action(std::function<void()> fn) { on_action_ = std::move(fn); }
    void on_dismiss(std::function<void()> fn) { on_dismiss_ = std::move(fn); }

    void resize(int x, int y, int w, int h) override;
    void draw() override;

private:
    static void spin_tick(void *data);
    void layout_children();
    void update_spinner();

    UpdateBannerState state_;
    fo::Button *action_btn_ = nullptr;
    fo::IconButton *dismiss_btn_ = nullptr;
    std::function<void()> on_action_, on_dismiss_;
    bool spinning_ = false;
    int phase_ = 0;
};

} // namespace flo::ui
