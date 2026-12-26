// The GUI process: one App holding what every window shares (the event
// queue, thumbnails, live reload, drives, the tailnet, settings, the file
// clipboard and the preview process), and any number of MainWindows. Ctrl+N
// and `flo PATH` (through D-Bus) open more windows in this same process.
#pragma once

#include "core/dbus_service.h"
#include "core/event_queue.h"
#include "core/folder_views.h"
#include "core/starred.h"
#include "core/lister.h"
#include "core/network.h"
#include "core/places.h"
#include "core/plugins.h"
#include "core/portal_service.h"
#include "core/server_scan.h"
#include "core/process.h"
#include "core/settings.h"
#include "core/thumbnail_service.h"
#include "core/updater.h"
#include "core/watcher.h"
#include "ui/plugin_center.h"
#include "ui/update_bar.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace flo::ui {

class MainWindow;
struct PickerSession;
class ThumbImages;
class TextPreviews;
class FolderSizes;

// Keeps big short-lived buffers out of the heap (the window and the preview).
void tune_malloc();

// The sidebar's data, shared by every window.
struct PlacesData {
    std::string home;
    std::vector<Place> places; // Files' Places: Home and the XDG user folders
    std::vector<Place> pinned, remote, views, drives;
    std::vector<TailnetPeer> peers;
    std::vector<GvfsShare> shares; // connected GVfs locations (Files' Network rows)
    std::vector<plugins::PluginMount> plugin_mounts; // active plugin FUSE mounts
    std::string dropbox; // synced / syncing / stopped / "" (Share's Dropbox Link)
};

// `flo preview PATH` as a child process, as Folio does: a crash in a
// decoder takes the preview down, never the window. One line per path
// each way over its stdin/stdout: Flo writes the item selected, the preview
// writes the item it stepped to.
class PreviewClient {
public:
    ~PreviewClient();
    bool running() const { return child_.pid > 0; }
    // Starts the preview on `path`, or closes it when it is running.
    void toggle(const std::string &path, bool show_hidden, const std::string &sort,
                std::function<void(const std::string &)> on_step, const void *owner);
    // The selection moved: the preview follows (when `owner` started it).
    void follow(const std::string &path, const void *owner);
    void close();
    const void *owner() const { return owner_; }

private:
    static void readable(int fd, void *data);
    void reap();
    PipeChild child_;
    std::string buf_, last_;
    std::function<void(const std::string &)> on_step_;
    const void *owner_ = nullptr;
};

class App {
public:
    static App &get();
    // `restore`: Flo started without a folder (Files' session restore).
    int run(const std::string &folder, const std::string &select, bool restore = false);
    // `flo --portal`: Flo as the desktop portal's file chooser (ui/picker.h).
    int run_portal();
    // A picker window for one portal request.
    MainWindow *open_picker(std::shared_ptr<PickerSession> s);
    bool portal_mode() const { return portal_ != nullptr; }

    EventQueue &queue() { return *queue_; }
    ThumbnailService &thumbnail_service() { return *thumb_service_; }
    ThumbImages &thumbs() { return *thumbs_; }
    // Text and code files' opening lines for the thumbnail slot.
    TextPreviews &text_previews();
    // Folder sizes (Files' automatic sizes and Recalculate).
    FolderSizes &sizes() { return *sizes_; }
    Watcher &watcher() { return *watcher_; }
    Devices &devices() { return *devices_; }
    Network &network() { return *network_; }
    // The Connect dialog's discovery (made at the first use) and what the
    // last scan found, shown at once the next time the dialog opens.
    ServerScan &server_scan();
    std::vector<FoundServer> &found_servers() { return found_servers_; }
    // A server connected to: first in the Connect dialog's recent list.
    void remember_server(const std::string &uri);
    Settings &settings() { return settings_; }
    // Files' saved folder views (read once, at the first use).
    FolderViews &folder_views();
    // Files' starred items (Ctrl+E), read once at the first use.
    Starred &starred();
    // Saves this window's tabs as the session ("Save session"); the
    // window then keeps it saved when it closes.
    void save_session(MainWindow *w, bool quiet = false);
    // Folders just left by any window, for instant Back/Forward.
    ListingCache &listings() { return listings_; }
    const PlacesData &places() const { return places_; }
    PreviewClient &preview() { return preview_; }

    MainWindow *open_window(const std::string &folder, const std::string &select);
    void window_closed(MainWindow *w);
    const std::vector<MainWindow *> &windows() const { return windows_; }

    // Re-reads home folders, bookmarks and views (cheap, synchronous) and
    // tells every window.
    void refresh_places();
    // The Places rows' folders (Bookmarks leaves them out).
    std::vector<std::string> place_paths() const;
    // Re-reads the connected GVfs locations (after a connect or disconnect;
    // otherwise with the 15 s network poll) and tells every window.
    void refresh_shares();
    void refresh_plugin_mounts();
    // Files' busy "Connect…" row: network jobs (connect, disconnect) running.
    void network_job(int delta);
    bool network_busy() const { return network_jobs_ > 0; }
    void save_settings();
    // The settings panel's plugins (made at the first use).
    PluginCenter &plugins();
    // Switches a plugin or a built-in integration (localsend, tailscale,
    // dropbox) and brings the sidebar and the Share menu in line.
    void set_plugin_on(const std::string &id, bool on);
    // The shortcut profile changed: every window rebinds its keys.
    void shortcuts_changed();
    // Gives freed memory back to the system once a burst of work (a folder
    // listed, thumbnails decoded and scaled) has settled.
    void trim_soon();

    // The file clipboard. Other apps get the paths as text; Flo windows get
    // the paths and whether they were cut.
    void copy_files(const std::vector<std::string> &paths, bool cut);
    void copy_text(const std::string &text);
    // Turns pasted clipboard text into paths (ours when it is what we put
    // there, so a cut stays a cut).
    std::vector<std::string> paths_from_clipboard(const std::string &text, bool &cut) const;
    bool clipboard_has_files() const { return !clip_paths_.empty(); }
    void clipboard_used_for_move(); // a cut was pasted: the clipboard empties

    // Release update notifications and one-click self-update.
    const UpdateBannerState &update_state() const { return update_state_; }
    void check_for_updates(bool manual, MainWindow *source = nullptr);
    void start_update(MainWindow *source = nullptr);
    void dismiss_update();
    void restart_for_update(MainWindow *source = nullptr);

private:
    App() = default;
    void notify_update_state();
    void places_changed();
    void start_network_poll();
    static void network_tick(void *);
    void refresh_integrations();
    // Restarts gvfsd-fuse once it has grown (core/gvfs_fuse.h).
    void check_gvfs_fuse();
    std::unique_ptr<EventQueue> queue_;
    std::unique_ptr<ThumbnailService> thumb_service_;
    std::unique_ptr<ThumbImages> thumbs_;
    std::unique_ptr<TextPreviews> text_previews_;
    std::unique_ptr<FolderSizes> sizes_;
    std::unique_ptr<Watcher> watcher_;
    std::unique_ptr<Devices> devices_;
    std::unique_ptr<Network> network_;
    std::unique_ptr<DBusService> dbus_;
    std::unique_ptr<PortalService> portal_;
    std::unique_ptr<ServerScan> server_scan_;
    std::unique_ptr<PluginCenter> plugins_;
    std::vector<FoundServer> found_servers_;
    void init_services();
    Settings settings_;
    FolderViews folder_views_;
    bool folder_views_loaded_ = false;
    Starred starred_;
    bool starred_loaded_ = false;
    ListingCache listings_;
    PlacesData places_;
    PreviewClient preview_;
    std::vector<MainWindow *> windows_;
    std::vector<std::string> clip_paths_;
    bool clip_cut_ = false;
    std::string clip_text_;
    int bookmarks_watch_ = 0;
    bool devices_started_ = false, polling_ = false;
    bool gvfs_checking_ = false, gvfs_failed_ = false;
    bool plugin_refreshing_ = false, plugin_refresh_again_ = false;
    unsigned network_ticks_ = 0;
    std::string mountinfo_; // when the plugins were last asked for mounts
    int network_jobs_ = 0;
    UpdateBannerState update_state_;
    bool update_checking_ = false;
    bool update_installing_ = false;
    bool restart_requested_ = false;
    std::string restart_folder_;
};

} // namespace flo::ui
