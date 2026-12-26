"""Offline MCP contract tests for bin/qa-oaei. Never call the live entry point."""

import io
import json
import runpy
import unittest
from pathlib import Path
from unittest.mock import patch

qa = runpy.run_path(str(Path(__file__).resolve().parents[1] / "bin" / "qa-oaei"))
INIT = {
    "serverInfo": {"name": "omarchy-rocks"},
    "protocolVersion": "2025-11-25",
    "sessionId": "fixture",
}
STATE = {"content": [{"text": '{"ok":true}'}]}


def reply(req_id, result):
    return json.dumps({"jsonrpc": "2.0", "id": req_id, "result": result})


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
