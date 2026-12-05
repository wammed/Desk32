import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Desk32.Core

// Safe Exit / Shutdown Confirmation & Progress Modal (Spec §1.2, §3, §4.1)
Popup {
    id: exitModal

    objectName: "safeExitModal"
    parent: Overlay.overlay
    anchors.centerIn: parent
    modal: true
    focus: true
    padding: 0

    readonly property int phase: ShutdownController.phase
    readonly property int overlayW: Overlay.overlay ? Overlay.overlay.width : 2560
    readonly property int overlayH: Overlay.overlay ? Overlay.overlay.height : 1440

    width: Math.max(360, Math.min(560, overlayW - 48))
    height: Math.max(180, Math.min(modalContentCol.implicitHeight + 36, overlayH - 48))

    closePolicy: (phase === 1 || phase === 3 || phase === 4)
                 ? Popup.CloseOnEscape
                 : Popup.NoAutoClose

    function syncVisibilityToPhase() {
        var shouldOpen = (phase >= 1 && phase <= 6)
        if (shouldOpen && !opened) {
            open()
        } else if (!shouldOpen && opened) {
            close()
        }
    }

    property int _defaultFocusAppliedPhase: -1

    function applyDefaultFocus(force) {
        if (!opened) {
            return
        }
        if (!force && _defaultFocusAppliedPhase === phase) {
            return
        }
        _defaultFocusAppliedPhase = phase
        if (phase === 1 || phase === 2 || phase === 3 || phase === 4) {
            cancelBtn.forceActiveFocus(Qt.TabFocusReason)
        } else if (phase === 6) {
            keepWaitingBtn.forceActiveFocus(Qt.TabFocusReason)
        } else {
            modalKeyScope.forceActiveFocus()
        }
    }

    Timer {
        id: defaultFocusTimer
        interval: 0
        repeat: false
        onTriggered: {
            if (exitModal.opened) {
                exitModal.applyDefaultFocus(false)
            }
        }
    }

    onPhaseChanged: {
        if (opened) {
            defaultFocusTimer.restart()
        }
    }

    Component.onCompleted: syncVisibilityToPhase()

    onOpened: {
        defaultFocusTimer.stop()
        applyDefaultFocus(true)
    }

    onClosed: {
        defaultFocusTimer.stop()
        _defaultFocusAppliedPhase = -1
        if (ShutdownController.dialogOpen) {
            ShutdownController.cancelShutdownRequest()
        }
    }

    Connections {
        target: ShutdownController
        function onStateChanged() {
            exitModal.syncVisibilityToPhase()
        }
    }

    readonly property color currentAccent: {
        if (phase === 1 || phase === 2) return "#FFB300"
        if (phase === 3 || phase === 6) return "#EF4444"
        if (phase === 5) return "#00E5FF"
        return "#EF4444"
    }

    background: BrushedMetalPanel {
        baseTint: "#0e1116"
        borderColor: "#2d3745"
        accentColor: Qt.rgba(exitModal.currentAccent.r, exitModal.currentAccent.g, exitModal.currentAccent.b, 0.55)
        cornerRadius: 6
        showScrews: true
    }

    contentItem: FocusScope {
        id: modalKeyScope
        focus: true
        Keys.onPressed: function(event) {
            if (event.key === Qt.Key_Escape) {
                if (exitModal.phase === 1 || exitModal.phase === 2 ||
                        exitModal.phase === 3 || exitModal.phase === 4) {
                    ShutdownController.cancelShutdownRequest()
                    event.accepted = true
                }
            }
        }

        ScrollView {
            anchors.fill: parent
            clip: true
            contentWidth: availableWidth
            focusPolicy: Qt.NoFocus
            activeFocusOnTab: false

            ColumnLayout {
                id: modalContentCol
                width: parent.width
                anchors.margins: 18
                spacing: 14

            Item { Layout.preferredHeight: 4 }

            // Header row
            RowLayout {
                Layout.fillWidth: true
                Layout.leftMargin: 18
                Layout.rightMargin: 18
                spacing: 10

                Rectangle {
                    Layout.preferredWidth: 8
                    Layout.preferredHeight: 8
                    width: 8
                    height: 8
                    radius: 4
                    color: exitModal.currentAccent
                }

                Label {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: {
                        var _lang = LanguageManager.currentLanguage
                        if (exitModal.phase === 1) return qsTr("WORKSPACE OPERATION IN PROGRESS")
                        if (exitModal.phase === 2) return qsTr("WAITING FOR WORKSPACE OPERATION")
                        if (exitModal.phase === 3) return qsTr("ACTIVE JOB IN PROGRESS")
                        if (exitModal.phase === 4) return qsTr("EXIT DESK32")
                        if (exitModal.phase === 5) return qsTr("SHUTTING DOWN")
                        if (exitModal.phase === 6) return qsTr("EXTENDED WORKSPACE WAIT")
                        return qsTr("EXIT DESK32")
                    }
                    font.family: "Monospace"
                    font.pixelSize: 13
                    font.bold: true
                    color: exitModal.currentAccent
                    wrapMode: Text.WordWrap
                }
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.leftMargin: 18
                Layout.rightMargin: 18
                height: 1
                color: "#222933"
            }

            // Primary message
            Label {
                Layout.fillWidth: true
                Layout.leftMargin: 18
                Layout.rightMargin: 18
                wrapMode: Text.WordWrap
                font.pixelSize: 13
                color: "#F0F4F8"
                text: {
                    var _lang = LanguageManager.currentLanguage
                    if (exitModal.phase === 1) {
                        return qsTr("A workspace operation is in progress. To protect data integrity, Desk32 will exit after the operation completes.")
                    }
                    if (exitModal.phase === 2) {
                        return qsTr("Waiting for the active workspace operation to finish safely before exiting...")
                    }
                    if (exitModal.phase === 3) {
                        if (ShutdownController.renderActiveAtPrompt && ShutdownController.folderImportActiveAtPrompt) {
                            return qsTr("Render and folder import jobs are currently running. Abort them and exit safely?")
                        }
                        if (ShutdownController.renderActiveAtPrompt) {
                            return qsTr("A Render job is currently running. Abort it and exit safely?\nNewly created render output files will be rolled back completely.")
                        }
                        return qsTr("A folder import is currently running. Abort it and exit safely?\nThe current file's temporary copy will be discarded while already committed files are preserved.")
                    }
                    if (exitModal.phase === 4) {
                        if (ShutdownController.playbackActiveAtPrompt) {
                            return qsTr("Exit Desk32?\nPlayback is currently active and will be stopped safely before exiting.")
                        }
                        return qsTr("Exit Desk32?")
                    }
                    if (exitModal.phase === 5) {
                        return ShutdownController.statusText.length > 0
                               ? ShutdownController.statusText
                               : qsTr("Shutting down...")
                    }
                    if (exitModal.phase === 6) {
                        return qsTr("The workspace operation is taking longer than expected. Continue waiting safely, or force exit?")
                    }
                    return ""
                }
            }

            // Active atomic operation detail badge (Phase 1 / 2 / 6)
            Label {
                Layout.fillWidth: true
                Layout.leftMargin: 18
                Layout.rightMargin: 18
                visible: (exitModal.phase === 1 || exitModal.phase === 2 || exitModal.phase === 6)
                         && ShutdownController.activeAtomicOperation.length > 0
                wrapMode: Text.WordWrap
                font.family: "Monospace"
                font.pixelSize: 11
                color: "#F5B841"
                text: qsTr("Active operation: %1").arg(ShutdownController.activeAtomicOperation)
            }

            // Secondary progress detail during ShuttingDown
            Label {
                Layout.fillWidth: true
                Layout.leftMargin: 18
                Layout.rightMargin: 18
                visible: exitModal.phase === 5
                wrapMode: Text.WordWrap
                font.pixelSize: 11
                color: "#9AA9B8"
                text: qsTr("Stopping audio streams, flushing operation logs, and releasing workspace locks...")
            }

            // Action Buttons
            RowLayout {
                Layout.fillWidth: true
                Layout.leftMargin: 18
                Layout.rightMargin: 18
                visible: exitModal.phase !== 5
                spacing: 10

                Item { Layout.fillWidth: true }

                // Cancel button (Phases 1, 2, 3, 4) — default initial focus
                ConsoleButton {
                    id: cancelBtn
                    objectName: "exitModalCancelBtn"
                    visible: exitModal.phase === 1 || exitModal.phase === 2 ||
                             exitModal.phase === 3 || exitModal.phase === 4
                    focusPolicy: Qt.StrongFocus
                    activeFocusOnTab: true
                    text: {
                        var _lang = LanguageManager.currentLanguage
                        return qsTr("CANCEL")
                    }
                    implicitHeight: 34
                    Layout.minimumWidth: 116
                    Layout.preferredWidth: implicitWidth
                    leftPadding: 20; rightPadding: 20
                    fontSize: 12
                    accentColor: "#9AA9B8"
                    function moveToConfirm(event) {
                        if (confirmBtn.visible) {
                            confirmBtn.forceActiveFocus(Qt.TabFocusReason)
                        }
                        event.accepted = true
                    }
                    Keys.onTabPressed: function(event) { moveToConfirm(event) }
                    Keys.onBacktabPressed: function(event) { moveToConfirm(event) }
                    Keys.onRightPressed: function(event) { moveToConfirm(event) }
                    Keys.onLeftPressed: function(event) { moveToConfirm(event) }
                    Keys.onReturnPressed: function(event) {
                        event.accepted = true
                        ShutdownController.cancelShutdownRequest()
                    }
                    Keys.onEnterPressed: function(event) {
                        event.accepted = true
                        ShutdownController.cancelShutdownRequest()
                    }
                    onClicked: ShutdownController.cancelShutdownRequest()

                    Rectangle {
                        visible: cancelBtn.activeFocus
                        anchors.fill: parent
                        anchors.margins: -3
                        radius: 7
                        color: "transparent"
                        border.color: "#38BDF8"
                        border.width: 2
                        z: 5
                    }
                }

                // Keep Waiting button (Phase 6) — non-destructive default initial focus
                ConsoleButton {
                    id: keepWaitingBtn
                    objectName: "exitModalKeepWaitingBtn"
                    visible: exitModal.phase === 6
                    focusPolicy: Qt.StrongFocus
                    activeFocusOnTab: true
                    text: qsTr("Keep Waiting")
                    implicitHeight: 34
                    Layout.minimumWidth: 116
                    Layout.preferredWidth: implicitWidth
                    leftPadding: 20; rightPadding: 20
                    fontSize: 12
                    accentColor: "#00E5FF"
                    function moveToConfirm(event) {
                        if (confirmBtn.visible) {
                            confirmBtn.forceActiveFocus(Qt.TabFocusReason)
                        }
                        event.accepted = true
                    }
                    Keys.onTabPressed: function(event) { moveToConfirm(event) }
                    Keys.onBacktabPressed: function(event) { moveToConfirm(event) }
                    Keys.onRightPressed: function(event) { moveToConfirm(event) }
                    Keys.onLeftPressed: function(event) { moveToConfirm(event) }
                    Keys.onReturnPressed: function(event) {
                        event.accepted = true
                        ShutdownController.keepWaitingAfterAtomicHang()
                    }
                    Keys.onEnterPressed: function(event) {
                        event.accepted = true
                        ShutdownController.keepWaitingAfterAtomicHang()
                    }
                    onClicked: ShutdownController.keepWaitingAfterAtomicHang()

                    Rectangle {
                        visible: keepWaitingBtn.activeFocus
                        anchors.fill: parent
                        anchors.margins: -3
                        radius: 7
                        color: "transparent"
                        border.color: "#38BDF8"
                        border.width: 2
                        z: 5
                    }
                }

                // Confirm button (Phase 1 -> Wait & Exit, Phase 3 -> Abort & Exit, Phase 4 -> CONFIRM, Phase 6 -> Force Exit)
                ConsoleButton {
                    id: confirmBtn
                    objectName: "exitModalConfirmBtn"
                    visible: exitModal.phase === 1 || exitModal.phase === 3 ||
                             exitModal.phase === 4 || exitModal.phase === 6
                    focusPolicy: Qt.StrongFocus
                    activeFocusOnTab: true
                    text: {
                        var _lang = LanguageManager.currentLanguage
                        if (exitModal.phase === 1) return qsTr("Wait & Exit")
                        if (exitModal.phase === 3) return qsTr("Abort & Exit")
                        if (exitModal.phase === 6) return qsTr("Force Exit")
                        return qsTr("CONFIRM")
                    }
                    implicitHeight: 34
                    Layout.minimumWidth: 116
                    Layout.preferredWidth: implicitWidth
                    leftPadding: 20; rightPadding: 20
                    fontSize: 12
                    anodizedFill: exitModal.phase === 3 || exitModal.phase === 4 || exitModal.phase === 6
                    anodizedTop: "#B33339"
                    anodizedBottom: "#61171B"
                    anodizedText: "#FFE8EA"
                    accentColor: exitModal.phase === 1 ? "#FFB300" : "#EF4444"
                    glowState: exitModal.phase === 1 ? "off" : "bypass"
                    function moveToSafeButton(event) {
                        if (exitModal.phase === 6) {
                            keepWaitingBtn.forceActiveFocus(Qt.TabFocusReason)
                        } else if (cancelBtn.visible) {
                            cancelBtn.forceActiveFocus(Qt.TabFocusReason)
                        }
                        event.accepted = true
                    }
                    Keys.onTabPressed: function(event) { moveToSafeButton(event) }
                    Keys.onBacktabPressed: function(event) { moveToSafeButton(event) }
                    Keys.onLeftPressed: function(event) { moveToSafeButton(event) }
                    Keys.onRightPressed: function(event) { moveToSafeButton(event) }
                    function triggerConfirm() {
                        if (exitModal.phase === 1) {
                            ShutdownController.confirmWaitForAtomicAndExit()
                        } else if (exitModal.phase === 3) {
                            ShutdownController.confirmAbortJobsAndExit()
                        } else if (exitModal.phase === 6) {
                            ShutdownController.forceExitAfterHang()
                        } else {
                            ShutdownController.confirmNormalExit()
                        }
                    }
                    Keys.onReturnPressed: function(event) {
                        event.accepted = true
                        triggerConfirm()
                    }
                    Keys.onEnterPressed: function(event) {
                        event.accepted = true
                        triggerConfirm()
                    }
                    onClicked: triggerConfirm()

                    Rectangle {
                        visible: confirmBtn.activeFocus
                        anchors.fill: parent
                        anchors.margins: -3
                        radius: 7
                        color: "transparent"
                        border.color: "#F87171"
                        border.width: 2
                        z: 5
                    }
                }
            }

            Item { Layout.preferredHeight: 6 }
            }
        }
    }
}
