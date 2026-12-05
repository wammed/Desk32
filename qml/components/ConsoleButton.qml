import QtQuick
import QtQuick.Controls

Button {
    id: btnRoot

    // Color & Hardware Finish Overrides
    property color accentColor: "#00E5FF"
    property color activeTopColor: "#244D5E"
    property color activeBottomColor: "#0E222C"
    property color normalTopColor: "#3A4250"
    property color normalBottomColor: "#191E26"
    // Backward-compatible aliases so existing callers still work cleanly
    property color activeBgColor: activeBottomColor
    property color normalBgColor: normalBottomColor
    property color hoverBgColor: "#465061"
    property color borderColor: "#080A0D"
    property color outerFrameColor: "#424C5B"

    // Visual Style Options
    property bool anodizedFill: false   // Solid anodized keycaps (Gold RENDER, Red GLOBAL BYPASS, Transport keys)
    property color anodizedTop: "#4E5766"
    property color anodizedBottom: "#232832"
    property color anodizedText: "#F4F7FA"
    property bool showLed: false
    property color ledColor: "#00E676"
    property string toolTipText: ""
    property int fontSize: 11
    property bool monospace: false
    property int cornerRadius: 5
    property string glowState: isActiveState ? "on" : "off"   // "on" | "off" | "bypass"
    property bool isEmphasized: down
    property bool glowEnabled: true

    ThemeGlow { id: themeGlow }

    implicitHeight: 30
    implicitWidth: Math.max(44, Math.ceil(contentLabel.implicitWidth) + Math.max(16, leftPadding + rightPadding + 4) + (showLed ? 10 : 0))
    leftPadding: 7
    rightPadding: 7
    topPadding: 3
    bottomPadding: 5

    readonly property bool isActiveState: highlighted || checked

    ConsoleToolTip {
        visible: btnRoot.hovered && (btnRoot.toolTipText.length > 0 || contentLabel.truncated)
        text: btnRoot.toolTipText.length > 0 ? btnRoot.toolTipText : btnRoot.text
    }

    contentItem: Item {
        implicitWidth: contentLabel.implicitWidth + (btnRoot.showLed ? 13 : 0)
        implicitHeight: contentLabel.implicitHeight

        Row {
            anchors.centerIn: parent
            anchors.verticalCenterOffset: btnRoot.down ? 1 : -1
            spacing: 5
            width: Math.min(implicitWidth, parent.width)

            Rectangle {
                visible: btnRoot.showLed
                anchors.verticalCenter: parent.verticalCenter
                width: 7
                height: 7
                radius: 3.5
                color: btnRoot.isActiveState ? btnRoot.ledColor : "#363E4A"
                border.color: btnRoot.isActiveState ? "#CCffffff" : "#15191F"
                border.width: 1

                // Soft outer LED halo when active
                Rectangle {
                    visible: btnRoot.isActiveState
                    anchors.centerIn: parent
                    width: 15
                    height: 15
                    radius: 7.5
                    z: -1
                    color: Qt.rgba(btnRoot.ledColor.r, btnRoot.ledColor.g, btnRoot.ledColor.b, 0.28)
                }
            }

            Label {
                id: contentLabel
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(implicitWidth, btnRoot.availableWidth - (btnRoot.showLed ? 12 : 0))
                text: btnRoot.text
                font.family: btnRoot.monospace ? "Monospace" : Qt.application.font.family
                font.pixelSize: btnRoot.fontSize
                font.bold: btnRoot.isActiveState || btnRoot.anodizedFill || btnRoot.font.bold
                color: !btnRoot.enabled
                       ? (btnRoot.glowState === "bypass" ? "#FCA5A5" : "#A0ACB8")
                       : (btnRoot.anodizedFill
                          ? btnRoot.anodizedText
                          : (btnRoot.glowState === "bypass"
                             ? "#FECACA"
                             : (btnRoot.isActiveState ? btnRoot.accentColor : "#E8EFF6")))
                elide: Text.ElideRight
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
        }
    }

    background: Item {
        // 0. Subtle cast shadow below button bezel
        Rectangle {
            anchors.fill: parent
            anchors.leftMargin: -1
            anchors.rightMargin: -1
            anchors.topMargin: 1
            anchors.bottomMargin: btnRoot.down ? -1 : -3
            radius: btnRoot.cornerRadius + 1
            color: "#52000000"
        }

        // 0b. Subtle always-on radial backlight leaking from recessed socket bezel
        Image {
            visible: btnRoot.glowEnabled
            anchors.fill: parent
            anchors.margins: -3
            source: themeGlow.radialGlowSource(btnRoot.glowState)
            smooth: true
            mipmap: true
            opacity: themeGlow.resolvedOpacity(btnRoot.glowState, btnRoot.isEmphasized || btnRoot.down, btnRoot.anodizedFill ? 0.65 : 0.90)
        }

        // 1. Recessed Socket Well & Drop Shadow underneath physical keycap
        Rectangle {
            anchors.fill: parent
            radius: btnRoot.cornerRadius
            color: themeGlow.smokedGlassColor
            border.color: btnRoot.glowEnabled
                          ? themeGlow.borderAccentColor(btnRoot.glowState, btnRoot.isEmphasized || btnRoot.down)
                          : (btnRoot.isActiveState ? btnRoot.accentColor : "#2A313C")
            border.width: (btnRoot.isActiveState || btnRoot.glowState === "bypass") ? 1.5 : 1
        }

        // 2. Keycap 3D Extruded Bottom Chamfer Lip (visible height when unpressed)
        Rectangle {
            anchors.fill: parent
            anchors.margins: 1
            radius: Math.max(2, btnRoot.cornerRadius - 1)
            color: "#0A0D12"
        }

        // 3. Raised Sculpted Keycap Top Face (shifts down 1px when pressed)
        Rectangle {
            id: keycapFace
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            anchors.leftMargin: 1.5
            anchors.rightMargin: 1.5
            anchors.topMargin: btnRoot.down ? 2.5 : 1.5
            anchors.bottomMargin: btnRoot.down ? 1.5 : 3.5
            radius: Math.max(2, btnRoot.cornerRadius - 1)
            border.color: !btnRoot.enabled
                          ? (btnRoot.glowEnabled && btnRoot.glowState === "bypass" ? "#66282E" : "#28303B")
                          : (btnRoot.anodizedFill
                             ? "#30ffffff"
                             : (btnRoot.glowEnabled && btnRoot.glowState === "bypass"
                                ? Qt.rgba(themeGlow.bypassCoreColor.r, themeGlow.bypassCoreColor.g, themeGlow.bypassCoreColor.b, 0.72)
                                : (btnRoot.isActiveState ? Qt.rgba(btnRoot.accentColor.r, btnRoot.accentColor.g, btnRoot.accentColor.b, 0.55) : "#485464")))
            border.width: 1

            readonly property color resolvedActiveTop: (btnRoot.glowEnabled && btnRoot.glowState === "bypass") ? "#3B191D" : btnRoot.activeTopColor
            readonly property color resolvedActiveBottom: (btnRoot.glowEnabled && btnRoot.glowState === "bypass") ? "#1D0B0E" : btnRoot.activeBottomColor

            gradient: Gradient {
                GradientStop {
                    position: 0.0
                    color: !btnRoot.enabled
                           ? "#252B33"
                           : (btnRoot.down
                              ? "#12161C"
                              : (btnRoot.anodizedFill
                                 ? (btnRoot.hovered ? Qt.lighter(btnRoot.anodizedTop, 1.10) : btnRoot.anodizedTop)
                                 : (btnRoot.isActiveState
                                    ? keycapFace.resolvedActiveTop
                                    : (btnRoot.hovered ? btnRoot.hoverBgColor : btnRoot.normalTopColor))))
                }
                GradientStop {
                    position: 0.22
                    color: !btnRoot.enabled
                           ? "#1E232B"
                           : (btnRoot.down
                              ? "#171C23"
                              : (btnRoot.anodizedFill
                                 ? Qt.darker(btnRoot.anodizedTop, 1.08)
                                 : (btnRoot.isActiveState
                                    ? Qt.darker(keycapFace.resolvedActiveTop, 1.12)
                                    : (btnRoot.hovered ? "#38414E" : "#2D3440"))))
                }
                GradientStop {
                    position: 0.84
                    color: !btnRoot.enabled
                           ? "#161A20"
                           : (btnRoot.down
                              ? "#1E242D"
                              : (btnRoot.anodizedFill
                                 ? btnRoot.anodizedBottom
                                 : (btnRoot.isActiveState
                                    ? keycapFace.resolvedActiveBottom
                                    : btnRoot.normalBottomColor)))
                }
                GradientStop {
                    position: 1.0
                    color: !btnRoot.enabled
                           ? "#101318"
                           : (btnRoot.down
                              ? "#252C36"
                              : (btnRoot.anodizedFill
                                 ? Qt.darker(btnRoot.anodizedBottom, 1.28)
                                 : "#0F1318"))
                }
            }

            // Subtle center-origin smoked-glass backlight behind non-anodized keycap face
            Image {
                visible: btnRoot.glowEnabled && !btnRoot.anodizedFill
                anchors.fill: parent
                source: themeGlow.radialGlowSource(btnRoot.glowState)
                smooth: true
                mipmap: true
                opacity: themeGlow.resolvedOpacity(btnRoot.glowState, btnRoot.isEmphasized || btnRoot.down, 0.55)
            }

            // Crisp overhead catchlight along upper bevel edge
            Rectangle {
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.topMargin: 1
                anchors.leftMargin: 3
                anchors.rightMargin: 3
                height: 1.5
                radius: 0.5
                color: btnRoot.down
                       ? "#20000000"
                       : (!btnRoot.enabled ? "#16ffffff" : (btnRoot.anodizedFill ? "#60ffffff" : "#44ffffff"))
            }

            // Subtle left & right chamfer catchlights for physical keycap mass
            Rectangle {
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.left: parent.left
                anchors.topMargin: 2
                anchors.bottomMargin: 2
                anchors.leftMargin: 1
                width: 1
                color: btnRoot.enabled ? "#1Effffff" : "#0Affffff"
            }
            Rectangle {
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.right: parent.right
                anchors.topMargin: 2
                anchors.bottomMargin: 2
                anchors.rightMargin: 1
                width: 1
                color: "#38000000"
            }
        }
    }
}
