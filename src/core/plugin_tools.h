// What plugins add to files: tools in the Share menu and under Plugins
// (send to a device, convert, checksums...), marks on a folder's items and
// text for the preview. Declared in the manifest, so menus read files and
// start nothing:
//
//   "tools": [{"id", "label", "icon", "menu": "share|tools",
//              "types": ["image/*", "dir", "file", ".ext", "whole name", "*"],
//              "min", "max",
//              "folder": true,            // also on the open folder
//              "ancestor": ".git",        // only inside such a tree
//              "inside_mount": true,      // only inside the plugin's mounts
//              "pick": "Looking for devices…", // ask `targets` first
//              "choices": [{"id", "label"}],   // a fixed submenu
//              "message", "submit", "fields"}] // a form first
//   "emblems": {"ancestor": ".git"}, "preview": ["torrent"]
//
//   <entry> targets <tool>  -> {"targets": [{"id", "label", "detail"}], "empty": why}
//   <entry> run <tool>      -> NDJSON: {"event":"progress","text","fraction"},
//                              {"event":"done","message","select","open_path","copy","report":{"title","text"}},
//                              {"event":"error","error"}
//   <entry> emblems         -> {"emblems": {name: "modified|added|new|conflict|ignored|ok"}}
//   <entry> preview         -> {"text"}
//
// All read one line of JSON on stdin: {"paths", "folder", "target", "fields"}.
// A run ends when its stdin closes ({"cmd":"stop"}, or Flo gone).
#pragma once

#include "core/event_queue.h"
#include "core/plugins.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace flo::plugins {

struct InstalledTool {
    PluginInfo plugin;
    PluginTool tool;
};

// Every tool of the plugins that are installed and on. Remembered until a
// plugin is installed, removed or switched.
const std::vector<InstalledTool> &installed_tools();
// The plugins that are installed and on, remembered the same way.
const std::vector<PluginInfo> &active_plugins();
// Forgets both (for a plugin changed in place).
void forget_active_plugins();

struct ToolItem {
    std::string path, mime;
    bool is_dir = false;
};
// Whether a tool is offered for `items` (none: the open folder itself).
bool tool_applies(const InstalledTool &t, const std::vector<ToolItem> &items, const std::string &folder,
                  const std::vector<PluginMount> &mounts);

// The JSON line a tool gets. `fields_json` is an object ("" for none).
std::string tool_request(const std::vector<std::string> &paths, const std::string &folder,
                         const std::string &target = {}, const std::string &fields_json = {});

struct TargetList {
    std::vector<PluginChoice> targets;
    std::string empty; // what to do when there is none
    std::string error;
};
TargetList query_targets(const PluginInfo &plugin, const std::string &tool, const std::string &request,
                         const CancelToken *cancel = nullptr);

struct JobResult {
    bool ok = false, cancelled = false;
    std::string message, error, select, open_path, copy;
    std::string report_title, report_text, report_copy; // what the report's Copy takes
};
// Runs a tool to its end (blocking: call off the UI thread, from a thread
// that lives as long as the job). `progress` is called on that thread, with
// a fraction from 0 to 1, or -1 when unknown.
JobResult run_tool(const PluginInfo &plugin, const std::string &tool, const std::string &request,
                   const CancelToken &cancel, const std::function<void(const std::string &, double)> &progress);

// Marks for the items of `folder`, by name; empty when no plugin has any.
std::map<std::string, std::string> query_emblems(const std::string &folder);
bool has_emblems(const std::string &folder); // reads no plugin

// Text for the preview of a file no viewer here knows, "" for none.
bool has_preview(const std::string &path);
std::string preview_text(const std::string &path);

// `folder` or one above it holds `name`.
bool has_ancestor(const std::string &folder, const std::string &name);

} // namespace flo::plugins
