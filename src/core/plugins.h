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

#include "core/event_queue.h"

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

struct PluginChoice {
    std::string id, label, detail;
};

// Something a plugin does to files (see core/plugin_tools.h).
struct PluginTool {
    std::string id, label, icon;
    bool share = false;             // in the Share menu; otherwise under Plugins
    std::vector<std::string> types; // "*", "file", "dir", ".ext", "type/*", "type/sub"
    int min = 1, max = 0;           // items; 0: no limit
    bool folder = false;            // also for the open folder, nothing selected
    std::string ancestor;           // only inside a tree that holds this name
    bool inside_mount = false;      // only inside the plugin's own mounts
    std::string pick;               // asks for a target first, saying this meanwhile
    std::vector<PluginChoice> choices;
    PluginAction form; // fields, message, submit, danger
    bool asks = false; // shows `form` first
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
    bool beta = false;   // official, and not marked as tested yet (core/plugin_catalog.h)
    bool offered = true; // shown and installable: distribution packages leave out the betas
    bool arch_specific = true;
    bool has_mounts = true;
    std::string group;            // "cloud", "share", "device" or "tool"
    bool resume = false;          // `<entry> resume` when Flo starts
    std::string emblems_ancestor; // marks items inside such trees
    std::vector<std::string> preview; // extensions it gives preview text for
    std::vector<PluginSessionDecl> sessions;
    std::vector<PluginTool> tools;
    // Official, installed, and older than this Flo.
    bool outdated() const;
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
    bool has_next = false; // a second step to ask at once (a code, a choice)
    PluginAction next;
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
unsigned switched_off_turn(); // grows with every change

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

// Installs an official plugin by id from GitHub Releases (this Flo's own
// release when version is empty, or else the latest), OR installs directly from a local .tar.gz archive path.
// With fixed_plugins() it is always the one of this Flo's version.
// Overridable via FLO_PLUGIN_REPO (default "avillagran/flo") or
// FLO_PLUGIN_BASE_URL (for tests / mirrors).
bool install_plugin(const std::string &id_or_archive, const std::string &version,
                    std::string &error, std::string *installed_id = nullptr);

// Brings official plugins older than this Flo up to it, keeping their setup.
// Returns how many changed; the ones that could not stay as they were.
int update_plugins();

// Runs `<entry> resume` for the plugins that ask for it: what was connected
// when the computer was turned off is connected again. Blocking.
void resume_plugins();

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
                        const std::string &payload_json, int timeout_ms = 60000,
                        const CancelToken *cancel = nullptr);

// Builds a JSON object combining `base_payload_json` (if valid object) with
// string and boolean field values.
std::string build_action_payload(const std::string &base_payload_json,
                                 const std::vector<std::pair<std::string, std::string>> &str_fields,
                                 const std::vector<std::pair<std::string, bool>> &bool_fields = {});

} // namespace flo::plugins
