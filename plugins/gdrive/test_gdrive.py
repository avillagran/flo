#!/usr/bin/env python3
"""Unit tests for flo-plugin-gdrive using a fake rclone shim in a temp sandbox."""
import json
import os
import platform
import shutil
import stat
import subprocess
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

PLUGIN = Path(__file__).resolve().parent / "flo-plugin-gdrive"


def run_plugin(args, env, stdin_obj=None):
    r = subprocess.run(
        [str(PLUGIN)] + args,
        input=json.dumps(stdin_obj) if stdin_obj is not None else "",
        text=True,
        capture_output=True,
        env=env,
    )
    return r.returncode, r.stdout, r.stderr


def test_sync_safety():
    """Syncs never take more than the folder they were given. The real rclone
    runs when it is installed, on a remote inside the sandbox."""
    real = shutil.which("rclone")
    # Left in TMPDIR: the test deletes no trees.
    root = Path(tempfile.mkdtemp(prefix="flo-gdrive-")).resolve()
    home, drive, fake_bin = root / "home", root / "drive", root / "bin"
    for d in (home, drive, fake_bin):
        d.mkdir()
    log = root / "rclone.log"
    remote_conf = root / "remote.conf"
    # Not an alias: bisync would name its files after this folder's whole path,
    # and with a long TMPDIR that name is too long.
    remote_conf.write_text(f'[flo-gdrive]\ntype = combine\nupstreams = "d={drive}"\n')
    shim = fake_bin / "rclone"
    shim.write_text(f"""#!/usr/bin/env python3
import os, sys
args = sys.argv[1:]
with open({str(log)!r}, "a") as f:
    f.write(" ".join(args) + "\\n")
if "--config" in args:
    args[args.index("--config") + 1] = {str(remote_conf)!r}
real = {real!r}
if real:
    os.execv(real, [real] + args)
print("rclone v1.76.0")
""")
    shim.chmod(0o755)
    env = os.environ.copy()
    env.update(HOME=str(home), XDG_CONFIG_HOME=str(home / ".config"), XDG_CACHE_HOME=str(home / ".cache"),
               PATH=f"{fake_bin}:{env.get('PATH', '')}", FLO_GDRIVE_TEST_FAKE_MOUNT="1",
               FLO_GDRIVE_SKIP_SYSTEMCTL="1", FLO_GDRIVE_OFFLINE="1")
    conf = home / ".config/flo/plugins/gdrive/rclone.conf"
    conf.parent.mkdir(parents=True)
    conf.write_text('[flo-gdrive]\ntype = drive\ntoken = {"access_token":"x"}\n')
    state = conf.parent / "state.json"

    def action(name, payload):
        rc, out, err = run_plugin(["action", name], env, payload)
        res = json.loads(out)
        assert (rc == 0) == res["ok"], (out, err)
        return res

    def add(folder, mode):
        return action("add_sync", {"local_path": str(folder), "remote_path": "d", "mode": mode, "interval": "manual"})

    def rule_id():
        return json.loads(state.read_text())["syncs"][-1]["id"]

    # Folders that hold more than the sync are refused, links included.
    (home / "link").symlink_to(home, target_is_directory=True)
    for bad in ("~", str(home), str(root), "/", "/etc/flo", str(home / ".config"), str(home / ".ssh/x"),
                str(home / "link"), str(home / ".cache/flo/mounts/gdrive/Google Drive/x")):
        assert not add(bad, "download")["ok"], bad
    assert not state.exists() or not json.loads(state.read_text())["syncs"]

    # A rule saved by an older version is checked again when it runs.
    state.write_text(json.dumps({"syncs": [{"id": "old", "local_path": str(home), "remote_path": "",
                                            "mode": "download", "interval": "manual"}]}))
    res = action("sync_now", {"sync_id": "old"})
    assert not res["ok"] and "home folder" in res["error"], res
    assert " sync " not in (log.read_text() if log.exists() else "")
    state.write_text('{"syncs": []}')

    # download: what Drive doesn't have is moved beside the folder.
    down = home / "Down"
    down.mkdir()
    (down / "mine.txt").write_text("only here")
    (drive / "theirs.txt").write_text("from drive")
    assert add(down, "download")["ok"]
    assert not add(down / "inner", "bisync")["ok"]  # overlaps
    assert action("sync_now", {"sync_id": rule_id()})["ok"]
    assert "--backup-dir" in log.read_text()
    if real:
        assert (down / "theirs.txt").read_text() == "from drive"
        assert not (down / "mine.txt").exists()
        kept = list((home / "Down (removed by sync)").glob("*/mine.txt"))
        assert len(kept) == 1 and kept[0].read_text() == "only here"

    # upload: a missing or empty folder never empties Drive.
    up = home / "Up"
    assert add(up, "upload")["ok"]
    up_id = rule_id()
    assert not action("sync_now", {"sync_id": up_id})["ok"]  # empty
    up.rename(home / "Unplugged")
    res = action("sync_now", {"sync_id": up_id})
    assert not res["ok"] and "mounted" in res["error"], res
    assert not up.exists()
    assert (drive / "theirs.txt").exists()

    # upload: many deletions stop and wait for the user.
    (home / "Unplugged").rename(up)
    (up / "new.txt").write_text("new")
    if real:
        for i in range(130):
            (drive / f"old{i}.txt").write_text("x")
        rc, _, err = run_plugin(["run-sync", up_id], env)
        assert rc != 0 and "Paused" in err, err
        left = len(list(drive.glob("old*.txt")))
        assert left >= 30, left
        rc, _, err = run_plugin(["run-sync", up_id], env)  # the timer keeps off
        assert rc != 0 and len(list(drive.glob("old*.txt"))) == left
        assert action("sync_now", {"sync_id": up_id})["ok"]
        assert sorted(f.name for f in drive.iterdir()) == ["new.txt"]

    # bisync: an emptied folder doesn't empty the other side.
    both = home / "Both"
    assert add(both, "bisync")["ok"]
    both_id = rule_id()
    (both / "a.txt").write_text("a")
    (both / "new.txt").write_text("an older one")
    os.utime(both / "new.txt", (1, 1))
    assert action("sync_now", {"sync_id": both_id})["ok"]
    if real:
        assert (drive / "a.txt").exists() and (both / "new.txt").read_text() == (drive / "new.txt").read_text() == "new"
        # The one that was replaced here is kept beside the folder.
        assert "an older one" in [p.read_text() for p in home.rglob("new.txt") if both not in p.parents]
        both.rename(home / "BothAway")
        assert not action("sync_now", {"sync_id": both_id})["ok"]
        both.mkdir()
        assert not action("sync_now", {"sync_id": both_id})["ok"]
        assert (drive / "a.txt").exists() and (drive / "new.txt").exists()
        deep = home / ("x" * 120) / ("y" * 120)
        assert add(deep, "bisync")["ok"]
        (deep / "deep.txt").write_text("deep")
        res = action("sync_now", {"sync_id": rule_id()})
        assert not res["ok"] and "too long" in res["error"], res
        assert not (drive / "deep.txt").exists()

    # Signing out waits for files that aren't uploaded yet.
    meta = home / ".cache/rclone/vfsMeta/flo-gdrive/folder"
    meta.mkdir(parents=True)
    (meta / "big.iso").write_text(json.dumps({"Dirty": True}))
    (meta / "done.txt").write_text(json.dumps({"Dirty": False}))
    res = action("sign_out", {})
    assert not res["ok"] and "1 file " in res["error"], res
    assert conf.exists()
    _, out, _ = run_plugin(["status"], env)
    out_action = next(a for a in json.loads(out)["actions"] if a["id"] == "sign_out")
    assert "not uploaded" in out_action["message"] and out_action["payload"] == {"leave_pending": True}
    out = action("sign_out", {"leave_pending": True})
    assert out["ok"] and "~/.cache/rclone/vfs/not-sent-1" in out["message"], out
    assert not conf.exists() and not meta.exists()
    assert (home / ".cache/rclone/vfsMeta/not-sent-1/flo-gdrive/folder/big.iso").exists()
    print("sync safety PASSED" + ("" if real else " (without rclone: flags only)"))


def main():
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        fake_bin = root / "bin"
        fake_bin.mkdir()
        log_file = root / "rclone.log"

        fake_rclone = fake_bin / "rclone"
        fake_rclone.write_text(f"""#!/usr/bin/env python3
import os, sys
from pathlib import Path
with open({str(log_file)!r}, "a") as lf:
    lf.write(" ".join(sys.argv[1:]) + "\\n")
args = sys.argv[1:]
conf = None
if "--config" in args:
    conf = Path(args[args.index("--config") + 1])
if "config" in args and "create" in args:
    conf.parent.mkdir(parents=True, exist_ok=True)
    lines = ["[flo-gdrive]", "type = drive", "token = fake"]
    if "client_id" in args:
        lines.append("client_id = " + args[args.index("client_id") + 1])
    if "client_secret" in args:
        lines.append("client_secret = " + args[args.index("client_secret") + 1])
    conf.write_text("\\n".join(lines) + "\\n")
elif "mount" in args or "nfsmount" in args:
    sub = "nfsmount" if "nfsmount" in args else "mount"
    mp = Path(args[args.index(sub) + 2])
    mp.mkdir(parents=True, exist_ok=True)
    (mp / ".flo-fake-mounted").write_text("ok")
elif args == ["version"]:
    print("rclone v1.76.0")
sys.exit(0)
""")
        fake_rclone.chmod(0o755)

        env = os.environ.copy()
        env["HOME"] = str(root / "home")
        env["XDG_CONFIG_HOME"] = str(root / "config")
        env["XDG_CACHE_HOME"] = str(root / "cache")
        env["PATH"] = f"{fake_bin}:{env.get('PATH', '')}"
        env["FLO_GDRIVE_TEST_FAKE_MOUNT"] = "1"
        env["FLO_GDRIVE_SKIP_SYSTEMCTL"] = "1"
        env["FLO_GDRIVE_OFFLINE"] = "1"
        dl_dir = root / "downloads"
        dl_dir.mkdir()
        env["FLO_GDRIVE_DOWNLOADS_DIR"] = str(dl_dir)
        Path(env["HOME"]).mkdir()

        # 1. Initial status: not signed in, single clean 1-click Sign in action (no scary fields)
        rc, out, _ = run_plugin(["status"], env)
        assert rc == 0, out
        st = json.loads(out)
        assert st["dependency_missing"] == ""
        assert st["summary"] == "Not signed in"
        assert [a["id"] for a in st["actions"]] == ["sign_in"]
        assert not st["actions"][0].get("fields")

        # 2. Sign in (with use_default) -> creates rclone.conf (0600) and mounts
        rc, out, _ = run_plugin(["action", "sign_in"], env, {"use_default": True})
        assert rc == 0, out
        res = json.loads(out)
        assert res["ok"] is True
        assert res["open_path"].endswith("Google Drive")
        conf = root / "config/flo/plugins/gdrive/rclone.conf"
        assert stat.S_IMODE(conf.stat().st_mode) == 0o600

        # 3. Status shows active mount + account/OAuth app info, and --mounts-only fast path works
        rc, out, _ = run_plugin(["status"], env)
        st = json.loads(out)
        assert len(st["mounts"]) == 1
        assert st["mounts"][0]["label"] == "Google Drive"
        assert len(st["items"]) == 1
        assert st["items"][0]["icon"] == "lock"
        assert "rclone shared client" in st["items"][0]["detail"]
        rc, out, _ = run_plugin(["status", "--mounts-only"], env)
        assert rc == 0
        assert len(json.loads(out)["mounts"]) == 1

        # 4. Add sync rule (bisync, 15m) -> writes systemd timer & service
        local_sync = str(root / "home/Docs")
        rc, out, _ = run_plugin(["action", "add_sync"], env, {
            "local_path": local_sync,
            "remote_path": "Work/Docs",
            "mode": "bisync",
            "interval": "15m",
        })
        assert rc == 0, out
        assert json.loads(out)["ok"] is True

        rc, out, _ = run_plugin(["status"], env)
        st = json.loads(out)
        assert len(st["items"]) == 2
        assert st["items"][0]["title"].startswith("Account:")
        sync_item = st["items"][1]
        sync_id = sync_item["actions"][0]["payload"]["sync_id"]
        is_macos = platform.system() == "Darwin"
        if is_macos:
            timer_file = root / f"home/Library/LaunchAgents/io.github.avillagran.flo.gdrive-sync.{sync_id}.plist"
        else:
            timer_file = root / f"config/systemd/user/flo-plugin-gdrive-sync-{sync_id}.timer"
        assert timer_file.exists(), f"missing timer file: {timer_file}"

        # 5. Sync now (first run passes --resync, second run omits --resync)
        rc, out, _ = run_plugin(["action", "sync_now"], env, {"sync_id": sync_id})
        assert rc == 0 and json.loads(out)["ok"] is True
        rc, out, _ = run_plugin(["action", "sync_now"], env, {"sync_id": sync_id})
        assert rc == 0 and json.loads(out)["ok"] is True
        logs = log_file.read_text().splitlines()
        bisync_logs = [l for l in logs if " bisync " in l]
        assert len(bisync_logs) == 2
        assert "--resync" in bisync_logs[0]
        assert "--resync" not in bisync_logs[1]

        # 5b. Switched off: unmounted and no timers, the rules stay; on again: all back
        rc, out, _ = run_plugin(["disable"], env)
        assert rc == 0 and json.loads(out)["ok"] is True
        assert not timer_file.exists()
        rc, out, _ = run_plugin(["status"], env)
        st = json.loads(out)
        assert st["mounts"] == [] and len(st["items"]) == 2
        rc, out, _ = run_plugin(["enable"], env)
        assert rc == 0 and timer_file.exists()
        rc, out, _ = run_plugin(["status", "--mounts-only"], env)
        assert len(json.loads(out)["mounts"]) == 1

        # 6. Remove sync -> removes timer
        rc, out, _ = run_plugin(["action", "remove_sync"], env, {"sync_id": sync_id})
        assert rc == 0 and json.loads(out)["ok"] is True
        assert not timer_file.exists()

        # 7. Sign out -> unmounts and deletes rclone.conf
        rc, out, _ = run_plugin(["action", "sign_out"], env, {})
        assert rc == 0 and json.loads(out)["ok"] is True
        assert not conf.exists()

        # 8. Tokenless rclone.conf (e.g. after Google 403 rate_limit_exceeded) counts as NOT signed in
        conf.parent.mkdir(parents=True, exist_ok=True)
        conf.write_text("[flo-gdrive]\ntype = drive\n")
        rc, out, _ = run_plugin(["status"], env)
        st = json.loads(out)
        assert st["summary"] == "Not signed in"

        # 9. Custom OAuth client_id + client_secret are forwarded to rclone config create
        rc, out, _ = run_plugin(["action", "sign_in"], env, {
            "client_id": "my-id.apps.googleusercontent.com",
            "client_secret": "my-secret",
        })
        assert rc == 0 and json.loads(out)["ok"] is True
        logs = log_file.read_text().splitlines()
        assert any("client_id my-id.apps.googleusercontent.com client_secret my-secret" in l for l in logs)

        # 10. Half-filled OAuth credentials are rejected cleanly
        rc, out, _ = run_plugin(["action", "sign_out"], env, {})
        assert rc == 0
        rc, out, _ = run_plugin(["action", "sign_in"], env, {"client_id": "only-id"})
        assert rc != 0 and json.loads(out)["ok"] is False

        # 11. Existing ~/.config/rclone/rclone.conf Drive remote can be imported in one click
        sys_conf = root / "config/rclone/rclone.conf"
        sys_conf.parent.mkdir(parents=True, exist_ok=True)
        sys_conf.write_text("[personal-drive]\ntype = drive\nclient_id = cid\ntoken = {\"access_token\":\"ok\"}\n")
        rc, out, _ = run_plugin(["status"], env)
        st = json.loads(out)
        assert "import_rclone" in [a["id"] for a in st["actions"]]
        rc, out, _ = run_plugin(["action", "import_rclone"], env, {"remote_name": "personal-drive"})
        assert rc == 0 and json.loads(out)["ok"] is True
        assert stat.S_IMODE(conf.stat().st_mode) == 0o600
        assert "personal-drive" not in conf.read_text()
        assert "[flo-gdrive]" in conf.read_text()

        # 12. Even when client_secret_*.json is already in Downloads, 1-click Sign in opens the
        # browser wizard so the user can choose a project or create a new one (never silently
        # reusing an unrelated Downloads JSON).
        rc, out, _ = run_plugin(["action", "sign_out"], env, {})
        assert rc == 0
        old_json = dl_dir / "client_secret_111.apps.googleusercontent.com.json"
        old_json.write_text(json.dumps({
            "installed": {
                "client_id": "111.apps.googleusercontent.com",
                "project_id": "legacy-app-prod",
                "client_secret": "GOCSPX-legacy",
            }
        }))
        dl_json = dl_dir / "client_secret_999.apps.googleusercontent.com.json"
        dl_json.write_text(json.dumps({
            "installed": {
                "client_id": "999.apps.googleusercontent.com",
                "project_id": "flo-drive-12345",
                "client_secret": "GOCSPX-auto-detected",
            }
        }))
        rc, out, _ = run_plugin(["status"], env)
        st = json.loads(out)
        assert "key ready" in st["summary"]

        url_file = root / "wizard.url"
        wenv = env.copy()
        wenv["FLO_GDRIVE_TEST_WIZARD_URL_FILE"] = str(url_file)
        wenv["FLO_GDRIVE_WIZARD_TIMEOUT_S"] = "15"
        wproc = subprocess.Popen(
            [str(PLUGIN), "action", "sign_in"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=wenv,
        )
        wproc.stdin.write("{}")
        wproc.stdin.close()
        wproc.stdin = None
        for _ in range(50):
            if url_file.exists() and url_file.read_text().strip():
                break
            time.sleep(0.05)
        wurl = url_file.read_text().strip()
        parsed = urllib.parse.urlparse(wurl)
        base = f"{parsed.scheme}://{parsed.netloc}"
        q = parsed.query
        with urllib.request.urlopen(f"{base}/api/status?{q}", timeout=5) as resp:
            ws = json.loads(resp.read().decode("utf-8"))
        assert len(ws["detected_files"]) == 2, ws
        assert {f["project_id"] for f in ws["detected_files"]} == {"legacy-app-prod", "flo-drive-12345"}

        # Path traversal and non-OAuth files are rejected by /api/delete_key
        bad_del = urllib.request.Request(
            f"{base}/api/delete_key?{q}",
            data=json.dumps({"detected_file": "../rclone.log"}).encode("utf-8"),
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        try:
            urllib.request.urlopen(bad_del, timeout=5)
            assert False, "expected HTTP 400 for path traversal delete"
        except urllib.error.HTTPError as e:
            assert e.code == 400

        # Valid Delete removes only the unwanted OAuth JSON from Downloads
        del_req = urllib.request.Request(
            f"{base}/api/delete_key?{q}",
            data=json.dumps({"detected_file": old_json.name}).encode("utf-8"),
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(del_req, timeout=5) as resp:
            assert json.loads(resp.read().decode("utf-8"))["ok"] is True
        assert not old_json.exists()
        assert dl_json.exists()

        # Mismatched project_id is rejected so an existing production project's JSON isn't used by mistake
        bad_req = urllib.request.Request(
            f"{base}/api/connect?{q}",
            data=json.dumps({"detected_file": dl_json.name, "expected_project_id": "other-project-99"}).encode("utf-8"),
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        try:
            urllib.request.urlopen(bad_req, timeout=5)
            assert False, "expected HTTP 400 for mismatched project_id"
        except urllib.error.HTTPError as e:
            assert e.code == 400

        req = urllib.request.Request(
            f"{base}/api/connect?{q}",
            data=json.dumps({"detected_file": dl_json.name, "expected_project_id": "flo-drive-12345"}).encode("utf-8"),
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=5) as resp:
            cres = json.loads(resp.read().decode("utf-8"))
        assert cres["ok"] is True
        wout, werr = wproc.communicate(timeout=5)
        assert wproc.returncode == 0, werr
        assert json.loads(wout)["ok"] is True
        logs = log_file.read_text().splitlines()
        assert any("client_id 999.apps.googleusercontent.com client_secret GOCSPX-auto-detected" in l for l in logs)

        # 13. Status displays the connected Google Cloud project_id and OAuth client_id
        rc, out, _ = run_plugin(["status"], env)
        st = json.loads(out)
        assert "flo-drive-12345" in st["summary"], st
        assert any("flo-drive-12345" in it["detail"] and "999.apps." in it["detail"] for it in st["items"]), st

    print("test_gdrive.py PASSED")


if __name__ == "__main__":
    test_sync_safety()
    main()
