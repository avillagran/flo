# The Preferences panel

Ctrl+, or the header's gear opens one panel over the window: the pages on
the left, the page's rows on the right, a search field over all of them.
Files keeps its preferences in a menu; Flo has more of them, so this is the
one place where it departs from Files on purpose.

| Page | What is in it |
|---|---|
| View | hidden files, thumbnails, automatic sizes, saved folder views, inspector, sidebar, MC operation bar |
| Appearance | theme, borders, animations |
| Shortcuts | the Files or Nautilus profile, the shortcut help |
| Plugins | downloadable plugins and the apps Flo works with, each with a switch; an installed plugin has its own page |
| System | default file manager and file chooser, Super+Shift+F, session, recent servers, updates |
| About Flo | version, author, links, memory in use |

What changes only the folder or the window in front (sort, zoom, dual pane,
saved view, fullscreen, new window) is in Actions (F10) → View and Window.

## Keys

Up/Down move, Space switches, Enter opens or runs, Left/Right change a
choice or move between a row's buttons (Left also goes back), Tab goes
search, pages, rows. `/`, Ctrl+F or just typing searches. Esc clears the
search, steps back, then closes; Ctrl+, closes.

Under 600 px the panel shows one column: the page list, then the page.
Right-to-left languages mirror it.

## Code

- `MainWindow::settings_pages()` (`src/ui/main_window_settings.cpp`) builds
  every page as plain rows (`SettingRow`: a switch, a choice, buttons, a
  link to another page or a paragraph) from the current state.
- `SettingsSheet` (`src/ui/settings_sheet.h`) lays out, draws and drives
  them, and builds them again after every change
  (`SettingsSheet::refresh_open()`, also called by `App::save_settings()`),
  so no row keeps a copy of a setting.
- The commands palette (Ctrl+Shift+P) lists the same rows.

A new setting is one row in `settings_pages()`; the search, the palette and
the keyboard come with it.

## Plugin switches

`[plugins] off` in `flo.conf` holds the ids switched off; an installed
plugin that isn't there is on. `PluginCenter` (`src/ui/plugin_center.h`)
runs installs, removals, switches and actions off the UI thread and
outlives the panel.

- **On**, not installed: downloads, verifies and installs it.
- **Off**: `<entry> disable`, which disconnects its mounts and stops its
  timers but keeps its setup; `<entry> enable` brings them back. A plugin
  that answers with an error (files still uploading, a folder in use) stays
  on and the row says why. Plugins that don't know `disable` get `cleanup`.
- LocalSend, Tailscale and Dropbox are used when they are installed on the
  computer; off removes them from the Share menu and the sidebar, and Flo
  stops asking for their state.
