# Changelog

What is new for people who use Flo, version by version. Preferences →
Changelog shows this file, and the release notes on GitHub are its latest
section, so entries are plain sentences: no commits, no file names. Every
version has a date and lists under `New`, `Improved` and `Fixed`.

## 0.0.8 - 2026-12-26

### New
- This changelog, in Preferences.
- Plugins not tried enough yet are marked Beta. Distribution packages offer only the tested ones.

### Improved
- Touchpads scroll smoothly: the content follows your fingers and slows down evenly when you lift them.
- A plugin that passes its tests becomes available without waiting for a new version of Flo.

## 0.0.7 - 2026-12-26

### New
- Preferences in one panel (Ctrl+,), with pages, search and switches.
- 29 plugins, each with its switch: cloud drives, sharing, devices, servers and file tools. Each is downloaded only when you turn it on.
- Phone transfer: send and receive files by scanning a QR code, with nothing to install on the phone.
- Share and Tools menus, with progress and Cancel.
- The file chooser creates the folder you type and saves there.
- A row of tools above the listing that hides as you scroll down.

### Improved
- Faster listings, searches and selections in large folders, and less work while idle.
- Search results keep their group headings.
- 49 languages brought up to date.

### Fixed
- A Google Drive download sync could delete local files that were not in Drive. Flo now keeps them in a folder beside it, and refuses to sync your home, system and settings folders.
- The file chooser saved in the folder on screen instead of the one typed.

## 0.0.6 - 2026-12-22

### Improved
- Flo installed from a distribution package leaves updates to the package manager.

## 0.0.5 - 2026-12-22

### New
- About Flo, in Preferences.
- Open a folder in the other pane or in a new tab from its menu, in every view.

### Fixed
- Terminal here opens Ghostty in the right folder.
- A right click in Columns no longer enters the folder.

## 0.0.4 - 2026-12-21

### New
- Flo tells you when there is a new version and updates itself with one click.

### Fixed
- Terminal here opens in the folder on screen with every supported terminal.
- Keyboard navigation in Columns and Space.

## 0.0.3 - 2026-12-18

### New
- Plugins, with the first two: Google Drive and Apple Time Capsule.
- A copy card with the progress of every file, and copies that continue where they stopped.
- Continue, when a copied file or folder already exists: only what is missing is copied.
- Servers on the local network are found by themselves.
- First version for macOS.
- Install Flo with one command.

### Improved
- Instant copies on drives that can share data between files, such as Btrfs.
- Slow and network drives no longer freeze the window.
- Smaller, lighter and faster in large folders.

### Fixed
- Copy path and Copy from the mouse menu on Wayland.

## 0.0.2 - 2026-12-03

### New
- The first version: Groups, List, Grid, Columns and Space views, tabs, two panes and the inspector.
- Search, name filters, favorites, starred items and a command palette.
- Copy, move and trash with undo, and conflicts you decide.
- Drives, phones, network locations and your tailnet in the sidebar.
- Default file manager and file chooser for other apps.
- Follows Omarchy's theme and language, live.
