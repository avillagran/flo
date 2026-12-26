#include "harness.h"

#include "core/fsutil.h"
#include "core/plugins.h"
#include "core/process.h"
#include "core/settings.h"

#include <cstdlib>
#include <sys/stat.h>
#include <unistd.h>

using namespace flo;
using namespace flo_test;

TEST(run_process_stdin_data) {
    RunOptions opt;
    opt.stdin_data = "{\"secret\":\"p@ssw0rd\"}\n";
    const ProcessResult r = run_process({"cat"}, opt);
    CHECK(r.ok());
    CHECK_EQ(r.out, opt.stdin_data);
}

TEST(plugins_catalog_install_status_action_remove) {
    const std::string sandbox = private_dir("plugins");
    const std::string old_xdg = std::getenv("XDG_DATA_HOME") ? std::getenv("XDG_DATA_HOME") : "";
    ::setenv("XDG_DATA_HOME", sandbox.c_str(), 1);

    CHECK(!plugins::has_installed_plugins());
    auto list = plugins::list_plugins();
    CHECK(list.size() >= 2);
    bool saw_tc = false, saw_gd = false;
    for (const auto &p : list) {
        if (p.id == "timecapsule") {
            saw_tc = true;
            CHECK(!p.installed);
            CHECK(p.official);
        }
        if (p.id == "gdrive") {
            saw_gd = true;
            CHECK(!p.installed);
            CHECK(p.official);
        }
    }
    CHECK(saw_tc && saw_gd);
    CHECK(plugins::query_all_mounts().empty());

    // Build a fake plugin archive (.tar.gz) in sandbox
    const std::string src = path_join(sandbox, "pkg/demo-plugin");
    CHECK(make_dirs(src, 0755));
    write_file(path_join(src, "manifest.json"),
               "{\"id\":\"demo\",\"name\":\"Demo Plugin\",\"description\":\"Test plugin\","
               "\"version\":\"1.2.3\",\"entry\":\"run.sh\",\"icon\":\"globe\"}");
    const std::string script = path_join(src, "run.sh");
    const std::string marker = path_join(sandbox, "cleanup.marker");
    write_file(script,
               "#!/bin/sh\n"
               "cmd=\"$1\"\n"
               "if [ \"$cmd\" = status ]; then\n"
               "  printf '{\"summary\":\"Connected\",\"mounts\":[{\"id\":\"m1\",\"label\":\"My Drive\","
               "\"path\":\"/tmp/demo-mnt\",\"disconnect_action\":\"unmount\",\"disconnect_payload\":{\"id\":\"m1\"}}],"
               "\"actions\":[{\"id\":\"ping\",\"label\":\"Ping\",\"primary\":true,\"fields\":[{\"name\":\"pw\",\"label\":\"Password\",\"secret\":true}]}]}\\n'\n"
               "elif [ \"$cmd\" = action ]; then\n"
               "  body=$(cat)\n"
               "  printf '{\"ok\":true,\"message\":\"echo:%s\",\"open_path\":\"/tmp/demo-mnt\"}\\n' \"$(printf '%s' \"$body\" | tr -cd 'a-zA-Z0-9:_-')\"\n"
               "elif [ \"$cmd\" = cleanup ]; then\n"
               "  echo cleaned > " + marker + "\n"
               "fi\n");
    ::chmod(script.c_str(), 0755);

    const std::string tarball = path_join(sandbox, "flo-plugin-demo-1.2.3-linux-any.tar.gz");
    const ProcessResult tar_r = run_process({"tar", "-C", path_join(sandbox, "pkg"), "-czf", tarball, "demo-plugin"});
    CHECK(tar_r.ok());

    std::string err, inst_id;
    CHECK(plugins::install_plugin(tarball, "", err, &inst_id));
    CHECK_EQ(inst_id, std::string("demo"));
    CHECK(plugins::has_installed_plugins());

    plugins::PluginInfo info;
    CHECK(plugins::find_plugin("demo", info));
    CHECK(info.installed);
    CHECK_EQ(info.version, std::string("1.2.3"));

    const plugins::PluginStatus st = plugins::query_status(info);
    CHECK(st.ok);
    CHECK_EQ(st.summary, std::string("Connected"));
    CHECK_EQ(st.mounts.size(), std::size_t(1));
    if (!st.mounts.empty()) CHECK_EQ(st.mounts[0].label, std::string("My Drive"));
    CHECK_EQ(st.actions.size(), std::size_t(1));
    if (!st.actions.empty()) {
        CHECK_EQ(st.actions[0].fields.size(), std::size_t(1));
        if (!st.actions[0].fields.empty()) CHECK(st.actions[0].fields[0].secret);
    }

    const auto all_m = plugins::query_all_mounts();
    CHECK_EQ(all_m.size(), std::size_t(1));

    const std::string payload = plugins::build_action_payload("{\"id\":\"m1\"}", {{"pw", "topsecret"}}, {{"auto", true}});
    const plugins::ActionResult ar = plugins::run_action(info, "ping", payload);
    CHECK(ar.ok);
    CHECK(ar.message.find("topsecret") != std::string::npos);
    CHECK_EQ(ar.open_path, std::string("/tmp/demo-mnt"));

    // Switched off: installed, listed, and nothing of it is asked or shown.
    plugins::set_switched_off({"demo"});
    CHECK(plugins::query_all_mounts().empty());
    CHECK(plugins::find_plugin("demo", info));
    CHECK(info.installed);
    CHECK(!info.enabled);
    plugins::set_switched_off({});
    CHECK_EQ(plugins::query_all_mounts().size(), std::size_t(1));

    // A plugin that doesn't know "disable" cleans up instead; one that says
    // why it can't stop stays on.
    CHECK(!exists_nofollow(marker));
    CHECK(plugins::switch_plugin(info, false, err));
    CHECK(exists_nofollow(marker));
    plugins::PluginInfo busy = info;
    busy.entry_path = path_join(sandbox, "busy.sh");
    write_file(busy.entry_path, "#!/bin/sh\n[ \"$1\" = disable ] && { echo '{\"ok\":false,\"error\":\"in use\"}'; exit 1; }\n"
                                "exit 0\n");
    ::chmod(busy.entry_path.c_str(), 0755);
    CHECK(!plugins::switch_plugin(busy, false, err));
    CHECK_EQ(err, std::string("in use"));
    CHECK(plugins::switch_plugin(busy, true, err));

    // A link inside the plugin's folder goes; what it points to stays.
    const std::string kept = path_join(sandbox, "kept");
    CHECK(make_dirs(kept, 0755));
    write_file(path_join(kept, "file.txt"), "mine");
    CHECK(::symlink(kept.c_str(), path_join(info.install_dir, "link").c_str()) == 0);

    // Archives with links are refused, and what is installed stays.
    const std::string bad = path_join(sandbox, "bad.tar.gz");
    CHECK(::symlink(kept.c_str(), path_join(src, "sneaky").c_str()) == 0);
    CHECK(run_process({"tar", "-C", path_join(sandbox, "pkg"), "-czf", bad, "demo-plugin"}).ok());
    CHECK(!plugins::install_plugin(bad, "", err, &inst_id));
    CHECK(plugins::find_plugin("demo", info) && info.installed);
    // Installing over it replaces it.
    CHECK(plugins::install_plugin(tarball, "", err, &inst_id));
    CHECK(::symlink(kept.c_str(), path_join(info.install_dir, "link").c_str()) == 0);

    CHECK(plugins::remove_plugin("demo", err));
    CHECK(exists_nofollow(path_join(kept, "file.txt")));
    CHECK(!exists_nofollow(info.install_dir));
    CHECK(!plugins::has_installed_plugins());
    CHECK(exists_nofollow(marker));

    if (!old_xdg.empty())
        ::setenv("XDG_DATA_HOME", old_xdg.c_str(), 1);
    else
        ::unsetenv("XDG_DATA_HOME");
}

TEST(plugin_switches_round_trip) {
    Settings s;
    CHECK(s.plugin_on("gdrive"));
    s.set_plugin_on("gdrive", false);
    s.set_plugin_on("gdrive", false);
    s.set_plugin_on("localsend", false);
    s.set_plugin_on("two words", false); // not an id: ignored
    s.animations = 0;
    s.restore_session = false;
    s.auto_updates = false;
    const std::string file = path_join(private_dir("switches"), "flo.conf");
    CHECK(s.save(file));
    Settings back = Settings::load(file);
    CHECK_EQ(back.plugins_off.size(), std::size_t(2));
    CHECK(!back.plugin_on("gdrive"));
    CHECK(!back.plugin_on("localsend"));
    CHECK(back.plugin_on("tailscale"));
    CHECK_EQ(back.animations, 0);
    CHECK(!back.restore_session);
    CHECK(!back.auto_updates);
    back.set_plugin_on("gdrive", true);
    back.set_plugin_on("localsend", true);
    CHECK(back.save(file));
    CHECK(Settings::load(file).plugins_off.empty());
}

TEST(plugin_mount_look_and_name_round_trip) {
    const std::string dir = private_dir("plugin-look");
    const std::string file = path_join(dir, "flo.conf");
    Settings s;
    const std::string key = "plugin://gdrive/gdrive-root";
    s.set_net_look(key, "star", "blue");
    s.set_net_name(key, "Mi Google Drive");
    CHECK(s.save(file));

    const Settings loaded = Settings::load(file);
    const auto *look = loaded.net_look(key);
    CHECK(look != nullptr);
    if (look) {
        CHECK_EQ(look->icon, std::string("star"));
        CHECK_EQ(look->color, std::string("blue"));
    }
    CHECK_EQ(loaded.net_name(key), std::string("Mi Google Drive"));
}
