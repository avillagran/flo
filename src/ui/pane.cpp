#include "ui/pane.h"

#include "core/folder_views.h"
#include "core/fsutil.h"
#include "core/name_filter.h"
#include "core/tree_size.h"
#include "core/network.h"
#include "core/path_completion.h"
#include "core/places.h"
#include "core/plugins.h"
#include "core/recents.h"
#include "core/row_index.h"
#include "core/shortcuts.h"
#include "core/starred.h"
#include "core/trash.h"
#include "core/uri.h"
#include "core/xdg.h"
#include "ui/app.h"
#include "ui/plugin_session_dialog.h"
#include "ui/properties.h"
#include "ui/columns.h"
#include "ui/context_bar.h"
#include "ui/file_view.h"
#include "ui/main_window.h"
#include "ui/sizes.h"
#include "ui/space_view.h"

#include "fltk-omarchy/dialog.h"
#include "fltk-omarchy/dnd.h"
#include "fltk-omarchy/anim.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/icons.h"
#include "fltk-omarchy/menu.h"
#include "fltk-omarchy/paint.h"
#include "fltk-omarchy/process.h"
#include "fltk-omarchy/shell.h"
#include "fltk-omarchy/text.h"
#include "fltk-omarchy/wheel.h"
#include "fltk-omarchy/widgets.h"

#include <FL/Fl.H>
#include <FL/fl_draw.H>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <fcntl.h>
#include <unistd.h>

namespace flo::ui {

namespace {

const int kBanner = 40, kTrashBar = 48, kDualHeader = 28, kListHeader = 30, kDualFooter = 24, kGridHeader = 36;

std::string quoted(const std::string &s) { return "\xE2\x80\x9C" + s + "\xE2\x80\x9D"; }

const SortMode kSorts[] = {SortMode::Name, SortMode::Kind, SortMode::Newest, SortMode::Oldest, SortMode::Size};

} // namespace

// ===========================================================================
// Pane

Pane::Pane(MainWindow *win, int x, int y, int w, int h, const std::string &folder, View view)
    : Fl_Group(x, y, w, h), win_(win), view_(view) {
    box(FL_NO_BOX);
    App &app = App::get();
    hidden_ = app.settings().show_hidden;
    sort_ = app.settings().sort;
    dismiss_ = new fo::IconButton(0, 0, 32, 32, "x", "Dismiss");
    dismiss_->hide();
    cancel_ = new fo::Button(0, 0, 88, 28, nullptr);
    cancel_->hide();
    empty_trash_ = new fo::Button(0, 0, 140, 32, nullptr);
    empty_trash_->hide();
    pause_ = new fo::Button(0, 0, 80, 27, nullptr);
    pause_->hide();
    cancel_job_ = new fo::Button(0, 0, 120, 27, nullptr);
    cancel_job_->hide();
    clear_pending_ = new fo::Button(0, 0, 138, 27, nullptr);
    clear_pending_->hide();
    tools_ = new ContextBar(x, y, w);
    list_header_ = new fo::SortHeader(x, y, w, kListHeader);
    grid_ = new FileView(x, y, w, h, &model_);
    columns_ = new ColumnsView(x, y, w, h, this);
    space_ = new SpaceView(x, y, w, h, this);
    end();
    resizable(nullptr);
    wire(grid_);
    wire(columns_->here());
    grid_->on_wheel([this](double d) { return scroll_tools(d); });
    grid_->on_moved([this](double d) { show_tools(d < 0); });
    grid_->on_zoom([this](double f) { zoom_by(f); });
    list_header_->on_sort([this](int c) { sort_clicked(c); });
    dismiss_->on_click([this] { dismiss_message(); });
    cancel_->on_click([this] {
        if (ops_ && progress_on_)
            ops_->cancel(progress_.op);
        else
            cancel_job();
    });
    empty_trash_->on_click([this] { empty_trash(); });
    pause_->on_click([this] {
        if (!ops_)
            return;
        if (resumable_shown_ && !progress_on_) {
            resumable_shown_ = false;
            resumable_info_ = ResumableOp{};
            disp_total_ = disp_file_ = disp_folder_ = 0.0;
            speed_hist_.clear();
            ops_->resume_last();
            place_children();
            redraw();
            return;
        }
        if (!progress_on_)
            return;
        ops_->pause(progress_.op, !ops_->paused(progress_.op));
        relabel_card();
        redraw();
    });
    cancel_job_->on_click([this] {
        if (!ops_)
            return;
        if (resumable_shown_ && !progress_on_) {
            ops_->clear_resumable();
            resumable_shown_ = false;
            resumable_info_ = ResumableOp{};
            place_children();
            redraw();
            return;
        }
        if (progress_on_)
            ops_->cancel(progress_.op);
    });
    clear_pending_->on_click([this] {
        if (!ops_)
            return;
        size_t n = ops_->clear_pending();
        fo::Toast::show(win_, fo::trn("%n pending operations cleared", int(n)), 2.5);
        redraw();
    });

    lister_ = std::make_unique<Lister>(app.queue());
    searcher_ = std::make_unique<Searcher>(app.queue());
    FileOpsCallbacks cb;
    cb.on_progress = [this](const OpProgress &p) { op_progress(p); };
    cb.on_conflict = [this](const OpConflict &c) { op_conflict(c); };
    cb.on_done = [this](const OpResult &r) { op_done(r); };
    cb.on_history = [this](const std::string &u, const std::string &r) {
        undo_label_ = u;
        redo_label_ = r;
    };
    ops_ = std::make_unique<FileOps>(app.queue(), cb);

    relabel();
    set_view(view);
    navigate(folder.empty() ? xdg::home() : folder, {}, false);
}

// Saved locations or connections changed: the trail may start elsewhere.
void Pane::retrail() {
    if (folder_.empty())
        return;
    auto before = crumbs_;
    build_crumbs();
    if (crumbs_ != before)
        win_->pane_view_changed(this);
}

void Pane::relabel() {
    dismiss_->tooltip_text(fo::tr("Dismiss"));
    cancel_->copy_label(fo::tr("Cancel"));
    empty_trash_->copy_label(fo::tr("Empty Trash"));
    relabel_card();
    if (!folder_.empty()) {
        build_crumbs(); // Recents, Trash, Home
        win_->pane_view_changed(this);
    }
    list_header_->columns(list_header_columns());
    files()->empty_text(empty_label());
    redraw();
}

Pane::~Pane() {
    if (job_)
        job_->cancel.cancel(); // its thread ends the plugin
    Fl::remove_timeout(spin_banner, this);
    Fl::remove_timeout(tick_card, this);
    remember_listing();
    unwatch();
    if (App::get().preview().owner() == this)
        App::get().preview().close();
    Fl::remove_timeout(nullptr, this);
}

void Pane::wire(FileView *v) {
    v->on_activate([this](int i) { open_index(i); });
    v->on_selection_change([this] { selection_changed(); });
    v->on_context([this](int i, int ex, int ey) { context_menu(i, ex, ey); });
    v->on_drag_start([this] { start_drag(); });
    v->accepts_drop([this](int i) {
        if (in_recents())
            return false;
        if (i < 0)
            return true;
        return i < model_.count() && model_.entries[size_t(i)].is_dir;
    });
    v->on_drop([this](int i, const std::string &text) {
        bool cut = false;
        auto paths = App::get().paths_from_clipboard(text, cut);
        drop_into(paths, i < 0 ? folder_ : model_.path(i));
    });
    v->on_key([this, v](int k) {
        int st = Fl::event_state();
        if (st & (FL_CTRL | FL_ALT | FL_META))
            return false;
        const char *t = Fl::event_text();
        // Files: typing filters the folder (the header shows the filter).
        if (t && Fl::event_length() > 0 && static_cast<unsigned char>(t[0]) > 0x20 && t[0] != 0x7f &&
            k != FL_BackSpace && k != FL_Delete && k != FL_Escape && k != FL_Enter && k != FL_KP_Enter) {
            if (!in_recents() && v->mode() != FileView::Mode::Column)
                win_->begin_filter(std::string(t, size_t(Fl::event_length())));
            return true;
        }
        if ((v->layout() == fo::Collection::Layout::List || v->layout() == fo::Collection::Layout::Bands) &&
            (k == FL_Right || k == FL_Left)) {
            if (k == FL_Left) {
                go_up();
            } else if (const Entry *e = current_entry(); e && e->is_dir) {
                navigate(current_path());
            }
            return true;
        }
        return false;
    });
}

FileView *Pane::files() const { return view_ == View::Columns && !dual_ ? columns_->here() : grid_; }

bool Pane::can_go_up() const {
    if (in_recents() || folder_ == "/")
        return false;
    return !(!crumbs_.empty() && crumbs_.front().second == folder_ && folder_ != xdg::home());
}

std::vector<fo::SortHeader::Column> Pane::list_header_columns() const {
    return {{fo::tr("Name"), "sort"}, {fo::tr("Size"), "database"}, {fo::tr("Date"), "clock"}, {fo::tr("Type"), "file"}};
}

std::string Pane::empty_label() const {
    if (!filter_.empty() && query_.empty())
        return std::string(fo::tr("No matches")) + " \xC2\xB7 " + fo::tr("Search in subfolders") + ": Enter";
    if (!query_.empty() || !filter_.empty())
        return fo::tr("No matches");
    if (in_starred())
        return fo::tr("No starred items \xC2\xB7 Ctrl+E stars the focused item in any folder");
    if (in_recents())
        return fo::tr("No recent files");
    return fo::tr("Empty");
}

std::string Pane::title(bool plain) const {
    if (in_starred())
        return fo::tr("Starred");
    if (in_recents())
        return fo::tr("Recents");
    if (folder_ == trash::home_trash() + "/files")
        return fo::tr("Trash");
    if (folder_ == xdg::home())
        return home_label(plain);
    if (plain && crumbs_.size() == 1 && !root_plain_.empty())
        return root_plain_;
    return crumbs_.empty() ? folder_ : crumbs_.back().first;
}

// --- Views -----------------------------------------------------------------

Pane::View Pane::from_mode(ViewMode m) {
    switch (m) {
    case ViewMode::Grid: return View::Grid;
    case ViewMode::List: return View::List;
    case ViewMode::Columns: return View::Columns;
    case ViewMode::Space: return View::Space;
    case ViewMode::Groups: return View::Groups;
    }
    return View::Groups;
}

ViewMode Pane::to_mode(View v) {
    switch (v) {
    case View::Grid: return ViewMode::Grid;
    case View::List: return ViewMode::List;
    case View::Columns: return ViewMode::Columns;
    case View::Space: return ViewMode::Space;
    case View::Groups: return ViewMode::Groups;
    }
    return ViewMode::Groups;
}

void Pane::set_view(View v, bool remember) {
    FileView *old = files();
    std::vector<std::string> sel_paths;
    for (int i : old->selection())
        sel_paths.push_back(model_.path(i));
    std::string cur_path = model_.path(old->current());
    // Hiding the focused view hands the keyboard to some other widget, so
    // whether the files had it is decided before.
    const bool had_keyboard = !Fl::focus() || Fl::focus() == old || Fl::focus() == space_ ||
                              win_->remembered_focus() == old || win_->remembered_focus() == space_;
    bool reorder = (view_ == View::Groups) != (v == View::Groups);
    view_ = v;
    tools_off_.jump(0);
    if (reorder)
        order_for_view();
    FileView *now = files();
    if (now != old || reorder) {
        {
            SelectionBatch batch(*this);
            now->reload(true);
            now->set_current(-1, true);
            const RowIndex rows(model_.entries, model_.base, sel_paths.size());
            for (const auto &p : sel_paths) {
                int at = rows.path(p);
                if (at >= 0)
                    now->select(at, true);
            }
            int c = rows.path(cur_path);
            if (c >= 0)
                now->set_current(c, false);
        }
        selection_changed();
    }
    if (v == View::Columns && !dual_)
        columns_->sync();
    if (v == View::Space && !dual_)
        space_->sync();
    if (remember && !dual_ && win_->index_of(this) == 0) {
        App::get().settings().view = to_mode(v);
        App::get().save_settings();
    }
    place_children();
    win_->pane_view_changed(this);
    if (had_keyboard)
        focus_view();
}

void Pane::dual(bool on) {
    dual_ = on;
    place_children();
    if (on && view_ == View::Groups) {
        // The dual view lists rows: the model goes back to the plain sort.
        View keep = view_;
        view_ = View::List;
        order_for_view();
        view_ = keep;
        files()->reload(false);
    } else if (!on) {
        order_for_view();
        files()->reload(false);
        if (view_ == View::Columns)
            columns_->sync();
        if (view_ == View::Space)
            space_->sync();
    }
    redraw();
}

// Files' Groups order: the folders, then the files by age section (the
// sort holds within each part); every other view keeps the plain sort.
void Pane::order_for_view(bool already_sorted) {
    if (query_.size() || in_recents()) {
        int n = model_.count();
        int ends[5] = {0, n, n, n, n};
        grid_->groups(ends);
        return;
    }
    if (!already_sorted)
        sort_entries(model_.entries, sort_);
    int folders = 0;
    while (folders < model_.count() && model_.entries[size_t(folders)].is_dir)
        ++folders;
    if (view_ != View::Groups || dual_) {
        int n = model_.count();
        int ends[5] = {folders, n, n, n, n};
        grid_->groups(ends);
        return;
    }
    const int n = model_.count();
    const int64_t now = int64_t(std::time(nullptr));
    const int64_t midnight = day_midnight(now);
    const int64_t week_ago = now - 7 * 86400;
    // O(N) stable 4-bucket partition by age section, with zero moves when the
    // files are already ordered by bucket (the common single-bucket case).
    int counts[4] = {0, 0, 0, 0};
    int last_sec = -1;
    bool ordered = true;
    for (int i = folders; i < n; ++i) {
        const int sec = int(age_section_at(model_.entries[size_t(i)].mtime_ns, midnight, week_ago));
        ++counts[sec];
        if (sec < last_sec)
            ordered = false;
        last_sec = sec;
    }
    if (!ordered) {
        std::vector<Entry> buckets[4];
        for (int s = 0; s < 4; ++s)
            buckets[s].reserve(size_t(counts[s]));
        for (int i = folders; i < n; ++i) {
            const int sec = int(age_section_at(model_.entries[size_t(i)].mtime_ns, midnight, week_ago));
            buckets[sec].push_back(std::move(model_.entries[size_t(i)]));
        }
        int dst = folders;
        for (int s = 0; s < 4; ++s)
            for (auto &e : buckets[s])
                model_.entries[size_t(dst++)] = std::move(e);
    }
    int ends[5];
    ends[0] = folders;
    int pos = folders;
    for (int sec = 0; sec < 4; ++sec) {
        pos += counts[sec];
        ends[sec + 1] = pos;
    }
    grid_->groups(ends);
}

// --- Going places ------------------------------------------------------------

void Pane::navigate(const std::string &path, const std::string &select, bool history) {
    if (path.empty())
        return;
    std::string p = is_virtual_folder(path) ? path : clean_path(path);
    if (history && !folder_.empty() && p != folder_) {
        back_.push_back(folder_);
        if (back_.size() > 100)
            back_.erase(back_.begin());
        forward_.clear();
    }
    if (searcher_)
        searcher_->close_session();
    query_.clear();
    filter_.clear();
    std::vector<Entry>().swap(all_);
    if (win_->active_pane() == this)
        win_->end_field(false);
    App::get().sizes().cancel();
    message_.clear();
    if (p != folder_)
        remember_listing();
    pending_select_ = select;
    keep_paths_.clear();
    keep_current_.clear();
    folder_ = p;
    tools_off_.jump(0);
    // Files' saved folder view: the view (not in the dual pane), the sort
    // and the zoom; folders without one keep what the pane shows.
    if (const FolderView *fv = App::get().folder_views().get(p)) {
        if (!dual_)
            view_ = from_mode(fv->view);
        sort_ = fv->sort;
        grid_zoom_ = std::clamp(fv->zoom_percent / 100.0, kZoomMin, kZoomMax);
        grid_->zoom(grid_zoom_);
        list_header_->columns(list_header_columns());
    }
    model_.base = p;
    model_.entries.clear();
    model_.peeks.clear();
    model_.emblems.clear();
    model_.error.clear();
    model_.loading = true;
    model_.remote = !is_virtual_folder(p) && network_location(p);
    const bool recalled = recall_listing();
    files()->reload(true);
    files()->sync_spinner();
    files()->set_current(-1, true);
    if (recalled && !pending_select_.empty()) {
        int at = model_.index_of_name(pending_select_);
        if (at >= 0)
            files()->set_current(at, true);
    }
    build_crumbs();
    unwatch();
    after_folder_change();
    carry_counts_ = false;
    list_now(false);
}

void Pane::after_folder_change() {
    if (view_ == View::Columns && !dual_)
        columns_->sync();
    if (view_ == View::Space && !dual_)
        space_->sync();
    files()->empty_text(empty_label());
    // Recents and Starred show each item's folder beside its name.
    files()->show_folders(in_recents());
    place_children();
    win_->pane_moved(this);
    redraw();
}

void Pane::build_crumbs() {
    crumbs_.clear();
    if (in_recents()) {
        crumbs_.push_back({title(), folder_});
        return;
    }
    const std::string trash_files = trash::home_trash() + "/files";
    if (path_inside(folder_, trash_files)) {
        crumbs_.push_back({fo::tr("Trash"), trash_files});
        std::string rest = folder_.substr(trash_files.size());
        std::string acc = trash_files;
        size_t i = 1;
        while (i < rest.size()) {
            size_t j = rest.find('/', i);
            std::string part = rest.substr(i, j == std::string::npos ? std::string::npos : j - i);
            acc += "/" + part;
            crumbs_.push_back({part, acc});
            if (j == std::string::npos)
                break;
            i = j + 1;
        }
        return;
    }
    const std::string home = xdg::home(), gvfs = gvfs_root();
    std::string root = "/", root_label = "/";
    const Place *drive = nullptr;
    for (const auto &d : App::get().places().drives)
        if (d.mounted && !d.path.empty() && d.path != "/" && path_inside(folder_, d.path) &&
            (!drive || d.path.size() > drive->path.size()))
            drive = &d;
    root_plain_.clear();
    // A saved network location is its own root, named and drawn as the
    // sidebar shows it ("NODE" instead of "192 › home › node").
    std::string saved, saved_label, saved_icon;
    for (const auto &share : App::get().places().shares) {
        if (!path_inside(folder_, share.path))
            continue;
        for (const auto &p : App::get().places().remote) {
            const std::string local = share_local_of(share, p.uri);
            if (!local.empty() && path_inside(folder_, local) && local.size() > saved.size()) {
                saved = local;
                saved_label = p.name;
                const auto *look = App::get().settings().net_look(p.uri);
                saved_icon = look && !look->icon.empty() ? look->icon : "globe";
            }
        }
    }
    if (!saved.empty()) {
        root = saved;
        root_label = location_label(saved_label, saved_icon);
        root_plain_ = saved_label;
    } else if (path_inside(folder_, home)) {
        // Inside the home folder the trail starts there, as the house and
        // the user's name: "/ › home › ana" spent room on every long path.
        root = home;
        root_label = home_label();
    } else if (drive && !path_inside(drive->path, home)) {
        // A drive is its own root, named as the sidebar names it.
        root = drive->path;
        root_label = drive->name;
    } else if (!gvfs.empty() && path_inside(folder_, gvfs) && folder_ != gvfs) {
        std::string rest = folder_.substr(gvfs.size() + 1);
        std::string mount = rest.substr(0, rest.find('/'));
        root = gvfs + "/" + mount;
        auto host = mount.find("host=");
        root_label = host == std::string::npos ? mount : mount.substr(host + 5);
        root_label = root_label.substr(0, root_label.find_first_of(".,"));
    }
    // Files' chips: every folder from the root, the home folder named Home.
    crumbs_.push_back({root == home ? home_label() : root_label, root});
    std::string rest = folder_.substr(root.size());
    std::string acc = root == "/" ? "" : root;
    size_t i = rest.empty() ? 0 : (rest[0] == '/' ? 1 : 0);
    while (i < rest.size()) {
        size_t j = rest.find('/', i);
        std::string part = rest.substr(i, j == std::string::npos ? std::string::npos : j - i);
        acc += "/" + part;
        if (!part.empty())
            crumbs_.push_back({acc == home ? home_label() : part, acc});
        if (j == std::string::npos)
            break;
        i = j + 1;
    }
}

void Pane::list_now(bool keep) {
    if (in_recents()) {
        auto poster = App::get().queue().poster();
        std::weak_ptr<char> weak = alive_.weak();
        bool hidden = hidden_;
        Pane *self = this;
        std::string which = folder_;
        // Starred: newest star first. As in Files, an item that is gone stays
        // listed (unavailable: mode 0) so it can still be taken off the list.
        std::vector<std::string> stars;
        if (in_starred())
            stars.assign(App::get().starred().items().rbegin(), App::get().starred().items().rend());
        recents_exec_.clear();
        recents_exec_.run([poster, weak, hidden, self, keep, which, stars] {
            std::shared_ptr<Listing> l;
            if (which == kStarred) {
                l = std::make_shared<Listing>();
                l->folder = kStarred;
                EntryOptions opt;
                opt.sniff = false;
                for (const auto &p : stars) {
                    Entry e;
                    if (!stat_path(p, e, opt))
                        e = Entry();
                    e.name = p; // the list spans folders: the entry carries its full path
                    l->entries.push_back(std::move(e));
                }
            } else {
                l = std::make_shared<Listing>(recents::list(recents::xbel_path(), hidden));
            }
            poster.post([weak, l, self, keep, which] {
                if (weak.expired() || self->folder() != which)
                    return;
                self->landed(l, keep);
            });
        });
        return;
    }
    ListOptions o;
    o.show_hidden = hidden_;
    o.sort = sort_;
    lister_->list(folder_, o, [this, keep](ListingPtr l) { landed(l, keep); });
}

void Pane::landed(ListingPtr l, bool keep) {
    if (!query_.empty())
        return; // search results are showing
    FileView *v = files();
    std::string cur_before = keep ? keep_current_ : std::string();
    int cur_row = v->current();
    bool same = false;
    if (showing_cached_) {
        // A remembered listing stays up until the re-read is complete, and
        // stays as it is (with its counts and peeks) when nothing changed.
        if (!l->complete)
            return;
        showing_cached_ = false;
        same = l->error.empty() && same_listing(model_.entries, l->entries);
    }
    if (carry_counts_)
        carry_counts(l->entries);
    // The file chooser's filter (picker mode): what it doesn't accept
    // stays out of the listing.
    std::vector<Entry> picked;
    const std::vector<Entry> *src = &l->entries;
    if (win_->picking()) {
        for (const auto &e : l->entries)
            if (win_->picker_shows(e))
                picked.push_back(e);
        src = &picked;
    }
    if (!same) {
        const bool can_move = !win_->picking() && l.use_count() == 1;
        if (!filter_.empty()) {
            if (can_move)
                all_ = std::move(l->entries);
            else
                all_ = *src;
            NameFilter f(filter_);
            model_.entries.clear();
            for (const auto &e : all_)
                if (f.matches(e))
                    model_.entries.push_back(e);
        } else {
            if (can_move)
                model_.entries = std::move(l->entries);
            else
                model_.entries = *src;
        }
        order_for_view(l->sort == sort_ && !in_recents());
    }
    model_.error = l->error;
    model_.loading = !l->complete;
    if (!same)
        v->reload(false);
    if ((!restore_marks_.empty() || !restore_current_.empty()) && l->complete) {
        SelectionBatch batch(*this);
        v->clear_selection();
        const RowIndex rows(model_.entries, model_.base, restore_marks_.size());
        int first = -1;
        for (const auto &n : restore_marks_) {
            int at = rows.name(n);
            if (at >= 0) {
                v->select(at, true);
                if (first < 0)
                    first = at;
            }
        }
        int c = rows.name(restore_current_);
        if (c >= 0)
            v->set_current(c, restore_marks_.empty());
        else if (first >= 0)
            v->set_current(first, false);
        else
            v->set_current(model_.count() > 0 ? 0 : -1, true);
        if (c >= 0 && !restore_marks_.empty())
            for (const auto &n : restore_marks_)
                if (int at = rows.name(n); at >= 0)
                    v->select(at, true);
        restore_marks_.clear();
        restore_current_.clear();
        pending_select_.clear();
    } else if (!pending_select_.empty()) {
        int at = model_.index_of_name(pending_select_);
        if (at < 0)
            at = model_.index_of_path(pending_select_);
        if (at >= 0) {
            v->set_current(at, true);
            if (l->complete)
                pending_select_.clear();
        } else {
            v->clear_selection();
        }
    } else if (keep) {
        SelectionBatch batch(*this);
        v->clear_selection();
        const RowIndex rows(model_.entries, model_.base, keep_paths_.size());
        int first = -1;
        for (const auto &p : keep_paths_) {
            int at = rows.path(p);
            if (at >= 0) {
                v->select(at, true);
                if (first < 0)
                    first = at;
            }
        }
        int c = rows.path(cur_before);
        if (c >= 0)
            v->set_current(c, false);
        else if (!keep_current_.empty() && cur_row >= 0 && model_.count() > 0)
            v->set_current(std::min(cur_row, model_.count() - 1), true); // the item went: the next one
    } else if (l->complete) {
        // Files focuses (and marks) the first entry of a folder it arrives in.
        v->set_current(model_.count() > 0 ? 0 : -1, true);
    }
    if (l->complete) {
        keep_paths_.clear();
        keep_current_.clear();
        if (l->error.empty())
            watch();
        count_folders();
        request_sizes();
        read_emblems();
        App::get().trim_soon();
    }
    if (view_ == View::Columns && !dual_)
        columns_->selection_changed();
    if (view_ == View::Space && !dual_)
        space_->sync();
    place_children();
    selection_changed();
    redraw();
}

// A folder's own time changes when something is added to it or removed, so
// after a live reload the folders with the same time hold as many items as
// before. Counting all of them again for one new file would read them all.
void Pane::carry_counts(std::vector<Entry> &entries) const {
    const std::vector<Entry> &old = filter_.empty() ? model_.entries : all_;
    std::size_t folders = 0;
    for (const auto &e : entries)
        folders += e.is_dir;
    const RowIndex rows(old, folder_, folders);
    for (auto &e : entries) {
        if (!e.is_dir || e.item_count >= 0)
            continue;
        const int at = rows.name(e.name);
        if (at >= 0 && old[size_t(at)].is_dir && old[size_t(at)].mtime_ns == e.mtime_ns)
            e.item_count = old[size_t(at)].item_count;
    }
}

void Pane::remember_listing() {
    // A remembered listing still being re-read is as good as when it was kept.
    const bool complete = !model_.loading || showing_cached_;
    showing_cached_ = false;
    if (folder_.empty() || in_recents() || !query_.empty() || !complete || !model_.error.empty() ||
        model_.entries.empty())
        return;
    CachedListing l;
    l.entries = filter_.empty() ? std::move(model_.entries) : std::move(all_);
    l.peeks = std::move(model_.peeks);
    model_.entries.clear();
    all_.clear();
    model_.peeks.clear();
    App::get().listings().put(ListingCache::key(folder_, hidden_, sort_), std::move(l));
}

bool Pane::recall_listing() {
    showing_cached_ = false;
    if (in_recents() || win_->picking())
        return false;
    CachedListing l;
    if (!App::get().listings().take(ListingCache::key(folder_, hidden_, sort_), l))
        return false;
    model_.entries = std::move(l.entries);
    model_.peeks = std::move(l.peeks);
    showing_cached_ = true;
    order_for_view();
    static const bool trace = std::getenv("FLO_TRACE_LISTINGS") != nullptr;
    if (trace)
        std::fprintf(stderr, "flo: recalled %s (%d entries, %zu remembered listings)\n", folder_.c_str(),
                     model_.count(), App::get().listings().listings());
    return true;
}

void Pane::count_folders() {
    if (model_.remote)
        return;
    std::vector<std::string> folders;
    for (int i = 0; i < model_.count(); ++i)
        if (model_.entries[size_t(i)].is_dir && model_.entries[size_t(i)].item_count < 0)
            folders.push_back(model_.path(i));
    if (folders.empty() || in_recents())
        return;
    lister_->count_items(
        folders, hidden_,
        [this](std::vector<FolderSummary> batch) {
            // Counting never moves rows, so one index serves the batch.
            const RowIndex rows(model_.entries, model_.base, batch.size());
            const RowIndex all(all_, folder_, filter_.empty() ? 0 : batch.size());
            for (auto &b : batch) {
                if (!filter_.empty())
                    if (int k = all.path(b.folder); k >= 0)
                        all_[size_t(k)].item_count = b.count;
                int at = rows.path(b.folder);
                if (at < 0)
                    continue;
                model_.entries[size_t(at)].item_count = b.count;
                if (b.peek.empty())
                    model_.peeks.erase(b.folder);
                else
                    model_.peeks[b.folder] = std::move(b.peek);
            }
            files()->redraw();
        },
        2);
}

void Pane::watch() {
    unwatch();
    const uint64_t gen = ++watch_gen_;
    auto weak = alive_.weak();
    const bool recents = in_recents();
    const std::string target = recents ? recents::xbel_path() : folder_;
    if (target.empty())
        return;
    auto again = [this, weak] {
        if (weak.expired() || !query_.empty())
            return;
        reload(true);
        carry_counts_ = true;
    };
    auto id_out = std::make_shared<int>(0);
    fo::tasks::run(
        [recents, target, again, id_out] {
            *id_out = recents ? App::get().watcher().watch_file(target, again)
                              : App::get().watcher().watch_folder(target, again);
        },
        [this, weak, gen, id_out] {
            if (weak.expired() || gen != watch_gen_) {
                if (*id_out)
                    App::get().watcher().unwatch(*id_out);
                return;
            }
            watch_id_ = *id_out;
        });
}

void Pane::unwatch() {
    ++watch_gen_;
    if (watch_id_)
        App::get().watcher().unwatch(watch_id_);
    watch_id_ = 0;
}

void Pane::reload(bool keep) {
    if (keep) {
        FileView *v = files();
        keep_paths_.clear();
        for (int i : v->selection())
            keep_paths_.push_back(model_.path(i));
        keep_current_ = model_.path(v->current());
    }
    model_.loading = true;
    carry_counts_ = false;
    files()->sync_spinner();
    files()->redraw();
    list_now(keep);
}

void Pane::go_up() {
    if (in_recents() || folder_ == "/")
        return;
    if (!crumbs_.empty() && crumbs_.front().second == folder_ && folder_ != xdg::home())
        return; // a trash or a mount root: nothing above to show
    navigate(path_dirname(folder_), path_basename(folder_));
}

void Pane::back() {
    if (back_.empty())
        return;
    std::string to = back_.back();
    back_.pop_back();
    forward_.push_back(folder_);
    std::string select = path_dirname(folder_) == to ? path_basename(folder_) : std::string();
    navigate(to, select, false);
}

void Pane::forward() {
    if (forward_.empty())
        return;
    std::string to = forward_.back();
    forward_.pop_back();
    back_.push_back(folder_);
    navigate(to, {}, false);
}

void Pane::go_home() { navigate(xdg::home()); }

// Files' omnibar starts from the absolute path, all of it selected.
std::string Pane::typed_path() const { return in_recents() ? std::string() : folder_; }

bool Pane::go_typed(const std::string &text) {
    if (is_network_uri(text)) {
        // Files' parse(): a bad address stays in the field to be fixed.
        NetworkLocation loc;
        std::string error = parse_network_uri(text, loc);
        if (!error.empty()) {
            fo::Toast::show(win_, fo::i18n::arg(fo::tr("Path: %1"), fo::tr(error.c_str())), 4, fo::Toast::Error);
            return false;
        }
        open_uri(loc.uri, loc.inline_password);
        return true;
    }
    if (!uri_scheme(text).empty() && uri_scheme(text) != "file") {
        open_uri(text);
        return true;
    }
    std::string p = expand_typed(text, folder_);
    if (p.empty())
        return false;
    if (is_dir(p)) {
        navigate(p);
        return true;
    }
    if (exists_nofollow(p)) {
        show_item(p);
        return true;
    }
    fo::Toast::show(win_, fo::i18n::arg(fo::tr("There's no folder %1"), quoted(tilde(p))), 3, fo::Toast::Error);
    return false;
}

void Pane::open_index(int i) {
    if (i < 0 || i >= model_.count())
        return;
    open_path(model_.path(i));
}

bool Pane::ops_busy() const { return ops_ && ops_->busy(); }

void Pane::open_path(const std::string &path) {
    if (path.empty())
        return;
    if (is_dir(path)) {
        navigate(path);
        return;
    }
    if (!exists_nofollow(path)) {
        fo::Toast::show(win_, fo::tr("This item is no longer available"), 3, fo::Toast::Error);
        return;
    }
    if (win_->picker_open(path))
        return; // the file chooser picks it
    if (in_trash_folder(path)) {
        fo::Toast::show(win_, fo::tr("Restore it first to open it"), 3);
        return;
    }
    open_default(path);
    Entry e;
    std::string mime = stat_path(path, e, EntryOptions{false}) ? e.mime : "";
    fo::tasks::run([path, mime] { recents::add(path, mime); });
}

void Pane::show_item(const std::string &path) {
    std::string dir = path_dirname(path);
    if (dir == folder_) {
        select_path(path);
        return;
    }
    navigate(dir, path_basename(path));
}

void Pane::open_peer(const std::string &host) {
    password_given_ = false;
    inline_password_.clear();
    busy_ = fo::i18n::arg(fo::tr("Connecting to %1\xE2\x80\xA6"), host.substr(0, host.find('.')));
    place_children();
    redraw();
    if (!mounter_)
        mounter_ = std::make_unique<Mounter>(App::get().queue());
    MountCallbacks cb;
    cb.on_request = [this](const MountRequest &r) { ask_mount(r); };
    cb.on_mounted = [this](const std::string &local, const std::string &landing) {
        busy_.clear();
        App::get().network_job(-1);
        App::get().refresh_shares();
        navigate(landing.empty() ? local : landing);
    };
    cb.on_failed = [this](const std::string &error) {
        busy_.clear();
        App::get().network_job(-1);
        if (!error.empty())
            show_message(error);
        place_children();
        redraw();
    };
    if (!mounter_->mount(sftp_uri(host), App::get().network().is_tailnet_host(host), cb)) {
        busy_.clear();
        fo::Toast::show(win_, fo::tr("Still connecting to another machine"), 3);
        return;
    }
    App::get().network_job(+1);
}

void Pane::open_uri(const std::string &uri, const std::string &password) {
    password_given_ = false;
    inline_password_ = password;
    busy_ = fo::i18n::arg(fo::tr("Connecting to %1\xE2\x80\xA6"), uri);
    place_children();
    redraw();
    if (!mounter_)
        mounter_ = std::make_unique<Mounter>(App::get().queue());
    MountCallbacks cb;
    cb.on_request = [this](const MountRequest &r) { ask_mount(r); };
    cb.on_mounted = [this, uri](const std::string &local, const std::string &landing) {
        busy_.clear();
        inline_password_.clear();
        App::get().network_job(-1);
        App::get().refresh_shares();
        navigate(landing.empty() ? local : landing);
        App::get().remember_server(uri); // the Connect dialog's recent servers
        fo::Toast::show(win_, fo::i18n::arg(fo::tr("Connected to %1"), uri), 3);
    };
    cb.on_failed = [this, uri](const std::string &error) {
        busy_.clear();
        inline_password_.clear();
        App::get().network_job(-1);
        if (!error.empty())
            show_message(uri + ": " + error);
        if (uri.compare(0, 6, "smb://") == 0 &&
            (error.find("Invalid argument") != std::string::npos ||
             error.find("Failed to retrieve share list") != std::string::npos)) {
            fo::Dialog::confirm(
                win_, fo::tr("Legacy SMB1 server?"),
                fo::tr("Apple Time Capsule and older SMB1 servers require the optional Apple Time Capsule plugin."),
                fo::tr("Plugins\xE2\x80\xA6"),
                [this](bool yes) {
                    if (yes)
                        win_->open_plugins("timecapsule");
                });
        }
        place_children();
        redraw();
    };
    if (!mounter_->mount(uri, false, cb)) {
        busy_.clear();
        inline_password_.clear();
        // Files: one network job at a time.
        fo::Toast::show(win_, fo::tr("Wait for the network connection in progress"), 3);
        return;
    }
    App::get().network_job(+1);
}

// GVfs's questions come in paragraphs. The dialog wraps each one; this only
// tidies spacing: tabs become spaces, runs of spaces and of blank lines
// shrink to one, and the ends are trimmed.
static std::string tidy_paragraphs(const std::string &text) {
    std::string out;
    for (char c : text) {
        if (c == '\r')
            continue;
        if (c == '\t')
            c = ' ';
        if (c == ' ' && (out.empty() || out.back() == ' ' || out.back() == '\n'))
            continue;
        if (c == '\n') {
            while (!out.empty() && out.back() == ' ')
                out.pop_back();
            if (out.empty() || (out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n'))
                continue;
        }
        out += c;
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\n'))
        out.pop_back();
    return out;
}

void Pane::ask_mount(const MountRequest &r) {
    fo::DialogSpec s;
    s.scrim_cancels = false;
    s.message = tidy_paragraphs(r.message);
    uint64_t id = r.id;
    if (r.kind == MountRequest::Password && !inline_password_.empty() && !password_given_) {
        // The password typed in the URI answers the first request once.
        std::string pw;
        pw.swap(inline_password_);
        password_given_ = true;
        if (mounter_)
            mounter_->reply_password(id, r.user, pw, r.domain);
        return;
    }
    if (r.kind == MountRequest::Password) {
        s.title = fo::tr("Sign in");
        // Asked again after an answer: the password didn't work.
        if (password_given_)
            s.message = std::string(fo::tr("That password didn't work. Try again.")) + " " + s.message;
        password_given_ = false;
        bool user = r.needs_user, domain = r.needs_domain;
        if (user)
            s.fields.push_back({fo::tr("User"), r.user});
        if (domain)
            s.fields.push_back({fo::tr("Domain"), r.domain});
        fo::DialogField pw;
        pw.placeholder = fo::tr("Password");
        pw.secret = true;
        s.fields.push_back(pw);
        s.focus_field = int(s.fields.size()) - 1;
        s.buttons = {fo::tr("Cancel"), fo::tr("Connect")};
        std::string default_user = r.user, default_domain = r.domain;
        fo::Dialog::ask(win_, s, [this, id, user, domain, default_user, default_domain](const fo::DialogAnswer &a) {
            if (!mounter_)
                return;
            if (a.button != 1) {
                mounter_->abort(id);
                return;
            }
            size_t k = 0;
            std::string u = user ? a.values[k++] : default_user;
            std::string d = domain ? a.values[k++] : default_domain;
            password_given_ = true;
            mounter_->reply_password(id, u, a.values[k], d);
        });
    } else {
        s.title = fo::tr("Connect");
        s.buttons = r.choices.empty() ? std::vector<std::string>{fo::tr("OK")} : r.choices;
        fo::Dialog::ask(win_, s, [this, id](const fo::DialogAnswer &a) {
            if (!mounter_)
                return;
            if (a.button < 0)
                mounter_->abort(id);
            else
                mounter_->reply_choice(id, a.button);
        });
    }
}

void Pane::mount_volume(const std::string &id) {
    busy_ = fo::tr("Mounting\xE2\x80\xA6");
    place_children();
    App::get().devices().mount(id, [this](bool ok, const std::string &path, const std::string &error) {
        busy_.clear();
        if (ok && !path.empty())
            navigate(path);
        else
            show_message(error.empty() ? fo::tr("The drive couldn't be mounted.") : error);
        place_children();
        redraw();
    });
}

// --- Selection ------------------------------------------------------------------

int Pane::current() const { return files()->current(); }

const Entry *Pane::current_entry() const {
    int i = current();
    return i >= 0 && i < model_.count() ? &model_.entries[size_t(i)] : nullptr;
}

std::string Pane::current_path() const { return model_.path(current()); }

std::vector<std::string> Pane::selected_paths() const {
    std::vector<std::string> out;
    for (int i : files()->selection())
        out.push_back(model_.path(i));
    if (out.empty() && current() >= 0)
        out.push_back(current_path());
    return out;
}

void Pane::select_path(const std::string &path) {
    int at = model_.index_of_path(path);
    if (at >= 0)
        files()->set_current(at, true);
    else
        pending_select_ = path;
}

void Pane::focus_view() {
    win_->set_active(this);
    Fl_Widget *target = (view_ == View::Space && !dual_) ? static_cast<Fl_Widget *>(space_)
                                                         : static_cast<Fl_Widget *>(files());
    target->take_focus();
    // The window gives the keyboard back here when it regains the focus.
    win_->remember_focus(target);
}

void Pane::selection_changed() {
    if (selecting_ > 0)
        return; // SelectionBatch: whoever holds it reports the change once
    if (dual_)
        redraw(); // the footer's marks
    if (view_ == View::Columns)
        columns_->selection_changed();
    if (view_ == View::Space && !dual_)
        space_->redraw(); // marks
    if (tools_->visible() && wanted_tools() != tools_shown_)
        set_tools();
    win_->pane_selected(this);
    PreviewClient &pv = App::get().preview();
    if (pv.running() && pv.owner() == this) {
        std::string p = current_path();
        if (!p.empty())
            pv.follow(p, this);
    }
}

// --- Actions ----------------------------------------------------------------------

bool Pane::in_trash() const { return in_trash_folder(folder_); }

bool Pane::typing() const { return win_->typing() || win_->modal_open(); }

void Pane::copy(bool cut) {
    auto paths = selected_paths();
    if (paths.empty())
        return;
    if (cut && (in_trash() || in_recents()))
        cut = false;
    App::get().copy_files(paths, cut);
    fo::Toast::show(win_, cut ? fo::trn("Cut %n items", int(paths.size())) : fo::trn("Copied %n items", int(paths.size())),
                    2);
}

void Pane::paste(const std::string &into) {
    std::string target = into.empty() ? folder_ : into;
    if (in_recents() && into.empty()) {
        fo::Toast::show(win_, fo::tr("Recents can't hold files"), 3, fo::Toast::Error);
        return;
    }
    if (in_trash_folder(target)) {
        fo::Toast::show(win_, fo::tr("Delete moves things to the trash; pasting there doesn't"), 3, fo::Toast::Error);
        return;
    }
    paste_pending_ = true;
    paste_into_ = target;
    Fl::paste(*this, 1, Fl::clipboard_plain_text);
}

void Pane::copy_path() {
    auto paths = selected_paths();
    if (paths.empty() && !in_recents())
        paths.push_back(folder_);
    std::string text;
    for (const auto &p : paths)
        text += (text.empty() ? "" : "\n") + p;
    App::get().copy_text(text);
    fo::Toast::show(win_, paths.size() == 1 ? fo::tr("Copied the path") : fo::trn("Copied %n paths", int(paths.size())), 2);
}

void Pane::rename() {
    const Entry *e = current_entry();
    if (!e || in_trash() || in_recents() || !query_.empty()) {
        if (e && (in_recents() || !query_.empty()))
            fo::Toast::show(win_, fo::tr("Rename it from its folder"), 2);
        return;
    }
    std::string path = current_path(), name = display_name(*e);
    size_t ext = extension_start(name, e->is_dir);
    auto *d = fo::Dialog::prompt(win_, fo::tr("Rename"), "", name, fo::tr("Rename"),
                                 [this, path, name](bool ok, const std::string &text) {
                                     if (ok && text != name)
                                         ops_->rename(path, text);
                                 },
                                 0, ext == std::string::npos ? -1 : int(ext));
    d->on_validate([d, path, name](const std::string &s) {
        if (!valid_file_name(s)) {
            d->set_error(fo::tr("A name can't be empty, contain / or be . or .."));
            return false;
        }
        if (s != name && exists_nofollow(path_join(path_dirname(path), s))) {
            d->set_error(fo::tr("That name is taken"));
            return false;
        }
        return true;
    });
}

void Pane::duplicate() {
    if (in_trash() || in_recents())
        return;
    auto paths = selected_paths();
    if (!paths.empty())
        ops_->duplicate(paths);
}

bool Pane::can_create() const { return !folder_.empty() && !is_virtual_folder(folder_) && !in_trash_folder(folder_); }

void Pane::create_and_open(const std::string &path, std::function<void()> then) {
    after_open_ = std::move(then);
    opening_op_ = ops_->new_folder_path(path);
}

void Pane::new_folder(const std::string &into) {
    const std::string target = into.empty() ? folder_ : into;
    if (target.empty() || is_virtual_folder(target) || in_trash_folder(target))
        return;
    const std::string base = fo::tr("New folder");
    std::string initial = base;
    for (int n = 2; n < 1000 && exists_nofollow(path_join(target, initial)); ++n)
        initial = base + " " + std::to_string(n);
    auto *d = fo::Dialog::prompt(win_, fo::tr("Create folder"), "", initial, fo::tr("Create"),
                                 [this, target](bool ok, const std::string &name) {
                                     if (!ok)
                                         return;
                                     // The file chooser goes into the new folder:
                                     // it was made to pick or save there.
                                     if (win_->picking())
                                         create_and_open(path_join(target, name), [this] { win_->picker_focus(); });
                                     else
                                         ops_->new_folder(target, name);
                                 },
                                 0, -1);
    d->on_validate([d, target](const std::string &s) {
        if (!valid_file_name(s)) {
            d->set_error(fo::tr("A name can't be empty, contain / or be . or .."));
            return false;
        }
        if (exists_nofollow(path_join(target, s))) {
            d->set_error(fo::tr("That name is taken"));
            return false;
        }
        return true;
    });
}

void Pane::delete_selected() {
    auto paths = selected_paths();
    if (paths.empty())
        return;
    if (in_starred()) {
        // Files: Delete takes the entry off the list; the file is not touched.
        Starred &st = App::get().starred();
        int n = st.remove(paths);
        if (n > 0 && st.save()) {
            fo::Toast::show(win_, n == 1 ? fo::i18n::arg(fo::tr("Removed from Starred: %1 \xC2\xB7 the file was not touched"),
                                                          path_basename(paths[0]))
                                         : fo::trn("%n items removed from starred", n),
                            3);
            reload(true);
        }
        return;
    }
    if (in_recents()) {
        // Files: Delete takes the entries off Recents; the files stay.
        auto result = std::make_shared<int>(0);
        MainWindow *win = win_;
        fo::tasks::run([paths, result] { *result = recents::remove(paths); },
                       [win, paths, result] {
                           // The watcher reloads the list; the toast only
                           // while the window is still open.
                           const auto &all = App::get().windows();
                           if (std::find(all.begin(), all.end(), win) == all.end())
                               return;
                           const int n = *result;
                           if (n < 0)
                               fo::Toast::show(win, fo::tr("Couldn't remove it from Recents"), 3, fo::Toast::Error);
                           else if (n > 0)
                               fo::Toast::show(win, paths.size() == 1
                                                         ? fo::i18n::arg(fo::tr("Removed from Recents: %1 \xC2\xB7 the file was not touched"),
                                                                         path_basename(paths[0]))
                                                         : fo::trn("%n items removed from Recents", int(paths.size())),
                                               3);
                       });
        return;
    }
    if (in_trash())
        confirm_delete(paths);
    else
        ops_->trash(paths);
}

void Pane::confirm_delete(const std::vector<std::string> &paths, bool direct) {
    if (paths.empty())
        return;
    std::string msg = paths.size() == 1
                          ? fo::i18n::arg(fo::tr("%1 will be deleted permanently. This can't be undone."),
                                          quoted(path_basename(paths[0])))
                          : fo::trn("%n items will be deleted permanently. This can't be undone.", int(paths.size()));
    if (direct)
        msg = std::string(fo::tr("No trash is available on this drive.")) + "\n" + msg;
    fo::Dialog::confirm(win_, fo::tr("Delete for good?"), msg, fo::tr("Delete"),
                        [this, paths, direct](bool yes) {
                            if (!yes)
                                return;
                            if (direct)
                                ops_->delete_direct(paths, true);
                            else
                                ops_->delete_permanently(paths, true);
                        },
                        true);
}

void Pane::empty_trash() {
    int count = in_trash() ? model_.count() : int(trash::list().size());
    if (count == 0)
        return;
    fo::Dialog::confirm(win_, fo::tr("Empty the trash?"),
                        fo::trn("%n items will be deleted permanently. This can't be undone.", count),
                        fo::tr("Empty Trash"),
                        [this](bool yes) {
                            if (yes)
                                ops_->empty_trash(true);
                        },
                        true);
}

void Pane::restore(const std::vector<std::string> &paths) {
    if (!paths.empty())
        ops_->restore(paths);
}

void Pane::undo() { ops_->undo(); }
void Pane::redo() { ops_->redo(); }

void Pane::toggle_hidden() {
    hidden_ = !hidden_;
    App::get().settings().show_hidden = hidden_;
    App::get().save_settings();
    win_->pane_view_changed(this);
    if (!query_.empty())
        set_query(query_);
    else
        reload(true);
    if (view_ == View::Columns)
        columns_->refresh();
}

void Pane::set_sort(SortMode m, bool remember) {
    sort_ = m;
    if (remember) {
        App::get().settings().sort = m;
        App::get().save_settings();
    }
    win_->pane_view_changed(this);
    if (query_.empty())
        reload(true);
    if (view_ == View::Columns)
        columns_->refresh();
}

void Pane::sort_menu() {
    std::vector<fo::MenuItem> items;
    const char *labels[] = {"Name", "Kind", "Newest", "Oldest", "Size"};
    for (int k = 0; k < 5; ++k) {
        SortMode m = kSorts[k];
        // A flipped column keeps its criterion checked.
        const bool on = m == sort_ || (m == SortMode::Name && sort_ == SortMode::NameDesc) ||
                        (m == SortMode::Kind && sort_ == SortMode::KindDesc) ||
                        (m == SortMode::Size && sort_ == SortMode::SizeAsc);
        items.push_back(fo::MenuItem(fo::tr(labels[k]), "", [this, m] { set_sort(m); }).check(on));
    }
    if (list_header_->visible())
        fo::PopupMenu::open_below(win_, list_header_->x(), list_header_->y(), 200, list_header_->h(), items);
    else
        fo::PopupMenu::open_at(win_, x() + 40, y() + 40, items);
}

void Pane::toggle_pin(const std::string &path) {
    std::string target = path;
    if (target.empty()) {
        const Entry *e = current_entry();
        target = e && e->is_dir ? current_path() : folder_;
    }
    if (target.empty() || is_virtual_folder(target))
        return;
    if (places::is_pinned(target)) {
        places::unpin(target);
        fo::Toast::show(win_, fo::i18n::arg(fo::tr("Unpinned %1"), path_basename(target)), 2);
    } else {
        std::string problem = places::pin(target);
        if (!problem.empty()) {
            fo::Toast::show(win_, problem, 3, fo::Toast::Error);
            return;
        }
        fo::Toast::show(win_, fo::i18n::arg(fo::tr("Pinned %1"), path_basename(target)), 2);
    }
    App::get().refresh_places();
}

void Pane::toggle_star() {
    std::vector<std::string> paths;
    for (const auto &p : selected_paths())
        if (!p.empty() && p[0] == '/' && !in_trash_folder(p))
            paths.push_back(p);
    if (paths.empty()) {
        fo::Toast::show(win_, fo::tr("Star: select a file or folder"), 2.5);
        return;
    }
    Starred &st = App::get().starred();
    int n = st.toggle(paths);
    if (n == 0 || !st.save()) {
        fo::Toast::show(win_, st.error().empty() ? fo::tr("The starred list can't be saved.") : fo::tr(st.error().c_str()),
                        3, fo::Toast::Error);
        if (n != 0)
            st.load();
        return;
    }
    std::string msg = n == 1    ? fo::tr("Starred \xC2\xB7 Ctrl+Alt+E opens Starred")
                      : n > 1   ? fo::trn("%n items starred", n)
                      : n == -1 ? fo::tr("Removed from starred")
                                : fo::trn("%n items removed from starred", -n);
    fo::Toast::show(win_, msg, 2.5);
    if (in_starred())
        reload(true);
    else
        files()->redraw();
}

void Pane::show_properties() {
    std::vector<std::string> paths;
    for (const auto &p : selected_paths())
        if (!p.empty() && p[0] == '/')
            paths.push_back(p);
    PropertiesDialog::open(win_, paths);
}

void Pane::preview() {
    PreviewClient &pv = App::get().preview();
    std::string p = current_path();
    if (p.empty() && !pv.running())
        return;
    pv.toggle(p, hidden_, sort_mode_name(sort_), [this](const std::string &to) { select_path(to); }, this);
}

void Pane::open_with(const std::string &path, const std::string &app) {
    if (!launch_app(app, {path}))
        show_message(fo::tr("The application couldn't be started."));
}

void Pane::set_default(const std::string &mime, const std::string &app, const std::string &name) {
    auto error = std::make_shared<std::string>();
    std::weak_ptr<char> weak = alive_.weak();
    fo::tasks::run([error, mime, app] { *error = set_default_app(mime, app); },
                   [this, weak, error, mime, name] {
                       if (weak.expired())
                           return;
                       if (!error->empty()) {
                           show_message(fo::i18n::arg(fo::tr("The default couldn't be changed: %1"), *error));
                           return;
                       }
                       std::string type = type_description(mime);
                       fo::Toast::show(win_,
                                       fo::i18n::arg(fo::i18n::arg(fo::tr("%1 now opens %2 files"), name),
                                                     type.empty() ? mime : type),
                                       3);
                   });
}

// Share offers only what this machine has, as in Folio: a Dropbox link
// for things in the Dropbox folder while Dropbox runs, LocalSend when it is
// installed, and Taildrop to the online tailnet machines (its own menu,
// last). With none of them there is no Share at all.
std::vector<fo::MenuItem> Pane::share_menu(const std::vector<std::string> &paths, const std::string &target) {
    using fo::MenuItem;
    std::vector<MenuItem> share;
    if (paths.empty() || target.empty())
        return share;
    const PlacesData &pd = App::get().places();
    const std::string dropbox = xdg::home() + "/Dropbox/";
    const Settings &on = App::get().settings();
    // The plugin of the same name, once installed, takes the place of what
    // Flo does by itself with the app.
    auto by_plugin = [](const char *id) {
        const auto &all = plugins::active_plugins();
        return std::any_of(all.begin(), all.end(), [id](const plugins::PluginInfo &p) { return p.id == id; });
    };
    if (on.plugin_on("dropbox") && target.compare(0, dropbox.size(), dropbox) == 0 && !pd.dropbox.empty() && pd.dropbox != "stopped")
        share.push_back(MenuItem(fo::tr("Dropbox Link"), "", [this, target] { dropbox_link(target); }));
    if (on.plugin_on("localsend") && !by_plugin("localsend") && !xdg::find_program("localsend").empty())
        share.push_back(MenuItem(fo::tr("LocalSend\xE2\x80\xA6"), "", [this, paths] { share_localsend(paths); }));
    if (on.plugin_on("tailscale") && !by_plugin("tailscale") && !pd.peers.empty()) {
        std::vector<MenuItem> sub;
        for (const auto &p : pd.peers) {
            std::string host = p.host.empty() ? p.name : p.host, name = p.name;
            sub.push_back(MenuItem(p.name, "", [this, paths, host, name] { share_taildrop(paths, host, name); }));
        }
        share.push_back(MenuItem(fo::tr("Taildrop"), "", nullptr, sub));
    }
    for (auto &item : plugin_items(paths, true))
        share.push_back(std::move(item));
    for (const auto &s : plugins::installed_sessions()) {
        if (s.session.on != "selection" && s.session.on != "both")
            continue;
        const auto plug = s.plugin;
        const auto decl = s.session;
        const std::string dest = folder();
        share.push_back(MenuItem(decl.label, "", [this, plug, decl, paths, dest] {
            PluginSessionDialog::open(win_, plug, decl, paths, dest, [this](const std::string &) { reload(true); });
        }).with_icon(decl.icon));
    }
    return share;
}

void Pane::run_tool(const std::vector<std::string> &argv, const std::string &busy, int timeout_ms,
                    std::function<void(const ProcessResult &)> done) {
    busy_ = busy;
    place_children();
    redraw();
    auto result = std::make_shared<ProcessResult>();
    std::weak_ptr<char> weak = alive_.weak();
    fo::tasks::run(
        [result, argv, timeout_ms] {
            RunOptions o;
            o.timeout_ms = timeout_ms;
            o.max_output = 64 * 1024;
            *result = run_process(argv, o);
        },
        [this, weak, result, done] {
            if (weak.expired())
                return;
            busy_.clear();
            place_children();
            redraw();
            done(*result);
        });
}

static std::string trimmed(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
        s.pop_back();
    size_t a = s.find_first_not_of(" \n");
    return a == std::string::npos ? std::string() : s.substr(a);
}

void Pane::dropbox_link(const std::string &path) {
    const std::string name = path_basename(path);
    if (xdg::find_program("dropbox-cli").empty()) {
        show_message(fo::tr("Dropbox links need dropbox-cli, which isn't installed."));
        return;
    }
    run_tool({"dropbox-cli", "sharelink", path},
             fo::i18n::arg(fo::tr("Getting a Dropbox link for %1\xE2\x80\xA6"), name), 30000,
             [this, name](const ProcessResult &r) {
                 // dropbox-cli prints the link, or a sentence saying why not.
                 std::string out = trimmed(r.out);
                 std::string link = trimmed(out.substr(out.rfind('\n') == std::string::npos ? 0 : out.rfind('\n') + 1));
                 if (!r.ok() || link.compare(0, 8, "https://") != 0) {
                     std::string why = out.empty() ? trimmed(r.err) : out;
                     show_message(fo::i18n::arg(fo::i18n::arg(fo::tr("Couldn't get a Dropbox link for %1: %2"), name), why));
                     return;
                 }
                 App::get().copy_text(link);
                 fo::Toast::show(win_, fo::i18n::arg(fo::tr("Dropbox link for %1 copied."), name), 3);
             });
}

void Pane::share_localsend(const std::vector<std::string> &paths) {
    // The same command Omarchy's Nautilus extension runs.
    std::vector<std::string> argv = {"localsend", "--headless", "send"};
    argv.insert(argv.end(), paths.begin(), paths.end());
    if (paths.empty())
        return;
    if (xdg::find_program("localsend").empty() || !spawn_detached(argv))
        show_message(fo::tr("Sharing nearby needs LocalSend, which isn't installed."));
}

void Pane::share_taildrop(const std::vector<std::string> &paths, const std::string &host, const std::string &name) {
    if (paths.empty())
        return;
    if (xdg::find_program("tailscale").empty()) {
        show_message(fo::tr("Sending with Taildrop needs tailscale, which isn't installed."));
        return;
    }
    std::vector<std::string> argv = {"tailscale", "file", "cp"};
    argv.insert(argv.end(), paths.begin(), paths.end());
    argv.push_back(host + ":");
    run_tool(argv, fo::i18n::arg(fo::tr("Sending to %1\xE2\x80\xA6"), name), -1, [this, name](const ProcessResult &r) {
        if (!r.ok())
            show_message(fo::i18n::arg(fo::i18n::arg(fo::tr("Couldn't send to %1: %2"), name), trimmed(r.err)));
        else
            fo::Toast::show(win_, fo::i18n::arg(fo::tr("Sent to %1"), name), 3);
    });
}

void Pane::compress() {
    auto paths = selected_paths();
    if (!paths.empty() && !in_trash())
        ops_->compress(paths);
}

void Pane::extract(const std::string &path) {
    if (!path.empty())
        ops_->extract(path);
}

void Pane::drop_into(const std::vector<std::string> &paths, const std::string &folder) {
    if (paths.empty() || folder.empty() || is_virtual_folder(folder))
        return;
    bool all_here = std::all_of(paths.begin(), paths.end(),
                                [&](const std::string &p) { return path_dirname(p) == folder || p == folder; });
    if (all_here)
        return;
    if (in_trash_folder(folder)) {
        ops_->trash(paths);
        return;
    }
    ops_->drop(paths, folder, ConflictPolicy::Ask);
}

void Pane::start_drag() {
    auto paths = selected_paths();
    if (paths.empty())
        return;
    // Offered as text/uri-list too, so other apps take the files (FLTK's
    // own Fl::dnd() offers only text on Wayland). The card under the
    // pointer shows the pressed item, with the count when there are more.
    fo::dnd::Preview card;
    if (const Entry *e = current_entry()) {
        card.label = display_name(*e);
        card.icon = kind_icon(*e);
        card.color = e->is_dir ? fo::theme().blue() : kind_color(*e);
    }
    fo::dnd::start_files(paths, card);
}

bool Pane::escape() {
    if (job_ && !progress_on_) {
        cancel_job();
        return true;
    }
    FileView *v = files();
    if (v->selection_count() > 1) {
        v->set_current(v->current(), true);
        return true;
    }
    if (!filter_.empty()) {
        set_filter("");
        return true;
    }
    if (!query_.empty()) {
        set_query("");
        return true;
    }
    return false;
}

void Pane::set_query(const std::string &q) {
    std::string t = q;
    while (!t.empty() && t.back() == ' ')
        t.pop_back();
    while (!t.empty() && t.front() == ' ')
        t.erase(0, 1);
    if (t == query_ && !t.empty())
        return;
    if (query_.empty() && !t.empty())
        remember_listing(); // the folder comes back at once when the search ends
    query_ = t;
    if (query_.empty()) {
        searcher_->close_session();
        searching_ = false;
        files()->show_folders(false);
        files()->empty_text(fo::tr("Empty"));
        model_.entries.clear();
        model_.peeks.clear();
        model_.loading = true;
        if (recall_listing())
            files()->reload(true);
        list_now(false);
        place_children();
        return;
    }
    model_.entries.clear();
    model_.error.clear();
    model_.loading = true;
    searching_ = true;
    order_for_view(); // results have no groups: the folder's headings go
    files()->reload(true);
    files()->set_current(-1, true);
    files()->show_folders(true);
    files()->empty_text(fo::tr("No matches"));
    win_->pane_selected(this);
    SearchOptions o;
    o.show_hidden = hidden_;
    searcher_->start(
        folder_, query_, o,
        [this](std::vector<Entry> &&batch) {
            for (auto &e : batch)
                model_.entries.push_back(std::move(e));
            order_for_view();
            files()->reload(false);
            win_->pane_selected(this); // the status bar counts the matches as they come
        },
        [this](const SearchStats &) {
            searching_ = false;
            model_.loading = false;
            place_children();
            files()->redraw();
            win_->pane_selected(this);
        });
    place_children();
    redraw();
}

void Pane::menu_from_keyboard() {
    int cur = current();
    int x, y, w, h;
    if (cur >= 0 && files()->item_rect(cur, x, y, w, h))
        context_menu(cur, x + std::min(w / 2, 120), y + h / 2);
    else
        context_menu(-1, files()->x() + 40, files()->y() + 40);
}

void Pane::context_menu(int index, int x, int y, FolderModel *where, const std::string &folder) {
    win_->set_active(this);
    std::vector<fo::MenuItem> m = menu_for(index, where, folder);
    remap_menu_keys(m);
    fo::PopupMenu::open_at(win_, x, y, m);
}

std::vector<fo::MenuItem> Pane::menu_for(int index, FolderModel *where, const std::string &folder_in) {
    using fo::MenuItem;
    if (!where)
        where = &model_;
    std::string folder = folder_in.empty() ? folder_ : folder_in;
    bool item = index >= 0 && index < where->count();
    Entry e = item ? where->entries[size_t(index)] : Entry();
    std::string target = item ? where->path(index) : std::string();
    bool for_folder = item && e.is_dir;
    bool for_selection = item && where == &model_ && files()->selected(index) && files()->selection_count() > 1;
    std::vector<std::string> paths = !item ? std::vector<std::string>() : for_selection ? selected_paths()
                                                                                         : std::vector<std::string>{target};
    bool trash_view = in_trash_folder(folder) || (item && in_trash_folder(target));
    bool recents = is_virtual_folder(folder);
    int n = int(paths.size());
    std::vector<MenuItem> m;
    if (item && recents) {
        // Files' menu of a Recents / Starred row: only listing commands, no
        // file action (context_menu.rs open_virtual).
        const bool gone = e.mode == 0;
        const bool starred = App::get().starred().contains(target);
        m.push_back(MenuItem(fo::tr("Open"), "Enter", [this, target] { open_path(target); })
                        .with_icon("open")
                        .disabled(gone));
        m.push_back(MenuItem(fo::tr("Open containing folder"), "Ctrl+Alt+O", [this, target] { show_item(target); })
                        .with_icon("folder-open")
                        .disabled(!is_dir(path_dirname(target))));
        if (folder == kStarred)
            m.push_back(MenuItem(fo::tr("Remove from Starred (the file is not deleted)"), "Delete", [this, target] {
                select_path(target);
                delete_selected();
            }).with_icon("x"));
        else
            m.push_back(MenuItem(fo::tr("Remove from Recents (the file is not deleted)"), "Delete", [this, target] {
                select_path(target);
                delete_selected();
            }).with_icon("x"));
        m.push_back(MenuItem(starred ? fo::tr("Remove from starred") : fo::tr("Star"), "Ctrl+E", [this, target] {
            select_path(target);
            toggle_star();
        }).with_icon(starred ? "star-outline" : "star"));
        return m;
    }
    if (item && trash_view)
        m.push_back(MenuItem(n > 1 ? fo::trn("Restore %n Items", n) : fo::tr("Restore"), "", [this, paths] { restore(paths); }));
    if (!item && trash_view)
        m.push_back(MenuItem(fo::tr("Empty Trash\xE2\x80\xA6"), "", [this] { empty_trash(); }));
    if (item) {
        m.push_back(MenuItem(fo::tr("Open focused item"), "Enter", [this, target] { open_path(target); }).with_icon("open"));
        if (for_folder && !trash_view) {
            m.push_back(MenuItem(fo::tr("Open in a new tab"), "Ctrl+Enter", [this, target] { win_->new_tab(target); })
                            .with_icon("plus"));
            m.push_back(MenuItem(fo::tr("Open in the other pane"), "F9",
                                 [this, target] { win_->open_in_other_pane(this, target); })
                            .with_icon("columns"));
        }
        if (!for_folder && !trash_view) {
            auto apps = apps_for(e.mime);
            if (apps.size() > 1) {
                std::vector<MenuItem> sub;
                for (const auto &a : apps) {
                    std::string id = a.id;
                    sub.push_back(MenuItem(a.is_default ? fo::i18n::arg(fo::tr("%1 (default)"), a.name) : a.name, "",
                                           [this, target, id] { open_with(target, id); }));
                }
                // Changing the default is its own choice, never a side
                // effect of opening with another application.
                std::vector<MenuItem> defaults;
                std::string mime = e.mime ? e.mime : "";
                for (const auto &a : apps) {
                    if (a.is_default)
                        continue;
                    std::string id = a.id, name = a.name;
                    defaults.push_back(MenuItem(name, "", [this, mime, id, name] { set_default(mime, id, name); }));
                }
                if (!defaults.empty() && !mime.empty()) {
                    sub.push_back(MenuItem::separator());
                    sub.push_back(MenuItem(fo::tr("Set Default"), "", nullptr, defaults));
                }
                m.push_back(MenuItem(fo::tr("Open with\xE2\x80\xA6"), "Ctrl+Shift+O", nullptr, sub).with_icon("external-link"));
            }
        }
        m.push_back(MenuItem(fo::tr("Preview"), "Space", [this, target, where] {
            if (where == &model_) {
                select_path(target);
                preview();
            } else {
                show_item(target);
            }
        }).with_icon("eye"));
        m.push_back(MenuItem(fo::tr("Properties"), "Alt+Enter", [this, target] {
            PropertiesDialog::open(win_, {target});
        }).with_icon("info").disabled(n > 1));
        m.push_back(MenuItem::separator());
    }
    bool change = !trash_view && !recents;
    if (change && item && where == &model_ && query_.empty()) {
        m.push_back(MenuItem(fo::tr("Rename"), "F2", [this, target] {
            select_path(target);
            rename();
        }).with_icon("edit"));
        m.push_back(MenuItem(fo::tr("Duplicate"), "", [this, paths] { ops_->duplicate(paths); }).with_icon("copy"));
    }
    if (item)
        m.push_back(MenuItem(fo::tr("Copy"), "Ctrl+C", [this, paths] {
            App::get().copy_files(paths, false);
            fo::Toast::show(win_, fo::trn("Copied %n items", int(paths.size())), 2);
        }).with_icon("copy"));
    if (item && change)
        m.push_back(MenuItem(fo::tr("Cut"), "Ctrl+X", [this, paths] {
            App::get().copy_files(paths, true);
            fo::Toast::show(win_, fo::trn("Cut %n items", int(paths.size())), 2);
        }).with_icon("cut"));
    if (change && (!item || for_folder)) {
        std::string into = item ? target : folder;
        m.push_back(MenuItem(for_folder ? fo::tr("Paste into folder") : fo::tr("Paste"), item ? "" : "Ctrl+V",
                             [this, into] { paste(into); }).with_icon("paste"));
    }
    m.push_back(MenuItem(fo::tr("Copy path"), "Ctrl+Alt+C", [this, paths, folder] {
        std::vector<std::string> ps = paths.empty() ? std::vector<std::string>{folder} : paths;
        std::string text;
        for (const auto &p : ps)
            text += (text.empty() ? "" : "\n") + p;
        App::get().copy_text(text);
        fo::Toast::show(win_, fo::tr("Copied the path"), 2);
    }).with_icon("link"));
    if (!item && change)
        m.push_back(MenuItem(fo::tr("Create folder"), "F7", [this, folder] { new_folder(folder); }).with_icon("folder-plus"));
    if (!item && change)
        m.push_back(MenuItem(fo::tr("Create file"), "Ctrl+N", [this, folder] { new_file(folder); }).with_icon("file"));
    m.push_back(MenuItem::separator());
    if (item && change) {
        m.push_back(MenuItem(fo::tr("Compress"), "", [this, paths] { ops_->compress(paths); }).with_icon("compress"));
        if (e.kind == Kind::Archive && !e.is_dir)
            m.push_back(MenuItem(fo::tr("Extract here"), "", [this, target] { extract(target); }).with_icon("extract"));
        auto share = share_menu(paths, target);
        if (!share.empty())
            m.push_back(MenuItem(fo::tr("Share"), "", nullptr, share).with_icon("share"));
    }
    if (!trash_view) {
        auto tools = plugin_items(item ? paths : std::vector<std::string>{}, false);
        if (!tools.empty())
            m.push_back(MenuItem(fo::tr("Tools"), "", nullptr, tools).with_icon("zap"));
    }
    if (item && !trash_view) {
        bool starred = !paths.empty() && std::all_of(paths.begin(), paths.end(), [](const std::string &p) {
            return App::get().starred().contains(p);
        });
        m.push_back(MenuItem(starred ? fo::tr("Remove from starred") : fo::tr("Star"), "Ctrl+E", [this, paths] {
            for (const auto &p : paths)
                if (model_.index_of_path(p) >= 0 && !files()->selected(model_.index_of_path(p)))
                    select_path(p);
            toggle_star();
        }).with_icon(starred ? "star-outline" : "star"));
    }
    if (for_folder && !trash_view)
        m.push_back(MenuItem(places::is_pinned(target) ? fo::tr("Unpin") : fo::tr("Pin"), "Ctrl+D",
                             [this, target] { toggle_pin(target); }));
    if ((!item && !recents) || for_folder) {
        std::string dir = item ? target : folder;
        if (!item && !trash_view)
            m.push_back(MenuItem(fo::tr("Open in the other pane"), "F9",
                                 [this, dir] { win_->open_in_other_pane(this, dir); })
                            .with_icon("columns"));
        m.push_back(MenuItem(fo::tr("Terminal here"), "Ctrl+.", [this, dir] {
            if (!open_terminal(dir))
                show_message(fo::tr("No terminal was found."));
        }).with_icon("terminal"));
    }
    if (!item)
        m.push_back(MenuItem(hidden_ ? fo::tr("Hide Hidden Files") : fo::tr("Show Hidden Files"), "Ctrl+H",
                             [this] { toggle_hidden(); }));
    if (!item && !undo_label_.empty())
        m.push_back(MenuItem(fo::i18n::arg(fo::tr("Undo %1"), undo_label_), "Ctrl+Z", [this] { undo(); }));
    if (!item && !redo_label_.empty())
        m.push_back(MenuItem(fo::i18n::arg(fo::tr("Redo %1"), redo_label_), "Ctrl+Shift+Z", [this] { redo(); }));
    if (item) {
        m.push_back(MenuItem::separator());
        if (trash_view)
            m.push_back(MenuItem(fo::tr("Delete Permanently\xE2\x80\xA6"), "Delete", [this, paths] { confirm_delete(paths); }));
        else
            m.push_back(MenuItem(n > 1 ? fo::trn("Send %n items to Trash", n) : fo::tr("Send to Trash"), "Delete",
                                 [this, paths] { ops_->trash(paths); }).with_icon("trash"));
    }
    // No separator at the ends or twice in a row.
    std::vector<MenuItem> out;
    for (auto &i : m) {
        if (i.is_separator && (out.empty() || out.back().is_separator))
            continue;
        out.push_back(std::move(i));
    }
    while (!out.empty() && out.back().is_separator)
        out.pop_back();
    return out;
}

// --- File operations ---------------------------------------------------------

static std::string format_speed(double bps) {
    if (bps < 1024.0)
        return std::to_string(int(bps)) + " B/s";
    return si_size(static_cast<uint64_t>(bps)) + "/s";
}

static std::string format_eta(double secs) {
    if (secs < 0.0)
        return {};
    const long s = static_cast<long>(secs + 0.5);
    if (s < 60)
        return std::to_string(s) + "s";
    if (s < 3600)
        return std::to_string(s / 60) + "m " + std::to_string(s % 60) + "s";
    return std::to_string(s / 3600) + "h " + std::to_string((s % 3600) / 60) + "m";
}

// Draws a rounded progress bar with an optional animated luminous shimmer sweep
// (or a smooth indeterminate comet wave when frac < 0).
static void draw_animated_bar(int x, int y, int w, int h, double frac, double phase, fo::Rgb fill_color,
                              bool active, bool paused) {
    const fo::Theme &t = fo::theme();
    const int r = t.radius() > 0 ? std::min(h / 2, 4) : 0;
    fo::paint::round_fill(x, y, w, h, r, t.selection());
    if (w <= 2)
        return;
    if (frac < 0.0) {
        // Indeterminate comet wave (scanning or unknown total)
        const int cw = std::max(28, w / 3);
        const double pos = 0.5 - 0.5 * std::cos(phase * 2.2);
        const int cx = x + int(pos * std::max(0, w - cw));
        fo::paint::round_fill(cx, y, cw, h, r, paused ? t.dim() : fill_color, paused ? 0.5 : 0.85);
        return;
    }
    const double clamped = std::max(0.0, std::min(1.0, frac));
    const int fw = std::max(clamped > 0.0 ? std::min(w, h) : 0, int(std::lround(w * clamped)));
    if (fw <= 0)
        return;
    const fo::Rgb base = paused ? t.dim() : fill_color;
    fo::paint::round_fill(x, y, fw, h, r, base);
    if (active && !paused && fw >= 14 && fo::anim::enabled()) {
        // Luminous shimmer highlight gliding smoothly across the filled segment
        fl_push_clip(x, y, fw, h);
        const int sw = std::max(24, std::min(72, fw / 2));
        const double sweep = std::fmod(phase * 0.65, 1.45) - 0.25;
        const int sx = x + int(sweep * (fw + sw)) - sw;
        fo::paint::round_fill(sx, y, sw, h, r, t.bright_foreground(), 0.24);
        fo::paint::round_fill(sx + sw / 4, y, std::max(6, sw / 2), h, r, t.bright_foreground(), 0.22);
        fl_pop_clip();
    }
}

void Pane::op_progress(const OpProgress &p) {
    const bool was_showing = showing_card();
    const bool new_op = !progress_on_ || progress_.op != p.op;
    const int old_h = card_h_;
    progress_ = p;
    if (new_op) {
        resumable_shown_ = false;
        disp_total_ = disp_file_ = disp_folder_ = 0.0;
        speed_hist_.clear();
    }
    if (p.speed_bps > 0.0 && !p.scanning && !p.checking) {
        if (speed_hist_.size() >= 36)
            speed_hist_.erase(speed_hist_.begin());
        speed_hist_.push_back(p.speed_bps);
    }
    progress_on_ = true;
    relabel_card();
    if (!was_showing || card_target_height(std::max(10, w() - 2 * (dual_ ? 8 : 16))) != old_h)
        place_children();
    start_card_anim();
    redraw();
}

bool Pane::copy_card() const {
    if (!progress_on_)
        return false;
    switch (progress_.kind) {
    case OpKind::Copy:
    case OpKind::Move:
    case OpKind::Duplicate:
    case OpKind::Compress:
    case OpKind::Extract: return true;
    default: return false;
    }
}

bool Pane::showing_card() const {
    return copy_card() || (resumable_shown_ && !progress_on_ && resumable_info_.valid());
}

int Pane::card_target_height(int cw) const {
    if (!showing_card())
        return 0;
    const bool narrow = cw < 360;
    if (resumable_shown_ && !progress_on_)
        return narrow ? 108 : 82;
    const int collapsed_h = narrow ? 148 : 104;
    if (!card_expanded_ && expand_t_ <= 0.001)
        return collapsed_h;
    int extra = 54; // Current file bar + section spacing
    if (!progress_.current_folder.empty() && progress_.folder_items_total > 0)
        extra += 34; // Current folder bar
    const int nparts = int(std::min<std::size_t>(4, progress_.parts.size()));
    if (nparts > 0)
        extra += 22 + nparts * 26 + (progress_.parts.size() > 4 ? 16 : 0);
    return collapsed_h + int(std::lround(extra * expand_t_));
}

void Pane::start_card_anim() {
    if (card_ticking_)
        return;
    const bool want_expand = std::fabs(expand_t_ - (card_expanded_ ? 1.0 : 0.0)) > 0.005;
    if (!copy_card() && !want_expand)
        return;
    if (!fo::anim::enabled()) {
        expand_t_ = card_expanded_ ? 1.0 : 0.0;
        return;
    }
    card_ticking_ = true;
    Fl::add_timeout(1.0 / 30, tick_card, this);
}

void Pane::tick_card(void *data) {
    auto *p = static_cast<Pane *>(data);
    const double target_exp = p->card_expanded_ ? 1.0 : 0.0;
    const bool anim_exp = std::fabs(p->expand_t_ - target_exp) > 0.005;
    if (!p->copy_card() && !anim_exp) {
        p->card_ticking_ = false;
        return;
    }
    const bool paused = p->ops_ && p->progress_on_ && p->ops_->paused(p->progress_.op);
    if (!paused)
        p->card_phase_ += 0.085;
    if (p->progress_on_) {
        const double tf = p->progress_.bytes_total > 0
                              ? std::min(1.0, double(p->progress_.bytes_done) / double(p->progress_.bytes_total))
                              : 0.0;
        const double ff = p->progress_.file_bytes_total > 0
                              ? std::min(1.0, double(p->progress_.file_bytes_done) / double(p->progress_.file_bytes_total))
                              : 0.0;
        const double df = p->progress_.folder_items_total > 0
                              ? std::min(1.0, double(p->progress_.folder_items_done) / double(p->progress_.folder_items_total))
                              : 0.0;
        p->disp_total_ += (tf - p->disp_total_) * 0.24;
        p->disp_file_ += (ff - p->disp_file_) * 0.30;
        p->disp_folder_ += (df - p->disp_folder_) * 0.24;
    }
    if (anim_exp) {
        p->expand_t_ += (target_exp - p->expand_t_) * 0.28;
        if (std::fabs(p->expand_t_ - target_exp) <= 0.008)
            p->expand_t_ = target_exp;
        p->place_children();
    } else if (p->visible_r()) {
        p->redraw();
    }
    Fl::repeat_timeout(1.0 / 30, tick_card, data);
}

void Pane::relabel_card() {
    if (resumable_shown_ && !progress_on_) {
        pause_->copy_label(fo::tr("Resume transfer"));
        pause_->primary(true);
        cancel_job_->copy_label(fo::tr("Dismiss"));
        return;
    }
    const bool paused = ops_ && progress_on_ && ops_->paused(progress_.op);
    pause_->primary(paused);
    pause_->copy_label(paused ? fo::tr("Resume") : fo::tr("Pause"));
    cancel_job_->copy_label(card_h_ > 0 && w() < 420 ? fo::tr("Cancel") : fo::tr("Cancel job"));
    clear_pending_->copy_label(fo::tr("Clear pending"));
}

// Animated multi-mode copy progress card:
// - Collapsed ("General"): live spinner, throughput, ETA, smooth shimmering bar,
//   live speed sparkline, active item, and a chevron button to expand.
// - Expanded ("Parts"): adds per-file bar, current-folder bar, and per-part
//   (top-level folder/item) bars.
// - Cancelled & resumable: offers one-click "Resume transfer".
void Pane::draw_copy_card() {
    const fo::Theme &t = fo::theme();
    const int mx = dual_ ? 8 : 16, cx = x() + mx, cw = std::max(10, w() - 2 * mx);
    const bool narrow = cw < 360;
    const int rad = t.radius() > 0 ? 8 : 0;

    fo::paint::round_fill(cx, card_y_, cw, card_h_, rad, t.dark_background());
    fo::paint::round_frame(cx, card_y_, cw, card_h_, rad, 1,
                           resumable_shown_ && !progress_on_ ? t.yellow() : t.selection());

    // Cancelled-resumable state
    if (resumable_shown_ && !progress_on_) {
        expand_w_ = expand_h_ = 0;
        fo::paint::circle(cx + 18, card_y_ + 18, 4.5, t.yellow());
        fo::text::draw(fo::tr("Transfer cancelled"), cx + 30, card_y_ + 8, cw - 42, 20, t.bright_foreground(),
                       fo::text::BOLD, 12);
        std::string info = si_size(resumable_info_.bytes_done);
        if (resumable_info_.bytes_total > 0)
            info += " / " + si_size(resumable_info_.bytes_total);
        info += " \xC2\xB7 " + fo::trn("%n entries", int(resumable_info_.items_done));
        info += " \xE2\x86\x92 " + tilde(resumable_info_.folder);
        fo::text::draw(info, cx + 14, card_y_ + 28, cw - 28, 18, t.dim(), fo::text::REGULAR, 11, FL_ALIGN_LEFT,
                       fo::text::Elide::Middle);
        return;
    }

    const bool paused = ops_ && ops_->paused(progress_.op);
    const size_t pending = ops_ ? ops_->pending() : 0;
    std::string label;
    switch (progress_.kind) {
    case OpKind::Move: label = fo::tr("Moving"); break;
    case OpKind::Compress: label = fo::tr("Compressing"); break;
    case OpKind::Extract: label = fo::tr("Extracting"); break;
    case OpKind::Duplicate: label = fo::tr("Duplicating"); break;
    default: label = fo::tr("Copying"); break;
    }
    if (paused)
        label = fo::tr("Paused");
    else if (progress_.scanning)
        label = fo::tr("Scanning\xE2\x80\xA6");
    else if (progress_.checking)
        label = fo::tr("Checking\xE2\x80\xA6");

    // 1. Header row: animated status dot/spinner + summary + speed/ETA + expand toggle
    const int hy = card_y_ + 8;
    if (paused) {
        const double pulse = 0.55 + 0.45 * std::sin(card_phase_ * 1.4);
        fo::paint::circle(cx + 18, hy + 10, 4.5, t.yellow(), pulse);
    } else {
        fo::paint::spinner(cx + 18, hy + 10, 6, t.accent(), t.dark_background());
    }

    // Expand/collapse toggle button (right corner of header)
    const std::string exp_lbl = card_expanded_ ? (std::string(fo::tr("Compact")) + " \xE2\x96\xB4")
                                               : (std::string(fo::tr("Details")) + " \xE2\x96\xBE");
    expand_w_ = std::max(72, int(fo::text::width(exp_lbl, fo::text::REGULAR, 10)) + 16);
    expand_h_ = 22;
    expand_x_ = cx + cw - 12 - expand_w_;
    expand_y_ = hy - 1;
    fo::paint::round_fill(expand_x_, expand_y_, expand_w_, expand_h_, t.radius() > 0 ? 5 : 0,
                          expand_hover_ ? t.selection() : t.card());
    fo::text::draw(exp_lbl, expand_x_, expand_y_, expand_w_, expand_h_,
                   card_expanded_ ? t.accent() : t.bright_foreground(), fo::text::REGULAR, 10, FL_ALIGN_CENTER);

    // Percentage + speed + ETA to the left of expand pill
    int right_edge = expand_x_ - 10;
    if (!narrow) {
        std::string metrics;
        if (progress_.speed_bps > 1.0 && !paused && !progress_.scanning && !progress_.checking)
            metrics = format_speed(progress_.speed_bps);
        const std::string eta =
            !paused && !progress_.scanning && !progress_.checking ? format_eta(progress_.eta_seconds) : std::string();
        if (!eta.empty())
            metrics += (metrics.empty() ? "" : " \xC2\xB7 ") + eta;
        if (progress_.bytes_total > 0 && !progress_.scanning) {
            const int pct = std::min(100, int(std::lround(100.0 * double(progress_.bytes_done) / double(progress_.bytes_total))));
            metrics += (metrics.empty() ? "" : " \xC2\xB7 ") + std::to_string(pct) + "%";
        }
        if (!metrics.empty()) {
            const int mw = int(fo::text::width(metrics, fo::text::BOLD, 11)) + 8;
            right_edge -= mw;
            fo::text::draw(metrics, right_edge, hy, mw, 20, paused ? t.yellow() : t.accent(), fo::text::BOLD, 11,
                           FL_ALIGN_RIGHT);
            right_edge -= 8;
        }
    }

    std::string bytes = si_size(progress_.bytes_done);
    if (progress_.bytes_total > 0)
        bytes += " / " + si_size(progress_.bytes_total);
    std::string entries = progress_.items_total > 0
                              ? (std::to_string(progress_.items_done) + " / " + std::to_string(progress_.items_total))
                              : fo::trn("%n entries", int(progress_.items_done));
    std::string header = label + " \xC2\xB7 " + bytes + " \xC2\xB7 " + entries;
    if (progress_.skipped_items > 0)
        header += " \xC2\xB7 " + fo::trn("%n skipped", int(progress_.skipped_items));
    if (pending > 0)
        header += " \xC2\xB7 " + (narrow ? fo::trn("%n queued", int(pending)) : fo::trn("%n pending", int(pending)));
    fo::text::draw(header, cx + 32, hy, std::max(40, right_edge - (cx + 32)), 20, t.bright_foreground(),
                   fo::text::BOLD, 11, FL_ALIGN_LEFT, fo::text::Elide::End);

    // 2. General animated progress bar + live speed sparkline
    const int bar_y = card_y_ + 33;
    const int spark_w = (!narrow && speed_hist_.size() >= 2) ? 76 : 0;
    const int bar_w = cw - 24 - (spark_w > 0 ? spark_w + 10 : 0);
    const double gen_frac = (progress_.scanning || progress_.bytes_total == 0) ? -1.0 : disp_total_;
    draw_animated_bar(cx + 12, bar_y, bar_w, 8, gen_frac, card_phase_, t.accent(), true, paused);

    if (spark_w > 0) {
        const int sx = cx + cw - 12 - spark_w, sy = bar_y - 5, sh = 18;
        double peak = 1.0;
        for (double v : speed_hist_)
            peak = std::max(peak, v);
        fo::paint::round_fill(sx, sy, spark_w, sh, t.radius() > 0 ? 4 : 0, t.card(), 0.7);
        const size_t n = speed_hist_.size();
        for (size_t i = 1; i < n; ++i) {
            const double x1 = sx + 2 + double(i - 1) / double(std::max<size_t>(1, n - 1)) * (spark_w - 4);
            const double x2 = sx + 2 + double(i) / double(std::max<size_t>(1, n - 1)) * (spark_w - 4);
            const double y1 = sy + sh - 2 - (speed_hist_[i - 1] / peak) * (sh - 5);
            const double y2 = sy + sh - 2 - (speed_hist_[i] / peak) * (sh - 5);
            fo::paint::line(x1, y1, x2, y2, 1.5, paused ? t.dim() : t.accent(), 0.9);
        }
        const double lx = sx + spark_w - 2;
        const double ly = sy + sh - 2 - (speed_hist_.back() / peak) * (sh - 5);
        fo::paint::circle(lx, ly, 2.2, paused ? t.yellow() : t.bright_foreground());
    }

    // 3. Current item compact line
    const int sub_y = card_y_ + 45;
    std::string sub = progress_.current;
    if (!progress_.current_folder.empty() && progress_.current_folder != progress_.current)
        sub = progress_.current_folder + "/" + progress_.current;
    if (progress_.file_bytes_total > 0 && !progress_.scanning && !progress_.checking)
        sub += " \xC2\xB7 " + si_size(progress_.file_bytes_done) + " / " + si_size(progress_.file_bytes_total);
    if (sub.empty())
        sub = progress_.scanning ? fo::tr("Scanning\xE2\x80\xA6")
                                 : (progress_.checking ? fo::tr("Checking\xE2\x80\xA6") : std::string());
    fo::text::draw(sub, cx + 12, sub_y, cw - 24, 18, t.dim(), fo::text::REGULAR, 10, FL_ALIGN_LEFT,
                   fo::text::Elide::Middle);

    // 4. Expanded section (Current file bar + Current folder bar + Per-part bars)
    const int btn_top = card_y_ + card_h_ - (narrow ? 72 : 38);
    const int det_top = sub_y + 22;
    const int det_h = btn_top - det_top - 6;
    if (expand_t_ > 0.05 && det_h > 10) {
        fl_push_clip(cx + 8, det_top, cw - 16, det_h);
        fo::paint::hline(cx + 12, det_top, cw - 24, t.selection());
        int dy = det_top + 8;

        // 4a. Current file dedicated bar
        {
            const std::string flbl = std::string(fo::tr("Current file")) + ": " +
                                     (progress_.current.empty() ? "-" : progress_.current);
            std::string fstat;
            if (progress_.file_bytes_total > 0) {
                const int fpct = std::min(100, int(std::lround(100.0 * double(progress_.file_bytes_done) /
                                                               double(progress_.file_bytes_total))));
                fstat = si_size(progress_.file_bytes_done) + " / " + si_size(progress_.file_bytes_total) +
                        " \xC2\xB7 " + std::to_string(fpct) + "%";
            }
            const int fw = fstat.empty() ? 0 : int(fo::text::width(fstat, fo::text::REGULAR, 10)) + 8;
            fo::text::draw(flbl, cx + 12, dy, std::max(40, cw - 24 - fw), 16, t.foreground(), fo::text::REGULAR, 10,
                           FL_ALIGN_LEFT, fo::text::Elide::Middle);
            if (fw > 0)
                fo::text::draw(fstat, cx + cw - 12 - fw, dy, fw, 16, t.dim(), fo::text::REGULAR, 10, FL_ALIGN_RIGHT);
            dy += 18;
            const double ffrac = progress_.file_bytes_total > 0 ? disp_file_ : -1.0;
            draw_animated_bar(cx + 12, dy, cw - 24, 6, ffrac, card_phase_ + 0.4, t.cyan(), true, paused);
            dy += 14;
        }

        // 4b. Current folder dedicated bar (when inside a directory)
        if (!progress_.current_folder.empty() && progress_.folder_items_total > 0) {
            const std::string dlbl = std::string(fo::tr("Current folder")) + ": " + progress_.current_folder;
            const std::string dstat = std::to_string(progress_.folder_items_done) + " / " +
                                      std::to_string(progress_.folder_items_total);
            const int dw = int(fo::text::width(dstat, fo::text::REGULAR, 10)) + 8;
            fo::text::draw(dlbl, cx + 12, dy, std::max(40, cw - 24 - dw), 16, t.foreground(), fo::text::REGULAR, 10,
                           FL_ALIGN_LEFT, fo::text::Elide::Middle);
            fo::text::draw(dstat, cx + cw - 12 - dw, dy, dw, 16, t.dim(), fo::text::REGULAR, 10, FL_ALIGN_RIGHT);
            dy += 18;
            draw_animated_bar(cx + 12, dy, cw - 24, 5, disp_folder_, card_phase_ + 0.8, t.blue(), true, paused);
            dy += 14;
        }

        // 4c. Per-part (top-level folder/item) bars
        if (!progress_.parts.empty()) {
            fo::text::draw(fo::text::upper(fo::tr("Parts")), cx + 12, dy, cw - 24, 16, t.dim(), fo::text::BOLD, 9);
            dy += 18;
            int active_idx = 0;
            for (int i = 0; i < int(progress_.parts.size()); ++i)
                if (progress_.parts[size_t(i)].state == 1)
                    active_idx = i;
            const int total_p = int(progress_.parts.size());
            const int show_n = std::min(4, total_p);
            int start_i = std::max(0, std::min(active_idx - 1, total_p - show_n));
            for (int k = 0; k < show_n; ++k) {
                const auto &pt = progress_.parts[size_t(start_i + k)];
                const bool is_act = pt.state == 1;
                const bool is_done = pt.state == 2;
                const bool is_err = pt.state == 3;
                const fo::Rgb dot_c = is_done ? t.green() : is_err ? t.red() : is_act ? t.accent() : t.muted();
                const double dot_a = is_act && !paused ? (0.55 + 0.45 * std::sin(card_phase_ * 2.0)) : 1.0;
                fo::paint::circle(cx + 18, dy + 8, is_act ? 3.5 : 3.0, dot_c, dot_a);

                const int p_bar_w = std::min(140, std::max(60, cw / 4));
                const int p_stat_w = 88;
                const int name_w = std::max(40, cw - 36 - p_bar_w - p_stat_w - 16);
                fo::text::draw(pt.name, cx + 28, dy, name_w, 16,
                               is_act ? t.bright_foreground() : (is_done ? t.dim() : t.muted()),
                               is_act ? fo::text::BOLD : fo::text::REGULAR, 10, FL_ALIGN_LEFT, fo::text::Elide::End);

                double pfrac = is_done ? 1.0 : 0.0;
                if (!is_done) {
                    if (pt.bytes_total > 0)
                        pfrac = std::min(1.0, double(pt.bytes_done) / double(pt.bytes_total));
                    else if (pt.items_total > 0)
                        pfrac = std::min(1.0, double(pt.items_done) / double(pt.items_total));
                    else if (is_act)
                        pfrac = -1.0;
                }
                const int pbx = cx + cw - 12 - p_stat_w - 8 - p_bar_w;
                draw_animated_bar(pbx, dy + 5, p_bar_w, 6, pfrac, card_phase_ + 0.25 * k,
                                  is_done ? t.green() : (is_err ? t.red() : t.accent()), is_act, paused);

                std::string ps = si_size(pt.bytes_done);
                if (is_done)
                    ps = "100%";
                else if (pt.bytes_total > 0)
                    ps = std::to_string(std::min(100, int(std::lround(100.0 * double(pt.bytes_done) / double(pt.bytes_total))))) + "%";
                fo::text::draw(ps, cx + cw - 12 - p_stat_w, dy, p_stat_w, 16,
                               is_done ? t.green() : (is_act ? t.accent() : t.dim()), fo::text::REGULAR, 10,
                               FL_ALIGN_RIGHT);
                dy += 24;
            }
            if (total_p > show_n) {
                fo::text::draw("+" + std::to_string(total_p - show_n), cx + 28, dy - 2, cw - 40, 14, t.muted(),
                               fo::text::REGULAR, 9);
            }
        }
        fl_pop_clip();
    }
}

void Pane::op_conflict(const OpConflict &c) {
    fo::DialogSpec s;
    const bool can_continue = (c.source_is_dir == c.destination_is_dir);
    std::string name = path_basename(c.destination);
    s.title = fo::i18n::arg(fo::tr("%1 already exists"), quoted(name));
    s.message = fo::i18n::arg(c.destination_is_dir ? fo::tr("There's already a folder with this name in %1.")
                                                   : fo::tr("There's already a file with this name in %1."),
                              quoted(tilde(path_dirname(c.destination))));
    if (can_continue)
        s.message += std::string(" ") + fo::tr("Continue copies only missing or changed files.");
    s.message += std::string(" ") + fo::tr("Replacing moves it to the trash.");
    if (can_continue)
        s.buttons = {fo::tr("Skip"), fo::tr("Replace"), fo::tr("Keep Both"), fo::tr("Continue")};
    else
        s.buttons = {fo::tr("Skip"), fo::tr("Replace"), fo::tr("Keep Both")};
    s.check = fo::tr("Apply to all");
    s.scrim_cancels = false;
    s.focus_field = -1;
    uint64_t op = c.op;
    fo::Dialog::ask(win_, s, [this, op, can_continue](const fo::DialogAnswer &a) {
        ConflictChoice ch = a.button == 0                       ? ConflictChoice::Skip
                            : a.button == 1                     ? ConflictChoice::Replace
                            : a.button == 2                     ? ConflictChoice::KeepBoth
                            : (can_continue && a.button == 3)   ? ConflictChoice::Continue
                                                                : ConflictChoice::Cancel;
        ops_->resolve_conflict(op, ch, a.checked);
    });
}

void Pane::op_done(const OpResult &r) {
    bool was = progress_on_;
    if (ops_ && ops_->busy() && r.op != progress_.op) {
        was = false; // a cleared pending operation: the running one goes on
    } else {
        progress_on_ = false;
        if (r.resumable && ops_) {
            resumable_info_ = ops_->last_resumable();
            resumable_shown_ = resumable_info_.valid();
            relabel_card();
        } else if (!r.cancelled && r.kind == OpKind::Copy) {
            resumable_shown_ = false;
            resumable_info_ = ResumableOp{};
        }
    }
    if (was || resumable_shown_)
        place_children();
    if (r.kind == OpKind::Trash && !r.no_trash.empty() && !r.cancelled) {
        if (!r.created.empty())
            reload(true);
        confirm_delete(r.no_trash, true);
        redraw();
        return;
    }
    if (r.kind == OpKind::Undo || r.kind == OpKind::Redo) {
        if (!r.message.empty())
            fo::Toast::show(win_, r.message, 3, r.ok ? fo::Toast::Info : fo::Toast::Error);
    } else if (!r.ok && !r.cancelled) {
        std::string text = r.message;
        if (!r.errors.empty())
            text = r.errors.size() == 1 ? r.errors[0] : r.message + " (" + r.errors[0] + ")";
        show_message(text.empty() ? fo::tr("Something went wrong.") : text);
    } else if (r.kind == OpKind::Trash && r.ok) {
        fo::Toast::show(win_, (r.message.empty() ? fo::tr("Moved to the trash") : r.message) + " \xC2\xB7 " +
                                  fo::tr("Ctrl+Z undoes"),
                        3);
    } else if ((r.kind == OpKind::Compress || r.kind == OpKind::Extract || r.kind == OpKind::Restore ||
                r.kind == OpKind::EmptyTrash || r.kind == OpKind::DeletePermanently) &&
               !r.message.empty()) {
        fo::Toast::show(win_, r.message, 3);
    }
    // What was made gets selected (the pasted file, the new folder, the new name).
    if (!r.created.empty() && r.folder == folder_) {
        pending_select_ = r.created[0];
        reload(false);
    } else if (r.kind == OpKind::Trash || r.kind == OpKind::DeletePermanently || r.kind == OpKind::EmptyTrash ||
               r.kind == OpKind::Undo || r.kind == OpKind::Redo || r.kind == OpKind::Restore) {
        reload(true);
    }
    redraw();
    if (opening_op_ && r.op == opening_op_) {
        opening_op_ = 0;
        auto then = std::move(after_open_);
        after_open_ = nullptr;
        if (r.ok && !r.created.empty()) {
            navigate(r.created[0]);
            if (then)
                then(); // last: it may close the window
        }
    }
}

// --- Banner, layout, events ----------------------------------------------------

void Pane::show_message(const std::string &text, bool error) {
    message_ = text;
    message_error_ = error;
    place_children();
    redraw();
}

void Pane::dismiss_message() {
    message_.clear();
    place_children();
    redraw();
}

std::string Pane::banner_text(bool &error, bool &progress) const {
    error = false;
    progress = false;
    if (!message_.empty()) {
        error = message_error_;
        return message_;
    }
    if (!model_.error.empty()) {
        error = true;
        return fo::tr(model_.error.c_str()); // the core's sentences are in the catalogs
    }
    if (progress_on_ && !copy_card()) {
        progress = true;
        std::string verb;
        switch (progress_.kind) {
        case OpKind::Copy: verb = fo::tr("Copying"); break;
        case OpKind::Move: verb = fo::tr("Moving"); break;
        case OpKind::Trash: verb = fo::tr("Moving to the trash"); break;
        case OpKind::Compress: verb = fo::tr("Compressing"); break;
        case OpKind::Extract: verb = fo::tr("Extracting"); break;
        case OpKind::Duplicate: verb = fo::tr("Duplicating"); break;
        case OpKind::Restore: verb = fo::tr("Restoring"); break;
        case OpKind::DeletePermanently:
        case OpKind::EmptyTrash: verb = fo::tr("Deleting"); break;
        default: verb = fo::tr("Working"); break;
        }
        std::string s = verb;
        if (progress_.items_total > 1)
            s += " " + std::to_string(progress_.items_done + 1 > progress_.items_total ? progress_.items_total
                                                                                         : progress_.items_done + 1) +
                 " / " + std::to_string(progress_.items_total);
        if (!progress_.current.empty())
            s += " \xC2\xB7 " + path_basename(progress_.current);
        return s;
    }
    if (job_) {
        progress = true;
        return job_->text;
    }
    if (!busy_.empty())
        return busy_;
    if (searching_)
        return fo::tr("Searching\xE2\x80\xA6");
    return {};
}

int Pane::banner_height() const {
    bool e, p;
    return banner_text(e, p).empty() ? 0 : kBanner;
}

int Pane::header_height() const {
    int h = dual_ ? kDualHeader : 0;
    if (dual_ || view_ == View::List)
        h += kListHeader;
    return h;
}

void Pane::place_children() {
    int bh = banner_height();
    bool trash_bar = in_trash() && model_.count() > 0;
    bool err, prog;
    banner_text(err, prog);
    // Files' content margins: 16 px from the rail and the inspector, 4 px
    // under the tabs, 8 px above the status bar.
    const int mx = dual_ ? 8 : 16, top = y() + 4 + (dual_ ? kDualHeader : 0);
    const int cx = x() + mx, cw = std::max(10, w() - 2 * mx);
    if (bh && !message_.empty()) {
        dismiss_->resize(x() + w() - 12 - 32, top + (kBanner - 32) / 2, 32, 32);
        dismiss_->show();
    } else {
        dismiss_->hide();
    }
    if (bh && prog && message_.empty() && model_.error.empty()) {
        cancel_->resize(x() + w() - 12 - 88, top + (kBanner - 28) / 2, 88, 28);
        cancel_->show();
    } else {
        cancel_->hide();
    }
    int ty = top + bh;
    if (trash_bar) {
        empty_trash_->resize(x() + (w() - 140) / 2, ty + (kTrashBar - 32) / 2, 140, 32);
        empty_trash_->show();
        ty += kTrashBar;
    } else {
        empty_trash_->hide();
    }
    // The tools of the folder, above the listing. In Columns and Space
    // nothing scrolls as one: they stay.
    const bool one_list = dual_ || (view_ != View::Columns && view_ != View::Space);
    tools_y_ = ty;
    // The row stays while a selection could bring tools, so the listing
    // doesn't jump when it comes and goes.
    if (can_create() || (!win_->inspector_shown() && model_.count() > 0)) {
        set_tools();
        if (!one_list)
            tools_off_.jump(0);
        tools_hidden_ = int(std::lround(tools_off_.value()));
        tools_->place(cx, ty, cw, tools_hidden_);
        tools_->show();
        ty += ContextBar::kHeight - tools_hidden_;
    } else {
        tools_off_.jump(0);
        tools_hidden_ = 0;
        tools_->hide();
    }
    bool list_header = dual_ || view_ == View::List;
    if (list_header) {
        list_header_->resize(cx, ty, cw, kListHeader);
        list_header_->show();
        // Files' list columns (list_columns.rs) over the rows.
        const bool d = dual_;
        const int start = d ? 30 : 48, pad = d ? 6 : 10, min_name = d ? 128 : 160;
        const int size_w = d ? 74 : 104, date_w = d ? 0 : 86, kind_w = d ? 0 : 92;
        int avail = std::max(0, cw - start - pad);
        bool sz = avail >= min_name + 8 + size_w;
        bool dt = date_w > 0 && avail >= min_name + 16 + size_w + date_w;
        bool kd = dt && kind_w > 0 && avail >= min_name + 24 + size_w + date_w + kind_w;
        int name_w = avail - (sz ? 8 + size_w : 0) - (dt ? 8 + date_w : 0) - (kd ? 8 + kind_w : 0);
        auto cols = list_header_columns();
        cols[0].x = start, cols[0].w = name_w;
        std::vector<fo::SortHeader::Column> shown = {cols[0]};
        if (sz)
            cols[1].x = start + name_w + 8, cols[1].w = size_w, cols[1].right = true, shown.push_back(cols[1]);
        if (dt)
            cols[2].x = start + name_w + 16 + size_w, cols[2].w = date_w, cols[2].right = true, shown.push_back(cols[2]);
        if (kd)
            cols[3].x = start + name_w + 24 + size_w + date_w, cols[3].w = kind_w, cols[3].right = true,
            shown.push_back(cols[3]);
        list_header_->columns(shown);
        int sorted = sort_ == SortMode::Size || sort_ == SortMode::SizeAsc            ? 1
                     : sort_ == SortMode::Newest || sort_ == SortMode::Oldest       ? 2
                     : sort_ == SortMode::Kind || sort_ == SortMode::KindDesc       ? 3
                                                                                    : 0;
        if (sorted >= int(shown.size()))
            sorted = 0;
        list_header_->sorted(sorted, sort_ == SortMode::Newest || sort_ == SortMode::Size ||
                                         sort_ == SortMode::NameDesc || sort_ == SortMode::KindDesc);
        ty += kListHeader;
    } else {
        list_header_->hide();
    }
    grid_header_y_ = ty;
    if (grid_header())
        ty += kGridHeader;
    int vh = std::max(10, y() + h() - 8 - ty - (dual_ ? kDualFooter : 0));
    card_h_ = 0;
    if (showing_card() && message_.empty() && model_.error.empty()) {
        const bool narrow = cw < 360;
        card_h_ = std::min(std::max(82, vh - 80), card_target_height(cw));
        vh = std::max(10, vh - card_h_ - 12);
        card_y_ = ty + vh + 12;
        if (resumable_shown_ && !progress_on_) {
            const int by = card_y_ + card_h_ - 36;
            const int rw = std::max(128, pause_->preferred_width());
            const int dw = std::max(80, cancel_job_->preferred_width());
            pause_->resize(cx + 12, by, rw, 27);
            cancel_job_->resize(cx + 12 + rw + 8, by, dw, 27);
            pause_->show();
            cancel_job_->show();
            clear_pending_->hide();
        } else {
            const int by = card_y_ + card_h_ - (narrow ? 68 : 35);
            const int clear_y = card_y_ + card_h_ - 35;
            pause_->resize(cx + 12, by, 86, 27);
            cancel_job_->resize(cx + 106, by, narrow ? std::max(60, cw - 118) : 120, 27);
            clear_pending_->resize(narrow ? cx + 12 : cx + cw - 150, clear_y, narrow ? cw - 24 : 138, 27);
            pause_->show();
            cancel_job_->show();
            clear_pending_->show();
        }
    } else {
        pause_->hide();
        cancel_job_->hide();
        clear_pending_->hide();
    }
    bool cols = view_ == View::Columns && !dual_, space = view_ == View::Space && !dual_;
    cols ? columns_->show() : columns_->hide();
    space ? space_->show() : space_->hide();
    (cols || space) ? grid_->hide() : grid_->show();
    if (dual_)
        grid_->mode(FileView::Mode::Dual);
    else if (view_ == View::Grid)
        grid_->mode(FileView::Mode::Grid);
    else if (view_ == View::List)
        grid_->mode(FileView::Mode::List);
    else
        grid_->mode(FileView::Mode::Groups);
    if (cols)
        columns_->resize(cx, ty, cw, vh);
    if (space)
        space_->resize(cx, ty, cw, vh);
    grid_->resize(cx, ty, cw, vh);
    // A listing that fits (a filter, another folder) has nothing to scroll
    // the tools back with.
    if (tools_off_.target() > 0 && !grid_->overflows(vh - tools_hidden_))
        show_tools(true);
    redraw();
}

unsigned Pane::wanted_tools() const {
    unsigned t = can_create() ? kToolCreate : 0;
    if (win_->inspector_shown() || current() < 0 || current() >= model_.count())
        return t;
    t |= kToolItem;
    if (in_trash())
        return t | kToolRestore;
    if (!in_recents() && query_.empty())
        t |= kToolRename; // elsewhere it is renamed from its folder
    if (!in_recents())
        t |= kToolMove;
    return t;
}

void Pane::set_tools() {
    tools_shown_ = wanted_tools();
    const ShortcutProfile keys = App::get().settings().shortcuts;
    std::vector<ContextBar::Tool> row;
    auto add = [&row](const char *icon, const std::string &label, const std::string &key, std::function<void()> run) {
        ContextBar::Tool t;
        t.icon = icon, t.label = label, t.shortcut = key, t.action = std::move(run);
        row.push_back(std::move(t));
    };
    if (tools_shown_ & kToolCreate) {
        add("folder-plus", fo::tr("Create folder"), primary_chord(keys, Cmd::NewFolder), [this] { new_folder(); });
        row.back().card = true;
    }
    if (tools_shown_ & kToolItem) {
        const size_t first = row.size();
        if (tools_shown_ & kToolRestore)
            add("rotate-ccw", fo::tr("Restore"), "", [this] { restore(selected_paths()); });
        else
            add("external-link", fo::tr("Open"), "", [this] { open_path(current_path()); });
        if (tools_shown_ & kToolRename)
            add("edit", fo::tr("Rename"), primary_chord(keys, Cmd::Rename), [this] { rename(); });
        add("image", fo::tr("Preview"), primary_chord(keys, Cmd::Preview), [this] { preview(); });
        add("link", fo::tr("Copy path"), "", [this] { copy_path(); });
        if (!(tools_shown_ & kToolRestore))
            add("copy", fo::tr("Copy to\xE2\x80\xA6"), function_key(keys, Cmd::CopyFiles), [this] { transfer(false); });
        if (tools_shown_ & kToolMove)
            add("arrow-right", fo::tr("Move to\xE2\x80\xA6"), function_key(keys, Cmd::MoveFiles),
                [this] { transfer(true); });
        if (!(tools_shown_ & kToolRestore))
            add("share", fo::tr("Share"), "", [this] {
                auto menu = share_menu(selected_paths(), current_path());
                if (menu.empty())
                    menu.push_back(fo::MenuItem(fo::tr("Choose how to share\xE2\x80\xA6"), "",
                                                [this] { win_->open_plugins(); }).with_icon("layers"));
                fo::PopupMenu::open_at(win_, Fl::event_x(), Fl::event_y(), menu);
            });
        row[first].apart = first > 0;
    }
    tools_->tools(std::move(row));
}

double Pane::scroll_tools(double delta) {
    if (!tools_->visible())
        return delta;
    const double from = tools_off_.target();
    if (delta > 0 && from <= 0 && !grid_->overflows(grid_->h()))
        return delta; // nothing to make room for
    const double to = std::clamp(from + delta, 0.0, double(ContextBar::kHeight));
    if (to == from)
        return delta;
    if (fo::wheel::pixels())
        tools_off_.jump(to); // under the fingers, as the listing
    else
        tools_off_.set(to, fo::anim::ms::SCROLL); // the listing's own glide
    redraw();
    return delta - (to - from);
}

void Pane::show_tools(bool on) {
    if (tools_->visible())
        scroll_tools(on ? -ContextBar::kHeight : ContextBar::kHeight);
}

void Pane::slide_tools() {
    const int hidden = int(std::lround(tools_off_.get(this)));
    const int by = hidden - tools_hidden_;
    if (by == 0 || !tools_->visible())
        return;
    tools_hidden_ = hidden;
    tools_->place(tools_->x(), tools_y_, tools_->w(), hidden);
    list_header_->resize(list_header_->x(), list_header_->y() - by, list_header_->w(), list_header_->h());
    grid_header_y_ -= by;
    grid_->resize(grid_->x(), grid_->y() - by, grid_->w(), std::max(10, grid_->h() + by));
}

void Pane::resize(int X, int Y, int W, int H) {
    Fl_Widget::resize(X, Y, W, H);
    place_children();
}

void Pane::draw() {
    const fo::Theme &t = fo::theme();
    if (!(damage() & ~FL_DAMAGE_CHILD)) {
        draw_children(); // only a child changed
        return;
    }
    slide_tools();
    fo::paint::fill(x(), y(), w(), h(), t.background());
    int top = y() + 4;
    if (dual_) {
        // Files' dual header: the folder, its path, the filter glyph; the
        // active pane in the accent.
        bool active = win_->active_pane() == this;
        fo::Rgb c = active ? t.accent() : t.dim();
        fo::icon::draw("folder", x() + 10, top + 6, 13, c);
        std::string where = title(true) + " \xC2\xB7 " + (in_recents() ? std::string() : folder_);
        fo::text::draw(where, x() + 28, top, w() - 60, kDualHeader - 4, c, fo::text::REGULAR, 11);
        fo::icon::draw("filter", x() + w() - 26, top + 7, 11, filter_.empty() ? t.dim() : t.accent());
        if (active)
            fo::paint::fill(x() + 8, top + kDualHeader - 3, w() - 16, 1, t.accent());
        top += kDualHeader;
    }
    bool err, prog;
    std::string text = banner_text(err, prog);
    int bh = text.empty() ? 0 : kBanner;
    if (bh) {
        int r = t.radius() > 0 ? 7 : 0;
        fo::paint::round_fill(x() + 16, top, w() - 32, bh - 4, r, err ? t.tint(t.red(), 0.16) : t.card());
        int right = x() + w() - 12 - (dismiss_->visible() ? 40 : cancel_->visible() ? 100 : 0);
        const bool of_job = prog && !progress_on_ && job_;
        if (prog && (of_job ? job_->fraction >= 0 : progress_.bytes_total > 0)) {
            double f = of_job ? job_->fraction
                              : std::min(1.0, double(progress_.bytes_done) / double(progress_.bytes_total));
            int pw = 120;
            right -= pw + 12;
            fo::paint::fill(right + 6, top + bh / 2 - 2, pw, 4, t.selection());
            fo::paint::fill(right + 6, top + bh / 2 - 2, int(pw * f), 4, t.accent());
        }
        const bool spin_now = !err && (of_job ? job_->fraction < 0 : !prog && (!busy_.empty() || searching_));
        int tx = x() + 32;
        if (spin_now) {
            fo::paint::spinner(x() + 34, top + (bh - 4) / 2, 7, t.accent(), t.card());
            tx = x() + 50;
            if (!banner_spinning_ && fo::anim::enabled()) {
                banner_spinning_ = true;
                Fl::add_timeout(1.0 / 30, spin_banner, this);
            }
        } else if (banner_spinning_) {
            Fl::remove_timeout(spin_banner, this);
            banner_spinning_ = false;
        }
        fo::text::draw(text, tx, top, std::max(10, right - tx), bh - 4, err ? t.red() : t.foreground(),
                       fo::text::REGULAR, 12);
    } else if (banner_spinning_) {
        Fl::remove_timeout(spin_banner, this);
        banner_spinning_ = false;
    }
    if (grid_header()) {
        // Files' Grid header: "Grid · n · thumbnails", the zoom and − / +.
        int mx, px, zy;
        zoom_rects(mx, px, zy);
        int n = 0;
        if (App::get().settings().thumbnails)
            for (const auto &e : model_.entries)
                n += !e.is_dir && (e.kind == Kind::Image || e.kind == Kind::Video);
        std::string cap = std::string(fo::tr("Grid")) + " \xC2\xB7 " + std::to_string(model_.count()) + " \xC2\xB7 " +
                          (App::get().settings().thumbnails ? fo::trn("%n thumbnails", n)
                                                            : std::string(fo::tr("thumbnails off")));
        int cx = x() + 16;
        fo::text::draw(cap, cx, zy, mx - 72 - cx, 28, t.dim(), fo::text::REGULAR, 12);
        char pct[16];
        std::snprintf(pct, sizeof pct, "%.0f%%", grid_zoom_ * 100.0);
        fo::text::draw(pct, mx - 72, zy, 64, 28, t.dim(), fo::text::REGULAR, 11, FL_ALIGN_RIGHT);
        int r = t.radius() > 0 ? 5 : 0;
        fo::paint::round_fill(mx, zy, 36, 28, r, t.card());
        fo::paint::round_fill(px, zy, 36, 28, r, t.card());
        fo::text::draw("\xE2\x88\x92", mx, zy, 36, 28, grid_zoom_ > kZoomMin + 1e-6 ? t.accent() : t.dim(),
                       fo::text::REGULAR, 13, FL_ALIGN_CENTER, fo::text::Elide::None);
        fo::text::draw("+", px, zy, 36, 28, grid_zoom_ < kZoomMax - 1e-6 ? t.accent() : t.dim(), fo::text::REGULAR,
                       13, FL_ALIGN_CENTER, fo::text::Elide::None);
    }
    if (card_h_ > 0)
        draw_copy_card();
    draw_children();
    if (dual_) {
        // Files' dual footer: visible and loaded counts, the marks, Tab.
        std::string foot = fo::trn("%n visible", model_.count()) + " / " +
                           fo::trn("%n loaded", unfiltered_count()) + " \xC2\xB7 " +
                           fo::trn("%n marked", files()->selection_count());
        if (win_->active_pane() == this)
            foot += std::string(" \xC2\xB7 ") + fo::tr("Tab switches pane");
        fo::text::draw(foot, x() + 14, y() + h() - 8 - kDualFooter, w() - 28, kDualFooter, t.dim(), fo::text::REGULAR,
                       10);
    }
}

int Pane::handle(int event) {
    switch (event) {
    case FL_PASTE:
        if (paste_pending_) {
            paste_pending_ = false;
            bool cut = false;
            std::string text(Fl::event_text() ? Fl::event_text() : "", size_t(std::max(0, Fl::event_length())));
            auto paths = App::get().paths_from_clipboard(text, cut);
            if (paths.empty()) {
                fo::Toast::show(win_, fo::tr("Nothing to paste"), 2);
                return 1;
            }
            bool all_here = std::all_of(paths.begin(), paths.end(),
                                        [&](const std::string &p) { return path_dirname(p) == paste_into_; });
            ops_->paste(paths, paste_into_, cut, all_here ? ConflictPolicy::KeepBoth : ConflictPolicy::Ask);
            if (cut)
                App::get().clipboard_used_for_move();
            return 1;
        }
        break;
    case FL_MOVE:
        if (card_h_ > 0 && expand_w_ > 0) {
            const int ex = Fl::event_x(), ey = Fl::event_y();
            const bool hov = ex >= expand_x_ && ex < expand_x_ + expand_w_ &&
                             ey >= expand_y_ && ey < expand_y_ + expand_h_;
            if (hov != expand_hover_) {
                expand_hover_ = hov;
                redraw();
            }
        }
        break;
    case FL_PUSH:
        win_->set_active(this);
        if (card_h_ > 0 && expand_w_ > 0 && Fl::event_button() == FL_LEFT_MOUSE) {
            const int ex = Fl::event_x(), ey = Fl::event_y();
            if (ex >= expand_x_ && ex < expand_x_ + expand_w_ &&
                ey >= expand_y_ && ey < expand_y_ + expand_h_) {
                card_expanded_ = !card_expanded_;
                if (!fo::anim::enabled()) {
                    expand_t_ = card_expanded_ ? 1.0 : 0.0;
                    place_children();
                } else {
                    start_card_anim();
                }
                redraw();
                return 1;
            }
        }
        if (grid_header() && Fl::event_button() == FL_LEFT_MOUSE) {
            int mx, px, zy;
            zoom_rects(mx, px, zy);
            int ex = Fl::event_x(), ey = Fl::event_y();
            if (ey >= zy && ey < zy + 28) {
                if (ex >= mx && ex < mx + 36) {
                    zoom_by(1.0 / kZoomStep);
                    return 1;
                }
                if (ex >= px && ex < px + 36) {
                    zoom_by(kZoomStep);
                    return 1;
                }
            }
        }
        break;
    }
    return Fl_Group::handle(event);
}

// --- Grid zoom ------------------------------------------------------------------

void Pane::zoom_rects(int &minus_x, int &plus_x, int &zy) const {
    // Files: − at the right edge minus 84, + minus 40, both 36 x 28.
    int right = x() + w() - 16;
    minus_x = right - 84;
    plus_x = right - 40;
    zy = grid_header_y_;
}

void Pane::set_grid_zoom(double z) {
    if (!std::isfinite(z) || z <= 0)
        return;
    z = std::clamp(z, kZoomMin, kZoomMax);
    if (std::fabs(z - grid_zoom_) < 1e-9)
        return;
    grid_zoom_ = z;
    grid_->zoom(z);
    grid_->scroll_to(0, false);
    if (grid_->current() >= 0)
        grid_->ensure_visible(grid_->current(), false);
    redraw();
}

void Pane::zoom_by(double factor) {
    if (!std::isfinite(factor) || factor <= 0)
        return;
    set_grid_zoom(grid_zoom_ * factor);
}

void Pane::zoom_step(int step) {
    if (view_ != View::Grid || dual_) {
        fo::Toast::show(win_, fo::i18n::arg(fo::tr("Zoom only exists in the Grid view (%1)"),
                                              primary_chord(App::get().settings().shortcuts, Cmd::ViewGrid)), 2.5, fo::Toast::Error);
        return;
    }
    if (step == 0)
        set_grid_zoom(1.0);
    else
        zoom_by(step > 0 ? kZoomStep : 1.0 / kZoomStep);
}

// --- Files' filter, selection, sizes and transfers --------------------------------------

void Pane::set_filter(const std::string &text) {
    if (text == filter_ || in_recents())
        return;
    FileView *v = files();
    std::string cur = model_.path(v->current());
    std::vector<std::string> sel;
    for (int i : v->selection())
        sel.push_back(model_.path(i));
    if (filter_.empty() && !text.empty())
        all_ = std::move(model_.entries);
    filter_ = text;
    if (filter_.empty()) {
        if (!all_.empty() || model_.entries.empty())
            model_.entries = std::move(all_);
        std::vector<Entry>().swap(all_);
    } else {
        NameFilter f(filter_);
        model_.entries.clear();
        for (const auto &e : all_)
            if (f.matches(e))
                model_.entries.push_back(e);
    }
    order_for_view();
    {
        SelectionBatch batch(*this);
        v->reload(true);
        v->set_current(-1, true);
        const RowIndex rows(model_.entries, model_.base, sel.size());
        for (const auto &p : sel) {
            int at = rows.path(p);
            if (at >= 0)
                v->select(at, true);
        }
        int c = rows.path(cur);
        if (c >= 0)
            v->set_current(c, false);
        else if (model_.count() > 0 && !filter_.empty())
            v->set_current(0, true);
    }
    v->empty_text(empty_label());
    if (view_ == View::Space && !dual_)
        space_->sync();
    win_->pane_view_changed(this);
    selection_changed();
    redraw();
}

void Pane::select_filtered() {
    if (filter_.empty())
        return;
    std::vector<std::string> marks;
    for (int i = 0; i < model_.count(); ++i)
        marks.push_back(model_.path(i));
    set_filter("");
    win_->end_field(false);
    FileView *v = files();
    {
        SelectionBatch batch(*this);
        v->clear_selection();
        const RowIndex rows(model_.entries, model_.base, marks.size());
        int first = -1;
        for (const auto &p : marks) {
            int at = rows.path(p);
            if (at >= 0) {
                v->select(at, true);
                if (first < 0)
                    first = at;
            }
        }
        if (first >= 0)
            v->set_current(first, false);
    }
    selection_changed();
    focus_view();
}

void Pane::invert_selection() {
    FileView *v = files();
    {
        SelectionBatch batch(*this);
        for (int i = 0; i < model_.count(); ++i)
            v->select(i, !v->selected(i));
    }
    selection_changed();
}

void Pane::clear_selection() {
    files()->set_current(-1, true);
    selection_changed();
}

void Pane::select_all() { files()->select_all(); }

void Pane::mark_and_advance() {
    FileView *v = files();
    int c = v->current();
    if (c < 0) {
        if (model_.count() > 0)
            v->set_current(0, false);
        return;
    }
    v->select(c, !v->selected(c));
    if (c + 1 < model_.count()) {
        // Moves on without dropping the batch.
        std::vector<int> keep = v->selection();
        v->set_current(c + 1, false);
        for (int i : keep)
            v->select(i, true);
    }
}

void Pane::toggle_mark() {
    FileView *v = files();
    int c = v->current();
    if (c < 0) {
        if (model_.count() > 0)
            v->set_current(0, false);
        return;
    }
    v->select(c, !v->selected(c));
}

void Pane::new_file(const std::string &into) {
    const std::string target = into.empty() ? folder_ : into;
    if (target.empty() || is_virtual_folder(target) || in_trash_folder(target))
        return;
    const std::string initial = fo::tr("New file.txt");
    size_t ext = extension_start(initial, false);
    auto *d = fo::Dialog::prompt(win_, fo::tr("Create file"), "", initial, fo::tr("Create"),
                                 [this, target](bool ok, const std::string &name) {
                                     if (!ok)
                                         return;
                                     // Files: the worker creates it exclusively and
                                     // records it, so Ctrl+Z sends it to the trash.
                                     ops_->new_file(target, name);
                                 },
                                 0, ext == std::string::npos ? -1 : int(ext));
    d->on_validate([d, target](const std::string &s) {
        if (!valid_file_name(s)) {
            d->set_error(fo::tr("A name can't be empty, contain / or be . or .."));
            return false;
        }
        if (exists_nofollow(path_join(target, s))) {
            d->set_error(fo::tr("That name is taken"));
            return false;
        }
        return true;
    });
}

void Pane::transfer(bool move, const std::string &folder) {
    auto paths = selected_paths();
    if (paths.empty())
        return;
    if (move && (in_trash() || in_recents()))
        move = false;
    std::string dest = folder;
    Pane *other = win_->other_pane(this);
    if (dest.empty() && other && !other->in_recents())
        dest = other->folder();
    int n = int(paths.size());
    std::string what = n == 1 ? quoted(path_basename(paths[0])) : fo::trn("%n items", n);
    // Files reviews the destination before anything is queued.
    fo::Dialog::prompt(win_, move ? fo::tr("Move") : fo::tr("Copy"),
                       fo::i18n::arg(move ? fo::tr("Move %1 to:") : fo::tr("Copy %1 to:"), what),
                       tilde(dest.empty() ? folder_ : dest), move ? fo::tr("Move") : fo::tr("Copy"),
                       [this, paths, move](bool ok, const std::string &to) {
                           if (!ok)
                               return;
                           std::string target = expand_typed(to, folder_);
                           if (!is_dir(target)) {
                               show_message(fo::i18n::arg(fo::tr("%1 can't be opened."), quoted(tilde(target))));
                               return;
                           }
                           if (move)
                               ops_->move(paths, target, ConflictPolicy::Ask);
                           else
                               ops_->copy(paths, target, ConflictPolicy::Ask);
                       });
}

void Pane::request_sizes() {
    if (!App::get().settings().auto_sizes || model_.remote || in_recents() || !query_.empty() || in_trash())
        return;
    std::vector<std::string> folders;
    for (int i = 0; i < model_.count() && folders.size() < 200; ++i)
        if (model_.entries[size_t(i)].is_dir && !model_.entries[size_t(i)].is_link)
            folders.push_back(model_.path(i));
    if (!folders.empty())
        App::get().sizes().request(folders);
}

void Pane::measure_focused() {
    const Entry *e = current_entry();
    std::string p = e && e->is_dir ? current_path() : folder_;
    if (p.empty() || is_virtual_folder(p))
        return;
    App::get().sizes().request({p}, true);
    win_->sizes_changed();
}

void Pane::measure_listed() {
    std::vector<std::string> folders;
    for (int i = 0; i < model_.count(); ++i)
        if (model_.entries[size_t(i)].is_dir && !model_.entries[size_t(i)].is_link)
            folders.push_back(model_.path(i));
    if (!folders.empty())
        App::get().sizes().request(folders, true);
    win_->sizes_changed();
}

// --- Folder views and the session ------------------------------------------------

bool Pane::has_folder_view() const { return App::get().folder_views().get(folder_) != nullptr; }

void Pane::save_folder_view() {
    if (in_recents() || folder_.empty() || folder_[0] != '/')
        return;
    FolderViews &fv = App::get().folder_views();
    FolderView v;
    v.path = folder_;
    v.view = to_mode(view_);
    v.sort = sort_;
    v.zoom_percent = int(std::lround(grid_zoom_ * 100.0));
    if (!fv.set(v)) {
        fo::Toast::show(win_, fo::tr(fv.error().c_str()), 3, fo::Toast::Error);
        return;
    }
    if (!fv.save()) {
        fo::Toast::show(win_, fo::tr("The folder views can't be saved."), 3, fo::Toast::Error);
        return;
    }
    fo::Toast::show(win_, fo::tr("This folder's view is saved"), 2.5);
}

void Pane::forget_folder_view() {
    FolderViews &fv = App::get().folder_views();
    if (!fv.forget(folder_)) {
        fo::Toast::show(win_, fo::tr("This folder has no saved view"), 2.5);
        return;
    }
    if (!fv.save()) {
        fo::Toast::show(win_, fo::tr("The folder views can't be saved."), 3, fo::Toast::Error);
        return;
    }
    fo::Toast::show(win_, fo::tr("Preference removed; the folder is untouched"), 2.5);
}

TabState Pane::tab_state() const {
    TabState t;
    t.folder = in_recents() ? xdg::home() : folder_;
    for (const auto &b : back_)
        if (!is_virtual_folder(b))
            t.back.push_back(b);
    for (const auto &f : forward_)
        if (!is_virtual_folder(f))
            t.forward.push_back(f);
    while (t.back.size() + t.forward.size() > Session::kMaxHistory)
        t.back.size() > t.forward.size() ? (void)t.back.erase(t.back.begin()) : (void)t.forward.erase(t.forward.begin());
    t.view = to_mode(view_);
    t.sort = sort_;
    t.zoom_percent = std::clamp(int(std::lround(grid_zoom_ * 100.0)), 65, 180);
    t.filter = filter_.size() <= 256 ? filter_ : std::string();
    if (!in_recents() && query_.empty()) {
        FileView *v = files();
        for (int i : v->selection())
            if (t.selected.size() < Session::kMaxSelected && model_.entries[size_t(i)].name.find('/') == std::string::npos)
                t.selected.push_back(model_.entries[size_t(i)].name);
        if (v->current() >= 0 && v->current() < model_.count())
            t.current = model_.entries[size_t(v->current())].name;
        // Files marks the focused item on arrival; that mark alone is not kept.
        if (t.selected.size() == 1 && t.selected[0] == t.current)
            t.selected.clear();
    }
    return t;
}

void Pane::apply_tab_state(const TabState &t) {
    if (!is_dir(t.folder))
        return;
    view_ = from_mode(t.view);
    sort_ = t.sort;
    grid_zoom_ = std::clamp(t.zoom_percent / 100.0, kZoomMin, kZoomMax);
    grid_->zoom(grid_zoom_);
    navigate(t.folder, {}, false);
    // A saved folder view applied on arrival; the session's own state wins.
    if (!dual_)
        view_ = from_mode(t.view);
    sort_ = t.sort;
    grid_zoom_ = std::clamp(t.zoom_percent / 100.0, kZoomMin, kZoomMax);
    grid_->zoom(grid_zoom_);
    back_ = t.back;
    forward_ = t.forward;
    filter_ = t.filter;
    all_.clear();
    restore_marks_ = t.selected;
    restore_current_ = t.current;
    // The listing asked for by navigate() lands with these (filter, marks).
    order_for_view();
    files()->reload(true);
    after_folder_change();
}

void Pane::sizes_arrived() {
    if (view_ == View::Space && !dual_ && visible())
        space_->sync();
}

void Pane::sort_clicked(int column) {
    // Files' List header (model.rs Action::Sort): the active column flips
    // its direction; another column starts A→Z for name and type, biggest
    // and newest first for size and date.
    const auto &cols = list_header_columns();
    (void)cols;
    switch (column) {
    case 1: set_sort(sort_ == SortMode::Size ? SortMode::SizeAsc : SortMode::Size); break;
    case 2: set_sort(sort_ == SortMode::Newest ? SortMode::Oldest : SortMode::Newest); break;
    case 3: set_sort(sort_ == SortMode::Kind ? SortMode::KindDesc : SortMode::Kind); break;
    default: set_sort(sort_ == SortMode::Name ? SortMode::NameDesc : SortMode::Name); break;
    }
    place_children();
}

std::string Pane::status_text() const {
    FileView *v = files();
    int marked = v->selection_count();
    std::string head = marked == 0 && v->current() < 0 ? std::string(fo::tr("No selection")) : fo::trn("%n marked", marked);
    std::string items = fo::trn("%n items", model_.count());
    if (!filter_.empty())
        items += " " + fo::i18n::arg(fo::tr("of %1"), std::to_string(all_.size()));
    std::string s = head + " \xC2\xB7 " + items;
    if (model_.loading)
        s += std::string(" \xC2\xB7 ") + fo::tr("loading\xE2\x80\xA6");
    return s;
}

void Pane::spin_banner(void *data) {
    auto *p = static_cast<Pane *>(data);
    bool err = false, prog = false;
    const bool active = !p->banner_text(err, prog).empty() && !err &&
                        (prog ? !p->progress_on_ && p->job_ && p->job_->fraction < 0
                              : !p->busy_.empty() || p->searching_);
    if (!active || !fo::anim::enabled()) {
        p->banner_spinning_ = false;
        return;
    }
    if (p->visible_r())
        p->redraw();
    Fl::repeat_timeout(1.0 / 30, spin_banner, data);
}

} // namespace flo::ui
