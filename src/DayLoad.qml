import QtQuick
import QtQuick.Controls

// The work planned for one day, quietly, under its date: "6 h 30 min" of
// open tasks, and how many open tasks have no duration ("+2 without
// duration"). Where that does not fit it says less ("6 h 30 min +2", then
// "6.5 h +2", then "6.5 h"), and the whole of it on hover. Empty on a day
// with nothing planned. `load` is one of planModel.dayLoads().
Text {
    id: label
    property var load: ({ "minutes": 0, "unsized": 0 })
    readonly property string fullText: join(Fmt.duration(load.minutes),
                                            load.unsized > 0 ? qsTr("+%n without duration", "", load.unsized) : "")
    // Longest first; the first that fits is shown.
    readonly property var forms: {
        const more = load.unsized > 0 ? "+" + load.unsized : ""
        const hours = load.minutes > 0 ? qsTr("%1 h").arg((load.minutes / 60).toLocaleString(Fmt.locale, "f", 1)) : ""
        return [fullText, join(Fmt.duration(load.minutes), more), join(hours, more), hours || more]
    }
    function join(first, second) { return [first, second].filter(part => part !== "").join(" ") }

    textFormat: Text.PlainText
    font.family: theme.fontFamily
    font.pixelSize: Math.round(10 * theme.textScale)
    color: theme.muted
    elide: Text.ElideRight
    text: {
        void font.pixelSize
        void font.family
        const fitting = forms.find(form => metrics.advanceWidth(form) <= width)
        return fitting !== undefined ? fitting : forms[forms.length - 1]
    }

    FontMetrics {
        id: metrics
        font: label.font
    }
    HoverHandler { id: hover }
    ToolTip.visible: hover.hovered && label.text !== label.fullText
    ToolTip.delay: 600
    ToolTip.text: label.fullText
}
