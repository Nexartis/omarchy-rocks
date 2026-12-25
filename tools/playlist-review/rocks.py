# SPDX-License-Identifier: MIT
"""Create fresh sequential local playlists through the running Rocks owner, or review a local bundle."""

import argparse
import fcntl
import hashlib
import json
import os
import re
import socket
import stat
import struct
import subprocess
import sys
from pathlib import Path
from urllib.parse import unquote, urlsplit

HOME = Path.home()
APP_PATHS = (
    HOME / ".local/bin/omarchy-rocks",
    Path("/usr/local/bin/omarchy-rocks"),
    Path("/usr/bin/omarchy-rocks"),
)
CONFIG = Path(os.environ.get("XDG_CONFIG_HOME") or HOME / ".config") / "omarchy-rocks"
SOCK = (
    Path(os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.geteuid()}")
    / "omarchy-rocks/mcp.sock"
)
CATALOG = CONFIG / "smart-channels.json"
FRAME = 1024 * 1024
SLUG = r"[A-Za-z0-9][A-Za-z0-9_.-]{0,95}"
PREFIX = "djmix-local-v1/"
PROTOCOL = "2025-11-25"


class Stop(ValueError):
    pass


def check(ok, code):
    if not ok:
        raise Stop(code)


def unique(pairs):
    result = dict(pairs)
    check(len(pairs) == len(result), "duplicate_field")
    return result


def encode(o):
    return json.dumps(
        o, sort_keys=True, separators=(",", ":"), ensure_ascii=False, allow_nan=False
    ).encode()


def digest(o):
    return hashlib.sha256(encode(o)).hexdigest()


def load(path, limit, private=False):
    with open(
        path,
        "rb",
        opener=lambda x, flags: os.open(x, flags | os.O_NOFOLLOW | os.O_NONBLOCK),
    ) as f:
        info = os.fstat(f.fileno())
        check(
            stat.S_ISREG(info.st_mode)
            and info.st_uid == os.geteuid()
            and not info.st_mode & (0o077 if private else 0o022),
            "unsafe_input",
        )
        data = f.read(limit + 1)
    check(len(data) <= limit, "input_too_large")
    return json.loads(data, object_pairs_hook=unique)


def label(title):
    return (
        isinstance(title, str)
        and title == title.strip()
        and 0 < len(title) <= 160
        and title.isprintable()
        and "<" not in title
        and ">" not in title
    )


def verify_clip(item):
    p = Path(item["path"])
    check(
        p.is_absolute()
        and p.suffix.lower() == ".mp4"
        and str(p.resolve(strict=True)) == item["path"],
        "need_canonical_mp4",
    )
    check(
        any(
            p.is_relative_to(root.resolve())
            for root in (HOME / "Videos", HOME / "Media")
            if root.is_dir() and root.resolve() != Path("/")
        ),
        "outside_media_root",
    )
    with open(
        p,
        "rb",
        buffering=0,
        opener=lambda x, flags: os.open(x, flags | os.O_NOFOLLOW | os.O_NONBLOCK),
    ) as f:
        st = os.fstat(f.fileno())
        check(
            stat.S_ISREG(st.st_mode)
            and st.st_uid == os.geteuid()
            and not st.st_mode & 0o022,
            "unsafe_media",
        )
        check(f.read(12)[4:8] == b"ftyp", "not_mp4")
        # Probe this same descriptor. Only self-contained local MP4 video is in scope.
        f.seek(0)
        probe = subprocess.run(
            [
                "/usr/bin/ffprobe",
                "-v",
                "error",
                "-protocol_whitelist",
                "fd",
                "-f",
                "mov",
                "-max_streams",
                "32",
                "-threads",
                "1",
                "-select_streams",
                "V:0",
                "-show_entries",
                "stream=codec_type",
                "-of",
                "csv=p=0",
                "-fd",
                "0",
                "-i",
                "fd:",
            ],
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            stdin=f,
            env={"LC_ALL": "C"},
            timeout=15,
        )
        check(
            probe.returncode == 0 and probe.stdout.strip() == b"video",
            "missing_video_stream",
        )
        f.seek(0)
        actual = hashlib.file_digest(f, "sha256").hexdigest()
        now = p.lstat()
        check(
            st.st_mtime_ns == now.st_mtime_ns
            and st.st_ctime_ns == now.st_ctime_ns
            and os.path.samestat(st, now)
            and p.resolve(strict=True) == p
            and actual == item["sha256"],
            "stale_media",
        )


class Plan:
    def __init__(self, doc):
        check(
            set(doc) == {"owner", "title", "items"}
            and re.fullmatch(SLUG, doc["owner"])
            and label(doc["title"])
            and len(doc["title"]) <= 120,
            "invalid_plan",
        )
        self.owner = doc["owner"]
        self.title = doc["title"]
        slug = re.sub("[^a-z0-9]+", "-", self.title.lower()).strip("-")[:36]
        check(not slug.startswith(("local-", "linked-")), "reserved_channel_name")
        self.sha = digest(doc)
        self.key = PREFIX + self.owner + "/" + self.sha
        self.rows = {}
        paths = set()
        check(
            isinstance(doc["items"], list) and 1 <= len(doc["items"]) <= 250,
            "need_1_to_250_clips",
        )
        for item in doc["items"]:
            check(
                set(item) == {"id", "title", "path", "durationSec", "sha256"},
                "invalid_fields",
            )
            i = item["id"]
            check(
                re.fullmatch(SLUG, i)
                and label(item["title"])
                and re.fullmatch("[0-9a-f]{64}", item["sha256"]),
                "invalid_clip",
            )
            check(
                type(item["durationSec"]) is int
                and 0 <= item["durationSec"] < 2147483647,
                "invalid_duration",
            )
            check(i not in self.rows and item["path"] not in paths, "duplicate_clip")
            paths.add(item["path"])
            self.rows[i] = item

    def payload(self):
        items = []
        for row in self.rows.values():
            uri = Path(row["path"]).as_uri()
            check(len(uri) <= 4096, "uri_too_long")
            items.append(
                {
                    "id": row["id"],
                    "title": row["title"],
                    "durationSec": row["durationSec"],
                    "sourceUri": uri,
                    "playableUrl": uri,
                    "connector": "local",
                    "live": False,
                }
            )
        args = {"title": self.title, "query": self.key, "items": items, "tune": False}
        check(len(encode(args)) < FRAME - 4096, "mcp_frame_too_large")
        return args

    def verify(self, ids):
        for i in ids:
            verify_clip(self.rows[i])

    def result(self, action, channel=None, ids=None):
        selected = list(self.rows) if ids is None else ids
        return {
            "ok": True,
            "action": action,
            "owner": self.owner,
            "title": channel["title"] if channel else self.title,
            "channelId": channel["id"] if channel else None,
            "ids": selected,
            "count": len(selected),
            "manifestSha256": self.sha,
            "sha256": digest(
                [{"id": i, "sha256": self.rows[i]["sha256"]} for i in selected]
            ),
            "changed": list(self.rows) != selected,
            "tune": False,
            "shared": False,
        }

    def bundle_data(self):
        data = self.payload()
        data.pop("tune")
        data.update(
            {
                "format": "aimvc-playlist",
                "version": 1,
                "playMode": "sequential",
                "connectors": ["local"],
                "cursor": 0,
            }
        )
        return data

    def bundle(self, path):
        check(path.name.endswith(".aimvc.json"), "need_aimvc_json")
        encoded = encode(self.bundle_data()) + b"\n"
        self.verify(self.rows)
        require_clear_shield()
        with open(
            path, "xb", opener=lambda x, flags: os.open(x, flags | os.O_NOFOLLOW, 0o600)
        ) as f:
            f.write(encoded)
            f.flush()
            os.fsync(f.fileno())
        return self.result("bundle") | {
            "bundleSha256": hashlib.sha256(encoded).hexdigest()
        }

    def match(self, channel):
        check(channel.get("playMode") == "sequential", "nonsequential")
        ids = []
        for item in channel["items"]:
            i = item["id"]
            check(
                i in self.rows
                and i not in ids
                and item.get("connector") == "local"
                and item.get("live") is False,
                "unknown_or_duplicate_clip",
            )
            check(
                item.get("title") == self.rows[i]["title"]
                and type(item.get("durationSec")) is int
                and item["durationSec"] == self.rows[i]["durationSec"],
                "metadata_changed",
            )
            for k in ("sourceUri", "playableUrl"):
                u = urlsplit(item[k])
                check(
                    u.scheme == "file"
                    and not any((u.netloc, u.query, u.fragment))
                    and unquote(u.path, errors="strict") == self.rows[i]["path"],
                    "source_changed",
                )
            ids.append(i)
        return ids

    def readback(self, catalog, title=None, channel_id=None):
        duplicate = title and title != self.title
        matches = [
            s
            for s in catalog
            if s["title"] == (title or self.title)
            and (not channel_id or s["id"] == channel_id)
        ]
        check(len(matches) == 1, "missing_or_ambiguous_title")
        s = matches[0]
        check(
            re.fullmatch("smart-[a-z0-9-]+", s["id"])
            and not s["id"].startswith(("smart-local-", "smart-linked-")),
            "wrong_channel",
        )
        if s.get("query") != self.key:
            check(
                duplicate
                and not s.get("query")
                and s.get("items")
                and any(
                    other.get("query") == self.key and other["title"] == self.title
                    for other in catalog
                ),
                "owner_mismatch",
            )
        ids = self.match(s)
        self.verify(ids)
        return self.result("readback", s, ids)


def catalog():
    rows = load(CATALOG, 64 * FRAME)
    check(
        isinstance(rows, list)
        and all(
            c.get("id") and c.get("title") and isinstance(c.get("items"), list)
            for c in rows
        )
        and len({c["id"] for c in rows}) == len(rows),
        "invalid_catalog",
    )
    return rows


class Client:
    """Owner-verified AF_UNIX. No launch, HTTP, remote URLs or secondary backend."""

    def __init__(self, stream):
        self.stream = stream
        self.index = 0
        init = self.rpc(
            "initialize",
            {
                "protocolVersion": PROTOCOL,
                "capabilities": {},
                "clientInfo": {"name": "rocks-playlist-review", "version": "1.0"},
            },
        )
        check(init.get("protocolVersion") == PROTOCOL, "protocol_mismatch")
        self.meta = {"Mcp-Protocol-Version": PROTOCOL}
        sid = init.get("sessionId") or init.get("_meta", {}).get("sessionId")
        if sid:
            self.meta["sessionId"] = sid

    def rpc(self, method, params):
        self.index += 1
        raw = (
            encode(
                {"jsonrpc": "2.0", "id": self.index, "method": method, "params": params}
            )
            + b"\n"
        )
        check(len(raw) <= FRAME, "mcp_frame_too_large")
        self.stream.write(raw)
        self.stream.flush()
        for _ in range(24):
            line = self.stream.readline(FRAME + 1)
            check(line and len(line) <= FRAME and line.endswith(b"\n"), "bad_reply")
            obj = json.loads(line)
            if type(obj.get("id")) is int and obj["id"] == self.index:
                check("result" in obj, "app_declined")
                return obj["result"]
        raise Stop("missing_response")

    def tool(self, name, args=None):
        msg = self.rpc(
            "tools/call", {"name": name, "arguments": args or {}, "_meta": self.meta}
        )
        check(not msg.get("isError"), "rocks_refused")
        result = msg.get("structuredContent") or json.loads(msg["content"][0]["text"])
        check(result.get("ok") is True, "rocks_refused")
        return result


def require_clear_shield():
    # A stale lock also blocks this tool. Only Rocks manages shield state.
    dirs = {Path(f"/run/user/{os.getuid()}/omarchy/privacy-shield.d")}
    for prefix in ("OMARCHY_ROCKS_", "AIMVC_", "OMARCHYTV_", ""):
        raw = os.environ.get(prefix + "PRIVACY_LOCK_DIR", "").strip()
        if raw:
            dirs.add(Path(raw))
    for directory in dirs:
        check(directory.is_absolute(), "privacy_shield")
        try:
            fd = os.open(directory, os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
        except FileNotFoundError:
            continue
        try:
            check(
                os.fstat(fd).st_uid == os.geteuid()
                and not any(name.endswith(".lock") for name in os.listdir(fd)),
                "privacy_shield",
            )
        finally:
            os.close(fd)


def consent():
    try:
        doc = load(CONFIG / "agent-os-consent.json", 256 * 1024, True)
        return (
            doc.get("decision") == "granted"
            and doc.get("scopes", {}).get("safe_local_writes") is True
        )
    except FileNotFoundError:
        return False


def readiness(state, single_owner):
    granted = consent()
    local = state.get("connectors", {}).get("localMediaEnabled") is True
    can_write = (
        granted
        and local
        and state.get("drivingMode") == "codrive"
        and state.get("wheelHeld") is False
        and single_owner
    )
    return {
        "ok": True,
        "action": "status",
        "ready": can_write,
        "safeLocalWrites": granted,
        "localMediaEnabled": local,
        "coDrive": state.get("drivingMode") == "codrive",
        "wheelHeld": state.get("wheelHeld"),
    }


def check_fresh(plan, initial):
    check(
        not any(
            c["title"].casefold() == plan.title.casefold() or c.get("query") == plan.key
            for c in initial
        ),
        "already_exists_use_readback",
    )


def compare_catalog(client, initial):
    # Saving rewrites the owner's in-memory list. Compare the full track data
    # before requesting a write. Never request private vault playlist contents.
    check(
        not any(
            row["id"].startswith(("smart-local-", "smart-linked-")) for row in initial
        ),
        "use_import",
    )
    listing = client.tool("bezz_list_channels")
    seen = [(c["id"], c["title"]) for c in listing["channels"] if c["kind"] == "smart"]
    check(seen == [(c["id"], c["title"]) for c in initial], "stale_catalog")
    fields = (
        "title",
        "folder",
        "playMode",
        "description",
        "genre",
        "mood",
        "tags",
        "curatorNote",
    )
    for row in initial:
        live = client.tool("bezz_get_playlist", {"channelId": row["id"]})
        check(
            live.get("channelId") == row["id"]
            and all(k in row and live.get(k) == row[k] for k in fields)
            and "cursor" in row
            and (
                row["cursor"] == live["cursor"]
                if "cursor" in live
                else listing.get("savedCursorsMatch") is True
            )
            and live.get("items")
            == [item | {"index": i} for i, item in enumerate(row["items"])],
            "stale_catalog",
        )


def playback_unchanged(before, after, response):
    # Older players expose the three fields. A private response can instead
    # prove the effect of this write locally, without returning playback data.
    fields = ("currentChannelId", "playbackRequested", "playing")
    if any(k in before or k in after for k in fields):
        return response.get("playbackUnchanged", True) is True and all(
            k in before and k in after and before[k] == after[k] for k in fields
        )
    return response.get("playbackUnchanged") is True


def create(plan, client, state, *, headless=False):
    initial = catalog()
    check_fresh(plan, initial)
    check(not headless or not gui_open(), "use_import")
    compare_catalog(client, initial)
    args = plan.payload()
    check(catalog() == initial, "catalog_changed")
    check(not headless or not gui_open(), "use_import")
    require_clear_shield()
    check(consent(), "use_import")
    response = client.tool("bezz_create_smart_channel", args)
    new_id = response["channelId"]
    check(
        response.get("rejectedCount") == 0
        and response["itemCount"] == len(plan.rows)
        and new_id not in {c["id"] for c in initial},
        "incomplete_create_check_readback",
    )
    live = client.tool("bezz_get_playlist", {"channelId": new_id})
    check(
        live.get("channelId") == new_id
        and live["title"] == plan.title
        and plan.match(live) == list(plan.rows),
        "app_readback_failed",
    )
    after = catalog()
    check(
        after[1:] == initial and after[0]["id"] == new_id,
        "catalog_changed_check_readback",
    )
    out = plan.readback(after, channel_id=new_id)
    check(not out["changed"], "order_changed")
    current = client.tool("bezz_get_state")
    check(
        playback_unchanged(state, current, response), "playback_changed_check_readback"
    )
    return out | {"action": "create", "persisted": True, "playbackUnchanged": True}


def private_socket(path):
    for node in (path.parent, path):
        st = node.lstat()
        check(
            st.st_uid == os.geteuid()
            and not node.is_symlink()
            and stat.S_IMODE(st.st_mode) == (0o600 if node == path else 0o700),
            "not_private",
        )
    check(path.is_socket(), "no_socket")


def lock_pid(path, qt=False):
    with open(
        path,
        "rb",
        opener=lambda x, flags: os.open(x, flags | os.O_NOFOLLOW | os.O_NONBLOCK),
    ) as lock:
        st = os.fstat(lock.fileno())
        check(
            stat.S_ISREG(st.st_mode)
            and st.st_uid == os.geteuid()
            and not st.st_mode & (0o022 if qt else 0o077),
            "owner_changed",
        )
        line = lock.readline(64)
        if not qt:
            check(line.startswith(b"pid="), "owner_changed")
            line = line[4:]
        check(re.fullmatch(rb"[1-9][0-9]*\n", line), "bad_owner")
        return int(line)


def peer_pid(sock):
    pid, uid, _ = struct.unpack(
        "3i", sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12)
    )
    check(uid == os.geteuid() and pid > 0, "wrong_peer")
    return pid


def rocks_owner(pid):
    peer = Path("/proc") / str(pid)
    check(
        peer.stat().st_uid == os.geteuid()
        and any(app.is_file() and (peer / "exe").samefile(app) for app in APP_PATHS),
        "not_running_rocks",
    )
    return b"--daemon" not in (peer / "cmdline").read_bytes().split(b"\0")


def properties(unit, fields):
    runtime = SOCK.parent.parent
    env = {
        "LANG": "C",
        "PATH": "/usr/bin",
        "XDG_RUNTIME_DIR": str(runtime),
        "DBUS_SESSION_BUS_ADDRESS": "unix:path=" + str(runtime / "bus"),
    }
    proc = subprocess.run(
        ["/usr/bin/systemctl", "--user", "show", unit, "--property=" + fields],
        env=env,
        capture_output=True,
        timeout=3,
        check=True,
    )
    return dict(line.split("=", 1) for line in proc.stdout.decode().splitlines())


def service_peer(connected, owner):
    # Socket activation leaves the manager's SO_PEERCRED on the listener.
    # Verify the exact user socket, trigger, service and locked executable PID.
    check(
        (Path("/proc") / str(connected) / "comm").read_text().strip() == "systemd",
        "unexpected_listener",
    )
    unit = properties("omarchy-rocks-mcp.socket", "ActiveState,Listen,Triggers")
    svc = properties("omarchy-rocks.service", "ActiveState,MainPID")
    check(
        unit.get("ActiveState") == "active"
        and unit.get("Listen") == str(SOCK) + " (Stream)"
        and unit.get("Triggers") == "omarchy-rocks.service"
        and svc.get("MainPID") == str(owner)
        and svc.get("ActiveState") == "active",
        "wrong_service",
    )


def ipc():
    return SOCK.parent.parent / "omarchy/omarchy-rocks-ipc"


def gui_open():
    return os.path.lexists(ipc()) or os.path.lexists(str(ipc()) + ".lock")


def active(action, plan):
    check(
        not any(
            os.environ.get(name)
            for name in ("OMARCHY_RUNTIME_GRANT", "HERDR_PANE_ID", "HERDR_SOCKET_PATH")
        )
        and not any(
            os.environ.get(prefix + "REQUIRE_RUNTIME_GRANT") == "1"
            for prefix in ("", "OMARCHY_ROCKS_", "AIMVC_", "OMARCHYTV_")
        ),
        "requires_stock_grant_client",
    )
    private_socket(SOCK)
    lock = SOCK.parent / "daemon.lock"
    owner = lock_pid(lock)
    gui = rocks_owner(owner)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(8)
        sock.connect(str(SOCK))
        connected = peer_pid(sock)
        if connected != owner:
            check(not gui, "wrong_listener")
            service_peer(connected, owner)
        check(owner == lock_pid(lock) and gui == rocks_owner(owner), "owner_changed")
        with sock.makefile("rwb") as stream:
            client = Client(stream)
            state = client.tool("bezz_get_state")
            separate = not gui and gui_open()
            status = readiness(state, not separate)
            status.update(
                {
                    "guiOwner": gui,
                    "separateGui": separate,
                    "socketActivated": connected != owner,
                }
            )
            if action == "status":
                return status
            check(action == "create" and status["ready"], "use_import")
            return create(plan, client, state, headless=not gui)


def preview(plan, path):
    # Explicit import preview raises the already running GUI. Saving still
    # requires the operator's Import click. No Desktop launcher or MCP call.
    check(
        path.name.endswith(".aimvc.json")
        and path.absolute() == path.resolve(strict=True),
        "use_original_bundle_path",
    )
    plan.verify(plan.rows)
    check_fresh(plan, catalog())
    expected = encode(plan.bundle_data())
    check(encode(load(path, 2 * FRAME, True)) == expected, "bundle_mismatch")
    target = ipc()
    private_socket(target)
    lock = Path(str(target) + ".lock")
    owner = lock_pid(lock, qt=True)
    check(rocks_owner(owner), "need_running_gui")
    payload = ("import:" + path.resolve(strict=True).as_uri() + "\n").encode()
    check(len(payload) < 256 * 1024, "ipc_path_too_long")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(2)
        sock.connect(str(target))
        check(
            peer_pid(sock) == owner == lock_pid(lock, qt=True) and rocks_owner(owner),
            "owner_changed",
        )
        check(encode(load(path, 2 * FRAME, True)) == expected, "bundle_changed")
        require_clear_shield()
        sock.sendall(payload)
    return plan.result("preview") | {
        "previewRequested": True,
        "confirmed": False,
        "persisted": False,
    }


def run(a):
    require_clear_shield()
    if a.action == "status":
        check(
            not (a.manifest or a.output or a.title or a.channel_id),
            "unexpected_argument",
        )
        return active("status", None)
    check(
        a.manifest
        and (a.action == "readback" or not (a.title or a.channel_id))
        and (a.action in ("bundle", "preview")) == bool(a.output),
        "unexpected_argument",
    )
    plan = Plan(load(a.manifest, 2 * FRAME))
    if a.action == "readback":
        rows = catalog()
        out = plan.readback(rows, a.title, a.channel_id)
        check(catalog() == rows, "catalog_changed")
        return out
    if a.action == "bundle":
        return plan.bundle(a.output)
    if a.action == "preview":
        return preview(plan, a.output)
    plan.payload()
    plan.verify(plan.rows)
    if a.action == "dry-run":
        return plan.result("dry-run")
    # Lock the private runtime directory, independent of the source checkout.
    fd = os.open(SOCK.parent, os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return active("create", plan)
    finally:
        os.close(fd)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument(
        "action",
        choices=("status", "dry-run", "create", "bundle", "preview", "readback"),
    )
    ap.add_argument("manifest", nargs="?", type=Path)
    ap.add_argument("--output", "--bundle", type=Path)
    ap.add_argument("--title")
    ap.add_argument("--channel-id")
    args = ap.parse_args()
    try:
        out = run(args)
    except Exception as exc:  # noqa: BLE001 - keep local paths, app replies and unrelated channel data private.
        out = {
            "ok": False,
            "action": args.action,
            "error": str(exc) if isinstance(exc, Stop) else type(exc).__name__,
        }
        if args.action == "create":
            out["advice"] = "Check readback before retrying. No automatic retries."
    print(json.dumps(out, ensure_ascii=False, allow_nan=False))
    return 0 if out["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
