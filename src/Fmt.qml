pragma Singleton
import QtQuick

// Dates, times and durations in the interface language. Day and month names
// come from the language's locale, and the patterns ("dddd d MMMM", Danish
// "dddd d. MMMM") from its catalog, so a new language needs no code here. The first day of the week and the clock follow the date
// convention (the language's, or [dates] in config.toml). A property read in
// these functions is a dependency of the binding that calls them, so such a
// binding re-renders when the locale, `clock24` or `weekStart` changes, and
// qsTr() re-renders it on a language switch.
QtObject {
    readonly property string lang: uiLanguage.language
    readonly property var locale: Qt.locale(uiLanguage.localeName)
    readonly property bool clock24: settings.clock24
    readonly property int weekStart: settings.weekStart // 1 = Monday, 7 = Sunday
    // Moves on when the window stays open past midnight. planModel.today is
    // only read: as a JS Date it is midnight UTC, the day before west of UTC.
    readonly property var today: { void planModel.today; return startOfDay(new Date()) }

    function startOfDay(d) { return new Date(d.getFullYear(), d.getMonth(), d.getDate()) }
    function addDays(d, n) { var x = new Date(d); x.setDate(x.getDate() + n); return x }
    function addMonths(d, n) { return new Date(d.getFullYear(), d.getMonth() + n, 1) }
    // The first day of the week `d` lies in (getDay: 0 = Sunday).
    function weekStartOf(d) {
        var x = startOfDay(d)
        x.setDate(x.getDate() - ((x.getDay() - weekStart % 7 + 7) % 7))
        return x
    }
    function sameDay(a, b) {
        return a && b && a.getFullYear() === b.getFullYear() && a.getMonth() === b.getMonth()
               && a.getDate() === b.getDate()
    }
    // Whole calendar days from a to b, safe across daylight saving changes.
    function daysBetween(a, b) {
        return Math.round((Date.UTC(b.getFullYear(), b.getMonth(), b.getDate())
                           - Date.UTC(a.getFullYear(), a.getMonth(), a.getDate())) / 86400000)
    }
    function valid(d) { return d instanceof Date && !isNaN(d.getTime()) }
    function isoDay(d) { return Qt.formatDate(d, "yyyy-MM-dd") }
    function fromIso(text) {
        // "2026-11-24" or "2026-11-24T14:30" as local time.
        var m = /^(\d{4})-(\d{2})-(\d{2})(?:[T ](\d{2}):(\d{2}))?/.exec(text || "")
        if (!m) return new Date(NaN)
        return new Date(+m[1], +m[2] - 1, +m[3], m[4] ? +m[4] : 0, m[5] ? +m[5] : 0)
    }
    // A typed date as the app reads it: {ok, error, date, hasTime}. The C++
    // parser follows the language and the date convention, which a binding cannot
    // see through the call, so they are read here to make them its dependencies.
    function parseDate(text) {
        void lang
        void settings.dayFirst
        void settings.dottedIsTime
        void weekStart
        void clock24
        return actions.guiParseDate(text)
    }
    // A typed repeat rule: {ok, error, rule, text}, anchored on the typed
    // start or deadline; dependencies as parseDate's.
    function parseRepeat(text, start, deadline) {
        void lang
        void settings.dayFirst
        void settings.dottedIsTime
        void weekStart
        return actions.guiParseRepeat(text, start || "", deadline || "")
    }
    function isoWeek(d) {
        var x = new Date(Date.UTC(d.getFullYear(), d.getMonth(), d.getDate()))
        var day = x.getUTCDay() || 7
        x.setUTCDate(x.getUTCDate() + 4 - day)
        var yearStart = new Date(Date.UTC(x.getUTCFullYear(), 0, 1))
        return Math.ceil(((x - yearStart) / 86400000 + 1) / 7)
    }

    // "14:30", or "2:30 PM" on a 12-hour clock.
    // An hour on an axis: "13:00" ("13" when short), or "1 PM" on a 12-hour clock.
    function hour(h, short) {
        if (clock24)
            return String(h).padStart(2, "0") + (short ? "" : ":00")
        return new Date(2000, 0, 1, h).toLocaleTimeString(locale, "h AP")
    }
    function time(d) { return valid(d) ? d.toLocaleTimeString(locale, clock24 ? "HH:mm" : "h:mm AP") : "" }
    // Each pattern is a QLocale date format the catalog translates.
    // "Monday 24 November" / "mandag 24. november"
    function dayLong(d) { return d.toLocaleDateString(locale, qsTr("dddd d MMMM")) }
    // "Mon 24" / "man. 24."
    function dayShort(d) { return d.toLocaleDateString(locale, qsTr("ddd d")) }
    // "24 Nov" / "24. nov."
    function dateShort(d) { return d.toLocaleDateString(locale, qsTr("d MMM")) }
    function weekdayShort(d) { return d.toLocaleDateString(locale, "ddd") }
    function monthTitle(d) { return d.toLocaleDateString(locale, "MMMM yyyy") }
    function dayNumber(d) { return d.toLocaleDateString(locale, "d") }

    // "Today", "Tomorrow", "Yesterday" or the long day.
    function relativeDay(d, today) {
        var n = daysBetween(today, d)
        if (n === 0) return qsTr("Today")
        if (n === 1) return qsTr("Tomorrow")
        if (n === -1) return qsTr("Yesterday")
        return capitalize(dayLong(d))
    }
    // Short relative date for meta lines: "today", "tomorrow", "Fri 27", "3 Dec".
    function relativeShort(d, today) {
        var n = daysBetween(today, d)
        if (n === 0) return qsTr("today")
        if (n === 1) return qsTr("tomorrow")
        if (n === -1) return qsTr("yesterday")
        if (n > 1 && n < 7) return dayShort(d)
        return dateShort(d)
    }
    function capitalize(s) { return s.length ? s.charAt(0).toUpperCase() + s.slice(1) : s }

    // "1 t 30 min" / "1 h 30 min"; 45 -> "45 min"
    function duration(minutes) {
        if (!minutes || minutes <= 0) return ""
        var h = Math.floor(minutes / 60), m = minutes % 60
        if (h === 0) return qsTr("%1 min").arg(m)
        if (m === 0) return qsTr("%1 h").arg(h)
        return qsTr("%1 h %2 min").arg(h).arg(m)
    }
    // "09:00–10:30" when the task has a time and a duration.
    function timeRange(start, minutes) {
        if (!valid(start)) return ""
        if (!minutes) return time(start)
        return time(start) + "–" + time(new Date(start.getTime() + minutes * 60000))
    }
    // "Week 48 · 23–29 November" (Danish: "Uge 48 · 23.–29. november").
    // `first` is the week's first day; the number is the ISO week of its Monday.
    function weekTitle(first) {
        var last = addDays(first, 6)
        var range = first.getMonth() === last.getMonth()
                // A week within one month: its first day's number, then its last date.
                ? qsTr("%1–%2").arg(dayNumber(first)).arg(last.toLocaleDateString(locale, qsTr("d MMMM yyyy")))
                : dateShort(first) + " – " + last.toLocaleDateString(locale, qsTr("d MMM yyyy"))
        return qsTr("Week %1").arg(isoWeek(addDays(first, first.getDay() === 0 ? 1 : 0))) + " · " + range
    }
    function priorityLabel(p) { return p === 1 ? qsTr("High") : p === 2 ? qsTr("Medium") : "" }
}
