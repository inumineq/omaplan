import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// The models are registered from C++ (registerQmlTypes), so qmllint cannot see them.
import Omaplan as Plan // qmllint disable import

// Overview: overdue tasks first, then today and the next 7 days, then open
// tasks without a date.
Item {
    id: view
    readonly property bool canPage: false
    function taskIds() { return overview.ids() }
    function page(step) {}
    function goToday() {}

    readonly property var today: Fmt.today

    Plan.OverviewModel { // qmllint disable import
        id: overview
        sourceModel: planModel
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 20
        anchors.topMargin: 16
        spacing: 10

        RowLayout {
            Layout.fillWidth: true
            Layout.maximumWidth: 860
            Layout.alignment: Qt.AlignHCenter
            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                text: Fmt.capitalize(Fmt.dayLong(view.today))
                color: theme.foreground
                font.pixelSize: Math.round(22 * theme.textScale)
                font.bold: true
            }
            Item { Layout.fillWidth: true }
            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                text: qsTr("Week %1").arg(Fmt.isoWeek(view.today))
                color: theme.muted
                font.pixelSize: Math.round(13 * theme.textScale)
            }
        }

        ListView {
            id: list
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.maximumWidth: 860
            Layout.alignment: Qt.AlignHCenter
            clip: true
            spacing: 2
            model: overview
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: ScrollBar {}
            currentIndex: overview.ids().indexOf(win.selectedId)
            highlightFollowsCurrentItem: false
            onCurrentIndexChanged: if (currentIndex >= 0) positionViewAtIndex(currentIndex, ListView.Contain)

            section.property: "agendaSection"
            section.delegate: Item {
                id: header
                required property string section
                width: ListView.view.width
                height: label.implicitHeight + 22
                readonly property bool overdue: section === "overdue"
                readonly property var day: Fmt.fromIso(section)
                // Today and tomorrow also give the date, quieter. Two plain
                // texts, so nothing in the heading is read as markup.
                Row {
                    id: label
                    anchors.bottom: parent.bottom
                    anchors.bottomMargin: 6
                    anchors.left: parent.left
                    anchors.leftMargin: 4
                    spacing: Math.round(12 * theme.textScale)
                    Text {
                        font.family: theme.fontFamily
                        textFormat: Text.PlainText
                        font.pixelSize: Math.round(13 * theme.textScale)
                        font.bold: true
                        color: header.overdue ? theme.danger : theme.accentText
                        text: {
                            void Fmt.lang // Fmt's words follow a language switch
                            if (header.overdue)
                                return qsTr("Overdue")
                            if (header.section === "none")
                                return qsTr("No date")
                            return Fmt.relativeDay(header.day, view.today)
                        }
                    }
                    Text {
                        font.family: theme.fontFamily
                        textFormat: Text.PlainText
                        font.pixelSize: Math.round(13 * theme.textScale)
                        font.bold: true
                        color: theme.muted
                        visible: text !== ""
                        text: header.overdue || header.section === "none" || Fmt.daysBetween(view.today, header.day) > 1
                              ? "" : Fmt.dayLong(header.day)
                    }
                }
                Rectangle {
                    anchors.bottom: parent.bottom
                    width: parent.width
                    height: 1
                    color: header.overdue ? Qt.alpha(theme.danger, 0.4) : theme.border
                }
            }

            delegate: TaskRow {
                width: ListView.view.width
                taskId: model.taskId
                title: model.title
                status: model.status
                project: model.project
                priority: model.priority
                start: model.start
                startHasTime: model.startHasTime
                durationMinutes: model.durationMinutes
                deadline: model.deadline
                deadlineHasTime: model.deadlineHasTime
                repeatText: model.repeatText
                // Overdue rows say which day they belonged to.
                showDate: model.agendaSection === "overdue"
            }
        }
    }

    EmptyState {
        anchors.centerIn: parent
        visible: list.count === 0
        title: qsTr("Nothing planned for the next 7 days")
    }
}
