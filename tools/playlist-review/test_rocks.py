# SPDX-License-Identifier: MIT
"""Tests using a temporary profile, existing packaged clips and a headless player and an IPC receiver."""

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import contextmanager
from pathlib import Path
from unittest.mock import patch

import rocks

HERE = Path(__file__).resolve().parent
CLIPS = HERE.parents[1] / "assets/preroll"
BIN = Path(os.environ["ROCKS_TEST_PLAYER"]).resolve(strict=True)
RECEIVER = Path(os.environ["ROCKS_TEST_RECEIVER"]).resolve(strict=True)


class Private(unittest.TestCase):
    def setUp(self):
        root = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="rocks-")))
        self.root = root
        self.cfg = root / "c/omarchy-rocks"
        self.cfg.mkdir(parents=True)
        (root / "Videos").mkdir()
        (root / "r").mkdir()
        self.env = {
            "HOME": str(root),
            "TMPDIR": str(root),
            "LANG": "C.UTF-8",
            "PATH": "/usr/bin",
            "OMARCHY_ROCKS_MOCK_OMARCHY": "1",
            "OMARCHY_MESH_SOCK": str(root / "none.sock"),
        }
        for n in (
            "DATA_HOME",
            "RUNTIME_DIR",
            "STATE_HOME",
            "CONFIG_HOME",
            "CACHE_HOME",
        ):
            self.env["XDG_" + n] = str(
                root / ("k" if n == "CACHE_HOME" else n[0].lower())
            )
        self.enterContext(
            patch.multiple(
                rocks,
                APP_PATHS=(BIN,),
                HOME=root,
                CONFIG=self.cfg,
                SOCK=root / "r/omarchy-rocks/mcp.sock",
                CATALOG=self.cfg / "smart-channels.json",
            )
        )
        self.doc = {"owner": "test-input", "title": "Temp clips", "items": []}
        for i, source in enumerate(sorted(CLIPS.glob("*.mp4"))[:3]):
            p = root / "Videos" / f"test clip {i} # %.mp4"
            shutil.copyfile(source, p)
            self.doc["items"].append(
                {
                    "id": "clip-" + str(i),
                    "title": f"test {i}",
                    "path": str(p),
                    "durationSec": 5,
                    "sha256": rocks.hashlib.sha256(p.read_bytes()).hexdigest(),
                }
            )
        self.assertEqual(len(self.doc["items"]), 3)
        self.plan = rocks.Plan(self.doc)
        self.manifest = root / "plan.json"
        self.manifest.write_bytes(rocks.encode(self.doc))

    def cli(self, action, *extra):
        result = subprocess.run(
            [
                sys.executable,
                "-B",
                str(HERE / "rocks.py"),
                action,
                str(self.manifest),
                *extra,
            ],
            cwd=self.root,
            env=self.env,
            capture_output=True,
            check=False,
        )
        self.assertNotIn(str(self.root).encode(), result.stdout)
        out = json.loads(result.stdout)
        self.assertEqual(out["ok"], result.returncode == 0)
        return out

    def test_dry_bundle_readback(self):
        dry = self.cli("dry-run")
        self.assertEqual(dry["ids"], ["clip-0", "clip-1", "clip-2"])
        self.assertFalse(rocks.CATALOG.exists())
        out = self.root / "new.aimvc.json"
        self.assertTrue(self.cli("bundle", "--output", str(out))["ok"])
        self.assertFalse(self.cli("bundle", "--output", str(out))["ok"])
        d = json.loads(out.read_bytes())
        self.assertEqual(d["format"], "aimvc-playlist")
        self.assertNotIn("id", d)
        self.assertNotIn("tune", d)
        self.assertEqual(out.stat().st_mode & 0o777, 0o600)
        d["id"] = "smart-temp-clips"
        dup = d | {
            "id": "smart-temp-clips-2",
            "title": "My copy",
            "items": d["items"][2::-2],
        }
        rocks.CATALOG.write_bytes(rocks.encode([d, dup]))
        self.assertEqual(self.cli("readback")["ids"], dry["ids"])
        picks = self.cli("readback", "--title", "My copy")
        self.assertEqual(picks["ids"], ["clip-2", "clip-0"])
        self.assertTrue(picks["changed"])
        self.assertNotEqual(picks["sha256"], dry["sha256"])
        self.assertEqual(
            self.plan.readback([d, dup | {"query": ""}], "My copy")["ids"], picks["ids"]
        )
        for invalid in (
            dup | {"playMode": "shuffle"},
            dup | {"query": "elsewhere"},
            dup | {"items": d["items"] * 2},
            dup | {"items": [d["items"][0] | {"id": "clip-1"}]},
            dup | {"items": [d["items"][0] | {"durationSec": 6}]},
            dup | {"items": [d["items"][0] | {"title": "changed"}]},
            dup
            | {"items": [d["items"][0] | {"playableUrl": "https://invalid.invalid"}]},
        ):
            with self.assertRaises(rocks.Stop):
                self.plan.readback([d, invalid], "My copy")
        with self.assertRaises(rocks.Stop):
            self.plan.readback([d, d])

    def test_limits_and_file_identity(self):
        items = self.doc["items"]
        for bad in (
            [],
            items * 100,
            [items[0], items[0]],
            [items[0] | {"id": "unsafe name"}],
        ):
            with self.assertRaises(rocks.Stop):
                rocks.Plan(self.doc | {"items": bad})
        path = Path(items[0]["path"])
        moved = path.rename(self.root / "outside.mp4")
        path.symlink_to(moved)
        self.assertFalse(self.cli("dry-run")["ok"])
        path.unlink()
        path.write_bytes(moved.read_bytes() + b"changed")
        self.assertEqual(self.cli("dry-run")["error"], "stale_media")

    def test_unplayable_and_reserved(self):
        i = self.doc["items"][0]
        p = Path(i["path"])
        fake = b"0000ftypnot-an-mp4"
        p.write_bytes(fake)
        i["sha256"] = rocks.hashlib.sha256(fake).hexdigest()
        with self.assertRaisesRegex(rocks.Stop, "missing_video_stream"):
            rocks.Plan(self.doc).verify([i["id"]])
        with self.assertRaisesRegex(rocks.Stop, "reserved_channel_name"):
            rocks.Plan(self.doc | {"title": "Linked – do not create"})

    def test_privacy_shield(self):
        shield = self.root / "private"
        shield.mkdir()
        (shield / "test.lock").touch()
        self.env["OMARCHY_ROCKS_PRIVACY_LOCK_DIR"] = str(shield)
        bundle = self.root / "new.aimvc.json"
        for action in ("dry-run", "readback", "bundle", "preview", "create"):
            extra = ("--output", str(bundle)) if action in ("bundle", "preview") else ()
            self.assertEqual(self.cli(action, *extra)["error"], "privacy_shield")
        self.assertFalse(bundle.exists())
        self.assertFalse(rocks.CATALOG.exists())

    def test_missing_consent(self):
        self.assertFalse(
            rocks.readiness(
                {
                    "drivingMode": "codrive",
                    "wheelHeld": False,
                    "connectors": {"localMediaEnabled": True},
                },
                True,
            )["ready"]
        )
        self.assertFalse(self.cli("create")["ok"])
        self.assertFalse(rocks.CATALOG.exists())

    @contextmanager
    def fake_profile_daemon(self):
        args = [
            str(BIN),
            "--daemon",
            "--runtime-dir",
            str(rocks.SOCK.parent),
            "--agents-dir",
            str(self.root / "a"),
            "--mesh-sock",
            str(self.root / "none.sock"),
            "--lock-dir",
            str(self.root / "l"),
        ]
        proc = subprocess.Popen(
            args,
            cwd=self.root,
            env=self.env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            deadline = time.monotonic() + 10
            while not rocks.SOCK.is_socket() and time.monotonic() < deadline:
                self.assertIsNone(proc.poll(), "private QLocalServer unavailable")
                time.sleep(0.025)
            self.assertTrue(rocks.SOCK.is_socket())
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
                sock.settimeout(3)
                sock.connect(str(rocks.SOCK))
                with sock.makefile("rwb") as stream:
                    yield rocks.Client(stream)
        finally:
            proc.terminate()
            proc.wait(timeout=5)

    def test_systemd_peer(self):
        unit = {
            "ActiveState": "active",
            "Listen": str(rocks.SOCK) + " (Stream)",
            "Triggers": "omarchy-rocks.service",
        }
        service = {"ActiveState": "active", "MainPID": "123"}
        cases = [
            (unit, service, True),
            (unit, service | {"MainPID": "125"}, False),
            (unit | {"Triggers": "other.service"}, service, False),
            (unit | {"Listen": "wrong (Stream)"}, service, False),
            (unit | {"ActiveState": "inactive"}, service, False),
        ]
        with patch.object(Path, "read_text", return_value="systemd\n"):
            for socket_unit, app_unit, accepted in cases:
                with patch.object(
                    rocks, "properties", side_effect=[socket_unit, app_unit]
                ):
                    if accepted:
                        rocks.service_peer(99, 123)
                    else:
                        with self.assertRaises(rocks.Stop):
                            rocks.service_peer(99, 123)
        with self.assertRaises(rocks.Stop):
            rocks.service_peer(os.getpid(), 123)
        with patch.object(rocks, "consent", return_value=True):
            state = {
                "drivingMode": "codrive",
                "wheelHeld": False,
                "connectors": {"localMediaEnabled": True},
            }
            self.assertFalse(rocks.readiness(state, False)["ready"])
            self.assertTrue(rocks.readiness(state, True)["ready"])

    def test_preview(self):
        path = self.root / "Temp #1 %.aimvc.json"
        self.plan.bundle(path)
        (self.root / "test-only").touch()
        rocks.CATALOG.write_bytes(b"[]")
        helper = RECEIVER
        with (
            patch.object(rocks, "ipc", return_value=self.root / "ipc"),
            patch.object(rocks, "APP_PATHS", (helper,)),
        ):
            proc = subprocess.Popen(
                [str(helper)],
                cwd=self.root,
                env=self.env,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
            )
            try:
                self.assertEqual(proc.stdout.readline(), b"ready\n")
                output = rocks.preview(self.plan, path)
                self.assertTrue(output["previewRequested"])
                self.assertFalse(output["persisted"])
                data, _ = proc.communicate(timeout=7)
                self.assertEqual(proc.returncode, 0)
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    proc.wait(timeout=4)
        imported = json.loads(data)
        self.assertEqual(imported["query"], self.plan.key)
        self.assertEqual(imported["title"], self.plan.title)
        self.assertEqual(imported["items"][0]["durationSec"], 5)
        self.assertEqual(imported["items"][0]["title"], "test 0")
        self.assertEqual(imported["connectors"], ["local"])
        self.assertEqual(rocks.catalog()[0], imported)
        self.assertEqual(rocks.catalog()[1]["title"], "Temp clips!")
        with self.fake_profile_daemon() as client:
            recovered = client.tool("bezz_get_playlist", {"channelId": imported["id"]})
            self.assertEqual(self.plan.match(recovered), list(self.plan.rows))
        self.assertEqual(self.cli("readback")["ids"], list(self.plan.rows))
        with self.assertRaisesRegex(rocks.Stop, "already_exists"):
            rocks.preview(self.plan, path)
        rocks.CATALOG.write_bytes(b"[]")
        path.write_bytes(b"{}")
        with self.assertRaisesRegex(rocks.Stop, "bundle_mismatch"):
            rocks.preview(self.plan, path)

    def test_playback_confirmation(self):
        state = {"currentChannelId": "a", "playbackRequested": True, "playing": False}
        proof = {"playbackUnchanged": True}
        self.assertTrue(rocks.playback_unchanged(state, state, {}))
        self.assertTrue(rocks.playback_unchanged({}, {}, proof))
        self.assertFalse(rocks.playback_unchanged({}, {}, {}))
        self.assertFalse(rocks.playback_unchanged(state, {}, proof))
        self.assertFalse(
            rocks.playback_unchanged(state, state | {"playing": True}, proof)
        )
        self.assertFalse(rocks.playback_unchanged({}, {}, {"playbackUnchanged": False}))

    def test_isolated_stock(self):
        with self.fake_profile_daemon() as client:
            self.assertFalse(rocks.active("status", None)["guiOwner"])
            initial = rocks.catalog()
            state = client.tool("bezz_get_state")
            self.plan.verify(self.plan.rows)
            with patch.object(rocks, "gui_open", return_value=True):
                with self.assertRaisesRegex(rocks.Stop, "use_import"):
                    rocks.create(self.plan, client, state, headless=True)
                self.assertEqual(rocks.catalog(), initial)
            with self.assertRaisesRegex(rocks.Stop, "use_import"):
                rocks.compare_catalog(None, [{"id": "smart-local-omarchy-vault"}])
            self.assertTrue(initial)
            stale = [initial[0] | {"items": []}, *initial[1:]]
            self.assertNotEqual(stale, initial)
            with (
                patch.object(rocks, "catalog", return_value=stale),
                self.assertRaisesRegex(rocks.Stop, "stale_catalog"),
            ):
                rocks.create(self.plan, client, state)
            self.assertEqual(rocks.catalog(), initial)
            self.assertFalse(rocks.active("status", None)["ready"])
            with self.assertRaisesRegex(rocks.Stop, "use_import"):
                rocks.create(self.plan, client, state)
            self.assertEqual(rocks.catalog(), initial)
        # Only the local write scope is granted. Restart to load a complete Kit v1 decision.
        owner = self.root / ".local/bin/omarchy-rocks"
        owner.parent.mkdir(parents=True)
        owner.symlink_to(BIN)
        grant = {
            "version": 1,
            "decision": "granted",
            "defaultMode": "codrive",
            "preferredHarness": "curator",
            "preferredModel": "",
            "scopes": {
                "os_agent_acp": False,
                "external_mcp_register": False,
                "live_telemetry_spotlight": False,
                "safe_local_writes": True,
            },
            "mcpServerName": "omarchy-rocks",
            "mcpRegistered": False,
            "updatedAt": "2026-12-24T00:00:00Z",
        }
        consent_path = self.cfg / "agent-os-consent.json"
        consent_path.write_bytes(rocks.encode(grant))
        consent_path.chmod(0o600)
        with self.fake_profile_daemon() as client:
            state = client.tool("bezz_get_state")
            self.assertNotIn("watchHistory", state)
            self.assertNotIn("currentChannelId", state)
            self.assertTrue(client.tool("bezz_list_channels")["savedCursorsMatch"])
            self.assertNotIn(
                "cursor",
                client.tool("bezz_get_playlist", {"channelId": initial[0]["id"]}),
            )
            rocks.CATALOG.write_bytes(
                rocks.encode([initial[0] | {"cursor": 999}, *initial[1:]])
            )
            with self.assertRaisesRegex(rocks.Stop, "stale_catalog"):
                rocks.compare_catalog(client, rocks.catalog())
            rocks.CATALOG.write_bytes(rocks.encode(initial))
            self.assertTrue(rocks.active("status", None)["ready"])
            created = self.cli("create")
            self.assertTrue(created["ok"], created)
            self.assertTrue(created["persisted"])
            self.assertTrue(created["playbackUnchanged"])
            self.assertEqual(created["ids"], list(self.plan.rows))
            key = created["channelId"]
            self.assertEqual(rocks.catalog()[1:], initial)
            with self.assertRaises(rocks.Stop):
                rocks.create(self.plan, client, state)
            self.assertEqual(len(rocks.catalog()), len(initial) + 1)
            client.tool(
                "bezz_reorder_playlist_tracks", {"channelId": key, "order": [2, 1, 0]}
            )
            client.tool(
                "bezz_update_playlist", {"channelId": key, "removeIndices": [1]}
            )
            self.assertEqual(
                self.plan.readback(rocks.catalog())["ids"], ["clip-2", "clip-0"]
            )
        with self.fake_profile_daemon() as client:
            live = client.tool("bezz_get_playlist", {"channelId": key})
            self.assertEqual(self.plan.match(live), ["clip-2", "clip-0"])
            self.assertEqual(self.plan.readback(rocks.catalog())["channelId"], key)
            self.assertEqual(rocks.catalog()[1:], initial)


if __name__ == "__main__":
    os.umask(0o077)
    unittest.main()
