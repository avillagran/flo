# Plugins

Flo's plugins are separate programs, downloaded when they are turned on in
**Preferences → Plugins** (or with `flo plugin install <id>`). None is part
of the `flo` binary, and a plugin that is off or not installed costs nothing:
menus read manifests, never start a program.

## The catalog

| Plugin | What it does | Needs |
|---|---|---|
| Google Drive, Dropbox, OneDrive, Box, pCloud | the account as a folder, signed in through the browser; copy a public link | rclone 1.70 or newer (downloaded when missing), FUSE 3 |
| Nextcloud | the same, through the server's own sign-in page or an app password | rclone, FUSE 3 |
| iCloud Drive *(experimental)* | the drive as a folder; Apple asks for the code again about every 30 days, and Advanced Data Protection must be off | rclone, FUSE 3 |
| MEGA *(experimental)* | the drive as a folder | rclone, FUSE 3 |
| Proton Drive *(experimental)* | the drive as a folder, read only | rclone, FUSE 3 |
| S3 & Backblaze B2 | buckets of Amazon S3, B2, R2, MinIO and others | rclone, FUSE 3 |
| Other clouds and servers | WebDAV, SFTP and every remote already set up in rclone | rclone, FUSE 3 |
| Encrypted folders | folders whose files and names are encrypted (rclone's `crypt` format), on a disk or in a cloud | rclone, FUSE 3 |
| Phone transfer | send and receive with any phone through a QR code | nothing |
| LocalSend | send to a chosen device, with progress and Cancel | localsend-cli (downloaded when missing) |
| Tailscale | Taildrop to your machines, whole folders too | Tailscale |
| AirDrop *(experimental)* | send to Apple devices | Omdrop and a Wi-Fi card it can drive |
| Flux | send to phones paired with Flux | Flux |
| KDE Connect | send to paired phones | KDE Connect |
| Syncthing | its folders in the sidebar, their state, their conflicts | Syncthing |
| SSH servers | the hosts of `~/.ssh/config` and of the network, as SFTP folders | GVfs |
| Apple Time Capsule | old SMB1 disks as folders | FUSE 3 |
| Convert | pictures, video and sound to other formats; resize, rotate | ImageMagick, ffmpeg |
| PDF tools | join, split, extract, shrink, make from pictures | qpdf, Ghostscript, ImageMagick |
| Clean metadata | copies without place, camera, author or dates; pictures keep every pixel | ffmpeg for video, qpdf for PDFs |
| Checksums | show, compare with a given one, check a `SHA256SUMS` | nothing |
| Git | marks changed files, a repository's state, web links | git |
| Find duplicates | files with the same contents; it deletes nothing | nothing |
| Torrent preview | what a `.torrent` holds, also with Space | nothing |
| Desktop background | a picture or video as Omarchy's background | Omarchy |

The Python ones need `python3`. LocalSend and Tailscale also work without
their plugin when the app is on the computer, in the simpler way Flo always
had; the plugin takes that place once installed.

Tools that make a file always make a new one beside the original and never
replace anything. Passwords are kept only where a service leaves no other
way, in files only the user can read, and never travel in a command line.

### Checked, and not checked

`ctest` runs every plugin: the file tools with the real programs, the cloud
engine with the real rclone and real FUSE mounts against servers of its own,
the others against stand-ins that answer like the real programs. Real
accounts of each cloud, a real iPhone, Flux, KDE Connect and Syncthing, and
the new plugins on macOS, have not been tried from here.

Memory (PSS in a private X session, idle in the home folder, 2026-12-26):
9.6 MiB with no plugins and 11.7 MiB with the 27 Python ones installed. Plugins only
run while they do something.

## Installing, updating, removing

- Archives come from the GitHub release of Flo's own version, and are
  installed only if their SHA-256 matches and they hold no links or paths
  that leave their folder.
- With automatic updates on, installed plugins are brought to Flo's version
  shortly after it starts; their setup is kept. The plugin's page has an
  Update button otherwise.
- What was connected when the computer was turned off is connected again
  when Flo starts (`resume`).
- Turning a plugin off, or removing it, disconnects it first. If files are
  still uploading it says so and stays on.

`FLO_PLUGIN_BASE_URL` (also `file://`) and `FLO_PLUGIN_REPO` point to another
source, for tests and mirrors.

## Writing one

A plugin is a folder with a `manifest.json` and a program. The program is
run as `<entry> <command> [id]`; requests are one line of JSON on stdin and
answers are JSON on stdout, so nothing private is in a command line.

```json
{
  "id": "demo", "name": "Demo", "description": "One sentence.",
  "version": "1.0", "entry": "flo-plugin-demo", "icon": "zap",
  "group": "cloud|share|device|tool", "arch": "any|native", "os": "linux",
  "mounts": true, "resume": true,
  "emblems": {"ancestor": ".git"}, "preview": ["torrent"],
  "sessions": [], "tools": []
}
```

| Command | Answer |
|---|---|
| `status [--mounts-only]` | `summary`, `dependency_missing`, `mounts`, `items`, `actions` |
| `action <id>` | `ok`, `message`, `error`, `open_path`, or `next`: a second form to ask at once |
| `enable`, `disable`, `cleanup`, `resume` | `ok`, `error`; `disable` refuses, with the reason, when it can't stop now |
| `targets <tool>` | `targets` (`id`, `label`, `detail`), `empty`: what to do when there is none |
| `run <tool>` | events, one a line (below) |
| `emblems` | `emblems`: name → `modified`, `added`, `new`, `conflict`, `ignored` |
| `preview` | `text` |
| `session <id>` | the interactive protocol of Phone transfer |

A **tool** is something done to files, in the Share or the Tools menu. Its
declaration says when it is offered (`types`, `min`, `max`, `folder`,
`ancestor`, `inside_mount`) and what is asked first: a fixed list
(`choices`), a target found at that moment (`pick`), or a form (`message`,
`fields`). The full list is at the top of `src/core/plugin_tools.h`.

`run` gets `{"paths", "folder", "target", "fields"}` and prints:

```json
{"event": "progress", "text": "Sending…", "fraction": 0.4}
{"event": "done", "message": "Sent", "select": "/new/file", "copy": "text", "report": {"title": "", "text": ""}}
{"event": "error", "error": "Why, in a sentence."}
```

When the user cancels, or Flo ends, stdin gets `{"cmd":"stop"}` and closes;
after three seconds the plugin is ended by force.

`plugins/common/floplug.py` has all of this for Python (children that end
with the plugin, files that never replace another, pinned downloads), and
`plugins/common/rclonekit.py` what the clouds share. One program,
`plugins/cloud/flo-cloud`, serves every cloud; `plugins/cloud/providers/`
has a manifest for each. A new plugin goes in `cmake/plugin_catalog.cmake`,
from which Flo's own list is generated; `tools/package-plugins.py VERSION
OUTDIR` packs the Python ones, and `tools/i18n-extract.py` collects their
strings.
