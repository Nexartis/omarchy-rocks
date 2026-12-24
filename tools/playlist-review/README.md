# Prepare a local Smart Channel

Use `rocks.py` to check an ordered list of local MP4 clips, prepare an import for the open player or read back the operator's picks. The tool runs directly from this directory on Linux with Python 3.11 or later and `/usr/bin/ffprobe` with the `fd` protocol. No third-party Python packages are needed. It never launches the player, requests playback, shares a list or changes permissions.

## Make a private plan

Create `plan.json` in a private, unsynced directory. Give each input, return or picks list a distinct title and owner label. Keep the exact plan for later readback. Replace the example path and digest with the canonical path and SHA-256 of your clip.

```json
{
  "owner": "review-input",
  "title": "Review clips",
  "items": [
    {
      "id": "clip-01",
      "title": "Opening",
      "path": "/absolute/path/to/your/Videos/clip.mp4",
      "durationSec": 10,
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
    }
  ]
}
```

- Supply 1–250 distinct item IDs and file paths in playback order. Owner and item IDs start with an ASCII letter or digit. Use up to 96 ASCII letters, digits, dots, underscores or hyphens. Keep playlist titles within 120 characters and clip titles within 160. Avoid the reserved Local and Linked prefixes.
- Use your own regular local MP4 files under `~/Videos` or `~/Media`. Give canonical absolute paths with no symlinks. Keep files and the plan free of group or public write permission. The player can apply narrower media rules. The adapter limits input JSON to 2 MiB and reserves space within a 1 MiB RPC frame.
- `durationSec` is your nonnegative whole-second estimate. Dry-run verifies a video stream and hashes the full file. It does not measure duration, assess quality or contact the player. Readback checks the saved label and estimate against the plan.

## Preview and confirm

Run from this directory with paths to your private files. Close any pending import first. Rocks holds one preview at a time.

```sh
umask 077
python3 -B rocks.py dry-run plan.json
python3 -B rocks.py bundle plan.json --output clips.aimvc.json
python3 -B rocks.py preview plan.json --bundle clips.aimvc.json
```

The bundle contains private paths. Creation is exclusive with mode 0600. Preview checks the plan, current clips, bundle and existing desktop owner before requesting the stock import sheet over a private local socket. It can raise the existing window. A successful request does not confirm a save. You can also drag the bundle into the player yourself.

Check the title, sources and item count, then click **Import**. **Import & Watch** starts playback. Use readback before the next import. Manually importing the same file twice can create two lists.

The import bundle omits a channel ID so Rocks can assign a fresh one. To use the separate [offline range review](../../docs/LOCAL-REVIEW.md), export the saved Smart Channel again and pass that export to `--playlist`.

## Read back picks

```sh
python3 -B rocks.py readback plan.json
python3 -B rocks.py readback plan.json --title 'My picks'
```

Edit order and remove unwanted clips in Playlist Studio. Keep sequential mode. Readback opens the saved catalog read-only, verifies both file URLs and each retained clip digest, and returns stable `ids` in order. `changed` compares membership and order with the supplied plan. `sha256` covers ordered ID and clip digest pairs. `manifestSha256` covers the full original plan. Keep `channelId` to pin subsequent lookups with `--channel-id`. Success output includes the operator's title and IDs. Keep it private.

An operator-created copy has a new channel ID. Give it a unique title and use `--title`. JSON reimport retains the owner marker in the query field. When a merge creates a blank query, only an explicitly named nonempty subset is accepted while the original owner-marked list remains present. The owner marker identifies local plan provenance. It provides no authentication or access control.

## Optional direct creation

Only use `create` if you are the sole editor, the app has loaded the current catalog and you intend to save a new list. Check `ready` in the status result. Prefer the preview path if the desktop and service are both open or if a second writer has been active.

```sh
python3 -B rocks.py status
python3 -B rocks.py create plan.json
python3 -B rocks.py readback plan.json
```

Status verifies an already running owner and its private local MCP socket. For systemd activation it also checks the user socket, trigger and owner service PID. The executable must match `omarchy-rocks` in `~/.local/bin`, `/usr/local/bin` or `/usr/bin`. Creation requires local media, Co-Drive, the wheel released, safe local writes already granted and a single owner. Required runtime grants must go through the stock client.

The tool rejects existing titles and matching plan revisions. Before creating, it compares saved and live Smart Channel IDs, titles, editable metadata and all track data in memory. Protected local or linked channels and oversized replies block direct creation. It requests one new list with `tune` disabled and checks both the live result and saved catalog, including existing lists. With playback sharing off, the player checks the current channel and playback flags during the write and returns only whether they stayed unchanged. When players return the fields, the tool also compares them before and after creation.

A Privacy Shield lock blocks these commands. A stale lock also blocks the tool. Manage shield state in Rocks.

The player does not watch the file for changes or expose a transaction across these checks. Some catalog fields, including the query marker, are absent from live readback. Never switch writers or edit concurrently. An interrupted or failed check can follow a successful save. Inspect readback before retrying. There is no automatic retry, update, deletion or rollback.

## Test in a disposable profile

From the repository root with the standard Rocks build dependencies and Kit checkout available, run the following commands.

```sh
cmake -S . -B build -DOMARCHY_ROCKS_TEST_PLAYLIST_TOOL=ON
cmake --build build --parallel 2
dbus-run-session -- ctest --test-dir build -R '^omarchy_rocks_playlist_tool_tests$' --output-on-failure
```

Tests use the bundled clips, temporary profiles, a private headless player and a Qt import receiver. They exercise rejection, persistence, reordered subsets and restart without a desktop session.
