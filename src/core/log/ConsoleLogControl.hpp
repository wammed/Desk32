#pragma once

#include <cctype>
#include <cstdlib>
#include <string_view>

namespace desk32::core::log {

namespace detail {

[[nodiscard]] inline bool asciiEqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

} // namespace detail

/// Returns true when DESK32_DEBUG_LOG is explicitly enabled (1, true, yes, on).
/// When false (default), Desk32 suppresses console/stderr diagnostics from
/// FFmpeg, Qt/QML, PipeWire, JACK, ALSA, and internal warnings, routing
/// user-relevant diagnostics to LogService instead.
[[nodiscard]] inline bool isDebugConsoleLogEnabled() noexcept {
    const char* val = std::getenv("DESK32_DEBUG_LOG");
    if (!val || val[0] == '\0') {
        return false;
    }
    const std::string_view sv(val);
    return sv == "1" ||
           detail::asciiEqualsIgnoreCase(sv, "true") ||
           detail::asciiEqualsIgnoreCase(sv, "yes") ||
           detail::asciiEqualsIgnoreCase(sv, "on");
}

} // namespace desk32::core::log
