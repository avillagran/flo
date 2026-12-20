#include "ui/util.h"

#include "core/fsutil.h"
#include "core/trash.h"
#include "core/uri.h"
#include "core/xdg.h"

#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/icons.h"

#include <FL/Fl.H>

#include <gio/gio.h>

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>

namespace flo::ui {

void defer(std::function<void()> fn) {
    auto *heap = new std::function<void()>(std::move(fn));
    Fl::add_timeout(0, [](void *d) {
        auto *f = static_cast<std::function<void()> *>(d);
        (*f)();
        delete f;
    }, heap);
}

std::string FolderModel::path(int i) const {
    if (i < 0 || i >= int(entries.size()))
        return {};
    const std::string &n = entries[size_t(i)].name;
    return !n.empty() && n[0] == '/' ? n : path_join(base, n);
}

int FolderModel::index_of_name(const std::string &name) const {
    for (size_t i = 0; i < entries.size(); ++i)
        if (entries[i].name == name || display_name(entries[i]) == name)
            return int(i);
    return -1;
}

int FolderModel::index_of_path(const std::string &p) const {
    if (p.empty())
        return -1;
    for (int i = 0; i < count(); ++i)
        if (path(i) == p)
            return i;
    return -1;
}

std::string display_name(const Entry &e) {
    auto slash = e.name.rfind('/');
    return slash == std::string::npos ? e.name : e.name.substr(slash + 1);
}

// Folio's per-type glyphs (FileRow.qml): pictures, videos and music for
// media, the documents page for PDFs and text, a plain page for the rest.
std::string kind_icon(const Entry &e) {
    if (e.is_dir)
        return "folder";
    switch (e.kind) {
    case Kind::Image: return "pictures";
    case Kind::Video: return "videos";
    case Kind::Audio: return "music";
    case Kind::Pdf:
    case Kind::Text: return "documents";
    default: return "file";
    }
}

fo::Rgb kind_color(const Entry &e) {
    const fo::Theme &t = fo::theme();
    if (e.is_dir)
        return t.accent();
    switch (e.kind) {
    case Kind::Pdf: return t.red();
    case Kind::Text: return t.blue();
    case Kind::Audio: return t.magenta();
    case Kind::Video: return t.orange();
    case Kind::Archive: return t.yellow();
    case Kind::Image: return t.cyan();
    default: return t.secondary_foreground();
    }
}

std::string size_text(const Entry &e) {
    if (e.is_dir)
        return e.item_count < 0 ? std::string() : fo::trn("%n items", e.item_count);
    return fo::i18n::format_size(uint64_t(std::max<int64_t>(0, e.size)));
}

std::string when_text(int64_t mtime_ns) {
    if (mtime_ns <= 0)
        return {};
    return fo::i18n::format_when(std::time_t(mtime_ns / 1000000000));
}

void apply_look(const Settings &s) {
    // Files: Square is 0, Rounded rounds every widget, Omarchy follows
    // Hyprland's decoration:rounding.
    const int radius = s.corners == "square" ? 0 : s.corners == "rounded" ? 8 : -1;
    fo::theme_overrides(radius, s.local_theme);
}

std::string place_icon(const std::string &icon) {
    static const std::map<std::string, std::string> m = {
        // Folio's names (its icon line); Files' extra places keep theirs.
        {"home", "home"},          {"documents", "documents"}, {"downloads", "downloads"},
        {"pictures", "pictures"},  {"music", "music"},         {"videos", "videos"},
        {"desktop", "folder"},     {"templates", "file-plus"}, {"public", "share-2"},
        {"dropbox", "cloud"},      {"recent", "recent"},       {"trash", "trash"},
        {"drive", "drive"},        {"removable", "drive"},     {"network", "tailnet"},
        {"omarchy", "settings"},
    };
    auto it = m.find(icon);
    return it == m.end() ? "folder" : it->second;
}

std::string tilde(const std::string &path) {
    const std::string home = xdg::home();
    if (path == home)
        return "~";
    if (path_inside(path, home))
        return "~" + path.substr(home.size());
    return path;
}

// Nerd Font glyphs draw wider than their advance and touch the next
// letter after one space; two no-break spaces leave a visible gap.
static const char *const kGlyphGap = "\xC2\xA0\xC2\xA0";

std::string home_label(bool plain) {
    static const std::string user = [] {
        std::string u = g_get_user_name() ? g_get_user_name() : "";
        return u.empty() ? path_basename(xdg::home()) : u;
    }();
    if (plain || !fo::glyph::available())
        return user;
    return std::string(fo::glyph::for_icon("home")) + kGlyphGap + user;
}

std::string location_label(const std::string &name, const std::string &icon) {
    const char *g = fo::glyph::available() ? fo::glyph::for_icon(icon) : "";
    return *g ? std::string(g) + kGlyphGap + name : name;
}

std::string expand_typed(const std::string &text, const std::string &cwd) {
    std::string t = text;
    while (!t.empty() && (t.back() == ' ' || t.back() == '\n'))
        t.pop_back();
    while (!t.empty() && t.front() == ' ')
        t.erase(0, 1);
    if (t.empty())
        return {};
    std::string p = uri_to_path(t);
    if (!p.empty())
        return clean_path(p);
    if (t == "~")
        return xdg::home();
    if (t.compare(0, 2, "~/") == 0)
        return clean_path(xdg::home() + t.substr(1));
    if (t[0] == '/')
        return clean_path(t);
    return clean_path(path_join(cwd, t));
}

bool in_trash_folder(const std::string &path) { return trash::in_trash(path); }

bool spawn_detached(const std::vector<std::string> &argv, const std::string &cwd) {
    if (argv.empty())
        return false;
    std::vector<char *> args;
    for (const auto &a : argv)
        args.push_back(const_cast<char *>(a.c_str()));
    args.push_back(nullptr);
    // Resolve fallback cwd and check Flo's private LIBDECOR_PLUGIN_DIR before fork.
    const std::string fallback_cwd = xdg::home();
    bool unset_libdecor = false;
    if (const char *ld = std::getenv("LIBDECOR_PLUGIN_DIR"); ld && std::strstr(ld, "/flo-libdecor-") != nullptr)
        unset_libdecor = true;

    // Close-on-exec pipe carries grandchild execvp errno back to caller.
    int errpipe[2] = {-1, -1};
    if (pipe(errpipe) != 0)
        return false;
    fcntl(errpipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(errpipe[1], F_SETFD, FD_CLOEXEC);

    pid_t pid = fork();
    if (pid < 0) {
        close(errpipe[0]);
        close(errpipe[1]);
        return false;
    }
    if (pid == 0) {
        close(errpipe[0]);
        // The grandchild runs the program in its own session; the child exits
        // at once so nothing is left for Flo to reap.
        pid_t gp = fork();
        if (gp != 0) {
            if (gp < 0) {
                int e = errno;
                (void)write(errpipe[1], &e, sizeof e);
            }
            close(errpipe[1]);
            _exit(gp < 0 ? 1 : 0);
        }
        setsid();
        signal(SIGPIPE, SIG_DFL);
        if (unset_libdecor)
            unsetenv("LIBDECOR_PLUGIN_DIR");
        int null = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null >= 0) {
            dup2(null, 0);
            dup2(null, 1);
        }
        for (int fd = 3; fd < 1024; ++fd)
            if (fd != errpipe[1])
                close(fd);
        if (!cwd.empty() && chdir(cwd.c_str()) != 0 && !fallback_cwd.empty())
            (void)chdir(fallback_cwd.c_str());
        execvp(args[0], args.data());
        int e = errno;
        (void)write(errpipe[1], &e, sizeof e);
        close(errpipe[1]);
        _exit(127);
    }
    close(errpipe[1]);
    int status = 0;
    waitpid(pid, &status, 0);
    int child_err = 0;
    ssize_t n = read(errpipe[0], &child_err, sizeof child_err);
    close(errpipe[0]);
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0))
        return false;
    return n == 0;
}

} // namespace flo::ui
