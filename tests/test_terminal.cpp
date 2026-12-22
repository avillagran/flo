#include "harness.h"

#include "core/fsutil.h"
#include "core/terminal.h"
#include "core/xdg.h"

#include <map>
#include <string>
#include <vector>

namespace {

std::function<std::string(const std::string &)> fake_finder(const std::map<std::string, std::string> &progs) {
    return [progs](const std::string &name) -> std::string {
        auto it = progs.find(name);
        return it == progs.end() ? std::string() : it->second;
    };
}

} // namespace

TEST(terminal_resolve_dir_handles_dirs_files_uris_and_virtuals) {
    const std::string root = flo_test::private_dir("term-dir");
    const std::string sub = flo::path_join(root, "alpha beta");
    CHECK(flo::make_dirs(sub, 0755));
    const std::string file = flo_test::write_file(flo::path_join(sub, "note.txt"), "hi");

    CHECK_EQ(flo::terminal::resolve_dir(sub), sub);
    CHECK_EQ(flo::terminal::resolve_dir(file), sub);
    CHECK_EQ(flo::terminal::resolve_dir("file://" + flo::path_join(root, "alpha%20beta")), sub);
    CHECK_EQ(flo::terminal::resolve_dir("recent://"), flo::xdg::home());
    CHECK_EQ(flo::terminal::resolve_dir("starred://"), flo::xdg::home());
    CHECK_EQ(flo::terminal::resolve_dir(""), flo::xdg::home());
    CHECK_EQ(flo::terminal::resolve_dir(flo::path_join(root, "does-not-exist")), flo::xdg::home());
}

TEST(terminal_command_for_explicit_dir_flags) {
    const std::string dir = "/tmp/my project";
    {
        const auto cmd = flo::terminal::command_for("/usr/share/omarchy/bin/omarchy-launch-terminal", dir);
        CHECK_EQ(cmd.size(), std::size_t(2));
        CHECK_EQ(cmd[0], "/usr/share/omarchy/bin/omarchy-launch-terminal");
        CHECK_EQ(cmd[1], "--dir=" + dir);
    }
    {
        const auto cmd = flo::terminal::command_for("/usr/bin/xdg-terminal-exec", dir);
        CHECK_EQ(cmd.size(), std::size_t(2));
        CHECK_EQ(cmd[0], "/usr/bin/xdg-terminal-exec");
        CHECK_EQ(cmd[1], "--dir=" + dir);
    }
    {
        const auto cmd = flo::terminal::command_for("/usr/bin/ghostty", dir);
        CHECK_EQ(cmd.size(), std::size_t(3));
        CHECK_EQ(cmd[1], "--gtk-single-instance=false");
        CHECK_EQ(cmd[2], "--working-directory=" + dir);
    }
    {
        const auto cmd = flo::terminal::command_for("/usr/bin/alacritty", dir);
        CHECK_EQ(cmd.size(), std::size_t(3));
        CHECK_EQ(cmd[1], "--working-directory");
        CHECK_EQ(cmd[2], dir);
    }
    {
        const auto cmd = flo::terminal::command_for("/usr/bin/kitty", dir);
        CHECK_EQ(cmd.size(), std::size_t(3));
        CHECK_EQ(cmd[1], "--directory");
        CHECK_EQ(cmd[2], dir);
    }
    {
        const auto cmd = flo::terminal::command_for("/usr/bin/wezterm", dir);
        CHECK_EQ(cmd.size(), std::size_t(4));
        CHECK_EQ(cmd[1], "start");
        CHECK_EQ(cmd[2], "--cwd");
        CHECK_EQ(cmd[3], dir);
    }
    {
        const auto cmd = flo::terminal::command_for("/usr/bin/konsole", dir);
        CHECK_EQ(cmd.size(), std::size_t(3));
        CHECK_EQ(cmd[1], "--workdir");
        CHECK_EQ(cmd[2], dir);
    }
    {
        const auto cmd = flo::terminal::command_for("/usr/bin/ptyxis", dir);
        CHECK_EQ(cmd.size(), std::size_t(4));
        CHECK_EQ(cmd[1], "--new-window");
        CHECK_EQ(cmd[2], "--working-directory");
        CHECK_EQ(cmd[3], dir);
    }
    // Legacy xdg-terminal-exec script without --dir omits --dir=.
    {
        const std::string root = flo_test::private_dir("term-legacy-xte");
        const std::string script = flo_test::write_file(flo::path_join(root, "xdg-terminal-exec"), "#!/bin/sh\nexec xterm\n");
        const auto cmd = flo::terminal::command_for(script, dir);
        CHECK_EQ(cmd.size(), std::size_t(1));
        CHECK_EQ(cmd[0], script);
    }
}

TEST(terminal_linux_command_precedence) {
    const std::string dir = "/tmp/work";

    // Live Omarchy session prefers omarchy-launch-terminal --dir=<dir>.
    {
        auto find = fake_finder({
            {"uwsm-app", "/usr/bin/uwsm-app"},
            {"/usr/share/omarchy/bin/omarchy-launch-terminal", "/usr/share/omarchy/bin/omarchy-launch-terminal"},
            {"xdg-terminal-exec", "/usr/bin/xdg-terminal-exec"},
            {"ghostty", "/usr/bin/ghostty"},
        });
        const auto cmd = flo::terminal::linux_command(dir, find, "ghostty", true);
        CHECK_EQ(cmd.size(), std::size_t(2));
        CHECK_EQ(cmd[0], "/usr/share/omarchy/bin/omarchy-launch-terminal");
        CHECK_EQ(cmd[1], "--dir=" + dir);
    }

    // Outside Omarchy session, prefers xdg-terminal-exec --dir=<dir>.
    {
        auto find = fake_finder({
            {"xdg-terminal-exec", "/usr/bin/xdg-terminal-exec"},
            {"ghostty", "/usr/bin/ghostty"},
        });
        const auto cmd = flo::terminal::linux_command(dir, find, "ghostty", false);
        CHECK_EQ(cmd.size(), std::size_t(2));
        CHECK_EQ(cmd[0], "/usr/bin/xdg-terminal-exec");
        CHECK_EQ(cmd[1], "--dir=" + dir);
    }

    // Without xdg-terminal-exec, honors $TERMINAL (including extra flags) with explicit dir flag.
    {
        auto find = fake_finder({
            {"kitty", "/usr/bin/kitty"},
            {"ghostty", "/usr/bin/ghostty"},
        });
        const auto cmd = flo::terminal::linux_command(dir, find, "kitty -1", false);
        CHECK_EQ(cmd.size(), std::size_t(4));
        CHECK_EQ(cmd[0], "/usr/bin/kitty");
        CHECK_EQ(cmd[1], "-1");
        CHECK_EQ(cmd[2], "--directory");
        CHECK_EQ(cmd[3], dir);
    }

    // Falls back to installed common terminals if neither wrapper nor $TERMINAL exists.
    {
        auto find = fake_finder({{"foot", "/usr/bin/foot"}});
        const auto cmd = flo::terminal::linux_command(dir, find, "", false);
        CHECK_EQ(cmd.size(), std::size_t(3));
        CHECK_EQ(cmd[0], "/usr/bin/foot");
        CHECK_EQ(cmd[1], "--working-directory");
        CHECK_EQ(cmd[2], dir);
    }

    // Empty when no terminal exists.
    CHECK(flo::terminal::linux_command(dir, fake_finder({}), "", false).empty());
}

TEST(terminal_rewrite_ghostty_single_instance) {
    const std::string dir = "/home/avillagran/Work/flo";
    {
        const auto out = flo::terminal::rewrite_ghostty_single_instance(
            {"ghostty", "--gtk-single-instance=true", "--working-directory=" + dir}, dir);
        CHECK_EQ(out.size(), std::size_t(3));
        CHECK_EQ(out[0], "ghostty");
        CHECK_EQ(out[1], "--gtk-single-instance=false");
        CHECK_EQ(out[2], "--working-directory=" + dir);
    }
    // Adds --working-directory if omitted.
    {
        const auto out =
            flo::terminal::rewrite_ghostty_single_instance({"/usr/bin/ghostty", "--gtk-single-instance=true"}, dir);
        CHECK_EQ(out.size(), std::size_t(3));
        CHECK_EQ(out[1], "--gtk-single-instance=false");
        CHECK_EQ(out[2], "--working-directory=" + dir);
    }
    // Non-ghostty or already false: untouched (returns empty).
    CHECK(flo::terminal::rewrite_ghostty_single_instance({"alacritty", "--working-directory", dir}, dir).empty());
    CHECK(flo::terminal::rewrite_ghostty_single_instance(
              {"ghostty", "--gtk-single-instance=false", "--working-directory=" + dir}, dir)
              .empty());
}
