#include "core/plugins.h"

#include "core/fsutil.h"
#include "core/json.h"
#include "core/plugin_catalog.h"
#include "core/process.h"
#include "core/trash.h"
#include "core/updater.h"
#include "core/xdg.h"
#include "platform/platform.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <thread>
#include <sys/stat.h>
#include <unistd.h>

namespace flo::plugins {

namespace {

std::string trim(const std::string &s) {
    std::size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

// Deletes one plugin's folder, or a staging one: only what is directly
// inside plugins_dir(), with the trash module's deletion (never through
// links, never onto something mounted inside).
bool remove_tree(const std::string &path) {
    const std::string name = path_basename(path);
    if (name.empty() || name == "." || name == ".." || path != path_join(plugins_dir(), name))
        return false;
    std::string error;
    return !exists_nofollow(path) || trash::delete_direct(path, true, error);
}

bool safe_rel_name(const std::string &rel) {
    if (rel.empty() || rel[0] == '/')
        return false;
    if (rel.find("..") != std::string::npos)
        return false;
    return true;
}

PluginAction parse_action(const json::Value &v);

int json_int(const json::Value &v, int fallback) {
    return v.type == json::Value::Number && v.number >= 0 && v.number < 1e6 ? int(v.number) : fallback;
}

bool parse_tool(const json::Value &v, const PluginInfo &plugin, PluginTool &t) {
    t.id = v["id"].str();
    t.label = v["label"].str();
    if (!valid_plugin_id(t.id) || t.label.empty())
        return false;
    t.icon = v["icon"].str().empty() ? plugin.icon : v["icon"].str();
    t.share = v["menu"].str() == "share";
    if (v["types"].is_array())
        for (const auto &type : v["types"].array)
            if (!type.str().empty())
                t.types.push_back(type.str());
    if (t.types.empty())
        t.types.push_back("*");
    t.min = std::max(1, json_int(v["min"], 1));
    t.max = json_int(v["max"], 0);
    t.folder = v["folder"].truthy();
    t.ancestor = v["ancestor"].str();
    if (t.ancestor.find('/') != std::string::npos)
        return false;
    t.inside_mount = v["inside_mount"].truthy();
    t.pick = v["pick"].str();
    if (v["choices"].is_array())
        for (const auto &c : v["choices"].array)
            if (!c["id"].str().empty())
                t.choices.push_back({c["id"].str(), c["label"].str(), {}});
    t.form = parse_action(v);
    t.asks = !t.form.fields.empty() || !t.form.message.empty();
    return true;
}

bool load_manifest_dir(const std::string &dir, PluginInfo &out) {
    std::string text;
    if (!read_file_capped(path_join(dir, "manifest.json"), 256u << 10, text, false))
        return false;
    json::Value root;
    if (!json::parse(text, root) || !root.is_object())
        return false;
    const std::string id = root["id"].str();
    const std::string entry = root["entry"].str();
    if (!valid_plugin_id(id) || !safe_rel_name(entry))
        return false;
    const std::string entry_path = clean_path(path_join(dir, entry));
    if (!path_inside(entry_path, dir))
        return false;
    out.id = id;
    out.name = root["name"].str();
    if (out.name.empty())
        out.name = id;
    out.description = root["description"].str();
    out.icon = root["icon"].str();
    if (out.icon.empty())
        out.icon = "server";
    out.version = root["version"].str();
    out.install_dir = dir;
    out.entry_path = entry_path;
    out.installed = true;
    out.has_mounts = root["mounts"].type == json::Value::Bool ? root["mounts"].boolean : true;
    out.group = root["group"].str();
    out.resume = root["resume"].truthy();
    out.emblems_ancestor = root["emblems"]["ancestor"].str();
    if (out.emblems_ancestor.find('/') != std::string::npos)
        out.emblems_ancestor.clear();
    if (root["preview"].is_array())
        for (const auto &e : root["preview"].array)
            out.preview.push_back(e.str());
    if (root["tools"].is_array())
        for (const auto &tv : root["tools"].array) {
            PluginTool t;
            if (parse_tool(tv, out, t))
                out.tools.push_back(std::move(t));
        }
    out.sessions.clear();
    const json::Value &sessions = root["sessions"];
    if (sessions.is_array()) {
        for (const auto &sv : sessions.array) {
            if (!sv.is_object())
                continue;
            PluginSessionDecl sd;
            sd.id = sv["id"].str();
            if (sd.id.empty() || !valid_plugin_id(sd.id))
                continue;
            sd.label = sv["label"].str();
            if (sd.label.empty())
                sd.label = sd.id;
            sd.menu_label = sv["menu_label"].str();
            if (sd.menu_label.empty())
                sd.menu_label = sd.label;
            sd.on = sv["on"].str();
            if (sd.on != "selection" && sd.on != "folder" && sd.on != "both")
                sd.on = "both";
            sd.icon = sv["icon"].str();
            if (sd.icon.empty())
                sd.icon = out.icon;
            sd.protocol = sv["protocol"].type == json::Value::Number ? static_cast<int>(sv["protocol"].number) : 1;
            out.sessions.push_back(std::move(sd));
        }
    }
    return true;
}

std::string serialize_json_value(const json::Value &v) {
    switch (v.type) {
    case json::Value::Null:
        return "null";
    case json::Value::Bool:
        return v.boolean ? "true" : "false";
    case json::Value::Number: {
        char buf[64];
        std::snprintf(buf, sizeof buf, "%.17g", v.number);
        return buf;
    }
    case json::Value::String:
        return json::quote(v.string);
    case json::Value::Array: {
        std::string o = "[";
        for (std::size_t i = 0; i < v.array.size(); ++i) {
            if (i)
                o += ',';
            o += serialize_json_value(v.array[i]);
        }
        return o + "]";
    }
    case json::Value::Object: {
        std::string o = "{";
        for (std::size_t i = 0; i < v.object.size(); ++i) {
            if (i)
                o += ',';
            o += json::quote(v.object[i].first) + ":" + serialize_json_value(v.object[i].second);
        }
        return o + "}";
    }
    }
    return "null";
}

PluginAction parse_action(const json::Value &v) {
    PluginAction a;
    a.id = v["id"].str();
    a.label = v["label"].str();
    if (a.label.empty())
        a.label = a.id;
    a.title = v["title"].str();
    if (a.title.empty())
        a.title = a.label;
    a.message = v["message"].str();
    a.submit = v["submit"].str();
    if (a.submit.empty())
        a.submit = a.label;
    a.primary = v["primary"].truthy();
    a.danger = v["danger"].truthy();
    if (v["timeout_ms"].type == json::Value::Number && v["timeout_ms"].number >= 1000)
        a.timeout_ms = static_cast<int>(v["timeout_ms"].number);
    if (v["payload"].is_object())
        a.payload_json = serialize_json_value(v["payload"]);
    const json::Value &fields = v["fields"];
    if (fields.is_array()) {
        for (const auto &fv : fields.array) {
            if (!fv.is_object())
                continue;
            PluginField f;
            f.name = fv["name"].str();
            if (f.name.empty())
                continue;
            f.label = fv["label"].str();
            if (f.label.empty())
                f.label = f.name;
            f.initial = fv["initial"].str();
            f.secret = fv["secret"].truthy();
            f.is_bool = fv["type"].str() == "bool";
            f.initial_bool = fv["initial"].truthy();
            a.fields.push_back(std::move(f));
        }
    }
    return a;
}

std::string env_or(const char *name, const char *fallback) {
    if (const char *v = std::getenv(name); v && *v)
        return v;
    return fallback;
}

bool verify_tar_safe(const std::string &archive, std::string &error) {
    RunOptions opt;
    opt.timeout_ms = 15000;
    opt.max_output = 4u << 20;
    const ProcessResult list = run_process({"tar", "-tzf", archive}, opt);
    const ProcessResult kinds = run_process({"tar", "-tvzf", archive}, opt);
    if (!list.ok() || !kinds.ok() || list.out.size() >= opt.max_output || kinds.out.size() >= opt.max_output) {
        error = "Invalid plugin archive: " + trim(list.err);
        return false;
    }
    // Files and folders only: no links, devices or pipes.
    for (std::size_t at = 0; at < kinds.out.size();) {
        const char kind = kinds.out[at];
        if (kind != '-' && kind != 'd' && kind != '\n') {
            error = "Refused an archive with links or special files";
            return false;
        }
        const std::size_t nl = kinds.out.find('\n', at);
        at = nl == std::string::npos ? kinds.out.size() : nl + 1;
    }
    std::size_t pos = 0;
    while (pos < list.out.size()) {
        const std::size_t nl = list.out.find('\n', pos);
        const std::string entry = trim(list.out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = nl == std::string::npos ? list.out.size() : nl + 1;
        if (entry.empty())
            continue;
        if (entry[0] == '/' || entry.find("..") != std::string::npos) {
            error = "Refused unsafe archive entry: " + entry;
            return false;
        }
    }
    return true;
}

std::string locate_manifest_dir(const std::string &stage_dir) {
    if (exists_nofollow(path_join(stage_dir, "manifest.json")))
        return stage_dir;
    DIR *d = ::opendir(stage_dir.c_str());
    if (!d)
        return {};
    std::string found;
    while (dirent *de = ::readdir(d)) {
        if (de->d_name[0] == '.')
            continue;
        const std::string sub = path_join(stage_dir, de->d_name);
        if (is_dir_nofollow(sub) && exists_nofollow(path_join(sub, "manifest.json"))) {
            found = sub;
            break;
        }
    }
    ::closedir(d);
    return found;
}

} // namespace

std::string plugins_dir() { return path_join(xdg::data_home(), "flo/plugins"); }

std::string host_arch() {
#if defined(__APPLE__)
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#else
    return "unknown";
#endif
#else
#if defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#else
    return "unknown";
#endif
#endif
}

bool valid_plugin_id(const std::string &id) {
    if (id.empty() || id.size() > 64)
        return false;
    if (!std::isalnum(static_cast<unsigned char>(id[0])))
        return false;
    for (unsigned char c : id)
        if (!(std::islower(c) || std::isdigit(c) || c == '-' || c == '_'))
            return false;
    return true;
}

namespace {
std::mutex off_mutex;
std::vector<std::string> off_ids;
unsigned off_turn = 0;
} // namespace

void set_switched_off(std::vector<std::string> ids) {
    std::lock_guard<std::mutex> lock(off_mutex);
    off_ids = std::move(ids);
    ++off_turn;
}

unsigned switched_off_turn() {
    std::lock_guard<std::mutex> lock(off_mutex);
    return off_turn;
}

bool PluginInfo::outdated() const {
    return official && installed && (!beta || beta_offered()) && !version.empty() && updater::compare_versions(version, FLO_VERSION) < 0;
}

bool switched_off(const std::string &id) {
    std::lock_guard<std::mutex> lock(off_mutex);
    return std::find(off_ids.begin(), off_ids.end(), id) != off_ids.end();
}

bool switch_plugin(const PluginInfo &plugin, bool on, std::string &error) {
    error.clear();
    if (!plugin.installed || ::access(plugin.entry_path.c_str(), X_OK) != 0)
        return true;
    RunOptions opt;
    opt.timeout_ms = 30000;
    opt.cwd = plugin.install_dir;
    opt.keep_group = true;
    const ProcessResult r = run_process({plugin.entry_path, on ? "enable" : "disable"}, opt);
    if (on)
        return true;
    // {"ok":true} or {"ok":false,"error":...}; anything else is a plugin
    // that doesn't know the command.
    json::Value root;
    if (json::parse(r.out, root) && root.is_object()) {
        if (!root["error"].str().empty()) {
            error = root["error"].str();
            return false;
        }
        if (r.ok() && root["ok"].truthy())
            return true;
    }
    if (r.timed_out) {
        error = "Plugin action timed out";
        return false;
    }
    run_process({plugin.entry_path, "cleanup"}, opt);
    return true;
}

bool has_installed_plugins() {
    const std::string base = plugins_dir();
    DIR *d = ::opendir(base.c_str());
    if (!d)
        return false;
    bool found = false;
    while (dirent *de = ::readdir(d)) {
        if (de->d_name[0] == '.')
            continue;
        if (exists_nofollow(path_join(path_join(base, de->d_name), "manifest.json"))) {
            found = true;
            break;
        }
    }
    ::closedir(d);
    return found;
}

std::vector<PluginInfo> list_plugins() {
    std::vector<PluginInfo> out;
    for (const auto &c : catalog()) {
        PluginInfo p;
        p.id = c.id;
        p.name = c.name;
        p.description = c.description;
        p.icon = c.icon;
        p.group = c.group;
        p.official = true;
        p.arch_specific = c.arch_specific;
        p.beta = c.beta();
        out.push_back(std::move(p));
    }

    const std::string base = plugins_dir();
    DIR *d = ::opendir(base.c_str());
    while (dirent *de = d ? ::readdir(d) : nullptr) {
        if (de->d_name[0] == '.')
            continue;
        const std::string dir = path_join(base, de->d_name);
        if (!is_dir_nofollow(dir))
            continue;
        PluginInfo inst;
        if (!load_manifest_dir(dir, inst) || inst.id != de->d_name)
            continue;
        bool merged = false;
        for (auto &existing : out) {
            if (existing.id == inst.id) {
                existing.name = inst.name;
                if (!inst.description.empty())
                    existing.description = inst.description;
                if (!inst.icon.empty())
                    existing.icon = inst.icon;
                existing.version = inst.version;
                existing.install_dir = inst.install_dir;
                existing.entry_path = inst.entry_path;
                existing.installed = true;
                existing.has_mounts = inst.has_mounts;
                existing.resume = inst.resume;
                existing.emblems_ancestor = std::move(inst.emblems_ancestor);
                existing.preview = std::move(inst.preview);
                existing.sessions = std::move(inst.sessions);
                existing.tools = std::move(inst.tools);
                merged = true;
                break;
            }
        }
        if (!merged)
            out.push_back(std::move(inst));
    }
    if (d)
        ::closedir(d);
    const bool betas = beta_offered();
    for (auto &p : out) {
        p.enabled = !switched_off(p.id);
        p.offered = p.installed || !p.beta || betas;
    }
    return out;
}

bool find_plugin(const std::string &id, PluginInfo &out) {
    for (const auto &p : list_plugins()) {
        if (p.id == id) {
            out = p;
            return true;
        }
    }
    return false;
}

bool install_plugin(const std::string &id_or_archive, const std::string &version,
                    std::string &error, std::string *installed_id) {
    error.clear();
    // The plugin made with this Flo; a Flo that was never released takes
    // the latest one.
    const bool fixed = fixed_plugins();
    if (fixed && version.empty() && valid_plugin_id(id_or_archive))
        return install_plugin(id_or_archive, FLO_VERSION, error, installed_id);
    if (version.empty() && !std::getenv("FLO_PLUGIN_BASE_URL") && valid_plugin_id(id_or_archive) &&
        install_plugin(id_or_archive, FLO_VERSION, error, installed_id))
        return true;
    const std::string base = plugins_dir();
    if (!make_dirs(base, 0755)) {
        error = "Could not create plugins directory: " + base;
        return false;
    }

    // A fresh folder of its own: two installs at once never share one.
    std::string stage = path_join(base, ".staging-XXXXXX");
    if (!::mkdtemp(stage.data())) {
        error = "Could not create staging directory";
        return false;
    }
    struct StageCleanup {
        std::string dir;
        ~StageCleanup() { remove_tree(dir); }
    } cleanup{stage};

    std::string archive_path;
    bool local_archive = id_or_archive.find('/') != std::string::npos ||
                         (id_or_archive.size() > 7 &&
                          id_or_archive.compare(id_or_archive.size() - 7, 7, ".tar.gz") == 0);
    if (local_archive) {
        archive_path = absolute_path(id_or_archive);
        if (!exists_nofollow(archive_path)) {
            error = "Archive not found: " + archive_path;
            return false;
        }
    } else {
        if (!valid_plugin_id(id_or_archive)) {
            error = "Invalid plugin id: " + id_or_archive;
            return false;
        }
        PluginInfo info;
        if (!find_plugin(id_or_archive, info) || !info.official) {
            error = "Unknown plugin: " + id_or_archive;
            return false;
        }
        if (!version.empty() && !updater::valid_tag(version)) {
            error = "Invalid version: " + version;
            return false;
        }
        if (fixed && updater::normalize_version(version) != FLO_VERSION) {
            error = std::string("This package of Flo installs only plugins of its own version, ") + FLO_VERSION;
            return false;
        }
        if (info.beta && !beta_offered()) {
            error = info.name + " is still in beta: this package of Flo offers only tested plugins";
            return false;
        }
        if (xdg::find_program("curl").empty()) {
            error = "curl is required to download plugins";
            return false;
        }

        const std::string repo = env_or("FLO_PLUGIN_REPO", "avillagran/flo");
        std::string base_url = env_or("FLO_PLUGIN_BASE_URL", "");
        std::string ver = version;
        if (base_url.empty()) {
            std::string tag = ver.empty() ? updater::fetch_latest_tag(repo, error)
                                          : (ver[0] == 'v' ? ver : "v" + ver);
            if (tag.empty())
                return false;
            ver = (!tag.empty() && tag[0] == 'v') ? tag.substr(1) : tag;
            base_url = "https://github.com/" + repo + "/releases/download/" + tag;
        } else {
            if (!base_url.empty() && base_url.back() == '/')
                base_url.pop_back();
            if (ver.empty())
                ver = FLO_VERSION;
            else if (ver[0] == 'v')
                ver = ver.substr(1);
        }

        const std::string os_tag = info.arch_specific ? std::string(platform::plugin_os()) : std::string("linux");
        const std::string arch = info.arch_specific ? host_arch() : std::string("any");
        const std::string filename = "flo-plugin-" + info.id + "-" + ver + "-" + os_tag + "-" + arch + ".tar.gz";
        const std::string tar_url = base_url + "/" + filename;
        const std::string sha_url = tar_url + ".sha256";
        archive_path = path_join(stage, filename);
        const std::string sha_path = archive_path + ".sha256";

        RunOptions dl_opt;
        dl_opt.timeout_ms = 120000;
        // FLO_PLUGIN_BASE_URL may be a local mirror; GitHub is https only.
        const std::string proto = std::getenv("FLO_PLUGIN_BASE_URL") ? "=https,http,file" : "=https";
        const ProcessResult dl = run_process({"curl", "-q", "-fsSL", "--proto", proto, "--proto-redir", "=https",
                                              "--max-filesize", "67108864", "-o", archive_path, tar_url},
                                             dl_opt);
        if (!dl.ok()) {
            error = "Download failed (" + filename + "): " + trim(dl.err.empty() ? "not found in release" : dl.err);
            return false;
        }
        const ProcessResult dl_sha = run_process({"curl", "-q", "-fsSL", "--proto", proto, "--proto-redir", "=https",
                                                  "--max-filesize", "4096", "-o", sha_path, sha_url},
                                                 dl_opt);
        if (!dl_sha.ok()) {
            error = "Checksum download failed (" + filename + ".sha256)";
            return false;
        }
        if (!updater::check_sha256(archive_path, sha_path, filename, error))
            return false;
    }

    if (!verify_tar_safe(archive_path, error))
        return false;

    const std::string extract_dir = path_join(stage, "extract");
    if (!make_dirs(extract_dir, 0755)) {
        error = "Could not create extract directory";
        return false;
    }
    RunOptions tar_opt;
    tar_opt.timeout_ms = 30000;
    const ProcessResult ex = run_process({"tar", "-xzf", archive_path, "--no-same-owner", "--no-same-permissions", "-C", extract_dir}, tar_opt);
    if (!ex.ok()) {
        error = "Could not extract plugin archive: " + trim(ex.err);
        return false;
    }

    const std::string src_dir = locate_manifest_dir(extract_dir);
    if (src_dir.empty()) {
        error = "Archive is missing manifest.json";
        return false;
    }
    PluginInfo loaded;
    if (!load_manifest_dir(src_dir, loaded)) {
        error = "Invalid plugin manifest.json";
        return false;
    }
    if (!local_archive && loaded.id != id_or_archive) {
        error = "Archive plugin id mismatch (" + loaded.id + " != " + id_or_archive + ")";
        return false;
    }
    struct stat entry{};
    if (::lstat(loaded.entry_path.c_str(), &entry) != 0 || !S_ISREG(entry.st_mode)) {
        error = "Plugin entry executable missing: " + loaded.entry_path;
        return false;
    }
    ::chmod(loaded.entry_path.c_str(), 0755);

    const std::string dest = path_join(base, loaded.id);
    // Of this install alone: another one at the same time has its own.
    const std::string backup = path_join(stage, "previous");
    bool had_old = exists_nofollow(dest);
    if (had_old) {
        if (::rename(dest.c_str(), backup.c_str()) != 0) {
            error = "Could not replace existing plugin: " + std::string(std::strerror(errno));
            return false;
        }
    }
    if (::rename(src_dir.c_str(), dest.c_str()) != 0) {
        const std::string why = std::strerror(errno);
        if (had_old)
            ::rename(backup.c_str(), dest.c_str());
        error = "Could not install plugin: " + why;
        return false;
    }
    if (installed_id)
        *installed_id = loaded.id;
    // Removing it stopped its timers and mounts, and kept its setup: with
    // that, they come back. An update left them running.
    PluginInfo fresh;
    std::string ignored;
    if (!had_old && load_manifest_dir(dest, fresh))
        switch_plugin(fresh, true, ignored);
    return true;
}

int update_plugins() {
    int changed = 0;
    for (const auto &p : list_plugins()) {
        std::string error;
        if (p.outdated() && install_plugin(p.id, FLO_VERSION, error))
            ++changed;
    }
    return changed;
}

void resume_plugins() {
    // Side by side: a server that doesn't answer delays no other.
    std::vector<std::thread> threads;
    for (const auto &p : list_plugins()) {
        if (!p.installed || !p.enabled || !p.resume)
            continue;
        threads.emplace_back([p] {
            RunOptions opt;
            opt.timeout_ms = 60000;
            opt.cwd = p.install_dir;
            opt.keep_group = true;
            run_process({p.entry_path, "resume"}, opt);
        });
    }
    for (auto &t : threads)
        t.join();
}

bool remove_plugin(const std::string &id, std::string &error) {
    error.clear();
    if (!valid_plugin_id(id)) {
        error = "Invalid plugin id: " + id;
        return false;
    }
    PluginInfo p;
    if (!find_plugin(id, p) || !p.installed) {
        error = "Plugin is not installed: " + id;
        return false;
    }
    // A plugin that can't let go now (uploads waiting, a folder in use)
    // stays installed.
    if (!switch_plugin(p, false, error))
        return false;
    if (::access(p.entry_path.c_str(), X_OK) == 0) {
        RunOptions opt;
        opt.timeout_ms = 10000;
        opt.keep_group = true;
        run_process({p.entry_path, "cleanup"}, opt);
    }
    if (!remove_tree(p.install_dir)) {
        error = "Could not remove plugin directory: " + p.install_dir;
        return false;
    }
    return true;
}

PluginStatus query_status(const PluginInfo &plugin, int timeout_ms, bool mounts_only) {
    PluginStatus st;
    if (!plugin.installed) {
        st.error = "Plugin is not installed";
        return st;
    }
    RunOptions opt;
    opt.timeout_ms = timeout_ms;
    opt.cwd = plugin.install_dir;
    std::vector<std::string> args = {plugin.entry_path, "status"};
    if (mounts_only)
        args.push_back("--mounts-only");
    const ProcessResult r = run_process(args, opt);
    if (!r.started) {
        st.error = "Could not start plugin executable";
        return st;
    }
    if (r.timed_out) {
        st.error = "Plugin status timed out";
        return st;
    }
    json::Value root;
    if (!json::parse(r.out, root) || !root.is_object()) {
        // The loader's own words: "error while loading shared libraries: libx.so.0: cannot open...".
        static const std::string lib_error = "error while loading shared libraries: ";
        const std::size_t at = r.err.find(lib_error);
        if (r.exit_code == 127 && at != std::string::npos) {
            const std::size_t from = at + lib_error.size();
            st.ok = true;
            st.dependency_missing = "Needs a library that isn't installed: " + r.err.substr(from, r.err.find(':', from) - from);
            return st;
        }
        if (r.exit_code == 127 && r.err.find("python3") != std::string::npos) {
            st.ok = true;
            st.dependency_missing = "Needs Python 3. Install the package python (python3 on Debian and Ubuntu).";
            return st;
        }
        st.error = trim(r.err.empty() ? "Plugin returned invalid status JSON" : r.err);
        return st;
    }
    st.ok = r.ok();
    st.error = root["error"].str();
    st.summary = root["summary"].str();
    st.dependency_missing = root["dependency_missing"].str();

    const json::Value &mounts = root["mounts"];
    if (mounts.is_array()) {
        for (const auto &mv : mounts.array) {
            if (!mv.is_object())
                continue;
            PluginMount m;
            m.plugin_id = plugin.id;
            m.id = mv["id"].str();
            m.label = mv["label"].str();
            m.path = mv["path"].str();
            m.icon = mv["icon"].str();
            if (m.icon.empty())
                m.icon = plugin.icon.empty() ? "server" : plugin.icon;
            m.disconnect_action = mv["disconnect_action"].str();
            if (mv["disconnect_payload"].is_object())
                m.disconnect_payload = serialize_json_value(mv["disconnect_payload"]);
            if (!m.path.empty()) {
                if (m.label.empty())
                    m.label = path_basename(m.path);
                st.mounts.push_back(std::move(m));
            }
        }
    }

    const json::Value &items = root["items"];
    if (items.is_array()) {
        for (const auto &iv : items.array) {
            if (!iv.is_object())
                continue;
            PluginItem it;
            it.title = iv["title"].str();
            it.detail = iv["detail"].str();
            it.open_path = iv["open_path"].str();
            it.icon = iv["icon"].str();
            const json::Value &acts = iv["actions"];
            if (acts.is_array()) {
                for (const auto &av : acts.array)
                    if (av.is_object() && !av["id"].str().empty())
                        it.actions.push_back(parse_action(av));
            }
            if (!it.title.empty())
                st.items.push_back(std::move(it));
        }
    }

    const json::Value &actions = root["actions"];
    if (actions.is_array()) {
        for (const auto &av : actions.array)
            if (av.is_object() && !av["id"].str().empty())
                st.actions.push_back(parse_action(av));
    }
    return st;
}

std::vector<InstalledSession> installed_sessions() {
    std::vector<InstalledSession> out;
    if (!has_installed_plugins())
        return out;
    for (const auto &p : list_plugins()) {
        if (!p.installed || !p.enabled)
            continue;
        for (const auto &s : p.sessions) {
            if (s.protocol != 1)
                continue;
            out.push_back(InstalledSession{p, s});
        }
    }
    return out;
}

std::vector<PluginMount> query_all_mounts() {
    std::vector<PluginMount> out;
    if (!has_installed_plugins())
        return out;
    std::vector<PluginInfo> ask;
    for (auto &p : list_plugins())
        if (p.installed && p.enabled && p.has_mounts)
            ask.push_back(std::move(p));
    // Side by side: one that doesn't answer holds up no other.
    std::vector<PluginStatus> told(ask.size());
    std::vector<std::thread> threads;
    for (std::size_t i = 1; i < ask.size(); ++i)
        threads.emplace_back([&, i] { told[i] = query_status(ask[i], 5000, true); });
    if (!ask.empty())
        told[0] = query_status(ask[0], 5000, true);
    for (auto &t : threads)
        t.join();
    for (auto &st : told)
        for (auto &m : st.mounts)
            out.push_back(std::move(m));
    return out;
}

ActionResult run_action(const PluginInfo &plugin, const std::string &action_id,
                        const std::string &payload_json, int timeout_ms, const CancelToken *cancel) {
    ActionResult res;
    if (!plugin.installed) {
        res.error = "Plugin is not installed";
        return res;
    }
    RunOptions opt;
    opt.timeout_ms = timeout_ms;
    opt.cwd = plugin.install_dir;
    opt.stdin_data = payload_json.empty() ? "{}" : payload_json;
    opt.cancel = cancel;
    opt.keep_group = true;
    const ProcessResult r = run_process({plugin.entry_path, "action", action_id}, opt);
    if (!r.started) {
        res.error = "Could not start plugin executable";
        return res;
    }
    if (r.cancelled) {
        res.error = "Cancelled";
        return res;
    }
    if (r.timed_out) {
        res.error = "Plugin action timed out";
        return res;
    }
    json::Value root;
    if (json::parse(r.out, root) && root.is_object()) {
        res.ok = root["ok"].truthy() && r.exit_code == 0;
        res.message = root["message"].str();
        res.error = root["error"].str();
        res.open_path = root["open_path"].str();
        if (res.ok && root["next"].is_object() && !root["next"]["id"].str().empty()) {
            res.has_next = true;
            res.next = parse_action(root["next"]);
        }
        if (!res.ok && res.error.empty())
            res.error = trim(r.err.empty() ? "Action failed" : r.err);
        return res;
    }
    res.ok = r.ok();
    if (res.ok)
        res.message = trim(r.out);
    else
        res.error = trim(r.err.empty() ? r.out : r.err);
    return res;
}

std::string build_action_payload(const std::string &base_payload_json,
                                 const std::vector<std::pair<std::string, std::string>> &str_fields,
                                 const std::vector<std::pair<std::string, bool>> &bool_fields) {
    std::vector<std::pair<std::string, std::string>> pairs;
    auto upsert = [&](const std::string &k, const std::string &raw_json) {
        for (auto &kv : pairs) {
            if (kv.first == k) {
                kv.second = raw_json;
                return;
            }
        }
        pairs.emplace_back(k, raw_json);
    };
    if (!base_payload_json.empty()) {
        json::Value base;
        if (json::parse(base_payload_json, base) && base.is_object()) {
            for (const auto &kv : base.object)
                upsert(kv.first, serialize_json_value(kv.second));
        }
    }
    for (const auto &kv : str_fields)
        upsert(kv.first, json::quote(kv.second));
    for (const auto &kv : bool_fields)
        upsert(kv.first, kv.second ? "true" : "false");

    std::string out = "{";
    for (std::size_t i = 0; i < pairs.size(); ++i) {
        if (i)
            out += ',';
        out += json::quote(pairs[i].first) + ":" + pairs[i].second;
    }
    return out + "}";
}

} // namespace flo::plugins
