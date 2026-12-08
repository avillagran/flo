#!/usr/bin/env python3
"""Measure Flo startup time and steady-state memory footprint in an isolated profile.

On Linux, disables Transparent Huge Pages (PR_SET_THP_DISABLE) for the measured
child so PSS readings from /proc/<pid>/smaps_rollup are not inflated by 2 MiB
THP promotions. Uses a private 0700 HOME/XDG directory and never touches real
user data.
"""

import argparse
import ctypes
import json
import os
import platform
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

PR_SET_THP_DISABLE = 41


def read_linux_pss_kb(pid: int) -> int:
    try:
        with open(f"/proc/{pid}/smaps_rollup", "r", encoding="utf-8") as fh:
            for line in fh:
                if line.startswith("Pss:"):
                    return int(line.split()[1])
    except OSError:
        return 0
    return 0


def read_macos_rss_kb(pid: int) -> int:
    try:
        out = subprocess.check_output(["ps", "-o", "rss=", "-p", str(pid)], text=True).strip()
        return int(out) if out else 0
    except Exception:
        return 0


def disable_thp() -> None:
    if platform.system() != "Linux":
        return
    libc = ctypes.CDLL(None, use_errno=True)
    libc.prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0)


def make_fixture(root: Path, files: int) -> Path:
    folder = root / "folder"
    folder.mkdir(parents=True, exist_ok=True)
    for i in range(files):
        (folder / f"item-{i:04d}.txt").write_text(f"sample {i}\n", encoding="utf-8")
    return folder


def main() -> int:
    ap = argparse.ArgumentParser(description="Benchmark Flo memory (PSS/RSS) and startup.")
    ap.add_argument("--binary", default="build/flo", help="Path to flo binary")
    ap.add_argument("--files", type=int, default=200, help="Number of fixture files")
    ap.add_argument("--settle", type=float, default=1.5, help="Seconds to sample after launch")
    ap.add_argument("--xvfb", action="store_true", help="Run inside xvfb-run on Linux")
    ap.add_argument("--json", action="store_true", help="Emit JSON output")
    args = ap.parse_args()

    binary = str(Path(args.binary).resolve())
    if not os.access(binary, os.X_OK):
        sys.exit(f"bench_pss: executable not found: {binary}")

    sandbox = Path(tempfile.mkdtemp(prefix="flo-bench-"))
    os.chmod(sandbox, 0o700)
    fixture = make_fixture(sandbox, args.files)
    env = os.environ.copy()
    env["HOME"] = str(sandbox / "home")
    env["TMPDIR"] = str(sandbox / "tmp")
    env["XDG_CONFIG_HOME"] = str(sandbox / "config")
    env["XDG_DATA_HOME"] = str(sandbox / "data")
    env["XDG_CACHE_HOME"] = str(sandbox / "cache")
    env["XDG_STATE_HOME"] = str(sandbox / "state")
    env["XDG_RUNTIME_DIR"] = str(sandbox / "runtime")
    env.pop("DBUS_SESSION_BUS_ADDRESS", None)
    for k in ("HOME", "TMPDIR", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_STATE_HOME",
              "XDG_RUNTIME_DIR"):
        p = Path(env[k])
        p.mkdir(parents=True, exist_ok=True)
        os.chmod(p, 0o700)

    xvfb_proc = None
    if args.xvfb and platform.system() == "Linux":
        if not shutil.which("Xvfb"):
            sys.exit("bench_pss: Xvfb not found")
        env.pop("WAYLAND_DISPLAY", None)
        env.pop("DBUS_SESSION_BUS_ADDRESS", None)
        env["FLTK_BACKEND"] = "x11"
        r_fd, w_fd = os.pipe()
        xvfb_proc = subprocess.Popen(
            ["Xvfb", "-displayfd", str(w_fd), "-screen", "0", "1280x800x24", "-nolisten", "tcp"],
            pass_fds=(w_fd,),
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        os.close(w_fd)
        disp = os.read(r_fd, 64).decode("utf-8", errors="replace").strip()
        os.close(r_fd)
        if not disp:
            xvfb_proc.terminate()
            sys.exit("bench_pss: Xvfb failed to report a display")
        env["DISPLAY"] = f":{disp}"

    cmd = [binary, str(fixture)]
    is_linux = platform.system() == "Linux"
    preexec = disable_thp if is_linux else None
    t0 = time.monotonic()
    proc = subprocess.Popen(cmd, env=env, preexec_fn=preexec, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    samples = []
    peak_kb = 0
    try:
        deadline = t0 + args.settle
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                break
            kb = read_linux_pss_kb(proc.pid) if is_linux else read_macos_rss_kb(proc.pid)
            if kb > 0:
                samples.append(kb)
                peak_kb = max(peak_kb, kb)
            time.sleep(0.1)
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        if xvfb_proc is not None and xvfb_proc.poll() is None:
            xvfb_proc.terminate()
            try:
                xvfb_proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                xvfb_proc.kill()
                xvfb_proc.wait()

    steady_kb = samples[-1] if samples else 0
    result = {
        "os": platform.system(),
        "metric": "pss_kb" if is_linux else "rss_kb",
        "thp_disabled": is_linux,
        "files": args.files,
        "peak_kb": peak_kb,
        "steady_kb": steady_kb,
        "steady_mib": round(steady_kb / 1024.0, 2),
        "samples": len(samples),
        "sandbox": str(sandbox),
    }
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        label = "PSS" if is_linux else "RSS"
        print(f"flo ({result['os']}, {args.files} files): steady {label} = {result['steady_mib']:.2f} MiB "
              f"(peak {peak_kb / 1024.0:.2f} MiB, {len(samples)} samples)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
