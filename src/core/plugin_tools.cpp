#include "core/plugin_tools.h"

#include "core/fsutil.h"
#include "core/json.h"
#include "core/process.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace flo::plugins {

namespace {

struct Active {
    std::mutex mutex;
    bool valid = false;
    int64_t dir_time = -1;
    unsigned off_turn = 0;
    // Shared, so a list handed out stays while another one is read.
    std::shared_ptr<const std::vector<PluginInfo>> plugins;
    std::shared_ptr<const std::vector<InstalledTool>> tools;
};
Active &active() {
    static Active a;
    return a;
}

int64_t plugins_dir_time() {
    struct stat st{};
    return ::stat(plugins_dir().c_str(), &st) == 0 ? timespec_ns(
#if defined(__APPLE__)
                                                         st.st_mtimespec
#else
                                                         st.st_mtim
#endif
                                                         )
                                                   : 0;
}

void refresh_active(Active &a) {
    const int64_t time = plugins_dir_time();
    const unsigned turn = switched_off_turn();
    if (a.valid && a.dir_time == time && a.off_turn == turn)
        return;
    auto plugins = std::make_shared<std::vector<PluginInfo>>();
    auto tools = std::make_shared<std::vector<InstalledTool>>();
    if (time != 0)
        for (auto &p : list_plugins())
            if (p.installed && p.enabled) {
                for (const auto &t : p.tools)
                    tools->push_back({p, t});
                plugins->push_back(std::move(p));
            }
    a.plugins = std::move(plugins);
    a.tools = std::move(tools);
    a.dir_time = time;
    a.off_turn = turn;
    a.valid = true;
}

bool type_matches(const std::string &type, const ToolItem &item) {
    if (type == "*")
        return true;
    if (type == "dir")
        return item.is_dir;
    if (item.is_dir)
        return false;
    if (type == "file")
        return true;
    if (type.size() > 1 && type[0] == '.') { // ".pdf": by name
        const std::string &p = item.path;
        if (p.size() <= type.size())
            return false;
        return std::equal(type.begin(), type.end(), p.end() - long(type.size()), [](char x, char y) {
            return x == char(std::tolower(static_cast<unsigned char>(y)));
        });
    }
    if (type.size() > 2 && type.compare(type.size() - 2, 2, "/*") == 0)
        return item.mime.compare(0, type.size() - 1, type, 0, type.size() - 1) == 0;
    if (type.find('/') != std::string::npos)
        return item.mime == type;
    // A whole name, in any case: "sha256sums".
    std::string name = path_basename(item.path);
    for (char &c : name)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return name == type;
}

ProcessResult ask(const PluginInfo &p, const std::vector<std::string> &args, const std::string &request, int timeout_ms,
                  const CancelToken *cancel = nullptr) {
    std::vector<std::string> argv = {p.entry_path};
    argv.insert(argv.end(), args.begin(), args.end());
    RunOptions opt;
    opt.timeout_ms = timeout_ms;
    opt.cwd = p.install_dir;
    opt.stdin_data = request;
    opt.cancel = cancel;
    return run_process(argv, opt);
}

std::string last_line(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
        s.pop_back();
    const auto nl = s.rfind('\n');
    return nl == std::string::npos ? s : s.substr(nl + 1);
}

std::string file_extension(const std::string &path) {
    const std::string name = path_basename(path);
    const auto dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0)
        return {};
    std::string ext = name.substr(dot + 1);
    for (char &c : ext)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

} // namespace

const std::vector<InstalledTool> &installed_tools() {
    Active &a = active();
    std::lock_guard<std::mutex> lock(a.mutex);
    refresh_active(a);
    thread_local std::shared_ptr<const std::vector<InstalledTool>> held;
    held = a.tools;
    return *held;
}

const std::vector<PluginInfo> &active_plugins() {
    Active &a = active();
    std::lock_guard<std::mutex> lock(a.mutex);
    refresh_active(a);
    thread_local std::shared_ptr<const std::vector<PluginInfo>> held;
    held = a.plugins;
    return *held;
}

void forget_active_plugins() {
    Active &a = active();
    std::lock_guard<std::mutex> lock(a.mutex);
    a.valid = false;
}

bool has_ancestor(const std::string &folder, const std::string &name) {
    if (folder.empty() || folder[0] != '/')
        return false;
    for (std::string at = clean_path(folder);; at = path_dirname(at)) {
        if (exists_nofollow(path_join(at, name)))
            return true;
        if (at == "/")
            return false;
    }
}

bool tool_applies(const InstalledTool &t, const std::vector<ToolItem> &items, const std::string &folder,
                  const std::vector<PluginMount> &mounts) {
    const PluginTool &tool = t.tool;
    if (folder.empty() || folder[0] != '/')
        return false;
    if (items.empty()) {
        if (!tool.folder)
            return false;
    } else {
        if (int(items.size()) < tool.min || (tool.max > 0 && int(items.size()) > tool.max))
            return false;
        for (const auto &item : items)
            if (std::none_of(tool.types.begin(), tool.types.end(),
                             [&](const std::string &type) { return type_matches(type, item); }))
                return false;
    }
    if (tool.inside_mount) {
        const std::string at = items.empty() ? folder : items.front().path;
        if (std::none_of(mounts.begin(), mounts.end(), [&](const PluginMount &m) {
                return m.plugin_id == t.plugin.id && at != m.path && path_inside(at, m.path);
            }))
            return false;
    }
    return tool.ancestor.empty() || has_ancestor(folder, tool.ancestor);
}

std::string tool_request(const std::vector<std::string> &paths, const std::string &folder, const std::string &target,
                         const std::string &fields_json) {
    std::string out = "{\"paths\":[";
    for (std::size_t i = 0; i < paths.size(); ++i)
        out += (i ? "," : "") + json::quote(paths[i]);
    return out + "],\"folder\":" + json::quote(folder) + ",\"target\":" + json::quote(target) +
           ",\"fields\":" + (fields_json.empty() ? "{}" : fields_json) + "}\n";
}

TargetList query_targets(const PluginInfo &plugin, const std::string &tool, const std::string &request,
                         const CancelToken *cancel) {
    TargetList out;
    const ProcessResult r = ask(plugin, {"targets", tool}, request, 30000, cancel);
    json::Value root;
    if (!json::parse(r.out, root) || !root.is_object()) {
        if (!r.cancelled)
            out.error = r.err.empty() ? "Plugin action failed" : last_line(r.err);
        return out;
    }
    out.error = root["error"].str();
    out.empty = root["empty"].str();
    if (root["targets"].is_array())
        for (const auto &v : root["targets"].array) {
            PluginChoice c{v["id"].str(), v["label"].str(), v["detail"].str()};
            if (c.id.empty())
                continue;
            if (c.label.empty())
                c.label = c.id;
            out.targets.push_back(std::move(c));
        }
    return out;
}

JobResult run_tool(const PluginInfo &plugin, const std::string &tool, const std::string &request,
                   const CancelToken &cancel, const std::function<void(const std::string &, double)> &progress) {
    JobResult res;
    PipeChild child;
    if (!spawn_pipe_child({plugin.entry_path, "run", tool}, ProcessLimits{}, child) ||
        !write_to_child(child, request)) {
        kill_pipe_child(child);
        res.error = "Could not start plugin executable";
        return res;
    }
    constexpr std::size_t kMaxLine = 4u << 20;
    using clock = std::chrono::steady_clock;
    std::string buf;
    bool ended = false, finished = false;
    clock::time_point give_up{};
    auto line_done = [&](const std::string &line) {
        json::Value v;
        if (!json::parse(line, v) || !v.is_object())
            return;
        const std::string ev = v["event"].str();
        if (ev == "progress") {
            const auto &f = v["fraction"];
            if (progress && !res.cancelled)
                progress(v["text"].str(), f.type == json::Value::Number ? std::clamp(f.number, 0.0, 1.0) : -1.0);
        } else if (ev == "done") {
            finished = res.ok = true;
            res.message = v["message"].str();
            res.select = v["select"].str();
            res.open_path = v["open_path"].str();
            res.copy = v["copy"].str();
            res.report_title = v["report"]["title"].str();
            res.report_text = v["report"]["text"].str();
            res.report_copy = v["report"]["copy"].str();
        } else if (ev == "error") {
            finished = true;
            res.ok = false;
            res.error = v["error"].str();
        }
    };
    while (!ended) {
        // Asked to stop: the plugin gets 3 s to tidy up, then it is killed.
        if (cancel.cancelled() && !res.cancelled) {
            res.cancelled = true;
            write_to_child(child, "{\"cmd\":\"stop\"}\n");
            ::shutdown(child.to_child, SHUT_WR);
            give_up = clock::now() + std::chrono::seconds(3);
        }
        if (res.cancelled && clock::now() > give_up)
            break;
        pollfd pfd{child.from_child, POLLIN, 0};
        const int rc = ::poll(&pfd, 1, 100);
        if (rc < 0 && errno != EINTR)
            break;
        if (rc <= 0)
            continue;
        char chunk[16384];
        const ssize_t n = ::read(child.from_child, chunk, sizeof chunk);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            ended = true;
            break;
        }
        buf.append(chunk, std::size_t(n));
        std::size_t from = 0;
        for (std::size_t nl; (nl = buf.find('\n', from)) != std::string::npos; from = nl + 1)
            line_done(buf.substr(from, nl - from));
        buf.erase(0, from);
        if (buf.size() > kMaxLine)
            break;
    }
    // It has said everything: let it leave by itself, briefly.
    if (ended) {
        ::shutdown(child.to_child, SHUT_WR);
        for (int i = 0; i < 20; ++i) {
            siginfo_t info{};
            if (::waitid(P_PID, id_t(child.pid), &info, WEXITED | WNOHANG | WNOWAIT) != 0 || info.si_pid != 0)
                break;
            ::usleep(25000);
        }
    }
    kill_pipe_child(child);
    if (res.cancelled)
        res.ok = false;
    else if (!finished)
        res.error = "The plugin stopped before it finished.";
    else if (!res.ok && res.error.empty())
        res.error = "Plugin action failed";
    return res;
}

bool has_emblems(const std::string &folder) {
    for (const auto &p : active_plugins())
        if (!p.emblems_ancestor.empty() && has_ancestor(folder, p.emblems_ancestor))
            return true;
    return false;
}

std::map<std::string, std::string> query_emblems(const std::string &folder) {
    std::map<std::string, std::string> out;
    for (const auto &p : active_plugins()) {
        if (p.emblems_ancestor.empty() || !has_ancestor(folder, p.emblems_ancestor))
            continue;
        const ProcessResult r = ask(p, {"emblems"}, tool_request({}, folder), 10000);
        json::Value root;
        if (!r.ok() || !json::parse(r.out, root) || !root["emblems"].is_object())
            continue;
        for (const auto &kv : root["emblems"].object)
            out.emplace(kv.first, kv.second.str());
    }
    return out;
}

bool has_preview(const std::string &path) {
    const std::string ext = file_extension(path);
    if (ext.empty())
        return false;
    for (const auto &p : active_plugins())
        if (std::find(p.preview.begin(), p.preview.end(), ext) != p.preview.end())
            return true;
    return false;
}

std::string preview_text(const std::string &path) {
    const std::string ext = file_extension(path);
    for (const auto &p : active_plugins()) {
        if (std::find(p.preview.begin(), p.preview.end(), ext) == p.preview.end())
            continue;
        const ProcessResult r = ask(p, {"preview"}, tool_request({path}, path_dirname(path)), 8000);
        json::Value root;
        if (json::parse(r.out, root) && !root["text"].str().empty())
            return root["text"].str();
    }
    return {};
}

} // namespace flo::plugins
