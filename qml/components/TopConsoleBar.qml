import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Desk32.Core

BrushedMetalPanel {
    id: topBarRoot

    property string currentView: "console"
    signal viewSelected(string viewId)

    implicitHeight: 56
    Layout.fillWidth: true
    baseTint: "#13171d"
    borderColor: "#2c3440"
    topHighlightColor: "#28ffffff"
    cornerRadius: 0
    dropShadowEnabled: false
    brushedOpacity: 0.32
    surfaceShaderEnabled: true
    surfaceNoiseStrength: 0.030
    surfaceInnerShadowStrength: 0.25

    // Full-width bottom cast shadow onto chassis below top bar
    Rectangle {
        anchors.top: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        height: 7
        z: 10
        gradient: Gradient {
            GradientStop { position: 0.0; color: "#78000000" }
            GradientStop { position: 1.0; color: "transparent" }
        }
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: 22
        anchors.rightMargin: 18
        spacing: 16

        // Left: Desk32 Hardware Brand Wordmark with subtle warm/cyan wave bar
        Column {
            Layout.alignment: Qt.AlignVCenter
            spacing: 1

            Row {
                spacing: 0
                Label {
                    text: "Desk"
                    font.pixelSize: 27
                    font.bold: true
                    color: "#F3F6FA"
                    style: Text.Raised
                    styleColor: "#bb000000"
                }
                Label {
                    text: "32"
                    font.pixelSize: 27
                    font.bold: true
                    color: "#E8BA6B"
                    style: Text.Raised
                    styleColor: "#bb000000"
                }
            }

            Rectangle {
                width: 96
                height: 2
                radius: 1
                gradient: Gradient {
                    orientation: Gradient.Horizontal
                    GradientStop { position: 0.0; color: "#00E5FF" }
                    GradientStop { position: 0.6; color: "#E8BA6B" }
                    GradientStop { position: 1.0; color: "transparent" }
                }
            }
        }

        Item { Layout.fillWidth: true }

        // Center: Flush Segmented 4-Tab Bar matching mockups
        Rectangle {
            Layout.alignment: Qt.AlignVCenter
            implicitWidth: tabRow.implicitWidth + 4
            implicitHeight: 38
            radius: 4
            color: "#090c10"
            border.color: "#363f4d"
            border.width: 1

            RowLayout {
                id: tabRow
                anchors.fill: parent
                anchors.margins: 2
                spacing: 2

                Repeater {
                    model: [
                        { id: "console", label: qsTr("Console") },
                        { id: "workspace", label: qsTr("Workspace") },
                        { id: "log", label: qsTr("Log") },
                        { id: "settings", label: qsTr("Settings") }
                    ]

                    ConsoleButton {
                        text: modelData.label
                        implicitWidth: 132
                        implicitHeight: 34
                        fontSize: 13
                        cornerRadius: 3
                        highlighted: topBarRoot.currentView === modelData.id
                        activeTopColor: "#28333f"
                        activeBottomColor: "#142029"
                        normalTopColor: "#242a34"
                        normalBottomColor: "#161a21"
                        onClicked: topBarRoot.viewSelected(modelData.id)
                    }
                }
            }
        }

        Item { Layout.fillWidth: true }

        // Right: Workspace Badge + 2-Line Hardware Stream Readout Box (matching mockup corner box)
        RowLayout {
            Layout.alignment: Qt.AlignVCenter
            spacing: 8

            Rectangle {
                implicitWidth: wsBadgeLbl.implicitWidth + 14
                Layout.preferredHeight: 36
                height: 36
                radius: 4
                color: WorkspaceManager.hasOpenWorkspace ? "#0d2419" : "#12161c"
                border.color: WorkspaceManager.hasOpenWorkspace ? "#2d7850" : "#2f3744"
                Label {
                    id: wsBadgeLbl
                    anchors.centerIn: parent
                    text: WorkspaceManager.hasOpenWorkspace ? qsTr("WS: OPEN") : qsTr("WS: READ-ONLY")
                    font.family: "Monospace"
                    font.pixelSize: 10
                    font.bold: true
                    color: WorkspaceManager.hasOpenWorkspace ? "#00E676" : "#9AA7B5"
                }
            }

            Rectangle {
                implicitWidth: Math.max(158, backendLbl.implicitWidth + 24)
                Layout.preferredHeight: 38
                height: 38
                radius: 4
                color: "#080b0f"
                border.color: "#323b48"
                border.width: 1

                Column {
                    anchors.centerIn: parent
                    spacing: 1
                    Label {
                        id: backendLbl
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: (EngineController.audioBackend || "PipeWire") + " "
                              + (Math.round(EngineController.graphSampleRate / 100) / 10) + "kHz"
                        font.pixelSize: 12
                        font.bold: true
                        color: "#4CD6F0"
                    }
                    Label {
                        anchors.horizontalCenter: parent.horizontalCenter
                        text: "64 bit float"
                        font.pixelSize: 10
                        color: "#A3B0BE"
                    }
                }
            }
        }

        // Physical separation (16px spacing via RowLayout + 1px vertical separator + 16px spacing)
        Rectangle {
            Layout.alignment: Qt.AlignVCenter
            Layout.preferredWidth: 1
            Layout.preferredHeight: 28
            width: 1
            height: 28
            color: "#323b48"
        }

        // Rightmost: Safe Exit Switch (Spec §1.1–§1.2)
        Button {
            id: safeExitButton
            objectName: "safeExitButton"
            Layout.alignment: Qt.AlignVCenter

            readonly property bool isShuttingDown: ShutdownController.shuttingDown
            readonly property bool isWaitingAtomic: ShutdownController.waitingForAtomic
            readonly property bool isCrimsonLit: enabled && (hovered || down)

            enabled: !isShuttingDown && !isWaitingAtomic
            implicitWidth: Math.max(82, exitContentRow.implicitWidth + 22)
            implicitHeight: 38
            leftPadding: 10
            rightPadding: 10
            topPadding: 3
            bottomPadding: 5

            onClicked: ShutdownController.requestShutdown("ui_button")

            ConsoleToolTip {
                visible: safeExitButton.hovered
                text: qsTr("Safely exit application (Ctrl+Q)")
            }

            contentItem: Item {
                implicitWidth: exitContentRow.implicitWidth
                implicitHeight: exitContentRow.implicitHeight

                RowLayout {
                    id: exitContentRow
                    anchors.centerIn: parent
                    anchors.verticalCenterOffset: safeExitButton.down ? 1 : -1
                    spacing: 6

                    // Vector IEC 5009 Power Symbol (⏻) — avoids font glyph issues
                    Canvas {
                        id: powerIconCanvas
                        Layout.alignment: Qt.AlignVCenter
                        Layout.preferredWidth: 14
                        Layout.preferredHeight: 14
                        width: 14
                        height: 14

                        readonly property color strokeColor: !safeExitButton.enabled
                                                             ? "#7E8B99"
                                                             : (safeExitButton.isCrimsonLit ? "#FF4D5A" : "#C99B52")
                        onStrokeColorChanged: requestPaint()
                        onPaint: {
                            var ctx = getContext("2d")
                            ctx.reset()
                            ctx.strokeStyle = strokeColor
                            ctx.lineWidth = 1.75
                            ctx.lineCap = "round"

                            var cx = width * 0.5
                            var cy = height * 0.54
                            var r = 4.6
                            ctx.beginPath()
                            ctx.arc(cx, cy, r, -Math.PI * 0.30, Math.PI * 1.30, false)
                            ctx.stroke()

                            ctx.beginPath()
                            ctx.moveTo(cx, cy - r - 1.4)
                            ctx.lineTo(cx, cy - 0.5)
                            ctx.stroke()
                        }
                    }

                    Label {
                        id: exitLabel
                        Layout.alignment: Qt.AlignVCenter
                        text: safeExitButton.isShuttingDown
                              ? qsTr("Shutting down...")
                              : (safeExitButton.isWaitingAtomic ? qsTr("Waiting...") : qsTr("EXIT"))
                        font.family: "Monospace"
                        font.pixelSize: 12
                        font.bold: true
                        color: !safeExitButton.enabled
                               ? "#9AA7B5"
                               : (safeExitButton.isCrimsonLit ? "#FECACA" : "#E6EDF5")
                    }
                }
            }

            background: Item {
                // Cast shadow
                Rectangle {
                    anchors.fill: parent
                    anchors.leftMargin: -1
                    anchors.rightMargin: -1
                    anchors.topMargin: 1
                    anchors.bottomMargin: safeExitButton.down ? -1 : -3
                    radius: 6
                    color: "#52000000"
                }

                // Subdued amber glow on Idle; bright crimson glow on Hover/Press
                Image {
                    visible: safeExitButton.enabled
                    anchors.fill: parent
                    anchors.margins: -3
                    source: safeExitButton.isCrimsonLit
                            ? "qrc:/Desk32/resources/ui/glow_radial_red.png"
                            : "qrc:/Desk32/resources/ui/glow_radial_amber.png"
                    smooth: true
                    mipmap: true
                    opacity: safeExitButton.isCrimsonLit ? 0.62 : 0.10
                }

                // Recessed socket well
                Rectangle {
                    anchors.fill: parent
                    radius: 5
                    color: "#07090C"
                    border.color: safeExitButton.isCrimsonLit ? "#EF4444" : "#2D3440"
                    border.width: safeExitButton.isCrimsonLit ? 1.5 : 1
                }

                // 3D Extruded Bottom Chamfer Lip
                Rectangle {
                    anchors.fill: parent
                    anchors.margins: 1
                    radius: 4
                    color: "#0A0D12"
                }

                // Sculpted Dark Gunmetal Keycap Face
                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.bottom: parent.bottom
                    anchors.leftMargin: 1.5
                    anchors.rightMargin: 1.5
                    anchors.topMargin: safeExitButton.down ? 2.5 : 1.5
                    anchors.bottomMargin: safeExitButton.down ? 1.5 : 3.5
                    radius: 4
                    border.color: !safeExitButton.enabled
                                  ? "#28303B"
                                  : (safeExitButton.isCrimsonLit ? "#EF4444" : "#444F5E")
                    border.width: 1

                    gradient: Gradient {
                        GradientStop {
                            position: 0.0
                            color: !safeExitButton.enabled
                                   ? "#222730"
                                   : (safeExitButton.down
                                      ? "#220D10"
                                      : (safeExitButton.hovered ? "#3E1A1F" : "#2B323D"))
                        }
                        GradientStop {
                            position: 0.5
                            color: !safeExitButton.enabled
                                   ? "#1A1E25"
                                   : (safeExitButton.down
                                      ? "#1B090C"
                                      : (safeExitButton.hovered ? "#2B1216" : "#1E242D"))
                        }
                        GradientStop {
                            position: 1.0
                            color: !safeExitButton.enabled
                                   ? "#14181E"
                                   : (safeExitButton.down
                                      ? "#140709"
                                      : (safeExitButton.hovered ? "#1D0B0E" : "#14181F"))
                        }
                    }
                }
            }
        }
    }
}
