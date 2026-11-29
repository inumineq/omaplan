import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts


// Edit a task (e, Enter or double-click) or create one yourself without AI
// (a). Dates are written as in the CLI ("friday 10", "2026-12-01 14:30") and
// shown while typing; so is a repeat rule ("every thursday", "hver anden
// uge"), as a sentence. Enter or Ctrl+Enter saves, Esc cancels (asking first
// when something was changed), Ctrl+Delete deletes.
Rectangle {
    id: editor
    color: Qt.alpha(theme.background, 0.82) // a scrim in the theme's own colour, light or dark
    visible: false

    property string taskId: ""          // "" = new task
    property var original: ({})
    property string problem: ""
    property bool done: false
    property int priority: 3

    signal saved(string message)
    signal deleted(string title, bool repeated)

    function isoText(text, hasTime) {
        return text ? (hasTime ? text.replace("T", " ") : text.slice(0, 10)) : ""
    }
    // The stored rule's text ("FREQ=WEEKLY;BYDAY=TH"), "" without one.
    function ruleText(t) { return t && t.repeat ? t.repeat.rule : "" }
    function openTask(id) {
        const r = actions.guiTask(id)
        if (!r.ok) {
            win.notify(r.error, true)
            return
        }
        const t = r.payload.task
        taskId = id
        original = t
        titleField.text = t.title
        startField.text = isoText(t.start, t.start_has_time)
        durationField.text = t.duration_minutes > 0 ? String(t.duration_minutes) : ""
        deadlineField.text = isoText(t.deadline, t.deadline_has_time)
        projectField.text = t.project
        repeatField.text = ruleText(t)
        notes.text = t.notes
        priority = t.priority
        done = t.status === "done"
        show()
    }
    function openNew(fields) {
        taskId = ""
        original = {}
        titleField.text = fields.title || ""
        startField.text = fields.start || ""
        durationField.text = fields.duration || ""
        deadlineField.text = fields.deadline || ""
        projectField.text = fields.project || ""
        repeatField.text = fields.repeat || ""
        notes.text = ""
        priority = 3
        done = false
        show()
    }
    function show() {
        problem = ""
        visible = true
        titleField.input.forceActiveFocus()
        titleField.input.selectAll()
    }
    function close() { visible = false }
    // Esc and Cancel: closes at once when nothing would be lost, else asks.
    function cancel() {
        if (!dirty) {
            close()
            return
        }
        confirm.ask(qsTr("Discard your changes?"),
                    taskId === "" ? qsTr("The new task has not been added.") : qsTr("The task has changes that are not saved."),
                    qsTr("Discard"), qsTr("Keep editing"), editor.close)
    }

    function fields() {
        return {
            "title": titleField.text, "start": startField.text, "duration": durationField.text.trim() === "" ? "0" : durationField.text,
            "deadline": deadlineField.text, "project": projectField.text, "notes": notes.text,
            "priority": String(priority), "status": done ? "done" : "todo", "repeat": repeatField.text.trim()
        }
    }
    // Only the fields that differ from the task as it was opened, so a save
    // never overwrites what an agent or the CLI changed meanwhile.
    function changedFields() {
        const now = fields()
        const t = original
        const before = {
            "title": t.title, "start": isoText(t.start, t.start_has_time), "duration": String(t.duration_minutes),
            "deadline": isoText(t.deadline, t.deadline_has_time), "project": t.project, "notes": t.notes,
            "priority": String(t.priority), "status": t.status, "repeat": ruleText(t)
        }
        const changed = {}
        for (const key in now)
            if (now[key] !== before[key])
                changed[key] = now[key]
        return changed
    }
    // Whether closing now loses anything: a change to the task, or for a new
    // task anything filled in at all.
    readonly property bool dirty: visible && (taskId !== "" ? Object.keys(changedFields()).length > 0
        : [titleField.text, startField.text, durationField.text, deadlineField.text, projectField.text, repeatField.text, notes.text]
              .some(text => text.trim() !== "") || priority !== 3 || done)
    function save() {
        if (taskId !== "" && Object.keys(changedFields()).length === 0) {
            visible = false
            return
        }
        const r = taskId === "" ? actions.guiNew(fields()) : actions.guiEdit(taskId, changedFields())
        if (!r.ok) {
            problem = r.error
            return
        }
        win.selectedId = r.payload.task.id
        visible = false
        saved(taskId === "" ? qsTr("Added “%1”").arg(r.payload.task.title) : qsTr("Saved"))
    }
    function remove() {
        if (taskId === "")
            return
        const r = actions.guiRemove(taskId)
        if (!r.ok) {
            problem = r.error
            return
        }
        visible = false
        deleted(original.title, !!original.repeat)
    }

    Shortcut { sequences: ["Ctrl+Return", "Ctrl+Enter"]; enabled: editor.visible; onActivated: editor.save() }
    Shortcut { sequence: "Esc"; enabled: editor.visible; onActivated: editor.cancel() }
    Shortcut { sequence: "Ctrl+Delete"; enabled: editor.visible && editor.taskId !== ""; onActivated: editor.remove() }
    Shortcut { sequence: "Alt+1"; enabled: editor.visible; onActivated: editor.priority = 1 }
    Shortcut { sequence: "Alt+2"; enabled: editor.visible; onActivated: editor.priority = 2 }
    Shortcut { sequence: "Alt+3"; enabled: editor.visible; onActivated: editor.priority = 3 }
    Shortcut { sequence: "Alt+X"; enabled: editor.visible; onActivated: editor.done = !editor.done }

    // Modal: a click beside the form neither reaches the views nor throws
    // the edits away.
    MouseArea { anchors.fill: parent }

    // A labelled field; date and repeat fields show how the text will be read.
    component Field: ColumnLayout {
        id: fieldBox
        property string label
        property bool isDate: false
        property bool isRepeat: false
        property alias input: textField
        property alias text: textField.text
        property string placeholder: ""
        // A stored rule this build cannot read stays as it is until changed.
        readonly property bool keptRule: {
            const kept = isRepeat && editor.taskId !== "" ? editor.original.repeat : null
            return !!kept && !kept.supported && textField.text === kept.rule
        }
        readonly property var parsed: textField.text.trim() === "" || keptRule ? null
                                      : isDate ? Fmt.parseDate(textField.text)
                                      : isRepeat ? Fmt.parseRepeat(textField.text, startField.text, deadlineField.text)
                                      : null
        Layout.alignment: Qt.AlignTop
        spacing: 3
        Text { textFormat: Text.PlainText; font.family: theme.fontFamily; text: fieldBox.label; color: theme.muted; font.pixelSize: Math.round(11 * theme.textScale) }
        TextField {
            id: textField
            selectedTextColor: theme.accentForeground
            Layout.fillWidth: true
            font.pixelSize: Math.round(14 * theme.textScale)
            color: theme.foreground
            // Only while empty: Material would float it above the text.
            placeholderText: text === "" ? fieldBox.placeholder : ""
            placeholderTextColor: theme.muted
            selectByMouse: true
            leftPadding: 8
            topPadding: 6
            bottomPadding: 6
            background: Rectangle {
                radius: Math.min(3, theme.radius)
                color: theme.background
                border.color: textField.activeFocus ? theme.accent : fieldBox.parsed && !fieldBox.parsed.ok ? theme.danger : theme.border
            }
            Keys.onReturnPressed: editor.save()
            Keys.onEnterPressed: editor.save()
        }
        Text {
            textFormat: Text.PlainText
            font.family: theme.fontFamily
            visible: fieldBox.isDate || fieldBox.isRepeat
            Layout.fillWidth: true
            // Under its field's start, also right to left, whatever the
            // text's own direction ("↻ Every ..." starts left to right).
            horizontalAlignment: Text.AlignLeft
            elide: Text.ElideRight
            font.pixelSize: Math.round(11 * theme.textScale)
            color: fieldBox.parsed && !fieldBox.parsed.ok ? theme.danger : theme.muted
            text: {
                if (fieldBox.keptRule)
                    return "↻ " + actions.guiRepeatText(fieldBox.text)
                if (!fieldBox.parsed)
                    return fieldBox.isRepeat ? qsTr("Does not repeat") : " "
                if (!fieldBox.parsed.ok)
                    return fieldBox.parsed.error
                if (fieldBox.isRepeat)
                    return "↻ " + fieldBox.parsed.text
                const d = Fmt.fromIso(fieldBox.parsed.date)
                return Fmt.capitalize(Fmt.dayLong(d)) + (fieldBox.parsed.hasTime ? " " + Fmt.time(d) : "")
            }
        }
    }
    Rectangle {
        anchors.centerIn: parent
        // Wider with the text, so the fields and buttons fit at a large size.
        width: Math.min(620 * Math.max(1, theme.textScale), parent.width - 48)
        height: form.implicitHeight + 40
        radius: theme.radius
        color: theme.surface
        border.color: theme.accent
        MouseArea { anchors.fill: parent }

        ColumnLayout {
            id: form
            anchors.fill: parent
            anchors.margins: 20
            spacing: 12

            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                text: editor.taskId === "" ? qsTr("New task") : qsTr("Edit task")
                font.weight: Font.DemiBold
                font.pixelSize: Math.round(16 * theme.textScale)
                color: theme.foreground
            }
            Field {
                id: titleField
                Layout.fillWidth: true
                label: qsTr("Title")
                input.font.pixelSize: Math.round(16 * theme.textScale)
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 10
                Field { id: startField; Layout.fillWidth: true; label: qsTr("Start"); isDate: true; placeholder: qsTr("e.g. friday 10") }
                Field {
                    id: durationField
                    Layout.preferredWidth: 120
                    label: qsTr("Minutes")
                    placeholder: "60"
                    input.validator: IntValidator { bottom: 0; top: 100000 }
                }
                Field { id: deadlineField; Layout.fillWidth: true; label: qsTr("Deadline"); isDate: true; placeholder: qsTr("e.g. 2026-12-01") }
            }
            // Words or a rule; emptied, the task stops repeating.
            Field {
                id: repeatField
                Layout.fillWidth: true
                label: qsTr("Repeat")
                isRepeat: true
                placeholder: qsTr("e.g. every thursday until 30 november")
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 10
                Field { id: projectField; Layout.fillWidth: true; label: qsTr("Project") }
                ColumnLayout {
                    Layout.alignment: Qt.AlignTop
                    spacing: 3
                    Text { textFormat: Text.PlainText; font.family: theme.fontFamily; text: qsTr("Priority (Alt+1/2/3)"); color: theme.muted; font.pixelSize: Math.round(11 * theme.textScale) }
                    Segmented {
                        options: [["1", qsTr("High")], ["2", qsTr("Medium")], ["3", qsTr("Normal")]]
                        value: String(editor.priority)
                        onPicked: v => editor.priority = parseInt(v)
                    }
                }
            }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 3
                Text { textFormat: Text.PlainText; font.family: theme.fontFamily; text: qsTr("Notes"); color: theme.muted; font.pixelSize: Math.round(11 * theme.textScale) }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 70
                    radius: Math.min(3, theme.radius)
                    color: theme.background
                    border.color: notes.activeFocus ? theme.accent : theme.border
                    ScrollView {
                        anchors.fill: parent
                        TextArea {
                            id: notes
                            selectedTextColor: theme.accentForeground
                            wrapMode: TextArea.Wrap
                            color: theme.foreground
                            font.pixelSize: Math.round(13 * theme.textScale)
                            background: null
                        }
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 10
                CheckMark { checked: editor.done; onToggled: editor.done = !editor.done }
                Text { textFormat: Text.PlainText; font.family: theme.fontFamily; text: qsTr("Done (Alt+X)"); color: theme.foreground; font.pixelSize: Math.round(13 * theme.textScale) }
                Item { Layout.fillWidth: true }
                HeaderButton {
                    visible: editor.taskId !== ""
                    text: qsTr("Delete")
                    keyHint: "Ctrl+Del"
                    keyInline: true
                    onClicked: editor.remove()
                }
                HeaderButton { text: qsTr("Cancel"); keyHint: "Esc"; keyInline: true; onClicked: editor.cancel() }
                HeaderButton { text: qsTr("Save"); keyHint: "Enter"; keyInline: true; primary: true; onClicked: editor.save() }
            }
            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                Layout.fillWidth: true
                visible: editor.problem !== ""
                text: editor.problem
                color: theme.danger
                wrapMode: Text.Wrap
            }
        }
    }
}
