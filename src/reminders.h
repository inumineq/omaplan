#pragma once

#include <QDateTime>
#include <QList>
#include <QSet>
#include <QString>

#include "task.h"

// Reminders: which tasks are due to be announced now, how one is sent to the
// desktop, and the systemd user timer that runs `omaplan due --notify` every
// minute. Nothing here polls: the timer reacts to time, and whether a
// reminder was sent is kept by the store (Store::notifiedReminders).
namespace Reminders {

// One reminder that is due. `kind` is "start" (a start with a time, due
// lead minutes before it), "day" (a start without a time, today) or
// "deadline" (a deadline today); the last two are due from the morning hour
// on. `moment` names what it is for (the start or deadline as ISO text), so
// a task moved to a new time is a new reminder.
struct Due {
    Task task;
    QString kind;
    QString moment;
    QDateTime at; // when it became due
    bool notified = false;
};

// How long after its start a timed task is still announced: a laptop that
// wakes up an hour late does not report what is already over.
constexpr int kStartWindowMinutes = 60;

// The open tasks due at `now`, in task order. `morningHour` -1 turns the
// day and deadline reminders off. Pure, so tests pass a fixed now.
QList<Due> due(const QList<Task> &tasks, const QDateTime &now, int leadMinutes, int morningHour,
               const QSet<QString> &notified);

// The notification's body: when it is for, and the project. Markup in it
// is escaped, since notification daemons read the body as markup.
QString body(const Due &due);
QString escapeMarkup(const QString &text);

// The desktop notifier, resolved here only: busctl on PATH, the way
// Omarchy's omarchy-notification-send sends (org.freedesktop.Notifications
// Notify over D-Bus, never notify-send's option parsing). Empty when absent.
QString notifier();
// The notifier's arguments for one notification. The summary (the task's
// title) and the body are each one argument after "--": no shell, and a
// title like "--help" or "$(...)" is text.
QStringList notifyArguments(const QString &summary, const QString &body);
// Sends one notification and waits for the notifier; false with `error`.
bool notify(const QString &summary, const QString &body, QString *error);

// The systemd user units `omaplan reminders install` writes.
QString unitDirectory();                 // $XDG_CONFIG_HOME/systemd/user
QString serviceName();                   // omaplan-reminders.service
QString timerName();                     // omaplan-reminders.timer
// `arguments` is the command the service runs: the binary and its arguments.
QString serviceText(const QStringList &arguments);
QString timerText();
// One ExecStart word: quoted when needed, with systemd's % and $ escaped.
QString execWord(const QString &word);

// systemctl, resolved here only; empty when absent.
QString systemctl();

struct State {
    bool installed = false;  // both unit files, written by install
    QString execStart;       // the service's ExecStart line, as written
    bool known = false;      // systemctl answered
    bool enabled = false;
    bool active = false;
};
State state();

// Writes both units, then daemon-reload and enable --now the timer. Writes
// nothing when systemctl is missing. Running it again rewrites the same.
bool install(const QStringList &arguments, QString *error);
// Disables the timer and removes the files install wrote, and nothing else.
bool uninstall(QStringList *removed, QString *error);

} // namespace Reminders
