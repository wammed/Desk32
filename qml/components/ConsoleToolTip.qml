import QtQuick
import QtQuick.Controls

// Dark gunmetal wrapped tooltip (max width 320px, zero glow on text)
ToolTip {
    id: tipRoot

    property int maxToolTipWidth: 320
    readonly property int maxContentWidth: Math.max(80, maxToolTipWidth - leftPadding - rightPadding)

    delay: 450
    topPadding: 6
    bottomPadding: 6
    leftPadding: 10
    rightPadding: 10
    margins: 8

    contentItem: Item {
        implicitWidth: Math.min(rawMeasure.implicitWidth, tipRoot.maxContentWidth)
        implicitHeight: tipText.implicitHeight

        Text {
            id: rawMeasure
            visible: false
            text: tipRoot.text
            font: tipText.font
        }

        Text {
            id: tipText
            width: parent.width
            text: tipRoot.text
            font.pixelSize: 11
            color: "#E2E8F0"
            wrapMode: Text.WordWrap
        }
    }

    background: Rectangle {
        radius: 4
        color: "#F2161A20"
        border.color: "#334155"
        border.width: 1
    }
}
