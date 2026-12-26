#include "core/settings.h"
#include "core/fsutil.h"
#include "core/rail_order.h"
#include "core/xdg.h"

#include <algorithm>
#include <cstdlib>
#include <sstream>

namespace flo {

namespace {
std::string pct_encode(const std::string &in) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : in) {
        if (c == '%' || c == ' ' || c == '=' || c < 0x20 || c == 0x7f) {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0f];
        } else {
            out += static_cast<char>(c);
        }
    }
    return out;
}

std::string pct_decode(const std::string &in) {
    auto val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    std::string out;
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = val(in[i + 1]), lo = val(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += in[i];
    }
    return out;
}
} // namespace


static std::string trim(const std::string &s) {
    const auto a = s.find_first_not_of(" \t\r");
    if (a == std::string::npos)
        return {};
    return s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

bool Ini::parse(const std::string &text) {
    lines_.clear();
    std::istringstream in(text);
    std::string raw, section;
    while (std::getline(in, raw)) {
        Line l;
        l.raw = raw;
        const std::string t = trim(raw);
        if (!t.empty() && t[0] == '[' && t.back() == ']') {
            section = t.substr(1, t.size() - 2);
            l.section = section;
        } else if (!t.empty() && t[0] != '#' && t[0] != ';' && t.find('=') != std::string::npos) {
            l.section = section;
            l.key = trim(t.substr(0, t.find('=')));
            l.value = trim(t.substr(t.find('=') + 1));
        } else {
            l.section = section;
        }
        lines_.push_back(std::move(l));
    }
    return true;
}

std::string Ini::serialize() const {
    std::string out;
    for (const auto &l : lines_)
        out += (l.key.empty() ? l.raw : l.key + "=" + l.value) + "\n";
    return out;
}

std::string Ini::get(const std::string &section, const std::string &key, const std::string &fallback) const {
    for (auto it = lines_.rbegin(); it != lines_.rend(); ++it)
        if (it->section == section && it->key == key)
            return it->value;
    return fallback;
}

bool Ini::has(const std::string &section, const std::string &key) const {
    for (const auto &l : lines_)
        if (l.section == section && l.key == key)
            return true;
    return false;
}

void Ini::set(const std::string &section, const std::string &key, const std::string &value) {
    for (auto it = lines_.rbegin(); it != lines_.rend(); ++it)
        if (it->section == section && it->key == key) {
            it->value = value;
            return;
        }
    // Append after the section's last line, creating the section if needed.
    std::size_t header = lines_.size(), insert_at = lines_.size();
    for (std::size_t i = 0; i < lines_.size(); ++i) {
        if (lines_[i].section != section)
            continue;
        if (header == lines_.size())
            header = i;
        insert_at = i + 1;
    }
    if (header == lines_.size() || (lines_[header].key.empty() && trim(lines_[header].raw) != "[" + section + "]")) {
        Line h;
        h.section = section;
        h.raw = "[" + section + "]";
        lines_.push_back(h);
        header = lines_.size() - 1;
        insert_at = lines_.size();
    }
    // Keep blank lines after the last key, not before it.
    while (insert_at > header + 1 && lines_[insert_at - 1].key.empty() && trim(lines_[insert_at - 1].raw).empty())
        --insert_at;
    Line l;
    l.section = section;
    l.key = key;
    l.value = value;
    lines_.insert(lines_.begin() + static_cast<long>(insert_at), l);
}

const char *view_mode_name(ViewMode m) {
    switch (m) {
    case ViewMode::Grid: return "grid";
    case ViewMode::List: return "list";
    case ViewMode::Columns: return "columns";
    case ViewMode::Groups: return "groups";
    case ViewMode::Space: return "space";
    }
    return "groups";
}

bool parse_view_mode(const std::string &s, ViewMode &out) {
    if (s == "grid") out = ViewMode::Grid;
    else if (s == "list") out = ViewMode::List;
    else if (s == "columns") out = ViewMode::Columns;
    else if (s == "groups") out = ViewMode::Groups;
    else if (s == "space") out = ViewMode::Space;
    else return false;
    return true;
}

std::string Settings::path() { return xdg::config_home() + "/flo/flo.conf"; }

static bool parse_bool(const std::string &s, bool &out) {
    if (s == "true" || s == "1" || s == "yes") out = true;
    else if (s == "false" || s == "0" || s == "no") out = false;
    else return false;
    return true;
}

static bool parse_int(const std::string &s, int lo, int hi, int &out) {
    if (s.empty())
        return false;
    char *end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (!end || *end || v < lo || v > hi)
        return false;
    out = static_cast<int>(v);
    return true;
}

void Settings::read_from(const Ini &ini) {
    parse_view_mode(ini.get("view", "mode"), view);
    parse_sort_mode(ini.get("view", "sort"), sort);
    parse_bool(ini.get("view", "hidden"), show_hidden);
    parse_bool(ini.get("view", "details"), details_pane);
    parse_bool(ini.get("view", "rail-pinned"), rail_pinned);
    parse_bool(ini.get("view", "auto-sizes"), auto_sizes);
    parse_bool(ini.get("view", "operation-bar"), operation_bar);
    shortcuts = profile_from_key(ini.get("keys", "profile", profile_key(shortcuts)));
    parse_bool(ini.get("view", "thumbnails"), thumbnails);
    parse_int(ini.get("view", "thumbnail-size"), 64, 1024, thumbnail_size);
    parse_int(ini.get("window", "width"), 200, 20000, window_width);
    parse_int(ini.get("window", "height"), 150, 20000, window_height);
    parse_bool(ini.get("window", "maximized"), window_maximized);
    rail_order = rail_order::parse(ini.get("rail", "order"));
    const std::string c = ini.get("view", "corners", corners);
    if (c == "omarchy" || c == "square" || c == "rounded")
        corners = c;
    local_theme = ini.get("view", "theme") == "tokyo-night";
    const std::string motion = ini.get("view", "animations");
    animations = motion == "on" ? 1 : motion == "off" ? 0 : -1;
    parse_bool(ini.get("session", "restore"), restore_session);
    parse_bool(ini.get("updates", "check"), auto_updates);
    plugins_off.clear();
    {
        std::string cur;
        for (char c : ini.get("plugins", "off") + " ") {
            if (c != ' ')
                cur += c;
            else if (!cur.empty()) {
                if (plugins_off.size() < 64)
                    set_plugin_on(cur, false);
                cur.clear();
            }
        }
    }
    previous_file_manager = ini.get("defaults", "previous-file-manager");
    previous_file_chooser = ini.get("defaults", "previous-file-chooser");
    recent_servers.clear();
    {
        std::string all = ini.get("network", "recent"), cur;
        for (char c : all + " ") {
            if (c == ' ') {
                if (!cur.empty() && recent_servers.size() < 8)
                    recent_servers.push_back(cur);
                cur.clear();
            } else {
                cur += c;
            }
        }
    }
    net_looks.clear();
    {
        std::string all = ini.get("network", "looks"), cur;
        for (char c : all + " ") {
            if (c != ' ') {
                cur += c;
                continue;
            }
            const auto a = cur.find(','), b = a == std::string::npos ? a : cur.find(',', a + 1);
            if (b != std::string::npos && b + 1 < cur.size() && net_looks.size() < 64) {
                NetLook l{cur.substr(b + 1), cur.substr(0, a), cur.substr(a + 1, b - a - 1)};
                const bool clean = l.icon.size() < 32 && l.color.size() < 16 &&
                                   l.icon.find_first_not_of("abcdefghijklmnopqrstuvwxyz-0123456789") == std::string::npos &&
                                   l.color.find_first_not_of("abcdefghijklmnopqrstuvwxyz") == std::string::npos;
                if (clean && !net_look(l.uri))
                    net_looks.push_back(std::move(l));
            }
            cur.clear();
        }
    }
    net_names.clear();
    {
        std::string all = ini.get("network", "names"), cur;
        for (char c : all + " ") {
            if (c != ' ') {
                cur += c;
                continue;
            }
            const auto eq = cur.find('=');
            if (eq != std::string::npos && eq > 0 && eq + 1 < cur.size() && net_names.size() < 64) {
                const std::string uri = pct_decode(cur.substr(0, eq));
                const std::string name = pct_decode(cur.substr(eq + 1));
                if (!uri.empty() && !name.empty() && net_name(uri).empty())
                    net_names.emplace_back(uri, name);
            }
            cur.clear();
        }
    }
}


std::string Settings::net_name(const std::string &uri) const {
    for (const auto &kv : net_names)
        if (kv.first == uri)
            return kv.second;
    return {};
}

void Settings::set_net_name(const std::string &uri, const std::string &name) {
    if (uri.empty())
        return;
    net_names.erase(std::remove_if(net_names.begin(), net_names.end(),
                                   [&](const auto &kv) { return kv.first == uri; }),
                    net_names.end());
    if (!name.empty() && net_names.size() < 64)
        net_names.emplace_back(uri, name);
}

const Settings::NetLook *Settings::net_look(const std::string &uri) const {
    for (const auto &l : net_looks)
        if (l.uri == uri)
            return &l;
    return nullptr;
}

void Settings::set_net_look(const std::string &uri, const std::string &icon, const std::string &color) {
    net_looks.erase(std::remove_if(net_looks.begin(), net_looks.end(), [&](const NetLook &l) { return l.uri == uri; }),
                    net_looks.end());
    if (!uri.empty() && uri.find(' ') == std::string::npos && (!icon.empty() || !color.empty()))
        net_looks.push_back({uri, icon, color});
}

bool Settings::plugin_on(const std::string &id) const {
    return std::find(plugins_off.begin(), plugins_off.end(), id) == plugins_off.end();
}

void Settings::set_plugin_on(const std::string &id, bool on) {
    plugins_off.erase(std::remove(plugins_off.begin(), plugins_off.end(), id), plugins_off.end());
    if (!on && !id.empty() && id.find_first_of(" \n") == std::string::npos)
        plugins_off.push_back(id);
}

void Settings::write_to(Ini &ini) const {
    ini.set("view", "mode", view_mode_name(view));
    ini.set("view", "sort", sort_mode_name(sort));
    ini.set("view", "hidden", show_hidden ? "true" : "false");
    ini.set("view", "details", details_pane ? "true" : "false");
    ini.set("view", "rail-pinned", rail_pinned ? "true" : "false");
    ini.set("view", "auto-sizes", auto_sizes ? "true" : "false");
    ini.set("view", "operation-bar", operation_bar ? "true" : "false");
    ini.set("keys", "profile", profile_key(shortcuts));
    ini.set("view", "thumbnails", thumbnails ? "true" : "false");
    ini.set("view", "thumbnail-size", std::to_string(thumbnail_size));
    ini.set("window", "width", std::to_string(window_width));
    ini.set("window", "height", std::to_string(window_height));
    ini.set("window", "maximized", window_maximized ? "true" : "false");
    ini.set("view", "corners", corners);
    ini.set("view", "theme", local_theme ? "tokyo-night" : "system");
    ini.set("view", "animations", animations < 0 ? "system" : animations ? "on" : "off");
    ini.set("session", "restore", restore_session ? "true" : "false");
    ini.set("updates", "check", auto_updates ? "true" : "false");
    if (!plugins_off.empty() || ini.has("plugins", "off")) {
        std::string all;
        for (const auto &id : plugins_off)
            all += (all.empty() ? "" : " ") + id;
        ini.set("plugins", "off", all);
    }
    if (!recent_servers.empty() || ini.has("network", "recent")) {
        std::string all;
        for (const auto &u : recent_servers)
            all += (all.empty() ? "" : " ") + u;
        ini.set("network", "recent", all);
    }
    if (!net_looks.empty() || ini.has("network", "looks")) {
        std::string all;
        for (const auto &l : net_looks)
            all += (all.empty() ? "" : " ") + l.icon + "," + l.color + "," + l.uri;
        ini.set("network", "looks", all);
    }
    if (!net_names.empty() || ini.has("network", "names")) {
        std::string all;
        for (const auto &kv : net_names)
            all += (all.empty() ? "" : " ") + pct_encode(kv.first) + "=" + pct_encode(kv.second);
        ini.set("network", "names", all);
    }
    if (!previous_file_manager.empty() || ini.has("defaults", "previous-file-manager"))
        ini.set("defaults", "previous-file-manager", previous_file_manager);
    if (!previous_file_chooser.empty() || ini.has("defaults", "previous-file-chooser"))
        ini.set("defaults", "previous-file-chooser", previous_file_chooser);
    if (!rail_order.empty() || ini.has("rail", "order"))
        ini.set("rail", "order", rail_order::serialize(rail_order));
}

Settings Settings::load(const std::string &file) {
    Settings s;
    std::string text;
    if (read_file_capped(file, 256 * 1024, text)) {
        Ini ini;
        ini.parse(text);
        s.read_from(ini);
    }
    return s;
}

bool Settings::save(const std::string &file) const {
    Ini ini;
    std::string text;
    if (read_file_capped(file, 256 * 1024, text))
        ini.parse(text);
    write_to(ini);
    if (!make_dirs(path_dirname(file), 0700))
        return false;
    return atomic_write_file(file, ini.serialize(), 0644);
}

} // namespace flo
