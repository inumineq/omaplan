#pragma once

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <algorithm>

#include "recurrence.h"

// One task in the plan. Dates and times are local time; a value without a
// time keeps hasTime false, so "Friday" and "Friday 09:00" stay distinct.
struct Task {
    enum class Status { Todo, Done };

    QString id;                  // UUID
    QString title;
    QString notes;
    QString project;
    int priority = 3;            // 1..3, 1 = highest
    Status status = Status::Todo;
    QDateTime start;             // invalid = unscheduled
    bool startHasTime = false;   // false = date only
    int durationMinutes = 0;     // 0 = unset; date-only without duration = all-day task
    QDateTime deadline;          // invalid = none; separate from start
    bool deadlineHasTime = false;
    QStringList guesses;         // field names the AI guessed, e.g. "start"
    QString captureId;           // id of the capture this task came from
    Repeat repeat;               // a repeat rule (ADR 0007); the task is its current occurrence
    QDateTime created;
    QDateTime modified;

    // Field names allowed in `guesses` (JSON key `guessed`, as in docs/ai-schema.json).
    static const QStringList guessableFields();

    static QString newId();
    static QString statusToString(Status status);
    static Status statusFromString(const QString &text, bool *ok = nullptr);

    // Empty string when valid, otherwise a human-readable reason. With
    // `stored`, a field equal to its stored value passes, so a value written
    // under older rules does not block editing the task's other fields.
    QString validate(const Task *stored = nullptr) const;

    // Times to the minute, as the export schema has them.
    QJsonObject toJson() const;
    // toJson with times to the millisecond, for copies that must come back
    // exactly: the change log and the task a patch is merged into.
    QJsonObject toExactJson() const;
    // ok is false when the status or a date does not parse. It does not
    // apply validate(): the change log holds tasks written under older
    // rules, so callers taking new input validate themselves.
    static Task fromJson(const QJsonObject &json, bool *ok = nullptr);
};

// The rule as --json, MCP and plan.json show it: {rule, supported,
// frequency, interval, weekdays, month_day, month, time, until, count}, so a
// reader need not parse RRULE; a rule this build cannot read has only its
// text and "supported": false. Null without a rule.
QJsonValue repeatToJson(const Repeat &repeat);

// The date a repeating task's series stands on: its start, else its
// deadline; invalid for a task with neither (which may not repeat).
QDate seriesDate(const Task &task);

// The wall time on seriesDate(): the start's, else the deadline's; invalid
// when that date has no time.
QTime timeOfSeries(const Task &task);

// One later occurrence of a repeating task. The start keeps the task's wall
// time and the deadline its distance from the start, in days.
struct Occurrence {
    QDate date;          // the series date (start, else deadline)
    QDateTime start;     // invalid when the task has no start
    QDateTime deadline;  // invalid when the task has none
    int index = 0;       // 1 = the first after the task itself
    bool shifted = false; // a time fell in a daylight saving gap and moved to its end
};

// The occurrences of the task's rule after the task itself whose date lies
// in [from, to] (an invalid bound is open), in date order, at most `limit`.
// The task's own date is never one of them, and UNTIL and COUNT end the
// series. The one place Omaplan does repeat arithmetic: completing a task,
// the window's ghost occurrences and the calendar feed all call it.
QList<Occurrence> occurrences(const Task &task, const QDate &from, const QDate &to, int limit = 1000);

// The date a task counts as for lists, filters and summaries: its start, else
// its deadline, else the day it was created.
inline QDate effectiveDate(const Task &task) {
    if (task.start.isValid())
        return task.start.date();
    if (task.deadline.isValid())
        return task.deadline.date();
    return task.created.date();
}

// A task's extent on the timeline. The duration is the work: with one, the
// bar is start + duration (whole days for a start without a time), and a
// deadline after that is a separate mark. Without one, a deadline on a later
// day is the end ("from Monday until Friday"); otherwise the bar is the whole
// day, or 30 minutes from a start with a time. A task with only a deadline is
// just the mark. web/app.js (taskSpan) and src/render.cpp follow the same rule.
struct TaskSpan {
    QDateTime start, end;     // invalid without a start; end is exclusive (midnight after a whole day)
    bool allDay = false;      // the start has no time: the bar covers whole days
    bool toDeadline = false;  // the end is the deadline
    QDateTime mark;           // a deadline after the end (or the only date): invalid = no mark
    bool markAllDay = false;  // the deadline has no time: the mark sits at the end of its day
};

inline TaskSpan taskSpan(const Task &task) {
    TaskSpan span;
    // The moment a deadline falls due: its time, or the end of its day.
    const QDateTime due = !task.deadline.isValid() ? QDateTime()
                          : task.deadlineHasTime ? task.deadline
                                                 : QDateTime(task.deadline.date().addDays(1), QTime(0, 0));
    if (task.start.isValid()) {
        span.allDay = !task.startHasTime;
        span.start = span.allDay ? QDateTime(task.start.date(), QTime(0, 0)) : task.start;
        if (task.durationMinutes > 0) {
            span.end = span.allDay ? span.start.addDays(std::max(1, (task.durationMinutes + 1439) / 1440))
                                   : span.start.addSecs(qint64(task.durationMinutes) * 60);
        } else if (due.isValid() && task.deadline.date() > task.start.date()) {
            // Whole days run to the end of the deadline's day, whatever its time.
            span.end = span.allDay ? QDateTime(task.deadline.date().addDays(1), QTime(0, 0)) : due;
            span.toDeadline = true;
        } else {
            span.end = span.allDay ? span.start.addDays(1) : span.start.addSecs(30 * 60);
        }
    }
    if (due.isValid() && (!span.end.isValid() || due > span.end)) {
        span.mark = task.deadlineHasTime ? task.deadline : QDateTime(task.deadline.date(), QTime(0, 0));
        span.markAllDay = !task.deadlineHasTime;
    }
    return span;
}

// The work planned for a day: the durations of the open tasks that start on
// it, and how many open tasks start on it without a duration (their work is
// unknown, so they are counted rather than given a made-up length). A
// duration of a day or more is a stretch of whole days, not hours of work,
// and a deadline is when work is due, not when it is done: neither counts.
// The week calendar and the timeline both show it (PlanModel::dayLoads).
struct DayLoad {
    int minutes = 0;
    int unsized = 0;
};

inline DayLoad dayLoad(const QList<Task> &tasks, const QDate &day) {
    DayLoad load;
    for (const Task &task : tasks) {
        if (task.status != Task::Status::Todo || !task.start.isValid() || task.start.date() != day)
            continue;
        if (task.durationMinutes <= 0)
            ++load.unsized;
        else if (task.durationMinutes < 24 * 60)
            load.minutes += task.durationMinutes;
    }
    return load;
}

// Overdue = still open and past its deadline, or (with no deadline) past its
// start day. Unscheduled tasks are never overdue.
inline bool isOverdue(const Task &task, const QDate &today) {
    if (task.status != Task::Status::Todo)
        return false;
    if (task.deadline.isValid())
        return task.deadline.date() < today;
    return task.start.isValid() && task.start.date() < today;
}
