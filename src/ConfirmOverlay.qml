import QtQuick
import QtQuick.Layouts

// Asks before work is lost: a proposal, an edited task, a draft on quit.
// The answer that loses nothing has the focus, and Esc or a click outside
// gives it too; only the other button (Tab, then Enter) loses the work.
// While it is open it takes every key, so no shortcut behind it fires.
Rectangle {
    id: dialog
    color: Qt.alpha(theme.background, 0.6)
    visible: false

    property string title: ""
    property string message: ""
    property string discardText: ""
    property string keepText: ""
    property var onDiscard: null
    property Item returnFocus: null

    // Shows the question; `discard` runs only when the user picks discardText.
    function ask(title, message, discardText, keepText, discard) {
        dialog.title = title
        dialog.message = message
        dialog.discardText = discardText
        dialog.keepText = keepText
        onDiscard = discard
        returnFocus = Window.activeFocusItem
        visible = true
        keepButton.forceActiveFocus(Qt.TabFocusReason)
    }
    function keep() {
        visible = false
        onDiscard = null
        if (returnFocus)
            returnFocus.forceActiveFocus()
    }
    function discard() {
        const action = onDiscard
        visible = false
        onDiscard = null
        if (action)
            action()
    }

    Keys.onShortcutOverride: event => event.accepted = true
    Keys.onPressed: event => {
        if (event.key === Qt.Key_Escape)
            dialog.keep()
        event.accepted = true
    }

    MouseArea {
        anchors.fill: parent
        onClicked: dialog.keep()
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(Math.round(460 * theme.textScale), parent.width - 48)
        height: content.implicitHeight + 40
        radius: theme.radius
        color: theme.surface
        border.color: theme.accent
        MouseArea { anchors.fill: parent }

        ColumnLayout {
            id: content
            anchors.fill: parent
            anchors.margins: 20
            spacing: 12

            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                font.pixelSize: Math.round(16 * theme.textScale)
                font.weight: Font.DemiBold
                color: theme.foreground
                text: dialog.title
            }
            Text {
                textFormat: Text.PlainText
                font.family: theme.fontFamily
                Layout.fillWidth: true
                visible: text !== ""
                wrapMode: Text.Wrap
                font.pixelSize: Math.round(13 * theme.textScale)
                color: theme.muted
                text: dialog.message
            }
            // Wraps onto a second line rather than cut a long translation.
            // The answer that keeps the work comes last in reading order.
            Flow {
                Layout.fillWidth: true
                Layout.topMargin: 6
                layoutDirection: Qt.RightToLeft
                spacing: 10
                HeaderButton {
                    id: keepButton
                    objectName: "confirmKeep"
                    focusable: true
                    primary: true
                    text: dialog.keepText
                    keyHint: "Esc"
                    keyInline: true
                    KeyNavigation.tab: discardButton
                    KeyNavigation.backtab: discardButton
                    onClicked: dialog.keep()
                }
                HeaderButton {
                    id: discardButton
                    objectName: "confirmDiscard"
                    focusable: true
                    text: dialog.discardText
                    KeyNavigation.tab: keepButton
                    KeyNavigation.backtab: keepButton
                    onClicked: dialog.discard()
                }
            }
        }
    }
}
