# Contributing to Omarchy Rocks (`omarchy-rocks`)

Thank you for contributing! This project also serves as a **reference showcase for native Omarchy Linux C++20 / Qt 6 Quick apps and single-owner Agent OS daemons** built on **OmarchyKit**, so we keep code quality, modularity, visual craft, and security invariants high.

## Prerequisites (Arch / Omarchy Linux)

```bash
sudo pacman -S --needed base-devel cmake openssl sqlcipher zlib \
  desktop-file-utils appstream \
  qt6-base qt6-declarative qt6-multimedia qt6-multimedia-ffmpeg \
  qt6-svg qt6-wayland yt-dlp
```

Ensure a sibling checkout of [`Nexartis/omarchy-kit`](https://github.com/Nexartis/omarchy-kit) (e.g. `../omarchy-kit` or `-DOMARCHYKIT_SOURCE_DIR=/path/to/omarchy-kit`) or an installed `OmarchyKit` CMake package is available.

## Development Loop

```bash
# Build & run the full offscreen QtTest suite (63 unit, QML, i18n, daemon, ACP/MCP, HLS, security, layout, and skin checks)
./bin/test -V

# ASan + UBSan verification build (use Unix Makefiles)
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build build-asan -j"$(nproc)"
QT_QPA_PLATFORM=offscreen ctest --test-dir build-asan --output-on-failure

# Offline HTTP and stdio contract tests (synthetic responses, no desktop required)
python3 -I -B tests/test_qa_oaei.py

# Use a running disposable Co-Drive desktop with the wheel released.
# Use an in-process daemon on a dedicated session bus with the primary MPRIS2
# name available. The GUI PID needs a visible Hyprland window and at least
# one readable user journal entry since launch. Missing evidence stops the run.
# The flag acknowledges the profile. It does not isolate the desktop for you.
# Leave removal requests unapproved. Discard the profile after checking the reported fixture IDs.
# Verify approved deletion and destructive merges separately in the trusted UI.
./bin/qa-oaei --disposable-profile

# Static QML lint (must stay clean of layout/property/shadowing warnings)
/usr/lib/qt6/bin/qmllint -I src -I build/omarchy-kit-build/qml --unqualified disable src/Main.qml src/OmarchyUI/*.qml src/views/*.qml

# Validate desktop entry, AppStream metadata & SQLCipher-only linkage
desktop-file-validate share/omarchy-rocks.desktop
appstreamcli validate --no-net share/omarchy-rocks.metainfo.xml
ldd build/omarchy-rocks | grep -E 'sqlcipher|sqlite3'

# Visual offscreen verification across tile sizes, dark, light, Danish, and RTL Arabic
omarchy agent look app --size 1280x760 -- ./build/omarchy-rocks
omarchy agent look app --size 460x380 --keys "j" -- ./build/omarchy-rocks
omarchy agent look app --size 1280x760 --theme catppuccin-latte -- ./build/omarchy-rocks
omarchy agent look app --size 1280x760 --language da --keys "g" -- ./build/omarchy-rocks
omarchy agent look app --size 1280x760 --language ar --keys "g" -- ./build/omarchy-rocks

# Install locally to ~/.local/bin/omarchy-rocks (plus aimvc/aimvc-omarchy compat symlinks,
# systemd user units, desktop entry & icon)
cmake --install build --prefix ~/.local
```

## Coding & Architecture Rules

1. **Respect layer boundaries** (see [ARCHITECTURE.md](ARCHITECTURE.md)):
   - `src/platform/` (`omarchy_platform`) and `src/agent/{omarchy_host_probe,consent_store,acp_client,cli_agent_client,mcp_loopback}.*` (`omarchy_agent_os`) must remain **app-agnostic** (parameterized via `AppIdentity`).
   - `src/OmarchyUI/` and `Omarchy.UI 1.0` must remain pure `QtQuick.Controls.Basic` + `QtQuick.Effects` — **no `QtQuick.Controls.Material` or KDE Frameworks imports**.
2. **Never block the Qt event loop:** All network, subprocess (`yt-dlp`, `agy acp`), and MCP tool calls must be asynchronous.
3. **Zero compiler & QML warnings:** Builds compile with C++20 and `-Wall -Wextra -Wnon-virtual-dtor`; `windowLoadsAndAnswersTheKeyboard()` fails on any runtime QML warning. Use `Font.DemiBold` (never `Font.SemiBold`).
4. **Keep i18n catalogs synchronized:** Every user-facing string must use `qsTr(...)` / `tr(...)` and appear in both `src/i18n/en.json` and `src/i18n/da.json` (`englishCatalogListsEveryString` and `catalogsMatchTheEnglishOne` enforce this automatically).
5. **Preserve security invariants:** All secret/state writes use `omarchy::fs::writeAtomicFile(..., true)`; `omarchy-rocks` links `libsqlcipher.so.0` only (never `libsqlite3.so`); loopback TCP MCP remains opt-in off by default; `SO_PEERCRED` provenance, `herdr` verification, `ActionGate`, and Privacy Shield fail-closed guards must never be weakened.

## Pull Request & Review Process

1. Fork the repository and branch from `dev` (never push directly to protected branches).
2. Keep PRs focused, include unit tests for any logic/security/protocol changes, and attach screenshots for UI or skin updates.
3. Open a Pull Request using our PR template — CI automatically runs build, `./bin/test -V`, headless CLI/install checks, SQLCipher link checks, desktop/AppStream validation, and `qmllint`, and `@tony-nexartis` is automatically assigned via `.github/CODEOWNERS` for review and approval before merge.

## Pull Request Checklist

- [ ] `./bin/test -V` passes 100% with 0 compiler and 0 QML warnings
- [ ] ASan+UBSan `build-asan/` passes `ctest --output-on-failure`
- [ ] `./bin/qa-oaei --disposable-profile` passes all 8 live surfaces
- [ ] `qmllint`, `desktop-file-validate share/omarchy-rocks.desktop`, and `appstreamcli validate --no-net share/omarchy-rocks.metainfo.xml` report 0 warnings
- [ ] `ldd build/omarchy-rocks` links `libsqlcipher.so.0` only (`libsqlite3=0`)
- [ ] Visual changes verified with `omarchy agent look app` (quarter-tile + desktop + `catppuccin-latte` light + RTL)
- [ ] New strings added to `src/i18n/en.json` and `src/i18n/da.json`
- [ ] Security-sensitive changes include unit tests in `tests/aimvc_tests.cpp`
