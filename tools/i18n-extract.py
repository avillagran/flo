#!/usr/bin/env python3
"""Lists Flo's translatable strings into i18n/strings.json.

Scans the plugins (what their manifests declare and the whole sentences their
Python says; the ones made at run time stay in English) and src/ for fo::tr("...") and fo::trn("...") literals (adjacent string
literals are joined, C escapes decoded) and adds the strings translated at
run time from data (sidebar places, sort names, the folder errors the core
reports). Run after changing strings; tools/i18n-check.py then reports
what each catalog lacks.

    tools/i18n-extract.py
"""
import ast
import json
import pathlib
import re

root = pathlib.Path(__file__).resolve().parent.parent
# Strings that reach fo::tr() through a variable.
DYNAMIC = [
    # Saved network locations (ui/main_window.cpp): the icon and color
    # menus, and the core reasons (core/places.cpp save_remote).
    "Globe", "Server", "Cloud", "Laptop", "Computer", "Database", "Terminal", "Archive", "Code", "Lock",
    "Accent", "Red", "Orange", "Yellow", "Green", "Cyan", "Blue", "Magenta",
    "Type a network address such as sftp://server/folder.", "The saved location no longer exists.",
    # Sidebar places (Files' XDG places, and views).
    "Home", "Desktop", "Documents", "Downloads", "Music", "Pictures", "Videos",
    "Recents", "Trash",
    # The sort menu.
    "Name", "Kind", "Newest", "Oldest", "Size",
    # The Groups view's headings (ui/file_view.cpp).
    "Folders", "Today", "This week", "Earlier", "Undated",
    # The sections of CHANGELOG.md; its entries may be translated too, in any
    # catalog, and show in English where they are not.
    "New", "Improved", "Fixed",
    # Said by plugins before the command that installs what they need.
    "Needs KDE Connect here and its app on the phone.", "Needs Syncthing, started once.",
    "Needs fuse3.", "Needs rclone, a free program that talks to the clouds. Download it below.",
    # Folder errors from flo-core's lister, shown as they come.
    "This folder no longer exists.", "You don't have permission to open this folder.", "This is not a folder.",
    # Saved folder views (core/folder_views.cpp), shown as they come.
    "Up to 256 folders keep a view; forget one first.", "Only local folders keep a view.",
    "The folder views file can't be changed.",
    # Default applications (core/default_apps.cpp) and the file chooser's
    # reasons (core/portal_service.cpp picker_choice), shown as they come.
    "Not a valid type or application.", "The file can't be read.", "Nothing to restore.",
    "The file links to something that does not exist.", "The folder can't be created.",
    "The file can't be written.", "Not a valid portal backend.", "Flo's program path is unknown.",
    "Select a folder", "Select a file", "Type a name", "A name can't contain \"/\"", "Nothing to save",
    # The favorites hub's buttons and the core's favorites sentences.
    "Enter", "Save", "Current", "Label", "Remove",
    "This folder is not a favorite.", "Type a single line without control characters.",
    "Only folders can be pinned.", "Up to 10000 starred items.",
    "The starred list can't be read; it is kept unchanged.",
    # Properties (core/properties.cpp reasons, the permission row labels).
    "Owner", "Group", "Others", "Only local paths have properties.",
    "Only your own files and folders without special bits can change here.",
    "The object changed since it was read; reload before applying.",
    # Files' MC operation bar (ui/operation_bar.cpp), its texts and tooltips.
    "Help", "Rename", "Preview", "Copy", "Move", "Folder", "Trash", "Actions", "Recalculate",
    "Help and shortcuts", "Rename the selection", "Preview the focused item",
    "Copy the selection: review the destination", "Move the selection: review the destination",
    "Create a folder", "Send the selection to the trash", "Actions on files",
    # Files' status tips (tips() in ui/main_window.cpp), filled with the profile's keys.
    "%1: type >command or :place and press Enter to open the filtered catalog; then pick an action or a destination.",
    "Home/End go to the ends. Shift extends the range; Ctrl moves the focus without replacing marks.",
    "Filter with *.rs or ext:pdf,md and press %1 to mark the matches. %2 clears the selection.",
    "%1 measures the listed folders and %2 the focused one; %3 reloads the folder.",
    "%1 filters names: *.pdf, ext:rs,md, type:dir, !draft. %2 marks and moves on; %3 marks without moving the focus.",
    "File browser \u00b7 Preferences (%1) \u00b7 Actions (%2). %3 shows or hides hidden files.",
    "%1 Groups, %2 List, %3 Columns, %4 Space and %5 Grid. Ctrl+wheel zooms the Grid.",
    "%1 renames the focused item; %2 undoes it.",
    "%1 previews the selected file; Esc returns to the folder. %2 opens the actions of the focused item.",
    "the command palette",
    # Files' network locations (core/network.cpp reasons) and bookmark moves.
    "Use smb://, sftp://, ftp://, ftps://, dav://, davs://, nfs:// or afp://", "The address is too long",
    "The address can't have spaces or control characters: use %20", "Missing the server: smb://server/share",
    "The location is still in use: close the files open in it", "gio isn't installed", "Couldn't disconnect",
    "gio didn't answer in time", "gio failed", "The bookmark no longer exists.",
]

# Plugins named for what they do, not after a service.
DESCRIBED = {"remotes", "vault", "phone", "sshhosts", "convert", "pdf", "privacy", "checksums", "duplicates", "torrent",
             "wallpaper"}
SAME = {"WebP", "Opus", "AirDrop\u2026", "Flux\u2026", "KDE Connect\u2026", "Taildrop\u2026", "Taildrop"}

call = re.compile(r'\b(?:fo::)?(trn?)\(\s*((?:"(?:[^"\\]|\\.)*"\s*)+)')
literal = re.compile(r'"((?:[^"\\]|\\.)*)"')


def decode(s):
    # C escapes as Flo uses them: \xNN (UTF-8 bytes), \n, \", \\.
    out = bytearray()
    i = 0
    while i < len(s):
        c = s[i]
        if c == "\\" and i + 1 < len(s):
            n = s[i + 1]
            if n == "x":
                j = i + 2
                while j < len(s) and j < i + 4 and s[j] in "0123456789abcdefABCDEF":
                    j += 1
                out.append(int(s[i + 2:j], 16))
                i = j
                continue
            out += {"n": b"\n", "t": b"\t", '"': b'"', "\\": b"\\", "'": b"'"}.get(n, n.encode())
            i += 2
            continue
        out += c.encode()
        i += 1
    return out.decode("utf-8")


strings = {}
for path in sorted((root / "src").rglob("*.cpp")):
    text = path.read_text(encoding="utf-8")
    for m in call.finditer(text):
        value = "".join(decode(x) for x in literal.findall(m.group(2)))
        plural = m.group(1) == "trn"
        strings[value] = strings.get(value, False) or plural
for s in DYNAMIC:
    strings.setdefault(s, False)


SAYS = {"label", "title", "message", "submit", "summary", "dependency_missing", "detail", "empty", "description", "pick"}


def manifest_strings(node):
    if isinstance(node, list):
        for x in node:
            yield from manifest_strings(x)
    elif isinstance(node, dict):
        for key, x in node.items():
            if key in SAYS and isinstance(x, str):
                yield x
            else:
                yield from manifest_strings(x)


def whole(node):
    """The constant strings an expression can be."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        yield node.value
    elif isinstance(node, ast.IfExp):
        yield from whole(node.body)
        yield from whole(node.orelse)
    elif isinstance(node, ast.BoolOp):
        for x in node.values:
            yield from whole(x)


def python_strings(path):
    for node in ast.walk(ast.parse(path.read_text(encoding="utf-8"))):
        if isinstance(node, ast.Dict):
            for key, x in zip(node.keys, node.values):
                if isinstance(key, ast.Constant) and key.value in SAYS:
                    yield from whole(x)
        elif isinstance(node, ast.Assign) and getattr(node.targets[0], "id", "") in ("summary", "detail", "message"):
            yield from whole(node.value)
        elif isinstance(node, ast.Call) and (node.args or node.keywords):
            for k in node.keywords:
                if k.arg in SAYS:
                    yield from whole(k.value)
            if not node.args:
                continue
            name = getattr(node.func, "attr", getattr(node.func, "id", ""))
            if name in ("Problem", "done", "progress"):
                yield from whole(node.args[0])
            elif name == "why" and len(node.args) == 2:  # what the program said, or else this
                yield from whole(node.args[1])
            elif name == "choose":  # flo-cloud's question with numbered answers
                yield from whole(node.args[2])


def add(s):
    # Not formats, sizes and names that are the same everywhere.
    if re.search(r"[a-z]{3}", s) and s not in SAME:
        strings.setdefault(s, False)


plugins = root / "plugins"
for path in sorted([*plugins.glob("*/manifest.json.in"), *plugins.glob("cloud/providers/*.json.in")]):
    manifest = json.loads(path.read_text(encoding="utf-8"))
    for s in [*manifest_strings(manifest), *([manifest["name"]] if manifest["id"] in DESCRIBED else [])]:
        add(s)
for path in sorted([*plugins.glob("*/flo-*"), *plugins.glob("common/*.py")]):
    for s in python_strings(path):
        add(s)

out = [{"source": k, "plural": v} for k, v in sorted(strings.items(), key=lambda kv: kv[0].lower())]
(root / "i18n" / "strings.json").write_text(json.dumps(out, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
print(f"{len(out)} strings ({sum(1 for x in out if x['plural'])} plural) -> i18n/strings.json")
