# Omarchy Rocks (`omarchy-rocks`)

> Native **C++20 / Qt 6 Quick** Wayland cinema, live OCME broadcast network player, single-owner Agent OS daemon (`--daemon`, `acp`, `--mcp-bridge`), zero-overlap split-pane UX, and **Bezz** AI curator for **Omarchy Linux** and modern Linux desktops (`Nexartis/omarchy-rocks`, showcase at [nexartis.github.io/omarchy-rocks](https://nexartis.github.io/omarchy-rocks/)). Installs `omarchy-rocks` with zero-breakage `aimvc` / `aimvc-omarchy` compatibility symlinks and `omarchy-rocks://`, `omarchyrocks://`, `aimvc://`, and `omarchytv://` URI scheme support.

![AIMVC Lunar](docs/screenshot.png)

An open-source native **C++20 / Qt 6 Quick** Wayland broadcast & personal VoD archive player built for **Omarchy Linux** and Linux desktops — pairing live **OCME** broadcast network playback (`musicvideochannel.ai`, `prod.ocmeregistry.com`, and CH 10 `eacctv.com`) with **Bezz**, an Omarchy Agent OS AI curator powered by [**OmarchyKit**](https://github.com/Nexartis/omarchy-kit) ([docs](https://nexartis.github.io/omarchy-kit/) · `Core`, `Dbus`, `Crypto`, `AgentMesh`, `PlatformGui`, `UI`) for building, organizing, and sharing playlists from open internet video sources and an encrypted local Video Vault.

## Highlights

- **Zero-Overlap Full App Mode & Multi-Channel OCME Broadcast:** Live HLS playback across the OCME network (`musicvideochannel.ai` & `prod.ocmeregistry.com`) inside a strict zero-overlap split-pane layout (`48px` `TopChromeBar`, `66px`/`78px` `BottomControlDock`, and docked `rightPanelSlot` side-by-side or portrait-stacked) with per-channel accent tinting, Show Wheel deck switching, real-time On Air show/track telemetry, weekly schedule guide, loopback RFC 8216 live-edge HLS proxy with automatic slot-rotation variant refresh, and **one-time passwordless Sentinel email + Ed25519 machine enrollment**.
- **Top-Right 10-Channel OCME Quick Switcher (`Click` or `950ms` Hover-Dwell):** Click or hover-dwell for `950ms` on the top-right channel pill to view all 10 OCME channels (CH 01–10 including CH 10 Cybernetic Lab at `eacctv.com`, tuned via `1–9` / `Alt+0`) with live status and per-channel accent tinting — docked in the right panel slot with zero video overlap in Full App Mode, or popping seamlessly below the trigger in Minimal/Fullscreen Mode.
- **Single-Owner Headless Daemon & Omarchy Agent OS Integration:**
  - `omarchy-rocks --daemon` runs a pure QtCore/QtNetwork headless daemon (zero Wayland required) with systemd user socket activation (`omarchy-rocks.service` + `omarchy-rocks-{acp,mcp,control}.socket`), `0700` runtime dir, `0600` `AF_UNIX` sockets (`acp.sock`, `mcp.sock`, `control.sock`), single-owner `daemon.lock`, and **SQLCipher** (`libsqlcipher`) encrypted persistence.
  - **Agent connections.** `omarchy-rocks acp` connects to `acp.sock` or runs in-process when the socket is absent. Clients using the preview protocol must switch to standard ACP and send `protocolVersion: 1` during initialization. The static discovery file `agents.d/bezz.json` lists Bezz’s capabilities. The daemon signs the separate A2A agent card returned by `agents.card`. Bezz clears interrupted or cancelled ACP turns without retrying them in the local curator.
  - **Dual-Spec MCP (`2025-11-25` + `2026-07-28`):** `omarchy-rocks --mcp-bridge` exposes **38 strict `bezz_*` JSON Schema tools** over owner-verified `AF_UNIX` `mcp.sock` with attenuated `rg_` RuntimeGrants, `herdr` pane scoping, per-session `TaintLatch` escalation (`sensitiveReadHint`), ActionGate exception approvals, and inline elicitations (loopback TCP is disabled by default unless `OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP=1`).
  - **Agents & Trust UI (`Shift+J`):** Inspect local daemon sockets, toggle the `$OMARCHY_MESH_SOCK` **Privacy Shield** (instantly redacting MPRIS2 metadata to `Private Session`), view the discovery manifest and signed A2A agent card, and mint/revoke `rg_` runtime grants directly inside Liquid Glass sheets.
- **Declarative Skin Engine (`AIMVC Lunar` + `Solunaria` + User Drop-Ins):**
  - **AIMVC Lunar** *(default)*: Cyber-lunar astronaut watching a real-time waving **AI Music Video** flag over a living Mandelbrot micro-detail night sky, electric cyan/indigo obsidian palette, and bespoke Teenage Engineering broadcast iconography (47 original geometric SVGs).
  - **Solunaria · Anunnaki Archive**: Observatory terrace featuring the eight-pointed Star of Inanna (Dingir), Sharru ziggurats, Gaia-BH21 black hole, hammered-gold/lapis/Eridu-teal palette, 7 sacred-geometry icon overrides, and 3 matching Solunaria Bezz bumpers.
  - Switch live via `T` (cycle skins), the top-right **Skin** button, **Settings (`S`)**, **Command Palette (`Ctrl+K`)**, or **Bezz MCP** (`bezz_set_skin`). Drop custom skin folders into `~/.local/share/omarchy-rocks/skins/<id>/skin.json` and hit **Reload skins** (existing `~/.local/share/aimvc/` data migrates non-destructively on first launch).
- **Smooth Minimal Player (`X`) & Floating Mini Player (`P`):** Press `X` (or click the header Minimal toggle) to smoothly slide Full App chrome (`TopChromeBar`, `BottomControlDock`, and docked panels) to `0px`, revealing a pure edge-to-edge stream with 2400ms idle cursor hiding and instant wakeup on mouse motion while preserving drawer/stats state for restoration; or press `P` to collapse down to the desktop-anchored floating mini player at its exact desktop coordinates on Hyprland.
- **Instant Local Bezz Pre-Roll Bumpers:** Seamless 30fps H.264 looping Bezz broadcast bumpers play instantly while tuning or buffering (zero generic spinning loaders). Drop extra `.mp4`/`.webm` clips into `~/.local/share/omarchy-rocks/preroll/` to expand the rotation automatically.
- **Bezz — Native Omarchy Agent OS Curator (`J`) & A2A Thread Mesh:** Clean conversation & interactive crate rail connected to your Omarchy OS agent (`agy`, `opencode`, `claude`, `codex`, `pi`, or deterministic Local Curator) with zero API keys, **38 `bezz_*` MCP tools** (crate inspection, metadata/tag editing, track reordering/sorting/creator-interleaving, in-place shuffling, crate reordering, track jumping, undo, opaque `bezz_search_library` vault discovery, Share Vault `bezz_vault_{send,pull,list,transfers}`, linked playlist `bezz_playlist_link_{status,create,accept,sync,revoke}`, and `bezz_screening_mark`), Bezz A2A Thread Mesh (`mesh.receive_envelope`), plus `Observe` / `Co-Drive` / `Autopilot` authority & harness/model settings in **Settings (`S`)** / **`Shift+J`**.
- **Local Video Vault, E2EE Share Vault & Signed ContentVault v2 (`LocalVaultManager`, `VaultStreamProxy`, `LinkedPlaylistManager`):**
  - **Local Video Vault (`scripts/omarchy-vault-sync.py`):** SHA-256 deduplicated catalog of finished studio renders (`omarchy.local-video-vault/v1` + `omarchy.media-sidecar/v1`) persisted in an owner-only **SQLCipher** vault catalog (`0600`) with session-scoped `TaintLatch` enforcement, OCME upload tracking, and automatic Local Studio Smart Channels.
  - **E2EE Share Vault & RAM-Only `VaultStreamProxy`:** Multi-select local vault clips to encrypt (`X-Wing` KEM DEK wrap + per-chunk `AES-256-GCM` + domain-separated SHA-256 Merkle proofs) and sync via signed **ContentVault v2** (`BlobObjectV2` / `ContentVaultDO`, `Authorization: VaultGrant`). Private streams play through a loopback-only, RAM-only `VaultStreamProxy` (max 8 chunks LRU with `OPENSSL_cleanse`, opaque slot URLs, strict `0600`/`Origin` guards, LAN `CastManager` refusal, and `MprisService` redaction).
  - **One-Way Signed Linked Playlists (`LinkedPlaylistManager`):** Share `omarchy.signed-linked-playlist/v1` manifests with monotonic epoch/revision lineage, X-Wing epoch DEK re-wrapping with 0s collaborator revocation, and timestamped `omarchy.screening-marker/v1` studio review markers.
- **Featured & Community Playlist Hub (Cloudflare D1 + Remote MCP):** Browse featured launch playlists and community drops right inside the Guide's **Discover** tab or at `https://omarchyrocks.com/#playlists` with full-text search, genre/mood metadata, 1–5★ ratings, and comments. Publishing, rating, and commenting are secured for authorized enrolled Omarchy machines & Sentinel members.
- **Personal VoD & Open Internet Archive (100% Local, Zero Account Required):**
  - Search and curate across **YouTube** (`yt-dlp` + Atom RSS), **PeerTube / SepiaSearch**, **Internet Archive**, **NASA 4K**, **media.ccc.de**, **iptv-org** (legal Free-to-Air live TV), custom **M3U/M3U8**, and local **`~/Videos`**.
  - **Playlist Studio (`E` or double-click):** Rich metadata editing (genre, mood, tags, description, curator note), inline URL quick-add, drag-and-drop & 1-click `↑↓` track reordering, drag-to-merge playlists in the guide, deduplicate, shuffle, link health checking, Bezz recursive expansion, and 20-step Undo (`Ctrl+Z`).
  - **4-Way Zero-Lock-In Sharing:** Serverless compressed links (`omarchy-rocks://`, `omarchyrocks://`, `aimvc://`, and legacy `omarchytv://`), `.m3u8`, `.aimvc.json`, and optional `gh gist` publishing with safe host-inspection preview on import.
- **Native Creator Upload & Collaborator Split Sheet Studio (`U`):** Click **Share Video** (`U`) to upload videos directly to your OCME Creator collection or submit to Showrunners with OpenSSL SHA-256 preflight, live Registry collaborator search, and authoritative 100% Split Sheets.
- **Bundled Curated Starter Playlists (7 Playlists · 119 Tracks):** Ships ready out of the box with zero account required.
- **Multi-Protocol LAN Casting (`C`):** Native Chromecast (CastV2 TLS), DLNA/UPnP Smart TVs & Roku, AirPlay (with automatic Safari QR fallback), Kodi, secondary HDMI/DP monitors, and an opt-in read-only LAN Web Receiver + crisp native QR code.
- **Native Omarchy Craft (`OmarchyKit` + `src/OmarchyUI/` & `src/platform/`):** Pure `QtQuick.Controls.Basic` + `MultiEffect` glassmorphism, bundled **Poppins** + **JetBrains Mono** fonts, optional live Omarchy `colors.toml` theme toggle, Hyprland window rounding, fluid responsive tiling, full MPRIS2 (with Privacy Shield redaction) + PipeWire video role, idle inhibition, and live Omarchy language switching (`en`, `da`, RTL).

![Solunaria Skin](docs/screenshot-solunaria.png)

## Keyboard Shortcuts

| Key | Action |
| --- | --- |
| `Enter` | Watch selected channel |
| `Space` | Play or pause |
| `X` | Toggle Minimal Player mode (smoothly collapses chrome & hides idle cursor) |
| `H` | Back to Home (keeps video playing in the floating stage) |
| `F` | Toggle fullscreen |
| `P` | Toggle floating mini player (desktop-anchored compact shell) |
| `T` | Cycle visual skins |
| `Z` | Toggle full-bleed Fill / Aspect Fit |
| `↑` / `↓` or `PgUp` / `PgDn` | Previous / next channel |
| `1–9` / `Alt+0` | Tune OCME CH 01–10 directly |
| `G` | Toggle Guide & Weekly Schedule |
| `J` / `Ctrl+J` | Toggle **Bezz** AI curator |
| `Shift+J` | Bezz OS Agent permissions, Agents & Trust inspector, and Privacy Shield |
| `C` | Cast to TV or LAN screen (QR / Chromecast / DLNA / AirPlay / Kodi) |
| `U` | **Have a video to share?** (OCME Upload & Split Sheet Studio) |
| `E` | Edit active smart playlist in Playlist Studio |
| `Ctrl+Z` | Undo last playlist edit |
| `Shift+P` / `Shift+N` | Previous / next track in active Smart Channel |
| `[` / `]` | Decrease / increase VoD playback speed |
| `V` | Toggle closed captions |
| `Ctrl+K` | Open Command Palette (channels, commands, skins) |
| `Ctrl++` / `Ctrl+-` / `Ctrl+0` | Scale / reset UI zoom |
| `/` | Focus guide search filter |
| `B` | Toggle ambient glow & living sky motion |
| `I` | Toggle stream telemetry HUD |
| `M` | Mute or unmute (mouse wheel over video adjusts volume) |
| `R` | Reload current stream |
| `A` / `S` | Add M3U or share link / Channel settings & Skin Picker |
| `?` / `Esc` / `Q` | Shortcuts / Close overlay / Quit |

## Install on Linux (Auto-Detect OS & CPU Architecture)

The one-line installer automatically detects your Linux distribution (Omarchy / Arch / Ubuntu / Debian / Fedora) and CPU architecture (`x86_64` or `aarch64` / ARM64), verifies the release `SHA256SUMS` checksum, and installs `omarchy-rocks` (plus `aimvc` and `aimvc-omarchy` compat symlinks) to `~/.local/bin`:

```bash
curl -fsSL https://omarchyrocks.com/install.sh | bash
```

Or directly from GitHub:

```bash
curl -fsSL https://raw.githubusercontent.com/Nexartis/omarchy-rocks/prod/scripts/install.sh | bash
```

Supported release targets (built automatically via [`.github/workflows/release.yml`](.github/workflows/release.yml)):
- **Arch / Omarchy Linux (`x86_64`)** — prebuilt `.tar.gz` + native [packaging/PKGBUILD](packaging/PKGBUILD)
- **Portable Linux (`x86_64`)** — prebuilt `.tar.gz` (Ubuntu / Debian / Fedora)
- **Linux ARM64 (`aarch64`)** — prebuilt `.tar.gz` (Omarchy ARM64, Raspberry Pi 5, ARM64 workstations)
- **Any other Linux target** — automatic `--from-source` CMake build fallback

## Build, Test & Install from Source (Arch / Omarchy Linux)

```bash
sudo pacman -S --needed base-devel cmake openssl sqlcipher zlib \
  qt6-base qt6-declarative qt6-multimedia qt6-multimedia-ffmpeg \
  qt6-svg qt6-wayland yt-dlp

# Build (automatically resolves installed OmarchyKit 0.5 or sibling ../omarchy-kit)
# & run unit, QML, i18n, daemon, ACP/MCP, security, vault, proxy, upload, layout, and skin QtTest checks
./bin/test -V

# Configure & install locally to ~/.local/bin/omarchy-rocks (plus aimvc/aimvc-omarchy symlinks,
# ~/.local/share/systemd/user units, skins, bumpers, desktop entry & icon)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=~/.local
cmake --build build -j"$(nproc)"
cmake --install build

# Clean uninstall (preserves user config/keys/custom drop-ins)
./scripts/uninstall.sh
```

Or package natively with Arch `makepkg` using [packaging/PKGBUILD](packaging/PKGBUILD).

The [local playlist tool](tools/playlist-review/README.md) checks ordered MP4 clips, prepares a new Smart Channel import and reads back operator picks.

For the optional [Bezz local playlist review](docs/LOCAL-REVIEW.md), use the reviewed Kit playlist codec and enable `OMARCHY_ROCKS_BUILD_REVIEW`. The terminal tool freezes one private range for Squircle or Open Creator Studio without starting the player or delivering a message.

## Contributing & Pull Requests

Contributions, new open-stream connectors, visual skins, and bug fixes are welcome!
- Read [CONTRIBUTING.md](CONTRIBUTING.md) before opening a PR.
- Fork the repository, create a feature branch, run `./bin/test -V` and `qmllint`, and open a Pull Request — every PR is reviewed and approved by the maintainer (`@tony-nexartis` via [`.github/CODEOWNERS`](.github/CODEOWNERS)) and validated by CI before merge.

## CLI, Headless Daemon & Internal Omarchy Dev QA

```bash
omarchy-rocks --channel mvc-live  # Tune directly into the 24/7 broadcast
omarchy-rocks --daemon            # Run single-owner headless daemon (acp.sock / mcp.sock / control.sock)
omarchy-rocks acp                 # Run bidirectional ACP v1 stdio <-> acp.sock bridge
omarchy-rocks --mcp-bridge        # Run dual-spec MCP (2025-11-25 + 2026-07-28) stdio <-> mcp.sock bridge
omarchy-rocks --version           # Print version (headless-safe)

# Optional systemd user socket activation
systemctl --user enable --now omarchy-rocks-acp.socket omarchy-rocks-mcp.socket omarchy-rocks-control.socket

# Live QA leaves test playlists in the running desktop. Use a disposable Co-Drive profile.
./bin/qa-oaei --disposable-profile

# Validate desktop entry & AppStream metadata
desktop-file-validate share/omarchy-rocks.desktop
appstreamcli validate --no-net share/omarchy-rocks.metainfo.xml
```

### Partner Broadcast Server & Testing Notes
- By default, `omarchy-rocks` connects to `https://www.musicvideochannel.ai` for the 24/7 partner HLS channel and Sentinel enrollment.
- For local or staging server testing, set an override in **Settings (`S`) -> Session origin override** or pass `OMARCHY_ROCKS_MVC_ORIGIN=http://127.0.0.1:8787` (legacy `AIMVC_MVC_ORIGIN` is still honored).
- All personal VoD sources (YouTube, PeerTube, Internet Archive, NASA 4K, CCC, iptv-org, M3U, local media) and Bezz curation work 100% locally with zero external account required.

## Security & License

- See [SECURITY.md](SECURITY.md) for our `0600` secret handling, SQLCipher encrypted store, Ed25519 + ML-DSA-65 cryptographic identities, `SO_PEERCRED` `AF_UNIX` provenance, `herdr` pane scoping, Privacy Shield MPRIS2 redaction, and ACP/MCP tool-gating model.
- Source code and original UI vectors are licensed under the **MIT License** — see [LICENSE](LICENSE), [NOTICE](NOTICE), and [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) for bundled fonts, Omacut/Omarchy lineage, and brand asset notices.
