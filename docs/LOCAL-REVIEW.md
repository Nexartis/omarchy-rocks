# Review one local recording with Bezz

Use `omarchy-rocks-review` to prepare a one-item playlist for Squircle (Nabu) or Human Creativity Studio (Vela). This offline tool runs separately from the player. It can check an explicitly selected local Smart Channel export. It never opens the profile database, changes saved playlists, plays media, calls an agent or delivers a message.

## Build and test

Use a Linux checkout with the normal Rocks dependencies, a sibling Kit source tree with the reviewed playlist v1 codec and `/usr/bin/ffprobe` with the `fd` protocol. The review tool builds by default with Kit 0.4. The CI build uses v0.4.0. The commands below assume the sibling directory is named `kit`.

```bash
umask 077
cmake -S . -B build -DOMARCHY_ROCKS_BUILD_REVIEW=ON \
  -DOMARCHYKIT_SOURCE_DIR="$PWD/../kit"
cmake --build build --target omarchy_rocks_review_tests --parallel 2
ctest --test-dir build -R '^omarchy_rocks_review_tests$' --output-on-failure
```

The local file mode needs Linux `openat2`, `/proc/self/fd` and a private destination filesystem that supports `O_TMPFILE`. Run in a private terminal. Paths passed as arguments can appear in shell history and the local process list. Choose local, unsynced folders that you control.

## Inspect and save

Try this with the four-second silent clip bundled with Rocks. It leaves the original untouched.

```bash
umask 077
review_dir=$(mktemp -d "$PWD/build/review.XXXXXXXX")
build/omarchy-rocks-review --review --target squircle \
  --root "$PWD/assets/preroll" --file bezz-booth-decks.mp4 \
  --in-ms 125 --out-ms 1500 --save-in "$review_dir"
```

1. Type `INSPECT` to let Bezz inspect the **whole recording** and compute its SHA-256. The recording stays on disk. Press Ctrl+C to interrupt.
2. Check the intended reviewer, original duration, selected interval, screening status and digest. Times use the original timeline. The start is inclusive and the end is exclusive.
3. Type `SAVE` to create a new private JSON file in the chosen directory. Press Enter at either prompt to cancel. A changed source or an active Privacy Shield blocks saving.

For a longer recording, use `--in-ms 90000 --out-ms 150000` to mark 01:30 through 02:30. Set `--target open-creator-studio` for Studio (Vela). The request keeps the `co-drive` wire identifier. Use `--screening needs_fix` to flag a problem. The default is `unreviewed`. Neither status clears rights or grants access. Add `--expect-sha256` with the lowercase inventory digest to require an exact match.

The approved root must be an absolute path to a specific local folder. The file must be a relative path under it. Choose one MP4, MOV, M4A or WAV file. Symlinks, parent traversal, nested mounts and nonregular files are rejected. The save folder must already exist, belong to you and have mode `0700`. The file has mode `0600` and cannot replace an existing file. The command does not provide an encrypted store.

## Check a Smart Channel item

Choose an existing private Rocks JSON export (`*.aimvc.json`) and one local item ID from its `items` array. The export can contain private paths. Keep it in an unsynced folder. Use `--playlist` and `--item-id` together with the same approved folder and file you would use to inspect a recording directly.

This example assumes you already have a private export, the selected id and a recording in your local project. Replace the example folder and IDs with your own.

```bash
umask 077
review_dir=$(mktemp -d "$PWD/build/review.XXXXXXXX")
build/omarchy-rocks-review --review --target squircle \
  --playlist "$PWD/project/set.aimvc.json" --item-id local-example \
  --root "$PWD/project/recordings" --file set.mp4 \
  --in-ms 90000 --out-ms 150000 --save-in "$review_dir"
```

- The selected item ID must occur exactly once. It must identify a non-live `local` row whose `sourceUri` and `playableUrl` both match the file you chose. The command never opens a URL from the export. It accepts a Rocks v1 JSON bundle up to 2 MiB with 1–250 items.
- **Playlist** shows the SHA-256 of the entire private export. Add `--expect-revision` with a previously recorded lowercase digest to require the same bytes on a later run. Reordering, updating another row or changing the export timestamp requires a fresh review. `--expect-sha256` separately checks the source recording.
- **Revision** identifies the selected item and range in the pathless proposal. The private channel ID, export digest, item ID and all unrelated rows stay outside it. **Review** names the exact JSON request.
- At `SAVE`, Rocks rechecks the source file identity, membership, export digest and Privacy Shield before creating the snapshot. Press Enter to decline. To produce only a preview, use `--dry-run --allow-inspect` and omit `--save-in`.

The supplied export is the local revision being checked. The command cannot see edits that were never written back to that file. Export a fresh bundle after editing a Smart Channel. Keep the expected digest separately if a later local handoff must recheck the same playlist. Saving is a local decision only.

## Preview without saving

Use `--dry-run --allow-inspect` instead of `--review` with a local file and omit `--save-in`. For metadata already in an inventory, omit all file arguments. This example uses a synthetic digest. Metadata mode validates the inputs without checking a recording.

```bash
build/omarchy-rocks-review --dry-run --target squircle \
  --sha256 "$(printf 'a%.0s' {1..64})" --bytes 5000000 \
  --duration-ms 180000 --media-type video --in-ms 90000 --out-ms 150000
```

Standard output contains exactly one canonical `omarchy.playlist-handoff/v1` object with no trailing newline. A shell redirect or pipe can expose its contents. Keep even the pathless request private.

## Recognize the saved version

- The source digest covers the full recording. Size and duration also describe the original. The marked range is a review instruction, never a media access control.
- The playlist ID uses `pl_` followed by the SHA-256 of the canonical item. Changing the source, range or screening status creates a new revision. The same revision can be proposed to either reviewer.
- Each invocation creates fresh request IDs and a UTC timestamp. The filename is the SHA-256 of the exact canonical request followed by `.json`. Reuse the original bytes for a retry. Check with `sha256sum "$review_dir"/*.json` before inspection.
- The request contains generic titles, the proposed reviewer and a fixed request for review only. It omits paths, filenames, destinations, account details, media bytes, free-form notes and permissions. A digest alone proves neither origin nor consent.

The tool checks the workstation Privacy Shield and any additional Rocks lock directory. It has no live peer, runtime grant, authenticated sender, private thread, cloud permission or automatic execution path. Never use a local snapshot as authority to open, transfer, edit, register or publish media.

## Check a Studio screening note

Keep the private request for the **current** range prepared for Studio and the draft reply in separate files. Use the absolute path of that saved request, even if you later changed its filename.

```bash
build/omarchy-rocks-review --check-note "$PWD/original.json" < reply.json
```

This command checks two local v1 drafts, each at most 65,536 bytes. Rocks still addresses Studio requests to `open-creator-studio/co-drive`. It accepts a reply from that same app with the current `vela` or legacy `co-drive` agent identifier, addressed to `omarchy-rocks/bezz`. It recomputes the original playlist ID, then compares every item field after excluding the returned marker. It accepts exactly one unreviewed point inside the marked interval. A note at the first millisecond is valid. A note at the exclusive end is outside the selection.

A match returns `status` set to `unverified`, the canonical reply digest in `sha256`, the original recording time in `position_ms` and `executed` set to `false`. Invalid or stale input, an unreadable original or an active Privacy Shield returns a nonzero exit status without a result. Neither titles nor note text are printed.

The original you choose defines the current revision. The command does not look up a newer playlist, authenticate either party, check the recording, apply the note, store a reply or provide replay protection. Requests for the same exact item share a revision, even across separate sessions. Keep drafts local and review note contents as untrusted text.
