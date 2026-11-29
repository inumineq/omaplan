#include "ics.h"

#include <QDateTime>
#include <QJsonArray>
#include <QObject>
#include <QStringList>
#include <QTimeZone>
#include <optional>

#include "recurrence.h"

namespace {

// A TEXT value (RFC 5545 3.3.11). Titles, notes and projects may come from an
// AI or an agent, so nothing in them may end the property or the line:
// backslash, semicolon, comma and every line break are escaped, and the other
// control characters, which TEXT does not allow, are dropped.
QString text(const QString &value) {
    QString out;
    out.reserve(value.size());
    for (qsizetype i = 0; i < value.size(); ++i) {
        const QChar c = value.at(i);
        if (c == QLatin1Char('\\'))
            out += QLatin1String("\\\\");
        else if (c == QLatin1Char(';'))
            out += QLatin1String("\\;");
        else if (c == QLatin1Char(','))
            out += QLatin1String("\\,");
        else if (c == QLatin1Char('\r') || c == QLatin1Char('\n')) {
            if (c == QLatin1Char('\r') && i + 1 < value.size() && value.at(i + 1) == QLatin1Char('\n'))
                ++i;
            out += QLatin1String("\\n");
        } else if ((c.unicode() < 0x20 && c != QLatin1Char('\t')) || c.unicode() == 0x7f)
            continue;
        else
            out += c;
    }
    return out;
}

// One content line, folded so no line is longer than 75 octets (RFC 5545
// 3.1); a fold never splits a UTF-8 sequence.
QByteArray contentLine(const QString &line) {
    const QByteArray bytes = line.toUtf8();
    QByteArray out;
    qsizetype start = 0;
    qsizetype width = 75;
    while (bytes.size() - start > width) {
        qsizetype cut = start + width;
        while ((uchar(bytes.at(cut)) & 0xC0) == 0x80) // a continuation byte starts no line
            --cut;
        out += bytes.mid(start, cut - start) + "\r\n ";
        start = cut;
        width = 74; // the leading space counts
    }
    return out + bytes.mid(start) + "\r\n";
}

// "2026-11-27" or "2026-11-27T12:00", local wall time as plan.json writes it.
struct Moment {
    QDate date;
    QTime time; // invalid for a date without a time
};

Moment moment(const QJsonValue &value) {
    const QString s = value.toString();
    if (s.size() == 10)
        return {QDate::fromString(s, Qt::ISODate), {}};
    if (s.size() == 16 && s.at(10) == QLatin1Char('T')) {
        const QTime time = QTime::fromString(s.mid(11), QStringLiteral("HH:mm"));
        if (time.isValid())
            return {QDate::fromString(s.left(10), Qt::ISODate), time};
    }
    return {};
}

QString utc(const QDateTime &instant) {
    return instant.toUTC().toString(QStringLiteral("yyyyMMdd'T'HHmmss'Z'"));
}

QString day(const QDate &date) { return date.toString(QStringLiteral("yyyyMMdd")); }

// A task without a duration gets the timeline's default: 30 minutes.
constexpr int kDefaultMinutes = 30;

// Local wall time, for a property with TZID.
QString local(const QDateTime &moment) { return moment.toString(QStringLiteral("yyyyMMdd'T'HHmmss")); }

QString offset(int seconds) {
    const int minutes = std::abs(seconds) / 60;
    return QStringLiteral("%1%2%3")
        .arg(seconds < 0 ? QLatin1Char('-') : QLatin1Char('+'))
        .arg(minutes / 60, 2, 10, QLatin1Char('0'))
        .arg(minutes % 60, 2, 10, QLatin1Char('0'));
}

// The zone's transitions in `year`, by UTC instant.
QTimeZone::OffsetDataList transitionsIn(const QTimeZone &zone, int year) {
    return zone.transitions(QDateTime(QDate(year, 1, 1), QTime(0, 0), QTimeZone::UTC),
                            QDateTime(QDate(year + 1, 1, 1), QTime(0, 0), QTimeZone::UTC).addSecs(-1));
}

// One observance of a VTIMEZONE: from `t` on, the zone is at t's offset.
// DTSTART is the local time the change happens at, read before it.
QStringList observance(const QTimeZone::OffsetData &t, int offsetBefore, const QString &rule) {
    const QString kind = t.daylightTimeOffset != 0 ? QStringLiteral("DAYLIGHT") : QStringLiteral("STANDARD");
    QStringList out = {QStringLiteral("BEGIN:") + kind,
                       QStringLiteral("DTSTART:") + local(t.atUtc.toUTC().addSecs(offsetBefore)),
                       QStringLiteral("TZOFFSETFROM:") + offset(offsetBefore),
                       QStringLiteral("TZOFFSETTO:") + offset(t.offsetFromUtc)};
    if (!rule.isEmpty())
        out << QStringLiteral("RRULE:") + rule;
    if (!t.abbreviation.isEmpty())
        out << QStringLiteral("TZNAME:") + text(t.abbreviation);
    out << QStringLiteral("END:") + kind;
    return out;
}

// The yearly rule a transition follows ("FREQ=YEARLY;BYMONTH=3;BYDAY=-1SU"
// for the last Sunday of March), if every year from `year` for 30 years
// has its transition there at the same local time; else empty.
QString yearlyRule(const QTimeZone &zone, const QTimeZone::OffsetData &t, int offsetBefore, int index, int year) {
    static const char *const days[] = {"MO", "TU", "WE", "TH", "FR", "SA", "SU"};
    const QDateTime wall = t.atUtc.toUTC().addSecs(offsetBefore);
    const QDate date = wall.date();
    const bool last = date.day() + 7 > date.daysInMonth();
    const int nth = (date.day() - 1) / 7 + 1;
    for (int y = year + 1; y <= year + 30; ++y) {
        const QTimeZone::OffsetDataList later = transitionsIn(zone, y);
        if (later.size() != 2)
            return {};
        const QTimeZone::OffsetData &u = later.at(index);
        const QDateTime uWall = u.atUtc.toUTC().addSecs(offsetBefore);
        const QDate d = uWall.date();
        if (u.offsetFromUtc != t.offsetFromUtc || uWall.time() != wall.time() || d.month() != date.month()
            || d.dayOfWeek() != date.dayOfWeek() || (last ? d.day() + 7 <= d.daysInMonth() : (d.day() - 1) / 7 + 1 != nth))
            return {};
    }
    return QStringLiteral("FREQ=YEARLY;BYMONTH=%1;BYDAY=%2%3")
        .arg(date.month())
        .arg(last ? QStringLiteral("-1") : QString::number(nth))
        .arg(QLatin1String(days[date.dayOfWeek() - 1]));
}

// A VTIMEZONE for `zone` from `year` on, for repeating events with a time
// (RFC 5545 3.6.5): a series in UTC would move an hour at every daylight
// saving change, so it is written in the zone's wall time. Two yearly
// observances when the zone keeps a yearly pattern for the next 30 years,
// else each change of those years written out. Empty for a zone without
// changes, whose UTC times keep their wall time anyway.
QStringList vtimezone(const QTimeZone &zone, int year) {
    const QTimeZone::OffsetDataList first = transitionsIn(zone, year);
    QStringList out;
    if (first.size() == 2) {
        QStringList parts;
        for (int i = 0; i < 2; ++i) {
            const int before = first.at(1 - i).offsetFromUtc;
            const QString rule = yearlyRule(zone, first.at(i), before, i, year);
            if (rule.isEmpty()) {
                parts.clear();
                break;
            }
            parts << observance(first.at(i), before, rule);
        }
        out = parts;
    }
    if (out.isEmpty()) {
        int before = zone.offsetFromUtc(QDateTime(QDate(year, 1, 1), QTime(0, 0), QTimeZone::UTC));
        bool any = false;
        for (int y = year; y <= year + 30; ++y)
            for (const QTimeZone::OffsetData &t : transitionsIn(zone, y)) {
                out << observance(t, before, QString());
                before = t.offsetFromUtc;
                any = true;
            }
        if (!any)
            return {};
        // The offset the year starts at, so the time before the first change is defined.
        QTimeZone::OffsetData start;
        start.atUtc = QDateTime(QDate(year, 1, 1), QTime(0, 0), QTimeZone::UTC);
        start.offsetFromUtc = zone.offsetFromUtc(start.atUtc);
        start.daylightTimeOffset = zone.daylightTimeOffset(start.atUtc);
        start.abbreviation = zone.abbreviation(start.atUtc);
        out = observance(start, start.offsetFromUtc, QString()) + out;
    }
    return QStringList{QStringLiteral("BEGIN:VTIMEZONE"), QStringLiteral("TZID:") + QString::fromUtf8(zone.id())} + out
           + QStringList{QStringLiteral("END:VTIMEZONE")};
}

// A task's repeat rule from plan.json, if this build reads it.
std::optional<Recurrence> recurrenceOf(const QJsonObject &task) {
    const QJsonObject repeat = task.value(QLatin1String("repeat")).toObject();
    Recurrence rule;
    QString error;
    if (!repeat.value(QLatin1String("supported")).toBool()
        || !Recurrence::fromRule(repeat.value(QLatin1String("rule")).toString(), &rule, &error))
        return std::nullopt;
    return rule;
}

} // namespace

namespace Ics {

QByteArray calendar(const QJsonObject &plan) {
    // Times are converted to UTC from the plan's zone: every calendar app
    // reads UTC the same way, where floating times are read in whatever
    // zone the app picks and TZID needs a VTIMEZONE with the zone's rules.
    QTimeZone zone(plan.value(QLatin1String("timezone")).toString().toUtf8());
    if (!zone.isValid())
        zone = QTimeZone::UTC;
    QDateTime exported = QDateTime::fromString(plan.value(QLatin1String("exported")).toString(), Qt::ISODate);
    if (!exported.isValid())
        exported = QDateTime(QDate(1970, 1, 1), QTime(0, 0), QTimeZone::UTC);

    // A repeating task with a time is written in the zone's wall time,
    // with a VTIMEZONE from the year its series starts (vtimezone).
    QStringList vtimezoneLines;
    {
        int firstYear = 0;
        for (const QJsonValue &value : plan.value(QLatin1String("tasks")).toArray()) {
            const QJsonObject task = value.toObject();
            const Moment start = moment(task.value(QLatin1String("start")));
            if (start.time.isValid() && recurrenceOf(task) && (!firstYear || start.date.year() < firstYear))
                firstYear = start.date.year();
        }
        if (firstYear)
            vtimezoneLines = vtimezone(zone, firstYear);
    }
    const bool zoned = !vtimezoneLines.isEmpty();
    const QString tzid = QStringLiteral(";TZID=") + QString::fromUtf8(zone.id()) + QLatin1Char(':');

    QStringList lines = {
        QStringLiteral("BEGIN:VCALENDAR"),
        QStringLiteral("VERSION:2.0"),
        QStringLiteral("PRODID:-//Omaplan//Omaplan//EN"),
        QStringLiteral("CALSCALE:GREGORIAN"),
        QStringLiteral("METHOD:PUBLISH"),
        QStringLiteral("X-WR-CALNAME:Omaplan"),
        QStringLiteral("REFRESH-INTERVAL;VALUE=DURATION:PT1H"),
        QStringLiteral("X-PUBLISHED-TTL:PT1H"),
    };
    lines << vtimezoneLines;
    for (const QJsonValue &value : plan.value(QLatin1String("tasks")).toArray()) {
        const QJsonObject task = value.toObject();
        const Moment start = moment(task.value(QLatin1String("start")));
        const Moment deadline = moment(task.value(QLatin1String("deadline")));
        if (!start.date.isValid() && !deadline.date.isValid())
            continue; // not scheduled: nothing to put in a calendar

        const QString title = task.value(QLatin1String("title")).toString();
        QString summary = start.date.isValid() ? title : QObject::tr("Deadline: %1").arg(title);
        if (task.value(QLatin1String("status")).toString() == QLatin1String("done"))
            summary = QStringLiteral("✓ ") + summary;
        const QDateTime modified =QDateTime::fromString(task.value(QLatin1String("modified")).toString(), Qt::ISODate);

        lines << QStringLiteral("BEGIN:VEVENT")
              << QStringLiteral("UID:") + text(task.value(QLatin1String("id")).toString()) + QStringLiteral("@omaplan")
              << QStringLiteral("DTSTAMP:") + utc(modified.isValid() ? modified : exported);
        const std::optional<Recurrence> rule = recurrenceOf(task);
        const bool timed = start.date.isValid() && start.time.isValid();
        if (timed) {
            const QDateTime from(start.date, start.time, zone);
            const QDateTime to = from.addSecs(60LL * (task.value(QLatin1String("duration_min")).toInt() > 0
                                                          ? task.value(QLatin1String("duration_min")).toInt()
                                                          : kDefaultMinutes));
            if (rule && zoned)
                lines << QStringLiteral("DTSTART") + tzid + local(from) << QStringLiteral("DTEND") + tzid + local(to);
            else
                lines << QStringLiteral("DTSTART:") + utc(from) << QStringLiteral("DTEND:") + utc(to);
        } else {
            // A date without a time, or only a deadline: an all-day event.
            const QDate date = start.date.isValid() ? start.date : deadline.date;
            lines << QStringLiteral("DTSTART;VALUE=DATE:") + day(date)
                  << QStringLiteral("DTEND;VALUE=DATE:") + day(date.addDays(1));
        }
        // The series from this occurrence on; the plan's rule is pinned to
        // it (the stored rules are), and RFC 5545 counts DTSTART as the
        // first occurrence even off the pattern, as Omaplan does. A done
        // task has no rule left: its successor carries it, so the two
        // never make overlapping series.
        if (rule) {
            const QDate anchor = start.date.isValid() ? start.date : deadline.date;
            lines << QStringLiteral("RRULE:") + rule->pinnedTo(anchor).toCalendarRule(timed, zone);
        }
        lines << QStringLiteral("SUMMARY:") + text(summary);

        QStringList description;
        const QString notes = task.value(QLatin1String("notes")).toString();
        if (!notes.isEmpty())
            description << notes;
        if (deadline.date.isValid())
            description << QObject::tr("Deadline: %1")
                               .arg(deadline.date.toString(Qt::ISODate)
                                    + (deadline.time.isValid() ? QLatin1Char(' ') + deadline.time.toString(QStringLiteral("HH:mm"))
                                                               : QString()));
        if (!description.isEmpty())
            lines << QStringLiteral("DESCRIPTION:") + text(description.join(QLatin1Char('\n')));
        const QString project = task.value(QLatin1String("project")).toString();
        if (!project.isEmpty())
            lines << QStringLiteral("CATEGORIES:") + text(project);
        // Omaplan's 1-3 on iCalendar's 1-9 scale: high, medium, low.
        const int priority = task.value(QLatin1String("priority")).toInt();
        if (priority >= 1 && priority <= 3)
            lines << QStringLiteral("PRIORITY:") + QString::number(priority * 4 - 3);
        lines << QStringLiteral("END:VEVENT");
    }
    lines << QStringLiteral("END:VCALENDAR");

    QByteArray out;
    for (const QString &line : lines)
        out += contentLine(line);
    return out;
}

} // namespace Ics
