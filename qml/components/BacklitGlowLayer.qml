import QtQuick

// Reusable smoked-glass recessed backlight layer (§3.3):
// 1. Deep smoked glass base (#07090C)
// 2. Center radial backlight diffusion (fixed pre-baked sprite, zero per-frame blur)
// 3. 1px window border + subtle top edge catchlight
// Real text/numeric labels must be placed ABOVE this layer (z > 0) with zero glow on text.
Item {
    id: layerRoot

    property string glowState: "on"     // "on" | "off" | "bypass"
    property bool isEmphasized: false
    property int cornerRadius: 3
    property real densityScale: themeGlow.switchWindowScale
    property bool showSmokedBase: true
    property bool showBorder: true
    property real glowSpreadMargin: 0

    ThemeGlow { id: themeGlow }

    anchors.fill: parent
    z: -1

    // Layer 1: Deep smoked-glass recessed base (#07090C)
    Rectangle {
        visible: layerRoot.showSmokedBase
        anchors.fill: parent
        radius: layerRoot.cornerRadius
        color: themeGlow.smokedGlassColor
    }

    // Layer 2: Clipped center-origin radial backlight diffusion
    Item {
        anchors.fill: parent
        clip: true

        Image {
            anchors.fill: parent
            anchors.margins: -layerRoot.glowSpreadMargin
            source: themeGlow.radialGlowSource(layerRoot.glowState)
            smooth: true
            mipmap: true
            opacity: themeGlow.resolvedOpacity(layerRoot.glowState, layerRoot.isEmphasized, layerRoot.densityScale)
        }
    }

    // Layer 3: Window frame border & 1px top edge highlight
    Rectangle {
        visible: layerRoot.showBorder
        anchors.fill: parent
        radius: layerRoot.cornerRadius
        color: "transparent"
        border.color: themeGlow.borderAccentColor(layerRoot.glowState, layerRoot.isEmphasized)
        border.width: 1

        Rectangle {
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.topMargin: 1
            anchors.leftMargin: Math.max(2, layerRoot.cornerRadius)
            anchors.rightMargin: Math.max(2, layerRoot.cornerRadius)
            height: 1
            color: themeGlow.windowEdgeHighlight
        }
    }
}
