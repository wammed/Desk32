#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib/install-common.sh
source "${SCRIPT_DIR}/lib/install-common.sh"

desk32_init_defaults "CachyOS + COSMIC DE" "$(basename -- "$0")"
desk32_parse_args "$@"

if [[ "${UNINSTALL}" -eq 1 ]]; then
    desk32_uninstall
    exit 0
fi

desk32_read_os_release
if [[ "${OS_ID}" != "cachyos" && "${OS_ID}" != "arch" && "${OS_ID_LIKE}" != *arch* ]]; then
    if [[ "${FORCE_OS}" -eq 1 ]]; then
        desk32_warn "OS detected as '${OS_PRETTY_NAME}' (expected CachyOS); continuing due to --force."
    else
        desk32_err "This script targets CachyOS + COSMIC DE (detected: ${OS_PRETTY_NAME}). Use --force to override or pick the matching distro script."
        exit 1
    fi
fi

if [[ "${XDG_CURRENT_DESKTOP:-}" == *COSMIC* ]]; then
    desk32_log "Detected COSMIC Desktop Environment (${COSMIC_VERSION:-Wayland})."
else
    desk32_warn "COSMIC DE is not currently active (XDG_CURRENT_DESKTOP='${XDG_CURRENT_DESKTOP:-unset}'); continuing with COSMIC-compatible XDG registration."
fi

install_cachyos_deps() {
    if ! command -v pacman >/dev/null 2>&1; then
        desk32_err "'pacman' was not found. Is this CachyOS / Arch Linux?"
        exit 1
    fi

    local pkgs=(
        base-devel
        cmake
        ninja
        pkgconf
        qt6-base
        qt6-declarative
        qt6-tools
        pipewire
        alsa-lib
        sqlite
        flac
        libvorbis
        opus
        ffmpeg
        libsoxr
        taglib
        vulkan-headers
        vulkan-icd-loader
        desktop-file-utils
        hicolor-icon-theme
        xdg-utils
        librsvg
    )

    # Prefer pipewire-jack on CachyOS + COSMIC unless another JACK provider (e.g. jack2) is already installed.
    if ! pacman -T jack >/dev/null 2>&1; then
        pkgs+=(pipewire-jack)
    fi

    local pacman_flags=(--needed)
    if [[ "${NOCONFIRM}" -eq 1 ]]; then
        pacman_flags+=(--noconfirm)
    fi

    desk32_log "Installing CachyOS + COSMIC DE build and launcher dependencies via pacman..."
    desk32_run_root pacman -S "${pacman_flags[@]}" "${pkgs[@]}"
}

if [[ "${SKIP_DEPS}" -eq 0 ]]; then
    install_cachyos_deps
else
    desk32_log "Skipping dependency installation (--skip-deps)."
fi

desk32_check_taglib_version
desk32_build_with_ninja
desk32_install_artifacts

# Ensure COSMIC App Library / cosmic-launcher picks up the newly registered desktop file and icon theme.
if [[ -d "${DESKTOP_DIR}" ]]; then
    desk32_run_as_target_owner "${DATA_DIR}" touch "${DESKTOP_DIR}" || true
fi
if [[ -d "${ICON_THEME_DIR}" ]]; then
    desk32_run_as_target_owner "${DATA_DIR}" touch "${ICON_THEME_DIR}" || true
fi

desk32_print_summary
desk32_log "COSMIC DE tip: Open COSMIC Launcher (Super) or App Library -> Audio/Multimedia to launch Desk32."
