#include "harness.h"

#include "core/entry.h"
#include "core/fsutil.h"
#include "core/process.h"
#include "core/updater.h"
#include "core/xdg.h"

#include <cstdlib>
#include <sys/stat.h>
#include <unistd.h>

namespace {

struct EnvGuard {
    std::string name;
    bool had = false;
    std::string old;
    EnvGuard(std::string n, const std::string &val) : name(std::move(n)) {
        if (const char *v = std::getenv(name.c_str())) {
            had = true;
            old = v;
        }
        ::setenv(name.c_str(), val.c_str(), 1);
    }
    ~EnvGuard() {
        if (had)
            ::setenv(name.c_str(), old.c_str(), 1);
        else
            ::unsetenv(name.c_str());
    }
};

} // namespace

TEST(updater_version_comparison_and_tag_validation) {
    CHECK_EQ(flo::updater::normalize_version("v0.0.4"), "0.0.4");
    CHECK_EQ(flo::updater::normalize_version("  V1.2.3  "), "1.2.3");

    CHECK(flo::updater::valid_tag("v0.0.4"));
    CHECK(flo::updater::valid_tag("0.10.2"));
    CHECK(flo::updater::valid_tag("v1.0.0-rc1"));
    CHECK(!flo::updater::valid_tag(""));
    CHECK(!flo::updater::valid_tag("../evil"));
    CHECK(!flo::updater::valid_tag("v1.0.0/extra"));
    CHECK(!flo::updater::valid_tag("v1.0 0"));

    CHECK_EQ(flo::updater::compare_versions("0.0.3", "v0.0.3"), 0);
    CHECK(flo::updater::compare_versions("v0.0.4", "0.0.3") > 0);
    CHECK(flo::updater::compare_versions("0.0.3", "v0.0.4") < 0);
    CHECK(flo::updater::compare_versions("0.10.0", "0.2.9") > 0);
    CHECK(flo::updater::compare_versions("0.0.4-rc1", "0.0.4") < 0);
    CHECK(flo::updater::compare_versions("0.0.4", "0.0.4-rc1") > 0);
    CHECK(flo::updater::compare_versions("0.0.4-rc.10", "0.0.4-rc.2") > 0);
    CHECK_EQ(flo::updater::compare_versions("0.0.4+build.1", "0.0.4+build.2"), 0);
    CHECK(flo::updater::compare_versions("20261220999999.0.1", "0.0.4") > 0);
}

TEST(updater_redirect_url_and_bundle_detection) {
    CHECK_EQ(flo::updater::parse_tag_from_redirect_url("https://github.com/avillagran/flo/releases/tag/v0.0.4"),
             "v0.0.4");
    CHECK_EQ(flo::updater::parse_tag_from_redirect_url("https://github.com/avillagran/flo/releases/tag/v1.2.3?foo=1"),
             "v1.2.3");
    CHECK_EQ(flo::updater::parse_tag_from_redirect_url("https://github.com/avillagran/flo/releases"), "");
    CHECK_EQ(flo::updater::parse_tag_from_redirect_url("https://github.com/avillagran/flo/releases/tag/.."), "");

    CHECK_EQ(flo::updater::macos_app_bundle_for("/Applications/Flo.app/Contents/MacOS/flo"), "/Applications/Flo.app");
    CHECK_EQ(flo::updater::macos_app_bundle_for("/home/user/.local/bin/flo"), "");

    CHECK_EQ(flo::updater::release_asset_name("v0.0.4", "linux", "x86_64"), "flo-0.0.4-linux-x86_64.tar.gz");
    CHECK_EQ(flo::updater::release_asset_name("0.0.4", "macos", "arm64"), "flo-0.0.4-macos-arm64.tar.gz");
}

TEST(updater_state_persistence_and_throttling) {
    const std::string dir = flo_test::private_dir("updater-state");
    const std::string path = flo::path_join(dir, "update-check.json");

    flo::updater::State s;
    CHECK(flo::updater::should_auto_check(s, 1000));

    s.last_check = 1000;
    s.latest_tag = "v0.0.4";
    s.dismissed_tag = "";
    CHECK(flo::updater::save_state(s, path));

    const flo::updater::State loaded = flo::updater::load_state(path);
    CHECK_EQ(loaded.last_check, int64_t(1000));
    CHECK_EQ(loaded.latest_tag, "v0.0.4");
    CHECK_EQ(loaded.dismissed_tag, "");
    CHECK(!flo::updater::should_auto_check(loaded, 1000 + 3600));
    CHECK(flo::updater::should_auto_check(loaded, 1000 + flo::updater::kCheckIntervalSec));

    flo::updater::dismiss_tag("v0.0.4", path);
    const flo::updater::State after_dismiss = flo::updater::load_state(path);
    CHECK_EQ(after_dismiss.dismissed_tag, "v0.0.4");
}

TEST(updater_check_and_dismiss_via_test_hook) {
    const std::string root = flo_test::private_dir("updater-hook");
    const std::string bin_dir = flo::path_join(root, "bin");
    CHECK(flo::make_dirs(bin_dir, 0755));
    const std::string fake_exe = flo_test::write_file(flo::path_join(bin_dir, "flo"), "old");

    EnvGuard tag_guard("FLO_UPDATE_TEST_TAG", "v9.9.9");
    flo::updater::UpdateInfo info;
    std::string err;
    CHECK(flo::updater::check_for_update(info, err, false, "0.0.3", fake_exe));
    CHECK(info.available);
    CHECK_EQ(info.tag, "v9.9.9");
    CHECK_EQ(info.latest_version, "9.9.9");
    CHECK_EQ(info.can_self_update, flo::updater::self_update_enabled());

    // Dismissing hides automatic checks, while manual force still shows it.
    flo::updater::dismiss_tag("v9.9.9");
    CHECK(flo::updater::check_for_update(info, err, false, "0.0.3", fake_exe));
    CHECK(!info.available);
    CHECK(flo::updater::check_for_update(info, err, true, "0.0.3", fake_exe));
    CHECK(info.available);
}

TEST(updater_can_self_update_detects_readonly_dir) {
    const std::string root = flo_test::private_dir("updater-ro");
    const std::string ro_dir = flo::path_join(root, "ro");
    CHECK(flo::make_dirs(ro_dir, 0755));
    const std::string exe = flo_test::write_file(flo::path_join(ro_dir, "flo"), "bin");

    std::string reason;
    if (flo::updater::self_update_enabled()) {
        CHECK(flo::updater::can_self_update(exe, reason));
    } else {
        CHECK(!flo::updater::can_self_update(exe, reason));
        CHECK(!reason.empty());
    }

    CHECK_EQ(::chmod(ro_dir.c_str(), 0555), 0);
    const bool writable = flo::updater::can_self_update(exe, reason);
    ::chmod(ro_dir.c_str(), 0755);
    if (::geteuid() != 0 || !flo::updater::self_update_enabled()) {
        CHECK(!writable);
        CHECK(!reason.empty());
    }

    // Refuse package-manager paths (/usr/*, Nix, Homebrew) and CMake build directories.
    CHECK(!flo::updater::can_self_update("/usr/bin/flo", reason));
    CHECK(!flo::updater::can_self_update("/nix/store/abc-flo/bin/flo", reason));
    CHECK(!flo::updater::can_self_update("/opt/homebrew/Cellar/flo/0.0.3/bin/flo", reason));
    const std::string build_dir = flo::path_join(root, "build");
    CHECK(flo::make_dirs(build_dir, 0755));
    flo_test::write_file(flo::path_join(build_dir, "CMakeCache.txt"), "test");
    const std::string build_exe = flo_test::write_file(flo::path_join(build_dir, "flo"), "bin");
    CHECK(!flo::updater::can_self_update(build_exe, reason));

    // stat_path("/") works cleanly.
    flo::Entry root_entry;
    CHECK(flo::stat_path("/", root_entry, flo::EntryOptions{false}));
    CHECK_EQ(root_entry.name, "/");
    CHECK(root_entry.is_dir);
}

TEST(updater_offline_verified_atomic_install) {
    if (flo::xdg::find_program("curl").empty() || flo::xdg::find_program("tar").empty())
        return;
    const bool has_sha =
        !flo::xdg::find_program("sha256sum").empty() || !flo::xdg::find_program("shasum").empty();
    if (!has_sha)
        return;

    const std::string root = flo_test::private_dir("updater-install");
    const std::string install_prefix = flo::path_join(root, "prefix");
    const std::string bin_dir = flo::path_join(install_prefix, "bin");
    const std::string share_dir = flo::path_join(install_prefix, "share");
    CHECK(flo::make_dirs(bin_dir, 0755));
    CHECK(flo::make_dirs(share_dir, 0755));

    const std::string target_flo = flo_test::write_file(flo::path_join(bin_dir, "flo"), "OLD-FLO");
    const std::string target_thumb = flo_test::write_file(flo::path_join(bin_dir, "flo-thumbnailer"), "OLD-THUMB");

    // Build a release archive matching install.sh's exact layout.
    const std::string ver = "9.8.7";
    const std::string os = flo::updater::host_os();
    const std::string arch = flo::updater::host_arch();
    const std::string stem = "flo-" + ver + "-" + os + "-" + arch;
    const std::string asset = flo::updater::release_asset_name(ver, os, arch);

    const std::string dist_src = flo::path_join(root, "dist-src");
    const std::string pkg_dir = flo::path_join(dist_src, stem);
    CHECK(flo::make_dirs(flo::path_join(pkg_dir, "bin"), 0755));
    CHECK(flo::make_dirs(flo::path_join(pkg_dir, "share/applications"), 0755));
    CHECK(flo::make_dirs(flo::path_join(pkg_dir, "share/icons/hicolor/scalable/apps"), 0755));
    flo_test::write_file(flo::path_join(pkg_dir, "bin/flo"), "NEW-FLO-9.8.7");
    flo_test::write_file(flo::path_join(pkg_dir, "bin/flo-thumbnailer"), "NEW-THUMB-9.8.7");
    flo_test::write_file(flo::path_join(pkg_dir, "share/applications/flo.desktop"), "[Desktop Entry]\nName=Flo\n");
    flo_test::write_file(flo::path_join(pkg_dir, "share/icons/hicolor/scalable/apps/flo.svg"), "<svg/>");

    const std::string repo_dir = flo::path_join(root, "repo");
    CHECK(flo::make_dirs(repo_dir, 0755));
    const std::string tar_path = flo::path_join(repo_dir, asset);
    const std::string sha_path = tar_path + ".sha256";

    CHECK(flo::run_process({"tar", "-czf", tar_path, "-C", dist_src, stem}).ok());

    flo::RunOptions sha_opt;
    sha_opt.cwd = repo_dir;
    std::vector<std::string> sha_cmd = !flo::xdg::find_program("sha256sum").empty()
                                           ? std::vector<std::string>{"sha256sum", asset}
                                           : std::vector<std::string>{"shasum", "-a", "256", asset};
    const flo::ProcessResult sha_res = flo::run_process(sha_cmd, sha_opt);
    CHECK(sha_res.ok());
    flo_test::write_file(sha_path, sha_res.out);

    EnvGuard base_guard("FLO_UPDATE_BASE_URL", "file://" + repo_dir);
    std::string err;
    if (!flo::updater::self_update_enabled()) {
        CHECK(!flo::updater::install_update("v" + ver, target_flo, err));
        CHECK(!err.empty());
        CHECK_EQ(flo_test::read_file(target_flo), "OLD-FLO");
        return;
    }
    CHECK(flo::updater::install_update("v" + ver, target_flo, err));
    CHECK_EQ(err, "");
    CHECK_EQ(flo_test::read_file(target_flo), "NEW-FLO-9.8.7");
    CHECK_EQ(flo_test::read_file(target_thumb), "NEW-THUMB-9.8.7");
    CHECK_EQ(flo_test::read_file(flo::path_join(share_dir, "applications/flo.desktop")),
             "[Desktop Entry]\nName=Flo\n");
    CHECK_EQ(flo_test::read_file(flo::path_join(share_dir, "icons/hicolor/scalable/apps/flo.svg")), "<svg/>");

    // Corrupt checksum must be rejected and leave binaries untouched.
    const std::string bad_repo = flo::path_join(root, "bad-repo");
    CHECK(flo::make_dirs(bad_repo, 0755));
    CHECK(flo::run_process({"cp", tar_path, flo::path_join(bad_repo, asset)}).ok());
    flo_test::write_file(flo::path_join(bad_repo, asset + ".sha256"),
                         "0000000000000000000000000000000000000000000000000000000000000000  " + asset + "\n");
    EnvGuard bad_guard("FLO_UPDATE_BASE_URL", "file://" + bad_repo);
    // Checksum pointing at another path (/dev/null) must be rejected even with a valid hash for /dev/null.
    const std::string trick_repo = flo::path_join(root, "trick-repo");
    CHECK(flo::make_dirs(trick_repo, 0755));
    CHECK(flo::run_process({"cp", tar_path, flo::path_join(trick_repo, asset)}).ok());
    flo_test::write_file(flo::path_join(trick_repo, asset + ".sha256"),
                         "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855  /dev/null\n");
    {
        EnvGuard trick_guard("FLO_UPDATE_BASE_URL", "file://" + trick_repo);
        CHECK(!flo::updater::install_update("v" + ver, target_flo, err));
        CHECK(!err.empty());
    }

    // Archive containing a symlink must be rejected on Linux binary updates.
    const std::string sym_src = flo::path_join(root, "sym-src");
    const std::string sym_pkg = flo::path_join(sym_src, stem);
    CHECK(flo::make_dirs(flo::path_join(sym_pkg, "bin"), 0755));
    CHECK_EQ(::symlink("/etc/hostname", flo::path_join(sym_pkg, "bin/flo").c_str()), 0);
    const std::string sym_repo = flo::path_join(root, "sym-repo");
    CHECK(flo::make_dirs(sym_repo, 0755));
    const std::string sym_tar = flo::path_join(sym_repo, asset);
    CHECK(flo::run_process({"tar", "-czf", sym_tar, "-C", sym_src, stem}).ok());
    flo::RunOptions sym_sha_opt;
    sym_sha_opt.cwd = sym_repo;
    const flo::ProcessResult sym_sha = flo::run_process(sha_cmd, sym_sha_opt);
    CHECK(sym_sha.ok());
    flo_test::write_file(sym_tar + ".sha256", sym_sha.out);
    {
        EnvGuard sym_guard("FLO_UPDATE_BASE_URL", "file://" + sym_repo);
        CHECK(!flo::updater::install_update("v" + ver, target_flo, err));
        CHECK(!err.empty());
        CHECK_EQ(flo_test::read_file(target_flo), "NEW-FLO-9.8.7");
    }
}
