// What plugins do to files (core/plugin_tools.h), with a plugin made here
// and with the packaged ones from a mirror in a folder.
#include "harness.h"

#include "core/fsutil.h"
#include "core/plugin_catalog.h"
#include "core/plugin_tools.h"
#include "core/process.h"
#include "core/updater.h"
#include "core/xdg.h"

#include <chrono>
#include <cstdlib>
#include <sys/stat.h>
#include <thread>

using namespace flo;
using namespace flo_test;

namespace {

struct Env {
    std::string name, old;
    bool had;
    Env(const char *n, const std::string &value) : name(n), had(std::getenv(n) != nullptr) {
        if (had)
            old = std::getenv(n);
        ::setenv(n, value.c_str(), 1);
    }
    ~Env() {
        if (had)
            ::setenv(name.c_str(), old.c_str(), 1);
        else
            ::unsetenv(name.c_str());
    }
};

const char *kManifest = R"({"id":"demo","name":"Demo","version":"1.0","entry":"run.sh","icon":"zap","group":"tool",
 "preview":["demo"],"emblems":{"ancestor":".mark"},
 "tools":[
  {"id":"go","label":"Go","menu":"share","types":["file"],"max":2},
  {"id":"pics","label":"Pics","menu":"tools","types":["image/*",".xyz","sums"],"min":2},
  {"id":"here","label":"Here","menu":"tools","types":["dir"],"folder":true,"ancestor":".mark"},
  {"id":"inside","label":"In","menu":"share","inside_mount":true},
  {"id":"ask","label":"Ask","menu":"tools","message":"Sure?","fields":[{"name":"word","label":"Word"}]},
  {"id":"pick","label":"Pick","menu":"tools","pick":"Looking"},
  {"id":"form","label":"F","menu":"tools","choices":[{"id":"a","label":"A"},{"id":"b","label":"B"}]}]})";

const char *kScript = R"(#!/bin/sh
case "$1 $2" in
  "run go")
    read -r line
    echo '{"event":"progress","text":"half","fraction":0.5}'
    echo 'not json'
    echo '{"event":"progress","text":"unsure"}'
    printf '{"event":"done","message":"ok","select":"/x/y","copy":"c","report":{"title":"T","text":"a\\nb","copy":"r"}}\n';;
  "run error") echo '{"event":"error","error":"no way"}'; exit 1;;
  "run crash") echo 'boom' >&2; exit 3;;
  "run silent") exit 0;;
  "run slow")
    read -r line
    echo '{"event":"progress","text":"started"}'
    read -r stop
    echo "$stop" > "$MARK_FILE"
    exit 130;;
  "run stubborn") trap '' TERM; echo '{"event":"progress","text":"started"}'; exec 0</dev/null; sleep 60 & wait; sleep 60;;
  "targets pick") echo '{"targets":[{"id":"1","label":"One","detail":"d"}],"empty":"none"}';;
  "targets broken") echo '{"ok":false,"error":"not running"}'; exit 1;;
  "emblems ") read -r line; echo '{"emblems":{"a.txt":"modified"}}';;
  "preview ") echo '{"text":"inside"}';;
  "action two") echo '{"ok":true,"next":{"id":"code","title":"Code","fields":[{"name":"code","label":"Code"}]}}';;
  "resume ") : > "$MARK_FILE.resumed";;
  *) echo '{"mounts":[]}';;
esac
)";

const plugins::InstalledTool *tool(const std::string &id) {
    for (const auto &t : plugins::installed_tools())
        if (t.tool.id == id)
            return &t;
    return nullptr;
}

} // namespace

TEST(plugin_tools_declared_and_offered) {
    const std::string root = private_dir("plugin-tools");
    Env data("XDG_DATA_HOME", root);
    CHECK(plugins::installed_tools().empty());
    const std::string dir = path_join(root, "flo/plugins/demo");
    CHECK(make_dirs(dir, 0755));
    write_file(path_join(dir, "manifest.json"), kManifest);
    write_file(path_join(dir, "run.sh"), kScript);
    ::chmod(path_join(dir, "run.sh").c_str(), 0755);
    plugins::forget_active_plugins();
    CHECK_EQ(plugins::installed_tools().size(), std::size_t(7));
    if (plugins::installed_tools().size() != 7)
        return;

    using Items = std::vector<plugins::ToolItem>;
    const Items file = {{"/d/a.TXT", "text/plain", false}}, folder = {{"/d/f", "", true}};
    auto offered = [&](const char *id, const Items &items, const std::string &where = "/d",
                       const std::vector<plugins::PluginMount> &mounts = {}) {
        return plugins::tool_applies(*tool(id), items, where, mounts);
    };
    CHECK(tool("go")->tool.share && !tool("pics")->tool.share);
    CHECK(offered("go", file));
    CHECK(!offered("go", folder));
    CHECK(!offered("go", {}));
    CHECK(!offered("go", {file[0], file[0], file[0]}));
    CHECK(!offered("pics", {{"/d/a.png", "image/png", false}}));
    CHECK(offered("pics", {{"/d/a.png", "image/png", false}, {"/d/B.XYZ", "", false}, {"/d/Sums", "", false}}));
    CHECK(!offered("pics", {{"/d/a.png", "image/png", false}, file[0]}));

    const std::string tree = path_join(root, "tree/sub");
    CHECK(make_dirs(tree, 0755));
    CHECK(!offered("here", {}, tree));
    CHECK(!plugins::has_emblems(tree));
    CHECK(make_dirs(path_join(root, "tree/.mark"), 0755));
    CHECK(offered("here", {}, tree));
    CHECK(plugins::has_emblems(tree));
    const auto marks = plugins::query_emblems(tree);
    CHECK(marks.size() == 1 && marks.count("a.txt") && marks.at("a.txt") == "modified");

    plugins::PluginMount m;
    m.plugin_id = "demo";
    m.path = "/m/drive";
    CHECK(!offered("inside", file, "/d", {m}));
    CHECK(offered("inside", {{"/m/drive/x", "", false}}, "/m/drive", {m}));
    CHECK(!offered("inside", {{"/m/drive2/x", "", false}}, "/m/drive2", {m}));
    m.plugin_id = "other";
    CHECK(!offered("inside", {{"/m/drive/x", "", false}}, "/m/drive", {m}));

    CHECK(tool("ask")->tool.asks && tool("ask")->tool.form.fields.size() == 1);
    CHECK(!tool("go")->tool.asks);
    CHECK_EQ(tool("form")->tool.choices.size(), std::size_t(2));
    CHECK(plugins::has_preview("/d/x.DEMO") && !plugins::has_preview("/d/demo"));
    CHECK_EQ(plugins::preview_text("/d/x.demo"), std::string("inside"));

    // Off: nothing of it is offered.
    plugins::set_switched_off({"demo"});
    CHECK(plugins::installed_tools().empty() && !plugins::has_emblems(tree) && !plugins::has_preview("/d/x.demo"));
    plugins::set_switched_off({});
    CHECK_EQ(plugins::installed_tools().size(), std::size_t(7));
}

TEST(plugin_tools_run_progress_cancel_and_fail) {
    const std::string root = private_dir("plugin-run");
    Env mark("MARK_FILE", path_join(root, "mark"));
    plugins::PluginInfo p;
    p.id = "demo";
    p.installed = true;
    p.install_dir = root;
    p.entry_path = write_file(path_join(root, "run.sh"), kScript);
    ::chmod(p.entry_path.c_str(), 0755);
    const std::string request = plugins::tool_request({"/a \"b\"\n"}, "/d", "t", "{\"k\":true}");
    CHECK_EQ(request.find('\n'), request.size() - 1); // one line, whatever the names

    std::vector<std::pair<std::string, double>> seen;
    CancelToken go;
    auto r = plugins::run_tool(p, "go", request, go, [&](const std::string &t, double f) { seen.emplace_back(t, f); });
    CHECK(r.ok && !r.cancelled);
    CHECK_EQ(r.message, std::string("ok"));
    CHECK_EQ(r.select, std::string("/x/y"));
    CHECK_EQ(r.report_text, std::string("a\nb"));
    CHECK_EQ(r.report_copy, std::string("r"));
    CHECK_EQ(seen.size(), std::size_t(2));
    if (seen.size() == 2)
        CHECK(seen[0].second == 0.5 && seen[1].second < 0);

    auto quiet = [](const std::string &, double) {};
    r = plugins::run_tool(p, "error", request, go, quiet);
    CHECK(!r.ok && r.error == "no way");
    r = plugins::run_tool(p, "crash", request, go, quiet);
    CHECK(!r.ok && !r.error.empty());
    r = plugins::run_tool(p, "silent", request, go, quiet);
    CHECK(!r.ok && !r.error.empty());
    plugins::PluginInfo gone = p;
    gone.entry_path = path_join(root, "none");
    r = plugins::run_tool(gone, "go", request, go, quiet);
    CHECK(!r.ok && !r.error.empty());

    // Cancelled: told to stop, and ended by force when it doesn't.
    for (const char *id : {"slow", "stubborn"}) {
        CancelToken stop;
        const auto t0 = std::chrono::steady_clock::now();
        r = plugins::run_tool(p, id, request, stop, [&](const std::string &, double) { stop.cancel(); });
        CHECK(r.cancelled && !r.ok);
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(8));
    }
    CHECK(read_file(path_join(root, "mark")).find("stop") != std::string::npos);

    CHECK_EQ(plugins::query_targets(p, "pick", request).targets.size(), std::size_t(1));
    CHECK_EQ(plugins::query_targets(p, "broken", request).error, std::string("not running"));
    const auto two = plugins::run_action(p, "two", "{}");
    CHECK(two.ok && two.has_next && two.next.id == "code" && two.next.fields.size() == 1);
}

TEST(packaged_plugins_install_update_and_resume) {
    if (xdg::find_program("python3").empty() || xdg::find_program("curl").empty())
        return;
    const std::string root = private_dir("plugin-mirror"), mirror = path_join(root, "mirror");
    Env data("XDG_DATA_HOME", path_join(root, "data")), url("FLO_PLUGIN_BASE_URL", "file://" + mirror),
        mark("MARK_FILE", path_join(root, "mark")), nopyc("PYTHONDONTWRITEBYTECODE", "1"),
        betas("FLO_TEST_BETA_PLUGINS", "1");
    RunOptions o;
    o.timeout_ms = 60000;
    const auto packed = run_process({"python3", std::string(FLO_SOURCE_DIR) + "/tools/package-plugins.py",
                                     FLO_VERSION, mirror}, o);
    CHECK(packed.ok());

    // Every plugin that isn't compiled is there under the name Flo asks for,
    // installs, and tells its state from its own folder.
    std::string err;
    std::vector<std::thread> asked;
    std::vector<plugins::PluginInfo> infos;
    for (const auto &p : plugins::list_plugins()) {
        if (p.arch_specific)
            continue;
        const bool ok = plugins::install_plugin(p.id, "", err);
        if (!ok)
            fail(__FILE__, __LINE__, p.id + ": " + err);
        plugins::PluginInfo got;
        CHECK(plugins::find_plugin(p.id, got) && got.installed && !got.outdated());
        CHECK(!got.group.empty());
        infos.push_back(got);
    }
    CHECK_EQ(infos.size(), std::size_t(27));
    std::vector<plugins::PluginStatus> st(infos.size());
    for (std::size_t i = 0; i < infos.size(); ++i)
        asked.emplace_back([&, i] { st[i] = plugins::query_status(infos[i], 30000); });
    for (auto &t : asked)
        t.join();
    for (std::size_t i = 0; i < infos.size(); ++i)
        if (!st[i].ok || st[i].summary.empty())
            fail(__FILE__, __LINE__, infos[i].id + ": " + st[i].error);

    // An older one is brought up to this Flo; its folder is replaced whole.
    plugins::PluginInfo sums;
    CHECK(plugins::find_plugin("checksums", sums));
    const std::string manifest = path_join(sums.install_dir, "manifest.json");
    std::string text = read_file(manifest);
    const std::string now = std::string("\"version\": \"") + FLO_VERSION + "\"";
    CHECK(text.find(now) != std::string::npos);
    text.replace(text.find(now), now.size(), "\"version\": \"0.0.1\"");
    CHECK(atomic_write_file(manifest, text, 0644));
    CHECK(plugins::find_plugin("checksums", sums) && sums.outdated());
    CHECK_EQ(plugins::update_plugins(), 1);
    CHECK(plugins::find_plugin("checksums", sums) && !sums.outdated());

    // A download that was changed on the way is refused.
    const std::string tar = path_join(mirror, std::string("flo-plugin-git-") + FLO_VERSION + "-linux-any.tar.gz");
    CHECK(atomic_write_file(tar, read_file(tar) + "x", 0644));
    CHECK(!plugins::install_plugin("git", "", err));
    CHECK(err.find("SHA-256") != std::string::npos);
    plugins::PluginInfo git;
    CHECK(plugins::find_plugin("git", git) && git.installed);

    // `resume` reaches the ones that ask for it.
    const std::string dir = path_join(plugins::plugins_dir(), "demo");
    CHECK(make_dirs(dir, 0755));
    write_file(path_join(dir, "manifest.json"),
               "{\"id\":\"demo\",\"name\":\"Demo\",\"version\":\"1\",\"entry\":\"run.sh\",\"resume\":true}");
    ::chmod(write_file(path_join(dir, "run.sh"), kScript).c_str(), 0755);
    plugins::resume_plugins();
    CHECK(exists_nofollow(path_join(root, "mark.resumed")));
}

TEST(plugin_catalog_marks_betas_and_follows_the_repository) {
    if (xdg::find_program("curl").empty())
        return;
    const std::string root = private_dir("plugin-catalog"), served = path_join(root, "catalog.json"),
                      cache = path_join(root, "cache/flo/plugins.json");
    Env live("FLO_TEST_FIXED_PLUGINS", "0"); // also when a package's build runs the tests
    Env data("XDG_DATA_HOME", path_join(root, "data")), cached("XDG_CACHE_HOME", path_join(root, "cache")),
        url("FLO_PLUGIN_CATALOG_URL", "file://" + served);
    const auto get = [](const char *id) {
        plugins::PluginInfo p;
        plugins::find_plugin(id, p);
        return p;
    };
    std::string err;

    // Built in: a package leaves the betas out and says why.
    {
        Env betas("FLO_TEST_BETA_PLUGINS", "0");
        CHECK(get("phone").offered && !get("phone").beta);
        CHECK(!get("dropbox").offered && get("dropbox").beta);
        CHECK(!plugins::install_plugin("dropbox", FLO_VERSION, err));
        CHECK(err.find("beta") != std::string::npos);
    }
    Env betas("FLO_TEST_BETA_PLUGINS", "1");
    CHECK(get("dropbox").offered && get("dropbox").beta);

    // What the repository says now: tested, tested with a later Flo only,
    // new ones, and the ones withdrawn.
    const auto serve = [&](const std::string &flo) {
        atomic_write_file(served, "{\"format\":1,\"flo\":\"" + flo + "\",\"plugins\":[{\"id\":\"dropbox\",\"tested\":\"" FLO_VERSION
                           "\"},{\"id\":\"phone\"},{\"id\":\"git\",\"tested\":\"999.0\"},"
                           "{\"id\":\"fresh\",\"name\":\"Fresh\",\"group\":\"tool\",\"arch\":\"any\",\"icon\":\"zap\"},"
                           "{\"id\":\"later\",\"name\":\"Later\",\"min_flo\":\"999.0\"},{\"id\":\"../bad\",\"name\":\"Bad\"}]}", 0644);
    };
    serve(FLO_VERSION);
    CHECK(plugins::refresh_catalog(0));
    CHECK(!get("dropbox").beta && get("dropbox").name == "Dropbox" && !get("dropbox").description.empty());
    CHECK(get("phone").beta && get("git").beta);
    CHECK(get("fresh").official && get("fresh").beta && get("fresh").name == "Fresh");
    CHECK(get("later").id.empty() && get("gdrive").id.empty());
    CHECK_EQ(plugins::list_plugins().size(), std::size_t(4));
    CHECK(!plugins::refresh_catalog(0)); // nothing new

    // Broken or older than this Flo: the last good one, or the built-in list.
    const std::string good = read_file(cache);
    atomic_write_file(served, "<html>", 0644);
    CHECK(!plugins::refresh_catalog(0));
    CHECK_EQ(read_file(cache), good);
    serve("0.0.1");
    CHECK(!plugins::refresh_catalog(0));
    CHECK(atomic_write_file(cache, read_file(served), 0644));
    CHECK(!get("phone").beta && get("gdrive").official);
}

// A distribution package: the list fetched takes plugins out and nothing else,
// and no plugin of another version gets in.
TEST(plugins_of_a_package_are_the_ones_it_was_reviewed_with) {
    if (xdg::find_program("curl").empty())
        return;
    const std::string root = private_dir("plugin-fixed"), cache = path_join(root, "cache/flo/plugins.json"),
                      mirror = path_join(root, "mirror");
    Env data("XDG_DATA_HOME", path_join(root, "data")), cached("XDG_CACHE_HOME", path_join(root, "cache")),
        fixed("FLO_TEST_FIXED_PLUGINS", "1"), betas("FLO_TEST_BETA_PLUGINS", "0"),
        from("FLO_PLUGIN_BASE_URL", "file://" + mirror);
    const auto get = [](const char *id) {
        plugins::PluginInfo p;
        plugins::find_plugin(id, p);
        return p;
    };
    const auto offered = [] {
        std::size_t n = 0;
        for (const auto &p : plugins::list_plugins())
            n += p.offered;
        return n;
    };
    const std::size_t reviewed = offered();
    CHECK(reviewed >= 21);
    CHECK(make_dirs(path_dirname(cache), 0755) && make_dirs(mirror, 0755));

    // Left by any Flo, also a newer one of the user's own.
    const auto keep = [&](const std::string &plugins) {
        CHECK(atomic_write_file(cache, "{\"format\":1,\"flo\":\"999.0\",\"plugins\":[" + plugins + "]}", 0644));
    };
    const std::string name = get("git").name;
    keep("{\"id\":\"dropbox\",\"tested\":\"0.0.1\"},{\"id\":\"fresh\",\"name\":\"Fresh\",\"group\":\"tool\","
         "\"arch\":\"any\",\"tested\":\"0.0.1\"},{\"id\":\"git\",\"name\":\"Other\",\"tested\":\"0.0.1\"},"
         "{\"id\":\"pdf\"},{\"id\":\"convert\",\"tested\":\"999.0\"},{\"id\":\"checksums\",\"tested\":\"yes\"}");
    CHECK(get("dropbox").beta && !get("dropbox").offered);
    CHECK(get("fresh").id.empty());
    CHECK(get("git").offered && get("git").name == name);
    CHECK(!get("pdf").offered && !get("convert").offered && !get("checksums").offered); // beta again
    CHECK(get("gdrive").id.empty());                                                    // withdrawn
    CHECK_EQ(offered(), std::size_t(1));
    std::string err;
    CHECK(!plugins::install_plugin("dropbox", "", err) && err.find("beta") != std::string::npos);
    CHECK(!plugins::install_plugin("fresh", "", err) && err.find("Unknown") != std::string::npos);
    CHECK(!plugins::install_plugin("gdrive", "", err) && err.find("Unknown") != std::string::npos);

    // Only this version's archive, and never the latest instead.
    CHECK(!plugins::install_plugin("git", "999.0", err) && err.find("own version") != std::string::npos);
    CHECK(!plugins::install_plugin("git", "", err));
    CHECK(err.find(std::string("flo-plugin-git-") + FLO_VERSION) != std::string::npos);
    CHECK(!plugins::install_plugin("git", "../x", err) && err.find("Invalid version") != std::string::npos);

    // A beta installed by another build stays, and isn't updated from here.
    const std::string dir = path_join(plugins::plugins_dir(), "dropbox");
    CHECK(make_dirs(dir, 0755));
    write_file(path_join(dir, "manifest.json"),
               "{\"id\":\"dropbox\",\"name\":\"Dropbox\",\"version\":\"0.0.1\",\"entry\":\"run.sh\"}");
    write_file(path_join(dir, "run.sh"), "#!/bin/sh\n");
    CHECK(::chmod(path_join(dir, "run.sh").c_str(), 0755) == 0);
    CHECK(get("dropbox").installed && get("dropbox").offered && !get("dropbox").outdated());
    CHECK(!plugins::install_plugin("dropbox", FLO_VERSION, err) && err.find("beta") != std::string::npos);
    {
        Env all("FLO_TEST_BETA_PLUGINS", "1");
        CHECK(get("dropbox").outdated());
    }
}

// The checksum has to be of the archive asked for.
TEST(plugins_refuse_a_checksum_of_another_file) {
    const std::string root = private_dir("plugin-sum"), file = path_join(root, "a.tar.gz"), sum = file + ".sha256";
    const std::string empty = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
    write_file(file, "x");
    std::string err;
    write_file(sum, empty + "  /dev/null\n");
    CHECK(!updater::check_sha256(file, sum, "a.tar.gz", err));
    CHECK(atomic_write_file(sum, empty + "  a.tar.gz\n", 0644));
    CHECK(!updater::check_sha256(file, sum, "a.tar.gz", err) && err.find("SHA-256") != std::string::npos);
    CHECK(atomic_write_file(file, "", 0644));
    CHECK(updater::check_sha256(file, sum, "a.tar.gz", err));
}
