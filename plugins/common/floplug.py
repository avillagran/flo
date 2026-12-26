"""What Flo's Python plugins share: the protocol (core/plugin_tools.h),
children that end with the plugin, output files that never replace another,
and helper programs downloaded with a pinned checksum.

Copied beside each plugin when it is packaged (tools/package-plugins.sh).
"""

from __future__ import annotations

import hashlib
import json
import os
import platform
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import traceback
import urllib.request
from pathlib import Path

IS_MACOS = platform.system() == "Darwin"
ARCH = {"x86_64": "x86_64", "amd64": "x86_64", "aarch64": "aarch64", "arm64": "aarch64"}.get(
    platform.machine().lower(), platform.machine().lower())


class Problem(Exception):
    """Something to tell the user, in a sentence."""


# --- Paths ---------------------------------------------------------------------


def xdg(name: str, fallback: str) -> Path:
    value = os.environ.get(name, "")
    return Path(value) if value.startswith("/") else Path.home() / fallback


def config_home() -> Path:
    return xdg("XDG_CONFIG_HOME", ".config")


def data_home() -> Path:
    return xdg("XDG_DATA_HOME", ".local/share")


def cache_home() -> Path:
    return xdg("XDG_CACHE_HOME", ".cache")


def private_dir(path: Path) -> Path:
    path.mkdir(parents=True, exist_ok=True)
    os.chmod(path, 0o700)
    return path


def tilde(path) -> str:
    text, home = str(path), str(Path.home())
    return "~" + text[len(home):] if text == home or text.startswith(home + "/") else text


def write_private(path: Path, text: str) -> None:
    """Replaces a settings file whole, readable only by the user."""
    fd, tmp = tempfile.mkstemp(prefix=path.name + ".", dir=path.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, path)
    except BaseException:
        os.unlink(tmp)
        raise


def load_json(path: Path, fallback):
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        return data if isinstance(data, type(fallback)) else fallback
    except (OSError, ValueError):
        return fallback


# --- Protocol --------------------------------------------------------------------


def request() -> dict:
    """The line of JSON a command gets on stdin."""
    try:
        data = json.loads(sys.stdin.readline() or "{}")
    except ValueError:
        data = {}
    return data if isinstance(data, dict) else {}


def say(obj: dict) -> None:
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def progress(text: str, fraction: float | None = None) -> None:
    out = {"event": "progress", "text": text}
    if fraction is not None:
        out["fraction"] = max(0.0, min(1.0, fraction))
    say(out)


def done(message: str = "", **more) -> None:
    say({"event": "done", "message": message, **more})


def count(n: int, one: str, many: str = "") -> str:
    return f"{n} {one if n == 1 else many or one + 's'}"


def size_text(n: float) -> str:
    for unit in ("B", "kB", "MB", "GB"):
        if n < 1000 or unit == "GB":
            return f"{n:.0f} {unit}" if unit == "B" else f"{n:.1f} {unit}"
        n /= 1000
    return ""


# --- Children and unfinished files ------------------------------------------------

_children: set = set()
_temps: set = set()
_lock = threading.RLock()  # _stop() also runs as a signal handler


def _stop() -> None:
    """Flo cancelled, or is gone: end the children, drop unfinished files."""
    with _lock:
        for p in list(_children):
            try:
                p.terminate()
            except OSError:
                pass
        for p in list(_children):
            try:
                p.wait(1.5)
            except subprocess.TimeoutExpired:
                p.kill()
        for t in list(_temps):
            try:
                os.unlink(t)
            except OSError:
                pass
        os._exit(130)


def _watch_stdin() -> None:
    while True:
        line = sys.stdin.readline()
        if not line or '"stop"' in line:
            _stop()


def popen(argv: list, **kw) -> subprocess.Popen:
    kw.setdefault("stdin", subprocess.DEVNULL)
    with _lock:
        p = subprocess.Popen([str(a) for a in argv], **kw)
        _children.add(p)
    return p


def finished(p: subprocess.Popen) -> None:
    with _lock:
        _children.discard(p)


def run(argv: list, timeout: float | None = None, **kw) -> subprocess.CompletedProcess:
    """Like subprocess.run(capture_output), ended with the plugin."""
    kw.setdefault("stdout", subprocess.PIPE)
    kw.setdefault("stderr", subprocess.PIPE)
    data = kw.pop("input", None)
    if data is not None:
        kw["stdin"] = subprocess.PIPE
    p = popen(argv, text=True, errors="replace", **kw)
    try:
        out, err = p.communicate(data, timeout=timeout)
    except subprocess.TimeoutExpired:
        p.kill()
        p.communicate()
        raise Problem(f"{Path(str(argv[0])).name} did not answer in time.")
    finally:
        finished(p)
    return subprocess.CompletedProcess(argv, p.returncode, out or "", err or "")


def last_line(*texts: str) -> str:
    for text in texts:
        lines = [x.strip() for x in text.splitlines() if x.strip()]
        if lines:
            return lines[-1][:300]
    return ""


def temp_beside(folder: Path, suffix: str) -> Path:
    """A hidden unfinished file in `folder`, dropped when the job is stopped."""
    try:
        fd, name = tempfile.mkstemp(prefix=".flo-", suffix=suffix, dir=folder)
    except OSError as e:
        raise Problem(f"{tilde(folder)} can't be written: {e.strerror}")
    os.close(fd)
    _temps.add(name)
    return Path(name)


def drop(tmp: Path) -> None:
    if str(tmp) in _temps:
        _temps.discard(str(tmp))
        tmp.unlink(missing_ok=True)


def publish(tmp: Path, folder: Path, stem: str, suffix: str, mode_of: Path | None = None) -> Path:
    """Gives a finished file its name, or the next free one; replaces nothing."""
    n = 1
    while True:
        dest = folder / (f"{stem}{suffix}" if n == 1 else f"{stem} {n}{suffix}")
        try:
            fd = os.open(dest, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o666)
        except FileExistsError:
            n += 1
            continue
        mode = os.fstat(fd).st_mode & 0o777
        os.close(fd)
        if mode_of is not None:
            mode = mode_of.stat().st_mode & 0o777
        os.chmod(tmp, mode)
        os.replace(tmp, dest)
        _temps.discard(str(tmp))
        return dest


# --- Programs --------------------------------------------------------------------

MAC_BIN = ("/opt/homebrew/bin", "/usr/local/bin")


def which(name: str) -> str:
    found = shutil.which(name)
    if found:
        return found
    for folder in MAC_BIN if IS_MACOS else ():
        if os.access(f"{folder}/{name}", os.X_OK):
            return f"{folder}/{name}"
    return ""


def need(name: str, package: str = "") -> str:
    found = which(name)
    if not found:
        raise Problem(f"This needs {name}. " + install_hint(package or name))
    return found


def first_frame(path) -> str:
    """A picture's name for ImageMagick, which reads "%d" in one as a number."""
    return str(path).replace("%", "%%") + "[0]"


def install_hint(package: str) -> str:
    if IS_MACOS:
        return f"Install it with: brew install {package}"
    if shutil.which("omarchy-pkg-add"):
        return f"Install it with: omarchy-pkg-add {package}"
    if shutil.which("pacman"):
        return f"Install it with: sudo pacman -S {package}"
    if shutil.which("apt"):
        return f"Install it with: sudo apt install {package}"
    return f"Install the package {package}."


def tools_dir() -> Path:
    return data_home() / "flo" / "tools"


def download(url: str, sha256: str, dest: Path, limit: int = 200 << 20) -> None:
    """Fetches `url` over https into `dest`, only if it is the known file."""
    if not url.startswith("https://") and not os.environ.get("FLO_PLUGIN_TEST_DOWNLOADS"):
        raise Problem("Only https downloads are allowed.")
    tmp = temp_beside(dest.parent, ".part")
    digest, got = hashlib.sha256(), 0
    try:
        req = urllib.request.Request(url, headers={"User-Agent": "flo"})
        with urllib.request.urlopen(req, timeout=30) as r, open(tmp, "wb") as f:
            while chunk := r.read(1 << 18):
                got += len(chunk)
                if got > limit:
                    raise Problem("The download is larger than expected.")
                digest.update(chunk)
                f.write(chunk)
    except OSError as e:
        drop(tmp)
        raise Problem(f"The download failed: {getattr(e, 'reason', e)}")
    if digest.hexdigest() != sha256:
        drop(tmp)
        raise Problem("The download is not the expected file (its SHA-256 differs); nothing was installed.")
    os.replace(tmp, dest)
    _temps.discard(str(tmp))


def open_terminal(command: str) -> None:
    """Runs a command in the user's terminal, which stays open at the end."""
    script = command + '; status=$?; echo; read -n 1 -s -r -p "Press any key to close"; exit $status'
    for argv in (["xdg-terminal-exec", "bash", "-c", script], ["kitty", "bash", "-c", script],
                 ["alacritty", "-e", "bash", "-c", script], ["foot", "bash", "-c", script]):
        if shutil.which(argv[0]):
            subprocess.Popen(argv, start_new_session=True, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
            return
    raise Problem(f"No terminal was found. Run this yourself: {command}")


def open_url(url: str) -> None:
    opener = "open" if IS_MACOS else "xdg-open"
    if not shutil.which(opener):
        raise Problem(f"Open this address in your browser: {url}")
    subprocess.Popen([opener, url], start_new_session=True, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL)


# --- Main ------------------------------------------------------------------------


def main(status=None, actions: dict | None = None, tools: dict | None = None, targets: dict | None = None,
         emblems=None, preview=None, **commands) -> None:
    """Dispatches `<entry> <command> [id]`. `status(mounts_only)` and the
    actions return their JSON; tools get the request and end with done()."""
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    signal.signal(signal.SIGTERM, lambda *_: _stop())
    args = sys.argv[1:]
    command, what = (args + ["", ""])[:2]
    try:
        if command == "status":
            say(status("--mounts-only" in args) if status else {"mounts": []})
        elif command == "action" and what in (actions or {}):
            say({"ok": True, **((actions or {})[what](request()) or {})})
        elif command == "run" and what in (tools or {}):
            job = request()
            threading.Thread(target=_watch_stdin, daemon=True).start()
            (tools or {})[what](job)
        elif command == "targets" and what in (targets or {}):
            say((targets or {})[what](request()))
        elif command == "emblems" and emblems:
            say({"emblems": emblems(request().get("folder", ""))})
        elif command == "preview" and preview:
            say({"text": preview((request().get("paths") or [""])[0])})
        elif command in commands:
            say({"ok": True, **(commands[command]() or {})})
        elif command in ("enable", "disable", "cleanup", "resume"):
            say({"ok": True})
        else:
            sys.stderr.write(f"unknown command: {' '.join(args)}\n")
            sys.exit(2)
    except Exception as e:  # also what nobody expected: a full disk, a file that went away
        with _lock:  # while _stop() ends the children, their failure is not news
            pass
        for t in list(_temps):
            drop(Path(t))
        text = str(e)
        if isinstance(e, OSError) and e.strerror:
            text = (f"{Path(os.fsdecode(e.filename)).name}: " if e.filename else "") + e.strerror
        elif not isinstance(e, Problem):
            traceback.print_exc()
            text = f"Something unexpected happened ({type(e).__name__}: {text})"
        if command == "run":
            say({"event": "error", "error": text})
        else:
            say({"ok": False, "error": text, "mounts": []})
        sys.exit(1)
    # The watcher may still hold stdin; everything is said.
    sys.stdout.flush()
    os._exit(0)
