import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material

// A one-line field for the bars at the bottom, in the editor's own type.
TextField {
    id: field
    property string hint: ""
    // Enter, on the keypad too.
    signal entered(var event)
    Keys.onReturnPressed: event => entered(event)
    Keys.onEnterPressed: event => entered(event)
    Accessible.name: hint
    implicitHeight: Math.round(32 * theme.textScale)
    topPadding: 0
    bottomPadding: 0
    leftPadding: 10
    rightPadding: 10
    verticalAlignment: TextInput.AlignVCenter
    font.family: settings.fontFamily || "monospace"
    font.pixelSize: Math.round(14 * theme.textScale)
    selectByMouse: true
    color: theme.foreground
    selectionColor: theme.colors.selection || theme.accent
    selectedTextColor: theme.foreground
    background: Rectangle {
        color: theme.colors.dark_background || theme.background
        border.color: field.activeFocus ? theme.accent : (theme.colors.selection || theme.foreground)
        radius: Math.min(4, theme.radius)

        Label {
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: field.rightPadding
            verticalAlignment: Text.AlignVCenter
            visible: field.text === ""
            text: field.hint
            elide: Text.ElideRight
            color: theme.secondaryForeground
        }
    }
}
