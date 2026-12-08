import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Desk32.Core

BrushedMetalPanel {
    id: cardRoot

    property string deckId: "A"
    property var deckState: EngineController.getDeckState(deckId)

    ThemeGlow { id: themeGlow }

    signal loadFileRequested(string deckId)
    signal startFolderRequested(string deckId)

    readonly property bool isActive: EngineController.activeDeckId === deckId
    readonly property bool hasTrack: !!(deckState && deckState.path && deckState.path.length > 0)
    readonly property bool isPlaying: !!(deckState && deckState.state === 1)
    readonly property bool isPaused: !!(deckState && deckState.state === 2)
    readonly property bool isLocked: !!(deckState && deckState.isLocked)
    readonly property bool isErrorStopped: !!(deckState && deckState.hasError)
    readonly property bool folderActive: !!(deckState && deckState.folderActive)
    readonly property string folderDisplayName: {
        var fp = (deckState && deckState.folderPath) ? deckState.folderPath : ""
        if (!fp || fp.length === 0) return ""
        var parts = fp.replace(/\/+$/, "").split("/")
        return parts.length > 0 ? parts[parts.length - 1] : fp
    }
    readonly property int trackOrigin: (deckState && deckState.trackOrigin !== undefined) ? deckState.trackOrigin : 0
    property string endedSessionReason: ""
    property string endedFolderPath: ""
    property int endedTrackIndex: 0
    property int endedTotalTracks: 0
    property bool activeDeckFolderActive: false
    property real sessionEndFlashOpacity: 0.0
    property color sessionEndFlashColor: "#FF5252"

    readonly property bool endedSessionActive: !folderActive && endedSessionReason.length > 0
    function updateActiveDeckFolderActive() {
        var actId = EngineController.activeDeckId
        if (!actId || actId.length === 0) {
            activeDeckFolderActive = false
            return
        }
        var actSt = EngineController.getDeckState(actId)
        activeDeckFolderActive = !!(actSt && actSt.folderActive)
    }
    readonly property string endedPositionDisplay: {
        var y = endedTotalTracks > 0 ? endedTotalTracks : 0
        var x = (endedTotalTracks > 0 && endedTrackIndex >= 0) ? (endedTrackIndex + 1) : 0
        return x + "/" + y
    }
    readonly property string endedBannerText: {
        var _lang = LanguageManager.currentLanguage
        if (endedSessionReason === "end_of_folder") return qsTr("COMPLETE (END OF FOLDER) · %1").arg(endedPositionDisplay)
        if (endedSessionReason === "user_stop") return qsTr("ENDED (STOP) · %1").arg(endedPositionDisplay)
        if (endedSessionReason === "comparative_switch") return qsTr("CANCELLED (COMPARE) · %1").arg(endedPositionDisplay)
        if (endedSessionReason === "track_replaced") return qsTr("DISCARDED (TRACK REPLACED) · %1").arg(endedPositionDisplay)
        if (endedSessionReason === "deck_locked") return qsTr("DISCARDED (DECK LOCKED) · %1").arg(endedPositionDisplay)
        if (endedSessionReason === "track_closed") return qsTr("DISCARDED (TRACK CLOSED) · %1").arg(endedPositionDisplay)
        if (endedSessionReason === "decode_error"
                || endedSessionReason === "open_initial_failed"
                || endedSessionReason === "open_track_failed"
                || endedSessionReason === "read_ahead_failed") {
            return qsTr("ABORTED (ERROR) · %1").arg(endedPositionDisplay)
        }
        return qsTr("ENDED · %1").arg(endedPositionDisplay)
    }
    readonly property string endedPillText: {
        var _lang = LanguageManager.currentLanguage
        if (endedSessionReason === "end_of_folder") return qsTr("COMPLETE")
        if (endedSessionReason === "user_stop") return qsTr("ENDED")
        if (endedSessionReason === "comparative_switch") return qsTr("CANCELLED")
        if (endedSessionReason === "track_replaced"
                || endedSessionReason === "deck_locked"
                || endedSessionReason === "track_closed") {
            return qsTr("DISCARDED")
        }
        if (endedSessionReason === "decode_error"
                || endedSessionReason === "open_initial_failed"
                || endedSessionReason === "open_track_failed"
                || endedSessionReason === "read_ahead_failed") {
            return qsTr("ABORTED")
        }
        return qsTr("ENDED")
    }
    readonly property var activeFolderStyle: isPlaying
        ? { bg: "#211A33", border: "#D8B4FE", dot: "#D8B4FE", text: "#F5F3FF", folderName: "#EDE9FE" }
        : { bg: "#241908", border: "#F5B841", dot: "#F5B841", text: "#FFD573", folderName: "#F0D699" }
    readonly property var endedStyle: {
        if (endedSessionReason === "end_of_folder") {
            return { bg: "#092418", border: "#00E676", dot: "#00E676", text: "#86EFAC" }
        }
        return { bg: "#2B1216", border: "#EF4444", dot: "#FF5252", text: "#FECACA" }
    }
    function clearEndedSessionState() {
        endedSessionReason = ""
        endedFolderPath = ""
        endedTrackIndex = 0
        endedTotalTracks = 0
        endedSessionTimer.stop()
    }
    readonly property bool canCopyToWorkspace: WorkspaceManager.hasOpenWorkspace
                                               && hasTrack
                                               && !!(deckState && deckState.canCopyToWorkspace !== false)
                                               && !isPathInOpenWs()

    function isPathInOpenWs() {
        if (!WorkspaceManager.hasOpenWorkspace || !hasTrack) return false
        var wsRoot = WorkspaceManager.openWorkspacePath
        if (!wsRoot || wsRoot.length === 0) return false
        return deckState.path.indexOf(wsRoot + "/") === 0
    }

    function refreshState() {
        deckState = EngineController.getDeckState(deckId)
        syncSeekSlider()
    }

    function syncSeekSlider() {
        if (typeof deckSeekSlider === "undefined" || deckSeekSlider.pressed) return
        var pos = (deckState && deckState.playhead !== undefined) ? deckState.playhead : 0
        deckSeekSlider.value = pos
    }

    Component.onCompleted: {
        syncSeekSlider()
        updateActiveDeckFolderActive()
    }

    function formatMsTime(frames, sampleRate) {
        var sr = (sampleRate && sampleRate > 0) ? sampleRate : 48000.0
        var totalSec = Math.max(0.0, frames / sr)
        var mins = Math.floor(totalSec / 60)
        var secs = Math.floor(totalSec % 60)
        var ms = Math.floor((totalSec - Math.floor(totalSec)) * 1000)
        return (mins < 10 ? "0" : "") + mins + ":"
             + (secs < 10 ? "0" : "") + secs + "."
             + (ms < 100 ? (ms < 10 ? "00" : "0") : "") + ms
    }

    function statusLabelText() {
        var _lang = LanguageManager.currentLanguage
        if (isErrorStopped) return qsTr("ERR")
        if (isPlaying) return qsTr("PLAY")
        if (isPaused) return qsTr("PAUSE")
        if (hasTrack) return isActive ? qsTr("ROUTED") : qsTr("STBY")
        return qsTr("EMPTY")
    }

    function statusColor() {
        if (isErrorStopped) return "#FF5252"
        if (isPlaying) return "#00E676"
        if (isPaused) return "#F5B841"
        if (isActive) return "#00E5FF"
        return "#6D7B8A"
    }

    Layout.fillWidth: true
    Layout.fillHeight: true
    baseTint: isLocked
              ? (isActive ? "#1D1318" : "#181014")
              : (isActive ? "#172029" : "#12161c")
    borderColor: isLocked
                 ? "#EF4444"
                 : (isErrorStopped
                    ? "#FF5252"
                    : (folderActive
                       ? (isPlaying ? "#D8B4FE" : "#C88D22")
                       : (isActive ? "#2CD6F2" : "#2c3440")))
    accentColor: isLocked
                 ? "#D9FF4D5A"
                 : (isErrorStopped
                    ? "#40FF5252"
                    : (folderActive
                       ? (isPlaying ? "#99D8B4FE" : "#30F5B841")
                       : (isActive ? "#402CD6F2" : "transparent")))
    accentWidth: isLocked ? 2 : 1
    cornerRadius: 6
    brushedOpacity: 0.30
    shadowOpacity: isActive ? 0.90 : 0.65
    surfaceShaderEnabled: true
    surfaceNoiseStrength: 0.035
    surfaceInnerShadowStrength: 0.28

    // Strong crimson outer glow & frame highlight when Deck is locked (unified with Safe Exit crimson palette)
    Image {
        id: deckLockOuterGlow
        objectName: "deckLockOuterGlow"
        visible: cardRoot.isLocked
        z: -1
        anchors.fill: parent
        anchors.margins: -7
        source: "qrc:/Desk32/resources/ui/glow_radial_red.png"
        smooth: true
        mipmap: true
        opacity: 0.72
    }

    Rectangle {
        visible: cardRoot.isLocked
        z: -1
        anchors.fill: parent
        anchors.margins: -2
        radius: cardRoot.cornerRadius + 2
        color: "transparent"
        border.color: "#99EF4444"
        border.width: 2
    }

    Rectangle {
        id: deckLockFrameHighlight
        objectName: "deckLockFrameHighlight"
        visible: cardRoot.isLocked
        z: 2
        anchors.fill: parent
        radius: cardRoot.cornerRadius
        color: "transparent"
        border.color: "#FF4D5A"
        border.width: 2

        Rectangle {
            anchors.fill: parent
            anchors.margins: 2
            radius: Math.max(0, cardRoot.cornerRadius - 2)
            color: "transparent"
            border.color: "#66EF4444"
            border.width: 2
        }
    }

    // Transient border flash on Folder Session cancellation/discard/abort
    Rectangle {
        id: folderSessionEndFlashFrame
        objectName: "folderSessionEndFlashFrame"
        visible: cardRoot.sessionEndFlashOpacity > 0.005
        z: 3
        anchors.fill: parent
        radius: cardRoot.cornerRadius
        color: "transparent"
        border.color: cardRoot.sessionEndFlashColor
        border.width: 2
        opacity: cardRoot.sessionEndFlashOpacity

        Rectangle {
            anchors.fill: parent
            anchors.margins: 2
            radius: Math.max(0, cardRoot.cornerRadius - 2)
            color: "transparent"
            border.color: cardRoot.sessionEndFlashColor
            border.width: 2
        }
    }

    SequentialAnimation {
        id: folderSessionEndFlashAnim
        objectName: "folderSessionEndFlashAnim"
        PropertyAction {
            target: cardRoot
            property: "sessionEndFlashOpacity"
            value: 1.0
        }
        PauseAnimation {
            objectName: "folderSessionEndFlashHold"
            duration: 6000
        }
        NumberAnimation {
            objectName: "folderSessionEndFlashFade"
            target: cardRoot
            property: "sessionEndFlashOpacity"
            from: 1.0
            to: 0.0
            duration: 2000
            easing.type: Easing.OutQuad
        }
    }

    Connections {
        target: EngineController
        function onDeckStateChanged(id) {
            cardRoot.updateActiveDeckFolderActive()
            if (id === cardRoot.deckId || id === "" || id === "ALL") {
                cardRoot.refreshState()
                if (cardRoot.folderActive) {
                    cardRoot.clearEndedSessionState()
                    folderSessionEndFlashAnim.stop()
                    cardRoot.sessionEndFlashOpacity = 0.0
                }
            }
        }
        function onActiveDeckChanged() {
            cardRoot.updateActiveDeckFolderActive()
            cardRoot.refreshState()
        }
        function onDeckWaveformReady(id) {
            if (id === cardRoot.deckId || id === "" || id === "ALL") {
                cardRoot.refreshState()
            }
        }
        function onFolderSessionEnded(id, reason, folderPath, trackIndex, totalTracks) {
            if (id === cardRoot.deckId && reason !== "new_folder_session" && reason !== "app_shutdown") {
                cardRoot.endedSessionReason = reason
                cardRoot.endedFolderPath = folderPath || ""
                cardRoot.endedTrackIndex = trackIndex
                cardRoot.endedTotalTracks = totalTracks
                endedSessionTimer.restart()

                cardRoot.sessionEndFlashColor = (reason === "end_of_folder") ? "#00E676" : "#FF5252"
                folderSessionEndFlashAnim.restart()
            }
        }
    }

    Connections {
        target: WorkspaceManager
        function onWorkspaceStateChanged() { cardRoot.refreshState() }
        function onWorkspaceContentsChanged() { cardRoot.refreshState() }
    }

    Timer {
        id: endedSessionTimer
        interval: 8000
        repeat: false
        onTriggered: cardRoot.clearEndedSessionState()
    }

    Timer {
        interval: 60
        running: cardRoot.isPlaying
        repeat: true
        onTriggered: cardRoot.refreshState()
    }

    // Background click switches active deck
    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        z: 0
        onClicked: {
            if (EngineController.activeDeckId !== cardRoot.deckId) {
                EngineController.switchDeck(cardRoot.deckId, EngineController.switchingMode)
            }
        }
    }

    // Compact 3-Column Hardware Deck Card: Left Transport | Center OLED & Actions | Right LEVEL TRIM Knob
    RowLayout {
        anchors.fill: parent
        anchors.margins: 7
        spacing: 7
        z: 1

        // -----------------------------------------------------------------
        // Left Column: DECK Header + State + Folder Steppers / Transport Keys
        // -----------------------------------------------------------------
        ColumnLayout {
            Layout.preferredWidth: 124
            Layout.fillHeight: true
            spacing: 4

            RowLayout {
                Layout.fillWidth: true
                spacing: 4

                Label {
                    text: "DECK " + cardRoot.deckId
                    font.pixelSize: 15
                    font.bold: true
                    color: cardRoot.isActive ? "#38DEFA" : "#AEB9C5"
                }

                Item { Layout.fillWidth: true }

                Rectangle {
                    implicitWidth: stLbl.implicitWidth + 8
                    Layout.preferredHeight: 16
                    height: 16
                    radius: 2
                    color: "#0b0f14"
                    border.color: cardRoot.statusColor()
                    Label {
                        id: stLbl
                        anchors.centerIn: parent
                        text: cardRoot.statusLabelText()
                        font.family: "Monospace"
                        font.pixelSize: 8
                        font.bold: true
                        color: cardRoot.statusColor()
                    }
                }
            }

            // Lock + Folder Next/Prev + Folder Step strip
            RowLayout {
                Layout.fillWidth: true
                spacing: 3

                ConsoleButton {
                    text: "◀"
                    fontSize: 9
                    leftPadding: 3; rightPadding: 3
                    implicitWidth: 26; implicitHeight: 22
                    enabled: cardRoot.folderActive
                    glowState: cardRoot.folderActive ? "on" : "off"
                    toolTipText: qsTr("Folder Session Previous Track")
                    onClicked: EngineController.retreatFolderPrevious(cardRoot.deckId)
                }

                Rectangle {
                    id: folderStepCounterBox
                    objectName: "folderStepCounterBox"
                    Layout.fillWidth: true
                    Layout.preferredHeight: 22
                    height: 22
                    radius: 3
                    color: "#090c10"
                    border.color: cardRoot.folderActive ? "#1F6E80" : "#2b323e"
                    Label {
                        id: folderStepCounterLabel
                        objectName: "folderStepCounterLabel"
                        anchors.centerIn: parent
                        text: cardRoot.folderActive
                              ? "%1/%2".arg((cardRoot.deckState ? (cardRoot.deckState.folderCurrentIndex || 0) : 0) + 1)
                                           .arg(cardRoot.deckState ? (cardRoot.deckState.folderTotalTracks || 0) : 0)
                              : "="
                        font.family: "Monospace"
                        font.pixelSize: 9
                        font.bold: cardRoot.folderActive
                        color: cardRoot.folderActive ? "#00E5FF" : "#677584"
                    }
                }

                ConsoleButton {
                    text: "▶"
                    fontSize: 9
                    leftPadding: 3; rightPadding: 3
                    implicitWidth: 26; implicitHeight: 22
                    enabled: cardRoot.folderActive
                    glowState: cardRoot.folderActive ? "on" : "off"
                    toolTipText: qsTr("Folder Session Next Track")
                    onClicked: EngineController.advanceFolderNext(cardRoot.deckId)
                }

                ConsoleButton {
                    id: deckLockButton
                    objectName: "deckLockButton"
                    text: cardRoot.isLocked ? "🔒" : "🔓"
                    fontSize: 9
                    leftPadding: 2; rightPadding: 2
                    implicitWidth: 24; implicitHeight: 22
                    highlighted: cardRoot.isLocked
                    accentColor: cardRoot.isLocked ? "#FF4D5A" : "#F5B841"
                    borderColor: cardRoot.isLocked ? "#EF4444" : "#080A0D"
                    glowState: cardRoot.isLocked ? "bypass" : "off"
                    isEmphasized: cardRoot.isLocked || down
                    toolTipText: cardRoot.isLocked ? qsTr("Deck Locked") : qsTr("Lock Deck Context")
                    onClicked: EngineController.setDeckLocked(cardRoot.deckId, !cardRoot.isLocked)

                    Image {
                        visible: cardRoot.isLocked
                        z: -1
                        anchors.fill: parent
                        anchors.margins: -6
                        source: "qrc:/Desk32/resources/ui/glow_radial_red.png"
                        smooth: true
                        mipmap: true
                        opacity: 0.72
                    }
                }
            }

            // Prominent LOCKED Badge in Deck Header/Status Column (zero layout shift on sibling elements)
            Rectangle {
                id: deckLockedBadge
                objectName: "deckLockedBadge"
                visible: cardRoot.isLocked
                Layout.fillWidth: true
                Layout.preferredHeight: 18
                height: 18
                radius: 3
                color: "#2B1216"
                border.color: "#EF4444"
                border.width: 1

                Image {
                    anchors.fill: parent
                    source: "qrc:/Desk32/resources/ui/glow_radial_red.png"
                    smooth: true
                    mipmap: true
                    opacity: 0.45
                }

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 5; anchors.rightMargin: 5
                    spacing: 4
                    Rectangle {
                        width: 6; height: 6; radius: 3
                        color: "#FF4D5A"
                    }
                    Label {
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                        text: "LOCKED"
                        font.family: "Monospace"
                        font.pixelSize: 8
                        font.bold: true
                        color: "#FECACA"
                    }
                }
            }

            // Prominent Folder Session Status Pill in Left Column (stays 18px for 8s after session ends)
            Rectangle {
                id: folderSessionPill
                objectName: "folderSessionPill"
                visible: cardRoot.folderActive || cardRoot.endedSessionActive
                Layout.fillWidth: true
                Layout.preferredHeight: 18
                height: 18
                radius: 3
                color: cardRoot.folderActive ? cardRoot.activeFolderStyle.bg : cardRoot.endedStyle.bg
                border.color: cardRoot.folderActive ? cardRoot.activeFolderStyle.border : cardRoot.endedStyle.border
                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 5; anchors.rightMargin: 5
                    spacing: 4
                    Rectangle {
                        id: folderSessionPillDot
                        objectName: "folderSessionPillDot"
                        width: 6; height: 6; radius: 3
                        color: cardRoot.folderActive ? cardRoot.activeFolderStyle.dot : cardRoot.endedStyle.dot
                    }
                    Label {
                        id: folderSessionPillLabel
                        objectName: "folderSessionPillLabel"
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                        text: cardRoot.folderActive ? qsTr("FOLDER SESSION") : cardRoot.endedPillText
                        font.family: "Monospace"
                        font.pixelSize: 8
                        font.bold: true
                        color: cardRoot.folderActive ? cardRoot.activeFolderStyle.text : cardRoot.endedStyle.text
                    }
                }
            }

            Item { Layout.fillHeight: true }

            // Iconic Hardware Green / Amber / Burnt-Orange Transport Buttons
            RowLayout {
                Layout.fillWidth: true
                spacing: 4

                ConsoleButton {
                    id: deckPlayButton
                    objectName: "deckPlayButton"
                    Layout.fillWidth: true
                    implicitHeight: 30
                    text: "▶"
                    fontSize: 13
                    anodizedFill: true
                    anodizedTop: cardRoot.hasTrack ? (cardRoot.isPlaying ? "#28B85C" : "#1D6C3A") : "#163523"
                    anodizedBottom: cardRoot.hasTrack ? (cardRoot.isPlaying ? "#146B31" : "#0F3D20") : "#0D2015"
                    anodizedText: cardRoot.hasTrack ? "#EFFFF4" : "#3E7A56"
                    highlighted: cardRoot.isPlaying
                    accentColor: "#00E676"
                    glowState: cardRoot.isPlaying ? "on" : "off"
                    isEmphasized: cardRoot.isPlaying || down
                    enabled: cardRoot.hasTrack
                    readonly property bool compareSwitchWillEndFolder: EngineController.switchingMode === 1
                                                                       && !cardRoot.isActive
                                                                       && (cardRoot.folderActive || cardRoot.activeDeckFolderActive)
                    toolTipText: compareSwitchWillEndFolder
                                 ? qsTr("Play Deck %1 (Comparative switch also ends Folder Session)").arg(cardRoot.deckId)
                                 : qsTr("Play Deck %1").arg(cardRoot.deckId)
                    onClicked: {
                        if (EngineController.activeDeckId !== cardRoot.deckId) {
                            EngineController.switchDeck(cardRoot.deckId, EngineController.switchingMode)
                        }
                        EngineController.play(cardRoot.deckId)
                    }
                }

                ConsoleButton {
                    Layout.fillWidth: true
                    implicitHeight: 30
                    text: "⏸"
                    fontSize: 12
                    anodizedFill: true
                    anodizedTop: cardRoot.hasTrack ? (cardRoot.isPaused ? "#D89A2A" : "#6C501C") : "#362B16"
                    anodizedBottom: cardRoot.hasTrack ? (cardRoot.isPaused ? "#7E5612" : "#38290C") : "#1F180B"
                    anodizedText: cardRoot.hasTrack ? "#FFF8E6" : "#7D6940"
                    highlighted: cardRoot.isPaused
                    accentColor: "#F5B841"
                    glowState: cardRoot.isPaused ? "on" : "off"
                    isEmphasized: cardRoot.isPaused || down
                    enabled: cardRoot.hasTrack
                    toolTipText: qsTr("Pause Deck %1").arg(cardRoot.deckId)
                    onClicked: EngineController.pause(cardRoot.deckId)
                }

                ConsoleButton {
                    id: deckStopButton
                    objectName: "deckStopButton"
                    Layout.fillWidth: true
                    implicitHeight: 30
                    text: "⏹"
                    fontSize: 12
                    anodizedFill: true
                    anodizedTop: cardRoot.hasTrack ? "#B4551E" : "#402414"
                    anodizedBottom: cardRoot.hasTrack ? "#662C0C" : "#24140B"
                    anodizedText: cardRoot.hasTrack ? "#FFF2EB" : "#805338"
                    glowState: cardRoot.isErrorStopped ? "bypass" : ((!cardRoot.isPlaying && !cardRoot.isPaused && cardRoot.hasTrack) ? "on" : "off")
                    enabled: cardRoot.hasTrack
                    toolTipText: cardRoot.folderActive
                                 ? qsTr("Stop Deck %1 (also ends Folder Session)").arg(cardRoot.deckId)
                                 : qsTr("Stop Deck %1").arg(cardRoot.deckId)
                    onClicked: EngineController.stop(cardRoot.deckId)
                }
            }
        }

        // -----------------------------------------------------------------
        // Right Column: Recessed OLED Track Screen + Compact Action / Nudge Strip
        // -----------------------------------------------------------------
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 5

            // Recessed Dark OLED Window (no artwork)
            Rectangle {
                Layout.fillWidth: true
                Layout.fillHeight: true
                radius: 4
                color: "#06090d"
                border.color: cardRoot.isActive && cardRoot.hasTrack ? "#1F6E80" : "#18202a"
                border.width: 1
                clip: true

                RecessedScreenOverlay {
                    cornerRadius: 4
                    topShadowSize: 9
                    sideShadowSize: 6
                    bottomShadowSize: 4
                    topShadowOpacity: 0.70
                    sideShadowOpacity: 0.45
                    bottomShadowOpacity: 0.32
                    glassSheenOpacity: 0.075
                }

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: 7
                    spacing: 3

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 6

                        Label {
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            Layout.alignment: Qt.AlignVCenter
                            text: cardRoot.hasTrack
                                  ? ((cardRoot.deckState.title && cardRoot.deckState.title.length > 0)
                                     ? cardRoot.deckState.title
                                     : cardRoot.deckState.path.split('/').pop())
                                  : qsTr("No track loaded")
                            font.pixelSize: 11
                            font.bold: cardRoot.hasTrack
                            color: cardRoot.hasTrack ? "#E9F3FA" : "#566270"
                            elide: Text.ElideMiddle
                        }

                        ColumnLayout {
                            Layout.alignment: Qt.AlignVCenter | Qt.AlignRight
                            spacing: 1

                            Label {
                                Layout.alignment: Qt.AlignRight
                                visible: cardRoot.hasTrack
                                text: {
                                    var c = (cardRoot.deckState && cardRoot.deckState.codec) ? cardRoot.deckState.codec : "PCM"
                                    var sr = ((cardRoot.deckState && cardRoot.deckState.sampleRate) ? (cardRoot.deckState.sampleRate / 1000.0).toFixed(1).replace(/\.0$/, "") : "48") + "k"
                                    return c + " " + sr
                                }
                                font.family: "Monospace"
                                font.pixelSize: 9
                                color: "#52CFEA"
                            }

                            Label {
                                Layout.alignment: Qt.AlignRight
                                text: {
                                    if (!cardRoot.hasTrack) return "--.- LUFS"
                                    if (cardRoot.deckState && cardRoot.deckState.lufsReady) {
                                        if (cardRoot.deckState.hasLufs) {
                                            return Number(cardRoot.deckState.integratedLufs).toFixed(1) + " LUFS"
                                        }
                                        return "-∞ LUFS"
                                    }
                                    return "... LUFS"
                                }
                                font.family: "Monospace"
                                font.pixelSize: 9
                                color: cardRoot.hasTrack
                                       ? ((cardRoot.deckState && cardRoot.deckState.lufsReady && cardRoot.deckState.hasLufs)
                                          ? "#52CFEA" : "#7C97A8")
                                       : "#4B5966"
                            }
                        }
                    }

                    // Active / Ended Folder Session Banner inside OLED (stays 18px for 8s after session ends)
                    Rectangle {
                        id: oledFolderBanner
                        objectName: "oledFolderBanner"
                        visible: cardRoot.folderActive || cardRoot.endedSessionActive
                        Layout.fillWidth: true
                        Layout.preferredHeight: 18
                        height: 18
                        radius: 3
                        color: cardRoot.folderActive ? cardRoot.activeFolderStyle.bg : cardRoot.endedStyle.bg
                        border.color: cardRoot.folderActive ? cardRoot.activeFolderStyle.border : cardRoot.endedStyle.border
                        RowLayout {
                            anchors.fill: parent
                            anchors.leftMargin: 6; anchors.rightMargin: 6
                            spacing: 5
                            Rectangle {
                                id: oledFolderBannerDot
                                objectName: "oledFolderBannerDot"
                                width: 6; height: 6; radius: 3
                                color: cardRoot.folderActive ? cardRoot.activeFolderStyle.dot : cardRoot.endedStyle.dot
                            }
                            Label {
                                id: oledFolderBannerLabel
                                objectName: "oledFolderBannerLabel"
                                Layout.fillWidth: !cardRoot.folderActive
                                Layout.minimumWidth: 0
                                elide: Text.ElideRight
                                text: cardRoot.folderActive
                                      ? qsTr("FOLDER %1/%2")
                                        .arg((cardRoot.deckState ? (cardRoot.deckState.folderCurrentIndex || 0) : 0) + 1)
                                        .arg(cardRoot.deckState ? (cardRoot.deckState.folderTotalTracks || 0) : 0)
                                      : cardRoot.endedBannerText
                                font.family: "Monospace"
                                font.pixelSize: 8
                                font.bold: true
                                color: cardRoot.folderActive ? cardRoot.activeFolderStyle.text : cardRoot.endedStyle.text
                            }
                            Label {
                                id: oledFolderBannerFolderNameLabel
                                objectName: "oledFolderBannerFolderNameLabel"
                                visible: cardRoot.folderActive
                                Layout.fillWidth: true
                                Layout.minimumWidth: 0
                                elide: Text.ElideMiddle
                                text: cardRoot.folderDisplayName
                                font.family: "Monospace"
                                font.pixelSize: 8
                                color: cardRoot.activeFolderStyle.folderName
                            }
                        }
                        MouseArea {
                            id: oledFolderHover
                            anchors.fill: parent
                            hoverEnabled: true
                            acceptedButtons: Qt.NoButton
                        }
                        ConsoleToolTip {
                            visible: oledFolderHover.containsMouse
                            text: {
                                if (cardRoot.folderActive) {
                                    var cur = (cardRoot.deckState ? (cardRoot.deckState.folderCurrentIndex || 0) : 0) + 1
                                    var tot = cardRoot.deckState ? (cardRoot.deckState.folderTotalTracks || 0) : 0
                                    var fp = (cardRoot.deckState && cardRoot.deckState.folderPath) ? cardRoot.deckState.folderPath : ""
                                    var next = (cardRoot.deckState && cardRoot.deckState.readAheadFile) ? cardRoot.deckState.readAheadFile : ""
                                    var msg = qsTr("Folder Session active: %1 (%2/%3)").arg(fp).arg(cur).arg(tot)
                                    if (next.length > 0) {
                                        msg += "\n" + qsTr("Next: %1").arg(next)
                                    }
                                    return msg
                                }
                                return cardRoot.endedFolderPath.length > 0
                                       ? cardRoot.endedBannerText + " — " + cardRoot.endedFolderPath
                                       : cardRoot.endedBannerText
                            }
                        }
                    }

                    // High-precision seek bar + ms timecode
                    Slider {
                        id: deckSeekSlider
                        Layout.fillWidth: true
                        Layout.preferredHeight: 16
                        enabled: cardRoot.hasTrack && (cardRoot.deckState && cardRoot.deckState.totalFrames > 0)
                        from: 0.0
                        to: (cardRoot.deckState && cardRoot.deckState.totalFrames > 0) ? cardRoot.deckState.totalFrames : 1.0
                        property bool pendingSeek: false

                        onMoved: {
                            if (pressed) {
                                pendingSeek = true
                            } else {
                                pendingSeek = false
                                EngineController.seek(cardRoot.deckId, Math.round(value))
                                cardRoot.refreshState()
                            }
                        }
                        onPressedChanged: {
                            if (!pressed && pendingSeek) {
                                pendingSeek = false
                                EngineController.seek(cardRoot.deckId, Math.round(value))
                                cardRoot.refreshState()
                            } else if (!pressed) {
                                cardRoot.syncSeekSlider()
                            }
                        }

                        background: Rectangle {
                            x: deckSeekSlider.leftPadding
                            y: deckSeekSlider.topPadding + deckSeekSlider.availableHeight / 2 - height / 2
                            width: deckSeekSlider.availableWidth
                            height: 4
                            radius: 2
                            color: "#141b24"
                            Rectangle {
                                width: deckSeekSlider.visualPosition * parent.width
                                height: parent.height
                                radius: 2
                                color: cardRoot.hasTrack ? "#00E5FF" : "#2d3642"
                            }
                        }

                        handle: Rectangle {
                            x: deckSeekSlider.leftPadding + deckSeekSlider.visualPosition * (deckSeekSlider.availableWidth - width)
                            y: deckSeekSlider.topPadding + deckSeekSlider.availableHeight / 2 - height / 2
                            width: 10
                            height: 10
                            radius: 5
                            color: deckSeekSlider.enabled ? "#E9F4FA" : "#404954"
                            border.color: "#00E5FF"
                            border.width: deckSeekSlider.enabled ? 1 : 0
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        spacing: 4
                        Label {
                            text: cardRoot.hasTrack
                                  ? cardRoot.formatMsTime(
                                        deckSeekSlider.pressed ? Math.round(deckSeekSlider.value) : (cardRoot.deckState.playhead || 0),
                                        cardRoot.deckState.sampleRate)
                                    + " / " + cardRoot.formatMsTime(cardRoot.deckState.totalFrames || 0, cardRoot.deckState.sampleRate)
                                  : "00:00.000 / 00:00.000"
                            font.family: "Monospace"
                            font.pixelSize: 9
                            color: cardRoot.isActive ? "#3CD8F5" : "#8090A0"
                        }
                        Item { Layout.fillWidth: true }
                        Rectangle {
                            id: originBadge
                            visible: cardRoot.hasTrack
                            implicitWidth: originBadgeLbl.implicitWidth + 8
                            Layout.preferredHeight: 15
                            height: 15
                            radius: 2
                            color: cardRoot.trackOrigin === 1 ? "#092418"
                                   : (cardRoot.trackOrigin === 2 ? "#2A1F0A" : "#141A24")
                            border.color: cardRoot.trackOrigin === 1 ? "#00E676"
                                          : (cardRoot.trackOrigin === 2 ? "#F5B841" : "#6C8299")
                            border.width: 1
                            Label {
                                id: originBadgeLbl
                                anchors.centerIn: parent
                                text: cardRoot.trackOrigin === 1 ? qsTr("WS: APP")
                                      : (cardRoot.trackOrigin === 2 ? qsTr("WS: EXT") : qsTr("OUTSIDE WS"))
                                font.family: "Monospace"
                                font.pixelSize: 8
                                font.bold: true
                                color: cardRoot.trackOrigin === 1 ? "#69F0AE"
                                       : (cardRoot.trackOrigin === 2 ? "#FFD573" : "#B6C7D9")
                            }
                            MouseArea {
                                id: originBadgeHover
                                anchors.fill: parent
                                hoverEnabled: true
                                acceptedButtons: Qt.NoButton
                            }
                            ConsoleToolTip {
                                visible: originBadgeHover.containsMouse
                                text: cardRoot.trackOrigin === 1
                                      ? qsTr("Workspace (App-Copied): Copied into the open workspace by Desk32")
                                      : (cardRoot.trackOrigin === 2
                                         ? qsTr("Workspace (External): Copied or moved into the workspace externally")
                                         : qsTr("Outside Workspace: Located outside the open workspace directory (Read-Only)"))
                            }
                        }
                        Label {
                            visible: cardRoot.isErrorStopped
                            text: qsTr("ERROR")
                            font.family: "Monospace"
                            font.pixelSize: 8
                            font.bold: true
                            color: "#FF5252"
                        }
                    }
                }
            }

            // Bottom Action Row inside Center Column: Load | Folder | [->WS] | Nudge -10/+10
            RowLayout {
                Layout.fillWidth: true
                spacing: 3

                ConsoleButton {
                    id: deckLoadButton
                    objectName: "deckLoadButton"
                    text: qsTr("Load")
                    fontSize: 9
                    leftPadding: 4; rightPadding: 4
                    implicitWidth: 38; implicitHeight: 22
                    enabled: true
                    glowState: cardRoot.isLocked ? "off" : (cardRoot.hasTrack ? "on" : "off")
                    toolTipText: cardRoot.isLocked
                                 ? qsTr("Deck %1 is locked — unlock to load a track").arg(cardRoot.deckId)
                                 : qsTr("Load audio file into Deck %1").arg(cardRoot.deckId)
                    onClicked: {
                        if (EngineController.rejectOperationIfDeckLocked(cardRoot.deckId, "LoadTrack")) {
                            return
                        }
                        cardRoot.loadFileRequested(cardRoot.deckId)
                    }
                }

                ConsoleButton {
                    id: deckFolderButton
                    objectName: "deckFolderButton"
                    text: qsTr("Folder")
                    fontSize: 9
                    leftPadding: 4; rightPadding: 4
                    implicitWidth: 50; implicitHeight: 22
                    enabled: true
                    highlighted: !cardRoot.isLocked && cardRoot.folderActive
                    accentColor: "#F5B841"
                    glowState: (!cardRoot.isLocked && cardRoot.folderActive) ? "on" : "off"
                    isEmphasized: (!cardRoot.isLocked && cardRoot.folderActive) || down
                    toolTipText: cardRoot.isLocked
                                 ? qsTr("Deck %1 is locked — unlock to start a folder session").arg(cardRoot.deckId)
                                 : (cardRoot.folderActive
                                    ? qsTr("Folder Session active (%1/%2) — click to restart from track 1 (re-scans folder)")
                                      .arg((cardRoot.deckState ? (cardRoot.deckState.folderCurrentIndex || 0) : 0) + 1)
                                      .arg(cardRoot.deckState ? (cardRoot.deckState.folderTotalTracks || 0) : 0)
                                    : qsTr("Start Folder Session from first track"))
                    onClicked: {
                        if (EngineController.rejectOperationIfDeckLocked(cardRoot.deckId, "StartFolderSession")) {
                            return
                        }
                        cardRoot.startFolderRequested(cardRoot.deckId)
                    }
                }

                ConsoleButton {
                    visible: cardRoot.canCopyToWorkspace
                    text: "→WS"
                    fontSize: 8
                    leftPadding: 3; rightPadding: 3
                    implicitWidth: 34; implicitHeight: 22
                    accentColor: "#00E676"
                    toolTipText: qsTr("Copy track into open Workspace")
                    onClicked: EngineController.copyDeckTrackToWorkspace(cardRoot.deckId)
                }

                Item { Layout.fillWidth: true }

                Rectangle {
                    implicitWidth: nudgeLbl.implicitWidth + 6
                    Layout.preferredHeight: 22
                    height: 22
                    radius: 3
                    color: "#090c10"
                    border.color: "#29303b"
                    Label {
                        id: nudgeLbl
                        anchors.centerIn: parent
                        property int offFrames: cardRoot.deckState ? (cardRoot.deckState.offsetFrames || 0) : 0
                        property double sr: (cardRoot.deckState && cardRoot.deckState.sampleRate > 0) ? cardRoot.deckState.sampleRate : 48000.0
                        text: ((offFrames * 1000.0) / sr).toFixed(1) + "ms"
                        font.family: "Monospace"
                        font.pixelSize: 8
                        color: offFrames !== 0 ? "#F5B841" : "#7E8D9B"
                    }
                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onDoubleClicked: EngineController.setDeckOffsetFrames(cardRoot.deckId, 0)
                    }
                }

                ConsoleButton {
                    text: "-10"
                    fontSize: 8
                    leftPadding: 3; rightPadding: 3
                    implicitWidth: 26; implicitHeight: 22
                    toolTipText: qsTr("Compare Nudge -10 ms (double-click ms box to reset)")
                    onClicked: {
                        var sr = (cardRoot.deckState && cardRoot.deckState.sampleRate > 0) ? cardRoot.deckState.sampleRate : 48000.0
                        var cur = cardRoot.deckState ? (cardRoot.deckState.offsetFrames || 0) : 0
                        EngineController.setDeckOffsetFrames(cardRoot.deckId, cur - Math.round(sr * 0.01))
                    }
                }

                ConsoleButton {
                    text: "+10"
                    fontSize: 8
                    leftPadding: 3; rightPadding: 3
                    implicitWidth: 26; implicitHeight: 22
                    toolTipText: qsTr("Compare Nudge +10 ms (double-click ms box to reset)")
                    onClicked: {
                        var sr = (cardRoot.deckState && cardRoot.deckState.sampleRate > 0) ? cardRoot.deckState.sampleRate : 48000.0
                        var cur = cardRoot.deckState ? (cardRoot.deckState.offsetFrames || 0) : 0
                        EngineController.setDeckOffsetFrames(cardRoot.deckId, cur + Math.round(sr * 0.01))
                    }
                }
            }
        }

        // -----------------------------------------------------------------
        // Right Column: Per-Deck Monitor LEVEL TRIM Knob (-24 .. +24 dB)
        // -----------------------------------------------------------------
        ColumnLayout {
            Layout.fillWidth: false
            Layout.preferredWidth: 78
            Layout.fillHeight: true

            Item { Layout.fillHeight: true }

            ConsoleKnob {
                id: deckLevelTrimKnob
                Layout.alignment: Qt.AlignHCenter
                labelText: qsTr("LEVEL TRIM")
                minValue: -24.0
                maxValue: 24.0
                defaultValue: 0.0
                logarithmic: false
                bipolar: true
                unitSuffix: " dB"
                decimals: 1
                knobDiameter: 44
                arcColor: cardRoot.isActive ? "#38DEFA" : "#E8BA6B"
                glowState: themeGlow.resolveState(EngineController.directModeEnabled, cardRoot.hasTrack)
                isEmphasized: isDragging || cardRoot.isActive
                enabled: !EngineController.directModeEnabled
                Component.onCompleted: value = (cardRoot.deckState && cardRoot.deckState.levelMatchDb !== undefined)
                                               ? cardRoot.deckState.levelMatchDb : 0.0
                onValueEdited: function(v) {
                    EngineController.setDeckLevelMatchDb(cardRoot.deckId, v)
                }
                Connections {
                    target: cardRoot
                    function onDeckStateChanged() {
                        if (deckLevelTrimKnob.isDragging) return
                        deckLevelTrimKnob.value = (cardRoot.deckState && cardRoot.deckState.levelMatchDb !== undefined)
                                                  ? cardRoot.deckState.levelMatchDb : 0.0
                    }
                }
            }

            Item { Layout.fillHeight: true }
        }
    }
}
