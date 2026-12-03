import QtQuick
import QtQuick.Controls

// Smoked-glass backlit hardware switch / toggle (§3.3):
// 1. Deep smoked-glass window base (#07090C)
// 2. Center radial backlight diffusion (pre-baked sprite; no animation/blur)
// 3. 1px border & top edge catchlight
// 4. Crisp high-contrast text label & optional status diode (zero glow on text)
Button {
    id: switchRoot

    property string glowState: (highlighted || checked) ? "on" : "off"   // "on" | "off" | "bypass"
    property bool isEmphasized: down
    property bool showLed: true
    property string toolTipText: ""
    property int fontSize: 10
    property bool monospace: true
    property int cornerRadius: 4

    ThemeGlow { id: themeGlow }

    implicitHeight: 30
    implicitWidth: Math.max(52, switchLabel.implicitWidth + (showLed ? 26 : 16))
    leftPadding: 7
    rightPadding: 7
    topPadding: 3
    bottomPadding: 3

    ConsoleToolTip {
        visible: switchRoot.hovered && (switchRoot.toolTipText.length > 0 || switchLabel.truncated)
        text: switchRoot.toolTipText.length > 0 ? switchRoot.toolTipText : switchRoot.text
    }

    // Layer 4: Crisp high-contrast text + indicator dot (no blur/glow applied to text)
    contentItem: Item {
        implicitWidth: switchLabel.implicitWidth + (switchRoot.showLed ? 12 : 0)
        implicitHeight: switchLabel.implicitHeight

        Row {
            anchors.centerIn: parent
            anchors.verticalCenterOffset: switchRoot.down ? 1 : 0
            spacing: 5
            width: Math.min(implicitWidth, parent.width)

            Rectangle {
                visible: switchRoot.showLed
                anchors.verticalCenter: parent.verticalCenter
                width: 6
                height: 6
                radius: 3
                color: themeGlow.coreColor(switchRoot.glowState)
                border.color: "#B0FFFFFF"
                border.width: 0.7
            }

            Label {
                id: switchLabel
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(implicitWidth, switchRoot.availableWidth - (switchRoot.showLed ? 11 : 0))
                text: switchRoot.text
                font.family: switchRoot.monospace ? "Monospace" : Qt.application.font.family
                font.pixelSize: switchRoot.fontSize
                font.bold: true
                color: !switchRoot.enabled && themeGlow.normalizeState(switchRoot.glowState) !== "bypass"
                       ? "#A8B3BF"
                       : "#F0F5FA"
                elide: Text.ElideRight
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
        }
    }

    // Layers 1..3: Recessed bezel -> smoked glass -> center radial backlight -> 1px border & highlight
    background: Item {
        Rectangle {
            anchors.fill: parent
            anchors.margins: -1
            radius: switchRoot.cornerRadius + 1
            color: "#040608"
        }

        BacklitGlowLayer {
            anchors.fill: parent
            z: 0
            glowState: switchRoot.glowState
            isEmphasized: switchRoot.isEmphasized || switchRoot.down
            cornerRadius: switchRoot.cornerRadius
            densityScale: themeGlow.switchWindowScale
            showSmokedBase: true
            showBorder: true
        }
    }
}
