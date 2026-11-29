import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// The models are registered from C++ (registerQmlTypes), so qmllint cannot see them.
import Omaplan as Plan // qmllint disable import

// Calendar: week (w) as a time grid and month (m) as cells. Tasks are dragged
// to a new day; in the week also to a new time (a quarter hour at a time) or up
// into the all-day row. h/l or the arrows page, t goes to today. Double-click
// on an empty spot creates a task there. Above the week, the open tasks with
// no date at all (u shows or hides them) can be dragged onto a day or a time.
// A repeating task's later occurrences in the range show as ghosts: muted,
// not draggable; Enter or a double-click opens the task they repeat.
Item {
    id: cal
    property string mode: "week"

    readonly property bool canPage: true
    readonly property var today: Fmt.today
    property var anchorDate: Fmt.startOfDay(new Date())
    readonly property var weekStart: Fmt.weekStartOf(anchorDate)
    readonly property var monthStart: new Date(anchorDate.getFullYear(), anchorDate.getMonth(), 1)
    readonly property var gridStart: Fmt.weekStartOf(monthStart)
    readonly property var rangeStart: mode === "week" ? weekStart : gridStart
    readonly property int rangeDays: mode === "week" ? 7 : 42

    function page(step) {
        anchorDate = mode === "week" ? Fmt.addDays(anchorDate, 7 * step) : Fmt.addMonths(anchorDate, step)
    }
    function goToday() { anchorDate = Fmt.startOfDay(new Date()) }
    // The undated tasks come first: the strip is above the week.
    function taskIds() {
        return (undatedListed ? undated.map(t => t.taskId) : []).concat(datedIds())
    }
    // The tasks in the range in the model's order, each ghost after the
    // tasks that come no later than it.
    function datedIds() {
        const ids = rangeModel.ids()
        if (ghostRows.length === 0)
            return ids
        const when = t => (Fmt.valid(t.start) ? t.start : t.deadline).getTime()
        const rows = rangeModel.rows()
        const out = []
        let g = 0
        const ghosts = ghostRows.slice().sort((a, b) => when(a) - when(b))
        for (let i = 0; i < rows.length; ++i) {
            while (g < ghosts.length && when(ghosts[g]) < when(rows[i]))
                out.push(ghosts[g++].taskId)
            out.push(ids[i])
        }
        return out.concat(ghosts.slice(g).map(t => t.taskId))
    }
    // Where an undated task lands when moved from the keyboard: today, or
    // the first day of the week or month shown when today is not in it.
    function landingDay() {
        const first = mode === "week" ? weekStart : monthStart
        const last = mode === "week" ? Fmt.addDays(weekStart, 6) : new Date(monthStart.getFullYear(), monthStart.getMonth() + 1, 0)
        return today >= first && today <= last ? today : first
    }

    // The open tasks with neither a start nor a deadline (the overview's
    // "No date"), listed above the week; shown or hidden with u, for as long
    // as the window is open.
    Plan.OverviewModel { // qmllint disable import
        id: agendaModel
        sourceModel: planModel
    }
    readonly property var undated: { void agendaModel.revision; return agendaModel.rows().filter(t => t.agendaSection === "none") }
    property bool undatedShown: true
    readonly property bool undatedListed: mode === "week" && undatedShown && undated.length > 0
    function toggleUndated() {
        undatedShown = !undatedShown
        if (!undatedShown && undated.some(t => t.taskId === win.selectedId))
            win.selectedId = ""
    }

    Plan.CalendarModel { // qmllint disable import
        id: rangeModel
        sourceModel: planModel
        from: cal.rangeStart
        to: Fmt.addDays(cal.rangeStart, cal.rangeDays - 1)
    }

    // The later occurrences of the repeating tasks in the range
    // (PlanModel::ghosts, at most a few per task).
    readonly property var ghostRows: { void planModel.revision; return planModel.ghosts(rangeStart, Fmt.addDays(rangeStart, rangeDays - 1)) }

    // The tasks of the visible range, grouped by day index (0 = rangeStart),
    // ghosts after the tasks of their day.
    readonly property var days: {
        void rangeModel.revision
        const out = []
        for (let i = 0; i < rangeDays; ++i)
            out.push({ allDay: [], timed: [] })
        for (const t of rangeModel.rows().concat(ghostRows)) {
            const day = Fmt.valid(t.start) ? t.start : t.deadline
            const i = Fmt.daysBetween(rangeStart, day)
            if (i < 0 || i >= rangeDays)
                continue
            t.deadlineOnly = !Fmt.valid(t.start)
            if (t.startHasTime)
                out[i].timed.push(t)
            else
                out[i].allDay.push(t)
        }
        return out
    }

    // The work planned for each day of the week (dayLoad in task.h): tasks
    // only, so a ghost's hours count once its occurrence is a task.
    readonly property var weekLoads: { void planModel.revision; return planModel.dayLoads(weekStart, 7) }

    // A task's colour: its project's (a palette slot from the settings), else the accent.
    function tintOf(t) { void settings.projectColors; return theme.palette[settings.projectColor(t.project)] || theme.accent }

    function chipText(t) {
        return (t.startHasTime ? Fmt.time(t.start) + "  " : "") + (t.deadlineOnly ? "⚑ " : "") + (t.repeat !== "" ? "↻ " : "") + t.title
    }

    // --- Drag and drop ------------------------------------------------------
    // The task stays in place (dimmed) while a ghost follows the pointer; on
    // release the drop position decides the new day, and in the week grid
    // also the time.
    // A task shown on its deadline (no start) moves its deadline and keeps
    // the deadline's time; it never gains a start.
    function moveTask(task, date, hasTime) {
        if (!task.deadlineOnly) {
            win.check(actions.guiMove(task.taskId, date, hasTime))
            return
        }
        const withTime = hasTime || task.deadlineHasTime
        if (!hasTime && task.deadlineHasTime)
            date.setHours(task.deadline.getHours(), task.deadline.getMinutes())
        win.check(actions.guiEdit(task.taskId, { "deadline": Qt.formatDateTime(date, withTime ? "yyyy-MM-dd HH:mm" : "yyyy-MM-dd") }))
    }
    function drop(task, pointInCal, grabOffset) {
        if (mode === "week") {
            // Above the day headers (the undated strip, the toolbar) is no day.
            if (cal.mapToItem(weekHeader, pointInCal.x, pointInCal.y).y < 0)
                return
            const inGrid = cal.mapToItem(gridContent, pointInCal.x, pointInCal.y)
            const inAllDay = cal.mapToItem(allDayArea, pointInCal.x, pointInCal.y)
            const col = Math.floor((inGrid.x - gutter) / weekCol)
            if (col < 0 || col > 6)
                return
            const date = Fmt.addDays(weekStart, col)
            if (inAllDay.y < allDayArea.height + 4) {
                moveTask(task, date, false)
            } else {
                const top = inGrid.y - grabOffset.y
                const minutes = Math.max(0, Math.min(24 * 60 - 15, Math.round(top / hourHeight * 4) * 15))
                // A JS Date quietly moves a time in the spring daylight saving
                // gap (02:30 becomes 03:30), so the wall-clock time is checked
                // as written, as the command line's move checks it.
                const wallClock = Fmt.isoDay(date) + " " + String(Math.floor(minutes / 60)).padStart(2, "0") + ":"
                                  + String(minutes % 60).padStart(2, "0")
                const parsed = actions.guiParseDate(wallClock)
                if (!parsed.ok) {
                    win.notify(parsed.error, true)
                    return
                }
                date.setHours(Math.floor(minutes / 60), minutes % 60)
                moveTask(task, date, true)
            }
        } else {
            const p = cal.mapToItem(monthGrid, pointInCal.x, pointInCal.y)
            const col = Math.floor(p.x / (monthGrid.width / 7))
            const row = Math.floor(p.y / (monthGrid.height / 6))
            if (col < 0 || col > 6 || row < 0 || row > 5)
                return
            const date = Fmt.addDays(gridStart, row * 7 + col)
            if (task.startHasTime)
                date.setHours(task.start.getHours(), task.start.getMinutes())
            moveTask(task, date, task.startHasTime)
        }
    }

    component Draggable: MouseArea {
        id: dragArea
        property var task
        property point grab
        property bool dragging: false
        preventStealing: true
        hoverEnabled: true
        cursorShape: dragging ? Qt.ClosedHandCursor : Qt.OpenHandCursor
        onPressed: mouse => {
            grab = Qt.point(mouse.x, mouse.y)
            win.selectedId = task.taskId
        }
        onPositionChanged: mouse => {
            if (!pressed)
                return
            if (!dragging && Math.abs(mouse.x - grab.x) + Math.abs(mouse.y - grab.y) > 6) {
                dragging = true
                cal.dragActive = true
                ghost.text = cal.chipText(task)
                ghost.width = Math.max(90, Math.min(parent.width, 220))
                ghost.height = Math.min(parent.height, 60)
            }
            if (dragging) {
                const p = mapToItem(cal, mouse.x, mouse.y)
                ghost.x = p.x - Math.min(grab.x, ghost.width - 10)
                ghost.y = p.y - Math.min(grab.y, ghost.height - 6)
            }
        }
        onReleased: mouse => {
            if (!dragging)
                return
            dragging = false
            cal.dragActive = false
            cal.drop(task, mapToItem(cal, mouse.x, mouse.y), grab)
        }
        onCanceled: { dragging = false; cal.dragActive = false }
        onDoubleClicked: win.editTask(task.taskId)
    }

    // A later occurrence: picked and opened, never dragged.
    component GhostArea: MouseArea {
        property var task
        cursorShape: Qt.PointingHandCursor
        onPressed: win.selectedId = task.taskId
        onDoubleClicked: win.editTask(task.taskId)
    }

    component Chip: Rectangle {
        id: chip
        objectName: ghost ? "ghostChip" : "chip"
        property var task
        readonly property bool done: task.status === "done"
        readonly property bool ghost: !!task.ghost
        readonly property bool selected: win.selectedId === task.taskId
        // The project's colour (settings), else the accent.
        readonly property color tint: cal.tintOf(task)
        height: 20
        radius: Math.min(3, theme.radius)
        color: done ? theme.surface : ghost ? Qt.alpha(chip.tint, 0.07)
             : task.deadlineOnly ? Qt.alpha(theme.danger, 0.16) : Qt.alpha(chip.tint, 0.22)
        border.color: selected ? theme.accent : done ? theme.border : ghost ? Qt.alpha(chip.tint, 0.4) : "transparent"
        opacity: drag.dragging ? 0.35 : 1
        Rectangle {
            // On the side the title starts from, also right to left.
            x: chip.LayoutMirroring.enabled ? chip.width - width : 0
            width: 3
            height: parent.height
            radius: 1
            color: chip.task.priority === 1 ? theme.danger : chip.tint
            visible: !chip.done && !chip.ghost
        }
        Text {
            font.family: theme.fontFamily
            anchors.fill: parent
            anchors.leftMargin: 7
            anchors.rightMargin: 4
            // From the bar's side, also right to left.
            horizontalAlignment: Text.AlignLeft
            verticalAlignment: Text.AlignVCenter
            textFormat: Text.PlainText
            text: cal.chipText(chip.task)
            elide: Text.ElideRight
            font.pixelSize: Math.round(11 * theme.textScale)
            font.strikeout: chip.done
            color: chip.done || chip.ghost ? theme.muted : theme.foreground
        }
        Draggable { id: drag; anchors.fill: parent; task: chip.task; enabled: !chip.ghost }
        GhostArea { anchors.fill: parent; task: chip.task; enabled: chip.ghost }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 14
        spacing: 10

        // Toolbar: paging, title, week/month.
        RowLayout {
            Layout.fillWidth: true
            spacing: 6
            HeaderButton { text: "‹"; toolTip: qsTr("Previous"); keyHint: "h"; onClicked: cal.page(-1) }
            HeaderButton { text: qsTr("Today"); keyHint: "t"; onClicked: cal.goToday() }
            HeaderButton { text: "›"; toolTip: qsTr("Next"); keyHint: "l"; onClicked: cal.page(1) }
            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                Layout.leftMargin: 10
                text: cal.mode === "week" ? Fmt.weekTitle(cal.weekStart) : Fmt.capitalize(Fmt.monthTitle(cal.monthStart))
                color: theme.foreground
                font.pixelSize: Math.round(17 * theme.textScale)
                font.bold: true
            }
            Item { Layout.fillWidth: true }
            HeaderButton { text: qsTr("Week"); keyHint: "w"; active: cal.mode === "week"; onClicked: win.calendarMode = "week" }
            HeaderButton { text: qsTr("Month"); keyHint: "m"; active: cal.mode === "month"; onClicked: win.calendarMode = "month" }
        }

        // ---- Week: undated tasks, day headers, all-day row, hour grid -----
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: cal.mode === "week"
            spacing: 0

            // The undated tasks, to drag onto a day or a time; at most two
            // rows of them, scrolling, so the week keeps its room. Nothing
            // at all when every task has a date.
            ColumnLayout {
                objectName: "undatedStrip"
                Layout.fillWidth: true
                Layout.bottomMargin: 8
                visible: cal.mode === "week" && cal.undated.length > 0
                spacing: 4

                AbstractButton {
                    id: undatedToggle
                    focusPolicy: Qt.NoFocus
                    onClicked: cal.toggleUndated()
                    ToolTip.visible: hovered
                    ToolTip.delay: 600
                    ToolTip.text: (cal.undatedShown ? qsTr("Hide the tasks without a date") : qsTr("Show the tasks without a date")) + " (u)"
                    contentItem: Text {
                        textFormat: Text.PlainText
                        font.family: theme.fontFamily
                        // ▾ open; closed, it points the way the text runs.
                        text: (cal.undatedShown ? "▾ " : undatedToggle.LayoutMirroring.enabled ? "◂ " : "▸ ")
                              + qsTr("No date") + "  " + cal.undated.length
                        color: undatedToggle.hovered ? theme.foreground : theme.muted
                        font.pixelSize: Math.round(12 * theme.textScale)
                    }
                    background: null
                }
                Flickable {
                    id: undatedFlick
                    objectName: "undatedFlick"
                    Layout.fillWidth: true
                    Layout.preferredHeight: Math.min(undatedFlow.implicitHeight, 2 * cal.stripChipHeight + undatedFlow.spacing)
                    visible: cal.undatedShown
                    clip: true
                    contentHeight: undatedFlow.implicitHeight
                    boundsBehavior: Flickable.StopAtBounds
                    // Always there while some tasks are out of view, so the
                    // strip says it has more.
                    ScrollBar.vertical: ScrollBar {
                        policy: undatedFlick.contentHeight > undatedFlick.height ? ScrollBar.AlwaysOn : ScrollBar.AsNeeded
                    }
                    // A task picked with j/k scrolls into view.
                    function reveal(chip) {
                        const y = chip.mapToItem(undatedFlow, 0, 0).y
                        if (y < contentY)
                            contentY = y
                        else if (y + chip.height > contentY + height)
                            contentY = y + chip.height - height
                    }
                    Flow {
                        id: undatedFlow
                        width: undatedFlick.width - 12 // room for the scroll bar
                        spacing: 4
                        Repeater {
                            model: cal.undated
                            delegate: Chip {
                                id: undatedChip
                                required property var modelData
                                task: modelData
                                width: Math.min(undatedFlow.width, 260, Math.ceil(stripMetrics.advanceWidth(modelData.title)) + 18)
                                height: cal.stripChipHeight
                                onSelectedChanged: if (selected) undatedFlick.reveal(undatedChip)
                            }
                        }
                    }
                }
            }
            FontMetrics {
                id: stripMetrics
                font.family: theme.fontFamily
                font.pixelSize: Math.round(11 * theme.textScale) // as the chips
            }

            Row {
                id: weekHeader
                Layout.fillWidth: true
                // The grid below places days by x, left to right in every
                // language, so the headers above it must not mirror.
                LayoutMirroring.enabled: false
                Item { width: cal.gutter; height: 1 }
                Repeater {
                    model: 7
                    delegate: Item {
                        required property int index
                        readonly property var date: Fmt.addDays(cal.weekStart, index)
                        readonly property bool isToday: Fmt.sameDay(date, cal.today)
                        width: cal.weekCol
                        height: 34 + Math.ceil(hourLabelMetrics.height)
                        Row {
                            anchors.horizontalCenter: parent.horizontalCenter
                            y: 4
                            spacing: 6
                            Text {
                                textFormat: Text.PlainText
                                font.family: theme.fontFamily
                                anchors.verticalCenter: parent.verticalCenter
                                text: Fmt.weekdayShort(parent.parent.date)
                                color: parent.parent.isToday ? theme.accentText : theme.muted
                                font.pixelSize: Math.round(12 * theme.textScale)
                            }
                            Rectangle {
                                width: 26
                                height: 26
                                radius: 13
                                color: parent.parent.isToday ? theme.accent : "transparent"
                                Text {
                                    textFormat: Text.PlainText
                                    font.family: theme.fontFamily
                                    anchors.centerIn: parent
                                    text: parent.parent.parent.date.getDate()
                                    color: parent.parent.parent.isToday ? theme.accentForeground : theme.foreground
                                    font.pixelSize: Math.round(14 * theme.textScale)
                                    font.bold: parent.parent.parent.isToday
                                }
                            }
                        }
                        DayLoad {
                            objectName: "weekLoad:" + Fmt.isoDay(parent.date)
                            x: 2
                            y: 32
                            width: parent.width - 4
                            horizontalAlignment: Text.AlignHCenter
                            load: cal.weekLoads[parent.index] || ({ "minutes": 0, "unsized": 0 })
                        }
                    }
                }
            }

            // All-day tasks (and tasks with only a deadline, marked ⚑).
            Item {
                id: allDayArea
                Layout.fillWidth: true
                readonly property int rowsShown: {
                    let n = 1
                    for (const d of cal.days) n = Math.max(n, d.allDay.length)
                    return Math.min(n, 4)
                }
                implicitHeight: rowsShown * 22 + 8
                Rectangle { anchors.fill: parent; color: theme.surface; radius: Math.min(4, theme.radius) }
                Text {
                    textFormat: Text.PlainText
                    font.family: theme.fontFamily
                    width: cal.gutter - 6
                    anchors.verticalCenter: parent.verticalCenter
                    horizontalAlignment: Text.AlignRight
                    text: qsTr("all day")
                    color: theme.muted
                    font.pixelSize: Math.round(10 * theme.textScale)
                    wrapMode: Text.Wrap
                }
                Repeater {
                    model: cal.mode === "week" ? 7 : 0
                    delegate: Item {
                        id: allDayCol
                        required property int index
                        x: cal.gutter + index * cal.weekCol
                        y: 4
                        width: cal.weekCol
                        height: allDayArea.height - 8
                        readonly property var items: cal.days[index] ? cal.days[index].allDay : []
                        Column {
                            spacing: 2
                            Repeater {
                                model: allDayCol.items.slice(0, allDayArea.rowsShown - (allDayCol.items.length > allDayArea.rowsShown ? 1 : 0))
                                delegate: Chip {
                                    required property var modelData
                                    task: modelData
                                    width: cal.weekCol - 6
                                    x: 3
                                }
                            }
                            Text {
                                textFormat: Text.PlainText
                                font.family: theme.fontFamily
                                visible: allDayCol.items.length > allDayArea.rowsShown
                                text: qsTr("+%1 more").arg(allDayCol.items.length - allDayArea.rowsShown + 1)
                                color: theme.muted
                                font.pixelSize: Math.round(11 * theme.textScale)
                                leftPadding: 6
                            }
                        }
                    }
                }
            }

            Flickable {
                id: flick
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.topMargin: 6
                clip: true
                contentHeight: gridContent.height
                boundsBehavior: Flickable.StopAtBounds
                ScrollBar.vertical: ScrollBar {}
                // Start at 07:00, or earlier when the week has an earlier task.
                // The labels sit centred on their hour line, so stop half a
                // label above it to show the first one whole.
                function scrollToWorkday() {
                    let hour = 7
                    for (const b of cal.weekBlocks)
                        hour = Math.min(hour, Math.floor(b.top / 60))
                    const top = Math.max(0, hour * cal.hourHeight - Math.ceil(hourLabelMetrics.height / 2))
                    contentY = Math.min(top, Math.max(0, contentHeight - height))
                }
                FontMetrics {
                    id: hourLabelMetrics
                    font.family: theme.fontFamily
                    font.pixelSize: Math.round(10 * theme.textScale)
                }
                Component.onCompleted: Qt.callLater(scrollToWorkday)
                onHeightChanged: if (contentY === 0) Qt.callLater(scrollToWorkday)

                Item {
                    id: gridContent
                    objectName: "weekGrid"
                    width: flick.width
                    height: 24 * cal.hourHeight

                    // Hour lines and labels.
                    Repeater {
                        model: 24
                        delegate: Item {
                            required property int index
                            y: index * cal.hourHeight
                            width: gridContent.width
                            height: cal.hourHeight
                            Rectangle { x: cal.gutter; width: parent.width - cal.gutter; height: 1; color: theme.border; opacity: 0.6 }
                            Text {
                                textFormat: Text.PlainText
                                font.family: theme.fontFamily
                                width: cal.gutter - 8
                                y: -Math.round(hourLabelMetrics.height / 2)
                                visible: parent.index > 0
                                horizontalAlignment: Text.AlignRight
                                text: Fmt.hour(parent.index, false)
                                color: theme.muted
                                font.pixelSize: Math.round(10 * theme.textScale)
                            }
                        }
                    }

                    // Day columns: today tinted; double-click adds a task there.
                    Repeater {
                        model: 7
                        delegate: Rectangle {
                            required property int index
                            readonly property var date: Fmt.addDays(cal.weekStart, index)
                            x: cal.gutter + index * cal.weekCol
                            width: cal.weekCol
                            height: gridContent.height
                            color: Fmt.sameDay(date, cal.today) ? Qt.alpha(theme.accent, 0.05) : "transparent"
                            Rectangle { width: 1; height: parent.height; color: theme.border; opacity: 0.6 }
                            TapHandler {
                                onDoubleTapped: point => {
                                    const minutes = Math.floor(point.position.y / cal.hourHeight * 2) * 30
                                    win.newTask({ "start": Fmt.isoDay(parent.date) + " "
                                                  + String(Math.floor(minutes / 60)).padStart(2, "0") + ":"
                                                  + String(minutes % 60).padStart(2, "0"), "duration": "60" })
                                }
                            }
                        }
                    }

                    // Timed tasks: top = start, height = duration, overlaps side by side.
                    Repeater {
                        model: cal.mode === "week" ? cal.weekBlocks : []
                        delegate: Rectangle {
                            id: block
                            objectName: ghost ? "ghostBlock" : "block"
                            required property var modelData
                            readonly property var task: modelData.task
                            readonly property bool done: task.status === "done"
                            readonly property bool ghost: !!task.ghost
                            readonly property bool selected: win.selectedId === task.taskId
                            x: cal.gutter + modelData.day * cal.weekCol + 2 + modelData.lane * (cal.weekCol - 4) / modelData.lanes
                            y: modelData.top / 60 * cal.hourHeight + 1
                            width: (cal.weekCol - 4) / modelData.lanes - 2
                            // At least one line of title, also at a large text size.
                            height: Math.max(Math.round(12 * theme.textScale) + 8, modelData.minutes / 60 * cal.hourHeight - 2)
                            radius: Math.min(4, theme.radius)
                            readonly property color tint: cal.tintOf(task)
                            color: done ? theme.surface : ghost ? Qt.alpha(block.tint, 0.07) : Qt.alpha(block.tint, 0.24)
                            border.color: selected ? theme.accent : done ? theme.border : Qt.alpha(block.tint, ghost ? 0.35 : 0.5)
                            border.width: selected ? 2 : 1
                            opacity: blockDrag.dragging ? 0.35 : 1
                            clip: true
                            Rectangle {
                                width: 3
                                height: parent.height
                                color: block.task.priority === 1 ? theme.danger : block.tint
                                visible: !block.done && !block.ghost
                            }
                            Column {
                                x: 7
                                y: 3
                                width: parent.width - 10
                                Text {
                                    font.family: theme.fontFamily
                                    width: parent.width
                                    textFormat: Text.PlainText
                                    text: (block.task.repeat !== "" ? "↻ " : "") + block.task.title
                                    color: block.done || block.ghost ? theme.muted : theme.foreground
                                    font.strikeout: block.done
                                    font.pixelSize: Math.round(12 * theme.textScale)
                                    font.bold: true
                                    elide: Text.ElideRight
                                }
                                Text {
                                    font.family: theme.fontFamily
                                    width: parent.width
                                    visible: block.height > 34
                                    textFormat: Text.PlainText
                                    text: Fmt.timeRange(block.task.start, block.task.durationMinutes)
                                          + (block.task.project !== "" ? " · " + block.task.project : "")
                                    color: theme.muted
                                    font.pixelSize: Math.round(10 * theme.textScale)
                                    elide: Text.ElideRight
                                }
                            }
                            Draggable { id: blockDrag; anchors.fill: parent; task: block.task; enabled: !block.ghost }
                            GhostArea { anchors.fill: parent; task: block.task; enabled: block.ghost }
                        }
                    }

                    // Now.
                    Rectangle {
                        readonly property int day: Fmt.daysBetween(cal.weekStart, cal.today)
                        visible: day >= 0 && day < 7
                        x: cal.gutter + day * cal.weekCol - 4
                        y: cal.nowMinutes / 60 * cal.hourHeight - 1
                        width: cal.weekCol + 4
                        height: 2
                        color: theme.danger
                        Rectangle { width: 8; height: 8; radius: 4; y: -3; color: theme.danger }
                    }
                }
            }
        }

        // ---- Month: 6 x 7 cells with tasks --------------------------------
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: cal.mode === "month"
            spacing: 4

            Row {
                Layout.fillWidth: true
                // The grid below places days by x, left to right in every
                // language, so the headers above it must not mirror.
                LayoutMirroring.enabled: false
                Repeater {
                    model: 7
                    delegate: Text {
                        textFormat: Text.PlainText
                        font.family: theme.fontFamily
                        required property int index
                        width: monthGrid.width / 7
                        horizontalAlignment: Text.AlignHCenter
                        text: Fmt.weekdayShort(Fmt.addDays(cal.gridStart, index))
                        color: theme.muted
                        font.pixelSize: Math.round(12 * theme.textScale)
                    }
                }
            }
            Item {
                id: monthGrid
                Layout.fillWidth: true
                Layout.fillHeight: true
                Repeater {
                    model: cal.mode === "month" ? 42 : 0
                    delegate: Rectangle {
                        id: cell
                        required property int index
                        readonly property var date: Fmt.addDays(cal.gridStart, index)
                        readonly property bool inMonth: date.getMonth() === cal.monthStart.getMonth()
                        readonly property bool isToday: Fmt.sameDay(date, cal.today)
                        readonly property var items: cal.days[index] ? cal.days[index].allDay.concat(cal.days[index].timed) : []
                        readonly property int fits: Math.max(0, Math.floor((height - 28) / 22))
                        x: (index % 7) * monthGrid.width / 7
                        y: Math.floor(index / 7) * monthGrid.height / 6
                        width: monthGrid.width / 7 - 3
                        height: monthGrid.height / 6 - 3
                        radius: Math.min(4, theme.radius)
                        color: inMonth ? theme.surface : Qt.alpha(theme.surface, 0.4)
                        border.color: isToday ? theme.accent : "transparent"
                        TapHandler {
                            onDoubleTapped: win.newTask({ "start": Fmt.isoDay(cell.date) })
                        }
                        Rectangle {
                            x: 4
                            y: 4
                            width: 22
                            height: 22
                            radius: 11
                            color: cell.isToday ? theme.accent : "transparent"
                            Text {
                                textFormat: Text.PlainText
                                font.family: theme.fontFamily
                                anchors.centerIn: parent
                                text: cell.date.getDate()
                                color: cell.isToday ? theme.accentForeground : cell.inMonth ? theme.foreground : theme.muted
                                font.pixelSize: Math.round(12 * theme.textScale)
                                font.bold: cell.isToday
                            }
                        }
                        Column {
                            x: 3
                            y: 28
                            width: parent.width - 6
                            spacing: 2
                            Repeater {
                                model: cell.items.slice(0, cell.items.length > cell.fits ? Math.max(0, cell.fits - 1) : cell.fits)
                                delegate: Chip {
                                    required property var modelData
                                    task: modelData
                                    width: parent.width
                                }
                            }
                            Text {
                                textFormat: Text.PlainText
                                font.family: theme.fontFamily
                                visible: cell.items.length > cell.fits
                                text: qsTr("+%1 more").arg(cell.items.length - Math.max(0, cell.fits - 1))
                                color: theme.muted
                                font.pixelSize: Math.round(11 * theme.textScale)
                                leftPadding: 4
                            }
                        }
                    }
                }
            }
        }
    }

    EmptyState {
        anchors.centerIn: parent
        anchors.verticalCenterOffset: 40
        visible: rangeModel.count === 0 && cal.ghostRows.length === 0 && cal.mode === "week"
        title: qsTr("Nothing planned this week")
        hint: qsTr("Press n to write tasks, or double-click a free spot. h / l pages between weeks.")
    }
    // The month grid shows dates even without tasks; a friendly hint names the
    // month, so an empty month says so too. Text does not take clicks, so
    // double-clicking a cell to create a task still works.
    EmptyState {
        anchors.centerIn: parent
        visible: rangeModel.count === 0 && cal.ghostRows.length === 0 && cal.mode === "month"
        title: qsTr("Nothing planned this month")
        hint: qsTr("Press n to write tasks, or double-click a free spot. h / l pages between months.")
    }

    // Geometry.
    readonly property int stripChipHeight: Math.max(20, Math.ceil(stripMetrics.height) + 4)
    readonly property int gutter: 52
    readonly property real weekCol: (width - 28 - gutter) / 7
    readonly property int hourHeight: 46
    property int nowMinutes: new Date().getHours() * 60 + new Date().getMinutes()
    Timer {
        interval: 60000
        running: true
        repeat: true
        onTriggered: cal.nowMinutes = new Date().getHours() * 60 + new Date().getMinutes()
    }

    // Timed tasks as blocks with lanes: overlapping tasks share the column.
    readonly property var weekBlocks: {
        const blocks = []
        if (mode !== "week")
            return blocks
        for (let d = 0; d < 7; ++d) {
            const items = (days[d] ? days[d].timed : []).map(t => ({
                task: t,
                top: t.start.getHours() * 60 + t.start.getMinutes(),
                minutes: Math.max(30, t.durationMinutes || 30)
            })).sort((a, b) => a.top - b.top)
            let cluster = [], clusterEnd = -1
            const flush = () => {
                const lanes = []
                for (const b of cluster) {
                    let lane = lanes.findIndex(end => end <= b.top)
                    if (lane < 0) { lane = lanes.length; lanes.push(0) }
                    lanes[lane] = b.top + b.minutes
                    b.lane = lane
                }
                for (const b of cluster) { b.lanes = lanes.length; b.day = d; blocks.push(b) }
                cluster = []
            }
            for (const b of items) {
                if (cluster.length && b.top >= clusterEnd) flush()
                cluster.push(b)
                clusterEnd = Math.max(clusterEnd, b.top + b.minutes)
            }
            if (cluster.length) flush()
        }
        return blocks
    }

    // The ghost that follows the pointer while dragging.
    Rectangle {
        id: ghost
        property string text: ""
        visible: (cal.mode === "week" || cal.mode === "month") && text !== "" && cal.dragActive
        z: 100
        radius: Math.min(4, theme.radius)
        color: theme.accent
        opacity: 0.9
        Text {
            font.family: theme.fontFamily
            anchors.fill: parent
            anchors.margins: 5
            textFormat: Text.PlainText
            text: ghost.text
            color: theme.accentForeground
            font.pixelSize: Math.round(12 * theme.textScale)
            font.bold: true
            elide: Text.ElideRight
            wrapMode: Text.Wrap
        }
    }
    // True while any Draggable is dragging (bound through the ghost's position updates).
    property bool dragActive: false
}
