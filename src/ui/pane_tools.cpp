// The pane's side of what plugins do to files (core/plugin_tools.h): their
// menu entries, the form or the device to choose first, the job with its
// progress and Cancel in the banner, and what comes of it.
#include "ui/pane.h"

#include "core/fsutil.h"
#include "core/plugin_tools.h"
#include "ui/app.h"
#include "ui/file_view.h"
#include "ui/main_window.h"
#include "ui/plugin_center.h"
#include "ui/report_sheet.h"

#include "fltk-omarchy/dialog.h"
#include "fltk-omarchy/i18n.h"
#include "fltk-omarchy/menu.h"
#include "fltk-omarchy/process.h"

#include <FL/Fl.H>

#include <memory>
#include <thread>

namespace flo::ui {

std::vector<fo::MenuItem> Pane::plugin_items(const std::vector<std::string> &paths, bool share) {
    std::vector<fo::MenuItem> out;
    const auto &tools = plugins::installed_tools();
    if (tools.empty() || in_trash() || is_virtual_folder(folder_))
        return out;
    std::vector<plugins::ToolItem> items;
    for (const auto &p : paths) {
        const int at = model_.index_of_path(p);
        plugins::ToolItem item;
        item.path = p;
        if (at >= 0) {
            const Entry &e = model_.entries[size_t(at)];
            item.mime = e.mime ? e.mime : "";
            item.is_dir = e.is_dir;
        } else {
            item.is_dir = is_dir(p);
        }
        items.push_back(std::move(item));
    }
    for (const auto &t : tools) {
        if (t.tool.share != share || !plugins::tool_applies(t, items, folder_, App::get().places().plugin_mounts))
            continue;
        fo::MenuItem m(fo::tr(t.tool.label.c_str()));
        m.icon = t.tool.icon;
        if (t.tool.choices.empty()) {
            m.action = [this, t, paths] { start_tool(t, paths, {}); };
        } else {
            for (const auto &c : t.tool.choices)
                m.submenu.push_back(fo::MenuItem(fo::tr(c.label.c_str()), "",
                                                 [this, t, paths, id = c.id] { start_tool(t, paths, id); }));
        }
        out.push_back(std::move(m));
    }
    return out;
}

void Pane::start_tool(const plugins::InstalledTool &t, const std::vector<std::string> &paths,
                      const std::string &target) {
    if (job_) {
        fo::Toast::show(win_, fo::tr("Wait for the plugin's work in progress, or cancel it"), 3);
        return;
    }
    if (t.tool.asks) {
        std::weak_ptr<char> weak = alive_.weak();
        plugins::PluginAction form = t.tool.form;
        App::get().plugins().ask(win_, form, [this, weak, t, paths, target](const std::string &fields) {
            if (!weak.expired())
                run_tool_job(t, paths, target, fields);
        });
        return;
    }
    if (!t.tool.pick.empty() && target.empty()) {
        pick_target(t, paths);
        return;
    }
    run_tool_job(t, paths, target, {});
}

// Asks the plugin what there is to send to, then the user which one.
void Pane::pick_target(const plugins::InstalledTool &t, const std::vector<std::string> &paths) {
    auto job = begin_job(fo::tr(t.tool.pick.c_str()), t.plugin.id);
    auto out = std::make_shared<plugins::TargetList>();
    const std::string request = plugins::tool_request(paths, folder_);
    std::weak_ptr<char> weak = alive_.weak();
    auto poster = App::get().queue().poster();
    std::thread([this, weak, poster, job, out, t, request, paths] {
        *out = plugins::query_targets(t.plugin, t.tool.id, request, &job->cancel);
        poster.post([this, weak, job, out, t, paths] {
            if (weak.expired() || job_ != job)
                return;
            end_job();
            if (job->cancel.cancelled())
                return;
            if (!out->error.empty()) {
                show_message(fo::tr(out->error.c_str()));
                return;
            }
            std::vector<fo::MenuItem> menu;
            for (const auto &c : out->targets)
                menu.push_back(fo::MenuItem(c.label, fo::tr(c.detail.c_str()), [this, weak, t, paths, id = c.id] {
                    if (!weak.expired())
                        run_tool_job(t, paths, id, {});
                }).with_icon(t.tool.icon));
            if (menu.empty())
                show_message(fo::tr(out->empty.empty() ? "No device was found." : out->empty.c_str()), false);
            menu.push_back(fo::MenuItem(fo::tr("Look again"), "", [this, weak, t, paths] {
                if (!weak.expired())
                    start_tool(t, paths, {});
            }).with_icon("refresh"));
            fo::PopupMenu::open_at(win_, x() + w() / 2 - 120, y() + 60, menu);
        });
    }).detach();
}

std::shared_ptr<Pane::ToolJob> Pane::begin_job(const std::string &text, const std::string &plugin) {
    message_.clear();
    job_ = std::make_shared<ToolJob>();
    job_->text = text;
    job_->plugin = plugin;
    place_children();
    redraw();
    return job_;
}

void Pane::end_job() {
    job_.reset();
    place_children();
    redraw();
}

void Pane::cancel_job_of(const std::string &plugin_id) {
    if (job_ && job_->plugin == plugin_id)
        cancel_job();
}

void Pane::cancel_job() {
    if (job_) {
        job_->cancel.cancel();
        end_job();
    }
}

void Pane::run_tool_job(const plugins::InstalledTool &t, const std::vector<std::string> &paths,
                        const std::string &target, const std::string &fields) {
    if (job_)
        return;
    auto job = begin_job(std::string(fo::tr(t.tool.label.c_str())), t.plugin.id);
    const std::string request = plugins::tool_request(paths, folder_, target, fields), where = folder_;
    std::weak_ptr<char> weak = alive_.weak();
    auto poster = App::get().queue().poster();
    // A thread of its own: a long send must not hold one of the shared ones.
    std::thread([this, weak, poster, job, t, request, where] {
        auto res = std::make_shared<plugins::JobResult>(plugins::run_tool(
            t.plugin, t.tool.id, request, job->cancel, [this, weak, poster, job](const std::string &text, double f) {
                poster.post([this, weak, job, text, f] {
                    if (weak.expired() || job_ != job)
                        return;
                    if (!text.empty())
                        job->text = fo::tr(text.c_str());
                    job->fraction = f;
                    redraw();
                });
            }));
        poster.post([this, weak, job, res, where] {
            if (weak.expired() || job_ != job)
                return; // cancelled: it was taken off then
            end_job();
            job_done(*res, where);
        });
    }).detach();
}

void Pane::job_done(const plugins::JobResult &r, const std::string &where) {
    if (r.cancelled)
        return;
    if (!r.ok) {
        show_message(fo::tr(r.error.c_str()));
        return;
    }
    if (!r.copy.empty())
        App::get().copy_text(r.copy);
    if (!r.message.empty())
        fo::Toast::show(win_, fo::tr(r.message.c_str()), 3);
    if (!r.report_text.empty())
        ReportSheet::open(win_, fo::tr(r.report_title.c_str()), r.report_text, r.report_copy);
    if (!r.select.empty() && folder_ == where && path_dirname(r.select) == folder_) {
        pending_select_ = path_basename(r.select);
        reload(false);
    }
    if (!r.open_path.empty() && folder_ == where)
        navigate(r.open_path);
}

// The marks of a folder's items (Git states), after its listing: read on
// the side, so opening the folder never waits for them.
void Pane::read_emblems() {
    if (model_.remote || is_virtual_folder(folder_) || !plugins::has_emblems(folder_)) {
        if (!model_.emblems.empty()) {
            model_.emblems.clear();
            redraw();
        }
        return;
    }
    if (emblems_busy_) {
        emblems_again_ = true;
        return;
    }
    emblems_busy_ = true;
    auto out = std::make_shared<std::map<std::string, std::string>>();
    std::weak_ptr<char> weak = alive_.weak();
    fo::tasks::run([out, folder = folder_] { *out = plugins::query_emblems(folder); },
                   [this, weak, out, folder = folder_] {
                       if (weak.expired())
                           return;
                       emblems_busy_ = false;
                       if (folder == folder_ && *out != model_.emblems) {
                           model_.emblems = std::move(*out);
                           redraw();
                           files()->redraw();
                       }
                       if (emblems_again_) {
                           emblems_again_ = false;
                           read_emblems();
                       }
                   });
}

} // namespace flo::ui
