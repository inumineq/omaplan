import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts


// Free text, opened with n or Space. Ctrl+Enter sends it to the AI engine;
// with Compare (Alt+S) the text goes to two engines at once. While the engine
// works, the window stays open with a timer, and Esc cancels. The text is kept
// until a proposal is approved, so an error or a cancel never costs what was
// written. Alt+R reopens the last proposal that was not approved, from its
// stored answer, without asking the engine again.
Rectangle {
    id: overlay
    color: Qt.alpha(theme.background, 0.82) // a scrim in the theme's own colour, light or dark
    visible: false

    property bool busy: false
    property bool compare: false
    property string draft: ""
    property int seconds: 0
    property var engines: ({ "default": "", "compare": ["", ""] })
    // Text written here that no approved proposal has used yet.
    readonly property bool hasDraft: (visible ? input.text : draft).trim() !== ""

    signal compareRequested(string text)
    signal proposalReady(string text, var proposal, string captureId)
    signal proposalFailed(string text, string message)
    signal reopenRequested(string text, var proposal, string captureId, string engine)

    function open(text) {
        engines = actions.guiEngineNames()
        if (text !== undefined)
            draft = text
        input.text = draft
        busy = false
        visible = true
        input.forceActiveFocus()
        input.cursorPosition = input.length
    }
    function close() {
        if (busy)
            actions.guiCancelProposal()
        draft = input.text
        busy = false
        visible = false
    }
    function clearDraft() { draft = "" }

    // The draft stays as it is: the reopened proposal has its own text.
    function reopen() {
        if (busy || actions.reopenableText === "")
            return
        const result = actions.guiReopenProposal()
        if (!win.check(result))
            return
        draft = input.text
        visible = false
        reopenRequested(result.payload.text, result.payload.proposal, result.payload.capture_id, result.payload.engine)
    }

    function submit() {
        const text = input.text.trim()
        if (text === "" || busy)
            return
        draft = input.text
        if (compare) {
            visible = false
            compareRequested(text)
            return
        }
        busy = true
        seconds = 0
        actions.guiPropose(text, "")
    }

    Connections {
        target: actions
        enabled: overlay.busy
        function onProposalReady(proposal, captureId) {
            overlay.busy = false
            overlay.visible = false
            overlay.proposalReady(overlay.draft, proposal, captureId)
        }
        function onProposalFailed(message) {
            overlay.busy = false
            overlay.visible = false
            overlay.proposalFailed(overlay.draft, message)
        }
    }
    Timer {
        interval: 1000
        repeat: true
        running: overlay.busy
        onTriggered: overlay.seconds += 1
    }

    // Clicking outside closes (keeps the draft); not while the engine works.
    MouseArea {
        anchors.fill: parent
        onClicked: if (!overlay.busy) overlay.close()
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(680, parent.width - 48)
        height: column.implicitHeight + 40
        radius: theme.radius
        color: theme.surface
        border.color: theme.accent
        border.width: 1
        MouseArea { anchors.fill: parent } // keeps clicks inside from closing

        ColumnLayout {
            id: column
            anchors.fill: parent
            anchors.margins: 20
            spacing: 12

            RowLayout {
                Layout.fillWidth: true
                Text {
                    textFormat: Text.PlainText
                    font.family: theme.fontFamily
                    text: qsTr("New tasks")
                    font.weight: Font.DemiBold
                    font.pixelSize: Math.round(16 * theme.textScale)
                    color: theme.foreground
                }
                Item { Layout.fillWidth: true }
                Segmented {
                    keyHint: "Alt+S"
                    keyInline: true
                    options: [["single", qsTr("One engine")], ["compare", qsTr("Compare")]]
                    value: overlay.compare ? "compare" : "single"
                    onPicked: v => { overlay.compare = v === "compare"; input.forceActiveFocus() }
                    opacity: overlay.busy ? 0.5 : 1
                    enabled: !overlay.busy
                }
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: 150
                radius: Math.min(4, theme.radius)
                color: theme.background
                border.color: input.activeFocus ? theme.accent : theme.border
                ScrollView {
                    anchors.fill: parent
                    anchors.margins: 2
                    clip: true
                    TextArea {
                        id: input
                        selectedTextColor: theme.accentForeground
                        placeholderText: qsTr("Write or dictate freely, e.g. “blog post on Friday 14:30, 1 hour, project Blog; call Customer A Tuesday morning”")
                        placeholderTextColor: theme.muted
                        wrapMode: TextArea.Wrap
                        color: theme.foreground
                        font.pixelSize: Math.round(15 * theme.textScale)
                        readOnly: overlay.busy
                        background: null
                        Keys.onPressed: event => {
                            const enter = event.key === Qt.Key_Return || event.key === Qt.Key_Enter
                            if (enter && (event.modifiers & Qt.ControlModifier)) {
                                overlay.submit()
                                event.accepted = true
                            } else if (event.key === Qt.Key_Escape) {
                                overlay.close()
                                event.accepted = true
                            } else if (event.key === Qt.Key_S && (event.modifiers & Qt.AltModifier) && !overlay.busy) {
                                overlay.compare = !overlay.compare
                                event.accepted = true
                            } else if (event.key === Qt.Key_R && (event.modifiers & Qt.AltModifier)) {
                                overlay.reopen()
                                event.accepted = true
                            }
                        }
                    }
                }
            }

            // A proposal that was discarded, or left when the window
            // closed, is one key away; shown only while there is one.
            Text {
                objectName: "reopenHint"
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                Layout.fillWidth: true
                visible: !overlay.busy && actions.reopenableText !== ""
                text: qsTr("Alt+R reopens the last proposal, “%1”").arg(actions.reopenableText.replace(/\s+/g, " "))
                elide: Text.ElideRight
                color: theme.muted
                font.pixelSize: Math.round(12 * theme.textScale)
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 10
                BusyIndicator {
                    visible: overlay.busy
                    running: overlay.busy
                    implicitWidth: 28
                    implicitHeight: 28
                }
                Text {
                    textFormat: Text.PlainText
                    font.family: theme.fontFamily
                    Layout.fillWidth: true
                    wrapMode: Text.Wrap
                    font.pixelSize: Math.round(12 * theme.textScale)
                    color: overlay.busy ? theme.foreground : theme.muted
                    text: overlay.busy
                          ? qsTr("%1 is working… %2 s · Esc cancels").arg(overlay.engines["default"]).arg(overlay.seconds)
                          : overlay.compare
                            ? qsTr("Compare: %1 and %2 side by side").arg(overlay.engines.compare[0]).arg(overlay.engines.compare[1])
                            : qsTr("Engine: %1").arg(overlay.engines["default"])
                }
                Text {
                    textFormat: Text.PlainText
                    font.family: theme.fontFamily
                    visible: !overlay.busy
                    text: qsTr("Ctrl+Enter send · Esc close")
                    color: theme.muted
                    font.pixelSize: Math.round(12 * theme.textScale)
                }
            }
        }
    }
}
