import QtQuick
import QtQuick.Controls

// A tooltip in the theme's colors, which comes and goes at once.
ToolTip {
    id: tip
    delay: 600
    padding: 6
    leftPadding: 10
    rightPadding: 10
    enter: Transition {}
    exit: Transition {}
    contentItem: Label {
        text: tip.text
        textFormat: Text.PlainText
        font.pixelSize: Math.round(12 * theme.textScale)
        color: theme.foreground
    }
    background: Rectangle {
        color: theme.colors.lighter_background || theme.background
        border.color: theme.colors.selection || theme.foreground
        radius: Math.min(4, theme.radius)
    }
}
