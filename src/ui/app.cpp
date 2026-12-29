#include "ui/app.h"
#include "ui/sizes.h"

#include "core/clipboard.h"
#include "core/fsutil.h"
#include "core/gvfs_fuse.h"
#include "core/omarchy_icons.h"
#include "core/xdg.h"
#include "platform/platform.h"
#include "ui/main_window.h"
#include "ui/pane.h"
#include "ui/picker.h"
#include "ui/plugin_center.h"
#include "ui/settings_sheet.h"
#include "ui/strings.h"
#include "ui/text_previews.h"
#include "ui/thumbs.h"

#include "fltk-omarchy/app.h"
#include "fltk-omarchy/dialog.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/process.h"
#include "fltk-omarchy/icons.h"

#include <FL/Fl.H>
#include <FL/platform.H>

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace flo::ui {

// --- PreviewClient ------------------------------------------------------------

PreviewClient::~PreviewClient() { close(); }

void PreviewClient::toggle(const std::string &path, bool show_hidden, const std::string &sort,
                           std::function<void(const std::string &)> on_step, const void *owner) {
    if (running()) {
        close();
        return;
    }
    if (path.empty())
        return;
    const std::string exe = executable_path();
    std::vector<std::string> argv = {exe.empty() ? std::string("flo") : exe, "preview", path, "--sort", sort};
    if (show_hidden)
        argv.push_back("--hidden");
    ProcessLimits limits; // inherit, except no core dumps
    if (!spawn_pipe_child(argv, limits, child_))
        return;
    on_step_ = std::move(on_step);
    owner_ = owner;
    last_ = path;
    buf_.clear();
    Fl::add_fd(child_.from_child, FL_READ, readable, this);
}

void PreviewClient::follow(const std::string &path, const void *owner) {
    if (!running() || owner != owner_ || path == last_)
        return;
    last_ = path;
    write_to_child(child_, path + "\n");
}

void PreviewClient::readable(int fd, void *data) {
    auto *c = static_cast<PreviewClient *>(data);
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof buf);
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        c->reap(); // the preview closed
        return;
    }
    c->buf_.append(buf, size_t(n));
    size_t nl;
    while ((nl = c->buf_.find('\n')) != std::string::npos) {
        std::string line = c->buf_.substr(0, nl);
        c->buf_.erase(0, nl + 1);
        if (!line.empty() && line[0] == '/') {
            c->last_ = line;
            if (c->on_step_)
                c->on_step_(line);
        }
    }
}

void PreviewClient::reap() {
    if (child_.from_child >= 0)
        Fl::remove_fd(child_.from_child);
    if (child_.pid > 0) {
        int status = 0;
        // It said goodbye (EOF): wait briefly, then make sure.
        for (int i = 0; i < 50 && waitpid(child_.pid, &status, WNOHANG) == 0; ++i)
            usleep(2000);
    }
    kill_pipe_child(child_);
    child_ = PipeChild();
    owner_ = nullptr;
    on_step_ = nullptr;
}

void PreviewClient::close() {
    if (!running())
        return;
    // Closing its stdin asks it to quit; the group is killed regardless.
    if (child_.to_child >= 0)
        shutdown(child_.to_child, SHUT_WR);
    reap();
}

// --- App ------------------------------------------------------------------------

namespace {
Fl_Event_Dispatch g_prev_dispatch = nullptr;

// Tab (sidebar <-> panes) and the mouse's thumb buttons are the window's,
// before any widget sees them.
int flo_dispatch(int event, Fl_Window *w) {
    if (auto *mw = dynamic_cast<MainWindow *>(w))
        if (mw->intercept(event))
            return 1;
    return g_prev_dispatch ? g_prev_dispatch(event, w) : Fl::handle_(event, w);
}
} // namespace

App &App::get() {
    static App app;
    return app;
}

MainWindow *App::open_window(const std::string &folder, const std::string &select) {
    int w = std::max(720, settings_.window_width), h = std::max(460, settings_.window_height);
    auto *win = new MainWindow(w, h, folder.empty() ? xdg::home() : folder, select);
    // A second window cascades from the last one (tiling compositors place
    // windows themselves).
    if (!windows_.empty() && windows_.back()->shown())
        win->position(windows_.back()->x() + 32, windows_.back()->y() + 32);
    windows_.push_back(win);
    win->show();
    if (win->pane(0))
        win->pane(0)->focus_view();
    if (!polling_)
        start_network_poll();
    trim_soon();
    return win;
}

void App::window_closed(MainWindow *w) {
    auto it = std::find(windows_.begin(), windows_.end(), w);
    if (it == windows_.end())
        return;
    windows_.erase(it);
    save_settings();
    if (preview_.running()) {
        bool owned = false;
        for (int i = 0; i < 2; ++i)
            if (w->pane(i) && preview_.owner() == w->pane(i))
                owned = true;
        if (owned)
            preview_.close();
    }
    Fl::delete_widget(w);
}

TextPreviews &App::text_previews() {
    if (!text_previews_)
        text_previews_ = std::make_unique<TextPreviews>();
    return *text_previews_;
}

ServerScan &App::server_scan() {
    if (!server_scan_)
        server_scan_ = std::make_unique<ServerScan>(*queue_);
    return *server_scan_;
}

void App::remember_server(const std::string &uri) {
    flo::remember_server(settings_.recent_servers, uri);
    save_settings();
}

void App::shortcuts_changed() {
    for (MainWindow *w : windows_)
        w->shortcuts_changed();
}

void App::save_settings() {
    settings_.save();
    SettingsSheet::refresh_open();
}

PluginCenter &App::plugins() {
    if (!plugins_)
        plugins_ = std::make_unique<PluginCenter>();
    return *plugins_;
}

void App::set_plugin_on(const std::string &id, bool on) {
    settings_.set_plugin_on(id, on);
    plugins::set_switched_off(settings_.plugins_off);
    save_settings();
    refresh_plugin_mounts();
    refresh_integrations();
}

// The tailnet's machines and Dropbox's state, for the ones switched on.
void App::refresh_integrations() {
    if (!settings_.plugin_on("tailscale")) {
        if (!places_.peers.empty()) {
            places_.peers.clear();
            places_changed();
        }
    } else {
        network_->refresh_tailnet([this](std::vector<TailnetPeer> peers) {
            if (!settings_.plugin_on("tailscale"))
                return; // switched off while it was asked
            bool same = peers.size() == places_.peers.size() &&
                        std::equal(peers.begin(), peers.end(), places_.peers.begin(),
                                   [](const TailnetPeer &a, const TailnetPeer &b) { return a.host == b.host; });
            places_.peers = std::move(peers);
            if (!same)
                places_changed();
        });
    }
    if (settings_.plugin_on("dropbox"))
        network_->refresh_dropbox([this](std::string status) { places_.dropbox = std::move(status); });
}

void App::trim_soon() {
    static auto trim = [](void *) { platform::trim_heap(); };
    Fl::remove_timeout(trim, nullptr);
    Fl::add_timeout(1.5, trim, nullptr);
}

std::vector<std::string> App::place_paths() const {
    std::vector<std::string> out;
    for (const auto &p : places_.places)
        out.push_back(p.path);
    return out;
}

void App::refresh_places() {
    places_.home = xdg::home();
    places_.places = places::xdg_places();
    auto bookmarks = places::read_bookmarks();
    // A folder already in Places is not listed again under Bookmarks.
    places_.pinned = places::pinned(bookmarks, place_paths());
    places_.remote = places::remote_bookmarks(bookmarks);
    places_.views = places::views();
    if (!devices_started_)
        places_.drives = places::drives();
    places_changed();
}

void App::places_changed() {
    for (auto *w : windows_)
        w->rebuild_sidebar();
}

void App::start_network_poll() {
    polling_ = true;
    // Defer the first poll slightly so startup paints the first frame without
    // spawning background threads and subprocesses on the critical path.
    Fl::add_timeout(0.5, network_tick, this);
}

// The tailnet and Dropbox's state (for Share) are refreshed every 15 s
// while a window is open;
// nothing runs when no window is.
void App::network_tick(void *data) {
    auto *app = static_cast<App *>(data);
    if (app->windows_.empty()) {
        app->polling_ = false;
        app->network_ticks_ = 0;
        return;
    }
    app->refresh_integrations();
    app->refresh_shares();
    // Asking the plugins starts one process for each: only when the mounts
    // changed, and every five minutes for what isn't a mount.
    std::string mounts;
    for (const auto &m : read_mountinfo())
        mounts += m.root_path + '\n';
    if (mounts != app->mountinfo_ || app->network_ticks_ % 20 == 0) {
        app->mountinfo_ = std::move(mounts);
        app->refresh_plugin_mounts();
    }
    if (app->network_ticks_++ % 4 == 0) // when a window opens, then every minute
        app->check_gvfs_fuse();
    Fl::add_timeout(15.0, network_tick, app);
}

// gvfsd-fuse holds on to files looked up through it (core/gvfs_fuse.h).
// When a window opens and then every minute: past 16 MB (it starts at about 3 MB),
// with nothing inside the bridge (Flo's own panes included) and no connect
// or disconnect running, it is started again; the connections stay. A bridge
// that could not be restarted is left alone for the rest of the session.
// FLO_GVFS_FUSE_LIMIT_MB changes the limit (0 turns the check off).
void App::check_gvfs_fuse() {
    uint64_t limit_kb = 16 * 1024;
    if (const char *env = std::getenv("FLO_GVFS_FUSE_LIMIT_MB"); env && *env)
        limit_kb = std::strtoull(env, nullptr, 10) * 1024;
    if (limit_kb == 0)
        return;
    const std::string root = gvfs_root();
    if (gvfs_checking_ || gvfs_failed_ || network_busy())
        return;
    for (MainWindow *w : windows_)
        if (w->shows_inside(root))
            return;
    gvfs_checking_ = true;
    gvfs_fuse::check_async(root, limit_kb, queue_->poster(), [this](gvfs_fuse::Check c) {
        gvfs_checking_ = false;
        if (c.outcome == gvfs_fuse::Outcome::Restarted) {
            std::fprintf(stderr, "flo: gvfsd-fuse used %llu MB; restarted it (%llu MB now)\n",
                         (unsigned long long)(c.before_kb / 1024), (unsigned long long)(c.after_kb / 1024));
            refresh_shares();
        } else if (c.outcome == gvfs_fuse::Outcome::Failed) {
            gvfs_failed_ = true;
            std::fprintf(stderr, "flo: gvfsd-fuse uses %llu MB and could not be restarted\n",
                         (unsigned long long)(c.before_kb / 1024));
            refresh_shares();
        }
    });
}

void App::refresh_shares() {
    network_->refresh_shares([this](std::vector<GvfsShare> shares) {
        if (shares == places_.shares)
            return;
        places_.shares = std::move(shares);
        places_changed();
    });
}

void App::refresh_plugin_mounts() {
    if (plugin_refreshing_) {
        plugin_refresh_again_ = true; // what changed since it asked
        return;
    }
    if (!plugins::has_installed_plugins()) {
        if (!places_.plugin_mounts.empty()) {
            places_.plugin_mounts.clear();
            places_changed();
        }
        return;
    }
    plugin_refreshing_ = true;
    auto out = std::make_shared<std::vector<plugins::PluginMount>>();
    fo::tasks::run(
        [out] { *out = plugins::query_all_mounts(); },
        [this, out] {
            plugin_refreshing_ = false;
            if (*out != places_.plugin_mounts) {
                places_.plugin_mounts = std::move(*out);
                places_changed();
            }
            if (plugin_refresh_again_) {
                plugin_refresh_again_ = false;
                refresh_plugin_mounts();
            }
        });
}

void App::network_job(int delta) {
    network_jobs_ = std::max(0, network_jobs_ + delta);
    places_changed();
}

static void set_clipboard_text(const std::string &text) {
    Fl::copy(text.c_str(), int(text.size()), 1);
#if FLTK_USE_WAYLAND
    // FLTK 1.4's Wayland copy() passes keyboard_enter_serial (stale or 0 on
    // pointer-only clicks like context menus) and only offers
    // text/plain;charset=utf-8. Hand the bytes to wl-copy when available so
    // copying works from mouse menus, offers standard MIME types and survives
    // closing Flo.
    if (fl_wl_display()) {
        const std::string bin = xdg::find_program("wl-copy");
        if (!bin.empty()) {
            int fds[2];
            if (::pipe2(fds, O_CLOEXEC) == 0) {
                pid_t pid = ::fork();
                if (pid == 0) {
                    ::signal(SIGPIPE, SIG_DFL);
                    ::dup2(fds[0], STDIN_FILENO);
                    int devnull = ::open("/dev/null", O_RDWR);
                    if (devnull >= 0) {
                        ::dup2(devnull, STDOUT_FILENO);
                        ::dup2(devnull, STDERR_FILENO);
                        if (devnull > STDERR_FILENO)
                            ::close(devnull);
                    }
                    char *argv[] = {const_cast<char *>(bin.c_str()), nullptr};
                    ::execv(bin.c_str(), argv);
                    ::_exit(127);
                }
                ::close(fds[0]);
                if (pid > 0) {
                    const char *ptr = text.data();
                    size_t left = text.size();
                    while (left > 0) {
                        ssize_t n = ::write(fds[1], ptr, left);
                        if (n > 0) {
                            ptr += n;
                            left -= size_t(n);
                        } else if (n < 0 && errno == EINTR) {
                            continue;
                        } else {
                            break;
                        }
                    }
                    ::close(fds[1]);
                    int st = 0;
                    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
                } else {
                    ::close(fds[1]);
                }
            }
        }
    }
#endif
}

void App::copy_files(const std::vector<std::string> &paths, bool cut) {
    clip_paths_ = paths;
    clip_cut_ = cut;
    clip_text_ = clipboard::plain_text(paths);
    set_clipboard_text(clip_text_);
}

void App::copy_text(const std::string &text) {
    clip_paths_.clear();
    clip_cut_ = false;
    clip_text_ = text;
    set_clipboard_text(text);
}

std::vector<std::string> App::paths_from_clipboard(const std::string &text, bool &cut) const {
    cut = false;
    std::string t = text;
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == '\0'))
        t.pop_back();
    std::string ours = clip_text_;
    while (!ours.empty() && (ours.back() == '\n' || ours.back() == '\r'))
        ours.pop_back();
    if (!clip_paths_.empty() && t == ours) {
        cut = clip_cut_;
        return clip_paths_;
    }
    if (t.find("file://") != std::string::npos) {
        auto v = clipboard::parse_uri_list(t);
        if (!v.empty())
            return v;
    }
    return clipboard::parse_any("text/plain", t, cut);
}

void App::clipboard_used_for_move() {
    // A cut pasted once is gone; the text stays for other apps.
    clip_cut_ = false;
    clip_paths_.clear();
}

void tune_malloc() {
    platform::configure_allocator();
    platform::prepare_gui_env();
}

FolderViews &App::folder_views() {
    if (!folder_views_loaded_) {
        folder_views_loaded_ = true;
        folder_views_.load();
    }
    return folder_views_;
}

Starred &App::starred() {
    if (!starred_loaded_) {
        starred_loaded_ = true;
        starred_.load();
    }
    return starred_;
}

void App::save_session(MainWindow *w, bool quiet) {
    if (!w)
        return;
    for (MainWindow *o : windows_)
        o->session_owner(o == w);
    Session s = w->session_state();
    bool ok = s.save();
    if (!quiet)
        fo::Toast::show(w, ok ? fo::tr("Session saved") : fo::tr("The session can't be saved."), 2.5,
                        ok ? fo::Toast::Info : fo::Toast::Error);
}

void App::init_services() {
    tune_malloc();
    settings_ = Settings::load();
    plugins::set_switched_off(settings_.plugins_off);
    register_catalogs();
    fo::InitOptions opts;
    opts.app_class = "flo";
    fo::init(opts);
    // Icons follow Folio's line (the layout, keys and texts stay Files').
    fo::icon::set_style(fo::icon::Style::Folio);
    apply_look(settings_);
    g_prev_dispatch = Fl::event_dispatch();
    Fl::event_dispatch(flo_dispatch);

    if (!queue_) // run_portal() makes it first
        queue_ = std::make_unique<EventQueue>();
    Fl::add_fd(queue_->fd(), FL_READ, [](int, void *q) { static_cast<EventQueue *>(q)->dispatch(); }, queue_.get());
    thumb_service_ = std::make_unique<ThumbnailService>(*queue_);
    thumbs_ = std::make_unique<ThumbImages>(*thumb_service_);
    sizes_ = std::make_unique<FolderSizes>(*queue_);
    sizes_->on_result([this](const std::string &) {
        for (MainWindow *w : windows_)
            w->sizes_changed();
    });
    watcher_ = std::make_unique<Watcher>(*queue_);
    devices_ = std::make_unique<Devices>(*queue_);
    network_ = std::make_unique<Network>(*queue_);

    places_.home = xdg::home();
    refresh_places();
    bookmarks_watch_ = watcher_->watch_file(places::bookmarks_path(), [this] { refresh_places(); });
}

MainWindow *App::open_picker(std::shared_ptr<PickerSession> s) {
    std::string folder = s->req.current_folder;
    if (folder.empty() || !is_dir(folder))
        folder = xdg::home();
    auto *win = new MainWindow(std::max(720, std::min(1100, settings_.window_width)),
                               std::max(460, std::min(720, settings_.window_height)), folder, {});
    win->start_picker(s);
    windows_.push_back(win);
    win->show();
    if (s->req.kind != PickerRequest::Kind::Save && win->pane(0))
        win->pane(0)->focus_view();
    return win;
}

// `flo --portal`: the FileChooser backend. D-Bus starts it for
// xdg-desktop-portal; it opens one picker window per request and leaves
// after a minute without any (a later request starts it again).
int App::run_portal() {
    // The bus name comes first: xdg-desktop-portal waits for it before it
    // answers anything, and opening the display asks the portal for the
    // cursor theme (libdecor), so starting the display first stalls both
    // until the activation times out and the portal drops Flo.
    queue_ = std::make_unique<EventQueue>();
    portal_ = std::make_unique<PortalService>(
        *queue_,
        [this](PickerRequest req, PortalService::Reply reply) {
            if (std::getenv("FLO_TRACE_PORTAL"))
                std::fprintf(stderr, "flo portal: opening a picker for %s\n", req.handle.c_str());
            auto s = std::make_shared<PickerSession>();
            s->req = std::move(req);
            s->reply = std::move(reply);
            open_picker(s);
        },
        [this](const std::string &handle) {
            // The portal closed the request: its window goes.
            for (MainWindow *w : std::vector<MainWindow *>(windows_))
                if (w->picker() && w->picker()->req.handle == handle) {
                    w->picker()->answered = true; // already answered by the service
                    w->hide();
                }
        });
    bool lost = false;
    portal_->start([&lost](bool owned) {
        if (!owned)
            lost = true;
    });
    init_services();
    fo::i18n::on_change([this] {
        for (MainWindow *w : windows_)
            w->language_changed();
        SettingsSheet::refresh_open();
    });
    const double idle_limit = std::getenv("FLO_PORTAL_IDLE") ? std::atof(std::getenv("FLO_PORTAL_IDLE")) : 60.0;
    auto last_busy = std::chrono::steady_clock::now();
    while (!lost) {
        Fl::wait(1.0);
        auto now = std::chrono::steady_clock::now();
        if (!windows_.empty() || portal_->pending() > 0)
            last_busy = now;
        else if (std::chrono::duration<double>(now - last_busy).count() >= idle_limit)
            break;
    }
    save_settings();
    portal_.reset();
    server_scan_.reset();
    sizes_.reset();
    thumbs_.reset();
    thumb_service_.reset();
    devices_.reset();
    network_.reset();
    watcher_.reset();
    Fl::remove_fd(queue_->fd());
    return lost ? 1 : 0;
}

int App::run(const std::string &folder, const std::string &select, bool restore) {
    init_services();

    MainWindow *first = open_window(folder, select);
    if (restore) {
        // Files restores the last session when it starts without a folder;
        // this window keeps it saved when it closes.
        first->session_owner(true);
        Session s;
        if (settings_.restore_session && Session::load(s))
            first->restore_session(s);
    }
    // Omarchy's language picked live: every window relabels (Folio does too).
    fo::i18n::on_change([this] {
        for (MainWindow *w : windows_)
            w->language_changed();
        SettingsSheet::refresh_open();
    });

    // Drives: GIO's volume monitor, started once the window is up.
    Fl::add_timeout(0.5, [](void *d) {
        auto *app = static_cast<App *>(d);
        if (std::getenv("FLO_NO_VOLUME_MONITOR"))
            return;
        app->devices_started_ = true;
        app->devices_->watch([app](std::vector<Place> drives) {
            app->places_.drives = std::move(drives);
            app->places_changed();
        });
    }, this);

    // Flo's icon in the theme's colors under Omarchy (core/omarchy_icons.h),
    // drawn again only when it wasn't yet, or a template or the packaged icon
    // moved. Never in a test session, whose home is a fixture.
    Fl::add_timeout(2.0, [](void *) {
        if (std::getenv("FLO_TEST_RUN") || !omarchy_icons::available())
            return;
        const char *omarchy = std::getenv("OMARCHY_PATH");
        bool draw = omarchy_icons::missing_drawing(omarchy ? omarchy : "", xdg::home());
#if !defined(FLO_NO_USER_ICONS)
        draw = omarchy_icons::sync(xdg::config_home(), xdg::data_home(), omarchy ? omarchy : "") || draw;
#endif
        if (draw)
            spawn_detached({"omarchy-theme-set-icons"});
    }, nullptr);

    // Deferred release update check (throttled every 6 h, off the UI thread).
    // Disabled completely in distro packages built with -DFLO_SELF_UPDATE=OFF.
    if (updater::self_update_enabled()) {
        const bool has_update_hook = !xdg::test_hook("FLO_UPDATE_TEST_TAG").empty();
        if (!std::getenv("FLO_NO_UPDATE_CHECK") && (!std::getenv("FLO_TEST_RUN") || has_update_hook)) {
            Fl::add_timeout(has_update_hook ? 0.2 : 3.5, [](void *d) {
                if (static_cast<App *>(d)->settings_.auto_updates)
                    static_cast<App *>(d)->check_for_updates(false);
            }, this);
        }
    }

    // Plugins follow this Flo's version, then what was connected when the
    // computer was turned off is connected again. Never in a test session.
    // Distribution packages download nothing on their own: there the
    // plugin's page offers the update.
    if (!std::getenv("FLO_TEST_RUN"))
        Fl::add_timeout(3.0, [](void *d) {
            auto *app = static_cast<App *>(d);
            if (!plugins::has_installed_plugins())
                return;
            const bool update = updater::self_update_enabled() && app->settings_.auto_updates && !std::getenv("FLO_NO_UPDATE_CHECK");
            auto poster = app->queue().poster();
            std::thread([app, poster, update] {
                plugins::resume_plugins();
                const int changed = update ? plugins::update_plugins() : 0;
                if (changed)
                    plugins::resume_plugins(); // the new ones may do more
                poster.post([app, changed] {
                    if (changed) {
                        plugins::forget_active_plugins();
                        app->plugins().reload();
                    }
                    app->refresh_plugin_mounts();
                });
            }).detach();
        }, this);

    // Single instance and "Show in folder" from other apps.
    DBusHandlers h;
    h.open_window = [this](const std::string &f, const std::string &s) { open_window(f, s); };
    h.show_folders = [this](const std::vector<std::string> &paths) {
        if (!paths.empty())
            open_window(paths[0], {});
    };
    h.show_items = [this](const std::vector<std::string> &paths) {
        for (const auto &p : paths)
            open_window(path_dirname(p), path_basename(p));
    };
    h.show_item_properties = h.show_items;
    dbus_ = std::make_unique<DBusService>(*queue_, h);
    if (!std::getenv("FLO_NO_DBUS"))
        dbus_->start(true);

    int rc = Fl::run();
    preview_.close();
    save_settings();
    // Services stop before the queue goes.
    dbus_.reset();
    server_scan_.reset();
    sizes_.reset();
    thumbs_.reset();
    thumb_service_.reset();
    devices_.reset();
    network_.reset();
    watcher_.reset();
    Fl::remove_fd(queue_->fd());
    if (restart_requested_) {
        const std::string exe = executable_path();
        const std::string bundle = updater::macos_app_bundle_for(exe);
        if (const char *ld = std::getenv("LIBDECOR_PLUGIN_DIR"); ld && std::strstr(ld, "/flo-libdecor-") != nullptr)
            ::unsetenv("LIBDECOR_PLUGIN_DIR");
        if (!bundle.empty()) {
            std::vector<std::string> cmd = {"/usr/bin/open", "-n", bundle};
            if (!restart_folder_.empty()) {
                cmd.push_back("--args");
                cmd.push_back(restart_folder_);
            }
            spawn_detached(cmd);
        } else if (!exe.empty()) {
            std::vector<char *> argv;
            argv.push_back(const_cast<char *>(exe.c_str()));
            if (!restart_folder_.empty())
                argv.push_back(const_cast<char *>(restart_folder_.c_str()));
            argv.push_back(nullptr);
            ::execv(exe.c_str(), argv.data());
            // Fallback if execv failed unexpectedly.
            std::vector<std::string> cmd = {exe};
            if (!restart_folder_.empty())
                cmd.push_back(restart_folder_);
            spawn_detached(cmd);
        }
    }
    return rc;
}

void App::notify_update_state() {
    for (MainWindow *w : windows_)
        w->update_banner_changed();
}

void App::check_for_updates(bool manual, MainWindow *source) {
    if (!updater::self_update_enabled() || portal_mode() || update_checking_ || update_installing_ ||
        update_state_.status == UpdateStatus::Downloading || update_state_.status == UpdateStatus::Ready)
        return;
    update_checking_ = true;
    auto info = std::make_shared<updater::UpdateInfo>();
    auto err = std::make_shared<std::string>();
    auto ok = std::make_shared<bool>(false);
    fo::tasks::run(
        [manual, info, err, ok] { *ok = updater::check_for_update(*info, *err, manual); },
        [this, manual, source, info, err, ok] {
            update_checking_ = false;
            if (update_installing_ || update_state_.status == UpdateStatus::Downloading ||
                update_state_.status == UpdateStatus::Ready)
                return;
            auto alive_win = [this, source]() -> MainWindow * {
                if (source && std::find(windows_.begin(), windows_.end(), source) != windows_.end())
                    return source;
                return windows_.empty() ? nullptr : windows_.front();
            };
            if (!*ok) {
                if (manual) {
                    if (MainWindow *w = alive_win())
                        fo::Toast::show(w, err->empty() ? fo::tr("Could not check for updates.") : *err, 4,
                                        fo::Toast::Error);
                }
                return;
            }
            if (info->available) {
                update_state_.status = UpdateStatus::Available;
                update_state_.info = *info;
                update_state_.error.clear();
                notify_update_state();
            } else if (manual) {
                if (MainWindow *w = alive_win())
                    fo::Toast::show(w, fo::i18n::arg(fo::tr("Flo %1 is up to date"), "v" + std::string(FLO_VERSION)),
                                    3, fo::Toast::Info);
            }
        });
}

void App::start_update(MainWindow *source) {
    if (!updater::self_update_enabled() || update_installing_ || update_state_.status == UpdateStatus::Downloading ||
        update_state_.status == UpdateStatus::Ready)
        return;
    if (!update_state_.info.can_self_update) {
        if (!update_state_.info.release_url.empty())
            open_default(update_state_.info.release_url);
        MainWindow *w = (source && std::find(windows_.begin(), windows_.end(), source) != windows_.end())
                            ? source
                            : (windows_.empty() ? nullptr : windows_.front());
        if (w && !update_state_.info.self_update_reason.empty())
            fo::Toast::show(w, update_state_.info.self_update_reason, 4.5, fo::Toast::Info);
        return;
    }
    const std::string tag = update_state_.info.tag;
    if (tag.empty())
        return;
    update_installing_ = true;
    update_state_.status = UpdateStatus::Downloading;
    update_state_.error.clear();
    notify_update_state();

    auto err = std::make_shared<std::string>();
    auto ok = std::make_shared<bool>(false);
    const std::string exe = executable_path();
    fo::tasks::run(
        [tag, exe, err, ok] { *ok = updater::install_update(tag, exe, *err); },
        [this, err, ok] {
            update_installing_ = false;
            if (*ok) {
                update_state_.status = UpdateStatus::Ready;
                update_state_.error.clear();
            } else {
                update_state_.status = UpdateStatus::Error;
                update_state_.error = err->empty() ? std::string("Unknown error") : *err;
            }
            notify_update_state();
        });
}

void App::dismiss_update() {
    if (update_installing_ || update_state_.status == UpdateStatus::Downloading)
        return;
    if (!update_state_.info.tag.empty() && update_state_.status != UpdateStatus::Ready)
        updater::dismiss_tag(update_state_.info.tag);
    update_state_.status = UpdateStatus::Hidden;
    notify_update_state();
}

void App::restart_for_update(MainWindow *source) {
    if (update_state_.status != UpdateStatus::Ready)
        return;
    MainWindow *w = (source && std::find(windows_.begin(), windows_.end(), source) != windows_.end())
                        ? source
                        : (windows_.empty() ? nullptr : windows_.front());
    auto finish_restart = [this, w] {
        restart_folder_.clear();
        if (w && std::find(windows_.begin(), windows_.end(), w) != windows_.end() && !w->session_owner() &&
            w->active_pane()) {
            const std::string f = w->active_pane()->folder();
            if (!f.empty() && f[0] == '/' && is_dir(f))
                restart_folder_ = f;
        }
        restart_requested_ = true;
        std::vector<MainWindow *> open = windows_;
        for (MainWindow *win : open)
            win->hide();
    };
    bool ops_busy = false;
    for (MainWindow *win : windows_) {
        for (Pane *p : win->tab_panes())
            if (p && p->ops_busy())
                ops_busy = true;
        if (Pane *d = win->pane(1); d && d->ops_busy())
            ops_busy = true;
    }
    if (ops_busy && w) {
        fo::Dialog::confirm(
            w, fo::tr("File operations in progress"),
            fo::tr("Copying or moving files is still running. Restarting now will interrupt those operations."),
            fo::tr("Restart anyway"),
            [finish_restart](bool ok) {
                if (ok)
                    finish_restart();
            },
            true);
        return;
    }
    finish_restart();
}

} // namespace flo::ui

int run_gui(const std::string &folder, const std::string &select, bool restore) {
    signal(SIGPIPE, SIG_IGN);
    return flo::ui::App::get().run(folder, select, restore);
}
