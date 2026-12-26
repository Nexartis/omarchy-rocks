## Summary

<!-- Describe what this PR changes and why. -->

## Type of Change

- [ ] Bug fix
- [ ] New feature / UX polish
- [ ] Visual skin / theme asset
- [ ] Agent OS / OmarchyKit / Daemon / MCP / ACP
- [ ] Packaging / distribution / CI
- [ ] Documentation

## Verification Checklist

- [ ] `./bin/test -V` passes 100% with 0 compiler warnings and 0 runtime QML warnings
- [ ] ASan+UBSan build (`build-asan/`) passes `ctest --output-on-failure`
- [ ] `/usr/lib/qt6/bin/qmllint -I src -I build/omarchy-kit-build/qml --unqualified disable src/Main.qml src/OmarchyUI/*.qml src/views/*.qml` passes cleanly
- [ ] `desktop-file-validate share/omarchy-rocks.desktop` and `appstreamcli validate --no-net share/omarchy-rocks.metainfo.xml` pass with 0 warnings
- [ ] `ldd build/omarchy-rocks` links `libsqlcipher.so.0` only (zero `libsqlite3.so`)
- [ ] All new `qsTr(...)` / `tr(...)` strings synced in both `src/i18n/en.json` and `src/i18n/da.json`
- [ ] Live `./bin/qa-oaei --disposable-profile` passes (if touching runtime, Bezz MCP/ACP, skins, cast, or playback)
- [ ] Security invariants preserved (`0600` atomic secret storage, `--` subprocess args, `SO_PEERCRED` provenance, zero hardcoded secrets)
- [ ] Screenshot attached (for UI or visual skin changes)
