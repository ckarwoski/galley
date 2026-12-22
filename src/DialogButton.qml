import QtQuick

// A button that answers a question: Tab and the arrows go between them, and
// Enter or Space presses the one with the bright border.
BarButton {
    id: button
    implicitHeight: Math.round(32 * theme.textScale)
    leftPadding: 14
    rightPadding: 14
    focusPolicy: Qt.StrongFocus
    Keys.onReturnPressed: clicked()
    Keys.onEnterPressed: clicked()
    Keys.onLeftPressed: nextItemInFocusChain(mirrored).forceActiveFocus(Qt.TabFocusReason)
    Keys.onRightPressed: nextItemInFocusChain(!mirrored).forceActiveFocus(Qt.TabFocusReason)

    Rectangle {
        anchors.fill: parent
        anchors.margins: -3
        visible: button.activeFocus
        color: "transparent"
        radius: Math.min(6, theme.radius)
        border.color: theme.foreground
        border.width: 1
    }
}
