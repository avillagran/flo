#!/usr/bin/env python3
"""Unit tests for flo-plugin-gdrive using a fake rclone shim in a temp sandbox."""
import json
import os
import stat
import subprocess
import tempfile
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
    conf.write_text("[flo-gdrive]\\ntype = drive\\ntoken = fake\\n")
elif "mount" in args:
    mp = Path(args[args.index("mount") + 2])
    mp.mkdir(parents=True, exist_ok=True)
    (mp / ".flo-fake-mounted").write_text("ok")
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
        Path(env["HOME"]).mkdir()

        # 1. Initial status: not signed in
        rc, out, _ = run_plugin(["status"], env)
        assert rc == 0, out
        st = json.loads(out)
        assert st["dependency_missing"] == ""
        assert st["summary"] == "Not signed in"
        assert [a["id"] for a in st["actions"]] == ["sign_in"]

        # 2. Sign in -> creates rclone.conf (0600) and mounts
        rc, out, _ = run_plugin(["action", "sign_in"], env, {})
        assert rc == 0, out
        res = json.loads(out)
        assert res["ok"] is True
        assert res["open_path"].endswith("Google Drive")
        conf = root / "config/flo/plugins/gdrive/rclone.conf"
        assert stat.S_IMODE(conf.stat().st_mode) == 0o600

        # 3. Status shows active mount
        rc, out, _ = run_plugin(["status"], env)
        st = json.loads(out)
        assert len(st["mounts"]) == 1
        assert st["mounts"][0]["label"] == "Google Drive"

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
        assert len(st["items"]) == 1
        sync_id = st["items"][0]["actions"][0]["payload"]["sync_id"]
        assert (root / f"config/systemd/user/flo-plugin-gdrive-sync-{sync_id}.timer").exists()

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

        # 6. Remove sync -> removes timer
        rc, out, _ = run_plugin(["action", "remove_sync"], env, {"sync_id": sync_id})
        assert rc == 0 and json.loads(out)["ok"] is True
        assert not (root / f"config/systemd/user/flo-plugin-gdrive-sync-{sync_id}.timer").exists()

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

    print("test_gdrive.py PASSED")


if __name__ == "__main__":
    main()
