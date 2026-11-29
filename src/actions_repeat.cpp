// Repeat rules as the CLI, MCP and the window accept them: RRULE text or
// words in any language datewords knows (ADR 0007).

#include "actions.h"

#include <QCoreApplication>
#include <QJsonObject>
#include <QRegularExpression>

#include "datewords.h"


bool Actions::parseRepeat(const QString &text, const QDate &today, Recurrence *out, QString *error) {
    const QString trimmed = text.trimmed();
    if (trimmed.startsWith(QLatin1String("FREQ="), Qt::CaseInsensitive)
        || trimmed.startsWith(QLatin1String("RRULE:"), Qt::CaseInsensitive))
        return Recurrence::fromRule(trimmed, out, error);

    const auto fail = [&](const QString &why) {
        if (error)
            *error = why;
        return false;
    };
    const QString unreadable = tr("cannot read the repeat rule \"%1\"; try \"every thursday\", \"monthly until "
                                  "2027-03-01\", \"hver anden uge\" or FREQ=WEEKLY;BYDAY=TH")
                                   .arg(trimmed);
    QStringList words = trimmed.toLower().replace(QLatin1Char(','), QLatin1Char(' ')).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (words.isEmpty())
        return fail(unreadable);

    using DateVocabulary::repeatWord;
    Recurrence rule;
    // "until <date>": everything after the word is the date, in every form
    // the date parser reads ("30 november", "2027-03-01", "30. november").
    for (int i = 0; i < words.size(); ++i) {
        if (repeatWord(words[i]) != RepeatWord::Until)
            continue;
        const QString dateText = words.mid(i + 1).join(QLatin1Char(' '));
        QDateTime last;
        bool hasTime = false;
        QString why;
        if (dateText.isEmpty() || !parseDateTime(dateText, today, &last, &hasTime, &why))
            return fail(tr("repeat until: %1").arg(dateText.isEmpty() ? unreadable : why));
        rule.end = Recurrence::Until{last.date()};
        words = words.mid(0, i);
        break;
    }

    // A number: "2", "2.", "2nd", or a number word ("two", "to").
    static const QRegularExpression numeral(QStringLiteral("^(\\d{1,2})(?:\\.|st|nd|rd|th)?$"));
    const auto number = [](const QString &word) {
        if (const auto m = numeral.match(word); m.hasMatch())
            return m.captured(1).toInt();
        return DateVocabulary::numberWord(word);
    };
    // "<n> times" is a count.
    for (int i = 1; i < words.size(); ++i) {
        if (repeatWord(words[i]) != RepeatWord::Times || !number(words[i - 1]))
            continue;
        if (!std::holds_alternative<Recurrence::Forever>(rule.end))
            return fail(tr("a repeat rule ends with until or a number of times, not both"));
        rule.end = Recurrence::Count{number(words[i - 1])};
        words.remove(i - 1, 2);
        break;
    }

    bool hasFrequency = false;
    const auto setFrequency = [&](Recurrence::Frequency frequency) {
        if (hasFrequency && rule.frequency != frequency)
            return false;
        rule.frequency = frequency;
        hasFrequency = true;
        return true;
    };
    for (const QString &word : words) {
        bool ok = true;
        if (const int day = DateVocabulary::repeatWeekday(word)) {
            rule.weekdays |= 1 << (day - 1);
            ok = setFrequency(Recurrence::Frequency::Weekly);
        } else if (const int n = number(word)) {
            rule.interval = n;
        } else {
            switch (repeatWord(word)) {
            case RepeatWord::Every:
            case RepeatWord::Filler:
                break;
            case RepeatWord::Other:
                rule.interval = 2;
                break;
            case RepeatWord::Daily:
                ok = setFrequency(Recurrence::Frequency::Daily);
                break;
            case RepeatWord::Weekly:
                ok = setFrequency(Recurrence::Frequency::Weekly);
                break;
            case RepeatWord::Monthly:
                ok = setFrequency(Recurrence::Frequency::Monthly);
                break;
            case RepeatWord::Yearly:
                ok = setFrequency(Recurrence::Frequency::Yearly);
                break;
            case RepeatWord::Weekdays:
                rule.weekdays |= 0x1f; // Monday to Friday
                ok = setFrequency(Recurrence::Frequency::Weekly);
                break;
            default:
                ok = false;
            }
        }
        if (!ok)
            return fail(unreadable);
    }
    if (!hasFrequency)
        return fail(unreadable);
    if (rule.interval < 1 || rule.interval > 99)
        return fail(tr("a repeat rule repeats every 1 to 99 days, weeks, months or years"));
    // Weeks for "every other week" begin on dates.week_start; with one week
    // at a time it changes nothing, so the rule stays without it.
    if (rule.frequency == Recurrence::Frequency::Weekly && rule.interval > 1)
        rule.weekStart = DateConvention::active().weekStart;
    *out = rule;
    return true;
}

QJsonObject Actions::guiParseRepeat(const QString &text, const QString &start, const QString &deadline) const {
    const QDate today = QDate::currentDate();
    Recurrence rule;
    QString error;
    const bool ok = parseRepeat(text, today, &rule, &error);
    if (ok) {
        for (const QString &date : {start, deadline}) {
            QDateTime anchor;
            bool hasTime = false;
            if (!date.trimmed().isEmpty() && parseDateTime(date, today, &anchor, &hasTime)) {
                rule = rule.pinnedTo(anchor.date());
                break;
            }
        }
    }
    return {{QStringLiteral("ok"), ok},
            {QStringLiteral("error"), error},
            {QStringLiteral("rule"), ok ? rule.toRule() : QString()},
            {QStringLiteral("text"), ok ? rule.describe(today) : QString()}};
}

QString Actions::guiRepeatText(const QString &stored) const {
    const Repeat repeat = repeatFromText(stored);
    if (const auto *rule = std::get_if<Recurrence>(&repeat))
        return rule->describe(QDate::currentDate());
    return hasRepeat(repeat) ? tr("repeats (unsupported rule)") : QString();
}
