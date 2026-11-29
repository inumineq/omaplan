import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts


ApplicationWindow {
    id: win
    width: 1180
    height: 760
    minimumWidth: 760
    minimumHeight: 520
    visible: true
    title: "Omaplan"
    color: theme.background
    // Controls and popups inherit the window's font; plain Text items bind
    // theme.fontFamily themselves.
    font.family: theme.fontFamily

    Material.theme: theme.dark ? Material.Dark : Material.Light
    Material.accent: theme.accent
    Material.foreground: theme.foreground
    Material.background: theme.surface
    Material.roundedScale: theme.radius
    // A change from another process shows as it happens; coming back to the
    // window looks once more, whatever the file system said meanwhile.
    onActiveChanged: if (active) planModel.checkExternalChanges()

    // 0 = Overblik, 1 = Kalender, 2 = Liste, 3 = Tidslinje
    property int currentView: 0
    property string calendarMode: "week" // "week" | "month"
    property string selectedId: ""
    property bool helpVisible: false
    // Any overlay that takes the keyboard: the view keys are off meanwhile,
    // so typing "q" or "2" in a text field never quits or switches view.
    readonly property bool modal: helpVisible || settingsPanel.visible || inputOverlay.visible || proposalView.visible || editor.visible || confirm.visible
    // When an overlay closes, the keyboard goes back to the window. A hidden
    // text field that kept focus would otherwise swallow j, x, n, Ctrl+Z.
    onModalChanged: if (!modal) keySink.forceActiveFocus()

    // Work that lives only in the window: a draft kept in the input, an
    // edited task, a proposal. Quitting (q, or the window manager closing
    // the window) asks first, and keeping it is the default.
    readonly property bool hasUnsavedWork: inputOverlay.hasDraft || editor.dirty || proposalView.hasProposal
    property bool quitConfirmed: false
    onClosing: close => {
        if (!hasUnsavedWork || quitConfirmed)
            return
        close.accepted = false
        const lost = []
        if (proposalView.hasProposal)
            lost.push(qsTr("The AI proposal is not added."))
        if (editor.dirty)
            lost.push(qsTr("Your changes to the task are not saved."))
        if (inputOverlay.hasDraft)
            lost.push(qsTr("The text you wrote for new tasks is lost."))
        confirm.ask(qsTr("Quit Omaplan?"), lost.join("\n"), qsTr("Quit"), qsTr("Keep working"), () => {
            win.quitConfirmed = true
            win.close()
        })
    }

    readonly property var views: [overviewView, calendarView, listView, ganttView]
    readonly property var currentViewItem: views[currentView]

    // Short message at the bottom: live changes, undo, and every error from
    // an action, so nothing fails silently.
    function notify(text, isError) {
        toast.text = text
        toast.isError = !!isError
        toastTimer.interval = isError ? 10000 : 4000 // Hype's timings
        toastTimer.restart()
    }
    // Shows the error of a failed action; returns whether it succeeded.
    function check(result) {
        if (!result.ok)
            notify(result.error, true)
        return result.ok
    }

    function openSettings() {
        helpVisible = false
        settingsPanel.open()
    }
    function openInput() {
        if (!modal)
            inputOverlay.open()
    }
    // A ghost, a future occurrence of a repeating task (PlanModel::ghosts),
    // has an id "<task id>#<n>"; it opens the task it repeats.
    function taskOfId(id) {
        const hash = id.indexOf("#")
        return hash < 0 ? id : id.slice(0, hash)
    }
    function editTask(id) {
        if (id !== "")
            editor.openTask(taskOfId(id))
    }
    function newTask(fields) {
        editor.openNew(fields || {})
    }

    // Keyboard selection walks the current view's tasks in display order.
    function selectStep(step) {
        const ids = currentViewItem.taskIds()
        if (ids.length === 0)
            return
        let i = ids.indexOf(selectedId)
        i = i < 0 ? (step > 0 ? 0 : ids.length - 1) : Math.max(0, Math.min(ids.length - 1, i + step))
        selectedId = ids[i]
    }
    // The selected task for x, d and Shift+arrows; a ghost is read-only and
    // says so.
    function selectedTask() {
        if (selectedId === "")
            return null
        if (taskOfId(selectedId) !== selectedId) {
            notify(qsTr("A future occurrence: Enter opens the task it repeats"))
            return null
        }
        const r = actions.guiTask(selectedId)
        return r.ok ? r.payload.task : null
    }
    function toggleDone() {
        const t = selectedTask()
        if (t)
            check(actions.guiSetDone(t.id, t.status !== "done"))
    }
    // Deleting a repeating task ends its series: the rule lives on the task.
    function notifyDeleted(title, repeated) {
        notify(repeated ? qsTr("Deleted “%1” and its repeat rule · Ctrl+Z brings it back").arg(title)
                        : qsTr("Deleted “%1” · Ctrl+Z brings it back").arg(title))
    }
    function deleteSelected() {
        const t = selectedTask()
        if (t && check(actions.guiRemove(t.id)))
            notifyDeleted(t.title, !!t.repeat)
    }
    // Shift+arrows: a day left/right, or a quarter hour up/down for a task
    // with a time. An unscheduled task lands on today, or in the calendar on
    // the first day shown when today is not.
    function nudge(days, minutes) {
        const t = selectedTask()
        if (!t)
            return
        const landing = currentView === 1 ? calendarView.landingDay() : Fmt.startOfDay(new Date())
        const base = t.start !== "" ? Fmt.fromIso(t.start) : landing
        let hasTime = t.start_has_time
        if (minutes !== 0 && !hasTime) {
            base.setHours(9, 0)
            hasTime = true
            minutes = 0
        }
        const when = t.start === "" && days !== 0 ? base : Fmt.addDays(base, days)
        when.setMinutes(when.getMinutes() + minutes)
        check(actions.guiMove(t.id, when, hasTime))
    }
    function undo() {
        const r = actions.guiUndo()
        if (check(r))
            notify(r.payload.count > 1 ? qsTr("Undone (%1 changes)").arg(r.payload.count) : qsTr("Undone"))
    }
    function redo() {
        const r = actions.guiRedo()
        if (check(r))
            notify(r.payload.count > 1 ? qsTr("Redone (%1 changes)").arg(r.payload.count) : qsTr("Redone"))
    }

    // --- Keys -------------------------------------------------------------
    // Every key also shows in the ? overlay (HelpOverlay.qml).
    Shortcut { sequence: "1"; enabled: !win.modal; onActivated: win.currentView = 0 }
    Shortcut { sequence: "2"; enabled: !win.modal; onActivated: win.currentView = 1 }
    Shortcut { sequence: "3"; enabled: !win.modal; onActivated: win.currentView = 2 }
    Shortcut { sequence: "4"; enabled: !win.modal; onActivated: win.currentView = 3 }
    Shortcut { sequences: ["?", "Shift+?"]; enabled: !inputOverlay.visible && !proposalView.visible && !editor.visible
                                                     && !settingsPanel.visible
        onActivated: win.helpVisible = !win.helpVisible }
    Shortcut { sequences: [",", "Ctrl+,"]; enabled: !win.modal || win.helpVisible; onActivated: win.openSettings() }
    Shortcut { sequence: "Esc"; enabled: win.helpVisible; onActivated: win.helpVisible = false }
    Shortcut { sequence: "q"; enabled: !win.modal; onActivated: win.close() }
    Shortcut { sequences: ["n", "Space"]; enabled: !win.modal; onActivated: win.openInput() }
    Shortcut { sequence: "a"; enabled: !win.modal; onActivated: win.newTask({}) }
    Shortcut { sequences: [StandardKey.Undo]; enabled: !win.modal; onActivated: win.undo() }
    Shortcut { sequences: ["Ctrl+Shift+Z", "Ctrl+Y"]; enabled: !win.modal; onActivated: win.redo() }

    Shortcut { sequences: ["j", "Down"]; enabled: !win.modal; onActivated: win.selectStep(1) }
    Shortcut { sequences: ["k", "Up"]; enabled: !win.modal; onActivated: win.selectStep(-1) }
    Shortcut { sequence: "x"; enabled: !win.modal && win.selectedId !== ""; onActivated: win.toggleDone() }
    Shortcut { sequences: ["e", "Return", "Enter"]; enabled: !win.modal && win.selectedId !== ""
        onActivated: win.editTask(win.selectedId) }
    Shortcut { sequences: ["Delete", "d"]; enabled: !win.modal && win.selectedId !== ""; onActivated: win.deleteSelected() }
    Shortcut { sequence: "Shift+Left"; enabled: !win.modal && win.selectedId !== ""; onActivated: win.nudge(-1, 0) }
    Shortcut { sequence: "Shift+Right"; enabled: !win.modal && win.selectedId !== ""; onActivated: win.nudge(1, 0) }
    Shortcut { sequence: "Shift+Up"; enabled: !win.modal && win.selectedId !== ""; onActivated: win.nudge(0, -15) }
    Shortcut { sequence: "Shift+Down"; enabled: !win.modal && win.selectedId !== ""; onActivated: win.nudge(0, 15) }

    Shortcut { sequences: ["h", "Left"]; enabled: !win.modal && win.currentViewItem.canPage; onActivated: win.currentViewItem.page(-1) }
    Shortcut { sequences: ["l", "Right"]; enabled: !win.modal && win.currentViewItem.canPage; onActivated: win.currentViewItem.page(1) }
    Shortcut { sequence: "t"; enabled: !win.modal && win.currentViewItem.canPage; onActivated: win.currentViewItem.goToday() }
    Shortcut { sequence: "w"; enabled: !win.modal && win.currentView === 1; onActivated: win.calendarMode = "week" }
    Shortcut { sequence: "m"; enabled: !win.modal && win.currentView === 1; onActivated: win.calendarMode = "month" }
    Shortcut { sequence: "u"; enabled: !win.modal && win.currentView === 1 && win.calendarMode === "week"
        onActivated: calendarView.toggleUndated() }
    Shortcut { sequence: "g"; enabled: !win.modal && win.currentView === 2; onActivated: listView.cycleGrouping() }
    Shortcut { sequence: "f"; enabled: !win.modal && win.currentView === 2; onActivated: listView.cycleProjectFilter() }
    Shortcut { sequence: "s"; enabled: !win.modal && win.currentView === 2; onActivated: listView.cycleStatusFilter() }
    Shortcut { sequences: ["+", "="]; enabled: !win.modal && win.currentView === 3; onActivated: ganttView.zoom(-1) }
    Shortcut { sequence: "-"; enabled: !win.modal && win.currentView === 3; onActivated: ganttView.zoom(1) }

    // --- Header: the four views as tabs, the main action and a quiet ? -------
    // One bar in the window's own colour with a 1 px divider, as in Folio.
    header: Rectangle {
        // The header sits outside keySink, so it mirrors on its own.
        LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true
        height: 48
        color: theme.background
        Rectangle { anchors.bottom: parent.bottom; width: parent.width; height: 1; color: theme.border }

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 12
            anchors.rightMargin: 12
            spacing: 4

            Repeater {
                model: [qsTr("Overview"), qsTr("Calendar"), qsTr("List"), qsTr("Timeline")]
                delegate: AbstractButton {
                    id: tab
                    required property int index
                    required property string modelData
                    Layout.fillHeight: true
                    focusPolicy: Qt.NoFocus
                    onClicked: win.currentView = index
                    contentItem: RowLayout {
                        spacing: 6
                        Text {
                            textFormat: Text.PlainText
                            text: tab.index + 1
                            color: theme.muted
                            font.pixelSize: Math.round(11 * theme.textScale)
                            font.family: theme.fontFamily
                        }
                        Text {
                            textFormat: Text.PlainText
                            font.family: theme.fontFamily
                            text: tab.modelData
                            color: win.currentView === tab.index ? theme.foreground : theme.muted
                            font.pixelSize: Math.round(14 * theme.textScale)
                            font.bold: win.currentView === tab.index
                        }
                    }
                    leftPadding: 10
                    rightPadding: 10
                    background: Rectangle {
                        color: tab.hovered ? theme.raised : "transparent"
                        Rectangle {
                            anchors.bottom: parent.bottom
                            width: parent.width
                            height: 2
                            color: theme.accent
                            visible: win.currentView === tab.index
                        }
                    }
                }
            }
            Item { Layout.fillWidth: true }
            HeaderButton {
                text: qsTr("New task")
                keyHint: "n"
                primary: true
                onClicked: win.openInput()
            }
            // The settings behind a quiet gear, beside the ?.
            AbstractButton {
                id: settingsButton
                Layout.leftMargin: 6
                focusPolicy: Qt.NoFocus
                implicitWidth: 24
                implicitHeight: 24
                onClicked: settingsPanel.visible ? settingsPanel.closeRequested() : win.openSettings()
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: qsTr("Settings") + " (,)"
                // A small gear drawn in the theme's colours (the ⚙ glyph
                // comes out as a colour emoji in many fonts).
                contentItem: Item {
                    id: gear
                    readonly property color ink: settingsButton.hovered ? theme.foreground : theme.muted
                    Repeater {
                        model: 4
                        delegate: Rectangle {
                            required property int index
                            anchors.centerIn: parent
                            width: 2.5
                            height: 13
                            radius: 1
                            rotation: index * 45
                            color: gear.ink
                        }
                    }
                    Rectangle {
                        anchors.centerIn: parent
                        width: 9
                        height: 9
                        radius: 4.5
                        color: gear.ink
                    }
                    Rectangle {
                        anchors.centerIn: parent
                        width: 3.5
                        height: 3.5
                        radius: 1.75
                        color: settingsButton.hovered ? theme.raised : theme.background
                    }
                }
                background: Rectangle {
                    radius: width / 2
                    color: settingsButton.hovered ? theme.raised : "transparent"
                    border.color: theme.border
                }
            }
            // The shortcuts behind a small ?, like Omacut's and Folio's.
            AbstractButton {
                id: helpButton
                Layout.leftMargin: 6
                focusPolicy: Qt.NoFocus
                implicitWidth: 24
                implicitHeight: 24
                onClicked: win.helpVisible = !win.helpVisible
                ToolTip.visible: hovered
                ToolTip.delay: 600
                ToolTip.text: qsTr("Keyboard shortcuts") + " (?)"
                contentItem: Text {
                    textFormat: Text.PlainText
                    font.family: theme.fontFamily
                    text: "?"
                    color: helpButton.hovered ? theme.foreground : theme.muted
                    font.pixelSize: Math.round(13 * theme.textScale)
                    font.bold: true
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
                background: Rectangle {
                    radius: width / 2
                    color: helpButton.hovered ? theme.raised : "transparent"
                    border.color: theme.border
                }
            }
        }
    }

    // Right-to-left languages mirror the window; main.cpp sets the
    // application's layout direction.
    Item {
        id: keySink
        focus: true
        anchors.fill: parent
        LayoutMirroring.enabled: Application.layoutDirection === Qt.RightToLeft
        LayoutMirroring.childrenInherit: true

        ColumnLayout {
            anchors.fill: parent
            spacing: 0

            // The plan could not be read: say so instead of showing an empty
            // plan. Nor could plan.json be written: the read-only edition is
            // going stale. (The panel tests run the window without a
            // snapshotter.)
            Rectangle {
                Layout.fillWidth: true
                visible: errorText.text !== ""
                implicitHeight: errorText.implicitHeight + 20
                color: Qt.alpha(theme.danger, 0.18)
                border.color: theme.danger
                Text {
                    textFormat: Text.PlainText
                    id: errorText
                    font.family: theme.fontFamily
                    anchors.fill: parent
                    anchors.margins: 10
                    text: {
                        const snapshot = typeof snapshotter !== "undefined" ? snapshotter.error : ""
                        return [planModel.error,
                                snapshot !== "" ? qsTr("The read-only edition is not updated: %1").arg(snapshot) : ""]
                            .filter(line => line !== "").join("\n")
                    }
                    color: theme.foreground
                    wrapMode: Text.Wrap
                }
            }

            StackLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                currentIndex: win.currentView
                OverviewView { id: overviewView }
                PlanCalendar { id: calendarView; mode: win.calendarMode }
                PlanList { id: listView }
                GanttView { id: ganttView }
            }
        }

        HelpOverlay {
            anchors.fill: parent
            visible: win.helpVisible
            onCloseRequested: win.helpVisible = false
        }

        SettingsOverlay {
            id: settingsPanel
            anchors.fill: parent
            onCloseRequested: close()
        }

        InputOverlay {
            id: inputOverlay
            anchors.fill: parent
            onCompareRequested: text => proposalView.startCompare(text)
            onProposalReady: (text, proposal, captureId) => proposalView.openSingle(text, proposal, captureId)
            onProposalFailed: (text, message) => proposalView.showSingleError(text, message)
            onReopenRequested: (text, proposal, captureId, engine) => proposalView.openReopened(text, proposal, captureId, engine)
        }

        ProposalView {
            id: proposalView
            anchors.fill: parent
            onApproved: count => {
                // A reopened proposal has its own text; a different draft
                // in the input stays.
                if (inputOverlay.draft.trim() === proposalView.text.trim())
                    inputOverlay.clearDraft()
                win.notify(count === 1 ? qsTr("1 task added · Ctrl+Z takes it back")
                                       : qsTr("%1 tasks added · Ctrl+Z takes them back").arg(count))
            }
            onDiscarded: win.notify(qsTr("Proposal discarded · n, then Alt+R reopens it"))
            onRetryRequested: text => inputOverlay.open(text)
            onCreateYourselfRequested: text => win.newTask({ "title": text })
        }

        TaskEditor {
            id: editor
            anchors.fill: parent
            onSaved: message => win.notify(message)
            onDeleted: (title, repeated) => win.notifyDeleted(title, repeated)
        }

        // Asks before a proposal, an edited task or a draft is lost; above
        // every overlay.
        ConfirmOverlay {
            id: confirm
            anchors.fill: parent
        }

        // Brief notice when another process (CLI, agent) changed the plan.
        Connections {
            target: planModel
            function onExternalChange(source) {
                const names = { "cli": qsTr("the command line"), "mcp": qsTr("an agent (MCP)"), "gui": qsTr("another window") }
                win.notify(qsTr("Changed from %1").arg(names[source] || source))
                // `omaplan add` stores a proposal that the input can reopen.
                actions.refreshReopenable()
            }
        }

        Rectangle {
            id: toast
            property string text: ""
            property bool isError: false
            anchors.bottom: parent.bottom
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.bottomMargin: 18
            visible: text !== ""
            // A quiet pill like Monologue's: no frame; errors are in red.
            color: theme.raised
            radius: Math.min(4, theme.radius)
            width: Math.min(toastLabel.implicitWidth + 28, parent.width - 48)
            height: toastLabel.implicitHeight + 16
            Text {
                textFormat: Text.PlainText
                id: toastLabel
                font.family: theme.fontFamily
                anchors.fill: parent
                anchors.margins: 8
                anchors.leftMargin: 14
                text: toast.text
                color: toast.isError ? theme.danger : theme.foreground
                font.pixelSize: Math.round(13 * theme.textScale)
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
            }
            MouseArea { anchors.fill: parent; onClicked: toast.text = "" }
        }
        Timer {
            id: toastTimer
            onTriggered: toast.text = ""
        }
    }
}
