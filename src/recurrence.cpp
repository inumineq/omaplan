#include "recurrence.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QLocale>
#include <QRegularExpression>
#include <QStringList>
#include <algorithm>
#include <limits>

#include "task.h"

namespace {

const char *const kDayCodes[] = {"MO", "TU", "WE", "TH", "FR", "SA", "SU"};

int dayFromCode(const QString &code) {
    for (int d = 1; d <= 7; ++d)
        if (code == QLatin1String(kDayCodes[d - 1]))
            return d;
    return 0;
}

bool wholeNumber(const QString &text, int min, int max, int *out) {
    static const QRegularExpression digits(QStringLiteral("^\\d{1,5}$"));
    if (!digits.match(text).hasMatch())
        return false;
    const int value = text.toInt();
    if (value < min || value > max)
        return false;
    *out = value;
    return true;
}

// UNTIL as a date: 20261130, or a date-time (20261130T235959Z, local
// without the Z), of which the local date counts.
QDate untilDate(const QString &text) {
    static const QRegularExpression form(QStringLiteral("^(\\d{8})(T\\d{6}(Z)?)?$"));
    const auto m = form.match(text);
    if (!m.hasMatch())
        return {};
    if (m.captured(2).isEmpty())
        return QDate::fromString(m.captured(1), QStringLiteral("yyyyMMdd"));
    QDateTime when = QDateTime::fromString(m.captured(1) + m.captured(2).left(7), QStringLiteral("yyyyMMdd'T'HHmmss"));
    if (!m.captured(3).isEmpty()) {
        when.setTimeZone(QTimeZone::UTC);
        when = when.toLocalTime();
    }
    return when.date();
}

// The day `day` of a month, or its last day when it has fewer.
QDate clampedDay(int year, int month, int day) {
    const QDate first(year, month, 1);
    return first.addDays(std::min(day, first.daysInMonth()) - 1);
}

// The wall time `time` on `date`; a time in the spring daylight saving gap
// (02:30 on the last Sunday of March in Europe) does not exist, so the
// occurrence moves to the first minute after the gap (03:00), the next time
// that does. `shifted` says it moved.
QDateTime wallTime(const QDate &date, const QTime &time, bool *shifted) {
    QTime t = time;
    for (int minute = 0; minute < 24 * 60 && QDateTime(date, t).time() != t; ++minute)
        t = t.addSecs(60 - t.second());
    *shifted = *shifted || t != time;
    return QDateTime(date, t);
}

} // namespace

bool Recurrence::fromRule(const QString &input, Recurrence *out, QString *error) {
    const auto fail = [error](const QString &why) {
        if (error)
            *error = why;
        return false;
    };
    QString text = input.trimmed().toUpper();
    if (text.startsWith(QLatin1String("RRULE:")))
        text = text.mid(6);
    if (text.isEmpty())
        return fail(QCoreApplication::translate("Recurrence", "empty repeat rule"));

    QHash<QString, QString> parts;
    for (const QString &part : text.split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
        const qsizetype eq = part.indexOf(QLatin1Char('='));
        if (eq <= 0 || eq == part.size() - 1)
            return fail(QCoreApplication::translate("Recurrence", "repeat rule part is not KEY=VALUE: %1").arg(part));
        const QString key = part.left(eq).trimmed();
        if (parts.contains(key))
            return fail(QCoreApplication::translate("Recurrence", "repeat rule names %1 twice").arg(key));
        parts.insert(key, part.mid(eq + 1).trimmed());
    }

    Recurrence rule;
    const QString freq = parts.take(QStringLiteral("FREQ"));
    if (freq.isEmpty())
        return fail(QCoreApplication::translate("Recurrence", "repeat rule has no FREQ"));
    if (freq == QLatin1String("DAILY"))
        rule.frequency = Frequency::Daily;
    else if (freq == QLatin1String("WEEKLY"))
        rule.frequency = Frequency::Weekly;
    else if (freq == QLatin1String("MONTHLY"))
        rule.frequency = Frequency::Monthly;
    else if (freq == QLatin1String("YEARLY"))
        rule.frequency = Frequency::Yearly;
    else
        return fail(QCoreApplication::translate("Recurrence", "FREQ=%1 is not supported; use DAILY, WEEKLY, MONTHLY or YEARLY").arg(freq));

    if (parts.contains(QStringLiteral("INTERVAL"))
        && !wholeNumber(parts.take(QStringLiteral("INTERVAL")), 1, 99, &rule.interval))
        return fail(QCoreApplication::translate("Recurrence", "INTERVAL must be a whole number from 1 to 99"));

    const auto onlyWith = [&](const char *key, bool allowed, const QString &frequencies) {
        if (parts.contains(QLatin1String(key)) && !allowed)
            return fail(QCoreApplication::translate("Recurrence", "%1 is only supported with FREQ=%2").arg(QLatin1String(key), frequencies));
        return true;
    };
    if (!onlyWith("BYDAY", rule.frequency == Frequency::Weekly, QStringLiteral("WEEKLY"))
        || !onlyWith("WKST", rule.frequency == Frequency::Weekly, QStringLiteral("WEEKLY"))
        || !onlyWith("BYMONTHDAY", rule.frequency == Frequency::Monthly || rule.frequency == Frequency::Yearly,
                     QStringLiteral("MONTHLY / YEARLY"))
        || !onlyWith("BYMONTH", rule.frequency == Frequency::Yearly, QStringLiteral("YEARLY")))
        return false;

    if (parts.contains(QStringLiteral("BYHOUR")) || parts.contains(QStringLiteral("BYMINUTE"))) {
        int hour = -1, minute = -1;
        if (!wholeNumber(parts.take(QStringLiteral("BYHOUR")), 0, 23, &hour)
            || !wholeNumber(parts.take(QStringLiteral("BYMINUTE")), 0, 59, &minute))
            return fail(QCoreApplication::translate("Recurrence", "BYHOUR and BYMINUTE go together, as one time such as BYHOUR=9;BYMINUTE=30"));
        rule.time = QTime(hour, minute);
    }

    if (parts.contains(QStringLiteral("BYDAY"))) {
        const QString value = parts.take(QStringLiteral("BYDAY"));
        for (const QString &code : value.split(QLatin1Char(','))) {
            const int day = dayFromCode(code.trimmed());
            if (!day) // "1MO" (a position in the month) and anything else
                return fail(QCoreApplication::translate("Recurrence", "BYDAY=%1 is not supported; use weekdays such as MO,TH").arg(value));
            rule.weekdays |= 1 << (day - 1);
        }
    }
    if (parts.contains(QStringLiteral("WKST"))) {
        const QString value = parts.take(QStringLiteral("WKST"));
        rule.weekStart = dayFromCode(value);
        if (!rule.weekStart)
            return fail(QCoreApplication::translate("Recurrence", "WKST must be a weekday such as MO, got %1").arg(value));
    }
    if (parts.contains(QStringLiteral("BYMONTHDAY"))
        && !wholeNumber(parts.take(QStringLiteral("BYMONTHDAY")), 1, 31, &rule.monthDay))
        return fail(QCoreApplication::translate("Recurrence", "BYMONTHDAY must be one day from 1 to 31"));
    if (parts.contains(QStringLiteral("BYMONTH"))
        && !wholeNumber(parts.take(QStringLiteral("BYMONTH")), 1, 12, &rule.month))
        return fail(QCoreApplication::translate("Recurrence", "BYMONTH must be one month from 1 to 12"));

    const bool hasUntil = parts.contains(QStringLiteral("UNTIL")), hasCount = parts.contains(QStringLiteral("COUNT"));
    if (hasUntil && hasCount)
        return fail(QCoreApplication::translate("Recurrence", "a repeat rule ends with UNTIL or COUNT, not both"));
    if (hasUntil) {
        const QString value = parts.take(QStringLiteral("UNTIL"));
        const QDate last = untilDate(value);
        if (!last.isValid())
            return fail(QCoreApplication::translate("Recurrence", "UNTIL must be a date such as 20261130, got %1").arg(value));
        rule.end = Until{last};
    }
    if (hasCount) {
        int count = 0;
        if (!wholeNumber(parts.take(QStringLiteral("COUNT")), 1, 9999, &count))
            return fail(QCoreApplication::translate("Recurrence", "COUNT must be a whole number from 1 to 9999"));
        rule.end = Count{count};
    }
    if (!parts.isEmpty()) {
        QStringList rest = parts.keys();
        rest.sort();
        return fail(QCoreApplication::translate("Recurrence", "%1 is not supported in a repeat rule").arg(rest.join(QStringLiteral(", "))));
    }
    *out = rule;
    return true;
}

QString Recurrence::toRule() const {
    static const char *const names[] = {"DAILY", "WEEKLY", "MONTHLY", "YEARLY"};
    QStringList parts{QStringLiteral("FREQ=") + QLatin1String(names[int(frequency)])};
    if (interval > 1)
        parts << QStringLiteral("INTERVAL=%1").arg(interval);
    if (frequency == Frequency::Weekly && weekdays) {
        QStringList days;
        for (int d = 1; d <= 7; ++d)
            if (hasWeekday(d))
                days << QLatin1String(kDayCodes[d - 1]);
        parts << QStringLiteral("BYDAY=") + days.join(QLatin1Char(','));
    }
    if (frequency == Frequency::Yearly && month)
        parts << QStringLiteral("BYMONTH=%1").arg(month);
    if ((frequency == Frequency::Monthly || frequency == Frequency::Yearly) && monthDay)
        parts << QStringLiteral("BYMONTHDAY=%1").arg(monthDay);
    if (time.isValid())
        parts << QStringLiteral("BYHOUR=%1;BYMINUTE=%2").arg(time.hour()).arg(time.minute());
    if (frequency == Frequency::Weekly && weekStart != 1)
        parts << QStringLiteral("WKST=") + QLatin1String(kDayCodes[weekStart - 1]);
    if (const auto *until = std::get_if<Until>(&end))
        parts << QStringLiteral("UNTIL=") + until->last.toString(QStringLiteral("yyyyMMdd"));
    if (const auto *count = std::get_if<Count>(&end))
        parts << QStringLiteral("COUNT=%1").arg(count->occurrences);
    return parts.join(QLatin1Char(';'));
}

QString Recurrence::toCalendarRule(bool dateTime, const QTimeZone &zone) const {
    Recurrence plain = *this;
    plain.end = Forever{};
    plain.monthDay = 0;
    QString rule = plain.toRule();
    if (monthDay && frequency != Frequency::Weekly && frequency != Frequency::Daily) {
        // RFC 5545 skips a month without the day; the last of the days from
        // the 28th to it that the month has is the same date clamped.
        if (monthDay <= 28) {
            rule += QStringLiteral(";BYMONTHDAY=%1").arg(monthDay);
        } else {
            QStringList days;
            for (int d = 28; d <= monthDay; ++d)
                days << QString::number(d);
            rule += QStringLiteral(";BYMONTHDAY=%1;BYSETPOS=-1").arg(days.join(QLatin1Char(',')));
        }
    }
    if (const auto *until = std::get_if<Until>(&end)) {
        if (dateTime) {
            const QDateTime last = QDateTime(until->last.addDays(1), QTime(0, 0), zone).addSecs(-1);
            rule += QStringLiteral(";UNTIL=") + last.toUTC().toString(QStringLiteral("yyyyMMdd'T'HHmmss'Z'"));
        } else {
            rule += QStringLiteral(";UNTIL=") + until->last.toString(QStringLiteral("yyyyMMdd"));
        }
    }
    if (const auto *count = std::get_if<Count>(&end))
        rule += QStringLiteral(";COUNT=%1").arg(count->occurrences);
    return rule;
}

Recurrence Recurrence::pinnedTo(const QDate &anchor) const {
    Recurrence rule = *this;
    if (!anchor.isValid())
        return rule;
    if (rule.frequency == Frequency::Weekly && !rule.weekdays)
        rule.weekdays = 1 << (anchor.dayOfWeek() - 1);
    if ((rule.frequency == Frequency::Monthly || rule.frequency == Frequency::Yearly) && !rule.monthDay)
        rule.monthDay = anchor.day();
    if (rule.frequency == Frequency::Yearly && !rule.month)
        rule.month = anchor.month();
    return rule;
}

QString Recurrence::describe(const QDate &today) const {
    const QLocale locale; // the interface language (UiLanguage sets the default)
    QString text;
    switch (frequency) {
    case Frequency::Daily:
        text = QCoreApplication::translate("Recurrence", "Every %n days", nullptr, interval);
        break;
    case Frequency::Weekly: {
        QStringList names;
        for (int i = 0; i < 7; ++i) {
            const int d = (weekStart - 1 + i) % 7 + 1;
            if (hasWeekday(d))
                names << locale.dayName(d, QLocale::LongFormat);
        }
        if (names.isEmpty())
            text = QCoreApplication::translate("Recurrence", "Every %n weeks", nullptr, interval);
        else if (interval == 1)
            text = QCoreApplication::translate("Recurrence", "Every %1").arg(locale.createSeparatedList(names));
        else
            text = QCoreApplication::translate("Recurrence", "Every %n weeks on %1", nullptr, interval).arg(locale.createSeparatedList(names));
        break;
    }
    case Frequency::Monthly:
        text = monthDay ? QCoreApplication::translate("Recurrence", "Every %n months on day %1", nullptr, interval).arg(monthDay) : QCoreApplication::translate("Recurrence", "Every %n months", nullptr, interval);
        break;
    case Frequency::Yearly:
        text = monthDay && month
                   ? QCoreApplication::translate("Recurrence", "Every %n years on %1", nullptr, interval)
                         .arg(locale.toString(QDate(2000, month, monthDay), QCoreApplication::translate("Recurrence", "d MMMM")))
                   : QCoreApplication::translate("Recurrence", "Every %n years", nullptr, interval);
        break;
    }
    if (const auto *until = std::get_if<Until>(&end))
        text += QCoreApplication::translate("Recurrence", " until %1").arg(locale.toString(until->last, until->last.year() == today.year() ? QCoreApplication::translate("Recurrence", "d MMMM")
                                                                                                   : QCoreApplication::translate("Recurrence", "d MMMM yyyy")));
    if (const auto *count = std::get_if<Count>(&end))
        text += QCoreApplication::translate("Recurrence", ", %n times", nullptr, count->occurrences);
    return text;
}

Repeat repeatFromText(const QString &text) {
    if (text.trimmed().isEmpty())
        return std::monostate{};
    Recurrence rule;
    if (Recurrence::fromRule(text, &rule, nullptr))
        return rule;
    return UnsupportedRule{text};
}

QString repeatText(const Repeat &repeat) {
    if (const auto *rule = std::get_if<Recurrence>(&repeat))
        return rule->toRule();
    if (const auto *kept = std::get_if<UnsupportedRule>(&repeat))
        return kept->text;
    return {};
}

QString describeRepeat(const Repeat &repeat, const QDate &today) {
    if (const auto *rule = std::get_if<Recurrence>(&repeat))
        return rule->describe(today);
    return hasRepeat(repeat) ? QCoreApplication::translate("Recurrence", "repeats (unsupported rule)") : QString();
}

// ---------------------------------------------------------------------------
// Occurrences

QDate seriesDate(const Task &task) {
    if (task.start.isValid())
        return task.start.date();
    return task.deadline.isValid() ? task.deadline.date() : QDate();
}

QTime timeOfSeries(const Task &task) {
    if (task.start.isValid())
        return task.startHasTime ? task.start.time() : QTime();
    return task.deadline.isValid() && task.deadlineHasTime ? task.deadline.time() : QTime();
}

QList<Occurrence> occurrences(const Task &task, const QDate &from, const QDate &to, int limit) {
    QList<Occurrence> found;
    const auto *given = std::get_if<Recurrence>(&task.repeat);
    const QDate anchor = seriesDate(task);
    if (!given || !anchor.isValid() || limit <= 0)
        return found;
    const Recurrence rule = given->pinnedTo(anchor);
    const QTime seriesTime = rule.time.isValid() ? rule.time : timeOfSeries(task);
    const QDate until = std::holds_alternative<Recurrence::Until>(rule.end) ? std::get<Recurrence::Until>(rule.end).last
                                                                          : QDate();
    // COUNT includes the task itself, so it allows COUNT - 1 more.
    const int maxIndex = std::holds_alternative<Recurrence::Count>(rule.end)
                             ? std::get<Recurrence::Count>(rule.end).occurrences - 1
                             : std::numeric_limits<int>::max();
    const QDate last = until.isValid() && (!to.isValid() || until < to) ? until : to;

    int index = 0;
    // True once a candidate lies past `last` (or the count): the series is
    // in date order, so nothing later can be found.
    const auto take = [&](const QDate &date) {
        if (date <= anchor)
            return false;
        if ((last.isValid() && date > last) || index >= maxIndex)
            return true;
        ++index;
        if (from.isValid() && date < from)
            return false;
        Occurrence occurrence;
        occurrence.index = index;
        occurrence.date = date;
        const qint64 days = anchor.daysTo(date);
        // The series' time is the rule's when it has one (this task's was
        // moved out of a gap), else the task's own.
        if (task.start.isValid())
            occurrence.start = task.startHasTime ? wallTime(date, seriesTime, &occurrence.shifted)
                                                 : QDateTime(date, QTime(0, 0));
        if (task.deadline.isValid()) {
            const QDate due = task.deadline.date().addDays(days);
            occurrence.deadline = task.deadlineHasTime
                                      ? wallTime(due, task.start.isValid() ? task.deadline.time() : seriesTime, &occurrence.shifted)
                                      : QDateTime(due, QTime(0, 0));
        }
        found.append(occurrence);
        return found.size() >= limit;
    };

    // A bound on the periods walked, so an end date thousands of years out
    // cannot hang a view: 400 years of days.
    constexpr int kMaxPeriods = 400 * 366;
    switch (rule.frequency) {
    case Recurrence::Frequency::Daily:
        for (int p = 1; p < kMaxPeriods; ++p)
            if (take(anchor.addDays(qint64(p) * rule.interval)))
                break;
        break;
    case Recurrence::Frequency::Weekly: {
        // Weeks are counted from the one the task lies in, starting on WKST.
        const QDate week = anchor.addDays(-((anchor.dayOfWeek() - rule.weekStart + 7) % 7));
        bool done = false;
        for (int p = 0; p < kMaxPeriods / 7 && !done; ++p)
            for (int i = 0; i < 7 && !done; ++i) {
                const QDate date = week.addDays(qint64(p) * 7 * rule.interval + i);
                if (rule.hasWeekday(date.dayOfWeek()))
                    done = take(date);
            }
        break;
    }
    case Recurrence::Frequency::Monthly: {
        const QDate first(anchor.year(), anchor.month(), 1);
        for (int p = 0; p < kMaxPeriods / 30; ++p) {
            const QDate month = first.addMonths(p * rule.interval);
            if (take(clampedDay(month.year(), month.month(), rule.monthDay)))
                break;
        }
        break;
    }
    case Recurrence::Frequency::Yearly:
        for (int p = 0; p < 400; ++p)
            if (take(clampedDay(anchor.year() + p * rule.interval, rule.month, rule.monthDay)))
                break;
        break;
    }
    return found;
}
