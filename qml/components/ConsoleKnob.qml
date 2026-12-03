import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: knobRoot

    // Public API
    property string labelText: "FREQUENCY"
    property double value: 45.2
    property double minValue: 20.0
    property double maxValue: 20000.0
    property double defaultValue: 1000.0
    property bool logarithmic: true
    property bool bipolar: false        // true for Gain (-18..+18 dB, arc starts at 0)
    property double bipolarOrigin: 0.0
    property string unitSuffix: " Hz"
    property int decimals: 1
    property color arcColor: "#00E5FF"
    property real knobDiameter: 112
    property string glowState: "on"     // "on" | "off" | "bypass"
    property bool isEmphasized: isDragging

    ThemeGlow { id: themeGlow }

    readonly property color effectiveArcColor: {
        var s = themeGlow.normalizeState(glowState)
        if (s === "bypass") return themeGlow.bypassCoreColor
        if (s === "off") return themeGlow.offCoreColor
        return arcColor
    }

    signal valueEdited(double newValue)

    readonly property bool isDragging: knobMouse.pressed
    readonly property bool isCompactKnob: knobDiameter < 70
    readonly property int dialPad: isCompactKnob ? 18 : 26
    readonly property int readoutHeight: isCompactKnob ? 20 : 26

    implicitWidth: Math.max(isCompactKnob ? 78 : 112, knobDiameter + dialPad)
    implicitHeight: (isCompactKnob ? 14 : 16) + (knobDiameter + dialPad) + readoutHeight + (isCompactKnob ? 6 : 12)

    function valueToNorm(v) {
        var clamped = Math.max(minValue, Math.min(maxValue, v))
        if (logarithmic && minValue > 0 && maxValue > minValue) {
            return (Math.log(clamped) - Math.log(minValue)) / (Math.log(maxValue) - Math.log(minValue))
        }
        if (maxValue <= minValue) return 0.0
        return (clamped - minValue) / (maxValue - minValue)
    }

    function normToValue(norm) {
        var n = Math.max(0.0, Math.min(1.0, norm))
        if (logarithmic && minValue > 0 && maxValue > minValue) {
            return Math.exp(Math.log(minValue) + n * (Math.log(maxValue) - Math.log(minValue)))
        }
        return minValue + n * (maxValue - minValue)
    }

    function formatDisplay(v) {
        if (bipolar) {
            var clean = Math.abs(v) < 0.049 ? 0.0 : v
            return (clean > 0 ? "+" : "") + clean.toFixed(decimals) + unitSuffix
        }
        if (unitSuffix === " Hz" && v >= 1000.0) {
            return (v / 1000.0).toFixed(2) + " kHz"
        }
        return v.toFixed(decimals) + unitSuffix
    }

    readonly property real normVal: valueToNorm(value)
    readonly property real pointerAngleDeg: -135.0 + normVal * 270.0

    onValueChanged: arcCanvas.requestPaint()
    onArcColorChanged: arcCanvas.requestPaint()
    onBipolarChanged: arcCanvas.requestPaint()
    onGlowStateChanged: arcCanvas.requestPaint()
    onIsEmphasizedChanged: arcCanvas.requestPaint()

    ColumnLayout {
        anchors.fill: parent
        spacing: knobRoot.isCompactKnob ? 3 : 6

        // 1. Real text parameter label
        Label {
            Layout.alignment: Qt.AlignHCenter
            text: knobRoot.labelText
            font.pixelSize: knobRoot.isCompactKnob ? 10 : 11
            font.bold: true
            font.letterSpacing: 0.6
            color: "#D0DAE4"
        }

        // 2. Knob well + ambient base glow + dynamic glowing arc + hybrid metallic bitmap layers
        Item {
            id: dialContainer
            Layout.alignment: Qt.AlignHCenter
            Layout.preferredWidth: knobRoot.knobDiameter + knobRoot.dialPad
            Layout.preferredHeight: knobRoot.knobDiameter + knobRoot.dialPad

            readonly property real outerGlowDiameter: knobRoot.isCompactKnob
                                                      ? (knobRoot.knobDiameter + 34)
                                                      : Math.max(knobRoot.knobDiameter * 1.40, knobRoot.knobDiameter + 44)
            readonly property real collarGlowDiameter: knobRoot.knobDiameter + (knobRoot.isCompactKnob ? 22 : 28)

            // Layer 0: Broad directional cast shadow on panel face (sits below emitted root backlight)
            Image {
                anchors.centerIn: parent
                anchors.horizontalCenterOffset: 2
                anchors.verticalCenterOffset: 5
                width: knobRoot.knobDiameter + 28
                height: knobRoot.knobDiameter + 28
                source: "qrc:/Desk32/resources/ui/knob_cast_shadow.png"
                smooth: true
                mipmap: true
                opacity: knobRoot.glowState === "off" ? 0.65 : 0.85
            }

            // Layer 1 (Backlight): Circular ambient glow leaking from the knob root gap
            Image {
                anchors.centerIn: parent
                width: dialContainer.outerGlowDiameter
                height: dialContainer.outerGlowDiameter
                source: themeGlow.radialGlowSource(knobRoot.glowState)
                smooth: true
                mipmap: true
                opacity: themeGlow.resolvedOpacity(knobRoot.glowState, knobRoot.isEmphasized, themeGlow.knobBaseScale)
            }

            // Inner root-gap collar glow right around the machined base rim
            Image {
                anchors.centerIn: parent
                width: dialContainer.collarGlowDiameter
                height: dialContainer.collarGlowDiameter
                source: themeGlow.radialGlowSource(knobRoot.glowState)
                smooth: true
                mipmap: true
                opacity: themeGlow.resolvedOpacity(knobRoot.glowState, knobRoot.isEmphasized, 0.88)
            }

            // Layer 2: Dynamic LED ring / value arc + outer ticks (Scene Graph Canvas, never baked)
            Canvas {
                id: arcCanvas
                anchors.fill: parent
                antialiasing: true
                onWidthChanged: requestPaint()
                onHeightChanged: requestPaint()
                Component.onCompleted: requestPaint()

                onPaint: {
                    var ctx = getContext("2d")
                    if (!ctx) return
                    var w = width
                    var h = height
                    ctx.clearRect(0, 0, w, h)

                    var cx = w * 0.5
                    var cy = h * 0.5
                    var ringR = knobRoot.knobDiameter * 0.425
                    // Convert knob rotation (-135..+135 around top=-pi/2) to Canvas radians
                    var startRad = (-135.0 - 90.0) * Math.PI / 180.0
                    var endRad = (135.0 - 90.0) * Math.PI / 180.0
                    var curRad = (knobRoot.pointerAngleDeg - 90.0) * Math.PI / 180.0

                    // Outer perimeter ticks
                    var tickCount = 21
                    for (var i = 0; i < tickCount; ++i) {
                        var tn = i / (tickCount - 1)
                        var ta = startRad + tn * (endRad - startRad)
                        var isMajor = (i === 0 || i === 10 || i === 20)
                        var rIn = ringR + 6
                        var rOut = ringR + (isMajor ? 11 : 8)
                        ctx.beginPath()
                        ctx.strokeStyle = (i === 10 && knobRoot.bipolar) ? "#FFFFFF" : (isMajor ? "#E6EEF6" : "#A2B0BE")
                        ctx.lineWidth = isMajor ? 1.6 : 1.1
                        ctx.moveTo(cx + Math.cos(ta) * rIn, cy + Math.sin(ta) * rIn)
                        ctx.lineTo(cx + Math.cos(ta) * rOut, cy + Math.sin(ta) * rOut)
                        ctx.stroke()
                    }

                    // Recessed unlit arc track + subtle state backlight tint so zero-value knobs reflect state
                    var arcCol = knobRoot.effectiveArcColor
                    ctx.beginPath()
                    ctx.strokeStyle = "#141920"
                    ctx.lineWidth = 4.5
                    ctx.lineCap = "round"
                    ctx.arc(cx, cy, ringR, startRad, endRad, false)
                    ctx.stroke()

                    ctx.beginPath()
                    ctx.strokeStyle = Qt.rgba(arcCol.r, arcCol.g, arcCol.b, knobRoot.glowState === "bypass" ? 0.34 : (knobRoot.glowState === "off" ? 0.14 : 0.18))
                    ctx.lineWidth = 2.2
                    ctx.lineCap = "round"
                    ctx.arc(cx, cy, ringR, startRad, endRad, false)
                    ctx.stroke()

                    // Active glowing arc
                    var originRad = knobRoot.bipolar
                        ? ((-135.0 + knobRoot.valueToNorm(knobRoot.bipolarOrigin) * 270.0) - 90.0) * Math.PI / 180.0
                        : startRad

                    if (Math.abs(curRad - originRad) > 0.005) {
                        var a0 = Math.min(originRad, curRad)
                        var a1 = Math.max(originRad, curRad)
                        var outerAlpha = knobRoot.isEmphasized ? 0.45 : (knobRoot.glowState === "off" ? 0.24 : 0.32)

                        // Soft outer glow pass
                        ctx.beginPath()
                        ctx.strokeStyle = Qt.rgba(arcCol.r, arcCol.g, arcCol.b, outerAlpha)
                        ctx.lineWidth = 8.0
                        ctx.lineCap = "round"
                        ctx.arc(cx, cy, ringR, a0, a1, false)
                        ctx.stroke()

                        // Core bright arc
                        ctx.beginPath()
                        ctx.strokeStyle = arcCol
                        ctx.lineWidth = 3.5
                        ctx.lineCap = "round"
                        ctx.arc(cx, cy, ringR, a0, a1, false)
                        ctx.stroke()
                    }
                }
            }

            // Layer 3b: Machined well & directional cast shadow
            Image {
                anchors.centerIn: parent
                width: knobRoot.knobDiameter + 12
                height: knobRoot.knobDiameter + 12
                source: "qrc:/Desk32/resources/ui/knob_metal_base.png"
                smooth: true
                mipmap: true
            }

            // Layer 3c: Fixed-lighting anisotropic brushed aluminum cap (light source never spins)
            Image {
                anchors.centerIn: parent
                width: knobRoot.knobDiameter
                height: knobRoot.knobDiameter
                source: "qrc:/Desk32/resources/ui/knob_metal_cap.png"
                smooth: true
                mipmap: true
                opacity: knobRoot.glowState === "off" ? 0.90 : 1.0
            }

            // Layer 3d: Rotating engraved pointer notch + illuminated pointer LED core
            Item {
                anchors.centerIn: parent
                width: knobRoot.knobDiameter
                height: knobRoot.knobDiameter
                rotation: knobRoot.pointerAngleDeg

                Image {
                    anchors.fill: parent
                    source: "qrc:/Desk32/resources/ui/knob_pointer.png"
                    smooth: true
                    mipmap: true
                }

                // Soft outer pointer bloom inside notch
                Rectangle {
                    anchors.horizontalCenter: parent.horizontalCenter
                    y: parent.height * 0.182
                    width: Math.max(3, knobRoot.knobDiameter * 0.042)
                    height: knobRoot.knobDiameter * 0.158
                    radius: width * 0.5
                    color: themeGlow.glowColor(knobRoot.glowState)
                    opacity: themeGlow.resolvedOpacity(knobRoot.glowState, knobRoot.isEmphasized, 1.0)
                }

                // Crisp core pointer line LED
                Rectangle {
                    anchors.horizontalCenter: parent.horizontalCenter
                    y: parent.height * 0.188
                    width: Math.max(1.5, knobRoot.knobDiameter * 0.022)
                    height: knobRoot.knobDiameter * 0.146
                    radius: width * 0.5
                    color: themeGlow.coreColor(knobRoot.glowState)
                    opacity: knobRoot.isEmphasized ? 0.98 : (knobRoot.glowState === "off" ? 0.82 : 0.94)
                }
            }

            MouseArea {
                id: knobMouse
                anchors.fill: parent
                cursorShape: Qt.SizeVerCursor
                property real startY: 0
                property real startNorm: 0

                onPressed: function(mouse) {
                    startY = mouse.y
                    startNorm = knobRoot.valueToNorm(knobRoot.value)
                }

                onPositionChanged: function(mouse) {
                    if (!(mouse.buttons & Qt.LeftButton)) return
                    var fine = !!(mouse.modifiers & Qt.ShiftModifier)
                    var sensitivity = fine ? 640.0 : 180.0
                    var nextNorm = Math.max(0.0, Math.min(1.0, startNorm + (startY - mouse.y) / sensitivity))
                    var nextVal = knobRoot.normToValue(nextNorm)
                    if (!fine && knobRoot.bipolar && Math.abs(nextVal - knobRoot.bipolarOrigin) < 0.08) {
                        nextVal = knobRoot.bipolarOrigin
                    }
                    knobRoot.value = nextVal
                    knobRoot.valueEdited(nextVal)
                }

                onDoubleClicked: {
                    knobRoot.value = knobRoot.defaultValue
                    knobRoot.valueEdited(knobRoot.defaultValue)
                }

                onWheel: function(wheel) {
                    var fine = !!(wheel.modifiers & Qt.ShiftModifier)
                    var stepNorm = fine ? 0.004 : 0.02
                    var dir = wheel.angleDelta.y > 0 ? 1.0 : -1.0
                    var nextNorm = Math.max(0.0, Math.min(1.0, knobRoot.valueToNorm(knobRoot.value) + dir * stepNorm))
                    var nextVal = knobRoot.normToValue(nextNorm)
                    knobRoot.value = nextVal
                    knobRoot.valueEdited(nextVal)
                    wheel.accepted = true
                }
            }
        }

        // 3. Recessed digital readout window (real text over smoked-glass backlight, crisp & legible)
        Rectangle {
            Layout.alignment: Qt.AlignHCenter
            implicitWidth: Math.max(knobRoot.isCompactKnob ? 72 : 102, readoutText.implicitWidth + (knobRoot.isCompactKnob ? 12 : 18))
            implicitHeight: knobRoot.readoutHeight
            radius: 3
            color: themeGlow.smokedGlassColor
            border.color: themeGlow.borderAccentColor(knobRoot.glowState, knobRoot.isEmphasized)
            border.width: 1
            clip: true

            BacklitGlowLayer {
                z: 0
                glowState: knobRoot.glowState
                isEmphasized: knobRoot.isEmphasized
                cornerRadius: 3
                densityScale: themeGlow.readoutWindowScale
                showSmokedBase: false
                showBorder: false
            }

            RecessedScreenOverlay {
                z: 1
                cornerRadius: 3
                topShadowSize: 4
                sideShadowSize: 3
                bottomShadowSize: 2
                showGlassSheen: false
            }

            Label {
                id: readoutText
                z: 2
                anchors.centerIn: parent
                text: knobRoot.formatDisplay(knobRoot.value)
                font.family: "Monospace"
                font.pixelSize: knobRoot.isCompactKnob ? 10 : 12
                font.bold: true
                color: "#F0F5FA"
            }
        }
    }
}
