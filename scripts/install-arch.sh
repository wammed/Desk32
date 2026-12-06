#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib/install-common.sh
source "${SCRIPT_DIR}/lib/install-common.sh"

desk32_init_defaults "Arch Linux" "$(basename -- "$0")"
desk32_parse_args "$@"

if [[ "${UNINSTALL}" -eq 1 ]]; then
    desk32_uninstall
    exit 0
fi

desk32_read_os_release
if [[ "${OS_ID}" != "arch" && "${OS_ID}" != "cachyos" && "${OS_ID_LIKE}" != *arch* ]]; then
    if [[ "${FORCE_OS}" -eq 1 ]]; then
        desk32_warn "OS detected as '${OS_PRETTY_NAME}' (expected Arch Linux); continuing due to --force."
    else
        desk32_err "This script targets Arch Linux (detected: ${OS_PRETTY_NAME}). Use --force to override or pick the matching distro script."
        exit 1
    fi
fi

install_arch_deps() {
    if ! command -v pacman >/dev/null 2>&1; then
        desk32_err "'pacman' was not found. Is this Arch Linux?"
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

    # Respect an existing JACK provider (pipewire-jack or jack2) to avoid pacman conflicts.
    if ! pacman -T jack >/dev/null 2>&1; then
        pkgs+=(jack2)
    fi

    local pacman_flags=(--needed)
    if [[ "${NOCONFIRM}" -eq 1 ]]; then
        pacman_flags+=(--noconfirm)
    fi

    desk32_log "Installing Arch Linux build and launcher dependencies via pacman..."
    desk32_run_root pacman -S "${pacman_flags[@]}" "${pkgs[@]}"
}

if [[ "${SKIP_DEPS}" -eq 0 ]]; then
    install_arch_deps
else
    desk32_log "Skipping dependency installation (--skip-deps)."
fi

desk32_check_taglib_version
desk32_build_with_ninja
desk32_install_artifacts
desk32_print_summary
