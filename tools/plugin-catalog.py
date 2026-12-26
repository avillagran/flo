#!/usr/bin/env python3
"""Writes plugins/catalog.json, the list of plugins that every Flo reads from
the repository's main branch, from the plugins' manifests.

    tools/plugin-catalog.py                       write it
    tools/plugin-catalog.py --check               fail if it is out of date
    tools/plugin-catalog.py tested ID [VERSION]   out of beta since VERSION (default: this one)
    tools/plugin-catalog.py beta ID               back to beta

A tested plugin shows in every Flo of that version or newer once the change
is on main, distribution packages included; no release is needed. A beta
shows, marked so, only in Flo's own builds.
"""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "plugins/catalog.json"
VERSION = re.search(r"^project\(flo VERSION ([\d.]+)", (ROOT / "CMakeLists.txt").read_text(), re.M)[1]
KEYS = ("id", "name", "description", "icon", "group", "arch", "os", "min_flo", "tested")


def manifests() -> list[Path]:
    text = (ROOT / "cmake/plugin_catalog.cmake").read_text()
    return [ROOT / p for p in re.findall(r"^\s+(plugins/\S+\.json\.in)$", text, re.M)]


def render() -> str:
    plugins = []
    for path in manifests():
        meta = json.loads(path.read_text(encoding="utf-8"))
        plugins.append({k: meta[k] for k in KEYS if k in meta})
    return json.dumps({"format": 1, "flo": VERSION, "plugins": plugins}, ensure_ascii=False, indent=1) + "\n"


def mark(plugin: str, version: str) -> None:
    for path in manifests():
        text = path.read_text(encoding="utf-8")
        if json.loads(text)["id"] != plugin:
            continue
        text = re.sub(r'^  "tested": .*\n', "", text, flags=re.M)
        if version:
            text = re.sub(r'^(  "version": .*\n)', rf'\1  "tested": "{version}",\n', text, count=1, flags=re.M)
        assert json.loads(text).get("tested", "") == version
        path.write_text(text, encoding="utf-8")
        return
    sys.exit(f"no such plugin: {plugin}")


def main() -> None:
    args = sys.argv[1:]
    if args == ["--check"]:
        if not OUT.exists() or OUT.read_text(encoding="utf-8") != render():
            sys.exit("plugins/catalog.json is out of date: run tools/plugin-catalog.py")
        return
    if len(args) in (2, 3) and args[0] == "tested":
        version = args[2] if len(args) == 3 else VERSION
        if not re.fullmatch(r"\d+(\.\d+)*", version):
            sys.exit(f"not a version: {version}")
        mark(args[1], version)
    elif len(args) == 2 and args[0] == "beta":
        mark(args[1], "")
    elif args:
        sys.exit(__doc__)
    text = render()
    OUT.write_text(text, encoding="utf-8")
    tested = [p["id"] for p in json.loads(text)["plugins"] if p.get("tested")]
    print(f"tested: {' '.join(tested)}")


if __name__ == "__main__":
    main()
