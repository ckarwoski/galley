import QtQuick
import QtQuick.Controls
import QtQuick.Window

// A small line icon in the status bar, with a tooltip that names it. Drawn, so
// that it has the theme's colors, and at the screen's own pixels.
AbstractButton {
    id: button
    property string shape: ""
    property string tip: ""
    readonly property color ink: hovered && enabled ? theme.foreground : theme.secondaryForeground
    implicitWidth: Math.round(16 * theme.textScale)
    implicitHeight: Math.round(16 * theme.textScale)
    focusPolicy: Qt.NoFocus
    opacity: enabled ? 1 : 0.4
    Accessible.name: tip
    onInkChanged: canvas.requestPaint()

    contentItem: Item {
        Canvas {
            id: canvas
            readonly property real ratio: Screen.devicePixelRatio
            width: button.width * ratio
            height: button.height * ratio
            transformOrigin: Item.TopLeft
            scale: 1 / ratio
            onRatioChanged: requestPaint()
            onPaint: {
                const c = getContext("2d")
                c.setTransform(width / 16, 0, 0, height / 16, 0, 0)
                c.clearRect(0, 0, 16, 16)
                c.strokeStyle = button.ink
                c.lineWidth = 1.3
                c.lineCap = "round"
                c.lineJoin = "round"
                c.beginPath()
                const lines = button.shape === "save"
                    ? [[[2.5, 2.5], [10.5, 2.5], [13.5, 5.5], [13.5, 13.5], [2.5, 13.5], [2.5, 2.5]],
                       [[5.5, 2.5], [5.5, 5.5], [10, 5.5], [10, 2.5]],
                       [[4.5, 13.5], [4.5, 9.5], [11.5, 9.5], [11.5, 13.5]]]
                    : [[[2, 13], [2, 3], [6, 3], [7.5, 5], [12.5, 5], [12.5, 7]],
                       [[2, 13], [4.5, 7], [15, 7], [12.5, 13], [2, 13]]]
                for (const line of lines) {
                    c.moveTo(line[0][0], line[0][1])
                    for (const point of line.slice(1))
                        c.lineTo(point[0], point[1])
                }
                c.stroke()
            }
        }
    }
    background: null
    HoverHandler { cursorShape: Qt.PointingHandCursor }
    Tip { visible: button.hovered; text: button.tip }
}
