import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts


// One engine's answer inside ProposalView: waiting, an error with the raw
// response, or the editable tasks.
Rectangle {
    id: column
    property int col: 0
    property var view
    readonly property var info: view.columns[col] || ({ state: "waiting", tasks: [], unclear: [] })
    readonly property bool chosen: view.comparing && view.selected === col

    radius: Math.min(6, theme.radius)
    color: theme.background
    border.color: chosen ? theme.accent : theme.border
    border.width: chosen ? 2 : 1

    TapHandler { onTapped: if (column.view.comparing) column.view.selected = column.col }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 12
        spacing: 8

        RowLayout {
            Layout.fillWidth: true
            visible: column.view.comparing || column.info.state === "error"
            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                text: column.info.engine || ""
                color: column.chosen ? theme.accentText : theme.foreground
                font.bold: true
                font.pixelSize: Math.round(14 * theme.textScale)
            }
            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                text: column.info.state === "ready" ? qsTr("%n tasks", "", column.info.tasks.length)
                    : column.info.state === "error" ? qsTr("failed") : qsTr("working…")
                color: column.info.state === "error" ? theme.danger : theme.muted
                font.pixelSize: Math.round(12 * theme.textScale)
            }
            Item { Layout.fillWidth: true }
            Text {
                textFormat: Text.PlainText
                visible: column.view.comparing && column.info.state === "ready"
                text: qsTr("Ctrl+%1 approve").arg(column.col + 1)
                color: theme.muted
                font.pixelSize: Math.round(11 * theme.textScale)
                font.family: theme.fontFamily
            }
        }

        // Waiting for the engine.
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: column.info.state === "waiting"
            Item { Layout.fillHeight: true }
            BusyIndicator { Layout.alignment: Qt.AlignHCenter; running: parent.visible }
            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("Waiting for %1…").arg(column.info.engine)
                color: theme.muted
            }
            Item { Layout.fillHeight: true }
        }

        // The engine failed: what went wrong, including its raw answer.
        ScrollView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: column.info.state === "error"
            clip: true
            TextArea {
                selectedTextColor: theme.accentForeground
                text: column.info.error || ""
                readOnly: true
                selectByMouse: true
                wrapMode: TextArea.Wrap
                color: theme.foreground
                font.family: theme.fontFamily
                font.pixelSize: Math.round(12 * theme.textScale)
                background: null
            }
        }

        // The tasks, editable. A proposal is at most a few tasks, so every
        // card exists at once (a ListView builds only those in view, and Tab
        // or Ctrl+N would reach for fields that are not there); the field
        // with the focus is scrolled into view.
        Flickable {
            id: tasks
            objectName: "proposalTasks:" + column.col
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: column.info.state === "ready"
            clip: true
            contentHeight: taskColumn.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar {}

            function reveal(item) {
                let inside = item
                while (inside && inside !== taskColumn)
                    inside = inside.parent
                if (!inside)
                    return
                const r = item.mapToItem(taskColumn, 0, 0, item.width, item.height)
                const margin = 8
                if (r.y - margin < contentY)
                    contentY = Math.max(0, r.y - margin)
                else if (r.y + r.height + margin > contentY + height)
                    contentY = Math.min(Math.max(0, contentHeight - height), r.y + r.height + margin - height)
            }
            Connections {
                target: tasks.Window.window
                function onActiveFocusItemChanged() { tasks.reveal(tasks.Window.activeFocusItem) }
            }
            // A new card gets the focus before the column has laid it out.
            onContentHeightChanged: Qt.callLater(reveal, Window.activeFocusItem)

            ColumnLayout {
                id: taskColumn
                width: tasks.width - 8
                spacing: 8
                Repeater {
                    model: column.info.tasks.slice()
                    delegate: ProposalTask {
                        required property int index
                        required property var modelData
                        Layout.fillWidth: true
                        view: column.view
                        col: column.col
                        taskIndex: index
                        task: modelData
                    }
                }
                Item {
                    Layout.fillWidth: true
                    Layout.preferredHeight: Math.round(44 * theme.textScale)
                    HeaderButton {
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("+ Add task")
                        keyHint: "Ctrl+N"
                        keyInline: true
                        onClicked: column.view.addTask(column.col)
                    }
                }
            }
        }

        Text {
            textFormat: Text.PlainText
            font.family: theme.fontFamily
            Layout.fillWidth: true
            visible: column.info.state === "ready" && (column.info.unclear || []).length > 0
            text: qsTr("Not understood: %1").arg((column.info.unclear || []).join(" · "))
            color: theme.muted
            wrapMode: Text.Wrap
            font.pixelSize: Math.round(12 * theme.textScale)
        }
    }
}
