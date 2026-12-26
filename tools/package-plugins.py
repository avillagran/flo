#!/usr/bin/env python3
"""Packs Flo's Python plugins for a release: each one's program, the modules
it shares and its manifest, as flo-plugin-<id>-<version>-linux-any.tar.gz
with its .sha256 beside it (the name Flo asks for, on macOS too). The plugins
that are compiled (arch "native") are packed by the release workflow.

    tools/package-plugins.py VERSION OUTDIR [ID...]
"""
import gzip
import hashlib
import io
import json
import re
import sys
import tarfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent / "plugins"
COMMON = ROOT / "common"


def files(manifest: Path, meta: dict) -> dict[str, tuple[bytes, int]]:
    folder = ROOT / "cloud" if manifest.parent.name == "providers" else manifest.parent
    entry = (folder / meta["entry"]).read_bytes()
    out = {meta["entry"]: (entry, 0o755)}
    todo = [entry]
    while todo:  # the modules it imports, and the ones they do
        for name in re.findall(rb"^(?:import|from) (\w+)", todo.pop(), re.M):
            module = COMMON / f"{name.decode()}.py"
            if module.name not in out and module.exists():
                out[module.name] = (module.read_bytes(), 0o644)
                todo.append(out[module.name][0])
    return out


def pack(manifest: Path, version: str, outdir: Path) -> str:
    text = manifest.read_text(encoding="utf-8").replace("@PROJECT_VERSION@", version)
    meta = json.loads(text)
    name = f"flo-plugin-{meta['id']}-{version}-linux-any"
    content = {**files(manifest, meta), "manifest.json": (text.encode(), 0o644)}
    raw = io.BytesIO()
    # The same files make the same archive: no times, no users.
    with gzip.GzipFile(fileobj=raw, mode="wb", mtime=0) as gz, tarfile.open(fileobj=gz, mode="w") as tar:
        top = tarfile.TarInfo(name)
        top.type, top.mode = tarfile.DIRTYPE, 0o755
        tar.addfile(top)
        for path, (data, mode) in sorted(content.items()):
            info = tarfile.TarInfo(f"{name}/{path}")
            info.size, info.mode = len(data), mode
            tar.addfile(info, io.BytesIO(data))
    (outdir / f"{name}.tar.gz").write_bytes(raw.getvalue())
    digest = hashlib.sha256(raw.getvalue()).hexdigest()
    (outdir / f"{name}.tar.gz.sha256").write_text(f"{digest}  {name}.tar.gz\n")
    return meta["id"]


def main() -> None:
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    version, outdir, wanted = sys.argv[1], Path(sys.argv[2]), sys.argv[3:]
    outdir.mkdir(parents=True, exist_ok=True)
    done = []
    for manifest in sorted([*ROOT.glob("*/manifest.json.in"), *(ROOT / "cloud/providers").glob("*.json.in")]):
        meta = json.loads(manifest.read_text(encoding="utf-8"))
        if meta["arch"] == "any" and (not wanted or meta["id"] in wanted):
            done.append(pack(manifest, version, outdir))
    if set(wanted) - set(done):
        sys.exit(f"no such plugin: {' '.join(sorted(set(wanted) - set(done)))}")
    print(f"{len(done)} plugins: {' '.join(done)}")


if __name__ == "__main__":
    main()
