import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts
import Galley

ApplicationWindow {
    id: win
    width: 1000
    height: 720
    minimumWidth: 480
    minimumHeight: 320
    visible: true
    title: (workspace.current && workspace.current.dirty ? "● " : "") + win.nameOf(workspace.current) + " — Galley"
    color: theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground
    font.pixelSize: win.px(14)

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property color line: theme.colors.selection || theme.foreground
    readonly property color dim: theme.secondaryForeground
    // Which bar is open at the bottom: "", "find", "filter" or "line".
    property string bar: ""
    // Whether finding also shows what to replace it with.
    property bool replacing: false
    // How many places "Replace all" changed, until something else happens.
    property int replaced: -1
    readonly property bool narrow: width < win.px(820)
    readonly property bool asking: closeDialog.opened || overwriteDialog.opened

    // Sizes follow the desktop's text size.
    function px(size) { return Math.round(size * theme.textScale) }
    function nameOf(document) { return document ? titleOf(document.title, document.untitled) : titleOf("", 0) }
    function titleOf(title, untitled) {
        return title !== "" ? title : untitled > 1 ? qsTr("Untitled %1").arg(untitled) : qsTr("Untitled")
    }
    function number(value) { return Number(value).toLocaleString(Qt.locale(), 'f', 0) }
    function openBar(name) {
        // With the bar open, what is selected is mostly the match it found.
        if (name === "find" && (bar !== "find" || (editor.activeFocus && finder.position === 0)))
            finder.useSelection()
        finder.active = name === "find"
        bar = name
        if (name === "find") {
            findField.text = finder.pattern
            findField.forceActiveFocus()
            findField.selectAll()
        } else if (name === "filter") {
            commandFilter.clearError()
            commandField.historyAt = -1
            commandField.forceActiveFocus()
            commandField.selectAll()
        } else if (name === "line") {
            lineField.text = ""
            lineField.forceActiveFocus()
        }
    }
    function openFind(replace) {
        const open = bar === "find"
        replacing = replace
        openBar("find")
        if (open && replace)
            replaceField.forceActiveFocus()
    }
    function findNext(by) {
        if (finder.pattern === "")
            openFind(false)
        else
            finder.next(by)
    }
    function closeBar() {
        bar = ""
        finder.active = false
        commandFilter.clearError()
        editor.forceActiveFocus()
    }

    // Unsaved work is kept, so closing the window has nothing to ask.
    onClosing: close => { close.accepted = false; workspace.quit() }
    onActiveChanged: if (active) workspace.checkDisk()
    Component.onCompleted: editor.forceActiveFocus()

    Binding { target: settings; property: "textScale"; value: theme.textScale }
    Connections {
        target: workspace
        function onAskToClose(document) { closeDialog.document = document; closeDialog.open() }
        function onAskToOverwrite(document) { overwriteDialog.document = document; overwriteDialog.open() }
        // A save that was under way can close the tab the question is about.
        function onDocumentClosed(document) {
            if (closeDialog.document === document) { closeDialog.close(); closeDialog.document = null }
            if (overwriteDialog.document === document) { overwriteDialog.close(); overwriteDialog.document = null }
        }
        function onGoToLine(line) { editor.goToLine(line) }
        function onCurrentChanged() { if (win.bar === "" && !closeDialog.visible && !overwriteDialog.visible && !help.visible && !fontPicker.visible) editor.forceActiveFocus() }
        function onRaiseRequested() { win.show(); win.raise(); win.requestActivate() }
    }
    Connections {
        target: commandFilter
        function onDone() { if (win.bar === "filter") win.closeBar() }
    }
    Connections {
        target: finder
        function onReplaced(count) { win.replaced = finder.error === "" ? count : -1 }
        function onChanged() { win.replaced = -1 }
        function onAllSelected() {
            // Empty ones beside another become one with it.
            if (finder.tooMany())
                workspace.setNotice(qsTr("There are too many matches: the first %1 are selected.").arg(win.number(editor.carets)))
            win.closeBar()
        }
    }

    Shortcut { sequences: ["Ctrl+N", "Ctrl+T"]; onActivated: workspace.newDocument() }
    Shortcut { sequence: "Ctrl+O"; onActivated: workspace.openDialog() }
    Shortcut { sequence: "Ctrl+S"; onActivated: workspace.save() }
    Shortcut { sequence: "Ctrl+Shift+S"; onActivated: workspace.saveAs() }
    Shortcut { sequence: "Ctrl+W"; onActivated: workspace.close(workspace.currentIndex) }
    Shortcut { sequence: "Ctrl+Q"; onActivated: workspace.quit() }
    Shortcut { sequence: "Ctrl+F"; onActivated: win.openFind(false) }
    Shortcut { sequence: "Ctrl+H"; onActivated: win.openFind(true) }
    Shortcut { sequences: ["Ctrl+G", "F3"]; onActivated: win.findNext(1) }
    Shortcut { sequences: ["Ctrl+Shift+G", "Shift+F3"]; onActivated: win.findNext(-1) }
    Shortcut {
        sequence: "Ctrl+Alt+F"
        onActivated: if (finder.pattern === "") win.openFind(false); else finder.selectAll()
    }
    Shortcut { sequence: "Ctrl+D"; onActivated: editor.selectNext() }
    Shortcut { sequence: "Ctrl+/"; onActivated: editor.toggleComment() }
    Shortcut { sequence: "Alt+C"; enabled: !win.asking; onActivated: editor.toggleColumn() }
    Shortcut { sequence: "Ctrl+,"; enabled: !win.asking; onActivated: viewMenu.popup(viewButton, 0, -viewMenu.implicitHeight - 8) }
    Shortcut { sequence: "Ctrl+Shift+T"; enabled: !win.asking; onActivated: workspace.reopenClosed() }
    Shortcut { sequence: "Ctrl+Shift+PgUp"; onActivated: workspace.move(workspace.currentIndex, workspace.currentIndex - 1) }
    Shortcut { sequence: "Ctrl+Shift+PgDown"; onActivated: workspace.move(workspace.currentIndex, workspace.currentIndex + 1) }
    Shortcut { sequence: "Alt+Z"; onActivated: settings.wrap = !settings.wrap }
    Shortcut { sequence: "Ctrl+L"; onActivated: win.openBar("line") }
    // The same keys, as different layouts report them. Some report several at
    // once, which Qt calls ambiguous.
    Shortcut {
        objectName: "filterShortcut"
        sequences: ["Ctrl+|", "Ctrl+Shift+|", "Ctrl+Shift+\\"]
        onActivated: win.openBar("filter")
        onActivatedAmbiguously: win.openBar("filter")
    }
    Shortcut { sequence: "Shift+F10"; onActivated: editMenu.popup(editor, editor.gutterWidth, 40) }
    Shortcut { sequence: "Ctrl+Shift+D"; onActivated: editor.duplicate() }
    Shortcut { sequence: "Ctrl+Shift+I"; onActivated: settings.invisibles = !settings.invisibles }
    Shortcut { sequences: ["Ctrl+PgDown", "Ctrl+Tab"]; onActivated: workspace.next(1) }
    Shortcut { sequences: ["Ctrl+PgUp", "Ctrl+Shift+Tab"]; onActivated: workspace.next(-1) }
    Shortcut { sequences: ["Ctrl+=", "Ctrl++"]; onActivated: settings.zoom(1) }
    Shortcut { sequence: "Ctrl+-"; onActivated: settings.zoom(-1) }
    Shortcut { sequence: "Ctrl+0"; onActivated: settings.zoom(0) }
    Shortcut { sequence: "F1"; onActivated: help.open() }
    Shortcut { sequences: ["Ctrl+?", "Ctrl+Shift+/"]; onActivated: help.open() }
    Shortcut { sequence: "Escape"; enabled: win.bar !== "" && !commandFilter.running && !finder.replacing; onActivated: win.closeBar() }
    Shortcut { sequence: "Escape"; enabled: commandFilter.running; onActivated: commandFilter.cancel() }
    Shortcut { sequence: "Escape"; enabled: finder.replacing && !commandFilter.running; onActivated: finder.cancelReplacing() }
    Instantiator {
        model: 9
        delegate: Shortcut {
            required property int index
            sequence: "Ctrl+" + (index + 1)
            onActivated: workspace.currentIndex = index
        }
    }

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        ColumnLayout {
            anchors.fill: parent
            spacing: 0

            // Tabs
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: win.px(36)
                color: theme.colors.dark_background || theme.background

                ListView {
                    id: tabs
                    objectName: "tabs"
                    anchors.fill: parent
                    anchors.rightMargin: newTab.width
                    orientation: ListView.Horizontal
                    // Mirroring turns it around already.
                    boundsBehavior: Flickable.StopAtBounds
                    clip: true
                    model: workspace
                    currentIndex: workspace.currentIndex
                    highlightMoveDuration: 0
                    onCurrentIndexChanged: positionViewAtIndex(currentIndex, ListView.Contain)
                    onWidthChanged: positionViewAtIndex(currentIndex, ListView.Contain)
                    WheelHandler {
                        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                        orientation: Qt.Vertical
                        onWheel: event => {
                            const by = event.angleDelta.y * (win.rightToLeft ? -1 : 1) / 2
                            const most = tabs.originX + Math.max(0, tabs.contentWidth - tabs.width)
                            tabs.contentX = Math.max(tabs.originX, Math.min(most, tabs.contentX - by))
                        }
                    }

                    delegate: Rectangle {
                        id: tab
                        required property int index
                        required property string title
                        required property int untitled
                        required property bool dirty
                        required property string path
                        required property string place
                        readonly property bool shown: index === workspace.currentIndex
                        width: Math.min(win.px(260), tabLabel.implicitWidth + (place !== "" ? tabPlace.implicitWidth + 8 : 0) + 58)
                        height: ListView.view.height
                        color: shown ? theme.background : "transparent"

                        Rectangle {
                            width: parent.width
                            height: 2
                            color: theme.accent
                            visible: tab.shown
                        }
                        Label {
                            id: tabLabel
                            anchors.left: parent.left
                            anchors.leftMargin: 16
                            anchors.verticalCenter: parent.verticalCenter
                            width: Math.min(implicitWidth, tab.width - 58 - (tab.place !== "" ? Math.min(tabPlace.implicitWidth, tab.width / 3) + 8 : 0))
                            text: win.titleOf(tab.title, tab.untitled)
                            textFormat: Text.PlainText
                            elide: Text.ElideMiddle
                            font.pixelSize: win.px(13)
                            color: tab.shown ? theme.foreground : win.dim
                        }
                        // The folder, when another tab has the same name.
                        Label {
                            id: tabPlace
                            anchors.left: tabLabel.right
                            anchors.right: closeButton.left
                            anchors.leftMargin: 8
                            anchors.baseline: tabLabel.baseline
                            visible: tab.place !== ""
                            text: tab.place
                            textFormat: Text.PlainText
                            horizontalAlignment: Text.AlignLeft
                            elide: Text.ElideLeft
                            font.pixelSize: win.px(11)
                            color: win.dim
                        }
                        MouseArea {
                            id: tabArea
                            property real pressedAt: 0
                            property bool carried: false
                            anchors.fill: parent
                            acceptedButtons: Qt.LeftButton | Qt.MiddleButton
                            hoverEnabled: true
                            preventStealing: true
                            // Dragged past enough of another tab to stay under
                            // the mouse, it takes its place.
                            onPositionChanged: mouse => {
                                if (!(pressedButtons & Qt.LeftButton))
                                    return
                                const x = mapToItem(tabs.contentItem, mouse.x, 0).x
                                if (!carried && Math.abs(x - pressedAt) < Application.styleHints.startDragDistance)
                                    return
                                carried = true
                                const to = tabs.indexAt(x, 1)
                                const other = to < 0 || to === tab.index ? null : tabs.itemAtIndex(to)
                                if (other && (other.x > tab.x ? x >= other.x + other.width - tab.width : x <= other.x + tab.width)) {
                                    workspace.move(tab.index, to)
                                    tabs.forceLayout()
                                }
                            }
                            Tip { visible: tabArea.containsMouse && !tabArea.pressed && tab.path !== ""; text: tab.path }
                            onPressed: mouse => {
                                pressedAt = mapToItem(tabs.contentItem, mouse.x, 0).x
                                carried = false
                                if (mouse.button === Qt.LeftButton)
                                    workspace.currentIndex = tab.index
                            }
                            onClicked: mouse => {
                                if (mouse.button === Qt.MiddleButton)
                                    workspace.close(tab.index)
                            }
                        }
                        // A dot while there are unsaved changes, a cross to close.
                        MouseArea {
                            id: closeButton
                            anchors.right: parent.right
                            anchors.rightMargin: 8
                            anchors.verticalCenter: parent.verticalCenter
                            width: 22
                            height: 22
                            hoverEnabled: true
                            onClicked: workspace.close(tab.index)
                            Rectangle {
                                anchors.centerIn: parent
                                visible: tab.dirty && !closeButton.containsMouse
                                width: 8
                                height: 8
                                radius: 4
                                color: theme.accent
                            }
                            Label {
                                anchors.centerIn: parent
                                visible: !tab.dirty || closeButton.containsMouse
                                text: "×"
                                font.pixelSize: win.px(16)
                                color: closeButton.containsMouse ? theme.foreground : win.dim
                            }
                        }
                    }
                }
                AbstractButton {
                    id: newTab
                    objectName: "newTab"
                    readonly property real after: Math.min(tabs.contentWidth, parent.width - width)
                    x: win.rightToLeft ? parent.width - width - after : after
                    width: win.px(36)
                    height: parent.height
                    focusPolicy: Qt.NoFocus
                    onClicked: workspace.newDocument()
                    contentItem: Label {
                        text: "+"
                        font.pixelSize: win.px(18)
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                        color: newTab.hovered ? theme.foreground : win.dim
                    }
                    background: null
                    Accessible.name: qsTr("New tab")
                    Tip { visible: newTab.hovered; text: qsTr("New tab") + " (Ctrl+N)" }
                }
            }

            // What went wrong, until it is dismissed
            Rectangle {
                objectName: "messageBar"
                Layout.fillWidth: true
                Layout.preferredHeight: messageRow.implicitHeight + 12
                visible: workspace.message !== ""
                color: theme.colors.lighter_background || theme.background

                RowLayout {
                    id: messageRow
                    anchors.fill: parent
                    anchors.leftMargin: 16
                    anchors.rightMargin: 8
                    Label {
                        Layout.fillWidth: true
                        text: workspace.message
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        color: workspace.notice ? theme.foreground : (theme.colors.red || theme.foreground)
                    }
                    BarButton { text: qsTr("Dismiss"); onClicked: workspace.clearMessage() }
                }
            }

            Rectangle {
                objectName: "conflictBar"
                Layout.fillWidth: true
                Layout.preferredHeight: conflictRow.implicitHeight + 12
                visible: workspace.current !== null && workspace.current.conflict
                color: theme.colors.lighter_background || theme.background

                RowLayout {
                    id: conflictRow
                    anchors.fill: parent
                    anchors.leftMargin: 16
                    anchors.rightMargin: 8
                    Label {
                        Layout.fillWidth: true
                        text: qsTr("This file changed on disk, and you have unsaved changes.")
                        wrapMode: Text.Wrap
                        color: theme.colors.yellow || theme.foreground
                    }
                    BarButton { text: qsTr("Keep mine"); onClicked: workspace.current.keepMine() }
                    BarButton { text: qsTr("Load from disk"); enabled: workspace.current !== null && workspace.current.editable; onClicked: workspace.current.loadTheirs() }
                }
            }

            // The text. It reads left to right in every language.
            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true
                LayoutMirroring.enabled: false
                LayoutMirroring.childrenInherit: true

                EditorView {
                    id: editor
                    objectName: "editor"
                    anchors.fill: parent
                    document: workspace.current
                    fontFamily: fontPicker.visible ? fontPicker.family : settings.fontFamily
                    fontSize: settings.fontSize
                    lineHeight: settings.lineHeight
                    ligatures: settings.ligatures
                    invisibles: settings.invisibles
                    wrap: settings.wrap
                    background: theme.background
                    foreground: theme.foreground
                    selectionColor: theme.colors.selection || Qt.alpha(theme.accent, 0.35)
                    lineColor: Qt.alpha(theme.foreground, 0.05)
                    gutterColor: win.dim
                    markColor: theme.colors.dark_foreground || theme.colors.muted
                    matchColor: Qt.alpha(theme.accent, 0.3)
                    caretColor: theme.accent
                    themeColors: theme.colors
                    onUrlsDropped: urls => workspace.openUrls(urls)
                    onCaretMoved: win.replaced = -1
                    onZoomed: by => settings.zoom(by)
                    onMenuRequested: (x, y) => editMenu.popup(editor, x, y)
                    Component.onCompleted: finder.view = editor
                }
                ScrollBar {
                    id: vertical
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.bottom: parent.bottom
                    orientation: Qt.Vertical
                    minimumSize: 0.04
                    policy: size < 1 ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff
                    size: editor.height / Math.max(1, editor.contentHeight)
                    onPositionChanged: if (pressed) editor.scrollY = position * editor.contentHeight
                    Binding on position {
                        value: editor.scrollY / Math.max(1, editor.contentHeight)
                        when: !vertical.pressed
                        restoreMode: Binding.RestoreNone
                    }
                    active: hovered || pressed || scrollFlash.running
                }
                ScrollBar {
                    id: horizontal
                    anchors.left: parent.left
                    anchors.leftMargin: editor.gutterWidth
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    orientation: Qt.Horizontal
                    minimumSize: 0.04
                    policy: size < 1 ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff
                    size: editor.width / Math.max(1, editor.contentWidth)
                    onPositionChanged: if (pressed) editor.scrollX = position * editor.contentWidth
                    Binding on position {
                        value: editor.scrollX / Math.max(1, editor.contentWidth)
                        when: !horizontal.pressed
                        restoreMode: Binding.RestoreNone
                    }
                    active: hovered || pressed || scrollFlash.running
                }
                Timer { id: scrollFlash; interval: 800 }
                Connections {
                    target: editor
                    function onScrolled() { scrollFlash.restart() }
                }
            }

            // Find and replace
            Rectangle {
                objectName: "findBar"
                Layout.fillWidth: true
                Layout.preferredHeight: findLayout.implicitHeight + 16
                visible: win.bar === "find"
                color: theme.colors.lighter_background || theme.background

                // In a narrow window the options get a row of their own.
                GridLayout {
                    id: findLayout
                    anchors.fill: parent
                    anchors.margins: 8
                    columns: 4
                    rowSpacing: 6
                    columnSpacing: 8

                    BarButton {
                        objectName: "replaceToggle"
                        Layout.row: 0
                        Layout.column: 0
                        size: 20
                        text: win.replacing ? "▾" : "▸"
                        tip: qsTr("Replace") + " (Ctrl+H)"
                        onClicked: win.replacing = !win.replacing
                    }
                    BarField {
                        id: findField
                        objectName: "findField"
                        Layout.row: 0
                        Layout.column: 1
                        Layout.fillWidth: true
                        implicitWidth: win.px(120) // whatever the count beside the text takes
                        rightPadding: findCount.text === "" ? 10 : findCount.width + 20
                        hint: qsTr("Find")
                        onTextEdited: finder.pattern = text
                        onEntered: event => event.modifiers & Qt.AltModifier ? finder.selectAll()
                                                                             : finder.next(event.modifiers & Qt.ShiftModifier ? -1 : 1)
                        Keys.onTabPressed: if (win.replacing) replaceField.forceActiveFocus()
                        Keys.onBacktabPressed: if (win.replacing) replaceField.forceActiveFocus()
                        Connections {
                            target: finder
                            function onChanged() { if (findField.text !== finder.pattern) findField.text = finder.pattern }
                        }
                        Label {
                            id: findCount
                            objectName: "findCount"
                            LayoutMirroring.enabled: false // as the field, which reads left to right
                            anchors.right: parent.right
                            anchors.rightMargin: 10
                            anchors.verticalCenter: parent.verticalCenter
                            width: Math.min(implicitWidth, findField.width * 0.6)
                            elide: Text.ElideRight
                            textFormat: Text.PlainText
                            font.pixelSize: win.px(13)
                            color: finder.error !== "" ? (theme.colors.red || theme.foreground)
                                 : win.replaced >= 0 ? theme.foreground : win.dim
                            text: finder.replacing ? qsTr("Replacing… Esc cancels")
                                : finder.error !== "" ? finder.error
                                : win.replaced >= 0 ? qsTr("%Ln replaced", "", win.replaced)
                                : finder.pattern === "" ? ""
                                : finder.busy ? qsTr("Searching…")
                                : finder.count === 0 ? qsTr("Not found")
                                : finder.position > 0 ? qsTr("%1 of %2").arg(win.number(finder.position)).arg(win.number(finder.count) + (finder.more ? "+" : ""))
                                : qsTr("%Ln matches", "", finder.count)
                        }
                    }
                    RowLayout {
                        Layout.row: win.narrow ? 1 : 0
                        Layout.column: win.narrow ? 1 : 2
                        Layout.columnSpan: win.narrow ? 3 : 1
                        spacing: 6
                        BarButton { text: ".*"; checked: finder.regex; tip: qsTr("Regular expression"); onClicked: finder.regex = !finder.regex }
                        BarButton { text: "Aa"; checked: finder.caseSensitive; tip: qsTr("Match case"); onClicked: finder.caseSensitive = !finder.caseSensitive }
                        BarButton { text: "“ ”"; checked: finder.wholeWord; tip: qsTr("Whole words"); onClicked: finder.wholeWord = !finder.wholeWord }
                        BarButton {
                            objectName: "inSelection"
                            text: qsTr("Selection")
                            checked: finder.inSelection
                            enabled: finder.inSelection || editor.selected
                            tip: qsTr("Only in the selection")
                            onClicked: finder.inSelection = !finder.inSelection
                        }
                        BarButton {
                            objectName: "selectAllMatches"
                            text: qsTr("Select all")
                            tip: qsTr("A caret at every match") + " (Alt+Enter)"
                            enabled: finder.count > 0
                            onClicked: finder.selectAll()
                        }
                    }
                    RowLayout {
                        Layout.row: 0
                        Layout.column: 3
                        Layout.alignment: Qt.AlignRight
                        spacing: 6
                        BarButton { objectName: "findPrevious"; text: "↑"; tip: qsTr("Previous") + " (Shift+Enter)"; enabled: finder.count > 0; onClicked: finder.next(-1) }
                        BarButton { objectName: "findNext"; text: "↓"; tip: qsTr("Next") + " (Enter)"; enabled: finder.count > 0; onClicked: finder.next(1) }
                        BarButton { objectName: "findClose"; text: "×"; tip: qsTr("Close") + " (Esc)"; onClicked: win.closeBar() }
                    }

                    BarField {
                        id: replaceField
                        objectName: "replaceField"
                        Layout.row: 2
                        Layout.column: 1
                        Layout.fillWidth: true
                        visible: win.replacing
                        hint: qsTr("Replace with")
                        text: finder.replacement
                        onTextEdited: finder.replacement = text
                        onEntered: event => event.modifiers & Qt.ControlModifier ? finder.replaceAll() : finder.replace()
                        Keys.onTabPressed: findField.forceActiveFocus()
                        Keys.onBacktabPressed: findField.forceActiveFocus()
                    }
                    RowLayout {
                        Layout.row: 2
                        Layout.column: 2
                        Layout.columnSpan: 2
                        visible: win.replacing
                        spacing: 6
                        BarButton {
                            text: qsTr("Replace")
                            tip: "Enter"
                            enabled: finder.count > 0
                            onClicked: finder.replace()
                        }
                        BarButton {
                            text: qsTr("Replace all")
                            tip: "Ctrl+Enter"
                            enabled: finder.count > 0
                            onClicked: finder.replaceAll()
                        }
                    }
                }
            }

            // Filter through a command
            Rectangle {
                objectName: "filterBar"
                Layout.fillWidth: true
                Layout.preferredHeight: filterLayout.implicitHeight + 16
                visible: win.bar === "filter"
                color: theme.colors.lighter_background || theme.background

                ColumnLayout {
                    id: filterLayout
                    anchors.fill: parent
                    anchors.margins: 8
                    spacing: 6

                    RowLayout {
                        spacing: 8
                        Label {
                            text: "|"
                            font.pixelSize: win.px(16)
                            font.bold: true
                            leftPadding: 6
                            color: theme.accent
                        }
                        BarField {
                            id: commandField
                            objectName: "commandField"
                            property int historyAt: -1
                            property string typed: ""
                            Layout.fillWidth: true
                            readOnly: commandFilter.running
                            hint: editor.selectedLines > 0 ? qsTr("Run the selection through a command, like sort | uniq")
                                                           : qsTr("Run the whole text through a command, like sort | uniq")
                            onTextEdited: { historyAt = -1; commandFilter.clearError() }
                            onEntered: event => commandFilter.run(editor, text, event.modifiers & Qt.ControlModifier)
                            // Up and Down go through earlier commands.
                            Keys.onUpPressed: recall(1)
                            Keys.onDownPressed: recall(-1)
                            function recall(by) {
                                const to = Math.min(historyAt + by, commandFilter.history.length - 1)
                                if (to < -1)
                                    return
                                if (historyAt === -1)
                                    typed = text
                                historyAt = to
                                text = to === -1 ? typed : commandFilter.history[to]
                            }
                        }
                        BarButton {
                            visible: commandFilter.running
                            text: qsTr("Cancel")
                            onClicked: commandFilter.cancel()
                        }
                        BarButton {
                            visible: !commandFilter.running
                            text: qsTr("Replace")
                            tip: "Enter"
                            onClicked: commandFilter.run(editor, commandField.text)
                        }
                        BarButton {
                            visible: !commandFilter.running
                            text: qsTr("New tab")
                            tip: "Ctrl+Enter"
                            onClicked: commandFilter.run(editor, commandField.text, true)
                        }
                    }
                    RowLayout {
                        visible: commandFilter.error !== ""
                        spacing: 8
                        Label {
                            objectName: "filterError"
                            Layout.fillWidth: true
                            Layout.maximumHeight: 120
                            clip: true
                            text: commandFilter.error
                            textFormat: Text.PlainText
                            wrapMode: Text.WrapAnywhere
                            font.family: settings.fontFamily || "monospace"
                            font.pixelSize: win.px(13)
                            color: theme.colors.red || theme.foreground
                        }
                        BarButton {
                            Layout.alignment: Qt.AlignTop
                            visible: commandFilter.canUseAnyway
                            text: qsTr("Use the output anyway")
                            onClicked: commandFilter.useAnyway()
                        }
                    }
                }
            }

            // Go to line
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: lineField.implicitHeight + 16
                visible: win.bar === "line"
                color: theme.colors.lighter_background || theme.background
                BarField {
                    id: lineField
                    objectName: "lineField"
                    anchors.fill: parent
                    anchors.margins: 8
                    hint: qsTr("Go to line")
                    inputMethodHints: Qt.ImhDigitsOnly
                    validator: RegularExpressionValidator { regularExpression: /[0-9]{0,15}/ }
                    onEntered: {
                        if (text !== "")
                            editor.goToLine(parseInt(text))
                        win.closeBar()
                    }
                }
            }

            // Status
            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: win.px(26)
                color: theme.colors.dark_background || theme.background

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 16
                    anchors.rightMargin: 16
                    spacing: win.narrow ? 12 : 20

                    StatusText {
                        objectName: "position"
                        text: qsTr("Line %1, column %2").arg(win.number(editor.caretLine)).arg(win.number(editor.caretColumn))
                    }
                    StatusText {
                        visible: editor.columnMode
                        color: theme.accent
                        text: qsTr("Column, %Ln lines", "", editor.selectedLines)
                    }
                    StatusText {
                        objectName: "carets"
                        visible: editor.carets > 1
                        color: theme.accent
                        text: qsTr("%Ln carets", "", editor.carets)
                    }
                    StatusText {
                        objectName: "selected"
                        visible: editor.selectedBytes > 0
                        text: editor.selectedCharacters >= 0 ? qsTr("%Ln characters selected", "", editor.selectedCharacters)
                                                             : qsTr("%Ln bytes selected", "", editor.selectedBytes)
                    }
                    StatusLabel {
                        Layout.fillWidth: true
                        Layout.preferredWidth: 0
                        horizontalAlignment: Text.AlignRight
                        elide: Text.ElideMiddle
                        textFormat: Text.PlainText
                        text: !workspace.current ? ""
                            : workspace.current.loading ? qsTr("Loading…")
                            : workspace.current.saving ? qsTr("Saving…")
                            : commandFilter.running ? qsTr("Running… Esc cancels")
                            : workspace.current.path
                    }
                    StatusLabel { visible: workspace.current !== null && workspace.current.crlf; text: "CRLF" }
                    StatusButton {
                        objectName: "indentLabel"
                        text: !workspace.current ? ""
                            : (workspace.current.softTabs ? qsTr("Spaces: %1") : qsTr("Tabs: %1")).arg(win.number(workspace.current.tabSize))
                        tip: qsTr("Indentation")
                        onClicked: indentMenu.popup()
                    }
                    StatusButton {
                        objectName: "languageLabel"
                        text: workspace.current && workspace.current.languageName !== "" ? workspace.current.languageName : qsTr("Plain text")
                        tip: qsTr("Language")
                        onClicked: languageMenu.popup()
                    }
                    FooterIcon {
                        objectName: "openButton"
                        shape: "open"
                        tip: qsTr("Open") + " (Ctrl+O)"
                        onClicked: workspace.openDialog()
                    }
                    FooterIcon {
                        objectName: "saveButton"
                        shape: "save"
                        tip: qsTr("Save") + " (Ctrl+S)"
                        enabled: workspace.current !== null && (workspace.current.dirty || workspace.current.path === "")
                        onClicked: workspace.save()
                    }
                    StatusButton {
                        id: viewButton
                        objectName: "viewButton"
                        text: "Aa"
                        font.pixelSize: win.px(14)
                        tip: qsTr("View") + " (Ctrl+,)"
                        onClicked: viewMenu.popup(viewButton, 0, -viewMenu.implicitHeight - 8)
                    }
                    StatusButton {
                        objectName: "shortcutsLabel"
                        text: win.narrow ? "F1" : "F1 " + qsTr("Shortcuts")
                        tip: win.narrow ? qsTr("Shortcuts") : ""
                        onClicked: help.open()
                    }
                }
            }
        }
    }

    component StatusLabel: Label {
        font.pixelSize: win.px(12)
        color: win.dim
    }

    // Gives way to the buttons when there is little room, after the path has.
    component StatusText: StatusLabel {
        Layout.fillWidth: true
        Layout.minimumWidth: 0
        Layout.maximumWidth: Math.ceil(implicitWidth)
        elide: Text.ElideRight
    }

    component StatusButton: StatusLabel {
        id: statusButton
        property string tip: ""
        signal clicked()
        color: statusArea.containsMouse ? theme.foreground : win.dim
        Accessible.role: Accessible.Button
        Accessible.name: tip !== "" ? tip + ": " + text : text
        Accessible.onPressAction: clicked()
        Tip { visible: statusButton.tip !== "" && statusArea.containsMouse; text: statusButton.tip }
        MouseArea {
            id: statusArea
            anchors.fill: parent
            anchors.margins: -5
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: statusButton.clicked()
        }
    }

    component EditItem: MenuItem {
        id: editItem
        property string keys: ""
        // In a menu where some can be ticked, all leave room for it.
        property bool canTick: false
        property bool ticked: false
        implicitWidth: win.px(340)
        implicitHeight: win.px(34)
        Accessible.checkable: canTick
        Accessible.checked: ticked
        contentItem: RowLayout {
            spacing: 0
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true
            opacity: editItem.enabled ? 1 : 0.4
            Label {
                Layout.preferredWidth: win.px(22)
                visible: editItem.canTick
                text: editItem.ticked ? "✓" : ""
                font.pixelSize: win.px(12)
            }
            Label {
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignLeft // which is right when mirrored
                text: editItem.text
                font.pixelSize: win.px(13)
                elide: Text.ElideRight
            }
            Label {
                Layout.leftMargin: 24
                Layout.maximumWidth: win.px(170)
                text: editItem.keys
                elide: Text.ElideRight
                font.pixelSize: win.px(12)
                color: win.dim
            }
        }
        background: Rectangle {
            color: editItem.highlighted ? win.line : "transparent"
        }
    }

    component Rule: MenuSeparator {
        padding: 0
        verticalPadding: 0
        contentItem: Item {
            implicitHeight: 9
            Rectangle { anchors.verticalCenter: parent.verticalCenter; width: parent.width; height: 1; color: win.line }
        }
    }

    component EditMenu: Menu {
        topPadding: 4
        bottomPadding: 4
        margins: 4
        enter: Transition {}
        exit: Transition {}
        background: Rectangle {
            implicitWidth: win.px(340)
            color: theme.background
            border.color: win.line
            radius: theme.radius
        }
    }

    EditMenu {
        id: languageMenu
        objectName: "languageMenu"
        onClosed: editor.forceActiveFocus()
        function choose(id) { workspace.current.chosenLanguage = id }
        function has(id) { return workspace.current !== null && workspace.current.chosenLanguage === id }

        EditItem { canTick: true; text: qsTr("Choose by the file"); ticked: languageMenu.has(""); onTriggered: languageMenu.choose("") }
        EditItem { canTick: true; text: qsTr("Plain text"); ticked: languageMenu.has("plain"); onTriggered: languageMenu.choose("plain") }
        Rule {}
        Instantiator {
            model: workspace.languages
            delegate: EditItem {
                required property var modelData
                canTick: true
                text: modelData.name
                ticked: languageMenu.has(modelData.id)
                onTriggered: languageMenu.choose(modelData.id)
            }
            onObjectAdded: (index, object) => languageMenu.insertItem(index + 3, object)
            onObjectRemoved: (index, object) => languageMenu.removeItem(object)
        }
    }

    // What Tab puts in. It changes nothing that is there already.
    EditMenu {
        id: indentMenu
        objectName: "indentMenu"
        onClosed: editor.forceActiveFocus()

        EditItem {
            canTick: true
            text: qsTr("Choose by the file")
            ticked: workspace.current !== null && workspace.current.chosenIndent === 0
            onTriggered: workspace.current.chosenIndent = 0
        }
        Rule {}
        Instantiator {
            model: [2, 4, 8, -2, -4, -8]
            delegate: EditItem {
                required property int modelData
                canTick: true
                text: (modelData > 0 ? qsTr("Spaces: %1") : qsTr("Tabs: %1")).arg(win.number(Math.abs(modelData)))
                ticked: workspace.current !== null && workspace.current.chosenIndent === modelData
                onTriggered: workspace.current.chosenIndent = modelData
            }
            onObjectAdded: (index, object) => indentMenu.insertItem(index + 2, object)
            onObjectRemoved: (index, object) => indentMenu.removeItem(object)
        }
    }

    // How all texts look.
    EditMenu {
        id: viewMenu
        objectName: "viewMenu"
        property bool toFont: false // opens once the menu has given the keyboard back
        onAboutToShow: toFont = false
        onClosed: {
            editor.forceActiveFocus()
            if (toFont)
                fontPicker.open()
        }

        EditItem {
            objectName: "fontItem"
            canTick: true
            text: qsTr("Font")
            keys: fontPicker.nameOf(settings.fontFamily)
            onTriggered: viewMenu.toFont = true
        }
        EditItem { canTick: true; text: qsTr("Larger text"); keys: "Ctrl+="; onTriggered: settings.zoom(1) }
        EditItem { canTick: true; text: qsTr("Smaller text"); keys: "Ctrl+-"; onTriggered: settings.zoom(-1) }
        EditItem { canTick: true; text: qsTr("Normal text size"); keys: "Ctrl+0"; onTriggered: settings.zoom(0) }
        Rule {}
        EditItem {
            objectName: "wrapItem"
            canTick: true
            text: qsTr("Wrap long lines")
            keys: "Alt+Z"
            ticked: settings.wrap
            onTriggered: settings.wrap = !settings.wrap
        }
        EditItem {
            objectName: "invisiblesItem"
            canTick: true
            text: qsTr("Show invisible characters")
            keys: "Ctrl+Shift+I"
            ticked: settings.invisibles
            onTriggered: settings.invisibles = !settings.invisibles
        }
    }

    EditMenu {
        id: editMenu
        objectName: "editMenu"
        // The filter takes the keyboard once the menu has given it back.
        property bool filter: false
        readonly property bool editable: workspace.current !== null && workspace.current.editable
        onAboutToShow: filter = false
        onClosed: {
            editor.forceActiveFocus()
            if (filter)
                win.openBar("filter")
        }

        EditItem { text: qsTr("Undo"); keys: "Ctrl+Z"; enabled: editor.canUndo; onTriggered: editor.undo() }
        EditItem { text: qsTr("Redo"); keys: "Ctrl+Shift+Z"; enabled: editor.canRedo; onTriggered: editor.redo() }
        Rule {}
        EditItem { text: qsTr("Cut"); keys: "Ctrl+X"; enabled: editor.selected && editMenu.editable; onTriggered: editor.cut() }
        EditItem { text: qsTr("Copy"); keys: "Ctrl+C"; enabled: editor.selected; onTriggered: editor.copy() }
        EditItem { text: qsTr("Paste"); keys: "Ctrl+V"; enabled: editMenu.editable; onTriggered: editor.paste() }
        EditItem { text: qsTr("Select all"); keys: "Ctrl+A"; onTriggered: editor.selectAll() }
        Rule {}
        EditItem { text: qsTr("Comment or uncomment"); keys: "Ctrl+/"; enabled: editMenu.editable; onTriggered: editor.toggleComment() }
        EditItem {
            objectName: "filterItem"
            text: qsTr("Filter through a command")
            keys: "Ctrl+|"
            onTriggered: editMenu.filter = true
        }
    }

    // The fonts to choose from. The text shows the one it is on: Enter or a
    // click keeps it, and closing any other way goes back.
    Popup {
        id: fontPicker
        objectName: "fontPicker"
        property string family: ""
        property var families: []
        property var rows: []
        property var pointer: null // where the mouse last was
        x: win.rightToLeft ? 24 : win.width - width - 24
        y: win.height - height - win.px(26) - 8
        width: win.px(320)
        height: Math.min(win.px(440), win.height - win.px(26) - 16)
        padding: 8
        modal: true
        dim: false
        focus: true
        enter: Transition {}
        exit: Transition {}
        background: Rectangle {
            color: theme.background
            border.color: win.line
            radius: theme.radius
        }
        onAboutToShow: {
            const all = fonts.monospace()
            const set = settings.fontFamily
            // One that is set but not installed is still what is set.
            if (set !== "" && !all.includes(set))
                all.unshift(set)
            families = [""].concat(all)
            pointer = null
            family = set
            fontField.text = ""
            filter()
        }
        onOpened: fontField.forceActiveFocus()
        onClosed: editor.forceActiveFocus()

        function nameOf(family) { return family === "" ? qsTr("The desktop's font") : family }
        function filter() {
            const words = fontField.text.toLowerCase().split(" ")
            rows = families.filter(f => words.every(word => nameOf(f).toLowerCase().includes(word)))
            show(Math.max(0, rows.indexOf(family)))
        }
        function show(index) {
            if (rows.length === 0) {
                family = settings.fontFamily
                return
            }
            fontList.currentIndex = Math.max(0, Math.min(index, rows.length - 1))
            fontList.positionViewAtIndex(fontList.currentIndex, ListView.Contain)
            family = rows[fontList.currentIndex]
        }
        function keep() {
            if (rows.length === 0)
                return
            settings.fontFamily = family
            close()
        }

        contentItem: ColumnLayout {
            spacing: 8
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            BarField {
                id: fontField
                objectName: "fontField"
                Layout.fillWidth: true
                hint: qsTr("Find a font")
                onTextEdited: fontPicker.filter()
                Keys.onUpPressed: fontPicker.show(fontList.currentIndex - 1)
                Keys.onDownPressed: fontPicker.show(fontList.currentIndex + 1)
                onEntered: fontPicker.keep()
                Keys.onPressed: event => {
                    if (event.key !== Qt.Key_PageUp && event.key !== Qt.Key_PageDown)
                        return
                    const page = Math.max(1, Math.floor(fontList.height / win.px(34)) - 1)
                    fontPicker.show(fontList.currentIndex + (event.key === Qt.Key_PageUp ? -page : page))
                    event.accepted = true
                }
            }
            ListView {
                id: fontList
                objectName: "fontList"
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                highlightMoveDuration: 0
                model: fontPicker.rows
                ScrollBar.vertical: ScrollBar {}

                delegate: Rectangle {
                    id: fontRow
                    required property int index
                    required property string modelData
                    width: ListView.view.width
                    height: win.px(34)
                    color: ListView.isCurrentItem ? win.line : "transparent"
                    Label {
                        anchors.left: parent.left
                        anchors.right: fontMark.left
                        anchors.leftMargin: 10
                        anchors.rightMargin: 8
                        anchors.verticalCenter: parent.verticalCenter
                        text: fontPicker.nameOf(fontRow.modelData)
                        font.family: fontRow.modelData || "monospace"
                        font.pixelSize: win.px(14)
                        elide: Text.ElideRight
                    }
                    Label {
                        id: fontMark
                        anchors.right: parent.right
                        anchors.rightMargin: 14
                        anchors.verticalCenter: parent.verticalCenter
                        text: fontRow.modelData === settings.fontFamily ? "✓" : ""
                        font.pixelSize: win.px(12)
                        color: win.dim
                    }
                    MouseArea {
                        anchors.fill: parent
                        hoverEnabled: true
                        // Only when the mouse moves, not when the list does under it.
                        onPositionChanged: mouse => {
                            const at = mapToItem(null, mouse.x, mouse.y)
                            const was = fontPicker.pointer
                            if (was && Math.abs(at.x - was.x) < 1 && Math.abs(at.y - was.y) < 1)
                                return
                            fontPicker.pointer = at
                            if (!was) // it opened under the mouse
                                return
                            if (fontList.currentIndex !== fontRow.index)
                                fontPicker.show(fontRow.index)
                        }
                        onClicked: { fontPicker.show(fontRow.index); fontPicker.keep() }
                    }
                }
            }
            Label {
                Layout.fillWidth: true
                Layout.margins: 10
                visible: fontPicker.rows.length === 0
                text: qsTr("Not found")
                color: win.dim
            }
        }
    }

    component Question: Popup {
        id: question
        property string heading: ""
        property string detail: ""
        property Item safest: null // what Enter does unless another is picked
        default property alias buttons: buttonRow.data
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 24
        // Keys pressed while it fades would be lost, or go to the wrong place.
        enter: Transition {}
        exit: Transition {}
        Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.55) }
        onOpened: if (safest) safest.forceActiveFocus(Qt.TabFocusReason)
        onClosed: editor.forceActiveFocus()
        background: Rectangle {
            color: theme.background
            border.color: win.line
            radius: theme.radius
        }
        ColumnLayout {
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true
            Label {
                Layout.preferredWidth: Math.min(win.px(420), win.width - 80)
                text: question.heading
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                font.pixelSize: win.px(16)
                font.bold: true
            }
            Label {
                Layout.preferredWidth: Math.min(win.px(420), win.width - 80)
                text: question.detail
                wrapMode: Text.Wrap
                color: win.dim
            }
            RowLayout {
                id: buttonRow
                Layout.topMargin: 8
                Layout.alignment: Qt.AlignRight
                spacing: 12
            }
        }
    }

    Question {
        id: closeDialog
        objectName: "closeDialog"
        property Document document: null
        safest: saveButton
        heading: qsTr("Save the changes to %1 before closing?").arg(win.nameOf(document))
        detail: document && workspace.keepsDiscarded(document.path)
                ? qsTr("Without saving, Ctrl+Shift+T can still bring them back for a while.")
                : qsTr("Closing this tab without saving loses them. Quitting keeps them.")
        function discard() { close(); workspace.closeWithoutSaving(document) }
        function save() { close(); workspace.saveAndClose(document) }
        DialogButton { objectName: "discardButton"; text: qsTr("Don't save (D)"); onClicked: closeDialog.discard() }
        DialogButton { text: qsTr("Cancel (Esc)"); onClicked: closeDialog.close() }
        DialogButton { id: saveButton; objectName: "saveAndClose"; text: qsTr("Save (S)"); checked: true; onClicked: closeDialog.save() }
        Shortcut { sequences: ["D", "Alt+D"]; enabled: closeDialog.opened; onActivated: closeDialog.discard() }
        Shortcut { sequences: ["S", "Alt+S"]; enabled: closeDialog.opened; onActivated: closeDialog.save() }
    }

    Question {
        id: overwriteDialog
        objectName: "overwriteDialog"
        property Document document: null
        readonly property bool canLoad: document !== null && document.editable
        safest: keepButton
        heading: qsTr("%1 changed on disk").arg(win.nameOf(document))
        detail: qsTr("Something else wrote to it since you opened it here. Saving now would replace that.")
        function load() { close(); document.loadTheirs() }
        function replace() { close(); workspace.saveAnyway(document) }
        DialogButton { text: qsTr("Load from disk (L)"); enabled: overwriteDialog.canLoad; onClicked: overwriteDialog.load() }
        DialogButton { text: qsTr("Replace it with mine (R)"); onClicked: overwriteDialog.replace() }
        DialogButton { id: keepButton; text: qsTr("Cancel (Esc)"); checked: true; onClicked: overwriteDialog.close() }
        Shortcut { sequences: ["L", "Alt+L"]; enabled: overwriteDialog.opened && overwriteDialog.canLoad; onActivated: overwriteDialog.load() }
        Shortcut { sequences: ["R", "Alt+R"]; enabled: overwriteDialog.opened; onActivated: overwriteDialog.replace() }
    }

    Popup {
        id: help
        objectName: "help"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 24
        enter: Transition {}
        exit: Transition {}
        height: Math.min(implicitHeight, win.height - 32)
        Overlay.modal: Rectangle { color: Qt.rgba(0, 0, 0, 0.55) }
        onOpened: helpFlick.forceActiveFocus()
        onClosed: editor.forceActiveFocus()
        // The window's own shortcuts wait while this is open.
        Shortcut { sequences: ["F1", "Ctrl+?", "Ctrl+Shift+/"]; enabled: help.opened; onActivated: help.close() }
        background: Rectangle {
            color: theme.background
            border.color: win.line
            radius: theme.radius
        }

        component KeyList: Column {
            id: section
            property string heading: ""
            property var keys: []
            spacing: win.px(5)
            Label {
                text: section.heading
                font.bold: true
                font.pixelSize: win.px(13)
                bottomPadding: 2
            }
            Repeater {
                model: section.keys
                delegate: Row {
                    required property var modelData
                    spacing: 12
                    Label {
                        width: win.px(150)
                        text: modelData[0]
                        font.pixelSize: win.px(13)
                        color: theme.accent
                    }
                    Label {
                        width: Math.min(win.px(260), Math.max(win.px(60), win.width - win.px(150) - 12 - 2 * help.padding - 8))
                        text: modelData[1]
                        font.pixelSize: win.px(13)
                        wrapMode: Text.Wrap
                    }
                }
            }
        }

        contentItem: Flickable {
            id: helpFlick
            implicitWidth: helpGrid.implicitWidth
            implicitHeight: helpGrid.implicitHeight
            contentHeight: helpGrid.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            clip: true
            ScrollBar.vertical: ScrollBar {}
            Keys.onUpPressed: contentY = Math.max(0, contentY - 40)
            Keys.onDownPressed: contentY = Math.max(0, Math.min(contentHeight - height, contentY + 40))

            GridLayout {
                id: helpGrid
                columns: win.width > win.px(960) ? 2 : 1
                columnSpacing: 32
                rowSpacing: win.px(16)
                LayoutMirroring.enabled: win.rightToLeft
                LayoutMirroring.childrenInherit: true

                Column {
                    Layout.alignment: Qt.AlignTop
                    spacing: win.px(16)
                    KeyList {
                        heading: qsTr("Files and tabs")
                        keys: [
                            ["Ctrl+N", qsTr("New tab")],
                            ["Ctrl+O", qsTr("Open")],
                            ["Ctrl+S", qsTr("Save (Shift: save as)")],
                            ["Ctrl+W", qsTr("Close the tab")],
                            ["Ctrl+Shift+T", qsTr("Open the last closed tab again")],
                            ["Ctrl+PgUp PgDn", qsTr("Switch tabs (Shift: move the tab)")],
                            ["Ctrl+1 … 9", qsTr("Go to a tab")],
                            ["Ctrl+Q", qsTr("Quit, keeping unsaved work")]
                        ]
                    }
                    KeyList {
                        heading: qsTr("Editing")
                        keys: [
                            ["Ctrl+Z", qsTr("Undo (Shift: redo)")],
                            ["Tab", qsTr("Indent (Shift: outdent)")],
                            ["Ctrl+/", qsTr("Comment or uncomment")],
                            ["Alt+↑ ↓", qsTr("Move lines")],
                            ["Ctrl+Shift+D", qsTr("Duplicate the line or selection")],
                            ["Ctrl+|", qsTr("Filter through a command")]
                        ]
                    }
                }
                Column {
                    Layout.alignment: Qt.AlignTop
                    spacing: win.px(16)
                    KeyList {
                        heading: qsTr("Finding")
                        keys: [
                            ["Ctrl+F", qsTr("Find")],
                            ["Ctrl+H", qsTr("Find and replace")],
                            ["F3, Ctrl+G", qsTr("Find next (Shift: previous)")],
                            ["Ctrl+Alt+F", qsTr("Select everything found")],
                            ["Ctrl+L", qsTr("Go to line")]
                        ]
                    }
                    KeyList {
                        heading: qsTr("Columns and carets")
                        keys: [
                            ["Ctrl+D", qsTr("Select the word, then the next one like it")],
                            ["Ctrl+click", qsTr("Add a caret, or take it away")],
                            ["Shift, Shift", qsTr("Drop the last selection, or all carets but the first")],
                            ["Alt+drag", qsTr("Select a column")],
                            ["Alt+Shift+arrows", qsTr("Grow a column")],
                            ["Alt+C", qsTr("Turn a selection into a column and back")],
                            ["← →", qsTr("Turn a column into carets")]
                        ]
                    }
                    KeyList {
                        heading: qsTr("View")
                        keys: [
                            ["Ctrl+,", qsTr("Font, text size and more")],
                            ["Ctrl+= − 0", qsTr("Text size")],
                            ["Alt+Z", qsTr("Wrap long lines")],
                            ["Ctrl+Shift+I", qsTr("Show invisible characters")]
                        ]
                    }
                    Label {
                        objectName: "version"
                        text: "Galley " + Application.version
                        textFormat: Text.PlainText
                        font.pixelSize: win.px(12)
                        color: win.dim
                    }
                }
            }
        }
    }
}
