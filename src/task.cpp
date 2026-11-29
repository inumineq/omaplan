#include "task.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QUuid>

// Validation messages are user-facing (the CLI prints them), so they go through
// Qt's translators like everything else.

const QStringList Task::guessableFields() {
    return {"start", "duration_minutes", "deadline", "project", "priority"};
}

QString Task::newId() {
    return QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QString Task::statusToString(Status status) {
    return status == Status::Done ? QStringLiteral("done") : QStringLiteral("todo");
}

Task::Status Task::statusFromString(const QString &text, bool *ok) {
    if (text == QLatin1String("done")) {
        if (ok) *ok = true;
        return Status::Done;
    }
    // Empty means the default; anything else ("finished", "x") is rejected
    // instead of silently becoming todo.
    if (ok) *ok = text.isEmpty() || text == QLatin1String("todo");
    return Status::Todo;
}

// Line breaks, tabs, escapes: a title is pasted into later AI prompts and
// terminal output, where these would pose as structure.
static bool hasControlCharacter(const QString &text) {
    for (const QChar c : text)
        if (c.category() == QChar::Other_Control || c.category() == QChar::Separator_Line
            || c.category() == QChar::Separator_Paragraph)
            return true;
    return false;
}

QString Task::validate(const Task *stored) const {
    // A value equal to the stored one passes: a rule added later must not
    // lock a task whose other fields the user edits.
    const auto kept = [stored](auto Task::*field, const Task &self) {
        return stored && self.*field == stored->*field;
    };
    const QUuid uuid(id);
    if (uuid.isNull())
        return QCoreApplication::translate("Task", "id is not a UUID: %1").arg(id);
    if (!kept(&Task::title, *this)) {
        if (title.trimmed().isEmpty())
            return QCoreApplication::translate("Task", "title is empty");
        if (title.size() > 200)
            return QCoreApplication::translate("Task", "title is longer than 200 characters");
        if (hasControlCharacter(title))
            return QCoreApplication::translate("Task", "title contains a line break or control character");
    }
    if (!kept(&Task::project, *this)) {
        if (project.size() > 100)
            return QCoreApplication::translate("Task", "project is longer than 100 characters");
        if (hasControlCharacter(project))
            return QCoreApplication::translate("Task", "project contains a line break or control character");
    }
    if (!kept(&Task::priority, *this) && (priority < 1 || priority > 3))
        return QCoreApplication::translate("Task", "priority must be 1..3, got %1").arg(priority);
    if (!kept(&Task::durationMinutes, *this) && durationMinutes < 0)
        return QCoreApplication::translate("Task", "duration must not be negative, got %1").arg(durationMinutes);
    if (start.isValid() && startHasTime && !start.time().isValid())
        return QCoreApplication::translate("Task", "start has a time flag but no valid time");
    if (!kept(&Task::guesses, *this))
        for (const QString &guess : guesses)
            if (!guessableFields().contains(guess))
                return QCoreApplication::translate("Task", "unknown guessed field: %1").arg(guess);
    if (!kept(&Task::captureId, *this) && !captureId.isEmpty() && QUuid(captureId).isNull())
        return QCoreApplication::translate("Task", "capture id is not a UUID: %1").arg(captureId);
    // A rule this build cannot read may stay (it came from a newer one),
    // but it is never written anew.
    if (const auto *unsupported = std::get_if<UnsupportedRule>(&repeat); unsupported && !kept(&Task::repeat, *this)) {
        Recurrence ignored;
        QString why;
        Recurrence::fromRule(unsupported->text, &ignored, &why);
        return why;
    }
    if (hasRepeat(repeat) && !seriesDate(*this).isValid())
        return QCoreApplication::translate("Task", "a repeat rule needs a start or a deadline");
    return {};
}

// JSON dates follow docs/ai-schema.json: YYYY-MM-DD, or YYYY-MM-DDTHH:MM with
// a time — never milliseconds. Date-only values keep hasTime false so the two
// never collapse into each other.
static QString toIso(const QDateTime &dateTime, bool hasTime) {
    if (!dateTime.isValid())
        return {};
    return hasTime ? dateTime.toString(QStringLiteral("yyyy-MM-ddTHH:mm"))
                   : dateTime.date().toString(Qt::ISODate);
}

static QDateTime fromIso(const QString &text, bool hasTime) {
    if (text.isEmpty())
        return {};
    // A date-only field keeps only the date, even when the text carries a
    // time ("2026-11-24T10:00" with has_time false) — never an invalid date.
    if (!hasTime)
        return QDateTime(QDate::fromString(text.left(10), Qt::ISODate), QTime(0, 0));
    QDateTime dateTime = QDateTime::fromString(text, Qt::ISODateWithMs);
    if (!dateTime.isValid())
        dateTime = QDateTime::fromString(text, Qt::ISODate);
    return dateTime;
}

// The rule as --json and MCP show it: its text plus each part typed, so an
// agent need not parse RRULE. Null without a rule; a rule this build cannot
// read has only its text and "supported": false.
QJsonValue repeatToJson(const Repeat &repeat) {
    if (const auto *kept = std::get_if<UnsupportedRule>(&repeat))
        return QJsonObject{{"rule", kept->text}, {"supported", false}};
    const auto *rule = std::get_if<Recurrence>(&repeat);
    if (!rule)
        return QJsonValue::Null;
    static const char *const frequencies[] = {"daily", "weekly", "monthly", "yearly"};
    static const char *const days[] = {"monday", "tuesday", "wednesday", "thursday", "friday", "saturday", "sunday"};
    QJsonArray weekdays;
    for (int d = 1; d <= 7; ++d)
        if (rule->hasWeekday(d))
            weekdays.append(QLatin1String(days[d - 1]));
    const auto *until = std::get_if<Recurrence::Until>(&rule->end);
    const auto *count = std::get_if<Recurrence::Count>(&rule->end);
    return QJsonObject{
        {"rule", rule->toRule()},
        {"supported", true},
        {"frequency", QLatin1String(frequencies[int(rule->frequency)])},
        {"interval", rule->interval},
        {"weekdays", weekdays},
        {"month_day", rule->monthDay ? QJsonValue(rule->monthDay) : QJsonValue()},
        {"month", rule->month ? QJsonValue(rule->month) : QJsonValue()},
        {"time", rule->time.isValid() ? QJsonValue(rule->time.toString(QStringLiteral("HH:mm"))) : QJsonValue()},
        {"until", until ? QJsonValue(until->last.toString(Qt::ISODate)) : QJsonValue()},
        {"count", count ? QJsonValue(count->occurrences) : QJsonValue()},
    };
}

QJsonObject Task::toJson() const {
    QJsonArray guessArray;
    for (const QString &guess : guesses)
        guessArray.append(guess);

    QJsonObject json;
    json["id"] = id;
    json["title"] = title;
    json["notes"] = notes;
    json["project"] = project;
    json["priority"] = priority;
    json["status"] = statusToString(status);
    json["start"] = toIso(start, startHasTime);
    json["start_has_time"] = startHasTime;
    json["duration_minutes"] = durationMinutes;
    json["deadline"] = toIso(deadline, deadlineHasTime);
    json["deadline_has_time"] = deadlineHasTime;
    json["guessed"] = guessArray;
    json["capture_id"] = captureId;
    json["repeat"] = repeatToJson(repeat);
    json["created"] = toIso(created, true);
    json["modified"] = toIso(modified, true);
    return json;
}

QJsonObject Task::toExactJson() const {
    const auto exact = [](const QDateTime &dateTime) {
        return dateTime.isValid() ? dateTime.toString(Qt::ISODateWithMs) : QString();
    };
    QJsonObject json = toJson();
    if (startHasTime)
        json["start"] = exact(start);
    if (deadlineHasTime)
        json["deadline"] = exact(deadline);
    json["created"] = exact(created);
    json["modified"] = exact(modified);
    return json;
}

Task Task::fromJson(const QJsonObject &json, bool *ok) {
    Task task;
    task.id = json["id"].toString();
    task.title = json["title"].toString();
    task.notes = json["notes"].toString();
    task.project = json["project"].toString();
    task.priority = json["priority"].toInt(3);
    bool statusOk = false;
    task.status = statusFromString(json["status"].toString(), &statusOk);
    task.startHasTime = json["start_has_time"].toBool(false);
    task.start = fromIso(json["start"].toString(), task.startHasTime);
    task.durationMinutes = json["duration_minutes"].toInt(0);
    task.deadlineHasTime = json["deadline_has_time"].toBool(false);
    task.deadline = fromIso(json["deadline"].toString(), task.deadlineHasTime);
    // "guesses" is the key before 0.2 (still in older undo history).
    const QJsonArray guessArray =
        (json.contains("guessed") ? json["guessed"] : json["guesses"]).toArray();
    for (const auto &value : guessArray)
        task.guesses.append(value.toString());
    task.captureId = json["capture_id"].toString();
    // The typed object, or (a patch) the rule text alone; history from
    // before repeat rules has neither.
    const QJsonValue repeat = json["repeat"];
    task.repeat = repeatFromText(repeat.isObject() ? repeat.toObject().value("rule").toString() : repeat.toString());
    task.created = fromIso(json["created"].toString(), true);
    task.modified = fromIso(json["modified"].toString(), true);

    // A date text that does not parse makes the task invalid rather than
    // quietly unscheduling it.
    const bool datesOk = (json["start"].toString().isEmpty() || task.start.isValid())
                         && (json["deadline"].toString().isEmpty() || task.deadline.isValid());
    if (ok)
        *ok = statusOk && datesOk;
    return task;
}
