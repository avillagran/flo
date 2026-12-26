// External plugins installed in $XDG_DATA_HOME/flo/plugins/<id>/.
//
// Plugins are separate executables downloaded on demand from Flo's GitHub
// Releases so optional features (Apple Time Capsule SMB1, Google Drive sync)
// add zero dependencies and near-zero bytes to the flo binary itself.
//
// Protocol (JSON on stdout; action payloads on stdin so secrets stay off argv):
//   <entry> status              -> {"summary", "dependency_missing", "mounts", "items", "actions"}
//   <entry> action <action_id>  -> {"ok", "message", "error", "open_path"}
//   <entry> session <sess_id>   -> NDJSON events over stdout; commands/EOF on stdin
//   <entry> disable             -> {"ok", "error"}: switched off; disconnect and stop timers, keep the setup
//   <entry> enable              -> switched on again; bring them back
//   <entry> cleanup             -> best-effort unmount / timer cleanup before removal
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace flo::plugins {

struct PluginField {
    std::string name;
    std::string label;
    std::string initial;
    bool secret = false;
    bool is_bool = false;
    bool initial_bool = false;
};

struct PluginAction {
    std::string id;
    std::string label;
    std::string title;
    std::string message;
    std::string submit;
    std::string payload_json; // JSON object string merged with form fields
    bool primary = false;
    bool danger = false;
    int timeout_ms = 60000;
    std::vector<PluginField> fields;
};

struct PluginMount {
    std::string plugin_id;
    std::string id;
    std::string label;
    std::string path;
    std::string icon;
    std::string disconnect_action;
    std::string disconnect_payload; // JSON object string

    bool operator==(const PluginMount &o) const {
        return plugin_id == o.plugin_id && id == o.id && label == o.label && path == o.path &&
               icon == o.icon && disconnect_action == o.disconnect_action &&
               disconnect_payload == o.disconnect_payload;
    }
};

struct PluginItem {
    std::string title;
    std::string detail;
    std::string open_path;
    std::string icon;
    std::vector<PluginAction> actions;
};

struct PluginStatus {
    bool ok = false;
    std::string error;
    std::string summary;
    std::string dependency_missing;
    std::vector<PluginMount> mounts;
    std::vector<PluginItem> items;
    std::vector<PluginAction> actions;
};

struct PluginSessionDecl {
    std::string id;
    std::string label;      // short label for Share submenu (e.g. "Phone…")
    std::string menu_label; // full label for Actions / Command Palette (e.g. "Phone transfer…")
    std::string on;         // "selection", "folder", or "both"
    std::string icon;
    int protocol = 1;
};

struct PluginInfo {
    std::string id;
    std::string name;
    std::string description;
    std::string icon;
    std::string version;
    std::string install_dir;
    std::string entry_path;
    bool installed = false;
    bool enabled = true; // not in switched_off()
    bool official = false;
    bool arch_specific = true;
    bool has_mounts = true;
    std::vector<PluginSessionDecl> sessions;
};

struct InstalledSession {
    PluginInfo plugin;
    PluginSessionDecl session;
};

struct ActionResult {
    bool ok = false;
    std::string message;
    std::string error;
    std::string open_path;
};

// Base directory: $XDG_DATA_HOME/flo/plugins
std::string plugins_dir();

// Target architecture name used in release tarballs ("x86_64" or "aarch64").
std::string host_arch();

// Validates a plugin id ([a-z0-9][a-z0-9_-]*, <= 64 chars).
bool valid_plugin_id(const std::string &id);

// The plugins switched off in the settings: installed, but nothing of theirs
// shows or runs. Set by the app when it starts and on every change; any
// thread may ask.
void set_switched_off(std::vector<std::string> ids);
bool switched_off(const std::string &id);

// Tells a plugin it was switched on or off (`<entry> enable|disable`): off
// disconnects its mounts and stops its timers, on brings them back. Plugins
// that don't know "disable" get `cleanup`. False, with why, when the plugin
// can't stop now (files in use or still uploading); it then stays on.
bool switch_plugin(const PluginInfo &plugin, bool on, std::string &error);

// Fast check: true if at least one plugin manifest exists on disk.
bool has_installed_plugins();

// Lists official plugins merged with any installed plugins (official first).
std::vector<PluginInfo> list_plugins();

// Finds one plugin by id (installed or official catalog).
bool find_plugin(const std::string &id, PluginInfo &out);

// Installs an official plugin by id from GitHub Releases (latest if version
// is empty), OR installs directly from a local .tar.gz archive path.
// Overridable via FLO_PLUGIN_REPO (default "avillagran/flo") or
// FLO_PLUGIN_BASE_URL (for tests / mirrors).
bool install_plugin(const std::string &id_or_archive, const std::string &version,
                    std::string &error, std::string *installed_id = nullptr);

// Runs best-effort `<entry> cleanup` and removes the plugin directory.
bool remove_plugin(const std::string &id, std::string &error);

// Runs `<entry> status` and parses the returned JSON.
PluginStatus query_status(const PluginInfo &plugin, int timeout_ms = 10000, bool mounts_only = false);

// Lists all supported (protocol == 1) interactive sessions declared in
// installed plugin manifests. Reads manifests only (spawns no processes).
std::vector<InstalledSession> installed_sessions();

// Queries all installed plugins for active mounts (fast no-op if none installed).
std::vector<PluginMount> query_all_mounts();

// Runs `<entry> action <action_id>` with `payload_json` written to stdin.
ActionResult run_action(const PluginInfo &plugin, const std::string &action_id,
                        const std::string &payload_json, int timeout_ms = 60000);

// Builds a JSON object combining `base_payload_json` (if valid object) with
// string and boolean field values.
std::string build_action_payload(const std::string &base_payload_json,
                                 const std::vector<std::pair<std::string, std::string>> &str_fields,
                                 const std::vector<std::pair<std::string, bool>> &bool_fields = {});

} // namespace flo::plugins
