import QtQuick

// Centralized backlight glow constants and state resolution (UI Backlight Layer Spec).
// Zero animations or timers: fixed state-bound colors and opacities only.
QtObject {
    id: themeGlow

    // 1. ON (Active / Operating) — Cyan family
    readonly property color onCoreColor: "#00E5FF"
    readonly property color onGlowColor: "#06B6D4"
    readonly property real onOpacity: 0.40          // spec target: 0.35 ~ 0.45

    // 2. OFF (Inactive / Standby / Unused) — Orange family
    readonly property color offCoreColor: "#F59E0B"
    readonly property color offGlowColor: "#EA580C"
    readonly property real offOpacity: 0.30         // spec target: 0.25 ~ 0.35

    // 3. BYPASS (Bypassed / Global Bypass / Direct Mode) — Red family
    readonly property color bypassCoreColor: "#EF4444"
    readonly property color bypassGlowColor: "#DC2626"
    readonly property real bypassOpacity: 0.42      // spec target: 0.38 ~ 0.48

    // 4. Selected / Pressed emphasis (inherits active glowState hue)
    readonly property real emphasizedOpacity: 0.68  // spec target: 0.60 ~ 0.75

    // Density / surface balancing factors (calibrated for WQHD 32-band arrays)
    readonly property real faderDensityScale: 0.90
    readonly property real knobBaseScale: 1.00
    readonly property real switchWindowScale: 0.92
    readonly property real readoutWindowScale: 0.72

    // Smoked glass base & bezel highlight constants (§3.3)
    readonly property color smokedGlassColor: "#07090C"
    readonly property color windowEdgeHighlight: "#1CFFFFFF"

    function normalizeState(state) {
        if (state === "bypass" || state === "off" || state === "on") {
            return state
        }
        return "on"
    }

    // Priority order (§2): 1. BYPASS (Red) -> 2. ON (Cyan) -> 3. OFF (Orange)
    function resolveState(isBypassed, isActive) {
        if (isBypassed) return "bypass"
        if (isActive) return "on"
        return "off"
    }

    function coreColor(state) {
        var s = normalizeState(state)
        if (s === "bypass") return bypassCoreColor
        if (s === "off") return offCoreColor
        return onCoreColor
    }

    function glowColor(state) {
        var s = normalizeState(state)
        if (s === "bypass") return bypassGlowColor
        if (s === "off") return offGlowColor
        return onGlowColor
    }

    function baseOpacity(state) {
        var s = normalizeState(state)
        if (s === "bypass") return bypassOpacity
        if (s === "off") return offOpacity
        return onOpacity
    }

    function resolvedOpacity(state, emphasized, scaleFactor) {
        var factor = (scaleFactor !== undefined && scaleFactor > 0) ? scaleFactor : 1.0
        if (emphasized) {
            return Math.min(0.75, Math.max(0.60, emphasizedOpacity * (factor < 1.0 ? (0.88 + 0.12 * factor) : 1.0)))
        }
        return baseOpacity(state) * factor
    }

    function borderAccentColor(state, emphasized) {
        var c = coreColor(state)
        var alpha = emphasized ? 0.85 : (normalizeState(state) === "off" ? 0.34 : 0.56)
        return Qt.rgba(c.r, c.g, c.b, alpha)
    }

    function radialGlowSource(state) {
        var s = normalizeState(state)
        if (s === "bypass") return "qrc:/Desk32/resources/ui/glow_radial_red.png"
        if (s === "off") return "qrc:/Desk32/resources/ui/glow_radial_amber.png"
        return "qrc:/Desk32/resources/ui/glow_radial_cyan.png"
    }

    function slotGlowSource(state) {
        var s = normalizeState(state)
        if (s === "bypass") return "qrc:/Desk32/resources/ui/glow_slot_red.png"
        if (s === "off") return "qrc:/Desk32/resources/ui/glow_slot_amber.png"
        return "qrc:/Desk32/resources/ui/glow_slot_cyan.png"
    }
}
