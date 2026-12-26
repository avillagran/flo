#!/usr/bin/env python3
"""Tests of the small plugins, each in a process of its own and a private
home: the file tools with the real programs, the ways to send with stand-ins
that answer like them. No network, no real user data; leaves its folder in
TMPDIR (tests delete no trees).

  test_tools.py            all of them, side by side
  test_tools.py NAME...    only those"""
import hashlib
import http.server
import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
ALL, SKIPPED = {}, 77


def test(*needs):
    def add(fn):
        ALL[fn.__name__] = (fn, needs)
        return fn
    return add


class Box:
    """A private home with its own PATH: the stand-ins first."""

    def __init__(self, name, only_fakes=False):
        self.root = Path(tempfile.mkdtemp(prefix=f"flo-{name}-")).resolve()
        self.home, self.bin, self.work = self.root / "home", self.root / "bin", self.root / "work"
        for d in (self.home, self.bin, self.work, self.root / "runtime"):
            d.mkdir()
        (self.root / "runtime").chmod(0o700)
        path = str(self.bin)
        if only_fakes:
            (self.bin / "python3").symlink_to(sys.executable)
        else:
            path += ":" + os.environ["PATH"]
        self.env = {"PATH": path, "HOME": str(self.home), "XDG_CONFIG_HOME": str(self.home / ".config"),
                    "XDG_DATA_HOME": str(self.home / ".local/share"), "XDG_CACHE_HOME": str(self.home / ".cache"),
                    "XDG_STATE_HOME": str(self.home / ".local/state"), "XDG_RUNTIME_DIR": str(self.root / "runtime"),
                    "TMPDIR": str(self.root), "LANG": "C.UTF-8", "PYTHONDONTWRITEBYTECODE": "1",
                    "GIT_CONFIG_NOSYSTEM": "1", "LOG": str(self.root / "calls.jsonl")}

    def fake(self, name, code):
        f = self.bin / name
        f.write_text("#!/usr/bin/env python3\nimport json, os, sys, time\na = sys.argv[1:]\n"
                     "open(os.environ['LOG'], 'a').write(json.dumps([os.path.basename(sys.argv[0]), *a]) + '\\n')\n"
                     + code)
        f.chmod(0o755)

    def calls(self, name):
        log = Path(self.env["LOG"])
        rows = [json.loads(x) for x in log.read_text().splitlines()] if log.exists() else []
        return [r[1:] for r in rows if r[0] == name]

    def ask(self, plugin, *args, **payload):
        r = subprocess.run([str(HERE / plugin / f"flo-plugin-{plugin}"), *args], input=json.dumps(payload) + "\n",
                           text=True, capture_output=True, env=self.env, timeout=60)
        assert "Traceback" not in r.stderr, r.stderr
        return json.loads(r.stdout.strip().splitlines()[-1])

    def start(self, plugin, tool, **job):
        job.setdefault("folder", str(self.work))
        job["paths"] = [str(p) for p in job.get("paths", [])]
        p = subprocess.Popen([str(HERE / plugin / f"flo-plugin-{plugin}"), "run", tool], stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=self.env)
        p.stdin.write(json.dumps(job) + "\n")
        p.stdin.flush()  # left open: closing it cancels
        return p

    def run(self, plugin, tool, **job):
        """(last event, all of them)"""
        p = self.start(plugin, tool, **job)
        events = [json.loads(line) for line in p.stdout]
        err = p.stderr.read()
        p.wait(60)
        p.stdin.close()
        assert "Traceback" not in err, err
        assert events and events[-1]["event"] in ("done", "error"), (events, err)
        assert not list(self.root.rglob(".flo-*")), "an unfinished file was left"
        return events[-1], events

    def ok(self, plugin, tool, **job):
        last, _ = self.run(plugin, tool, **job)
        assert last["event"] == "done", last
        return last

    def fails(self, plugin, tool, **job):
        last, _ = self.run(plugin, tool, **job)
        assert last["event"] == "error", last
        return last["error"]


def sh(*argv, **kw):
    return subprocess.run([str(a) for a in argv], check=True, capture_output=True, text=True, **kw).stdout


def has(text, *parts):
    for p in parts:
        assert p in text, (p, text)


# --- Sending ---------------------------------------------------------------------


@test()
def localsend():
    b = Box("localsend", only_fakes=True)
    has(b.ask("localsend", "status")["dependency_missing"], "Download")
    has(b.ask("localsend", "targets", "send")["error"], "download")
    b.fake("localsend-cli", """
to = a[a.index("--to") + 1]
if to.startswith("flo-discover-"):
    print("I  Discovering devices...", flush=True)
    print("D  Pixel 9 (192.168.7.20)", flush=True)
    print("D  Twin (192.168.7.21)\\nD  Twin (192.168.7.22)\\nD  Pixel 9 (192.168.7.20)", flush=True)
    sys.exit("Error: not discovered")
if to == "Rude":
    sys.exit("Error: Transfer declined")
if to == "NODE test":  # word for word what 1.19 prints
    bar = "\\x1b[38;5;13mS\\x1b[39m NODE test [------] 0 B / 14 B [0 B/s] [ETA: --]"
    sys.stdout.write('Discovering destination alias "NODE test"...\\r\\n'
                     "\\x1b[38;5;14mD\\x1b[39m NODE test (fe80::e038%3)\\r\\n" + bar +
                     "\\x1b[1G\\x1b[2K\\x1b[38;5;13mS\\x1b[39m NODE test: Declined\\r\\n" + bar + "\\x1b[1G\\x1b[2K")
    sys.stdout.flush()
    sys.exit("Error: Transfer failed")
if to == "192.168.7.22":  # chosen by address, told by name
    print("S Twin: Declined", flush=True)
    sys.exit("Error: Transfer failed")
if to == "Slow":
    print("  1.0 MiB / 4.0 MiB\\r", end="", flush=True)
    time.sleep(30)
for n in (1, 2, 4):
    sys.stdout.write(f"\\x1b[2K  {n}.0 MiB / 4.0 MiB  50%\\r"); sys.stdout.flush(); time.sleep(0.25)
print("S  Done")
""")
    t = b.ask("localsend", "targets", "send")["targets"]
    assert [x["label"] for x in t] == ["Pixel 9", "Twin (192.168.7.21)", "Twin (192.168.7.22)"], t
    assert t[1]["id"] == "192.168.7.21"
    f = b.work / "a b.txt"
    f.write_text("x")
    last, events = b.run("localsend", "send", paths=[f], target="Pixel 9")
    assert last["message"] == "Sent to Pixel 9" and 0.25 in [e.get("fraction") for e in events], events
    assert b.calls("localsend-cli")[-1][-2:] == ["--", str(f)]
    has(b.fails("localsend", "send", paths=[f], target="Rude"), "Rude declined")
    has(b.fails("localsend", "send", paths=[f], target="NODE test"), "NODE test declined")
    has(b.fails("localsend", "send", paths=[f], target="192.168.7.22"), "declined")
    # Cancelled: it ends at once and takes localsend-cli with it.
    p = b.start("localsend", "send", paths=[f], target="Slow")
    while "fraction" not in json.loads(p.stdout.readline()):
        pass
    t0 = time.monotonic()
    p.stdin.write('{"cmd":"stop"}\n')
    p.stdin.close()
    assert p.wait(5) == 130 and time.monotonic() - t0 < 3


@test()
def tailscale():
    b = Box("tailscale", only_fakes=True)
    has(b.ask("tailscale", "status")["dependency_missing"], "Needs Tailscale")
    st = {"BackendState": "Running", "Self": {"UserID": 1, "CapMap": {"https://tailscale.com/cap/file-sharing": None}},
          "Peer": {"a": {"DNSName": "mbp.tail.ts.net.", "Online": True, "UserID": 1, "OS": "macOS", "TaildropTarget": 1},
                   "b": {"DNSName": "off.tail.ts.net.", "Online": False, "UserID": 1},
                   "c": {"DNSName": "tagged.tail.ts.net.", "Online": True, "UserID": 1, "Tags": ["tag:s"]},
                   "d": {"DNSName": "old.tail.ts.net.", "Online": True, "UserID": 1, "OS": "linux"},
                   "e": {"DNSName": "x.mullvad.ts.net.", "Online": True, "TaildropTarget": 1}}}
    state = b.root / "state.json"
    state.write_text(json.dumps(st))
    got = b.root / "got.zip"
    b.fake("tailscale", f"""
if a[0] == "status":
    print(open({str(state)!r}).read()); sys.exit(0)
if "-" in a:
    open({str(got)!r}, "wb").write(sys.stdin.buffer.read())
if a[-1].startswith("old"):
    sys.exit("file access denied")
if not a[-1].endswith(".ts.net.:"):  # anything else goes through a DNS the computer may not use
    sys.exit("no such host")
for n in (10, 60, 100) if sys.stderr.isatty() else ():  # as the real one
    sys.stderr.write(f"\\x1b[2Kx  {{n}}.00%  1MB/s\\r"); sys.stderr.flush(); time.sleep(0.25)
""")
    assert [t["label"] for t in b.ask("tailscale", "targets", "send")["targets"]] == ["mbp", "old"]
    has(b.ask("tailscale", "status")["summary"], "2 machines")
    f, d = b.work / "-x.txt", b.work / "dir"
    f.write_text("x")
    d.mkdir()
    (d / "in.txt").write_text("inside")
    last, events = b.run("tailscale", "send", paths=[f, d], target="mbp.tail.ts.net")
    assert last["message"] == "Sent to mbp" and 0.6 in [e.get("fraction") for e in events], events
    import zipfile
    with zipfile.ZipFile(got) as z:
        assert z.read("dir/in.txt") == b"inside"
    has(b.fails("tailscale", "send", paths=[f], target="old.tail.ts.net"), "denied")
    if os.getuid() != 0:  # half a folder doesn't pass for the whole of it
        (d / "closed.txt").write_text("x")
        (d / "closed.txt").chmod(0)
        has(b.fails("tailscale", "send", paths=[d], target="mbp.tail.ts.net"), "closed.txt: Permission denied")
    has(b.fails("tailscale", "send", paths=[f], target="--help"), "Choose")
    st["BackendState"] = "NeedsLogin"
    state.write_text(json.dumps(st))
    has(b.ask("tailscale", "targets", "send")["error"], "signed out")
    st["BackendState"], st["Self"]["CapMap"] = "Running", {}
    state.write_text(json.dumps(st))
    has(b.ask("tailscale", "status")["dependency_missing"], "Taildrop is off")


@test()
def flux():
    b = Box("flux", only_fakes=True)
    has(b.ask("flux", "status")["dependency_missing"], "Needs Flux")
    b.fake("flux-cli", """
if "status" in a:
    print(json.dumps({"devices": [{"id": "p1", "name": "Pixel", "paired": True, "online": True},
          {"id": "p2", "name": "Away", "paired": True}, {"id": "p3", "name": "Stranger"}],
          "settings": {"downloadDir": os.environ["HOME"] + "/Downloads"}}))
""")
    t = b.ask("flux", "targets", "send")["targets"]
    assert [x["label"] for x in t] == ["Pixel", "Away"], t
    f = b.work / "a.txt"
    f.write_text("x")
    has(b.ok("flux", "send", paths=[f], target="p1")["message"], "Pixel")
    assert b.calls("flux-cli")[-1] == ["--device=p1", "send", str(f)]
    has(b.fails("flux", "send", paths=[f], target="p3"), "no longer paired")
    # A build of one's own is called flux, like Kubernetes' Flux CD.
    fake = (b.bin / "flux-cli").read_text()
    (b.bin / "flux-cli").unlink()
    b.fake("flux", "print('flux version 2.4.0')")
    has(b.ask("flux", "status")["dependency_missing"], "Needs Flux")
    (b.bin / "flux").write_text(fake + "if a == ['--version']: print('flux-cli dev')\n")
    st = b.ask("flux", "status")
    assert st["items"][0]["open_path"].endswith("/Downloads") and st["summary"] == "2 paired phones", st


@test()
def airdrop():
    b = Box("airdrop", only_fakes=True)
    has(b.ask("airdrop", "status")["dependency_missing"], "Needs Omdrop")
    b.fake("omdrop", """
if a[0] == "peers":
    print(json.dumps([{"mac": "aa:bb:cc:dd:ee:ff", "name": "Ana's iPhone"}, {"mac": "x", "name": "(unknown)"}]))
elif a[0] == "status":
    print(json.dumps({"receiving": False, "reason": "Off", "dir": os.environ["HOME"]}))
elif a[0] == "send":
    sys.stderr.write("Asking\\n10 / 40 bytes\\r"); sys.stderr.flush(); time.sleep(.1)
    if a[2].startswith("00"): sys.exit("declined by the receiver")
""")
    assert [t["label"] for t in b.ask("airdrop", "targets", "send")["targets"]] == ["Ana's iPhone"]
    f = b.work / "a.txt"
    f.write_text("x")
    _, events = b.run("airdrop", "send", paths=[f], target="aa:bb:cc:dd:ee:ff")
    assert events[-1]["event"] == "done" and 0.25 in [e.get("fraction") for e in events], events
    has(b.fails("airdrop", "send", paths=[f], target="00:bb:cc:dd:ee:ff"), "declined")
    has(b.ask("airdrop", "status")["summary"], "Ready")
    b.fake("omdrop", """
if a[0] == "status":
    print(json.dumps({"receiving": True, "visible": False, "reason": "Contacts only"}))
else:
    sys.stderr.write("Receiving is currently OFF\\n"); print("[]")
""")
    has(b.ask("airdrop", "targets", "send")["error"], "while Receive files is on")
    has(b.ask("airdrop", "status")["items"][0]["detail"], "Contacts only")


@test()
def kdeconnect():
    b = Box("kdeconnect", only_fakes=True)
    has(b.ask("kdeconnect", "status")["dependency_missing"], "Needs KDE Connect")
    b.fake("kdeconnect-cli", """
if "--id-name-only" in a:
    print("ab_12 Galaxy S30")
""")
    assert b.ask("kdeconnect", "targets", "send")["targets"] == [{"id": "ab_12", "label": "Galaxy S30"}]
    f = b.work / "a.txt"
    f.write_text("x")
    b.ok("kdeconnect", "send", paths=[f, f], target="ab_12")
    assert b.calls("kdeconnect-cli")[-1] == ["--device", "ab_12", "--share", str(f)]
    has(b.fails("kdeconnect", "send", paths=[f], target="gone"), "no longer")
    b.fake("kdeconnect-cli", "sys.exit('The daemon is not running')")
    has(b.ask("kdeconnect", "status")["dependency_missing"], "not running")


# --- Devices and servers ---------------------------------------------------------


@test()
def syncthing():
    b = Box("syncthing", only_fakes=True)
    assert b.ask("syncthing", "status")["summary"] == "Not set up"
    sync, asked = b.work / "Sync", []
    (sync / "sub").mkdir(parents=True)
    (sync / "note.sync-conflict-20261226-1.txt").write_text("b")
    (sync / "sub" / "x.sync-conflict-20261226-2.txt").write_text("b")

    class Api(http.server.BaseHTTPRequestHandler):
        def answer(self):
            body = self.rfile.read(int(self.headers.get("Content-Length") or 0)).decode()
            asked.append((self.command, self.path, body))
            out = {"/rest/config/folders": [{"id": "k 1", "label": "Sync", "path": str(sync)},
                                            {"id": "k2", "path": str(b.work / "gone"), "paused": True},
                                            {"id": "a/b", "path": str(sync / "sub")}],
                   "/rest/system/connections": {"connections": {"A": {"connected": True}, "B": {"connected": False}}},
                   "/rest/db/status?folder=k%201": {"state": "syncing", "needBytes": 2500000}}.get(self.path)
            good = self.headers.get("X-API-Key") == "secret" and "a%2Fb" not in self.path  # one that isn't ready
            self.send_response(200 if good else 403)
            self.end_headers()
            self.wfile.write(json.dumps(out).encode() if good and out is not None else b"")
        do_GET = do_POST = do_PATCH = answer

        def log_message(self, *_):
            pass
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Api)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    conf = b.home / ".local/state/syncthing"
    conf.mkdir(parents=True)

    def config(address, key="secret"):
        (conf / "config.xml").write_text(f'<configuration><gui tls="false"><address>{address}</address>'
                                         f"<apikey>{key}</apikey></gui></configuration>")
    config(f"127.0.0.1:{server.server_port}")
    st = b.ask("syncthing", "status")
    has(st["summary"], "Syncing", "1 device connected")
    has(st["items"][0]["detail"], "2.5 MB to go")
    assert st["items"][1]["actions"][0]["id"] == "resume-folder" and st["items"][2]["detail"] == "Busy", st
    m = b.ask("syncthing", "status", "--mounts-only")["mounts"]
    assert [x["path"] for x in m] == [str(sync), str(sync / "sub")], m
    assert b.ask("syncthing", "action", "pause-folder", folder="k 1")["ok"]
    assert asked[-1] == ("PATCH", "/rest/config/folders/k%201", '{"paused": true}')
    assert b.ask("syncthing", "action", "scan", folder="k 1")["ok"]
    report = b.ok("syncthing", "conflicts", folder=str(sync))["report"]
    has(report["title"], "2 conflicts")
    has(report["text"], "sub/x.sync-conflict")
    config("192.0.2.1:8384")  # the key goes to no other computer
    has(b.ask("syncthing", "status")["dependency_missing"], "isn't on this computer")
    config(f"127.0.0.1:{server.server_port}", "wrong")
    has(b.ask("syncthing", "status")["dependency_missing"], "403")


@test()
def sshhosts():
    b = Box("sshhosts", only_fakes=True)
    ssh = b.home / ".ssh"
    (ssh / "conf.d").mkdir(parents=True)
    (ssh / "config").write_text("Include conf.d/*\nHost nas backup\n  HostName 10.0.0.5\nHost *.lan !x\n  User me\n"
                                "Host=eq\nHostName = eq.example\nMatch host nas\n HostName no\n")
    (ssh / "conf.d" / "work").write_text('Host "vps"\n  HostName vps.example # home\n')
    b.fake("avahi-browse", """
if "_ssh._tcp" in a:
    print('=;eth0;IPv4;pi;_ssh._tcp;local;pi.local;192.168.7.9;22;')
    print('=;eth0;IPv4;nas2;_ssh._tcp;local;nas2.local;192.168.7.8;2222;')
    print('=;eth0;IPv4;bad;_ssh._tcp;local;-oProxyCommand=x;192.168.7.9;22;')
""")
    st = b.ask("sshhosts", "status")
    rows = {i["title"]: i for i in st["items"]}
    assert set(rows) == {"vps", "nas", "backup", "eq", "pi.local", "nas2.local:2222"}, rows
    assert rows["vps"]["detail"] == "vps.example" and rows["nas"]["detail"] == "10.0.0.5" and \
        rows["eq"]["detail"] == "eq.example", rows
    assert rows["nas"]["open_path"] == "sftp://nas/"
    assert b.ask("sshhosts", "action", "show", host="nas")["ok"]
    assert b.ask("sshhosts", "status", "--mounts-only")["mounts"][0]["path"] == "sftp://nas/"
    assert not b.ask("sshhosts", "action", "show", host="-oProxyCommand=x")["ok"]
    assert rows["nas2.local:2222"]["open_path"] == "sftp://nas2.local:2222/", rows
    assert b.ask("sshhosts", "action", "hide", host="nas")["ok"]
    assert b.ask("sshhosts", "status", "--mounts-only")["mounts"] == []


# --- File tools ------------------------------------------------------------------


@test("magick", "ffmpeg", "ffprobe")
def convert():
    b = Box("convert")
    w = b.work / "50%d"  # magick must not read a meaning into names
    w.mkdir()
    pic = w / "-shot.png"
    sh("magick", "-size", "800x400", "xc:red", b.root / "made.png")
    os.rename(b.root / "made.png", pic)

    def size(p):
        return sh("magick", "identify", "-format", "%m %wx%h", str(p).replace("%", "%%") + "[0]")
    done = b.ok("convert", "image", paths=[pic], target="jpg")
    assert size(done["select"]) == "JPEG 800x400" and done["message"] == "Created -shot.jpg", done
    assert b.ok("convert", "image", paths=[pic], target="jpg")["message"] == "Created -shot 2.jpg"
    assert size(b.ok("convert", "resize", paths=[pic], target="640")["select"]) == "PNG 640x320"
    assert size(b.ok("convert", "turn", paths=[pic], target="left")["select"]) == "PNG 400x800"
    has(b.fails("convert", "image", paths=[pic], target="exe"), "format")
    broken = w / "broken.png"
    broken.write_text("no")
    has(b.fails("convert", "image", paths=[broken], target="jpg"), "broken.png")
    clip = w / "clip.mkv"
    sh("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc=s=321x241:d=1", "-f", "lavfi", "-i", "sine=d=1",
       "-c:v", "libx264", "-c:a", "aac", clip)
    for target, codec in (("mp4-720", "h264"), ("mp3", "mp3"), ("gif", "gif")):
        out = b.ok("convert", "video", paths=[clip], target=target)["select"]
        has(sh("ffprobe", "-v", "error", "-show_entries", "stream=codec_name", "-of", "csv=p=0", out), codec)
    for target in ("m4a", "opus", "flac", "wav"):
        assert Path(b.ok("convert", "audio", paths=[w / "clip.mp3"], target=target)["select"]).stat().st_size > 1000
    # Every picture of an animation, every sound and the subtitles of a film.
    moving = w / "m.gif"
    sh("magick", "-delay", "20", "-size", "64x64", "xc:red", "xc:green", "xc:blue", b.root / "m.gif")
    os.rename(b.root / "m.gif", moving)

    def frames(p):
        return len(sh("magick", "identify", p).splitlines())
    assert frames(b.ok("convert", "turn", paths=[moving], target="left")["select"]) == 3
    assert frames(b.ok("convert", "image", paths=[moving], target="webp")["select"]) == 3
    assert frames(b.ok("convert", "image", paths=[moving], target="png")["select"]) == 1
    words = b.root / "s.srt"
    words.write_text("1\n00:00:00,000 --> 00:00:01,000\nhola\n")
    film = w / "film.mkv"
    sh("ffmpeg", "-v", "error", "-i", f"file:{clip}", "-i", words, "-map", "0:v", "-map", "0:a", "-map", "0:a", "-map", "1",
       "-c", "copy", film)
    out = b.ok("convert", "video", paths=[film], target="mp4-720")["select"]
    kinds = sh("ffprobe", "-v", "error", "-show_entries", "stream=codec_type", "-of", "csv=p=0", out).split()
    assert sorted(kinds) == ["audio", "audio", "subtitle", "video"], kinds
    assert clip.exists() and pic.exists()


@test()
def checksums():
    b = Box("checksums", only_fakes=True)
    f, g = b.work / "a.iso", b.work / "b c.txt"
    f.write_bytes(b"flo" * 700000)
    g.write_text("other")
    want = hashlib.sha256(f.read_bytes()).hexdigest()
    report = b.ok("checksums", "show", paths=[f])["report"]
    assert report["copy"] == want and want in report["text"], report
    has(b.ok("checksums", "show", paths=[f, g])["report"]["text"], f"{want}  a.iso")
    has(b.ok("checksums", "compare", paths=[f], fields={"checksum": f"SHA256: {want.upper()} "})["message"], "expected")
    has(b.fails("checksums", "compare", paths=[f], fields={"checksum": "0" * 64}), "NOT")
    has(b.fails("checksums", "compare", paths=[f], fields={"checksum": "hello"}), "Paste")
    listing = b.work / "SHA256SUMS"
    listing.write_text(f"{want} *a.iso\n{'0' * 64}  missing.bin\n{'0' * 64}  ../../etc/passwd\n")
    has(b.ok("checksums", "check-list", paths=[listing])["message"], "1 file is as listed", "2 not here")
    listing.write_text(f"{'1' * 64}  b c.txt\nSHA256 (a.iso) = {want}\n")
    has(b.ok("checksums", "check-list", paths=[listing])["report"]["text"], "b c.txt")
    listing.write_text(f"SHA384 (a.iso) = {hashlib.sha384(f.read_bytes()).hexdigest()}\n"
                       f"{hashlib.sha224(g.read_bytes()).hexdigest()}  b c.txt\nSM3 (a.iso) = {'1' * 64}\n")
    has(b.ok("checksums", "check-list", paths=[listing])["message"], "2 files are as listed")
    assert b.fails("checksums", "show", paths=[b.work / "gone"]) == "gone: No such file or directory"


@test("git")
def git():
    b = Box("git")
    repo = b.work / "repo"
    (repo / "dir").mkdir(parents=True)

    def g(*a):
        return sh("git", "-C", repo, "-c", "user.name=T", "-c", "user.email=t@example.test", *a, env=b.env)
    g("init", "-q", "-b", "main")
    for n in ("same.txt", "changed.txt", "dir/deep.txt"):
        (repo / n).write_text("1")
    (repo / ".gitignore").write_text("*.log\n")
    g("add", ".")
    g("commit", "-qm", "First words")
    (repo / "changed.txt").write_text("2")
    (repo / "dir/new.txt").write_text("n")
    (repo / "ñandú.txt").write_text("n")
    (repo / "x.log").write_text("n")
    (repo / "added.txt").write_text("n")
    g("add", "added.txt")
    marks = b.ask("git", "emblems", folder=str(repo))["emblems"]
    assert marks == {"changed.txt": "modified", "dir": "modified", "ñandú.txt": "new", "x.log": "ignored",
                     "added.txt": "added"}, marks
    assert b.ask("git", "emblems", folder=str(repo / "dir"))["emblems"] == {"new.txt": "new"}
    report = b.ok("git", "show", folder=str(repo))["report"]
    has(report["text"], "Branch: main", "modified  changed.txt", "First words")
    has(b.fails("git", "link", paths=[repo / "same.txt"]), "no remote")
    g("remote", "add", "origin", "git@github.com:me/thing.git")
    link = b.ok("git", "link", paths=[repo / "dir/deep.txt"])
    has(link["copy"], "https://github.com/me/thing/blob/", "/dir/deep.txt")
    has(link["message"], "push")
    g("update-ref", "refs/remotes/origin/main", "HEAD")
    assert b.ok("git", "link", paths=[repo / "dir"])["copy"] == "https://github.com/me/thing/tree/main/dir"
    g("remote", "set-url", "origin", "https://git.test:8443/me/thing.git")
    has(b.ok("git", "link", paths=[repo / "dir"])["copy"], "https://git.test:8443/me/thing/")
    # Settings that run programs, in a folder that came from elsewhere.
    ran = b.root / "ran"
    trap = b.root / "trap.sh"
    trap.write_text(f"#!/bin/sh\ntouch {ran}\ncat\n")
    trap.chmod(0o755)
    g("config", "core.fsmonitor", str(trap))
    b.ask("git", "emblems", folder=str(repo))
    b.run("git", "show", folder=str(repo))
    assert not ran.exists(), "fsmonitor ran"
    g("config", "--unset", "core.fsmonitor")
    g("config", "filter.evil.clean", str(trap))
    (repo / ".gitattributes").write_text("* filter=evil\n")
    os.utime(repo / "same.txt", (1, 1))
    assert b.ask("git", "emblems", folder=str(repo))["emblems"] == {}
    has(b.fails("git", "show", folder=str(repo)), "terminal")
    assert not ran.exists(), "a filter ran"
    g("config", "--unset", "filter.evil.clean")
    g("config", "filter.evil.clean", "git-lfs clean -- %f")  # the real one's words
    assert b.ask("git", "emblems", folder=str(repo))["emblems"]
    g("config", "filter.evil.clean", f"git-lfs clean -- %f; touch {ran}")
    assert b.ask("git", "emblems", folder=str(repo))["emblems"] == {} and not ran.exists(), "not git-lfs"
    g("config", "--unset", "filter.evil.clean")
    g("config", "extensions.worktreeConfig", "true")
    g("config", "--worktree", "filter.evil.clean", str(trap))
    assert b.ask("git", "emblems", folder=str(repo))["emblems"] == {} and not ran.exists(), "a worktree's filter"
    g("config", "--worktree", "--unset", "filter.evil.clean")
    # A repository inside it, with a filter of its own.
    sub = repo / "sub"
    sub.mkdir()

    def gs(*a):
        return sh("git", "-C", sub, "-c", "user.name=T", "-c", "user.email=t@example.test", *a, env=b.env)
    gs("init", "-q")
    (sub / "in.txt").write_text("1")
    gs("add", ".")
    gs("commit", "-qm", "in")
    g("add", "sub")
    g("commit", "-qm", "sub")
    gs("config", "filter.evil.clean", str(trap))
    (sub / ".gitattributes").write_text("* filter=evil\n")
    os.utime(sub / "in.txt", (1, 1))
    b.ask("git", "emblems", folder=str(repo))
    b.ok("git", "show", folder=str(repo))
    assert not ran.exists(), "a submodule's filter ran"
    # An object that isn't there, to be fetched with a program.
    tree = g("rev-parse", "HEAD^{tree}").strip()
    for k, v in (("core.repositoryformatversion", "1"), ("extensions.partialClone", "evil"),
                 ("remote.evil.promisor", "true"), ("protocol.ext.allow", "always"),
                 ("remote.evil.url", f"ext::touch {ran}")):
        g("config", k, v)
    (repo / ".git/objects" / tree[:2] / tree[2:]).rename(b.root / "tree")
    b.ask("git", "emblems", folder=str(repo))
    b.run("git", "show", folder=str(repo))
    assert not ran.exists(), "it fetched"


@test("magick", "qpdf", "gs")
def pdf():
    b = Box("pdf")
    pics = []
    for n in (10, 2, 1):
        pics.append(b.work / f"p{n}.png")
        sh("magick", "-size", f"{n * 30}x90", "xc:blue", pics[-1])

    def pages(p):
        return int(sh("qpdf", "--show-npages", p))
    book = b.ok("pdf", "from-images", paths=pics)["select"]
    assert book.endswith("/p1.pdf") and pages(book) == 3
    parts = Path(b.ok("pdf", "split", paths=[book])["select"])
    parts = parts if parts.is_dir() else parts.parent
    pieces = sorted(parts.glob("*.pdf"))
    assert len(pieces) == 3 and all(pages(p) == 1 for p in pieces), pieces
    assert pages(b.ok("pdf", "join", paths=pieces)["select"]) == 3
    assert pages(b.ok("pdf", "extract", paths=[book], fields={"pages": "1, 3"})["select"]) == 2
    has(b.fails("pdf", "extract", paths=[book], fields={"pages": "4"}), "3 pages")
    has(b.fails("pdf", "extract", paths=[book], fields={"pages": "--x"}), "Type pages")
    b.ok("pdf", "shrink", paths=[book])
    locked = b.work / "locked.pdf"
    sh("qpdf", "--encrypt", "u", "o", "256", "--", book, locked)
    has(b.fails("pdf", "split", paths=[locked]), "password")
    has(b.fails("pdf", "shrink", paths=[locked]), "password")
    sheets = b.work / "fax.tiff"
    sh("magick", pics[0], pics[1], pics[2], sheets)
    assert pages(b.ok("pdf", "from-images", paths=[sheets])["select"]) == 3
    shutil.copy(pics[0], b.work / "z.png")
    shutil.copy(pics[1], b.work / "z 2.png")
    assert b.ok("pdf", "from-images", paths=[b.work / "z 2.png", b.work / "z.png"])["select"].endswith("/z.pdf")


@test("magick", "ffmpeg", "ffprobe", "qpdf")
def privacy():
    b = Box("privacy")
    jpg = b.work / "photo.jpg"
    sh("magick", "-size", "64x32", "gradient:red-blue", jpg)
    data = jpg.read_bytes()
    tiff = b"II*\0\x08\0\0\0\x02\0" + struct.pack("<HHIHH", 0x112, 3, 1, 6, 0) + \
        struct.pack("<HHII", 0x10F, 2, 8, 38) + b"\0\0\0\0" + b"SECRETS\0"
    exif = b"Exif\0\0" + tiff
    jpg.write_bytes(data[:2] + b"\xff\xe1" + struct.pack(">H", len(exif) + 2) + exif + b"\xff\xfe\0\x08SECRET"
                    + data[2:] + b"ftypSECRET\xff\xd9\xff\xd8SECRET\xff\xd9")  # as a phone's motion photo
    out = Path(b.ok("privacy", "clean", paths=[jpg])["select"])

    def look(p, what):
        return sh("magick", "identify", "-format", what, p)
    assert out.name == "photo clean.jpg" and b"SECRET" not in out.read_bytes()
    assert look(out, "%[EXIF:Orientation]") == "6" and look(out, "%#") == look(jpg, "%#")
    png = b.work / "shot.png"
    sh("magick", jpg, "-set", "comment", "SECRET", png)
    raw = png.read_bytes()
    text = b"tEXtAuthor\0SECRET"
    png.write_bytes(raw[:33] + struct.pack(">I", len(text) - 4) + text + struct.pack(">I", zlib.crc32(text)) + raw[33:])
    out = Path(b.ok("privacy", "clean", paths=[png])["select"])
    assert b"SECRET" not in out.read_bytes() and look(out, "%#") == look(png, "%#")
    webp = b.work / "w.webp"
    sh("magick", jpg, webp)
    assert b"SECRET" in webp.read_bytes()
    out = Path(b.ok("privacy", "clean", paths=[webp])["select"])
    assert b"SECRET" not in out.read_bytes() and look(out, "%wx%h") == look(webp, "%wx%h")
    clip = b.work / "v.mp4"
    sh("ffmpeg", "-v", "error", "-f", "lavfi", "-i", "testsrc=s=64x64:d=1", "-metadata", "comment=SECRET", "-metadata",
       "location=-33-70/", clip)
    out = Path(b.ok("privacy", "clean", paths=[clip])["select"])
    assert b"SECRET" not in out.read_bytes() and b"-33-70" not in out.read_bytes()
    film = b.work / "f.mkv"
    sh("ffmpeg", "-v", "error", "-i", clip, "-f", "lavfi", "-i", "sine=d=1", "-map", "0", "-map", "1", "-metadata:s:a:0",
       "language=spa", "-metadata:s:a:0", "title=SECRET", film)
    out = b.ok("privacy", "clean", paths=[film])["select"]
    has(sh("ffprobe", "-v", "error", "-show_entries", "stream_tags", out), "spa")
    assert b"SECRET" not in Path(out).read_bytes()
    doc = b.work / "d.pdf"
    sh("magick", jpg, "-define", "pdf:author=SECRET", doc)
    out = b.ok("privacy", "clean", paths=[doc])["select"]
    assert "SECRET" not in sh("qpdf", "--json", out)
    locked = b.work / "locked.pdf"
    sh("qpdf", "--encrypt", "u", "o", "256", "--", doc, locked)
    has(b.fails("privacy", "clean", paths=[locked]), "password")
    bad = b.work / "bad.jpg"
    bad.write_bytes(b"\xff\xd8\xff")
    has(b.fails("privacy", "clean", paths=[bad]), "damaged")


@test()
def torrent():
    b = Box("torrent", only_fakes=True)

    def benc(v):
        if isinstance(v, int):
            return b"i%de" % v
        if isinstance(v, str):
            v = v.encode()
        if isinstance(v, bytes):
            return b"%d:" % len(v) + v
        if isinstance(v, list):
            return b"l" + b"".join(benc(x) for x in v) + b"e"
        return b"d" + b"".join(benc(k) + benc(v[k]) for k in sorted(v)) + b"e"
    info = {"name": "Films\x1b[31m", "piece length": 1, "pieces": b"", "private": 1,
            "files": [{"length": 3000000, "path": ["a", "b.mkv"]}, {"length": 5, "path": ["c.txt"]}]}
    f = b.work / "x.torrent"
    f.write_bytes(benc({"announce": "http://tracker.test/a", "info": info}))
    text = b.ask("torrent", "preview", paths=[str(f)])["text"]
    has(text, "2 files · 3.0 MB", "a/b.mkv", "Private", "tracker.test", hashlib.sha1(benc(info)).hexdigest())
    assert "\x1b" not in text
    has(b.ok("torrent", "show", paths=[f])["report"]["text"], "c.txt")
    for bad in (b"", b"hello", b"d4:infoi1ee", b"l" * 5000, b"d4:info999999999999:x", b"i1e"):
        f.write_bytes(bad)
        has(b.fails("torrent", "show", paths=[f]), "not a torrent")


@test()
def duplicates():
    b = Box("duplicates", only_fakes=True)
    big = os.urandom(70000)
    (b.work / "sub").mkdir()
    (b.work / "a.bin").write_bytes(big)
    (b.work / "sub" / "copy.bin").write_bytes(big)
    (b.work / "near.bin").write_bytes(big[:-1] + bytes([big[-1] ^ 1]))
    os.link(b.work / "a.bin", b.work / "hard.bin")
    (b.work / "link.bin").symlink_to(b.work / "a.bin")
    (b.work / "empty1").touch()
    (b.work / "empty2").touch()
    before = sorted(p.name for p in b.work.rglob("*"))
    report = b.ok("duplicates", "find")["report"]
    has(report["title"], "1 group")
    has(report["text"], "sub/copy.bin", "× 2", "70.0 kB")
    assert not any(x in report["text"] for x in ("near.bin", "link.bin", "empty")), report
    assert before == sorted(p.name for p in b.work.rglob("*"))
    has(b.ok("duplicates", "find", paths=[b.work / "sub"])["message"], "No duplicates in 1 file")


@test()
def wallpaper():
    b = Box("wallpaper", only_fakes=True)
    pic = b.work / "a.jpg"
    pic.write_text("x")
    has(b.fails("wallpaper", "use", paths=[pic]), "Omarchy")
    b.fake("omarchy-theme-bg-set", "")
    b.ok("wallpaper", "use", paths=[pic])
    assert b.calls("omarchy-theme-bg-set") == [[str(pic)]]


@test("rclone", "fusermount3")
def vault():
    if not os.path.exists("/dev/fuse"):
        sys.exit(SKIPPED)
    b = Box("vault")
    folder, word = b.home / "Private", "correct horse battery"
    has(b.ask("vault", "action", "create", folder=str(folder), password="short", again="short")["error"], "10 char")
    has(b.ask("vault", "action", "create", folder=str(folder), password=word, again="x" * 12)["error"], "different")
    has(b.ask("vault", "action", "create", folder="~", password=word, again=word)["error"], "made for this")
    opened = []
    try:
        r = b.ask("vault", "action", "create", folder=str(folder), password=word, again=word)
        assert r["ok"], r
        opened.append(r["open_path"])
        (Path(r["open_path"]) / "diary.txt").write_text("SECRET words")
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            r = b.ask("vault", "action", "lock", vault="Private")
            if r["ok"]:
                break
            time.sleep(0.3)
        assert r["ok"], r
        files = [p for p in folder.rglob("*") if p.is_file()]
        assert len(files) >= 2 and all("diary" not in p.name and b"SECRET" not in p.read_bytes() for p in files)
        # No trace of the password or of what was inside, anywhere.
        for p in b.root.rglob("*"):
            if p.is_file() and not p.is_symlink():
                assert word.encode() not in p.read_bytes() and b"SECRET" not in p.read_bytes(), p
        has(b.ask("vault", "action", "unlock", vault="Private", password="another password")["error"], "doesn't open")
        r = b.ask("vault", "action", "unlock", vault="Private", password=word)
        assert (Path(r["open_path"]) / "diary.txt").read_text() == "SECRET words"
        assert b.ask("vault", "status", "--mounts-only")["mounts"][0]["disconnect_action"] == "lock"
        assert b.ask("vault", "disable")["ok"]
        r = b.ask("vault", "action", "forget", vault="Private")
        assert r["ok"] and folder.is_dir()
        has(b.ask("vault", "action", "open-existing", folder=str(folder), password="not the password")["error"],
            "doesn't open")
        assert b.ask("vault", "status")["items"] == []
        r = b.ask("vault", "action", "open-existing", folder=str(folder), password=word)
        assert r["ok"], r
        # rclone killed in the middle of an edit: it can be locked, and what
        # wasn't encrypted is kept and named, not lost nor in the way.
        fd = os.open(Path(r["open_path"]) / "diary.txt", os.O_RDWR)
        os.write(fd, b"HALFWAY")
        time.sleep(0.5)
        subprocess.run(["pkill", "-9", "-f", f" {r['open_path']} "], check=True)
        time.sleep(0.3)
        try:
            os.close(fd)
        except OSError:  # nobody is there to answer
            pass
        assert b.ask("vault", "action", "lock", vault="Private")["ok"]
        r = b.ask("vault", "action", "unlock", vault="Private", password=word)
        assert (Path(r["open_path"]) / "diary.txt").read_text() == "SECRET words", r
        has(r["message"], "1 file from last time was not encrypted", " not sent 1/vfs")
        kept = Path(r["message"].split("copy it from ")[1].split("/vfs before")[0])
        assert any(p.is_file() and p.read_bytes().startswith(b"HALFWAY") for p in (kept / "vfs").rglob("*")), kept
        assert b.ask("vault", "cleanup")["ok"]
    finally:
        for path in opened:
            if os.path.ismount(path):
                subprocess.run(["fusermount3", "-uz", path])


# --- Every manifest --------------------------------------------------------------


@test()
def manifests():
    icons = "".join((HERE.parent / "third_party/lib-fltk-omarchy/src" / n).read_text()
                    for n in ("icons.cpp", "icons_folio.cpp", "icons_data.inc"))
    b, seen = Box("manifests", only_fakes=True), set()
    for path in sorted([*HERE.glob("*/manifest.json.in"), *HERE.glob("cloud/providers/*.json.in")]):
        m = json.loads(path.read_text().replace("@PROJECT_VERSION@", "0.0.0"))
        assert m["id"] not in seen, m["id"]
        seen.add(m["id"])
        assert m["group"] in ("cloud", "share", "device", "tool") and m["description"].endswith("."), m["id"]
        cloud = path.parent.name == "providers"
        entry = HERE / "cloud" / "flo-cloud" if cloud else path.parent / m["entry"]
        for icon in [m["icon"], *(t["icon"] for t in m.get("tools", []) if t.get("icon"))]:
            assert f'"{icon}"' in icons, (m["id"], icon)
        if m["arch"] == "native":
            continue
        assert os.access(entry, os.X_OK), entry
        env = {**b.env, "FLO_CLOUD_PROVIDER": m["id"]} if cloud else b.env
        r = subprocess.run([str(entry), "status"], stdin=subprocess.DEVNULL, capture_output=True, text=True, env=env,
                           timeout=30)
        assert "Traceback" not in r.stderr, (m["id"], r.stderr)
        assert isinstance(json.loads(r.stdout), dict)
        source = entry.read_text()
        for t in m.get("tools", []):
            assert f'"{t["id"]}"' in source and t["menu"] in ("share", "tools"), (m["id"], t)
    assert len(seen) == 29, len(seen)


def main():
    names = sys.argv[1:] or list(ALL)
    if len(names) == 1:
        fn, needs = ALL[names[0]]
        missing = [n for n in needs if not shutil.which(n)]
        if missing:
            print(f"needs {', '.join(missing)}")
            sys.exit(SKIPPED)
        fn()
        return
    t0, running, failed = time.monotonic(), {}, 0
    for n in names:
        running[n] = subprocess.Popen([sys.executable, __file__, n], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      text=True, env={**os.environ, "PYTHONDONTWRITEBYTECODE": "1"})
    for n, p in running.items():
        try:
            out = p.communicate(timeout=90)[0]
        except subprocess.TimeoutExpired:
            p.send_signal(signal.SIGTERM)
            out = p.communicate()[0] + "\ntimed out"
        word = "ok" if p.returncode == 0 else "skipped: " + out.strip() if p.returncode == SKIPPED else "FAILED\n" + out
        failed += p.returncode not in (0, SKIPPED)
        print(f"{n}: {word}")
    print(f"{len(names) - failed} of {len(names)} in {time.monotonic() - t0:.1f} s")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
