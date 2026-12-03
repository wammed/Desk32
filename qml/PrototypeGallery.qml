import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Desk32.Core
import "components"

ApplicationWindow {
    id: protoWin
    visible: true
    visibility: (SettingsManager.fullscreenOnStartup && Qt.application.arguments.indexOf("--screenshot") < 0)
                ? Window.FullScreen : Window.Windowed
    width: 2560
    height: 1440
    title: qsTr("Desk32 — Gate G2 Material & Control Prototype (WQHD)")
    color: "#090b0e"

    ThemeGlow { id: themeGlow }

    property string previewGlowState: "on"
    property bool previewEmphasized: false

    Shortcut {
        sequence: "F11"
        onActivated: protoWin.visibility = (protoWin.visibility === Window.FullScreen)
                                            ? Window.Windowed : Window.FullScreen
    }

    Shortcut {
        sequence: "Escape"
        onActivated: Qt.quit()
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 28
        spacing: 20

        // Prototype Header
        BrushedMetalPanel {
            Layout.fillWidth: true
            Layout.preferredHeight: 68
            baseTint: "#0e1116"
            borderColor: "#232a34"
            showScrews: true

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 28
                anchors.rightMargin: 28
                spacing: 16

                Label {
                    text: qsTr("DESK32 // GATE G2 HARDWARE TEXTURE PROTOTYPE (WQHD 2560×1440)")
                    font.family: "Monospace"
                    font.pixelSize: 15
                    font.bold: true
                    color: "#00E5FF"
                }

                Item { Layout.fillWidth: true }

                Label {
                    text: qsTr("Drag: Adjust | Shift+Drag/Wheel: Fine | Double-Click: Reset | F11: Fullscreen | Esc: Quit")
                    font.pixelSize: 12
                    color: "#9AA7B5"
                }
            }
        }

        // Main Prototype Comparison Bench (1:1 WQHD scale)
        RowLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 24

            // LEFT: 1 GEQ Fader Prototype (Slot + Cap + Ticks + LED + Real Text Readout)
            BrushedMetalPanel {
                Layout.fillWidth: true
                Layout.fillHeight: true
                baseTint: "#0e1116"
                borderColor: "#232a34"
                showScrews: true

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 28
                    spacing: 16

                    Label {
                        text: qsTr("PROTOTYPE 1 // 32-GEQ FADER UNIT (1:1 WQHD CONSOLE SCALE)")
                        font.family: "Monospace"
                        font.pixelSize: 13
                        font.bold: true
                        color: "#D0DAE4"
                    }

                    Label {
                        text: qsTr("Bitmap metallic cap + recessed slot + vector ticks + amber LED + live text readout")
                        font.pixelSize: 11
                        color: "#808D9B"
                    }

                    Item { Layout.fillHeight: true }

                    RowLayout {
                        Layout.alignment: Qt.AlignHCenter
                        spacing: 48

                        // 1:1 Console Height Fader (~360px high, matching bottom 450px GEQ panel)
                        BrushedMetalPanel {
                            Layout.preferredWidth: 112
                            Layout.preferredHeight: 380
                            baseTint: "#0a0c10"
                            borderColor: "#1d232c"

                            ConsoleFader {
                                id: protoGeqFader
                                anchors.centerIn: parent
                                width: 64
                                height: 356
                                labelText: "1k"
                                value: 3.5
                                bandEnabled: protoWin.previewGlowState === "on"
                                glowState: protoWin.previewGlowState
                                isEmphasized: isDragging || protoWin.previewEmphasized
                            }
                        }

                        // Side-by-side 3-state comparison (ON / OFF / BYPASS)
                        BrushedMetalPanel {
                            Layout.preferredWidth: 268
                            Layout.preferredHeight: 380
                            baseTint: "#0a0c10"
                            borderColor: "#1d232c"

                            RowLayout {
                                anchors.fill: parent
                                anchors.margins: 12
                                spacing: 10

                                ConsoleFader {
                                    Layout.fillWidth: true; Layout.fillHeight: true
                                    labelText: "ON"
                                    value: 4.0
                                    bandEnabled: true
                                    glowState: "on"
                                }
                                ConsoleFader {
                                    Layout.fillWidth: true; Layout.fillHeight: true
                                    labelText: "OFF"
                                    value: 0.0
                                    bandEnabled: false
                                    glowState: "off"
                                }
                                ConsoleFader {
                                    Layout.fillWidth: true; Layout.fillHeight: true
                                    labelText: "BYP"
                                    value: -3.0
                                    bandEnabled: true
                                    glowState: "bypass"
                                }
                            }
                        }

                        // Live numeric & interaction readout card + Switch Prototype (§3.3)
                        ColumnLayout {
                            spacing: 12
                            Label {
                                text: qsTr("PROTOTYPE 3 // BACKLIT SWITCHES (ON / OFF / BYPASS)")
                                font.family: "Monospace"
                                font.pixelSize: 11
                                font.bold: true
                                color: "#D0DAE4"
                            }

                            RowLayout {
                                spacing: 8
                                ConsoleSwitch {
                                    text: qsTr("ON (CYAN)")
                                    implicitWidth: 104
                                    glowState: "on"
                                    isEmphasized: protoWin.previewGlowState === "on"
                                    onClicked: protoWin.previewGlowState = "on"
                                }
                                ConsoleSwitch {
                                    text: qsTr("OFF (ORANGE)")
                                    implicitWidth: 118
                                    glowState: "off"
                                    isEmphasized: protoWin.previewGlowState === "off"
                                    onClicked: protoWin.previewGlowState = "off"
                                }
                                ConsoleSwitch {
                                    text: qsTr("BYPASS (RED)")
                                    implicitWidth: 118
                                    glowState: "bypass"
                                    isEmphasized: protoWin.previewGlowState === "bypass"
                                    onClicked: protoWin.previewGlowState = "bypass"
                                }
                            }

                            Label {
                                text: qsTr("Fader State: %1  |  Gain: %2 dB  |  Glow: %3")
                                      .arg(protoGeqFader.labelText)
                                      .arg((protoGeqFader.value > 0 ? "+" : "") + protoGeqFader.value.toFixed(2))
                                      .arg(protoGeqFader.glowState.toUpperCase())
                                font.family: "Monospace"
                                font.pixelSize: 12
                                color: themeGlow.coreColor(protoGeqFader.glowState)
                            }
                            RowLayout {
                                spacing: 8
                                ConsoleSwitch {
                                    text: qsTr("Reset 0.0 dB")
                                    implicitWidth: 120
                                    showLed: false
                                    glowState: protoWin.previewGlowState
                                    onClicked: protoGeqFader.value = 0.0
                                }
                                ConsoleSwitch {
                                    text: protoWin.previewEmphasized ? qsTr("EMPHASIS: ON") : qsTr("EMPHASIS: OFF")
                                    implicitWidth: 130
                                    glowState: protoWin.previewGlowState
                                    isEmphasized: protoWin.previewEmphasized
                                    onClicked: protoWin.previewEmphasized = !protoWin.previewEmphasized
                                }
                            }
                        }
                    }

                    Item { Layout.fillHeight: true }
                }
            }

            // RIGHT: 1 PEQ Large Inspector Knob Prototype (Cyan & Champagne Gold)
            BrushedMetalPanel {
                Layout.fillWidth: true
                Layout.fillHeight: true
                baseTint: "#0e1116"
                borderColor: "#232a34"
                accentColor: "#4000E5FF"
                showScrews: true

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 28
                    spacing: 16

                    Label {
                        text: qsTr("PROTOTYPE 2 // PEQ INSPECTOR LARGE KNOB (1:1 WQHD SCALE)")
                        font.family: "Monospace"
                        font.pixelSize: 13
                        font.bold: true
                        color: "#D0DAE4"
                    }

                    Label {
                        text: qsTr("Fixed-light brushed aluminum cap + rotating engraved notch + dynamic Scene Graph arc + real text readout")
                        font.pixelSize: 11
                        color: "#808D9B"
                    }

                    Item { Layout.fillHeight: true }

                    RowLayout {
                        Layout.alignment: Qt.AlignHCenter
                        spacing: 36

                        // ON (Cyan) Frequency Knob
                        ConsoleKnob {
                            id: protoFreqKnob
                            labelText: "FREQUENCY (ON)"
                            value: 1240.0
                            minValue: 20.0
                            maxValue: 20000.0
                            defaultValue: 1000.0
                            logarithmic: true
                            bipolar: false
                            unitSuffix: " Hz"
                            decimals: 1
                            arcColor: "#00E5FF"
                            knobDiameter: 128
                            glowState: "on"
                            isEmphasized: isDragging || protoWin.previewEmphasized
                        }

                        // OFF (Orange Standby) Gain Knob
                        ConsoleKnob {
                            id: protoGainKnob
                            labelText: "GAIN (OFF)"
                            value: -4.5
                            minValue: -18.0
                            maxValue: 18.0
                            defaultValue: 0.0
                            logarithmic: false
                            bipolar: true
                            bipolarOrigin: 0.0
                            unitSuffix: " dB"
                            decimals: 1
                            arcColor: "#E5B96B"
                            knobDiameter: 128
                            glowState: "off"
                            isEmphasized: isDragging || protoWin.previewEmphasized
                        }

                        // BYPASS (Red) Q Knob
                        ConsoleKnob {
                            id: protoBypassKnob
                            labelText: "Q (BYPASS)"
                            value: 2.40
                            minValue: 0.1
                            maxValue: 18.0
                            defaultValue: 1.0
                            logarithmic: true
                            bipolar: false
                            unitSuffix: ""
                            decimals: 2
                            arcColor: "#00E5FF"
                            knobDiameter: 128
                            glowState: "bypass"
                            isEmphasized: isDragging || protoWin.previewEmphasized
                        }
                    }

                    Item { Layout.fillHeight: true }
                }
            }
        }
    }
}
