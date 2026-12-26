// What the settings panel knows and does about plugins: the list, each
// installed plugin's state (asked separately, off the UI thread), the
// installs, removals and actions running, and the switches. It outlives the
// panel, so closing it never loses an install that is under way.
#pragma once

#include "core/plugins.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace flo::ui {

class MainWindow;

class PluginCenter {
public:
    // Official and installed plugins, read again from their manifests.
    void reload();
    const std::vector<plugins::PluginInfo> &list() const { return list_; }
    const plugins::PluginInfo *find(const std::string &id) const;
    // The last state each plugin told (null until it answers).
    const plugins::PluginStatus *status(const std::string &id) const;
    // What is running for it ("" for nothing) and what went wrong last.
    std::string busy(const std::string &id) const;
    std::string error(const std::string &id) const;

    // Asks one installed plugin, or all of them, for their state.
    void query(const std::string &id);
    void query_all();
    // Reads which plugins there are, and which are tested, from Flo's
    // repository (at most once an hour) and shows the change.
    void refresh();
    // On: downloads and installs it when it isn't here, then switches it on.
    // Off: disconnects what it holds; it stays installed.
    void set_on(MainWindow *win, const std::string &id, bool on);
    void remove(MainWindow *win, const std::string &id);
    // Runs an action, after its form or its question when it has one.
    void run(MainWindow *win, const std::string &id, const plugins::PluginAction &action);

    // Asks what `form` needs (or just its question) and gives the fields as
    // a JSON object; nothing when it is cancelled.
    void ask(MainWindow *win, const plugins::PluginAction &form, std::function<void(const std::string &)> then);
    // Downloads this Flo's version of an installed plugin.
    void update(MainWindow *win, const std::string &id);
    // Ends the action that is running for it.
    void cancel(const std::string &id);
    bool cancellable(const std::string &id) const { return running_.count(id) != 0; }

    // Downloads it and switches it on.
    void install(MainWindow *win, const std::string &id);

private:
    // Before a plugin goes: folders of its mounts, its transfer and its work.
    void let_go(const std::string &id) const;
    void exec(MainWindow *win, const std::string &id, const plugins::PluginAction &action,
              const std::string &payload);
    void start(const std::string &id, const std::string &what);
    void done(const std::string &id, const std::string &error = {});
    std::vector<plugins::PluginInfo> list_;
    std::map<std::string, plugins::PluginStatus> status_;
    std::map<std::string, std::string> busy_, error_;
    std::map<std::string, std::shared_ptr<CancelToken>> running_;
    std::map<std::string, unsigned> asked_; // the newest question answers
};

} // namespace flo::ui
