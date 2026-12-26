// The files of a folder in a fo::Collection, drawn as Files draws them:
// Groups (folder cards under "FOLDERS · n", then the files as rows under
// date sections), List (38 px rows with size, date and kind columns),
// Grid (cards with thumbnails), the narrow rows of a column and the
// compact rows of a dual pane. Thumbnails come from the shared cache (the
// 256 px bucket for cards, 128 px for rows).
#pragma once

#include "ui/util.h"

#include "fltk-omarchy/collection.h"

#include <functional>
#include <string>
#include <vector>

namespace flo::ui {

// Files' date sections in Groups.
enum class AgeSection { Today, ThisWeek, Earlier, Undated };
int64_t day_midnight(int64_t now_s);
inline AgeSection age_section_at(int64_t mtime_ns, int64_t midnight, int64_t week_ago) {
    if (mtime_ns <= 0)
        return AgeSection::Undated;
    const int64_t s = mtime_ns / 1000000000;
    if (s >= midnight)
        return AgeSection::Today;
    if (s >= week_ago)
        return AgeSection::ThisWeek;
    return AgeSection::Earlier;
}
AgeSection age_section(int64_t mtime_ns, int64_t now_s);

class FileView : public fo::Collection {
public:
    enum class Mode { Groups, List, Grid, Column, Dual };

    FileView(int x, int y, int w, int h, FolderModel *model);
    ~FileView() override;

    void mode(Mode m);
    Mode mode() const { return mode_; }
    FolderModel *model() const { return model_; }
    void model(FolderModel *m) { model_ = m; }

    // Groups: the model is ordered folders first, then the files by age
    // section; `ends` are the five boundaries (folders | today | week |
    // earlier | undated), as Files keeps them.
    void groups(const int ends[5]);
    // The user moved the listing by `delta` pixels without the wheel (the
    // keyboard, the scrollbar); the wheel reports through on_wheel().
    void on_moved(std::function<void(double delta)> fn) { moved_ = std::move(fn); }
    // The content is taller than `height`.
    bool overflows(int height) const { return content_height() > height; }

    // Columns: the entry leading to the next column is lit.
    void trail(const std::string &name) { trail_ = name; redraw(); }
    // What an empty folder says ("Empty", "No matches").
    void empty_text(const std::string &t) { empty_ = t; redraw(); }
    // Search results show where they are.
    void show_folders(bool on) { show_folders_ = on; }
    // Files' Grid zoom: cells of 156 x 132 and icons of 36 px times `z`.
    void zoom(double z);
    double zoom() const { return zoom_; }
    // Ctrl+wheel over the Grid: the factor to zoom by (1.1 or 1/1.1).
    void on_zoom(std::function<void(double)> fn) { zoom_cb_ = std::move(fn); }
    int handle(int event) override;

    int count() const override { return model_ ? model_->count() : 0; }
    std::string item_text(int i) const override;
    void draw_item(int i, int x, int y, int w, int h, const ItemState &s) override;
    void draw_band_header(int band, int x, int y, int w, int h) override;
    void draw() override;
    void sync_spinner();

    // Requested thumbnail sizes (large for cards, normal for rows).
    static constexpr int kGridPx = 256, kListPx = 128;
    // Files' list row and grid cell heights.
    static constexpr int kRowH = 38, kCellW = 156, kCellH = 132;

private:
    void draw_card_item(int i, int x, int y, int w, int h, const ItemState &s);
    void draw_tile_item(int i, int x, int y, int w, int h, const ItemState &s);
    void draw_row_item(int i, int x, int y, int w, int h, const ItemState &s);
    void draw_column_item(int i, int x, int y, int w, int h, const ItemState &s);
    // A plugin's mark on an item (Git: changed, new, in conflict): a dot
    // centred at (x, y).
    void draw_emblem(const Entry &e, int x, int y, fo::Rgb around);
    void draw_badge(const Entry &e, const std::string &path, int x, int y, int size, fo::Rgb matte);
    static void spin(void *data);
    bool show_loading() const;
    FolderModel *model_;
    Mode mode_ = Mode::Groups;
    std::string trail_, empty_;
    bool show_folders_ = false;
    int ends_[5] = {0, 0, 0, 0, 0};
    double zoom_ = 1.0;
    std::function<void(double)> moved_;
    double press_offset_ = 0;
    std::function<void(double)> zoom_cb_;
    bool spinning_ = false;
    bool spin_visible_ = false;
};

// Files' "now", "2 min ago", "3 h ago", "yesterday", "4 d ago".
std::string relative_when(int64_t mtime_ns);
// Files' kind words for the List view ("Folder", "Image", "PDF", ...).
std::string kind_word(const Entry &e);
// Files' badge color by type (images magenta, archives yellow, ...).
fo::Rgb badge_color(const Entry &e);
// A folder in a large box (the preview window): Files' folder glyph.
void draw_folder_card(int x, int y, int w, int h, fo::Rgb fill, fo::Rgb edge, int edge_px);
// The mark before a measured folder size: the Nerd Font's nf-md-sigma
// (U+F04A0, through the toolkit's glyph table like every other icon) when
// the UI font has the glyphs, a plain "∑" otherwise.
std::string sum_mark();
// "<sigma> 4.2 kB" when the folder was measured, its item count otherwise.
std::string folder_summary(const Entry &e, const std::string &path);

} // namespace flo::ui
