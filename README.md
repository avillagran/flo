# Flo

**F**ile manager, **L**ight, l**O**w memory.

Flo is just a file manager made to my taste. It is an experiment in
**ultra-low resource use**, nothing more: how small and quiet a full,
everyday file manager can be. It is also where I try out my toolkit for
Omarchy apps,
[lib-fltk-omarchy](https://github.com/avillagran/lib-fltk-omarchy).
It isn't a product and doesn't try to replace anything; I use it daily,
and it is here in case it's useful to someone.

### Install

```sh
curl -fsSL https://raw.githubusercontent.com/avillagran/flo/main/install.sh | sh
```

Installs the latest verified release into `~/.local` on Linux (`x86_64` and
`aarch64`, built and attested by GitHub Actions on Ubuntu 24.04 for it and
newer distributions such as Arch) or `/Applications/Flo.app` on macOS. See
[Binaries](#binaries) for runtime dependencies and options.

![A 30 second tour of Flo in a folder of Torres del Paine photos: groups, grid with thumbnails, list, columns, the Space map going into a folder and back, and the commands palette](docs/screenshots/flo-tour.gif)

[![A 25 second video of Flo with live memory figures](docs/video/flo-poster.jpg)](docs/video/flo.mp4)

The sample photos are of Torres del Paine, Chile, from Wikimedia Commons
(CC0, CC BY and CC BY-SA); authors and licenses in
[docs/video/CREDITS.md](docs/video/CREDITS.md).

| | |
|---|---|
| ![Grid with thumbnails](docs/screenshots/grid.png) | ![Space map](docs/screenshots/space.png) |
| ![Dual pane](docs/screenshots/dual.png) | ![Commands palette](docs/screenshots/commands.png) |
| ![Preferences](docs/screenshots/preferences.png) | ![The app icon in six Omarchy themes](docs/screenshots/omarchy-icons.png) |

### What "low" means here

Measured on **v0.0.3** (2026-12-18, Release build, static FLTK 1.4.5), PSS
from `/proc/PID/smaps_rollup` and cgroup v2 peak accounting:

| Where | PSS |
|---|---|
| Private Xvfb, 1× screen, X11: Home / 50 photos / 20k files | ~10.8–11.6 MiB |
| Live Hyprland Wayland (x86_64, 1×): 50 files / 2k cold media / 100k files | 18.2 / 24.6 / 34.1 MiB (0 MiB GPU/VRAM) |
| Live Hyprland Wayland (Apple Silicon M2, 2× Retina, 16 KiB pages): 50 / 2k / 100k | 41.1 / 45.6 / 52.7 MiB (0 MiB GPU/DRM) |
| 1,000,000-file search index (full in-memory index, all 3 hosts) | 24.2–25.0 MiB |
| CPU while idle | ~0.1 % (0.04 s in 30 s) |
| Binaries (stripped, x86_64 / aarch64) | 2.59 MB + 76 KB / 2.90 MB + 128 KB |

At 2× scale on Apple Silicon, most of the Wayland figure is the window
surface itself: each 1100×760 window buffer is about 13 MiB at 2× scale, and
16 KiB pages round allocations up. More detail in
[File Manager Benchmark](#file-manager-benchmark) and [Memory](#memory).

## File Manager Benchmark

![File Manager Benchmark — Flo 0.0.3 vs Linux File Managers](docs/benchmarks/filemanager-benchmark.png)

Direct live measurements compare **Flo 0.0.3**, **Folio 0.8.4/0.8.7**
(Omarchy's built-in Qt Quick file manager), **Nautilus 51.2** (GNOME Files),
and **Flea 0.5.2** on **13 real machines** (`NODE` x86_64 + 12 distinct Apple
Silicon models in Omarchy Mac Lab, from M1 to M4 Max and MacBook Neo) in live
Hyprland Wayland sessions, using isolated `HOME`/`XDG_*` profiles, systemd
cgroup v2 accounting, 3 interleaved fresh runs per workload (median reported),
and GPU/DRM tracking (`nvidia-smi` on NODE, `/proc/<pid>/fdinfo` DRM
allocations on Asahi). Flo ranks **#1 across all 9 Linux file managers and 5
1M-file search engines** plotted above, leading every core metric on all 13
machines.

| Host (Arch · RAM · FS) | 100k Window: Flo / Flea / Folio / Nautilus (ms) | 100k RAM (PSS+GPU): Flo / Flea / Folio / Nautilus (MiB) | 2k Media Window: Flo / Flea / Folio / Nautilus (ms) | 1M Search (Flo): First / Full / Hot / PSS |
|---|---:|---:|---:|---:|
| **NODE** (Ryzen 9 5900X · 32G · ext4 · 1×) | **74.6** / 390.0 / 500.4 / 769.0 | **34.1** / 186.8 / 400.0 / 390.0 | **69.1** / 361.3 / 564.3 / 950.6 | **11.4 ms** / **45.3 ms** / **0.27 ms** / **24.2 MiB** |
| **M1 MBP 13"** (8c · 16G · btrfs · 2×) | **81.7** / 144.0 / 156.6 / 198.4 | **44.1** / 158.1 / 396.1 / 369.4 | **93.5** / 131.8 / 144.2 / 203.1 | **15.9 ms** / **23.2 ms** / **0.18 ms** / **24.8 MiB** |
| **M1 Pro 14"** (10c · 16G · btrfs · 2×) | **59.9** / 115.4 / 139.8 / 206.3 | **54.4** / 181.9 / 431.1 / 438.8 | **64.4** / 121.9 / 137.8 / 201.8 | **10.3 ms** / **24.9 ms** / **0.14 ms** / **24.6 MiB** |
| **M2 Air 15"** (8c · 8G · btrfs · 2×) | **84.1** / 132.9 / 135.6 / 189.3 | **52.7** / 157.9 / 312.0 / 368.0 | **110.3** / 127.4 / 131.1 / 193.9 | **18.8 ms** / **21.4 ms** / **0.07 ms** / **25.0 MiB** |
| **M2 MBP 13"** (8c · 16G · btrfs · 2×) | **62.6** / 129.5 / 136.9 / 196.0 | **44.5** / 160.8 / 387.3 / 375.8 | **71.8** / 158.1 / 133.6 / 203.4 | **8.2 ms** / **21.6 ms** / **0.13 ms** / **24.8 MiB** |
| **M2 Pro 14"** (10c · 16G · btrfs · 2×) | **72.5** / 137.6 / 159.4 / 233.7 | **54.6** / 187.6 / 439.1 / 455.8 | **104.3** / 168.1 / 148.6 / 235.0 | **15.9 ms** / **34.2 ms** / **0.26 ms** / **24.7 MiB** |
| **M2 Max 16"** (12c · 32G · btrfs · 2×) | **65.8** / 112.7 / 160.7 / 219.7 | **64.5** / 211.2 / 518.5 / 540.0 | **68.0** / 188.6 / 144.9 / 212.6 | **11.9 ms** / **25.2 ms** / **0.13 ms** / **24.5 MiB** |
| **M3 Air 13"** (8c · 16G · btrfs · 2×) | **62.8** / 128.1 / 146.2 / 252.4 | **45.2** / 142.2 / 376.5 / 339.3 | **63.0** / 149.6 / 138.6 / 234.0 | **9.4 ms** / **20.5 ms** / **0.11 ms** / **24.9 MiB** |
| **M3 Pro 14"** (12c · 18G · btrfs · 2×) | **52.6** / 117.8 / 144.6 / 221.7 | **54.8** / 175.2 / 514.7 / 405.6 | **90.2** / 104.0 / 129.6 / 226.1 | **8.0 ms** / **21.4 ms** / **0.12 ms** / **24.8 MiB** |
| **M4 MBP 14"** (10c · 16G · btrfs · 2×) | **68.0** / 138.7 / 200.1 / 237.3 | **54.7** / 448.2 / 840.7 / 903.2 | **74.7** / 163.4 / 193.2 / 242.4 | **11.6 ms** / **23.1 ms** / **0.11 ms** / **24.7 MiB** |
| **M4 Pro 16"** (14c · 48G · btrfs · 2×) | **51.6** / 109.2 / 119.6 / 175.5 | **64.0** / 233.4 / 331.1 / 455.4 | **37.4** / 93.2 / 99.3 / 172.8 | **8.0 ms** / **18.6 ms** / **0.09 ms** / **24.6 MiB** |
| **M4 Max 16"** (14c · 36G · btrfs · 2×) | **41.3** / 128.4 / 94.2 / 162.2 | **83.1** / 300.7 / 598.5 / 463.0 | **37.7** / 102.6 / 93.6 / 164.3 | **9.6 ms** / **19.3 ms** / **0.08 ms** / **24.5 MiB** |
| **MacBook Neo** (A18 Pro · 6c · 8G · btrfs · 2×) | **70.4** / 155.1 / 204.2 / 213.0 | **41.6** / 232.0 / 431.3 / 341.5 | **78.7** / 180.8 / 191.7 / 191.2 | **21.9 ms** / **37.6 ms** / **0.09 ms** / **24.9 MiB** |

*Notes:* Even excluding GPU/DRM memory completely, Flo uses less CPU process PSS than every other tested file manager on **13/13 machines** (`34.1–83.1 MiB` vs Flea `80.8–154.8`, Folio `219.8–367.0`, Nautilus `230.6–368.0 MiB` on 100k files). Flo allocates **0.0 MiB GPU/DRM** memory through CPU Cairo/Wayland surfaces; GPU-composited file managers allocate `21–36 MiB` VRAM on NODE and `59–666 MiB` unified DRM memory on Asahi Apple Silicon. On NODE with `plocate`, Flo's trigram literal search returns in **4.4 ms**; streaming walk without an index uses **2.0–2.7 MiB PSS**. Dashed reference lines in the chart (`Dolphin`, `Nemo`, `PCManFM`, `Strata`, `Thunar`, `nd`, `fff`, `FSearch`, and the 2-CPU 1M baseline) come from the published 2026-12-18 Linux file manager benchmark report (`docs/bench/0.5.2-20261218.md`).

Flo started as the C++ successor of **Files**
([avillagran/files-rust](https://github.com/avillagran/files-rust)), the
Rust file manager for Omarchy, and keeps Files' identity: its window
(header with path chips and compact view buttons, tab strip, 52 px rail,
inspector, status bar), its views (Groups, List, Grid, Columns and the Space
treemap), its keys and its wording. Flo rebuilds it in plain C++17 on
[FLTK](https://www.fltk.org) 1.4 to start fast, stay small and build in
seconds.

![Files (left) and Flo (right) in the same folder](docs/screenshots/files-vs-flo/groups.png)

## From Rust to C++

Files proved that a full file manager fits in about 19 MiB, but each Rust
project carried gigabytes of build output and long release builds. Flo
keeps the app and drops the weight: CMake, a build folder of a few
megabytes, FLTK linked statically.

Its toolkit moved the same way:
[avillagran/lib-fltk-omarchy](https://github.com/avillagran/lib-fltk-omarchy)
(C++), from
[lib-fltk-omarchy-rust](https://github.com/avillagran/lib-fltk-omarchy-rust),
whose look (Files' look) it carries.

For desktop standards and plumbing (the freedesktop thumbnail cache and
trash, GTK bookmarks, Recents, `org.freedesktop.FileManager1`, GVfs/SFTP and
the tailnet, MTP) Flo follows Omarchy's
[Folio](https://github.com/omacom/folio). One deliberate exception: the
**icons** follow Folio's line (its line glyphs, flat folder and per-type
icons, through the toolkit's Folio icon style; MIT, Copyright (c) 2026
David Heinemeier Hansson). Layout, keys and wording stay Files'.

## Status

Usable, with Files' everyday features; see
[docs/FILES-PARITY.md](docs/FILES-PARITY.md) for what is done, what comes
next and what is left out of this phase.

- **Window** (`src/ui/`, on the
  [lib-fltk-omarchy](https://github.com/avillagran/lib-fltk-omarchy)
  toolkit): Files' header (back/forward/up, path chips, Search, Edit path,
  Groups, List, Grid, Space, Columns, Inspector, Actions, Preferences; a
  label on hover, the shortcut after a rest), tabs (Ctrl+T, Ctrl+W,
  Ctrl+Shift+T, Ctrl+Tab), the expandable rail (Files' places and
  bookmarks, reordered by dragging, Recents, drives with eject, the
  Network section with "Connect…", connected locations and tailnet
  machines, the trash), the views
  (Ctrl+1 Groups, 2 List, 3 Columns, 4 Space, 5 Grid), the inspector
  (Ctrl+Alt+I) with automatic folder sizes (Ctrl+Space recalculates), the
  status bar with live PSS, type-to-filter (`*.pdf`, `ext:md`, `type:dir`,
  `!draft`), the omnibar (Ctrl+L: a path, `>command` or `:place`), the
  commands palette (Ctrl+Shift+P), recursive search (Ctrl+Shift+F), the dual
  pane (F9, F5/F6 to the other pane), the Actions menu (F10), the
  Preferences panel (Ctrl+,), the context menu, Insert / Ctrl+I / Ctrl+Shift+A
  selection tools, F2 rename, F7 new folder, Ctrl+N new file, drag and
  drop (files dragged out reach other apps as `text/uri-list`), the SFTP password prompt, file operations with progress, conflict
  prompts and undo, and F1 for every shortcut. The live Omarchy theme and
  font apply throughout; the icons are Folio's line icons. Flo's own app
  icon follows the theme too, with templates for Omarchy's Papercraft and
  Arcade icon sets. The package installs them beside Omarchy's own, and Flo
  writes nothing in your Omarchy configuration; installed any other way, Flo
  keeps them in `~/.config/omarchy/icons`, where a template without its
  `flo-icon` line is yours and stays.
- **Narrow windows**: the header's buttons fold by priority into one
  button that drops the rest down as a column (hover, click or Actions
  → View → Change view), the path chips always show the current folder,
  and the status bar gives way by priority without overlapping
  ([screenshots](docs/screenshots/narrow/)).
- **Preferences** (Ctrl+,): one panel with its pages on the left (View,
  Appearance, Shortcuts, Plugins, System, About), a search over every
  setting and switches that apply at once; the commands palette runs the
  same settings. See [docs/SETTINGS.md](docs/SETTINGS.md).
- **Connect to server** ("Connect…" in the rail): servers found on the
  network (GVfs, Avahi, smbclient, whichever are installed; no root),
  recent servers and an address field, mounted through GVfs.
- **Text previews**: text and code files show their first lines on a small
  page in the thumbnail slot (List, Grid, inspector).
- **File chooser for other programs**: `flo --portal` is an
  xdg-desktop-portal FileChooser backend (Open, Save, Save several), set up
  at user level from Preferences → System. A folder typed in
  the path that isn't there is offered to be created, and saved into; see
  [docs/PORTAL.md](docs/PORTAL.md).
- **Default applications** (Preferences → System): use Flo as the default file
  manager and as the file chooser, each confirmed and reversible.
- **Preview** (Space) runs as its own process, `flo preview PATH`, so
  decoding a large picture never grows the main window.
- **flo-core** (`src/core/`, no FLTK): folder listing off the UI thread
  with natural order, live reload, Files' name filter, folder sizes without
  following links, search (plocate, then a live walk), the shared
  freedesktop thumbnail cache with separate, resource-limited `flo-thumbnailer` workers, file
  operations that never overwrite (copy, move, paste, duplicate, rename, new
  folder, compress, extract) with undo and redo, the freedesktop trash,
  GNOME/KDE clipboard formats, places (Home and the XDG folders, GTK bookmarks,
  Recents, drives), tailnet machines over SFTP, Dropbox status,
  `org.freedesktop.FileManager1`, and settings.
- **CLI** for scripts and agents, no display needed:
  `flo list|info|thumbnail|trash|restore [--json] PATH`.

See [docs/CORE.md](docs/CORE.md), [docs/THUMBNAILS.md](docs/THUMBNAILS.md)
and [docs/FILES-PARITY.md](docs/FILES-PARITY.md).

Files (left) and Flo (right), from
[docs/screenshots/files-vs-flo/](docs/screenshots/files-vs-flo/):

| | |
|---|---|
| List | ![List](docs/screenshots/files-vs-flo/list.png) |
| Grid | ![Grid](docs/screenshots/files-vs-flo/grid.png) |
| Columns | ![Columns](docs/screenshots/files-vs-flo/columns.png) |
| Space | ![Space](docs/screenshots/files-vs-flo/space.png) |
| Dual pane (F9) | ![Dual pane](docs/screenshots/files-vs-flo/dual.png) |
| Actions (F10) | ![Actions](docs/screenshots/files-vs-flo/actions.png) |
| Rail | ![Rail](docs/screenshots/files-vs-flo/rail.png) |

More of Flo alone in [docs/screenshots/](docs/screenshots/): drives and
network, the SFTP prompt, rename, conflict, trash, undo, empty folder,
shortcuts and the preview; the narrow header at 420, 800 and 1900 px
(`narrow/`), the Connect dialog, Default applications with "Use Flo for
everything" (`preferences-defaults.png`), a filter with no matches and the
same glob searched in the subfolders (`filter-no-matches.png`,
`search-glob.png`), the file chooser (`picker-open.png`, `picker-save.png`),
Folio's icons before and after (`folio-icons/`), and Flo's app icon in six
Omarchy themes, Papercraft and Arcade (`omarchy-icons.png`).

## Memory

PSS and RSS from `/proc/PID/smaps_rollup` (`tools/measure-mem.sh`), release
build, FLTK linked statically, in a private Xvfb (1100x700 window, X11
backend, no session bus), Tokyo Night, with the fixture home of
`tools/gui-session.sh` (a folder of 50 photos, 1600x1200 JPEG). Measured
2026-11-11 before (5b0724c, the Folio-look window) and after the Files
look, in the same session:

| State | before | after |
|---|---|---|
| Home folder, idle | 13.5 MiB | 14.6 MiB |
| Photo folder, first screen of thumbnails (Groups after; grid before) | 15.8 MiB | 15.0 MiB |
| Same folder in the Grid view | — | 16.3 MiB |
| After the Grid and 30 s idle in Groups | — | 16.6 MiB |

Files itself, in the same states and session, shows 19 to 22 MiB in its
own PSS footer. The new window costs about 1 MiB at rest (the tab strip,
rail, inspector, status bar and the folder-size worker) and nothing in a
folder of photos, where the 38 px rows draw smaller thumbnails than the
old grid. Text uses one face of the Nerd Font: a second (bold) face would
add about 0.5 MiB. Scaled thumbnails are capped at 4 MiB (about 115
tiles), so a bigger folder of photos doesn't grow past that.

Reported separately (child processes, gone when idle):

| Process | PSS | RSS |
|---|---|---|
| `flo-thumbnailer` worker, while making thumbnails (up to 4; exit after 20 s idle) | ~1.0 MiB each | ~7.7 MiB each |
| `flo preview` showing a 1600x1200 photo (exits when closed) | 23.7 MiB | 40.5 MiB |

For reference: a bare FLTK window is about 9 MiB.

### Size, PSS and large-folder pass (vs. v0.0.2)

Measured 2026-12-04 on the same x86_64 machine (Release build, static FLTK
1.4.5, private Xvfb 1440×900 via `tools/gui-session.sh`, plus a synthetic
20,000-file folder), comparing v0.0.2 (`ccf2a4b`) against the current build:

| Metric | v0.0.2 (`ccf2a4b`) | Now | Change |
|---|---:|---:|---:|
| `flo` binary (stripped) | 7.0 MB | 2.8 MB | −60% |
| `flo` `.text` / `.rodata` | 4.11 MiB / 2.04 MiB | 1.72 MiB / 0.57 MiB | −58% / −72% |
| `flo-thumbnailer` binary (stripped) | 260 KB | 64 KB | −75% |
| Direct shared libraries (`DT_NEEDED`) | 34 (11 unused) | 23 (0 unused) | −11 libs |
| Home idle PSS (initial / after trim) | 13.5 MiB / 12.8 MiB | 11.4 MiB / 11.1 MiB | −16% / −13% |
| `flo` binary pages in RAM (Home idle) | 4.63 MiB | 2.38 MiB | −49% |
| 50-photo folder PSS (Groups / Grid) | 13.5 MiB / 13.6 MiB | 11.5 MiB / 11.6 MiB | −15% |
| 20,000-file folder PSS (GUI, after 2.5 s) | 13.5 MiB | 10.8 MiB | −20% |
| `sizeof(flo::Entry)` | 104 B | 80 B | −23% |
| `sort_entries(kind)` on 20k files | 20.5 ms | 8.1 ms | 2.5× faster |
| `NameFilter` on 20k files (`item_12*.jpg` / `1234` / `ext:jpg,png`) | 1.05 / 1.37 / 0.91 ms | 0.42 / 0.24 / 0.26 ms | 2.5–5.7× faster |

What drove the numbers down:

- **Compressed i18n catalogs**: all 50 translation JSONs are minified and
  compressed at build time with `zlib` level 9 against a shared English-key
  dictionary (1.92 MiB → 422 KiB in `.rodata`); only English and the active
  language are decompressed on demand.
- **Smaller code and clean links**: `-Os` + `-flto=auto`,
  `-ffunction-sections -fdata-sections -Wl,--gc-sections`,
  `-fno-exceptions -fno-asynchronous-unwind-tables` (with hot listing,
  sorting, filtering and thumbnail loops kept at `-O2`), and
  `-Wl,--as-needed`, which drops unused direct dependencies (`libEGL`,
  `libwayland-egl`, `libGLdispatch`, `libSM`, `libICE`, `libXft`,
  `libpangoxft`, etc.).
- **Allocator and cache bounds**: `M_ARENA_MAX=2` and
  `M_TRIM_THRESHOLD=64 KiB` alongside `M_MMAP_THRESHOLD=64 KiB`, deferred
  initial network polling so startup paints first, startup `trim_soon()`,
  and bounded thumbnail metadata maps.
- **Large-folder fast paths**: an 8-byte `CompactString` for symlink
  targets, a thread-local MIME extension cache, zero-allocation kind
  sorting and name filtering on `std::string_view`, move-only listing
  delivery, and O(N) 4-bucket age grouping in Groups view with a single
  `day_midnight()` call instead of sorting with `localtime_r`/`mktime` per
  comparison.

The tour and the video come from `tools/demo-video.sh COLORS_TOML`: the same
private Xvfb session, recorded with ffmpeg while it samples Flo's PSS every
200 ms into `mem.tsv`. On a real Omarchy desktop at 2× scale (Wayland,
aarch64 with 16 KiB pages) Flo measures about 46 MiB PSS, of which about
24 MiB is anonymous memory, mostly the window buffers at that scale.

## Binaries

Install the latest release (`x86_64` or `aarch64`, built and attested by
GitHub Actions on Ubuntu 24.04 for it and newer distributions such as
Arch):

```sh
curl -fsSL https://raw.githubusercontent.com/avillagran/flo/main/install.sh | sh
```

The script picks your architecture, verifies the `.sha256` checksum (and
GitHub build provenance when `gh` is logged in) and installs into
`~/.local` (override with `FLO_PREFIX`, or pass a tag like `v0.0.3`).

Runtime libraries: GLib, cairo, pango, fontconfig, libdecor, Wayland,
libxkbcommon, X11 (`Xinerama`, `Xcursor`, `Xfixes`), libpng, libjpeg-turbo
and zlib; `bsdtar` for compress and extract. Then Preferences →
System → "Use Flo for everything" makes it the file manager,
the file chooser and, on Omarchy, what Super+Shift+F opens.

### Uninstalling

Before uninstalling Flo, revert any opt-in desktop defaults from
**Preferences → System** by switching off *Use Flo as the default file
manager*, *Use Flo as the file chooser* and *Open Flo with Super+Shift+F*;
each puts back what it replaced.

- **Package install:** remove the package with `pacman -R flo`.
- **Script install (`install.sh`):** remove `~/.local/bin/flo`,
  `~/.local/bin/flo-thumbnailer`, `~/.local/share/applications/flo.desktop`,
  `~/.local/share/icons/hicolor/scalable/apps/flo.svg`,
  `~/.local/share/xdg-desktop-portal/portals/flo.portal`, and
  `~/.local/share/dbus-1/services/org.freedesktop.impl.portal.desktop.flo.service`.
- **User files left behind:** Omarchy icon templates, which only a Flo
  that isn't the package writes
  (`~/.config/omarchy/icons/{papercraft,arcade}/flo.svg.tpl`), optional plugins (`~/.local/share/flo/plugins`), settings
  (`~/.config/flo`), and cached thumbnails/state (`~/.local/state/flo`) are
  not removed automatically and can be deleted manually if no longer needed.
  If you migrate from `install.sh` to the system package, remove the
  `~/.local/bin/flo*` binaries and user-level portal/D-Bus files so they do
  not shadow `/usr/bin/flo`.


## Plugins

Optional integrations live outside the `flo` binary and are downloaded on
demand from GitHub Releases (with SHA-256 verification) by turning them on in
**Preferences → Plugins**, or with the CLI:

- **Cloud drives** as folders: Google Drive, Dropbox, OneDrive, iCloud Drive,
  Nextcloud, Box, pCloud, MEGA, Proton Drive, S3 & Backblaze B2, any WebDAV,
  SFTP or rclone remote, and encrypted folders.
- **Share** with progress and Cancel: any phone by QR code, LocalSend,
  Taildrop, AirDrop, Flux, KDE Connect.
- **Devices and servers**: Syncthing, SSH servers, Apple Time Capsule.
- **File tools**: convert pictures, video and sound; PDFs; clean metadata;
  checksums; Git marks and links; duplicates; torrent contents; desktop
  background.

Turning one off disconnects it and stops its timer; its setup stays. What
each one needs, which are experimental and how to write one:
[docs/PLUGINS.md](docs/PLUGINS.md). The ones tagged **Beta** have not been
tried with real accounts or devices yet; distribution packages leave them out
until they have.

```sh
flo plugin list
flo plugin install gdrive
flo plugin remove <id>
```

## Building

Requires CMake 3.19+, a C++17 compiler, GLib/GIO, libpng and libjpeg-turbo,
plus `bsdtar` (libarchive) at runtime for compress and extract. FLTK 1.4 is
a build-time dependency only: the `flo` binary links `libfltk.a` statically
by default, so the fltk package isn't needed at runtime
(`-DFLO_SHARED_FLTK=ON` links the shared library instead). Distribution
packages pass `-DFLO_SELF_UPDATE=OFF` to compile out automatic GitHub
update checks and in-app self-update when the package manager owns updates,
and to offer only the plugins that are out of beta (`-DFLO_BETA_PLUGINS`).

```sh
git submodule update --init
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

To install as a package, `cd packaging && makepkg -si` (desktop entry for
`inode/directory`, icon, `flo` and `flo-thumbnailer`, and the file chooser's
`flo.portal` and D-Bus service, used only when a portals.conf names Flo or
uses `*`; see [docs/PORTAL.md](docs/PORTAL.md)). The package builds
cleanly with `BUILDDIR`, `PKGDEST` and `SRCDEST` pointing into `build/`
(checked 2026-11-11: a 1.5 MiB `flo-0.1.0-1-x86_64.pkg.tar.zst` with all
translations, FLTK
linked statically, every library the binaries load covered by `depends`).

### Checking the window

`tools/gui-session.sh start` runs Flo in a private Xvfb inside bubblewrap
with fixture data (a home with 50 photos) and prints the run directory;
`tools/xdrive.py` sends keys and clicks and takes screenshots there, and
`tools/gui-session.sh stop RUN_DIR` stops it. Nothing touches your home.
`FLO_SESSION_SETUP=tools/session-fixtures.sh` adds a removable drive, an
SFTP stand-in, fake `tailscale`/`dropbox-cli`/`localsend` that only log,
and private applications; `FLO_SESSION_BUS=1` gives the session a private
D-Bus for `org.freedesktop.FileManager1`. `FLO_SESSION_APP` runs another
binary in the same kind of session (Files, for comparisons) and
`FLO_SESSION_THEME` copies an Omarchy `colors.toml` in.
`tools/side-by-side.sh FILES_BINARY COLORS_TOML` takes the Files/Flo pairs
in `docs/screenshots/files-vs-flo/`, `tools/flo-shots.sh COLORS_TOML` the
rest; `tools/narrow-shots.sh` the narrow header, `tools/feature-shots.sh`
the Connect dialog, Default applications and the icons, and
`tools/portal-check.sh` checks the file chooser end to end against the
system's xdg-desktop-portal in a private bus.

Tests run in a fresh private directory under `build/test-runs/` with their
own `HOME`, `TMPDIR` and XDG directories; they never touch your files.

## License

MIT. See [LICENSE](LICENSE). The icons come from the toolkit: Folio's
line icons (MIT, Copyright (c) 2026 David Heinemeier Hansson) and Lucide
(ISC); their notices are in the toolkit's `third_party/`.
