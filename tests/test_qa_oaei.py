"""Offline MCP contract tests for bin/qa-oaei. Never call the live entry point."""

import io
import json
import os
import runpy
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

qa = runpy.run_path(str(Path(__file__).resolve().parents[1] / "bin" / "qa-oaei"))
INIT = {
    "serverInfo": {"name": "omarchy-rocks"},
    "protocolVersion": "2025-11-25",
    "sessionId": "fixture",
}
STATE = {"content": [{"text": '{"ok":true}'}]}


def reply(req_id, result):
    return json.dumps({"jsonrpc": "2.0", "id": req_id, "result": result})


class PlaylistTests(unittest.TestCase):
    def setUp(self):
        self.requests = []
        self.state = {"ok": True, "drivingMode": "codrive", "wheelHeld": False}
        self.playlist = {"ok": True, "channelId": "fixture"}
        self.refusal = {"ok": False, "error": "exception_gate_required"}

    def call_tool(self, name, arguments=None):
        self.requests.append((name, arguments))
        if name == "bezz_get_state":
            return self.state
        if name == "bezz_get_playlist":
            return self.playlist
        self.assertEqual(name, "bezz_remove_channel")
        return self.refusal

    def test_requires_disposable_profile_before_desktop_access(self):
        with (
            patch("sys.argv", ["qa-oaei"]),
            patch("sys.stderr", io.StringIO()),
            self.assertRaises(SystemExit) as stopped,
        ):
            qa["main"]()
        self.assertEqual(stopped.exception.code, 2)

    def test_refusal_and_readback_for_both_requests(self):
        for error in ("exception_gate_required", "operator_confirmation_required"):
            self.refusal["error"] = error
            self.requests.clear()
            qa["check_removal_refusals"](self, "fixture")
            self.assertEqual(
                [args for name, args in self.requests if name == "bezz_remove_channel"],
                [{"channelId": "fixture"}, {"channelId": "fixture", "confirmed": True}],
            )
            self.assertEqual(self.requests[-1], ("bezz_get_playlist", {"channelId": "fixture"}))

    def test_no_delete_when_operator_has_control_or_mode_is_not_codrive(self):
        for state in ({"wheelHeld": True}, {"drivingMode": "autopilot"},
                      {"drivingMode": "observe"}, {"ok": False}, {"wheelHeld": None}):
            with self.subTest(state=state), patch.dict(self.state, state), self.assertRaises(RuntimeError):
                qa["check_removal_refusals"](self, "fixture")
        self.assertFalse(any(name == "bezz_remove_channel" for name, _ in self.requests))

    def test_wrong_or_missing_playlist_stops_probe(self):
        for playlist in ({"ok": False}, {"ok": True, "channelId": "another"}):
            self.playlist = playlist
            with self.assertRaises(RuntimeError):
                qa["check_removal_refusals"](self, "fixture")
        self.assertTrue(all(name == "bezz_get_playlist" for name, _ in self.requests))

    def test_success_or_unrelated_refusal_fails(self):
        for reply in ({"ok": True}, {"ok": False, "error": "exception_gate_unavailable"},
                      {"error": "exception_gate_required"}, {}):
            self.refusal = reply
            with self.assertRaises(RuntimeError):
                qa["check_removal_refusals"](self, "fixture")

    def test_recheck_mode_and_playlist_after_first_refusal(self):
        for changed, change in ((self.playlist, {"ok": False}), (self.state, {"wheelHeld": True})):
            self.requests.clear()
            original = self.call_tool

            def change_after_delete(name, args=None, original=original, changed=changed, change=change):
                result = original(name, args)
                if name == "bezz_remove_channel":
                    changed.update(change)
                return result

            with (
                patch.dict(changed),
                patch.object(self, "call_tool", change_after_delete),
                self.assertRaises(RuntimeError),
            ):
                qa["check_removal_refusals"](self, "fixture")
            self.assertEqual(sum(n == "bezz_remove_channel" for n, _ in self.requests), 1)

    def test_playback_telemetry_can_be_withheld_but_not_partial(self):
        self.assertFalse(qa["playback_telemetry"](self.state))
        with self.assertRaises(RuntimeError):
            qa["playback_telemetry"]({"playing": False})
        self.assertTrue(qa["playback_telemetry"]({
            "playing": False, "homeMode": True, "playbackRequested": False, "videoResolution": "",
        }))


class DesktopEvidenceTests(unittest.TestCase):
    def setUp(self):
        self.pid = os.getpid()
        self.journal = json.dumps({"_PID": str(self.pid), "MESSAGE": "Started"})
        self.window = {"pid": self.pid, "class": "omarchy-rocks", "mapped": True,
                       "hidden": False, "size": [1280, 760]}

    def test_journal_requires_readable_live_rows(self):
        with patch("subprocess.run", return_value=Mock(returncode=0, stdout=self.journal)) as run:
            self.assertIn("1 journal", qa["check_journal"](self.pid))
            args = run.call_args.args[0]
            self.assertIn("--user", args)
            self.assertIn("--boot", args)
            self.assertIn(f"_PID={self.pid}", args)
            self.assertTrue(any(arg.startswith("--since=@") for arg in args))
        for raw in ("", "  ", "-- No entries --", "{}",
                    json.dumps({"_PID": "0", "MESSAGE": "Started"}),
                    json.dumps({"_PID": str(self.pid), "MESSAGE": None}),
                    self.journal + "\n" + self.journal.replace("Started", "QML TypeError: private details")):
            with self.subTest(raw=raw), patch("subprocess.run", return_value=Mock(returncode=0, stdout=raw)):
                with self.assertRaises((RuntimeError, ValueError)) as error:
                    qa["check_journal"](self.pid)
                self.assertNotIn("private details", str(error.exception))

    def test_hyprland_requires_visible_window_for_exact_pid(self):
        with patch("subprocess.run", return_value=Mock(returncode=0, stdout=json.dumps([self.window]))):
            self.assertIn("1280x760", qa["check_hyprland"](self.pid))
        for data in ({}, [], [{**self.window, "pid": self.pid + 1}],
                     [{**self.window, "mapped": False}], [{**self.window, "hidden": True}],
                     [{**self.window, "size": [0, 0]}], [{**self.window, "size": [True, 80]}]):
            result = Mock(returncode=0, stdout=json.dumps(data))
            with (
                self.subTest(data=data),
                patch("subprocess.run", return_value=result),
                self.assertRaises((TypeError, RuntimeError)),
            ):
                qa["check_hyprland"](self.pid)

    def test_mpris_requires_matching_bus_owner_and_identity(self):
        resolved = 's ":1.42"'
        owner = f"u {self.pid}"
        identity = 's "Omarchy Rocks"'
        replies = (resolved, owner, identity, resolved)
        with patch("subprocess.run", side_effect=[Mock(returncode=0, stdout=s) for s in replies]) as run:
            self.assertIn("Omarchy Rocks", qa["check_mpris"](self.pid))
        commands = [call.args[0] for call in run.call_args_list]
        self.assertEqual(commands[0][-3:], ("GetNameOwner", "s", "org.mpris.MediaPlayer2.omarchy_rocks"))
        self.assertEqual(commands[1][-3:], ("GetConnectionUnixProcessID", "s", ":1.42"))
        self.assertEqual(commands[2][2:4], ("get-property", ":1.42"))
        self.assertEqual(commands[3], commands[0])
        for seq in (['s "other"'], [resolved, "u 0"], [resolved, owner, ""],
                    [resolved, owner, 's "Another player"'], [resolved, owner, identity, 's ":1.43"']):
            with self.subTest(replies=seq), patch("subprocess.run", side_effect=[
                Mock(returncode=0, stdout=s) for s in seq
            ]), self.assertRaises(RuntimeError):
                qa["check_mpris"](self.pid)

    def test_private_files_are_verified_before_reading(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "fixture"
            path.write_text("sample", encoding="utf-8")
            path.chmod(0o600)
            self.assertEqual(qa["private_text"](path), "sample")
            link = path.with_name("link")
            link.symlink_to(path)
            with self.assertRaises(OSError):
                qa["private_text"](link)
            path.write_bytes(bytes([255]))
            path.chmod(0o640)
            with self.assertRaisesRegex(RuntimeError, "owned 0600"):
                qa["private_text"](path)

    def test_missing_failed_empty_and_timed_out_commands_cannot_pass(self):
        for check, valid in (("check_journal", self.journal), ("check_hyprland", json.dumps([self.window])),
                             ("check_mpris", f"u {self.pid}")):
            for output in (FileNotFoundError(), subprocess.TimeoutExpired("probe", 5),
                           Mock(returncode=1, stdout=valid, stderr="private details"), Mock(returncode=0, stdout="")):
                with self.subTest(check=check, output=output), patch("subprocess.run", side_effect=[output]):
                    with self.assertRaises((RuntimeError, FileNotFoundError, subprocess.TimeoutExpired)) as error:
                        qa[check](self.pid)
                    self.assertNotIn("private details", str(error.exception))

    def test_unverified_profile_files_block_http(self):
        for info in (FileNotFoundError(), Mock(st_uid=os.getuid(), st_mode=stat.S_IFLNK | 0o600),
                     Mock(st_uid=os.getuid(), st_mode=stat.S_IFREG | 0o640),
                     Mock(st_uid=os.getuid() + 1, st_mode=stat.S_IFREG | 0o600)):
            fake = {
                "load_live_runtime": lambda: ({"port": 1, "pid": self.pid}, "fixture"),
                "check_journal": Mock(return_value="ok"),
                "check_hyprland": Mock(return_value="ok"),
                "check_mpris": Mock(return_value="ok"),
                "raw_http_request": Mock(),
            }
            with (
                self.subTest(info=info),
                patch.dict(qa["main"].__globals__, fake),
                patch("sys.argv", ["qa-oaei", "--disposable-profile"]),
                patch("sys.stdout", new_callable=io.StringIO) as output,
                patch.object(Path, "lstat", side_effect=[info]),
            ):
                self.assertEqual(qa["main"](), 1)
            self.assertIn("[FAIL] Live process", output.getvalue())
            fake["raw_http_request"].assert_not_called()

    def test_main_reports_all_desktop_results_and_stops_before_http(self):
        info = Mock(st_mode=stat.S_IFREG | 0o600, st_uid=os.getuid())
        fake = {
            "load_live_runtime": lambda: ({"port": 1, "pid": self.pid}, "fixture"),
            "check_journal": Mock(side_effect=RuntimeError("missing journal")),
            "check_hyprland": Mock(side_effect=RuntimeError("missing window")),
            "check_mpris": Mock(return_value="ok"),
            "raw_http_request": Mock(),
        }
        with (
            patch.dict(qa["main"].__globals__, fake),
            patch("sys.argv", ["qa-oaei", "--disposable-profile"]),
            patch("sys.stdout", new_callable=io.StringIO) as output,
            patch.object(Path, "lstat", return_value=info),
        ):
            self.assertEqual(qa["main"](), 1)
        report = output.getvalue()
        self.assertIn("[PASS] Live process", report)
        self.assertIn("[FAIL] Journald", report)
        self.assertIn("[FAIL] Hyprland", report)
        self.assertIn("[PASS] MPRIS2", report)
        self.assertNotIn("[Surface 2]", report)
        fake["raw_http_request"].assert_not_called()


class DesktopFlowTests(unittest.TestCase):
    def run_flow(self, *, registered=True, mode_change=False, deleted=False):
        self.calls = []
        mode = "codrive"
        ids = iter(["target", "source"])

        def tool(name, args=None, **_kwargs):
            nonlocal mode
            self.calls.append(name)
            if name == "bezz_get_state":
                return {"ok": True, "wheelHeld": False, "drivingMode": mode, "connectors": {}}
            if name == "bezz_list_channels":
                return {"ok": True, "channels": [{"id": "mvc-live"}]}
            if name == "bezz_search_sources":
                return {"ok": True, "items": [{}, {}]}
            if name == "bezz_create_smart_channel":
                return {"ok": True, "channelId": next(ids)}
            if name == "bezz_cast_to_device":
                return {"ok": True, "relayActive": True}
            if name == "bezz_merge_playlists":
                self.assertIs(args["removeSource"], False)
            if name == "bezz_remove_channel":
                if mode_change:
                    mode = "autopilot"
                return {"ok": True} if deleted else {"ok": False, "error": "exception_gate_required"}
            return {"ok": True, "playMode": "shuffle", "trackCount": 2, **(args or {})}

        class Runner(qa["QaRunner"]):
            def check(self, name, fn):
                if name.startswith("agy MCP"):
                    return registered
                if name.startswith(("bezz_", "search ->", "crate ", "Live agy", "LAN cast")):
                    return super().check(name, fn)
                return True

        desktop = Mock(call_tool=tool)
        fake = {
            "load_live_runtime": lambda: ({"port": 1, "pid": 1}, "fixture"),
            "McpHttp": lambda *_: desktop,
            "qa_consent": lambda: {"live_telemetry_spotlight": False, "os_agent_acp": True},
            "run_live_acp_turn": lambda *_a, **_kw: self.calls.append("acp"),
            "QaRunner": Runner,
        }
        with (
            patch.dict(qa["main"].__globals__, fake),
            patch("sys.argv", ["qa-oaei", "--disposable-profile", "--skip-visual"]),
            patch("sys.stdout", new_callable=io.StringIO) as output,
        ):
            status = qa["main"]()
        return status, output.getvalue()

    def test_registration_failure_stops_before_writes(self):
        self.assertEqual(self.run_flow(registered=False)[0], 1)
        self.assertEqual(self.calls, [])

    def test_failed_guard_ends_the_run_and_reports_retained_fixtures(self):
        for kwargs in ({"mode_change": True}, {"deleted": True}):
            status, log = self.run_flow(**kwargs)
            self.assertEqual(status, 1)
            self.assertIn('["target", "source"]', log)
            self.assertEqual(self.calls.count("bezz_remove_channel"), 1)
            self.assertNotIn("bezz_cast_to_device", self.calls)
            self.assertNotIn("acp", self.calls)

    def test_withheld_telemetry_skips_acp_and_playback(self):
        status, log = self.run_flow()
        self.assertEqual(status, 0, log)
        self.assertEqual(self.calls.count("bezz_remove_channel"), 2)
        self.assertIn("bezz_cast_to_device", self.calls)
        self.assertNotIn("acp", self.calls)
        self.assertNotIn("bezz_tune_channel", self.calls)
        self.assertNotIn("bezz_playback_control", self.calls)
        self.assertIn("bezz_stop_cast", self.calls)


class CatalogTests(unittest.TestCase):
    def setUp(self):
        self.tools = [
            {"name": name, "description": name, "inputSchema": {"type": "object"}}
            for name in sorted(qa["EXPECTED_TOOLS"])
        ]

    def test_exact_names_on_both_transports(self):
        self.assertEqual(len(self.tools), 38)
        extra = {**self.tools[0], "name": "bezz_unexpected"}
        for transport in ("HTTP", "stdio"):
            for bad in (
                self.tools[:27],
                self.tools + [extra],
                self.tools + [self.tools[0]],
                [extra, *self.tools[1:]],
                [self.tools[1], *self.tools[1:]],
            ):
                with self.subTest(transport=transport, size=len(bad)), self.assertRaises(RuntimeError):
                    qa["tool_catalog"]({"tools": bad}, transport)

    def test_rejects_incomplete_or_malformed_lists(self):
        for result in ({}, {"tools": {}}, {"tools": self.tools, "nextCursor": "more"}):
            with self.assertRaises(RuntimeError):
                qa["tool_catalog"](result, "HTTP")
        for change in (
            {"name": None},
            {"description": " "},
            {"inputSchema": {"type": "object", "properties": {"items": {"type": "array"}}}},
            {"inputSchema": {"type": "object", "required": ["missing"]}},
        ):
            with self.subTest(change=change), self.assertRaises(RuntimeError):
                qa["tool_catalog"]({"tools": [{**self.tools[0], **change}, *self.tools[1:]]}, "stdio")

    def test_http_session_is_required_and_reused(self):
        client = qa["McpHttp"](0, "")
        with patch.dict(client.rpc.__globals__, raw_http_request=self.http):
            with self.assertRaisesRegex(RuntimeError, "session required"):
                client.call_tool("bezz_get_state")
            self.assertEqual(len(client.discover()), 38)
            self.assertEqual(client.call_tool("bezz_get_state"), {"ok": True})

    def http(self, _host, _port, _method, _path, headers, payload, **_kwargs):
        request = json.loads(payload)
        req_id = request["id"]
        self.assertEqual(request["method"], ("initialize", "tools/list", "tools/call")[req_id - 1])
        if req_id == 1:
            self.assertNotIn("Mcp-Session-Id", headers)
            self.assertEqual(request["params"]["protocolVersion"], INIT["protocolVersion"])
            return 200, {"mcp-session-id": "fixture"}, reply(1, INIT).encode()
        self.assertEqual(headers["Mcp-Session-Id"], "fixture")
        self.assertEqual(headers["Mcp-Protocol-Version"], INIT["protocolVersion"])
        return 200, {}, reply(req_id, {"tools": self.tools} if req_id == 2 else STATE).encode()

    def test_missing_or_inconsistent_session_stops_discovery(self):
        for headers in ({}, {"mcp-session-id": "other"}):
            client = qa["McpHttp"](0, "")
            with patch("http.client.HTTPConnection") as connection:
                response = connection.return_value.getresponse.return_value
                response.status = 200
                response.read.return_value = reply(1, INIT).encode()
                response.getheaders.return_value = headers.items()
                with self.assertRaisesRegex(RuntimeError, "session"):
                    client.discover()
                connection.assert_called_once()

    def test_bridge_accepts_reordered_tools_and_rejects_descriptor_drift_before_call(self):
        http = qa["tool_catalog"]({"tools": self.tools}, "HTTP")
        for delta in (
            {},
            {"description": "changed"},
            {"inputSchema": {"type": "object", "properties": {"x": {"type": "integer"}}}},
            {"annotations": {"readOnlyHint": False}},
            {"name": "bezz_unexpected"},
        ):
            with self.subTest(delta=delta), patch("subprocess.Popen") as popen:
                stdio = [{**self.tools[0], **delta}, *self.tools[1:]]
                results = (INIT, {"tools": stdio[::-1]}, STATE)
                proc = popen.return_value.__enter__.return_value
                proc.stdout = io.StringIO("".join(reply(i, r) + "\n" for i, r in enumerate(results, 1)))
                if delta:
                    with self.assertRaises(RuntimeError):
                        qa["check_bridge"]("fixture", http)
                else:
                    self.assertIn("38 tools", qa["check_bridge"]("fixture", http))
                self.assertEqual(proc.stdin.write.call_count, 2 if delta else 3)

    def test_rpc_rejects_errors_and_mismatched_ids(self):
        for invalid in ({"id": 3}, {"error": {}}, {"jsonrpc": "1.0"}):
            with self.assertRaises(RuntimeError):
                qa["rpc_result"]({"jsonrpc": "2.0", "id": 2, "result": {}, **invalid}, 2, "tools/list")


if __name__ == "__main__":
    unittest.main()
