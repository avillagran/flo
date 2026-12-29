# Plugins

Flo's plugins are separate programs, downloaded when they are turned on in
**Preferences → Plugins** (or with `flo plugin install <id>`). None is part
of the `flo` binary, and a plugin that is off or not installed costs nothing:
menus read manifests, never start a program.

## The catalog

| Plugin | What it does | Needs |
|---|---|---|
| Google Drive, Dropbox, OneDrive, Box, pCloud | the account as a folder, signed in through the browser; copy a public link | rclone 1.75.2 or newer (downloaded when missing), FUSE 3 |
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
| Apple Time Capsule | old SMB1 disks as folders | FUSE 3, libsmbclient |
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
way, in files only the user can read, and never travel in a command line
(Google Drive's optional OAuth client, which is not a password, does while
rclone signs in).

### Tested, and beta

A plugin is a beta until its author's own accounts or devices have used it.
Flo's own builds (from git, and the GitHub releases) offer the betas with a
**Beta** tag. Distribution packages offer only the tested ones: they build
with `-DFLO_SELF_UPDATE=OFF`, which also sets `-DFLO_BETA_PLUGINS=OFF` and
`-DFLO_LIVE_PLUGINS=OFF`. A beta installed before stays, with its tag, and
isn't updated from there.

In a distribution package the plugins are the ones it was reviewed with: the
tested ones of the release it was built from. The list described below can
only take a plugin out, or make it a beta again. It never adds one, takes one
out of beta or changes its texts, and only plugins of the package's own
version are installed. So a plugin that leaves beta reaches the packages with
the next version of Flo. A plugin taken out can't be installed any more;
copies already installed stay. An archive the user has on disk
(`flo plugin install ./file.tar.gz`) is theirs to install, as before.

Which ones are tested comes from `plugins/catalog.json` on the `main` branch.
Flo reads it when **Preferences → Plugins** opens and on `flo plugin list` and
`install`, at most once an hour, never in the background; without a network
the last copy (`~/.cache/flo/plugins.json`) or the built-in list serves. So
taking a plugin out of beta for Flo's own builds needs a commit, not a release:

```sh
tools/plugin-catalog.py tested dropbox         # since this version
tools/plugin-catalog.py tested dropbox 0.0.9   # since the version that fixed it
tools/plugin-catalog.py beta dropbox           # back to beta
git commit -am "Dropbox plugin: tested" && git push
```

`"tested"` in the manifest is the first version of Flo it counts for; older
ones keep it as a beta. A plugin taken out of the catalog is withdrawn, and
one added to it shows in Flo's own builds made before it. `ctest` checks that
`catalog.json` matches the manifests; run the script after changing one, or
after changing Flo's version.

### Checked, and not checked

`ctest` runs every plugin but Time Capsule: the file tools with the real
programs, the cloud engine with the real rclone and real FUSE mounts against
servers of its own, the others against stand-ins that answer like the real
programs.

By hand, in the 0.0.8 release on an Asahi MacBook (2026-12-26): every file
tool; encrypted folders; S3, WebDAV and SFTP against local rclone servers; SSH
servers through GVfs; Syncthing 2.2 between two instances; LocalSend to two
other computers, accepted, declined and cancelled; Desktop background with
pictures on two Omarchy computers.

With the 0.0.9 code, against the real programs on an x86-64 computer:

- Nextcloud 35.0.4: sign-in through the browser and with a password, odd
  names, equal bytes on the server, public links, off and on, sign-out.
- KDE Connect 26.12, two paired computers.
- Tailscale 1.106 with a headscale of its own: files, a 300 MB one, a folder.
  Without Tailscale's DNS every send failed before 0.0.9.
- Flux, two paired `fluxd`: files, a folder, and one that was offline and
  got them on its return.
- The first use of a computer without rclone, which downloads it.

Some plugins that were tested before count as tested since 0.0.9 because of
what that version corrects: Google Drive (the first two-way sync kept the
older of two different files), Git (a repository from elsewhere could still
run its programs), Clean metadata (the video inside a phone's motion photo
kept its place and date), Encrypted folders (readable copies stayed in the
cache after locking), LocalSend and Other clouds and servers.

Not tried from here, so still betas: real accounts of Dropbox, OneDrive,
iCloud, Box, pCloud, MEGA and Proton Drive, and AirDrop with a real iPhone.
The new plugins haven't been tried on macOS.

Memory (PSS in a private X session, idle in the home folder, 2026-12-26):
9.6 MiB with no plugins and 11.7 MiB with the 27 Python ones installed. Plugins only
run while they do something.

## Installing, updating, removing

- Archives come from the GitHub release of Flo's own version, and are
  installed only if the checksum is of that archive and matches, and they
  hold no links or paths that leave their folder. A published release can't
  be changed.
- With automatic updates on, installed plugins are brought to Flo's version
  shortly after it starts; their setup is kept. Otherwise, and always in
  distribution packages, the plugin's page has an Update button.
- What was connected when the computer was turned off is connected again
  when Flo starts (`resume`); Time Capsule disks are connected by hand.
- Installing a plugin again after removing it brings back the timers and
  mounts of the setup it kept.
- Signing out of a cloud drops the copies kept for speed. Files that never
  reached it are kept on this computer, and Flo tells where.
- Turning a plugin off, or removing it, disconnects it first. If files are
  still uploading it says so and stays on.

`FLO_PLUGIN_BASE_URL` (also `file://`) and `FLO_PLUGIN_REPO` point to another
source, for tests and mirrors; `FLO_PLUGIN_CATALOG_URL` to another catalog.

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
