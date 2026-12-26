#!/usr/bin/env python3
"""Tests for flo-cloud with the real rclone against servers of its own on
127.0.0.1, in a private home. Real FUSE mounts when the machine has them.
Leaves its folder in TMPDIR: tests delete no trees."""
import http.server
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "common"))
import rclonekit  # noqa: E402

PLUGIN = HERE / "flo-cloud"
RCLONE = rclonekit.find()
FUSE = os.path.exists("/dev/fuse") and shutil.which("fusermount3")
ROOT = Path(tempfile.mkdtemp(prefix="flo-cloud-")).resolve()
HOME = ROOT / "home"
CLOUD = ROOT / "cloud"  # what the servers serve
for d in (HOME, CLOUD / "docs", ROOT / "bin", ROOT / "runtime"):
    d.mkdir(parents=True)
(CLOUD / "hello.txt").write_text("hello\n")
(CLOUD / "docs" / "a b.txt").write_text("spaces\n")

# "rclone config create" would open a browser: the shim answers for it with
# a remote inside the sandbox, and hands everything else to the real one.
SHIM = ROOT / "bin" / "rclone"
SHIM.write_text(f"""#!/usr/bin/env python3
import json, os, sys
a = sys.argv[1:]
real = {RCLONE!r}
def conf():
    return a[a.index("--config") + 1]
def ask(state, name="", *examples, default=""):
    print(json.dumps({{"State": state, "Option": {{"Name": name, "DefaultStr": default, "Examples": [
        {{"Value": v, "Help": h}} for v, h in examples]}} if name else None, "Error": ""}}))
    sys.exit(0)
def ready(name):
    open(conf(), "w").write(f"[{{name}}]\\ntype = alias\\nremote = {CLOUD}\\n")
    ask("")
if "config" in a and a[a.index("config") + 2].startswith("flo-onedrive-"):  # rclone's own questions, in its order
    name = a[a.index("config") + 2]
    if "create" in a:
        open(conf(), "w").write("x")
        ask("*oauth-islocal,choose_type,,", "config_is_local", ("true", "Yes"), ("false", "No"), default="true")
    state, result = a[a.index("--state") + 1], a[a.index("--result") + 1]
    if state.startswith("*oauth-islocal") and result == "true":
        ask("choose_type_done", "config_type", ("onedrive", "Personal or Business"), ("url", "Site"), default="onedrive")
    if state == "choose_type_done" and result == "onedrive":
        ask("driveid_final", "config_driveid", ("b!1", "OneDrive (personal)"), ("b!2", "Bundles (business)"))
    if state == "driveid_final" and result == "b!2":
        ask("driveid_final_end", "config_drive_ok", ("true", "Yes"), ("false", "No"), default="true")
    if state == "driveid_final_end" and result == "true":
        ready(name)
    print(json.dumps({{"State": "", "Error": "not expected: " + state + " " + result}}))
    sys.exit(0)
if "config" in a and "create" in a:
    name = a[a.index("create") + 1]
    if os.path.exists({str(ROOT / "refuse")!r}):
        sys.exit("2026/12/26 10:00:00 CRITICAL: Failed to create: access_denied")
    open(conf(), "w").write(f"[{{name}}]\\ntype = alias\\nremote = {CLOUD}\\ntoken = {{{{}}}}\\n")
    sys.exit(0)
if "config" in a and "update" in a:
    name = a[a.index("update") + 1]
    if "--continue" not in a:
        ask("2fa_do", "config_2fa")
    elif a[a.index("--result") + 1] == "sms":
        ask("2fa_sms_select", "config_2fa_phone", ("1", "+56 9 11"), ("2", "+56 9 22"))
    elif a[a.index("--state") + 1] == "2fa_sms_select":
        ask("2fa_sms_do" if a[a.index("--result") + 1] == "2" else "bad", "config_2fa")
    elif a[a.index("--result") + 1] != "123456":
        print(json.dumps({{"State": "", "Error": "wrong code"}}))
    else:
        open(conf(), "w").write(f"[{{name}}]\\ntype = alias\\nremote = {CLOUD}\\n")
    sys.exit(0)
if "link" in a:
    print("https://cloud.test/s/" + a[-1].split(":", 1)[1].replace(" ", "%20"))
    sys.exit(0)
os.execv(real, [real] + a)
""")
SHIM.chmod(0o755)
OPENED = ROOT / "opened.txt"
for name in ("xdg-open", "open"):
    (ROOT / "bin" / name).write_text(f'#!/bin/sh\nprintf "%s" "$1" > {OPENED}\n')
    (ROOT / "bin" / name).chmod(0o755)
ENV = {"PATH": f"{ROOT / 'bin'}:{os.environ['PATH']}", "HOME": str(HOME), "XDG_CONFIG_HOME": str(HOME / ".config"),
       "XDG_CACHE_HOME": str(HOME / ".cache"), "XDG_DATA_HOME": str(HOME / ".local/share"),
       "XDG_RUNTIME_DIR": str(ROOT / "runtime"), "LANG": "C.UTF-8", "TMPDIR": str(ROOT)}


def plugin(provider, *args, payload=None):
    r = subprocess.run([str(PLUGIN), *args], input=json.dumps(payload or {}) + "\n", text=True, capture_output=True,
                       env={**ENV, "FLO_CLOUD_PROVIDER": provider}, timeout=120)
    assert "Traceback" not in r.stderr, r.stderr
    return json.loads(r.stdout.strip().splitlines()[-1])


def act(provider, action, **payload):
    return plugin(provider, "action", action, payload=payload)


def job(provider, tool, **payload):
    """Runs a tool as Flo does: stdin stays open until it has finished."""
    p = subprocess.Popen([str(PLUGIN), "run", tool], text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         env={**ENV, "FLO_CLOUD_PROVIDER": provider})
    p.stdin.write(json.dumps(payload) + "\n")
    p.stdin.flush()
    last = json.loads(p.stdout.readlines()[-1])
    p.stdin.close()
    p.wait()
    return last


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


SERVERS = []


def serve(kind, port, *more):
    SERVERS.append(subprocess.Popen([RCLONE, "serve", kind, str(CLOUD), "--addr", f"127.0.0.1:{port}", *more,
                                     "--config", str(ROOT / "none.conf")],
                                    stdout=subprocess.DEVNULL, stderr=open(ROOT / f"{kind}-{port}.log", "w")))
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", port), 0.2).close()
            return
        except OSError:
            time.sleep(0.05)
    raise AssertionError(f"rclone serve {kind} didn't start")


def fake_nextcloud(dav_port):
    """Login Flow v2, the user and share APIs, and WebDAV through rclone."""
    state = {"polls": 0}

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def answer(self, code, obj):
            body = json.dumps(obj).encode()
            self.send_response(code)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def any(self):
            body = self.rfile.read(int(self.headers.get("Content-Length") or 0))
            base = f"http://{self.headers['Host']}"
            if self.command == "PATCH":  # Nextcloud's own: hash the uploaded file again
                self.send_response(204)
                self.end_headers()
            elif self.path.startswith("/remote.php/"):
                req = urllib.request.Request(f"http://127.0.0.1:{dav_port}{self.path}", data=body or None,
                                             method=self.command)
                for key, value in self.headers.items():
                    if key.lower() not in ("host", "content-length", "connection", "accept-encoding"):
                        req.add_header(key, value)
                try:
                    r = urllib.request.urlopen(req)
                except urllib.error.HTTPError as e:
                    r = e
                data = r.read()
                self.send_response(r.status)
                for key, value in r.headers.items():
                    if key.lower() not in ("content-length", "transfer-encoding", "connection", "date"):
                        self.send_header(key, value)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                if self.command != "HEAD":
                    self.wfile.write(data)
            elif self.path == "/index.php/login/v2":
                other = "http://evil.test" if state.get("evil") else base
                self.answer(200, {"poll": {"token": "tok", "endpoint": other + "/poll"}, "login": base + "/flow"})
            elif self.path == "/poll":
                state["polls"] += 1
                if state["polls"] < 2:
                    self.answer(404, [])
                else:
                    self.answer(200, {"server": base, "loginName": "ana@example.com", "appPassword": "app-pass"})
            elif self.path.startswith("/ocs/v2.php/"):
                import base64
                if self.headers.get("Authorization") != "Basic " + base64.b64encode(b"ana@example.com:app-pass").decode():
                    self.answer(401, {})
                elif "shares" in self.path:
                    state["shared"] = body.decode()
                    self.answer(200, {"ocs": {"data": {"url": base + "/s/abc"}}})
                else:
                    self.answer(200, {"ocs": {"data": {"id": "ana"}}})
            else:
                self.answer(404, {})

        do_GET = do_POST = do_PUT = do_DELETE = do_HEAD = do_PROPFIND = do_MKCOL = do_MOVE = do_PROPPATCH = \
            do_PATCH = any

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server.server_address[1], state


def mode(path):
    return oct(path.stat().st_mode & 0o777)


def conf_dir(provider):
    return HOME / ".config/flo/plugins" / provider


def check_mounted(provider, label, write=True):
    folder = HOME / ".cache/flo/mounts" / provider / label
    if not FUSE:
        return None
    assert (folder / "hello.txt").read_text() == "hello\n", folder
    assert (folder / "docs/a b.txt").read_text() == "spaces\n"
    if write:
        (folder / f"from-{provider}.txt").write_text("written\n")
        # Not gone from the plugin's eyes until it is uploaded.
        out = act(provider, "disconnect", remote=plugin(provider, "status")["mounts"][0]["disconnect_payload"]["remote"])
        assert not out["ok"] and "still uploading" in out["error"], out
        for _ in range(100):
            if (CLOUD / f"from-{provider}.txt").exists():
                break
            time.sleep(0.1)
        assert (CLOUD / f"from-{provider}.txt").read_text() == "written\n"
    return folder


def settle(provider):
    """Waits until nothing is uploading, then switches the plugin off."""
    for _ in range(60):
        out = plugin(provider, "disable")
        if out["ok"]:
            assert plugin(provider, "status", "--mounts-only") == {"mounts": []}
            return
        time.sleep(0.25)
    raise AssertionError(out)


def test_oauth():
    # rclone's sign-in has one port: two runs of this suite take turns.
    turn = socket.socket(socket.AF_UNIX)
    for _ in range(600):
        try:
            turn.bind("\0flo-test-cloud-oauth")
            break
        except OSError:
            time.sleep(0.1)
    st = plugin("dropbox", "status")
    assert st["summary"] == "Not signed in" and [a["id"] for a in st["actions"]] == ["add"], st
    (ROOT / "refuse").touch()
    out = act("dropbox", "add")
    assert not out["ok"] and out["error"] == "access_denied", out
    assert not list(conf_dir("dropbox").glob("*.conf")) and not list(conf_dir("dropbox").glob("*.signing-in"))
    (ROOT / "refuse").unlink()
    with socket.socket() as s:  # a sign-in already waiting
        s.bind(("127.0.0.1", 53682))
        s.listen()
        assert "Another sign-in" in act("dropbox", "add")["error"]
    out = act("dropbox", "add")
    assert out["ok"], out
    assert mode(conf_dir("dropbox")) == "0o700"
    assert mode(conf_dir("dropbox") / "flo-dropbox-1.conf") == mode(conf_dir("dropbox") / "state.json") == "0o600"
    act("dropbox", "add")  # a second account gets a folder of its own
    st = plugin("dropbox", "status")
    assert [i["title"] for i in st["items"]] == ["Dropbox", "Dropbox 2"], st
    if not FUSE:
        return
    assert out["message"] == "Dropbox is connected" and st["summary"] == "2 folders connected", (out, st)
    folder = check_mounted("dropbox", "Dropbox")
    last = job("dropbox", "link", paths=[str(folder / "docs/a b.txt")])
    assert last["event"] == "done" and last["copy"] == "https://cloud.test/s/docs/a%20b.txt", last
    # In use: it stays, and says why.
    time.sleep(4)
    with open(folder / "hello.txt"):
        out = act("dropbox", "disconnect", remote="flo-dropbox-1")
        assert not out["ok"] and "in use" in out["error"], out
    settle("dropbox")
    assert (folder.is_dir() and not any(folder.iterdir()))
    # Off and on again: both come back; one disconnected by hand doesn't.
    assert plugin("dropbox", "enable")["ok"] and len(plugin("dropbox", "status", "--mounts-only")["mounts"]) == 2
    assert act("dropbox", "disconnect", remote="flo-dropbox-2")["ok"]
    settle("dropbox")
    plugin("dropbox", "resume")
    assert [m["id"] for m in plugin("dropbox", "status", "--mounts-only")["mounts"]] == ["flo-dropbox-1"]
    # rclone killed: the husk is cleared and connected again.
    subprocess.run(["pkill", "-9", "-f", str(HOME / ".cache/flo/mounts/dropbox/Dropbox") + " "])
    time.sleep(0.3)
    assert plugin("dropbox", "status")["summary"] == "Not connected"
    assert act("dropbox", "connect", remote="flo-dropbox-1")["ok"]
    assert (folder / "hello.txt").exists()
    # A folder with files of its own is never covered.
    settle("dropbox")
    (folder / "mine.txt").write_text("mine")
    out = act("dropbox", "connect", remote="flo-dropbox-1")
    assert not out["ok"] and "files of its own" in out["error"], out
    assert (folder / "mine.txt").read_text() == "mine"
    assert act("dropbox", "sign-out", remote="flo-dropbox-1")["ok"]
    assert not (conf_dir("dropbox") / "flo-dropbox-1.conf").exists() and (CLOUD / "hello.txt").exists()
    assert [i["title"] for i in plugin("dropbox", "status")["items"]] == ["Dropbox 2"]


def test_nextcloud():
    dav = free_port()
    serve("webdav", dav, "--baseurl", "/remote.php/dav/files/ana", "--user", "ana@example.com", "--pass", "app-pass")
    port, state = fake_nextcloud(dav)
    server = f"http://127.0.0.1:{port}"
    assert "Use https" in act("nextcloud", "add", server="http://cloud.example.com")["error"]
    assert "didn't accept" in act("nextcloud", "add-password", server=server, user="ana@example.com",
                                  password="bad")["error"]
    state["evil"] = True
    assert "another address" in act("nextcloud", "add", server=server)["error"] and not OPENED.exists()
    state["evil"] = False
    out = act("nextcloud", "add", server=server)
    assert out["ok"], out
    assert OPENED.read_text() == server + "/flow" and state["polls"] == 2
    conf = (conf_dir("nextcloud") / "flo-nextcloud-1.conf").read_text()
    assert "/remote.php/dav/files/ana" in conf and "app-pass" not in conf, conf
    if FUSE:
        folder = check_mounted("nextcloud", "Nextcloud (127.0.0.1)")
        assert job("nextcloud", "link", paths=[str(folder / "docs/a b.txt")])["copy"] == server + "/s/abc"
        assert state["shared"] == "path=%2Fdocs%2Fa+b.txt&shareType=3"
        settle("nextcloud")


def test_s3():
    port = free_port()
    serve("s3", port, "--auth-key", "KEYID,SECRETKEY")
    bad = act("s3", "add-other", other=True, endpoint=f"http://127.0.0.1:{port}", key_id="KEYID", key="wrong")
    assert not bad["ok"], bad
    assert not list(conf_dir("s3").glob("*.conf")) and plugin("s3", "status")["items"] == []
    assert "every field" in act("s3", "add-other", other=True, endpoint="x", key_id="KEYID")["error"]
    out = act("s3", "add-other", other=True, endpoint=f"http://127.0.0.1:{port}", key_id="KEYID", key="SECRETKEY",
              bucket="docs")
    assert out["ok"], out
    if FUSE:
        assert (HOME / ".cache/flo/mounts/s3/docs/a b.txt").read_text() == "spaces\n", out
        settle("s3")


def test_other_clouds():
    port = free_port()
    serve("webdav", port, "--user", "ana", "--pass", "secreto ñ")
    out = act("remotes", "add-webdav", server=f"http://127.0.0.1:{port}", user="ana", password="secreto ñ")
    assert out["ok"], out
    own = HOME / ".config/rclone/rclone.conf"
    own.parent.mkdir(parents=True, exist_ok=True)
    own.write_text(f"[mi ñas ñandú]\ntype = alias\nremote = {CLOUD}\n")
    st = plugin("remotes", "status")
    assert ("mi ñas ñandú", "Set up in rclone (alias)") in [(i["title"], i["detail"]) for i in st["items"]], st
    assert not act("remotes", "use-own", name="nope")["ok"]
    out = act("remotes", "use-own", name="mi ñas ñandú")
    assert out["ok"], out
    if FUSE:
        check_mounted("remotes", "127.0.0.1")
        assert (HOME / ".cache/flo/mounts/remotes/mi ñas ñandú/hello.txt").exists(), out
        settle("remotes")
    assert act("remotes", "sign-out", remote="mi ñas ñandú")["ok"] and "mi ñas ñandú" in own.read_text()
    assert "Type the server" in act("remotes", "add-sftp", server="-oProxyCommand=x")["error"]
    assert "ssh -p 2222 ana@nas.test\n" in act("remotes", "add-sftp", server="ana@nas.test:2222")["error"]


def test_icloud():
    out = act("icloud", "add", user="ana@example.com", password="x")
    assert out["ok"] and out["next"]["fields"][0]["name"] == "code", out
    step = out["next"]["payload"]
    assert act("icloud", "add", remote="../../x", state="s", code="1")["error"].startswith("That sign-in")
    assert act("icloud", "add", code="12", **step)["error"] == "wrong code"
    assert "no longer waiting" in act("icloud", "add", code="123456", **step)["error"]
    step = act("icloud", "add", user="ana@example.com", password="x")["next"]["payload"]
    out = act("icloud", "add", code="123 456", **step)
    assert out["ok"], out
    if FUSE:
        check_mounted("icloud", "iCloud Drive")
        settle("icloud")


def test_icloud_sms():
    step = act("icloud", "add", user="ana@example.com", password="x")["next"]["payload"]
    out = act("icloud", "add", code="sms", **step)["next"]
    assert out["message"] == "1. +56 9 11\n2. +56 9 22" and out["fields"][0]["name"] == "number", out
    assert "1 to 2" in act("icloud", "add", number="3", **out["payload"])["error"]
    out = act("icloud", "add", number="2", **out["payload"])["next"]
    assert "sent to your phone" in out["message"] and out["payload"]["state"] == "2fa_sms_do", out
    out = act("icloud", "add", code="123456", **out["payload"])
    assert out["ok"], out
    if FUSE:
        settle("icloud")


def test_onedrive():
    out = act("onedrive", "add")
    assert out["ok"] and "2. Bundles (business)" in out["next"]["message"], out
    out = act("onedrive", "add", number="2", **out["next"]["payload"])
    assert out["ok"], out
    assert not list(conf_dir("onedrive").glob("*.signing-in"))
    if FUSE:
        check_mounted("onedrive", "OneDrive", write=False)
        settle("onedrive")


def test_sign_out_unsent():
    """What never reached the cloud is neither lost nor given to the next
    account; copies of what did are dropped."""
    if not FUSE:
        return
    port = free_port()
    serve("webdav", port, "--user", "ana", "--pass", "x")
    login = dict(server=f"http://127.0.0.1:{port}", user="ana", password="x")
    assert act("remotes", "add-webdav", **login)["ok"]
    where = plugin("remotes", "status", "--mounts-only")["mounts"][0]
    folder, remote = Path(where["path"]), where["disconnect_payload"]["remote"]
    cache = HOME / ".cache/flo/cloud/remotes" / remote
    (folder / "hello.txt").read_text()
    SERVERS[-1].terminate()
    SERVERS[-1].wait()
    (folder / "unsent.txt").write_text("only here\n")
    out = act("remotes", "sign-out", remote=remote)
    assert out["ok"] and "1 file has not reached" in out["next"]["title"], out
    assert (folder / "unsent.txt").exists()  # it only asked
    for _ in range(40):  # rclone may still hold it, trying to send it
        out = act("remotes", "sign-out", **out["next"]["payload"]) if "next" in out else \
            act("remotes", "sign-out", remote=remote, leave=True)
        if out["ok"]:
            break
        time.sleep(0.5)
    assert out["ok"] and "weren't sent" in out["message"], out
    kept = [p for p in Path(out["open_path"]).rglob("*") if p.is_file()]
    assert "only here\n" in [p.read_text() for p in kept] and not cache.exists(), kept
    serve("webdav", port, "--user", "ana", "--pass", "x")
    assert act("remotes", "add-webdav", **login)["ok"]
    remote = plugin("remotes", "status", "--mounts-only")["mounts"][0]["disconnect_payload"]["remote"]
    (folder / "hello.txt").read_text()
    assert not (folder / "unsent.txt").exists()
    cache = HOME / ".cache/flo/cloud/remotes" / remote
    outside = ROOT / "outside"
    outside.mkdir()
    (outside / "keep.txt").write_text("keep")
    (cache / "vfs" / "link").symlink_to(outside)
    assert [p for p in (cache / "vfs").rglob("*") if p.is_file()]
    time.sleep(1.5)
    out = act("remotes", "sign-out", remote=remote)
    assert out["ok"] and "next" not in out, out
    assert not list((cache / "vfs").rglob("*")) and (outside / "keep.txt").read_text() == "keep"


def test_without_rclone():
    empty = ROOT / "empty-bin"
    empty.mkdir()
    os.symlink(sys.executable, empty / "python3")  # an interpreter, nothing else
    r = subprocess.run([sys.executable, str(PLUGIN), "status"], text=True, capture_output=True,
                       env={**ENV, "PATH": str(empty), "HOME": str(ROOT / "home2"),
                            "XDG_DATA_HOME": str(ROOT / "home2/data"), "FLO_CLOUD_PROVIDER": "box"})
    st = json.loads(r.stdout)
    assert "Needs rclone" in st["dependency_missing"] and [a["id"] for a in st["actions"]] == ["get-rclone"], st


TESTS = {"without-rclone": test_without_rclone, "oauth": test_oauth, "nextcloud": test_nextcloud, "s3": test_s3,
         "other-clouds": test_other_clouds, "icloud": test_icloud,
         "icloud-sms": test_icloud_sms, "onedrive": test_onedrive, "sign-out-unsent": test_sign_out_unsent}


def clean_up():
    for s in SERVERS:
        s.terminate()
    if FUSE:  # only mounts inside this test's own folder
        for line in Path("/proc/self/mountinfo").read_text().splitlines():
            at = line.split(" ")[4].replace("\\040", " ")
            if at.startswith(str(HOME) + "/"):
                subprocess.run(["fusermount3", "-u", at])


if __name__ == "__main__":
    if len(sys.argv) > 1:
        try:
            TESTS[sys.argv[1]]()
        finally:
            clean_up()
        sys.exit(0)
    # Each in a process and a home of its own, side by side.
    names = list(TESTS) if RCLONE else ["without-rclone"]
    began = time.monotonic()
    running = {n: subprocess.Popen([sys.executable, __file__, n]) for n in names}
    failed = [n for n, p in running.items() if p.wait() != 0]
    if failed:
        sys.exit(f"flo-cloud: failed: {', '.join(failed)}")
    print(f"flo-cloud: {', '.join(names)} passed ({time.monotonic() - began:.0f} s)"
          + ("" if RCLONE else "; no rclone 1.75.2+ here, so the rest wasn't tested")
          + ("" if FUSE else "; no FUSE here, so no mounts"))
