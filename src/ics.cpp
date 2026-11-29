#include "ics.h"

#include <QDateTime>
#include <QJsonArray>
#include <QObject>
#include <QStringList>
#include <QTimeZone>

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
        if (start.date.isValid() && start.time.isValid()) {
            const QDateTime from(start.date, start.time, zone);
            const int minutes = task.value(QLatin1String("duration_min")).toInt();
            lines << QStringLiteral("DTSTART:") + utc(from)
                  << QStringLiteral("DTEND:") + utc(from.addSecs(60LL * (minutes > 0 ? minutes : kDefaultMinutes)));
        } else {
            // A date without a time, or only a deadline: an all-day event.
            const QDate date = start.date.isValid() ? start.date : deadline.date;
            lines << QStringLiteral("DTSTART;VALUE=DATE:") + day(date)
                  << QStringLiteral("DTEND;VALUE=DATE:") + day(date.addDays(1));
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
