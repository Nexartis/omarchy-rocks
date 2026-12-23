#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Auto-detecting Linux installer (and uninstaller) for Omarchy Rocks (omarchy-rocks).
# Detects OS, CPU architecture (x86_64 / aarch64), and distro (Omarchy / Arch / Ubuntu / Debian / Fedora),
# downloads the matching signed GitHub Release tarball, verifies SHA-256, and installs cleanly.
#
# Usage:
#   curl -fsSL https://omarchyrocks.com/install.sh | bash
#   curl -fsSL https://raw.githubusercontent.com/Nexartis/omarchy-rocks/prod/scripts/install.sh | bash
#   ./scripts/install.sh [--prefix <dir>] [--system] [--from-source] [--version v2.4.0] [--skip-deps] [--skip-checksum] [--no-systemd] [--uninstall]

set -euo pipefail

REPO="${OMARCHY_ROCKS_REPO:-${AIMVC_REPO:-Nexartis/omarchy-rocks}}"
OMARCHYKIT_REPO="${OMARCHYKIT_REPO:-Nexartis/omarchy-kit}"
OMARCHYKIT_TAG="${OMARCHYKIT_TAG:-v0.3.2}"
RELEASE_BASE="${OMARCHY_ROCKS_RELEASE_BASE:-${AIMVC_RELEASE_BASE:-https://omarchyrocks.com/releases}}"
PREFIX="${HOME}/.local"
SYSTEM_INSTALL=0
FROM_SOURCE=0
SKIP_DEPS=0
SKIP_CHECKSUM=0
RELOAD_SYSTEMD=1
UNINSTALL=0
REQUESTED_VERSION=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix)
      [[ $# -ge 2 ]] || { echo "ERROR: --prefix requires a path" >&2; exit 2; }
      PREFIX="$2"
      shift 2
      ;;
    --prefix=*)
      PREFIX="${1#*=}"
      shift
      ;;
    --system) SYSTEM_INSTALL=1; PREFIX="/usr/local"; shift ;;
    --from-source) FROM_SOURCE=1; shift ;;
    --skip-deps) SKIP_DEPS=1; shift ;;
    --skip-checksum) SKIP_CHECKSUM=1; shift ;;
    --no-systemd) RELOAD_SYSTEMD=0; shift ;;
    --uninstall) UNINSTALL=1; shift ;;
    --version) REQUESTED_VERSION="${2:-}"; shift 2 ;;
    -h|--help)
      echo "omarchy-rocks installer — auto-detects Linux distro & CPU architecture (x86_64 / aarch64)"
      echo "Options: --prefix <dir> | --system | --from-source | --version <tag> | --skip-deps | --skip-checksum | --no-systemd | --uninstall"
      exit 0
      ;;
    *) echo "Unknown option: $1" >&2; exit 1 ;;
  esac
done
while [[ "$PREFIX" != "/" && "$PREFIX" == */ ]]; do
  PREFIX="${PREFIX%/}"
done

info() { printf '\033[1;36m[omarchy-rocks]\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m[omarchy-rocks]\033[0m %s\n' "$*" >&2; }
err()  { printf '\033[1;31m[omarchy-rocks]\033[0m %s\n' "$*" >&2; exit 1; }
run_priv() {
  if [[ "$SYSTEM_INSTALL" -eq 1 ]]; then
    sudo "$@"
  else
    "$@"
  fi
}

# Handle --uninstall before OS/dependency checks (delegates to sibling uninstall.sh if present)
if [[ "$UNINSTALL" -eq 1 ]]; then
  SCRIPT_SOURCE="${BASH_SOURCE[0]:-}"
  if [[ -n "$SCRIPT_SOURCE" && -f "$SCRIPT_SOURCE" ]]; then
    SCRIPT_DIR="$(cd -- "$(dirname -- "$SCRIPT_SOURCE")" && pwd)"
    if [[ -x "${SCRIPT_DIR}/uninstall.sh" ]]; then
      UNINSTALL_ARGS=(--prefix "$PREFIX")
      [[ "$SYSTEM_INSTALL" -eq 1 ]] && UNINSTALL_ARGS+=(--system)
      [[ "$RELOAD_SYSTEMD" -eq 0 ]] && UNINSTALL_ARGS+=(--no-systemd)
      exec "${SCRIPT_DIR}/uninstall.sh" "${UNINSTALL_ARGS[@]}"
    fi
  fi

  # Standalone uninstall fallback (e.g. curl ... | bash -s -- --uninstall)
  if [[ ! -d "${PREFIX}" ]]; then
    info "Prefix directory does not exist: ${PREFIX} (nothing to uninstall)"
    exit 0
  fi
  PREFIX="$(cd -- "${PREFIX}" && pwd)"

  if [[ "${SYSTEM_INSTALL}" -eq 0 && "${RELOAD_SYSTEMD}" -eq 1 ]] && command -v systemctl >/dev/null 2>&1; then
    if systemctl --user show-environment >/dev/null 2>&1; then
      systemctl --user disable --now \
        omarchy-rocks-acp.socket \
        omarchy-rocks-mcp.socket \
        omarchy-rocks-control.socket \
        omarchy-rocks.service >/dev/null 2>&1 || true
    fi
  fi

  MANIFEST_FILE="${PREFIX}/share/omarchy-rocks/install_manifest.txt"
  if [[ -f "${MANIFEST_FILE}" ]]; then
    while IFS= read -r file_path; do
      [[ -n "${file_path}" ]] || continue
      case "${file_path}" in
        "${PREFIX}"/*)
          run_priv rm -f -- "${file_path}"
          ;;
      esac
    done < "${MANIFEST_FILE}"
    run_priv rm -f -- "${MANIFEST_FILE}"
  fi

  run_priv rm -f -- \
    "${PREFIX}/bin/omarchy-rocks" \
    "${PREFIX}/bin/aimvc" \
    "${PREFIX}/bin/aimvc-omarchy" \
    "${PREFIX}/share/applications/omarchy-rocks.desktop" \
    "${PREFIX}/share/applications/aimvc.desktop" \
    "${PREFIX}/share/metainfo/omarchy-rocks.metainfo.xml" \
    "${PREFIX}/share/icons/hicolor/scalable/apps/omarchy-rocks.svg" \
    "${PREFIX}/share/systemd/user/omarchy-rocks.service" \
    "${PREFIX}/share/systemd/user/omarchy-rocks-acp.socket" \
    "${PREFIX}/share/systemd/user/omarchy-rocks-mcp.socket" \
    "${PREFIX}/share/systemd/user/omarchy-rocks-control.socket" \
    "${PREFIX}/lib/systemd/user/omarchy-rocks.service" \
    "${PREFIX}/lib/systemd/user/omarchy-rocks-acp.socket" \
    "${PREFIX}/lib/systemd/user/omarchy-rocks-mcp.socket" \
    "${PREFIX}/lib/systemd/user/omarchy-rocks-control.socket" \
    "${PREFIX}/lib64/systemd/user/omarchy-rocks.service" \
    "${PREFIX}/lib64/systemd/user/omarchy-rocks-acp.socket" \
    "${PREFIX}/lib64/systemd/user/omarchy-rocks-mcp.socket" \
    "${PREFIX}/lib64/systemd/user/omarchy-rocks-control.socket"

  run_priv rm -rf -- \
    "${PREFIX}/share/licenses/omarchy-rocks" \
    "${PREFIX}/share/omarchy-rocks/skins/aimvc-lunar" \
    "${PREFIX}/share/omarchy-rocks/skins/musicvideoshow" \
    "${PREFIX}/share/omarchy-rocks/skins/solunaria"

  run_priv rm -f -- \
    "${PREFIX}/share/omarchy-rocks/preroll/bezz-booth-decks.mp4" \
    "${PREFIX}/share/omarchy-rocks/preroll/bezz-clock-check.mp4" \
    "${PREFIX}/share/omarchy-rocks/preroll/bezz-walk-loop.mp4" \
    "${PREFIX}/share/omarchy-rocks/preroll/preroll-catalog.json"

  for d in \
    "${PREFIX}/bin" \
    "${PREFIX}/share/applications" \
    "${PREFIX}/share/metainfo" \
    "${PREFIX}/share/icons/hicolor/scalable/apps" \
    "${PREFIX}/share/icons/hicolor/scalable" \
    "${PREFIX}/share/icons/hicolor" \
    "${PREFIX}/share/icons" \
    "${PREFIX}/share/licenses" \
    "${PREFIX}/share/omarchy-rocks/skins" \
    "${PREFIX}/share/omarchy-rocks/preroll" \
    "${PREFIX}/share/omarchy-rocks" \
    "${PREFIX}/share/systemd/user" \
    "${PREFIX}/share/systemd" \
    "${PREFIX}/share" \
    "${PREFIX}/lib/systemd/user" \
    "${PREFIX}/lib/systemd" \
    "${PREFIX}/lib" \
    "${PREFIX}/lib64/systemd/user" \
    "${PREFIX}/lib64/systemd" \
    "${PREFIX}/lib64"; do
    if [[ -d "${d}" ]]; then
      run_priv rmdir "${d}" 2>/dev/null || true
    fi
  done

  if [[ -d "${PREFIX}/share/applications" ]] && command -v update-desktop-database >/dev/null 2>&1; then
    run_priv update-desktop-database "${PREFIX}/share/applications" >/dev/null 2>&1 || true
  fi
  if [[ -d "${PREFIX}/share/icons/hicolor" ]] && command -v gtk-update-icon-cache >/dev/null 2>&1; then
    run_priv gtk-update-icon-cache -f -t "${PREFIX}/share/icons/hicolor" >/dev/null 2>&1 || true
  fi
  if [[ "${SYSTEM_INSTALL}" -eq 0 && "${RELOAD_SYSTEMD}" -eq 1 ]] && command -v systemctl >/dev/null 2>&1; then
    if systemctl --user show-environment >/dev/null 2>&1; then
      systemctl --user daemon-reload || true
    fi
  fi

  info "Uninstalled omarchy-rocks from ${PREFIX}"
  exit 0
fi

# 1. Detect OS & CPU architecture
OS="$(uname -s)"
if [[ "$OS" != "Linux" ]]; then
  err "omarchy-rocks is a native Linux (Wayland / Qt 6) desktop app (detected: ${OS}). Watch on the web at https://omarchyrocks.com"
fi

RAW_ARCH="$(uname -m)"
case "$RAW_ARCH" in
  x86_64|amd64)  ARCH="x86_64" ;;
  aarch64|arm64) ARCH="aarch64" ;;
  *)
    warn "Uncommon architecture '${RAW_ARCH}' — switching to native source build."
    ARCH="$RAW_ARCH"
    FROM_SOURCE=1
    ;;
esac

DISTRO_ID="linux"
DISTRO_LIKE=""
if [[ -r /etc/os-release ]]; then
  # shellcheck disable=SC1091
  source /etc/os-release
  DISTRO_ID="${ID:-linux}"
  DISTRO_LIKE="${ID_LIKE:-}"
fi

IS_ARCH=0
if [[ "$DISTRO_ID" == "arch" || "$DISTRO_ID" == "omarchy" || "$DISTRO_ID" == "cachyos" || "$DISTRO_ID" == "endeavouros" || "$DISTRO_LIKE" == *"arch"* ]]; then
  IS_ARCH=1
fi

info "Detected Linux (${DISTRO_ID}) on ${ARCH}"

# 2. Optional runtime dependency check (never fails silently)
install_deps_hint() {
  if [[ "$SKIP_DEPS" -eq 1 ]]; then
    return 0
  fi
  if [[ "$IS_ARCH" -eq 1 ]] && command -v pacman >/dev/null 2>&1; then
    local missing=()
    for pkg in openssl sqlcipher zlib qt6-base qt6-declarative qt6-multimedia qt6-multimedia-ffmpeg qt6-svg qt6-wayland yt-dlp; do
      pacman -Qi "$pkg" >/dev/null 2>&1 || missing+=("$pkg")
    done
    if [[ ${#missing[@]} -gt 0 ]]; then
      info "Installing missing Arch/Omarchy runtime packages: ${missing[*]}"
      sudo pacman -S --needed --noconfirm "${missing[@]}" || warn "Could not auto-install packages; install them manually with pacman."
    fi
  elif command -v apt-get >/dev/null 2>&1; then
    if ! dpkg -s qt6-declarative-dev >/dev/null 2>&1 && ! dpkg -s qml6-module-qtquick >/dev/null 2>&1; then
      warn "Ensure Qt 6 runtime packages are installed: sudo apt install qml6-module-qtquick qml6-module-qtquick-controls qml6-module-qtquick-dialogs qml6-module-qtquick-effects qml6-module-qtquick-layouts qml6-module-qtmultimedia qt6-wayland yt-dlp"
    fi
  elif command -v dnf >/dev/null 2>&1; then
    if ! rpm -q qt6-qtdeclarative >/dev/null 2>&1; then
      warn "Ensure Qt 6 runtime packages are installed: sudo dnf install qt6-qtbase qt6-qtdeclarative qt6-qtmultimedia qt6-qtsvg qt6-qtwayland yt-dlp"
    fi
  fi
}

install_deps_hint

TMPDIR_WORK="$(mktemp -d)"
trap 'rm -rf "$TMPDIR_WORK"' EXIT

find_installed_omarchykit_prefix() {
  local cand ver_file pkg_ver
  for cand in "$PREFIX" "${HOME}/.local" "/usr/local" "/usr"; do
    if [[ -f "${cand}/lib/cmake/OmarchyKit/OmarchyKitConfig.cmake" \
       || -f "${cand}/lib64/cmake/OmarchyKit/OmarchyKitConfig.cmake" ]]; then
      ver_file=""
      if [[ -f "${cand}/lib/cmake/OmarchyKit/OmarchyKitConfigVersion.cmake" ]]; then
        ver_file="${cand}/lib/cmake/OmarchyKit/OmarchyKitConfigVersion.cmake"
      elif [[ -f "${cand}/lib64/cmake/OmarchyKit/OmarchyKitConfigVersion.cmake" ]]; then
        ver_file="${cand}/lib64/cmake/OmarchyKit/OmarchyKitConfigVersion.cmake"
      fi
      if [[ -n "$ver_file" ]]; then
        pkg_ver="$(sed -n 's/^set(PACKAGE_VERSION "\([^"]*\)")/\1/p' "$ver_file" | head -n1)"
        case "$pkg_ver" in
          0.0.*|0.1.*|0.2.*|0.3.0|0.3.1|0.3.0-*|0.3.1-*) continue ;;
        esac
      fi
      printf '%s\n' "$cand"
      return 0
    fi
  done
  return 1
}

build_from_source() {
  info "Building omarchy-rocks natively from source for ${DISTRO_ID}/${ARCH}..."
  command -v cmake >/dev/null 2>&1 || err "cmake is required for --from-source."
  local src_dir="${TMPDIR_WORK}/src"
  mkdir -p "$src_dir"
  local tag_try="${REQUESTED_VERSION:-${TAG:-v2.4.0}}"
  local ver_try="${tag_try#v}"
  local src_archive="omarchy-rocks-${ver_try}-src.tar.gz"
  if curl -fsSL -o "${TMPDIR_WORK}/${src_archive}" "${RELEASE_BASE}/${tag_try}/${src_archive}" 2>/dev/null; then
    info "Fetched source bundle from ${RELEASE_BASE}/${tag_try}/${src_archive}"
    if [[ "$SKIP_CHECKSUM" -eq 0 ]]; then
      command -v sha256sum >/dev/null 2>&1 || err "sha256sum is required to verify source bundle (or pass --skip-checksum)."
      if ! curl -fsSL -o "${TMPDIR_WORK}/SHA256SUMS" "${RELEASE_BASE}/${tag_try}/SHA256SUMS" 2>/dev/null; then
        err "Failed to fetch SHA256SUMS for ${src_archive} (pass --skip-checksum to override)."
      fi
      (cd "$TMPDIR_WORK" && grep "  ${src_archive}\$" SHA256SUMS | sha256sum -c -)
    else
      warn "Skipping SHA-256 verification for ${src_archive} (--skip-checksum)."
    fi
    tar -xzf "${TMPDIR_WORK}/${src_archive}" -C "$src_dir" --strip-components=1
  else
    command -v git >/dev/null 2>&1 || err "git is required when source archive is unavailable."
    if [[ -n "$REQUESTED_VERSION" ]]; then
      git clone --depth 1 --branch "$REQUESTED_VERSION" "https://github.com/${REPO}.git" "$src_dir"
    else
      git clone --depth 1 --branch prod "https://github.com/${REPO}.git" "$src_dir"
    fi
  fi

  local cmake_extra_args=()
  local kit_prefix=""
  if [[ -n "${OMARCHYKIT_SOURCE_DIR:-}" && -f "${OMARCHYKIT_SOURCE_DIR}/CMakeLists.txt" ]]; then
    cmake_extra_args+=("-DOMARCHYKIT_SOURCE_DIR=${OMARCHYKIT_SOURCE_DIR}")
  elif kit_prefix="$(find_installed_omarchykit_prefix)"; then
    info "Using installed OmarchyKit from ${kit_prefix}"
    cmake_extra_args+=("-DCMAKE_PREFIX_PATH=${kit_prefix}")
  else
    command -v git >/dev/null 2>&1 || err "git is required to fetch OmarchyKit when OmarchyKitConfig.cmake is not installed."
    local kit_dir="${TMPDIR_WORK}/omarchy-kit"
    info "Cloning OmarchyKit (${OMARCHYKIT_TAG}) from https://github.com/${OMARCHYKIT_REPO}.git..."
    if ! git clone --depth 1 --branch "${OMARCHYKIT_TAG}" "https://github.com/${OMARCHYKIT_REPO}.git" "$kit_dir" 2>/dev/null; then
      err "Cannot fetch the selected OmarchyKit release. Check OMARCHYKIT_TAG or provide OMARCHYKIT_SOURCE_DIR."
    fi
    cmake_extra_args+=("-DOMARCHYKIT_SOURCE_DIR=${kit_dir}")
  fi

  cmake -S "$src_dir" -B "${TMPDIR_WORK}/build" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    "${cmake_extra_args[@]}"
  cmake --build "${TMPDIR_WORK}/build" -j"$(nproc)"
  run_priv cmake --install "${TMPDIR_WORK}/build"

  if [[ -f "${TMPDIR_WORK}/build/install_manifest.txt" ]]; then
    local manifest_dir="${PREFIX}/share/omarchy-rocks"
    local manifest_file="${manifest_dir}/install_manifest.txt"
    run_priv mkdir -p "$manifest_dir"
    run_priv cp "${TMPDIR_WORK}/build/install_manifest.txt" "$manifest_file"
    if ! grep -Fqx "$manifest_file" "$manifest_file" 2>/dev/null; then
      if [[ "$SYSTEM_INSTALL" -eq 1 ]]; then
        printf '%s\n' "$manifest_file" | sudo tee -a "$manifest_file" >/dev/null
      else
        printf '%s\n' "$manifest_file" >> "$manifest_file"
      fi
    fi
  fi
}

# 3. Auto-detect matching release tarball + SHA-256 verification
if [[ "$FROM_SOURCE" -eq 1 ]]; then
  build_from_source
else
  command -v curl >/dev/null 2>&1 || err "curl is required."
  command -v sha256sum >/dev/null 2>&1 || err "sha256sum is required."

  if [[ -z "$REQUESTED_VERSION" ]]; then
    TAG="$(curl -fsSL "${RELEASE_BASE}/latest.txt" 2>/dev/null | tr -d '[:space:]' || true)"
    if [[ -z "$TAG" ]]; then
      TAG="$(curl -fsSL "https://api.github.com/repos/${REPO}/releases/latest" 2>/dev/null \
        | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n1 || true)"
    fi
  else
    TAG="$REQUESTED_VERSION"
  fi

  if [[ -z "$TAG" ]]; then
    warn "No published prebuilt release tag found yet — building cleanly from source instead."
    build_from_source
  else
    VER="${TAG#v}"
    CANDIDATES=()
    if [[ "$IS_ARCH" -eq 1 && "$ARCH" == "x86_64" ]]; then
      CANDIDATES+=(
        "omarchy-rocks-${VER}-arch-x86_64.tar.gz"
        "omarchy-rocks-${VER}-linux-x86_64.tar.gz"
        "aimvc-omarchy-${VER}-arch-x86_64.tar.gz"
        "aimvc-omarchy-${VER}-linux-x86_64.tar.gz"
      )
    else
      CANDIDATES+=(
        "omarchy-rocks-${VER}-linux-${ARCH}.tar.gz"
        "aimvc-omarchy-${VER}-linux-${ARCH}.tar.gz"
      )
    fi

    DOWNLOADED_ASSET=""
    DOWNLOADED_BASE=""
    for base in "${RELEASE_BASE}/${TAG}" "https://github.com/${REPO}/releases/download/${TAG}"; do
      for cand in "${CANDIDATES[@]}"; do
        if curl -fsSL -o "${TMPDIR_WORK}/${cand}" "${base}/${cand}" 2>/dev/null; then
          DOWNLOADED_ASSET="$cand"
          DOWNLOADED_BASE="$base"
          break 2
        fi
      done
    done

    if [[ -z "$DOWNLOADED_ASSET" ]]; then
      warn "Prebuilt archive for ${DISTRO_ID}/${ARCH} not yet published — building cleanly from source."
      build_from_source
    else
      info "Downloaded ${DOWNLOADED_ASSET} (${TAG}) from ${DOWNLOADED_BASE}"
      info "Verifying SHA-256 checksum..."
      curl -fsSL -o "${TMPDIR_WORK}/SHA256SUMS" "${DOWNLOADED_BASE}/SHA256SUMS"
      (cd "$TMPDIR_WORK" && grep "  ${DOWNLOADED_ASSET}\$" SHA256SUMS | sha256sum -c -)

      info "Installing to ${PREFIX}..."
      mkdir -p "${TMPDIR_WORK}/extract"
      tar -xzf "${TMPDIR_WORK}/${DOWNLOADED_ASSET}" -C "${TMPDIR_WORK}/extract" --strip-components=1

      if [[ "$PREFIX" != /* ]]; then
        run_priv mkdir -p "$PREFIX"
        PREFIX="$(cd -- "$PREFIX" && pwd)"
      fi

      # Relocate systemd user units from lib/ or lib64/ into share/systemd/user/ and
      # rewrite ExecStart=/usr/bin/omarchy-rocks for non-/usr prefixes (e.g. ~/.local or /usr/local).
      if [[ "${PREFIX}" != "/usr" ]]; then
        for sd_dir in \
          "${TMPDIR_WORK}/extract/lib/systemd/user" \
          "${TMPDIR_WORK}/extract/lib64/systemd/user"; do
          if [[ -d "${sd_dir}" ]]; then
            shopt -s nullglob
            sd_units=("${sd_dir}"/omarchy-rocks*)
            shopt -u nullglob
            if [[ ${#sd_units[@]} -gt 0 ]]; then
              mkdir -p "${TMPDIR_WORK}/extract/share/systemd/user"
              mv -f "${sd_units[@]}" "${TMPDIR_WORK}/extract/share/systemd/user/"
            fi
            rmdir "${sd_dir}" "${sd_dir%/user}" "${sd_dir%/systemd/user}" 2>/dev/null || true
          fi
        done

        for svc in \
          "${TMPDIR_WORK}/extract/share/systemd/user/omarchy-rocks.service" \
          "${TMPDIR_WORK}/extract/lib/systemd/user/omarchy-rocks.service" \
          "${TMPDIR_WORK}/extract/lib64/systemd/user/omarchy-rocks.service"; do
          if [[ -f "${svc}" ]]; then
            EXEC_PATH="${PREFIX}/bin/omarchy-rocks" awk '
              BEGIN { prefix = "ExecStart=/usr/bin/omarchy-rocks"; plen = length(prefix); exec_path = ENVIRON["EXEC_PATH"] }
              index($0, prefix) == 1 && (length($0) == plen || substr($0, plen + 1, 1) ~ /[[:space:]]/) {
                $0 = "ExecStart=" exec_path substr($0, plen + 1)
              }
              { print }
            ' "${svc}" > "${svc}.tmp" && mv -f "${svc}.tmp" "${svc}"
          fi
        done
      fi

      mkdir -p "${TMPDIR_WORK}/extract/share/omarchy-rocks"
      manifest_tmp="${TMPDIR_WORK}/extract/share/omarchy-rocks/install_manifest.txt"
      : > "${manifest_tmp}"
      while IFS= read -r -d '' rel_item; do
        rel_item="${rel_item#./}"
        printf '%s/%s\n' "${PREFIX}" "${rel_item}" >> "${manifest_tmp}"
      done < <(cd "${TMPDIR_WORK}/extract" && find . -mindepth 1 \( -type f -o -type l \) -print0 | LC_ALL=C sort -z)

      if [[ "$SYSTEM_INSTALL" -eq 1 ]]; then
        sudo mkdir -p "$PREFIX"
        sudo cp -a --remove-destination "${TMPDIR_WORK}/extract/." "$PREFIX/"
      else
        mkdir -p "$PREFIX"
        cp -a --remove-destination "${TMPDIR_WORK}/extract/." "$PREFIX/"
      fi
    fi
  fi
fi

# 4. Remove stale legacy aimvc.desktop entry and legacy ~/.local/lib*/systemd/user units if migrated to share/systemd/user
run_priv rm -f "${PREFIX}/share/applications/aimvc.desktop"
if [[ -e "${HOME}/.local/share/applications/aimvc.desktop" || -L "${HOME}/.local/share/applications/aimvc.desktop" ]]; then
  rm -f "${HOME}/.local/share/applications/aimvc.desktop"
fi
if [[ -f "${PREFIX}/share/systemd/user/omarchy-rocks.service" ]]; then
  run_priv rm -f \
    "${PREFIX}/lib/systemd/user/omarchy-rocks.service" \
    "${PREFIX}/lib/systemd/user/omarchy-rocks-acp.socket" \
    "${PREFIX}/lib/systemd/user/omarchy-rocks-mcp.socket" \
    "${PREFIX}/lib/systemd/user/omarchy-rocks-control.socket" \
    "${PREFIX}/lib64/systemd/user/omarchy-rocks.service" \
    "${PREFIX}/lib64/systemd/user/omarchy-rocks-acp.socket" \
    "${PREFIX}/lib64/systemd/user/omarchy-rocks-mcp.socket" \
    "${PREFIX}/lib64/systemd/user/omarchy-rocks-control.socket"
  for old_dir in \
    "${PREFIX}/lib/systemd/user" "${PREFIX}/lib/systemd" "${PREFIX}/lib" \
    "${PREFIX}/lib64/systemd/user" "${PREFIX}/lib64/systemd" "${PREFIX}/lib64"; do
    [[ -d "${old_dir}" ]] && run_priv rmdir "${old_dir}" 2>/dev/null || true
  done
fi

# 5. Refresh desktop, icon, and systemd user caches so launcher & sockets pick up omarchy-rocks immediately
if command -v update-desktop-database >/dev/null 2>&1; then
  run_priv update-desktop-database "${PREFIX}/share/applications" >/dev/null 2>&1 || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
  run_priv gtk-update-icon-cache -f -t "${PREFIX}/share/icons/hicolor" >/dev/null 2>&1 || true
fi
if [[ "${SYSTEM_INSTALL}" -eq 0 && "${RELOAD_SYSTEMD}" -eq 1 ]] && command -v systemctl >/dev/null 2>&1; then
  if systemctl --user show-environment >/dev/null 2>&1; then
    systemctl --user daemon-reload || true
  fi
fi

info "Installed successfully! Binary: ${PREFIX}/bin/omarchy-rocks (compat aliases: aimvc, aimvc-omarchy)"
if [[ ":$PATH:" != *":${PREFIX}/bin:"* ]]; then
  warn "Add ${PREFIX}/bin to your PATH to launch 'omarchy-rocks' from your terminal."
fi
info "Launch 'Omarchy Rocks' from your app launcher or run: omarchy-rocks"
info "Want to contribute? PRs welcome at https://github.com/${REPO}"
