#include "dateannotate.h"

#include <QDateTime>
#include <QHash>
#include <QLocale>
#include <QRegularExpression>
#include <QStringList>

#include "actions.h"
#include "datewords.h"

namespace {

// Spoken clock times: "halv tre" = 14:30, "kvart i tre" = 14:45, "kvart over
// tre" = 15:15, "quarter past four" = 16:15, "half past three" = 15:30. The
// named hour is read within a working day: 7 to 11 is the morning ("halv ni"
// = 08:30), 12 is noon, and 1 to 6 the afternoon ("kvart over fem" = 17:15).
bool parseNumberWordTime(const QString &phrase, QTime *time) {
    static const QRegularExpression re(
        QStringLiteral("^(%1)\\s+(\\w+)$").arg(DateVocabulary::clockPhrasePattern()));
    const auto m = re.match(phrase.toLower());
    if (!m.hasMatch())
        return false;
    const int hour = DateVocabulary::numberWord(m.captured(2));
    if (hour == 0)
        return false;
    const int h = hour <= 6 ? hour + 12 : hour;
    const int minutes = h * 60 + DateVocabulary::clockPhraseOffset(m.captured(1));
    *time = QTime(0, 0).addSecs(((minutes + 24 * 60) % (24 * 60)) * 60);
    return time->isValid();
}

bool isBareNumber(const QString &word) {
    static const QRegularExpression re(QStringLiteral("^\\d{1,2}$"));
    return re.match(word).hasMatch();
}

// A day number on its own, perhaps after an article: "2nd", "12.", "the 2nd",
// "den 12". Unlike in a date field, in free text it is just as often a count
// ("the 2nd chapter", "12. kapitel").
bool isLoneDayNumber(const QStringList &words) {
    static const QRegularExpression day(QStringLiteral("^\\d{1,2}(?:st|nd|rd|th|\\.)?$"),
                                        QRegularExpression::CaseInsensitiveOption);
    if (words.size() > 2 || !day.match(words.last()).hasMatch())
        return false;
    return words.size() == 1 || DateVocabulary::isDayArticle(words.first().toLower());
}

// What may follow a lone day number for it to be a date: nothing, a month
// or a weekday.
bool endsADate(const QString &nextWord) {
    static const QRegularExpression trailing(QStringLiteral("\\W+$"));
    const QString word = nextWord.toLower().remove(trailing);
    return DateVocabulary::month(word) != 0 || DateVocabulary::weekday(word) != 0;
}

// "kl. 14:30", "14.30" (when dotted numbers are times), "2pm".
bool isTimeOnlyPhrase(const QString &phrase) {
    static const QString pattern = QStringLiteral("^(?:%1)?\\s*\\d{1,2}(?:%2\\d{2})?\\s*(?:am|pm|a\\.m\\.|p\\.m\\.)?$");
    static const QRegularExpression dotted(pattern.arg(DateVocabulary::timePrefixPattern(), QStringLiteral("[:.]")),
                                           QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression colon(pattern.arg(DateVocabulary::timePrefixPattern(), QStringLiteral(":")),
                                          QRegularExpression::CaseInsensitiveOption);
    const QString text = phrase.trimmed();
    if (colon.match(text).hasMatch())
        return true;
    // A dotted one when dots are times, or when it can only be a time (see
    // DateConvention::dottedReadsAsTime): "kl. 14.30", "14.30", "2.30 pm".
    static const QRegularExpression parts(QStringLiteral("(\\d{1,2})\\.(\\d{2})\\s*(am|pm|a\\.m\\.|p\\.m\\.)?$"),
                                          QRegularExpression::CaseInsensitiveOption);
    const auto d = dotted.match(text);
    const auto p = parts.match(text);
    if (!d.hasMatch())
        return false;
    if (!p.hasMatch())
        return true; // no dot at all: "kl. 9", "2pm"
    return DateConvention::active().dottedReadsAsTime(p.captured(1).toInt(), p.captured(2).toInt(),
                                                      p.capturedStart(1) > 0 && !text.left(p.capturedStart(1)).trimmed().isEmpty(),
                                                      !p.captured(3).isEmpty());
}

QString annotationFor(const QString &phrase, const QDate &today) {
    // Spoken clock times first -- parseDateTime does not know those.
    QTime wordTime;
    if (parseNumberWordTime(phrase, &wordTime))
        return wordTime.toString(QStringLiteral("HH:mm"));

    if (isTimeOnlyPhrase(phrase)) {
        QDateTime when;
        bool hasTime = false;
        if (Actions::parseDateTime(phrase, today, &when, &hasTime) && hasTime)
            return when.time().toString(QStringLiteral("HH:mm"));
        return {};
    }

    QDateTime when;
    bool hasTime = false;
    if (!Actions::parseDateTime(phrase, today, &when, &hasTime))
        return {};
    QString out = QLocale(QLocale::English).dayName(when.date().dayOfWeek(), QLocale::LongFormat)
                  + QLatin1Char(' ') + when.date().toString(Qt::ISODate);
    if (hasTime)
        out += QLatin1Char(' ') + when.time().toString(QStringLiteral("HH:mm"));
    return out;
}

} // namespace

QString annotateDates(const QString &text, const QDate &today) {
    // Tokenize into words with their positions, keeping everything else.
    static const QRegularExpression wordRe(QStringLiteral("\\S+"));
    struct Word { qsizetype pos; qsizetype len; QString text; };
    QList<Word> words;
    auto it = wordRe.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        words.append({m.capturedStart(), m.capturedLength(), m.captured(0)});
    }

    QString out;
    int cursor = 0;
    int i = 0;
    while (i < words.size()) {
        bool annotated = false;
        // Longest phrase first (up to 4 words), so "friday 12" wins over "friday".
        for (int len = qMin(4, words.size() - i); len >= 1 && !annotated; --len) {
            QStringList parts;
            for (int k = 0; k < len; ++k)
                parts << words[i + k].text;
            const QString phrase = parts.join(QLatin1Char(' '));
            // A bare number alone is usually a duration ("3 hours"), not a date.
            if (len == 1 && isBareNumber(words[i].text))
                break;
            // A number followed by a duration unit is never a clock time:
            // "onsdag 3 timer" is Wednesday, not Wednesday 03:00.
            if (isBareNumber(words[i + len - 1].text) && i + len < words.size()
                && DateVocabulary::isDurationUnit(words[i + len].text))
                continue;
            if (isLoneDayNumber(parts) && i + len < words.size() && !endsADate(words[i + len].text))
                continue;
            const QString annotation = annotationFor(phrase.toLower(), today);
            if (annotation.isEmpty())
                continue;
            out += text.mid(cursor, words[i].pos - cursor);
            out += phrase + QStringLiteral(" [%1]").arg(annotation);
            cursor = words[i + len - 1].pos + words[i + len - 1].len;
            i += len;
            annotated = true;
        }
        if (!annotated)
            ++i;
    }
    out += text.mid(cursor);
    return out;
}
