#include "core/plugin_catalog.h"

#include "core/fsutil.h"
#include "core/json.h"
#include "core/plugins.h"
#include "core/process.h"
#include "core/updater.h"
#include "core/xdg.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <sys/stat.h>

namespace flo::plugins {

namespace {

struct CatalogEntry {
    const char *id;
    const char *name;
    const char *description;
    const char *icon;
    const char *group;
    bool arch_specific;
    bool linux_only;
    const char *tested;
};

// Generated from the plugins' manifests (cmake/plugin_catalog.cmake).
#include "plugin_catalog.inc"

constexpr std::size_t kMaxCatalog = 256u << 10;

std::string cache_path() { return path_join(xdg::cache_home(), "flo/plugins.json"); }

// A catalog this Flo understands and that is not older than itself (one
// kept from before an update knows less than the built-in list).
bool parse_catalog(const std::string &text, json::Value &root) {
    return json::parse(text, root, kMaxCatalog) && root.is_object() && root["format"].type == json::Value::Number &&
           int(root["format"].number) == 1 && root["plugins"].is_array() && !root["plugins"].array.empty() &&
           updater::valid_tag(root["flo"].str()) &&
           updater::compare_versions(root["flo"].str(), FLO_VERSION) >= 0;
}

std::string catalog_url() {
    if (const char *v = std::getenv("FLO_PLUGIN_CATALOG_URL"); v && *v)
        return v;
    // A mirror or a test session has no catalog but the built-in one.
    if (std::getenv("FLO_PLUGIN_BASE_URL") || std::getenv("FLO_TEST_RUN"))
        return {};
    const char *repo = std::getenv("FLO_PLUGIN_REPO");
    return "https://raw.githubusercontent.com/" + std::string(repo && *repo ? repo : "avillagran/flo") +
           "/main/plugins/catalog.json";
}

} // namespace

bool CatalogPlugin::beta() const {
    return !updater::valid_tag(tested) || updater::compare_versions(tested, FLO_VERSION) > 0;
}

bool beta_offered() {
    const std::string forced = xdg::test_hook("FLO_TEST_BETA_PLUGINS");
    if (!forced.empty())
        return forced != "0";
#if defined(FLO_NO_BETA_PLUGINS)
    return false;
#else
    return true;
#endif
}

bool fixed_plugins() {
    const std::string forced = xdg::test_hook("FLO_TEST_FIXED_PLUGINS");
    if (!forced.empty())
        return forced != "0";
#if defined(FLO_FIXED_PLUGINS)
    return true;
#else
    return false;
#endif
}

std::vector<CatalogPlugin> catalog() {
    const bool fixed = fixed_plugins();
    std::vector<CatalogPlugin> out;
    for (const auto &c : kCatalog)
        out.push_back({c.id, c.name, c.description, c.icon, c.group, c.arch_specific, c.linux_only, c.tested});
    std::string text;
    json::Value root;
    if (read_file_capped(cache_path(), kMaxCatalog, text, false) && parse_catalog(text, root)) {
        std::vector<std::string> named;
        for (const auto &v : root["plugins"].array) {
            const std::string id = v["id"].str();
            if (!valid_plugin_id(id))
                continue;
            named.push_back(id);
            auto it = std::find_if(out.begin(), out.end(), [&](const CatalogPlugin &p) { return p.id == id; });
            if (it != out.end()) {
                if (!fixed || !it->beta())
                    it->tested = v["tested"].str(); // its texts stay the translated ones
                continue;
            }
            if (fixed)
                continue;
            // Newer than this Flo.
            if (v["name"].str().empty() || (!v["min_flo"].str().empty() &&
                                            updater::compare_versions(v["min_flo"].str(), FLO_VERSION) > 0))
                continue;
            out.push_back({id, v["name"].str(), v["description"].str(), v["icon"].str(), v["group"].str(),
                           v["arch"].str() == "native", v["os"].str() == "linux", v["tested"].str()});
        }
        // Withdrawn.
        out.erase(std::remove_if(out.begin(), out.end(), [&](const CatalogPlugin &p) {
                      return std::find(named.begin(), named.end(), p.id) == named.end();
                  }), out.end());
    }
#if defined(__APPLE__)
    out.erase(std::remove_if(out.begin(), out.end(), [](const CatalogPlugin &p) { return p.linux_only; }), out.end());
#endif
    return out;
}

bool refresh_catalog(int max_age) {
    static std::mutex mutex;
    static std::time_t tried = 0; // a network that fails isn't asked on every visit
    std::lock_guard<std::mutex> lock(mutex);
    const std::string url = catalog_url(), path = cache_path();
    const std::time_t now = std::time(nullptr);
    const auto fresh = [&](std::time_t when) { return when <= now && now - when < max_age; };
    // One kept by an older Flo isn't used, whatever its age.
    const auto kept_is_fresh = [&] {
        struct stat st{};
        std::string text;
        json::Value root;
        return ::stat(path.c_str(), &st) == 0 && fresh(st.st_mtime) &&
               read_file_capped(path, kMaxCatalog, text, false) && parse_catalog(text, root);
    };
    if (url.empty() || (tried && fresh(tried)) || kept_is_fresh())
        return false;
    tried = now;
    RunOptions opt;
    opt.timeout_ms = 10000;
    opt.max_output = kMaxCatalog;
    const std::string proto = std::getenv("FLO_PLUGIN_CATALOG_URL") ? "=https,http,file" : "=https";
    const ProcessResult r = run_process({"curl", "-q", "-fsSL", "--proto", proto, "--proto-redir", "=https",
                                         "--max-time", "8", "--max-filesize", std::to_string(kMaxCatalog), url}, opt);
    json::Value root;
    if (!r.ok() || !parse_catalog(r.out, root))
        return false;
    std::string old;
    read_file_capped(path, kMaxCatalog, old, false);
    return make_dirs(path_dirname(path), 0755) && atomic_write_file(path, r.out, 0644) && old != r.out;
}

} // namespace flo::plugins
