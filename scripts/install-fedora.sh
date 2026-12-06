#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=lib/install-common.sh
source "${SCRIPT_DIR}/lib/install-common.sh"

desk32_init_defaults "Fedora" "$(basename -- "$0")"
desk32_parse_args "$@"

if [[ "${UNINSTALL}" -eq 1 ]]; then
    desk32_uninstall
    exit 0
fi

desk32_read_os_release
if [[ "${OS_ID}" != "fedora" && "${OS_ID_LIKE}" != *fedora* ]]; then
    if [[ "${FORCE_OS}" -eq 1 ]]; then
        desk32_warn "OS detected as '${OS_PRETTY_NAME}' (expected Fedora); continuing due to --force."
    else
        desk32_err "This script targets Fedora (detected: ${OS_PRETTY_NAME}). Use --force to override or pick the matching distro script."
        exit 1
    fi
fi

install_fedora_deps() {
    if ! command -v dnf >/dev/null 2>&1; then
        desk32_err "'dnf' was not found. Is this Fedora?"
        exit 1
    fi

    local pkgs=(
        gcc-c++
        cmake
        ninja-build
        pkgconf-pkg-config
        qt6-qtbase-devel
        qt6-qtdeclarative-devel
        qt6-qttools-devel
        mesa-libGL-devel
        alsa-lib-devel
        pipewire
        pipewire-devel
        soxr-devel
        sqlite-devel
        taglib-devel
        vulkan-headers
        vulkan-loader-devel
        desktop-file-utils
        hicolor-icon-theme
        xdg-utils
        librsvg2-tools
    )

    if ! rpm -q pipewire-jack-audio-connection-kit-devel >/dev/null 2>&1 \
        && ! rpm -q jack-audio-connection-kit-devel >/dev/null 2>&1; then
        pkgs+=(pipewire-jack-audio-connection-kit-devel)
    fi

    # Avoid conflicting with RPM Fusion's ffmpeg-devel if already installed.
    if ! rpm -q ffmpeg-free-devel >/dev/null 2>&1 \
        && ! rpm -q ffmpeg-devel >/dev/null 2>&1; then
        pkgs+=(ffmpeg-free ffmpeg-free-devel)
    fi

    local dnf_flags=()
    if [[ "${NOCONFIRM}" -eq 1 ]]; then
        dnf_flags+=(-y)
    fi

    desk32_log "Installing Fedora build and launcher dependencies via dnf..."
    desk32_run_root dnf install "${dnf_flags[@]}" "${pkgs[@]}"
}

if [[ "${SKIP_DEPS}" -eq 0 ]]; then
    install_fedora_deps
else
    desk32_log "Skipping dependency installation (--skip-deps)."
fi

desk32_check_taglib_version
desk32_build_with_ninja
desk32_install_artifacts
desk32_print_summary
