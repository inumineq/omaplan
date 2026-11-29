import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts


// The AI engine's proposal as an editable list, before anything is stored.
// Fields the engine guessed are marked. Edit right in the fields (dates as in
// the CLI: "friday 10"), delete with Ctrl+Delete and add with Ctrl+N.
// Ctrl+Enter approves, Esc discards (asking first). In Compare two engines'
// proposals stand side by side; Ctrl+1 / Ctrl+2 approves one of them
// (Alt+←/→ selects). Engine errors are shown here with the engine's raw
// answer; once every engine failed, Ctrl+R tries again and Ctrl+E opens the
// editor instead.
Rectangle {
    id: overlay
    color: Qt.alpha(theme.background, 0.82) // a scrim in the theme's own colour, light or dark
    visible: false

    // One entry per engine: {engine, state: "waiting"|"ready"|"error",
    // tasks: [...], unclear: [...], captureId, error}.
    property var columns: []
    property int selected: 0
    property string text: ""            // the raw input, for retry / create yourself
    property int currentCol: 0
    property int currentTask: -1
    property int focusCol: -1
    property int focusTask: -1
    property string problem: ""         // why approve was refused
    readonly property bool comparing: columns.length === 2
    // A proposal the user could still approve, or has edited: Esc asks.
    readonly property bool hasProposal: visible && columns.some(c => c.state === "ready")
    readonly property bool failed: columns.length > 0 && columns.every(c => c.state === "error")

    // The last single proposal discarded in this session, with the user's
    // edits, so reopening it (Alt+R in the input) brings the edits back.
    property var discardedEdits: null

    signal approved(int count)
    signal discarded()
    signal retryRequested(string text)
    signal createYourselfRequested(string text)

    // "2026-11-27T14:30:00" -> "2026-11-27 14:30", the form the fields read.
    function editable(iso) {
        const m = /^(\d{4}-\d\d-\d\d)(?:T(\d\d:\d\d))?/.exec(iso || "")
        return m ? m[1] + (m[2] ? " " + m[2] : "") : (iso || "")
    }
    function columnFrom(engine, proposal, captureId) {
        const tasks = (proposal.tasks || []).map(t => ({
            "title": t.title || "",
            "start": overlay.editable(t.start),
            "duration_min": t.duration_min ? String(t.duration_min) : "",
            "deadline": overlay.editable(t.deadline),
            "project": t.project || "",
            "priority": t.priority ? String(t.priority) : "",
            "notes": t.notes || "",
            "repeat": t.repeat || "",
            "guessed": t.guessed || []
        }))
        return { engine: engine, state: "ready", tasks: tasks, unclear: proposal.unresolved || [],
                 captureId: captureId, error: "" }
    }
    // A column changed in place: new objects for it and the array make the
    // bindings over that column read it again.
    function refresh(col) {
        const cols = columns.slice()
        cols[col] = Object.assign({}, cols[col])
        columns = cols
    }
    function show() {
        problem = ""
        currentTask = -1
        visible = true
        overlay.forceActiveFocus()
    }

    function openColumn(text, column) {
        overlay.text = text
        discardedEdits = null
        columns = [column]
        selected = 0
        show()
    }
    function openSingle(text, proposal, captureId) {
        openColumn(text, columnFrom(actions.guiEngineNames()["default"], proposal, captureId))
    }
    // A stored proposal again, under the name of the engine that made it,
    // with the edits it had when it was discarded in this session.
    function openReopened(text, proposal, captureId, engine) {
        const column = columnFrom(engine, proposal, captureId)
        if (discardedEdits && discardedEdits.captureId === captureId) {
            column.tasks = discardedEdits.tasks
            column.unclear = discardedEdits.unclear
        }
        openColumn(text, column)
    }
    function showSingleError(text, message) {
        overlay.text = text
        columns = [{ engine: actions.guiEngineNames()["default"], state: "error", tasks: [], unclear: [],
                     captureId: "", error: message }]
        selected = 0
        show()
    }
    function startCompare(text) {
        overlay.text = text
        const names = actions.guiEngineNames().compare
        columns = [0, 1].map(i => ({ engine: names[i], state: "waiting", tasks: [], unclear: [], captureId: "", error: "" }))
        selected = 0
        show()
        actions.guiCompare(text)
    }
    Connections {
        target: actions
        enabled: overlay.visible && overlay.comparing
        function onCompareReady(side, proposal, captureId, engine) {
            const cols = overlay.columns
            cols[side] = overlay.columnFrom(engine, proposal, captureId)
            if (cols[overlay.selected].state !== "ready")
                overlay.selected = side
            overlay.refresh(side)
        }
        function onCompareFailed(side, message, engine) {
            const cols = overlay.columns
            cols[side] = { engine: engine, state: "error", tasks: [], unclear: [], captureId: "", error: message }
            overlay.refresh(side)
        }
    }

    function close() {
        actions.guiCancelProposal()
        visible = false
    }
    // Esc: what is still waiting or has failed closes at once (the text is
    // kept in the input); a proposal only once the user says so.
    function discard() {
        if (!hasProposal) {
            close()
            return
        }
        confirm.ask(qsTr("Discard the proposal?"), qsTr("The proposed tasks and your edits to them are not added."),
                    qsTr("Discard"), qsTr("Keep the proposal"), () => {
                        const c = overlay.columns[0]
                        overlay.discardedEdits = overlay.comparing ? null
                            : { captureId: c.captureId, tasks: JSON.parse(JSON.stringify(c.tasks)), unclear: c.unclear }
                        overlay.close()
                        overlay.discarded()
                    })
    }

    function setField(col, task, key, value) {
        columns[col].tasks[task][key] = value
    }
    function addTask(col) {
        if (!columns[col] || columns[col].state !== "ready")
            return
        columns[col].tasks.push({ "title": "", "start": "", "duration_min": "", "deadline": "", "project": "",
                                  "priority": "", "notes": "", "repeat": "", "guessed": [] })
        focusCol = col
        focusTask = columns[col].tasks.length - 1
        refresh(col)
    }
    function removeTask(col, task) {
        if (!columns[col] || task < 0 || task >= columns[col].tasks.length)
            return
        columns[col].tasks.splice(task, 1)
        focusCol = col
        focusTask = Math.min(task, columns[col].tasks.length - 1)
        currentTask = -1
        refresh(col)
    }

    function approve(col) {
        const c = columns[col]
        if (!c || c.state !== "ready")
            return
        const out = { "tasks": [] }
        for (const t of c.tasks) {
            if (t.title.trim() === "")
                continue
            const o = { "title": t.title.trim() }
            if (t.notes) o.notes = t.notes
            if (t.project.trim()) o.project = t.project.trim()
            if (t.start.trim()) o.start = t.start.trim()
            if (t.deadline.trim()) o.deadline = t.deadline.trim()
            if (t.repeat.trim()) o.repeat = t.repeat.trim()
            if (t.duration_min.trim()) {
                if (!/^\d+$/.test(t.duration_min.trim())) {
                    problem = qsTr("“%1”: duration must be whole minutes").arg(t.title)
                    return
                }
                o.duration_min = parseInt(t.duration_min)
            }
            if (t.priority.trim()) {
                if (!/^[123]$/.test(t.priority.trim())) {
                    problem = qsTr("“%1”: priority must be 1, 2 or 3").arg(t.title)
                    return
                }
                o.priority = parseInt(t.priority)
            }
            if (t.guessed.length) o.guessed = t.guessed
            out.tasks.push(o)
        }
        if (out.tasks.length === 0) {
            problem = qsTr("Nothing to approve: every task was removed")
            return
        }
        const result = actions.guiApprove(out, c.captureId)
        if (!result.ok) {
            problem = result.error
            return
        }
        actions.guiCancelProposal() // the other engine may still be working
        visible = false
        approved(result.payload.count)
    }

    Shortcut { sequences: ["Ctrl+Return", "Ctrl+Enter"]; enabled: overlay.visible; onActivated: overlay.approve(overlay.selected) }
    Shortcut { sequence: "Ctrl+1"; enabled: overlay.visible && overlay.comparing; onActivated: overlay.approve(0) }
    Shortcut { sequence: "Ctrl+2"; enabled: overlay.visible && overlay.comparing; onActivated: overlay.approve(1) }
    Shortcut { sequence: "Alt+Left"; enabled: overlay.visible && overlay.comparing; onActivated: overlay.selected = 0 }
    Shortcut { sequence: "Alt+Right"; enabled: overlay.visible && overlay.comparing; onActivated: overlay.selected = 1 }
    Shortcut { sequence: "Ctrl+N"; enabled: overlay.visible; onActivated: overlay.addTask(overlay.selected) }
    Shortcut { sequence: "Ctrl+Delete"; enabled: overlay.visible && overlay.currentTask >= 0
        onActivated: overlay.removeTask(overlay.currentCol, overlay.currentTask) }
    Shortcut { sequence: "Esc"; enabled: overlay.visible; onActivated: overlay.discard() }
    Shortcut { sequence: "Ctrl+R"; enabled: overlay.visible && overlay.failed
        onActivated: { overlay.close(); overlay.retryRequested(overlay.text) } }
    Shortcut { sequence: "Ctrl+E"; enabled: overlay.visible && overlay.failed
        onActivated: { overlay.close(); overlay.createYourselfRequested(overlay.text) } }

    MouseArea { anchors.fill: parent } // modal: clicks do not reach the views

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(overlay.comparing ? 1240 : 780, parent.width - 32)
        height: parent.height - 48
        radius: theme.radius
        color: theme.surface
        border.color: theme.accent

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 18
            spacing: 10

            RowLayout {
                Layout.fillWidth: true
                Text {
                    textFormat: Text.PlainText
                    font.family: theme.fontFamily
                    text: overlay.comparing ? qsTr("Compare proposals") : qsTr("Proposal")
                    font.weight: Font.DemiBold
                    font.pixelSize: Math.round(16 * theme.textScale)
                    color: theme.foreground
                }
                Text {
                    textFormat: Text.PlainText
                    font.family: theme.fontFamily
                    Layout.fillWidth: true
                    Layout.leftMargin: 12
                    text: "“" + overlay.text + "”"
                    elide: Text.ElideRight
                    color: theme.muted
                    font.pixelSize: Math.round(13 * theme.textScale)
                    font.italic: true
                }
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                spacing: 12
                Repeater {
                    model: overlay.columns.length
                    delegate: ProposalColumn {
                        required property int index
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        Layout.preferredWidth: 1
                        col: index
                        view: overlay
                    }
                }
            }

            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                Layout.fillWidth: true
                visible: overlay.problem !== ""
                text: overlay.problem
                color: theme.danger
                wrapMode: Text.Wrap
                font.pixelSize: Math.round(13 * theme.textScale)
            }
            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                color: theme.muted
                font.pixelSize: Math.round(12 * theme.textScale)
                text: {
                    if (overlay.failed)
                        return qsTr("Ctrl+R try again · Ctrl+E create the task yourself · Esc close")
                    return overlay.comparing
                        ? qsTr("Ctrl+1 / Ctrl+2 approve left / right · Alt+←/→ choose, Ctrl+Enter approves it · Ctrl+N add · Ctrl+Delete remove · Esc discard")
                        : qsTr("Ctrl+Enter approve · Tab next field · Ctrl+N add · Ctrl+Delete remove · Esc discard")
                }
            }
        }
    }
}
