#pragma once

#include <QDate>
#include <QString>
#include <QTimeZone>
#include <variant>

// A repeat rule, the typed form of the small RRULE subset Omaplan stores
// (ADR 0007): FREQ=DAILY|WEEKLY|MONTHLY|YEARLY, INTERVAL, BYDAY for weekly,
// BYMONTHDAY for monthly and yearly, BYMONTH for yearly, WKST, BYHOUR with
// BYMINUTE (a single time), and an end as UNTIL (a date) or COUNT. Text is parsed into this once, where it enters
// (the CLI, MCP, the window, an AI answer, the database), so nothing past
// that boundary handles rule strings.
//
// One deliberate difference from RFC 5545: a BYMONTHDAY the month lacks is
// clamped to its last day ("the 31st" is 28 February), where RFC 5545 skips
// the month. The calendar feed writes the RFC form of the same dates
// (toCalendarRule).
struct Recurrence {
    enum class Frequency { Daily, Weekly, Monthly, Yearly };

    struct Forever {
        bool operator==(const Forever &) const { return true; }
    };
    // The last day an occurrence may fall on, inclusive.
    struct Until {
        QDate last;
        bool operator==(const Until &o) const { return last == o.last; }
    };
    // How many occurrences are left, the task's own included: completing
    // one leaves a successor with one fewer, and COUNT=1 leaves none.
    struct Count {
        int occurrences = 1;
        bool operator==(const Count &o) const { return occurrences == o.occurrences; }
    };
    using End = std::variant<Forever, Until, Count>;

    Frequency frequency = Frequency::Weekly;
    int interval = 1; // 1..99

    // The pattern a moved occurrence keeps (pinnedTo). Each is 0 while the
    // rule has not been anchored to a date yet; occurrences() then takes it
    // from the task's own date.
    int weekdays = 0;  // weekly: bit (d - 1) for each ISO weekday d (1 = Monday)
    int monthDay = 0;  // monthly and yearly: 1..31, clamped to the month's last day
    int month = 0;     // yearly: 1..12
    int weekStart = 1; // WKST, 1 = Monday or 7 = Sunday: where a week begins for INTERVAL > 1
    // BYHOUR and BYMINUTE: the wall time the series keeps when this
    // occurrence's own was moved out of a daylight saving gap (02:30 became
    // 03:00), so the next one is at 02:30 again. Invalid otherwise: the
    // task's own time is the series'.
    QTime time;

    End end = Forever{};

    bool operator==(const Recurrence &o) const {
        return frequency == o.frequency && interval == o.interval && weekdays == o.weekdays
               && monthDay == o.monthDay && month == o.month && weekStart == o.weekStart && time == o.time
               && end == o.end;
    }
    bool operator!=(const Recurrence &o) const { return !(*this == o); }

    // Rule text such as "FREQ=WEEKLY;BYDAY=TH;UNTIL=20261130", with or
    // without "RRULE:". Anything outside the subset is refused with a
    // message that names it, never silently dropped.
    static bool fromRule(const QString &text, Recurrence *out, QString *error);
    // The canonical text: parts in a fixed order, defaults left out.
    QString toRule() const;
    // RFC 5545's RRULE for the same dates, for the calendar feed; the rule
    // must be pinned. `dateTime` says whether the event's DTSTART has a time:
    // UNTIL then has the same value type (RFC 5545 3.3.10), the end of the
    // last day in `zone`, written in UTC.
    QString toCalendarRule(bool dateTime, const QTimeZone &zone) const;

    // This rule with every pin it lacks taken from `anchor`, the date the
    // series currently stands on: weekly gets the anchor's weekday, monthly
    // its day, yearly its day and month. Set pins are kept, so a moved
    // occurrence does not move the series.
    Recurrence pinnedTo(const QDate &anchor) const;
    bool hasWeekday(int isoDay) const { return weekdays & (1 << (isoDay - 1)); }

    // "Every Thursday until 30 November", in the interface language; the
    // year shows when it is not `today`'s.
    QString describe(const QDate &today) const;
};

// A rule text this build cannot read: from a newer version, or written to
// the database by hand. It is kept verbatim, shown as "repeats (unsupported
// rule)" and never expanded; completing the task creates no successor.
struct UnsupportedRule {
    QString text;
    bool operator==(const UnsupportedRule &o) const { return text == o.text; }
};

// What a task carries: no rule, a rule, or a rule kept but not understood.
using Repeat = std::variant<std::monostate, Recurrence, UnsupportedRule>;

// Stored or exported text -> Repeat: empty is no rule, a rule outside the
// subset is an UnsupportedRule.
Repeat repeatFromText(const QString &text);
// Repeat -> the text stored and exported; empty for no rule.
QString repeatText(const Repeat &repeat);
// The sentence for what a task carries ("Every Thursday until 30
// November"), "repeats (unsupported rule)" for a rule this build cannot
// read, empty for none.
QString describeRepeat(const Repeat &repeat, const QDate &today);
inline bool hasRepeat(const Repeat &repeat) { return !std::holds_alternative<std::monostate>(repeat); }
