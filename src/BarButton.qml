import QtQuick
import QtQuick.Controls

// A small flat button that never takes the keyboard from the text.
AbstractButton {
    id: button
    property string tip: ""
    property int size: 13
    implicitHeight: Math.round(28 * theme.textScale)
    leftPadding: 10
    rightPadding: 10
    focusPolicy: Qt.NoFocus
    contentItem: Label {
        text: button.text
        font.pixelSize: Math.round(button.size * theme.textScale)
        color: button.checked ? theme.accentForeground : theme.foreground
        opacity: button.enabled ? 1 : 0.4
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
    }
    background: Rectangle {
        radius: Math.min(4, theme.radius)
        color: button.checked ? theme.accent
             : button.hovered && button.enabled ? (theme.colors.selection || "transparent") : "transparent"
        border.color: theme.colors.selection || theme.foreground
        border.width: button.checked ? 0 : 1
    }
    Accessible.name: tip !== "" ? tip : text
    Tip { visible: button.tip !== "" && button.hovered; text: button.tip }
}
