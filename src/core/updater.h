// Release update check and verified atomic self-update for Flo.
// Uses curl + sha256sum/shasum + tar in child processes (no extra libraries).
#pragma once

#include <cstdint>
#include <string>

namespace flo::updater {

constexpr const char *kDefaultRepo = "avillagran/flo";
constexpr int64_t kCheckIntervalSec = 6 * 3600;

struct UpdateInfo {
    std::string current_version;
    std::string latest_version; // without leading 'v', e.g. "0.0.4"
    std::string tag;            // with leading 'v', e.g. "v0.0.4"
    std::string release_url;
    bool available = false;
    bool can_self_update = true;
    std::string self_update_reason;
};

struct State {
    int64_t last_check = 0;
    std::string latest_tag;
    std::string dismissed_tag;
};

// Strips whitespace and any leading 'v'/'V'.
std::string normalize_version(const std::string &tag);

// True when `tag` is a safe release tag such as "v0.0.4" or "0.0.4-rc1".
bool valid_tag(const std::string &tag);

// True when the checksum file at `sha_path` names `filename` and holds the
// SHA-256 of the file at `path`; otherwise false, with why.
bool check_sha256(const std::string &path, const std::string &sha_path, const std::string &filename,
                  std::string &error);

// Compares semantic version strings (ignoring any leading 'v').
// Returns -1 if a < b, 0 if equal, +1 if a > b.
int compare_versions(const std::string &a, const std::string &b);

// Extracts the release tag from a GitHub redirect URL (.../releases/tag/<tag>).
std::string parse_tag_from_redirect_url(const std::string &url);

// The tag of the latest release; "" with `error` set when unknown. Uses
// the network: never on the UI thread.
std::string fetch_latest_tag(const std::string &repo, std::string &error);

std::string host_os();
std::string host_arch();
std::string release_asset_name(const std::string &version, const std::string &os = host_os(),
                               const std::string &arch = host_arch());

// If `exe_path` points inside a macOS .app bundle (.../Flo.app/Contents/MacOS/flo),
// returns the .app bundle path; otherwise "".
std::string macos_app_bundle_for(const std::string &exe_path);

// Compile-time toggle: false when built with -DFLO_SELF_UPDATE=OFF (distro packages).
constexpr bool self_update_enabled() {
#if defined(FLO_DISABLE_SELF_UPDATE)
    return false;
#else
    return true;
#endif
}

// Checks whether this Flo installation can be replaced by the current user.
// Returns false with a user-facing explanation for system/root-managed installs.
bool can_self_update(const std::string &exe_path, std::string &reason);

// Persisted state under $XDG_STATE_HOME/flo/update-check.json.
std::string state_path();
State load_state(const std::string &path = state_path());
bool save_state(const State &s, const std::string &path = state_path());
void dismiss_tag(const std::string &tag, const std::string &path = state_path());
bool should_auto_check(const State &s, int64_t now_epoch, int64_t interval_sec = kCheckIntervalSec);

// Checks GitHub Releases (throttled unless `force` is true). Blocking: call off the UI thread.
bool check_for_update(UpdateInfo &out, std::string &error, bool force = false,
                      const std::string &current_ver = FLO_VERSION, const std::string &exe_path = {});

// Downloads, SHA-256 verifies, extracts, and atomically installs `tag` over `exe_path`.
// Blocking: call off the UI thread.
bool install_update(const std::string &tag, const std::string &exe_path, std::string &error);

} // namespace flo::updater
