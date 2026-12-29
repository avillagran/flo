# Changelog

What is new for people who use Flo, version by version. Preferences →
Changelog shows this file, and the release notes on GitHub are its latest
section, so entries are plain sentences: no commits, no file names. Every
version has a date and lists under `New`, `Improved` and `Fixed`.

## 0.0.10 - 2026-12-29

### Improved
- In Omarchy's package, the plugins offered are always the ones reviewed with it, in the same version as Flo.
- In Omarchy's package, Flo's icon follows the theme without writing anything in your Omarchy configuration.

### Fixed
- Google Drive says when two folders can't be synced both ways because their paths are too long.
- A plugin is refused when its checksum belongs to another file.

## 0.0.9 - 2026-12-26

### New
- Nextcloud, KDE Connect, Tailscale, Flux and Desktop background are no longer betas.
- OneDrive asks which drive to use when the account has several, and iCloud can send its code to your phone.
- Animated pictures stay animated when converted or resized, and videos keep every language and their subtitles.

### Improved
- Plugins say what is wrong and what to do: a missing library, a declined transfer, a protected PDF.
- Phone transfer accepts very long selections, says when some files are left out, and no longer ends in the middle of a long transfer.
- Turning a plugin off closes what it had open, and installing it again brings back its connections.
- Signing out of a cloud offers a way out when some files never reached it, and keeps them.

### Fixed
- Google Drive's first two-way sync keeps the newer version of a file that differs, and a copy of the other one. Before, the local one always won.
- Clean metadata removes the video hidden in phones' motion photos, which kept its place and date.
- Git marks never run programs of a repository that came from elsewhere, also in its submodules.
- An encrypted folder leaves no readable copies behind when it is locked.
- Tailscale sends also on computers that don't use its DNS.
- Closing a window during a phone transfer could close Flo.
- Cancel in a plugin's message, during a copy, stopped the copy instead of the plugin's work.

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
