#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib/install-common.sh
source "${SCRIPT_DIR}/lib/install-common.sh"

desk32_init_defaults "Ubuntu" "$(basename -- "$0")"
desk32_parse_args "$@"

if [[ "${UNINSTALL}" -eq 1 ]]; then
    desk32_uninstall
    exit 0
fi

desk32_read_os_release
if [[ "${OS_ID}" != "ubuntu" && "${OS_ID_LIKE}" != *ubuntu* && "${OS_ID}" != "debian" ]]; then
    if [[ "${FORCE_OS}" -eq 1 ]]; then
        desk32_warn "OS detected as '${OS_PRETTY_NAME}' (expected Ubuntu); continuing due to --force."
    else
        desk32_err "This script targets Ubuntu (detected: ${OS_PRETTY_NAME}). Use --force to override or pick the matching distro script."
        exit 1
    fi
fi

install_ubuntu_deps() {
    if ! command -v apt-get >/dev/null 2>&1; then
        desk32_err "'apt-get' was not found. Is this Ubuntu?"
        exit 1
    fi

    local pkgs=(
        build-essential
        cmake
        ninja-build
        pkg-config
        qt6-base-dev
        qt6-declarative-dev
        qt6-tools-dev
        qt6-l10n-tools
        libgl1-mesa-dev
        libvulkan-dev
        libasound2-dev
        pipewire
        libpipewire-0.3-dev
        libjack-jackd2-dev
        libsoxr-dev
        libsqlite3-dev
        libavcodec-dev
        libavformat-dev
        libavutil-dev
        libswresample-dev
        ffmpeg
        desktop-file-utils
        hicolor-icon-theme
        xdg-utils
        librsvg2-bin
    )

    desk32_log "Updating apt package index..."
    desk32_run_root apt-get update

    if apt-cache show libtag-dev >/dev/null 2>&1; then
        pkgs+=(libtag-dev)
    elif apt-cache show libtag2-dev >/dev/null 2>&1; then
        pkgs+=(libtag2-dev)
    else
        desk32_warn "Neither 'libtag-dev' (>= 2.0) nor 'libtag2-dev' was found in apt cache; Desk32 requires TagLib >= 2.0 (Ubuntu 26.04+)."
    fi

    local apt_flags=()
    if [[ "${NOCONFIRM}" -eq 1 ]]; then
        apt_flags+=(-y)
    fi

    desk32_log "Installing Ubuntu build and launcher dependencies via apt-get..."
    desk32_run_root apt-get install "${apt_flags[@]}" "${pkgs[@]}"
}

if [[ "${SKIP_DEPS}" -eq 0 ]]; then
    install_ubuntu_deps
else
    desk32_log "Skipping dependency installation (--skip-deps)."
fi

if ! desk32_check_taglib_version; then
    desk32_err "Ubuntu 26.04+ (libtag-dev >= 2.0) or a source-installed TagLib >= 2.0 in PKG_CONFIG_PATH is required."
    exit 1
fi

desk32_build_with_ninja
desk32_install_artifacts
desk32_print_summary
