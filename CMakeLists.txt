cmake_minimum_required(VERSION 3.22)

project(desk32
    VERSION 0.1.0
    DESCRIPTION "Audiophile Studio-Console-Style Hi-Fi Music Player"
    HOMEPAGE_URL "https://github.com/wammed/Desk32"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile commands for language servers
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Strict warning flags
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wsign-conversion
        -Wshadow
        -Wnon-virtual-dtor
    )
endif()

if(CMAKE_CXX_FLAGS MATCHES "-fsanitize=undefined")
    add_compile_definitions(DESK32_SANITIZE_UNDEFINED)
endif()

# Embed build version and auto-updated git commit hash for SessionStart observability
set(DESK32_GIT_VERSION_HEADER "${CMAKE_BINARY_DIR}/generated/git_version.hpp")
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DOUTPUT_FILE=${DESK32_GIT_VERSION_HEADER}"
        -P "${CMAKE_SOURCE_DIR}/cmake/generate_git_version.cmake"
)
add_custom_target(desk32_git_version ALL
    COMMAND "${CMAKE_COMMAND}"
        "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}"
        "-DOUTPUT_FILE=${DESK32_GIT_VERSION_HEADER}"
        -P "${CMAKE_SOURCE_DIR}/cmake/generate_git_version.cmake"
    BYPRODUCTS "${DESK32_GIT_VERSION_HEADER}"
    COMMENT "Checking Git revision for Desk32"
)
include_directories("${CMAKE_BINARY_DIR}/generated")
add_compile_definitions(
    DESK32_APP_VERSION="${PROJECT_VERSION}"
)

# Find Qt 6 Packages (Requires Qt 6.8+ and rolling Linux)
find_package(Qt6 6.8 REQUIRED COMPONENTS
    Core
    Gui
    Qml
    Quick
    QuickControls2
    LinguistTools
    Sql
)
message(STATUS "Found Qt6: ${Qt6_VERSION}")

find_package(Qt6ShaderToolsTools QUIET)
if(TARGET Qt6::qsb)
    set(DESK32_QSB_EXECUTABLE Qt6::qsb)
else()
    find_program(DESK32_QSB_EXECUTABLE
        NAMES qsb qsb-qt6
        HINTS
            "${Qt6_DIR}/../../../bin"
            "${Qt6_DIR}/../../../lib/qt6/bin"
            "/usr/lib/qt6/bin"
            "/usr/lib64/qt6/bin"
            "/usr/libexec/qt6"
    )
endif()
if(NOT DESK32_QSB_EXECUTABLE)
    message(FATAL_ERROR
        "Qt Shader Baker ('qsb') was not found. Please install Qt 6 Shader Tools:\n"
        "  - Ubuntu / Debian: sudo apt-get install -y qt6-shader-baker qt6-shadertools-dev\n"
        "  - Fedora: sudo dnf install -y qt6-qtshadertools-devel\n"
        "  - CachyOS / Arch Linux: sudo pacman -S --needed qt6-shadertools"
    )
endif()

set(DESK32_PANEL_SHADER_SRC "${CMAKE_CURRENT_SOURCE_DIR}/resources/shaders/panel_surface.frag")
set(DESK32_PANEL_SHADER_QSB "${CMAKE_BINARY_DIR}/generated/resources/shaders/panel_surface.frag.qsb")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/resources/shaders")

add_custom_command(
    OUTPUT "${DESK32_PANEL_SHADER_QSB}"
    COMMAND "${DESK32_QSB_EXECUTABLE}"
        --glsl "100 es,120,150,300 es,330"
        --hlsl 50
        --msl 12
        -o "${DESK32_PANEL_SHADER_QSB}"
        "${DESK32_PANEL_SHADER_SRC}"
    DEPENDS "${DESK32_PANEL_SHADER_SRC}"
    COMMENT "Baking panel_surface.frag shader to QSB"
    VERBATIM
)
add_custom_target(desk32_shaders ALL DEPENDS "${DESK32_PANEL_SHADER_QSB}")
set_source_files_properties("${DESK32_PANEL_SHADER_QSB}" PROPERTIES
    GENERATED TRUE
    QT_RESOURCE_ALIAS "resources/shaders/panel_surface.frag.qsb"
)

find_package(ALSA REQUIRED)
find_package(Vulkan REQUIRED)

find_package(PkgConfig REQUIRED)
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(JACK REQUIRED IMPORTED_TARGET jack)
pkg_check_modules(SOXR REQUIRED IMPORTED_TARGET soxr)
pkg_check_modules(AVCODEC REQUIRED IMPORTED_TARGET libavcodec)
pkg_check_modules(AVFORMAT REQUIRED IMPORTED_TARGET libavformat)
pkg_check_modules(AVUTIL REQUIRED IMPORTED_TARGET libavutil)
pkg_check_modules(SWRESAMPLE REQUIRED IMPORTED_TARGET libswresample)
pkg_check_modules(TAGLIB QUIET IMPORTED_TARGET taglib>=2.0)
if(NOT TAGLIB_FOUND)
    pkg_check_modules(TAGLIB_DETECTED QUIET taglib)
    if(TAGLIB_DETECTED_FOUND)
        message(FATAL_ERROR
            "TagLib >= 2.0 is required, but found TagLib ${TAGLIB_DETECTED_VERSION} (${TAGLIB_DETECTED_LIBRARIES}).\n"
            "Please upgrade TagLib to 2.0 or newer for your environment:\n"
            "  - Ubuntu / Debian: libtag-dev (>= 2.0)\n"
            "  - Fedora: sudo dnf install -y taglib-devel pkgconf-pkg-config\n"
            "  - CachyOS / Arch Linux: sudo pacman -S --needed taglib pkgconf"
        )
    else()
        message(FATAL_ERROR
            "TagLib >= 2.0 development package ('taglib' via pkg-config) was not found.\n"
            "Please install the required development packages for your environment:\n"
            "  - Ubuntu / Debian (CI): sudo apt-get install -y libtag-dev pkg-config\n"
            "  - Fedora: sudo dnf install -y taglib-devel pkgconf-pkg-config\n"
            "  - CachyOS / Arch Linux: sudo pacman -S --needed taglib pkgconf"
        )
    endif()
endif()
message(STATUS "Found TagLib: ${TAGLIB_VERSION} (libraries: ${TAGLIB_LIBRARIES})")

qt_standard_project_setup(REQUIRES 6.8)

# Primary Desk32 Executable
qt_add_executable(desk32
    src/main.cpp
    src/core/SettingsManager.hpp
    src/core/SettingsManager.cpp
    src/core/LanguageManager.hpp
    src/core/LanguageManager.cpp
    src/core/ShutdownController.hpp
    src/core/ShutdownController.cpp
    src/core/EngineController.hpp
    src/core/EngineController.cpp
    src/core/log/LogEvent.hpp
    src/core/log/LogRepository.hpp
    src/core/log/LogService.hpp
    src/core/log/LogService.cpp
    src/engine/backend/AudioControlTypes.hpp
    src/engine/backend/AudioControlManager.hpp
    src/engine/backend/AudioOutput.hpp
    src/engine/backend/PipeWireAudioOutput.hpp
    src/engine/backend/PipeWireAudioOutput.cpp
    src/engine/backend/PipeWireControlAdapter.hpp
    src/engine/backend/PipeWireControlAdapter.cpp
    src/engine/backend/JackAudioOutput.hpp
    src/engine/backend/JackAudioOutput.cpp
    src/engine/backend/JackControlAdapter.hpp
    src/engine/backend/JackControlAdapter.cpp
    src/engine/decoder/AudioDecoder.hpp
    src/engine/decoder/FFmpegAudioDecoder.hpp
    src/engine/decoder/FFmpegAudioDecoder.cpp
    src/engine/decoder/DecoderWorker.hpp
    src/engine/decoder/DecoderWorker.cpp
    src/engine/audio/WaveformExtractor.hpp
    src/engine/audio/WaveformExtractor.cpp
    src/engine/session/FolderSession.hpp
    src/engine/session/FolderSession.cpp
    src/engine/deck/ReferenceDeck.hpp
    src/engine/deck/ReferenceDeck.cpp
    src/engine/deck/DeckManager.hpp
    src/engine/deck/DeckManager.cpp
    src/engine/insert/BufferedInsertTransport.hpp
    src/engine/insert/DelayCompensationBuffer.hpp
    src/engine/insert/ExternalInsertBridge.hpp
    src/engine/insert/ExternalInsertNode.hpp
    src/engine/insert/PipeWireInsertTransport.hpp
    src/engine/insert/PipeWireInsertTransport.cpp
    src/engine/insert/JackInsertTransport.hpp
    src/engine/insert/JackInsertTransport.cpp
    src/engine/preset/DspPresetTypes.hpp
    src/engine/preset/DspPresetSerializer.hpp
    src/engine/preset/DspPresetSerializer.cpp
    src/engine/preset/BuiltInDspPresets.hpp
    src/engine/preset/BuiltInDspPresets.cpp
    src/engine/preset/PresetManager.hpp
    src/engine/preset/PresetManager.cpp
    src/engine/render/WavFileWriter.hpp
    src/engine/render/RenderFormatConverter.hpp
    src/engine/render/RenderFormatConverter.cpp
    src/engine/render/RenderSequenceManager.hpp
    src/engine/render/RenderSequenceManager.cpp
    src/engine/render/RenderChain.hpp
    src/engine/render/RenderEngine.hpp
    src/engine/render/RenderEngine.cpp
    src/engine/metadata/TrackMetadata.hpp
    src/engine/metadata/TrackMetadata.cpp
    src/engine/workspace/WorkspaceManager.hpp
    src/engine/workspace/WorkspaceManager.cpp
)

# QML Module Setup
qt_add_qml_module(desk32
    URI Desk32
    VERSION 1.0
    RESOURCE_PREFIX "/"
    QML_FILES
        qml/Main.qml
        qml/DspPreviewPanel.qml
        qml/OutputDevicePanel.qml
        qml/RenderPanel.qml
        qml/WorkspacePanel.qml
        qml/PrototypeGallery.qml
        qml/components/BacklitGlowLayer.qml
        qml/components/BrushedMetalPanel.qml
        qml/components/ConsoleButton.qml
        qml/components/ConsoleComboBox.qml
        qml/components/ConsoleFader.qml
        qml/components/ConsoleKnob.qml
        qml/components/ConsoleLedMeter.qml
        qml/components/ConsoleSwitch.qml
        qml/components/ConsoleToolTip.qml
        qml/components/DeckSlotCard.qml
        qml/components/PresetModalPopup.qml
        qml/components/RecessedScreenOverlay.qml
        qml/components/SafeExitModal.qml
        qml/components/ScrollableModalPopup.qml
        qml/components/ThemeGlow.qml
        qml/components/TopConsoleBar.qml
        qml/views/ConsoleView.qml
        qml/views/WorkspaceView.qml
        qml/views/LogView.qml
        qml/views/SettingsView.qml
    RESOURCES
        images/Desk32-Banner.jpeg
        images/Desk32-Icon.svg
        images/Desk32-Blur.png
        resources/ui/brushed_metal_tile.png
        resources/ui/fader_cap_console.png
        resources/ui/fader_cap_shadow.png
        resources/ui/glow_radial_amber.png
        resources/ui/glow_radial_cyan.png
        resources/ui/glow_radial_red.png
        resources/ui/glow_slot_amber.png
        resources/ui/glow_slot_cyan.png
        resources/ui/glow_slot_red.png
        resources/ui/knob_cast_shadow.png
        resources/ui/knob_metal_base.png
        resources/ui/knob_metal_cap.png
        resources/ui/knob_pointer.png
        resources/ui/panel_shadow_9slice.png
        resources/ui/screw_hex_dark.png
        "${DESK32_PANEL_SHADER_QSB}"
)

# Translations (Full Bilingual Support)
qt_add_translations(desk32
    TS_FILES
        i18n/desk32_en.ts
        i18n/desk32_ja.ts
    SOURCES
        src/main.cpp
        src/core/ShutdownController.cpp
        qml/Main.qml
        qml/DspPreviewPanel.qml
        qml/OutputDevicePanel.qml
        qml/RenderPanel.qml
        qml/WorkspacePanel.qml
        qml/components/BacklitGlowLayer.qml
        qml/components/BrushedMetalPanel.qml
        qml/components/ConsoleButton.qml
        qml/components/ConsoleComboBox.qml
        qml/components/ConsoleFader.qml
        qml/components/ConsoleKnob.qml
        qml/components/ConsoleLedMeter.qml
        qml/components/ConsoleSwitch.qml
        qml/components/ConsoleToolTip.qml
        qml/components/DeckSlotCard.qml
        qml/components/PresetModalPopup.qml
        qml/components/RecessedScreenOverlay.qml
        qml/components/SafeExitModal.qml
        qml/components/ScrollableModalPopup.qml
        qml/components/ThemeGlow.qml
        qml/components/TopConsoleBar.qml
        qml/views/ConsoleView.qml
        qml/views/WorkspaceView.qml
        qml/views/LogView.qml
        qml/views/SettingsView.qml
)

target_link_libraries(desk32 PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Qml
    Qt6::Quick
    Qt6::QuickControls2
    Qt6::Sql
    Vulkan::Headers
    PkgConfig::PIPEWIRE
    PkgConfig::JACK
    PkgConfig::SOXR
    PkgConfig::AVFORMAT
    PkgConfig::AVCODEC
    PkgConfig::SWRESAMPLE
    PkgConfig::AVUTIL
    PkgConfig::TAGLIB
    ALSA::ALSA
)

target_include_directories(desk32 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
add_dependencies(desk32 desk32_git_version desk32_shaders)

# Testing support
enable_testing()
add_subdirectory(tests)
