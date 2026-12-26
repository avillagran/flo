"""rclone for the cloud plugins: finding or downloading it, mounting,
knowing what is still uploading, and letting go of a mount safely."""

from __future__ import annotations

import json
import os
import re
import stat
import subprocess
import time
import zipfile
from pathlib import Path

import floplug
from floplug import Problem, tilde

VERSION = "1.76.0"
SHA256 = {
    ("linux", "x86_64"): "b00f00b3266c3764413afe599d3ec316f6f43b3e0ea8a0bc1d186d2133e46df7",
    ("linux", "aarch64"): "ee169016675e23a69d77240565133ff7dbc9b33d16fa8f7053d4af39f1eaeb78",
    ("osx", "x86_64"): "4f5835733d52b818340f97b1fc0348a70461534d123363a183ca2b660219595a",
    ("osx", "aarch64"): "e72dc90b70f4947a7b72b61bde4a4fbba5777b2874fb448951ffdde67ebd0ab7",
}
OLDEST = (1, 75, 2)  # older ones fail to sign in to iCloud, MEGA, OneDrive or Proton, or less safely to pCloud


def own_path() -> Path:
    return floplug.tools_dir() / f"rclone-{VERSION}" / "rclone"


def version_of(path: str) -> tuple[int, int, int]:
    try:
        out = subprocess.run([path, "version"], capture_output=True, text=True, timeout=10).stdout
    except (OSError, subprocess.TimeoutExpired):
        return 0, 0, 0
    m = re.search(r"v(\d+)\.(\d+)(?:\.(\d+))?", out)
    return (int(m[1]), int(m[2]), int(m[3] or 0)) if m else (0, 0, 0)


def find() -> str:
    """The system's rclone when it is recent enough, else the downloaded one."""
    if os.access(own_path(), os.X_OK):
        return str(own_path())
    found = floplug.which("rclone")
    return found if found and version_of(found) >= OLDEST else ""


def need() -> str:
    found = find()
    if not found:
        raise Problem("rclone is needed first: use Download rclone.")
    return found


def missing() -> str:
    """What stops a mount, or ""."""
    if not find():
        return "Needs rclone, a free program that talks to the clouds. Download it below."
    if not floplug.IS_MACOS and not floplug.which("fusermount3"):
        return "Needs fuse3. " + floplug.install_hint("fuse3")
    return ""


DOWNLOAD_ACTION = {"id": "get-rclone", "label": "Download rclone (30 MB)", "primary": True, "timeout_ms": 600000}


def download(_payload: dict | None = None) -> dict:
    system = "osx" if floplug.IS_MACOS else "linux"
    digest = SHA256.get((system, floplug.ARCH))
    if not digest:
        raise Problem("rclone has no download for this computer. " + floplug.install_hint("rclone"))
    arch = {"x86_64": "amd64", "aarch64": "arm64"}[floplug.ARCH]
    name = f"rclone-v{VERSION}-{system}-{arch}"
    folder = own_path().parent
    folder.mkdir(parents=True, exist_ok=True)
    archive = folder / "rclone.zip"
    floplug.download(f"https://downloads.rclone.org/v{VERSION}/{name}.zip", digest, archive)
    tmp = floplug.temp_beside(folder, "")
    with zipfile.ZipFile(archive) as z, z.open(f"{name}/rclone") as src, open(tmp, "wb") as dst:
        while chunk := src.read(1 << 20):
            dst.write(chunk)
    os.chmod(tmp, 0o755)
    os.replace(tmp, own_path())
    archive.unlink()
    return {"message": f"rclone {VERSION} is ready"}


# --- Mounts ------------------------------------------------------------------------


def mounted(folder: Path) -> bool:
    if floplug.IS_MACOS:
        out = subprocess.run(["mount"], capture_output=True, text=True).stdout
        return any(f" on {folder} (" in line for line in out.splitlines())
    try:
        table = Path("/proc/self/mountinfo").read_bytes()
    except OSError:
        return False
    # Bytes: a name has its spaces as \040 and everything else as it is.
    return any(re.sub(rb"\\([0-7]{3})", lambda m: bytes([int(m[1], 8) & 255]), line.split(b" ")[4]) == os.fsencode(folder)
               for line in table.split(b"\n") if line.count(b" ") > 4)


def answers(folder: Path) -> bool:
    """False for a mount whose rclone is gone."""
    try:
        return stat.S_ISDIR(os.stat(folder).st_mode)
    except OSError:
        return False


def pending(cache: Path) -> int:
    """Files written to a mount and not uploaded yet. rclone marks them Dirty
    in the mount's own cache folder, so this asks no process and no network."""
    n = 0
    for at, _, names in os.walk(cache / "vfsMeta"):
        for name in names:
            n += bool(floplug.load_json(Path(at) / name, {}).get("Dirty"))
    return n


def forget_cache(cache: Path) -> None:
    """Drops rclone's copies of files that are safe in the cloud. Only what is
    inside `cache`, on its own disk; links are dropped, never followed."""
    if pending(cache) or cache.is_symlink():
        return
    for part in ("vfs", "vfsMeta"):
        top = cache / part
        if not top.is_dir() or top.is_symlink():
            continue
        device = top.stat().st_dev
        for _, folders, names, at in os.fwalk(top, topdown=False, follow_symlinks=False):
            if os.fstat(at).st_dev != device:
                return
            for name in names:
                os.unlink(name, dir_fd=at)
            for name in folders:
                if stat.S_ISDIR(os.stat(name, dir_fd=at, follow_symlinks=False).st_mode):
                    os.rmdir(name, dir_fd=at)
                else:
                    os.unlink(name, dir_fd=at)


def set_aside(cache: Path) -> Path:
    """Keeps what never reached the cloud, out of the way of the next account."""
    n = 1
    while (kept := cache.with_name(f"{cache.name} not sent {n}")).exists():
        n += 1
    cache.rename(kept)
    return kept


def let_go(folder: Path) -> str:
    """Unmounts; why it can't, or "". Never forces a mount in use."""
    if not mounted(folder):
        return ""
    argv = ["umount", str(folder)] if floplug.IS_MACOS else ["fusermount3", "-u", str(folder)]
    r = subprocess.run(argv, capture_output=True, text=True, env={**os.environ, "LC_ALL": "C"})
    if r.returncode == 0:
        return ""
    if "busy" in r.stderr.lower():
        return f"{folder.name} is in use: close the files and terminals open in it."
    return floplug.last_line(r.stderr) or f"{folder.name} couldn't be disconnected."


def mount(remote: str, folder: Path, options: list[str], env: dict | None = None) -> None:
    """Mounts `remote` on `folder` in the background, or raises why not."""
    if mounted(folder):
        if answers(folder):
            return
        why = let_go(folder)  # its rclone is gone: only the husk is left
        if why:
            raise Problem(why)
    folder.mkdir(parents=True, exist_ok=True)
    if any(folder.iterdir()):
        raise Problem(f"{tilde(folder)} has files of its own; move them out first.")
    # macOS: rclone's NFS mount needs no kernel extension.
    last = ""
    for command in ["nfsmount", "mount"] if floplug.IS_MACOS else ["mount"]:
        r = subprocess.run([need(), command, remote, str(folder), "--daemon", "--daemon-wait", "25s",
                            "--dir-cache-time", "15m", "--poll-interval", "1m", "--attr-timeout", "5s",
                            "--contimeout", "10s", "--timeout", "60s", "--low-level-retries", "3", *options],
                           capture_output=True, text=True, stdin=subprocess.DEVNULL,
                           # Of its own: Flo ends the plugin's group when it takes too long, not this.
                           start_new_session=True, env={**os.environ, **(env or {})})
        if r.returncode == 0:
            for _ in range(40):
                if mounted(folder):
                    return
                time.sleep(0.1)
        last = reason(r.stderr, r.stdout) or last
    raise Problem(last or "The cloud couldn't be connected.")


def reason(*texts: str) -> str:
    """rclone's last message without its log prefix, in a readable form."""
    line = floplug.last_line(*texts)
    line = re.sub(r"^\d{4}/\d\d/\d\d \d\d:\d\d:\d\d\s+(?:[A-Z]+\s*:\s*)?", "", line)
    line = re.sub(r"^(?:Fatal error|Failed to \w+(?: \w+)?)[^:]*:\s*", "", line)
    low = line.lower()
    if "no such host" in low or "network is unreachable" in low or "dial tcp" in low:
        return "The server can't be reached. Check the connection and the address."
    if "invalid_grant" in low or "token expired" in low or "couldn't fetch token" in low:
        return "The sign-in has expired: sign out and add the account again."
    if "ssh: unable to authenticate" in low:
        return "The server didn't accept that user, password or key."
    if "knownhosts: key mismatch" in low:
        return "The server's key isn't the one it had before. If that is expected, connect once with ssh and accept it."
    return re.sub(r'^": NewFs:\s*', "", line)


def obscure(password: str) -> str:
    r = subprocess.run([need(), "obscure", "-"], input=password, capture_output=True, text=True)
    if r.returncode != 0:
        raise Problem("The password couldn't be stored.")
    return r.stdout.strip()


def usage(conf: list[str], remote: str) -> str:
    try:
        r = subprocess.run([need(), *conf, "about", remote, "--json", "--contimeout", "5s", "--timeout", "10s"],
                           capture_output=True, text=True, timeout=15)
        info = json.loads(r.stdout) if r.returncode == 0 else {}
    except (subprocess.TimeoutExpired, ValueError):
        return ""
    used, total = info.get("used"), info.get("total")
    if used is None:
        return ""
    text = floplug.size_text(used)
    return f"{text} of {floplug.size_text(total)} used" if total else f"{text} used"
