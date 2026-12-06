#!/usr/bin/env bash
# Shared build and desktop-integration helpers for Desk32 install scripts.

if [[ -n "${DESK32_INSTALL_COMMON_LOADED:-}" ]]; then
    return 0
fi
readonly DESK32_INSTALL_COMMON_LOADED=1

desk32_log() {
    printf '[Desk32] %s\n' "$*"
}

desk32_warn() {
    printf '[Desk32] WARNING: %s\n' "$*" >&2
}

desk32_err() {
    printf '[Desk32] ERROR: %s\n' "$*" >&2
}

desk32_init_defaults() {
    local common_dir
    common_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
    REPO_ROOT="$(cd -- "${common_dir}/../.." && pwd)"

    DISTRO_LABEL="${1:-Linux}"
    SCRIPT_NAME="${2:-install.sh}"

    INSTALL_SCOPE="user"
    CUSTOM_PREFIX=""
    BUILD_DIR="${REPO_ROOT}/build/release"
    BUILD_TYPE="Release"
    JOBS=""
    SKIP_DEPS=0
    WITH_TESTS=0
    NOCONFIRM=0
    UNINSTALL=0
    FORCE_OS=0
    ICON_SVG_SRC="${REPO_ROOT}/images/Desk32-Icon.svg"
}

desk32_print_help() {
    cat <<EOF
Desk32 Installer (${DISTRO_LABEL})

Usage:
  ${SCRIPT_NAME} [OPTIONS]

Options:
  --user               Install for the current user under ~/.local (default)
  --system             Install system-wide under /usr/local (uses sudo if needed)
  --prefix <dir>       Install under custom prefix <dir> (bin/ and share/)
  --build-dir <dir>    CMake/Ninja build directory (default: build/release)
  --build-type <type>  CMake build type: Release, Debug, RelWithDebInfo (default: Release)
  --jobs <n>           Parallel Ninja build jobs (default: auto)
  --skip-deps          Skip package manager dependency installation
  --with-tests         Run ctest after building before installation
  --noconfirm, -y      Skip interactive confirmation in package manager
  --uninstall          Remove installed Desk32 binary, desktop file, and icons
  --force              Continue even if /etc/os-release does not match ${DISTRO_LABEL}
  -h, --help           Show this help message
EOF
}

desk32_parse_args() {
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --user)
                INSTALL_SCOPE="user"
                CUSTOM_PREFIX=""
                shift
                ;;
            --system)
                INSTALL_SCOPE="system"
                CUSTOM_PREFIX=""
                shift
                ;;
            --prefix)
                if [[ $# -lt 2 || -z "$2" ]]; then
                    desk32_err "--prefix requires a directory path"
                    exit 1
                fi
                INSTALL_SCOPE="custom"
                CUSTOM_PREFIX="$2"
                shift 2
                ;;
            --build-dir)
                if [[ $# -lt 2 || -z "$2" ]]; then
                    desk32_err "--build-dir requires a directory path"
                    exit 1
                fi
                BUILD_DIR="$2"
                shift 2
                ;;
            --build-type)
                if [[ $# -lt 2 || -z "$2" ]]; then
                    desk32_err "--build-type requires a value"
                    exit 1
                fi
                BUILD_TYPE="$2"
                shift 2
                ;;
            --jobs)
                if [[ $# -lt 2 || -z "$2" ]]; then
                    desk32_err "--jobs requires a positive integer"
                    exit 1
                fi
                JOBS="$2"
                shift 2
                ;;
            --skip-deps)
                SKIP_DEPS=1
                shift
                ;;
            --with-tests)
                WITH_TESTS=1
                shift
                ;;
            --noconfirm|-y)
                NOCONFIRM=1
                shift
                ;;
            --uninstall)
                UNINSTALL=1
                shift
                ;;
            --force)
                FORCE_OS=1
                shift
                ;;
            -h|--help)
                desk32_print_help
                exit 0
                ;;
            *)
                desk32_err "Unknown option: $1"
                desk32_print_help >&2
                exit 1
                ;;
        esac
    done
}

desk32_detect_jobs() {
    if [[ -n "${JOBS}" ]]; then
        return 0
    fi
    if command -v nproc >/dev/null 2>&1; then
        JOBS="$(nproc)"
    else
        JOBS="4"
    fi
}

desk32_resolve_paths() {
    if [[ -n "${CUSTOM_PREFIX}" ]]; then
        INSTALL_PREFIX="${CUSTOM_PREFIX%/}"
        BIN_DIR="${INSTALL_PREFIX}/bin"
        DATA_DIR="${INSTALL_PREFIX}/share"
    elif [[ "${INSTALL_SCOPE}" == "system" ]]; then
        INSTALL_PREFIX="/usr/local"
        BIN_DIR="/usr/local/bin"
        DATA_DIR="/usr/local/share"
    else
        INSTALL_PREFIX="${HOME}/.local"
        BIN_DIR="${HOME}/.local/bin"
        DATA_DIR="${XDG_DATA_HOME:-${HOME}/.local/share}"
    fi

    DESKTOP_DIR="${DATA_DIR}/applications"
    ICON_THEME_DIR="${DATA_DIR}/icons/hicolor"
    PIXMAPS_DIR="${DATA_DIR}/pixmaps"
    ICON_SVG_SRC="${REPO_ROOT}/images/Desk32-Icon.svg"
}

desk32_needs_sudo_for_dir() {
    local target="$1"
    if [[ "${EUID}" -eq 0 ]]; then
        return 1
    fi
    local probe="${target}"
    while [[ ! -e "${probe}" && "${probe}" != "/" ]]; do
        probe="$(dirname -- "${probe}")"
    done
    if [[ -w "${probe}" ]]; then
        return 1
    fi
    return 0
}

desk32_run_as_target_owner() {
    local target="$1"
    shift
    if desk32_needs_sudo_for_dir "${target}"; then
        if ! command -v sudo >/dev/null 2>&1; then
            desk32_err "Root privileges are required to write to ${target}, but 'sudo' was not found."
            exit 1
        fi
        sudo "$@"
    else
        "$@"
    fi
}

desk32_run_root() {
    if [[ "${EUID}" -eq 0 ]]; then
        "$@"
    elif command -v sudo >/dev/null 2>&1; then
        sudo "$@"
    else
        desk32_err "This step requires root privileges, but 'sudo' was not found."
        exit 1
    fi
}

desk32_read_os_release() {
    OS_ID=""
    OS_ID_LIKE=""
    OS_VERSION_ID=""
    OS_PRETTY_NAME="Unknown Linux"
    if [[ -r /etc/os-release ]]; then
        # shellcheck disable=SC1091
        source /etc/os-release
        OS_ID="${ID:-}"
        OS_ID_LIKE="${ID_LIKE:-}"
        OS_VERSION_ID="${VERSION_ID:-}"
        OS_PRETTY_NAME="${PRETTY_NAME:-${NAME:-Linux}}"
    fi
}

desk32_check_taglib_version() {
    if ! command -v pkg-config >/dev/null 2>&1; then
        return 0
    fi
    if ! pkg-config --exists taglib; then
        return 0
    fi
    local ver major
    ver="$(pkg-config --modversion taglib 2>/dev/null || true)"
    major="${ver%%.*}"
    if [[ -n "${major}" && "${major}" =~ ^[0-9]+$ && "${major}" -lt 2 ]]; then
        desk32_err "Detected TagLib ${ver}, but Desk32 requires TagLib >= 2.0."
        return 1
    fi
    desk32_log "Detected TagLib ${ver}"
}

desk32_build_with_ninja() {
    if [[ ! -f "${REPO_ROOT}/CMakeLists.txt" ]]; then
        desk32_err "CMakeLists.txt not found in ${REPO_ROOT}"
        exit 1
    fi
    if ! command -v cmake >/dev/null 2>&1; then
        desk32_err "'cmake' command not found. Run without --skip-deps to install build dependencies."
        exit 1
    fi
    if ! command -v ninja >/dev/null 2>&1 && ! command -v ninja-build >/dev/null 2>&1; then
        desk32_err "'ninja' command not found. Run without --skip-deps to install build dependencies."
        exit 1
    fi
    if [[ ! -f "${ICON_SVG_SRC}" ]]; then
        desk32_err "Icon source not found: ${ICON_SVG_SRC}"
        exit 1
    fi

    desk32_detect_jobs

    if [[ -f "${BUILD_DIR}/CMakeCache.txt" ]]; then
        if ! grep -q '^CMAKE_GENERATOR:INTERNAL=Ninja$' "${BUILD_DIR}/CMakeCache.txt"; then
            desk32_warn "Existing CMake cache in ${BUILD_DIR} does not use Ninja; cleaning cache for Ninja reconfiguration."
            rm -rf "${BUILD_DIR}/CMakeCache.txt" "${BUILD_DIR}/CMakeFiles"
        fi
    fi

    desk32_log "Configuring Desk32 (${BUILD_TYPE}) with CMake + Ninja in ${BUILD_DIR}..."
    cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" -G Ninja \
        -DCMAKE_BUILD_TYPE="${BUILD_TYPE}" \
        -DCMAKE_CXX_STANDARD=20

    if [[ "${WITH_TESTS}" -eq 1 ]]; then
        desk32_log "Building Desk32 and test suite with Ninja (${JOBS} jobs)..."
        cmake --build "${BUILD_DIR}" --parallel "${JOBS}"
    else
        desk32_log "Building Desk32 with Ninja (${JOBS} jobs)..."
        cmake --build "${BUILD_DIR}" --target desk32 --parallel "${JOBS}"
    fi

    if [[ ! -x "${BUILD_DIR}/desk32" ]]; then
        desk32_err "Build completed, but executable was not found at ${BUILD_DIR}/desk32"
        exit 1
    fi

    if [[ "${WITH_TESTS}" -eq 1 ]]; then
        desk32_log "Running unit tests (ctest)..."
        if [[ -z "${DISPLAY:-}" && -z "${WAYLAND_DISPLAY:-}" ]]; then
            QT_QPA_PLATFORM=offscreen ctest --test-dir "${BUILD_DIR}" --output-on-failure
        else
            ctest --test-dir "${BUILD_DIR}" --output-on-failure
        fi
    fi
}

desk32_ensure_hicolor_index_theme() {
    local target_index="${ICON_THEME_DIR}/index.theme"
    if [[ -f "${target_index}" ]]; then
        return 0
    fi

    if [[ -f /usr/share/icons/hicolor/index.theme ]]; then
        desk32_run_as_target_owner "${DATA_DIR}" \
            install -Dm644 /usr/share/icons/hicolor/index.theme "${target_index}"
        return 0
    fi

    local tmp_index
    tmp_index="$(mktemp)"
    cat > "${tmp_index}" <<'EOF'
[Icon Theme]
Name=Hicolor
Comment=Fallback icon theme
Hidden=true
Directories=48x48/apps,64x64/apps,128x128/apps,256x256/apps,512x512/apps,scalable/apps

[48x48/apps]
Size=48
Context=Applications
Type=Threshold

[64x64/apps]
Size=64
Context=Applications
Type=Threshold

[128x128/apps]
Size=128
Context=Applications
Type=Threshold

[256x256/apps]
Size=256
Context=Applications
Type=Threshold

[512x512/apps]
Size=512
Context=Applications
Type=Threshold

[scalable/apps]
MinSize=1
Size=128
MaxSize=512
Context=Applications
Type=Scalable
EOF
    desk32_run_as_target_owner "${DATA_DIR}" \
        install -Dm644 "${tmp_index}" "${target_index}"
    rm -f "${tmp_index}"
}

desk32_render_png_icon() {
    local size="$1"
    local out_file="$2"
    if command -v rsvg-convert >/dev/null 2>&1; then
        rsvg-convert -w "${size}" -h "${size}" "${ICON_SVG_SRC}" -o "${out_file}"
        return 0
    elif command -v magick >/dev/null 2>&1; then
        magick -background none "${ICON_SVG_SRC}" -resize "${size}x${size}" "${out_file}"
        return 0
    fi
    return 1
}

desk32_extract_svg_embedded_png() {
    local out_file="$1"
    if ! command -v python3 >/dev/null 2>&1; then
        return 1
    fi
    python3 - "${ICON_SVG_SRC}" "${out_file}" <<'PY'
import base64
import re
import sys

svg_path, out_path = sys.argv[1], sys.argv[2]
with open(svg_path, "r", encoding="utf-8") as f:
    content = f.read()

match = re.search(r"data:image/png;base64,([A-Za-z0-9+/=\s]+)", content)
if not match:
    sys.exit(1)

raw = base64.b64decode("".join(match.group(1).split()))
with open(out_path, "wb") as f:
    f.write(raw)
PY
}

desk32_install_icons() {
    desk32_log "Installing Desk32 icons from ${ICON_SVG_SRC}..."
    desk32_ensure_hicolor_index_theme

    desk32_run_as_target_owner "${DATA_DIR}" \
        install -Dm644 "${ICON_SVG_SRC}" "${ICON_THEME_DIR}/scalable/apps/desk32.svg"
    desk32_run_as_target_owner "${DATA_DIR}" \
        install -Dm644 "${ICON_SVG_SRC}" "${PIXMAPS_DIR}/desk32.svg"

    local tmp_dir
    tmp_dir="$(mktemp -d)"

    if command -v rsvg-convert >/dev/null 2>&1 || command -v magick >/dev/null 2>&1; then
        local size
        for size in 48 64 128 256 512; do
            if desk32_render_png_icon "${size}" "${tmp_dir}/desk32_${size}.png"; then
                desk32_run_as_target_owner "${DATA_DIR}" \
                    install -Dm644 "${tmp_dir}/desk32_${size}.png" \
                    "${ICON_THEME_DIR}/${size}x${size}/apps/desk32.png"
            fi
        done
    elif desk32_extract_svg_embedded_png "${tmp_dir}/desk32_128.png"; then
        desk32_run_as_target_owner "${DATA_DIR}" \
            install -Dm644 "${tmp_dir}/desk32_128.png" \
            "${ICON_THEME_DIR}/128x128/apps/desk32.png"
    else
        desk32_warn "Neither rsvg-convert, magick, nor python3 is available; installed SVG icon only."
    fi

    rm -rf "${tmp_dir}"
}

desk32_install_desktop_entry() {
    local exec_cmd="${BIN_DIR}/desk32"
    local desktop_file="${DESKTOP_DIR}/desk32.desktop"
    local tmp_dir tmp_desktop
    tmp_dir="$(mktemp -d)"
    tmp_desktop="${tmp_dir}/desk32.desktop"

    cat > "${tmp_desktop}" <<EOF
[Desktop Entry]
Type=Application
Version=1.0
Name=Desk32
GenericName=Audiophile Studio Console
GenericName[ja]=スタジオコンソール音楽プレーヤー
Comment=Audiophile Studio-Console-Style Hi-Fi Music Player
Comment[ja]=オーディオマニア向けスタジオコンソール型ハイファイ音楽プレーヤー
Exec=${exec_cmd}
Icon=desk32
Terminal=false
Categories=AudioVideo;Audio;Music;Player;Qt;
Keywords=audio;music;hifi;player;dsp;mastering;console;pipewire;jack;
StartupNotify=true
StartupWMClass=Desk32
EOF

    if command -v desktop-file-validate >/dev/null 2>&1; then
        desktop-file-validate "${tmp_desktop}"
    fi

    desk32_log "Installing desktop launcher entry to ${desktop_file}..."
    desk32_run_as_target_owner "${DATA_DIR}" \
        install -Dm644 "${tmp_desktop}" "${desktop_file}"
    rm -rf "${tmp_dir}"
}

desk32_refresh_desktop_caches() {
    desk32_log "Refreshing desktop application and icon caches..."
    if command -v update-desktop-database >/dev/null 2>&1 && [[ -d "${DESKTOP_DIR}" ]]; then
        desk32_run_as_target_owner "${DATA_DIR}" \
            update-desktop-database -q "${DESKTOP_DIR}" || true
    fi

    if command -v gtk-update-icon-cache >/dev/null 2>&1 && [[ -f "${ICON_THEME_DIR}/index.theme" ]]; then
        desk32_run_as_target_owner "${DATA_DIR}" \
            gtk-update-icon-cache -f -t -q "${ICON_THEME_DIR}" || true
    fi

    if [[ -z "${CUSTOM_PREFIX}" ]] && command -v xdg-icon-resource >/dev/null 2>&1; then
        xdg-icon-resource forceupdate >/dev/null 2>&1 || true
    fi
}

desk32_install_artifacts() {
    desk32_resolve_paths

    desk32_log "Installing desk32 binary to ${BIN_DIR}/desk32..."
    desk32_run_as_target_owner "${BIN_DIR}" \
        install -Dm755 "${BUILD_DIR}/desk32" "${BIN_DIR}/desk32"

    desk32_install_icons
    desk32_install_desktop_entry
    desk32_refresh_desktop_caches
}

desk32_uninstall() {
    desk32_resolve_paths
    desk32_log "Uninstalling Desk32 from ${INSTALL_PREFIX}..."

    local paths=(
        "${BIN_DIR}/desk32"
        "${DESKTOP_DIR}/desk32.desktop"
        "${ICON_THEME_DIR}/scalable/apps/desk32.svg"
        "${ICON_THEME_DIR}/48x48/apps/desk32.png"
        "${ICON_THEME_DIR}/64x64/apps/desk32.png"
        "${ICON_THEME_DIR}/128x128/apps/desk32.png"
        "${ICON_THEME_DIR}/256x256/apps/desk32.png"
        "${ICON_THEME_DIR}/512x512/apps/desk32.png"
        "${PIXMAPS_DIR}/desk32.svg"
    )

    local p
    for p in "${paths[@]}"; do
        if [[ -e "${p}" || -L "${p}" ]]; then
            desk32_run_as_target_owner "$(dirname -- "${p}")" rm -f "${p}"
            desk32_log "Removed ${p}"
        fi
    done

    desk32_refresh_desktop_caches
    desk32_log "Uninstall complete."
}

desk32_print_summary() {
    desk32_log "Installation complete!"
    printf '  Binary:       %s/desk32\n' "${BIN_DIR}"
    printf '  Desktop file: %s/desk32.desktop\n' "${DESKTOP_DIR}"
    printf '  SVG icon:     %s/scalable/apps/desk32.svg\n' "${ICON_THEME_DIR}"
    if [[ -f "${ICON_THEME_DIR}/128x128/apps/desk32.png" ]]; then
        printf '  PNG icons:    %s/{48x48..512x512}/apps/desk32.png\n' "${ICON_THEME_DIR}"
    fi

    if [[ ":${PATH}:" != *":${BIN_DIR}:"* ]]; then
        desk32_warn "${BIN_DIR} is not currently in your PATH (GUI launcher still works via absolute Exec path)."
    fi
}
