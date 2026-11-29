// Reminders as actions: `omaplan due [--notify]` and `omaplan reminders
// install|uninstall|status`. The rules and the systemd units are in
// reminders.cpp; the reminders already sent are kept by the store.

#include "actions.h"

#include <QCoreApplication>
#include <QJsonArray>

#include "config.h"
#include "reminders.h"

ActionResult Actions::due(bool notify, const QDateTime &at) {
    const QDateTime now = at.isValid() ? at : QDateTime::currentDateTime();
    const AppConfig config = AppConfig::load();
    QString error;
    const QList<Task> tasks = m_store->tasks(&error);
    if (!error.isEmpty())
        return {false, error, {}, {}};
    const QSet<QString> notified = m_store->notifiedReminders(&error);
    if (!error.isEmpty())
        return {false, error, {}, {}};

    QJsonArray due, sent;
    QStringList lines, failures;
    for (Reminders::Due &item : Reminders::due(tasks, now, config.reminderLeadMinutes, config.reminderMorningHour, notified)) {
        // Send first, then record: a crash in between sends it twice at
        // worst, never not at all; a failed send is tried again next run.
        if (notify && !item.notified) {
            QString why;
            if (Reminders::notify(item.task.title, Reminders::body(item), &why)
                && m_store->markNotified(item.task.id, item.kind, item.moment, &why)) {
                item.notified = true;
                sent.append(item.task.id);
            } else {
                failures << tr("%1: %2").arg(item.task.title, why);
            }
        }
        due.append(QJsonObject{{QStringLiteral("task"), item.task.toJson()},
                               {QStringLiteral("kind"), item.kind},
                               {QStringLiteral("moment"), item.moment},
                               {QStringLiteral("at"), item.at.toString(QStringLiteral("yyyy-MM-ddTHH:mm"))},
                               {QStringLiteral("notified"), item.notified}});
        lines << QStringLiteral("%1  %2  %3  %4%5")
                     .arg(item.task.id, item.kind, item.moment, item.task.title,
                          item.notified ? QStringLiteral("  ") + tr("(notified)") : QString());
    }
    QJsonObject payload{{QStringLiteral("due"), due}};
    if (notify)
        payload.insert(QStringLiteral("sent"), sent);
    return {failures.isEmpty(), failures.join(QLatin1Char('\n')), lines.join(QLatin1Char('\n')), payload};
}

static QJsonObject stateJson(const Reminders::State &state) {
    QJsonObject json{{QStringLiteral("installed"), state.installed},
                     {QStringLiteral("unit_directory"), Reminders::unitDirectory()}};
    if (state.installed) {
        json.insert(QStringLiteral("exec_start"), state.execStart);
        json.insert(QStringLiteral("enabled"), state.known ? QJsonValue(state.enabled) : QJsonValue());
        json.insert(QStringLiteral("active"), state.known ? QJsonValue(state.active) : QJsonValue());
    }
    return json;
}

ActionResult Actions::remindersStatus() {
    const Reminders::State state = Reminders::state();
    QString text;
    if (!state.installed)
        text = tr("Reminders are off; omaplan reminders install turns them on");
    else if (!state.known)
        text = tr("Reminders are installed in %1, but systemctl cannot say whether the timer runs").arg(Reminders::unitDirectory());
    else if (state.enabled && state.active)
        text = tr("Reminders are on: the timer runs omaplan due --notify every minute");
    else
        text = tr("Reminders are installed but the timer is not running; omaplan reminders install starts it again");
    return {true, {}, text, stateJson(state)};
}

ActionResult Actions::remindersInstall() {
    // The running binary, so the timer runs the Omaplan that installed it,
    // and the database it was pointed at when that is not the default.
    QStringList command{QCoreApplication::applicationFilePath()};
    if (m_store->path() != Store::standardPath())
        command << QStringLiteral("--db") << m_store->path();
    command << QStringLiteral("due") << QStringLiteral("--notify");
    QString error;
    if (!Reminders::install(command, &error))
        return {false, error, {}, {}};
    return {true, {}, tr("Reminders are on: %1 runs every minute").arg(Reminders::timerName()),
            stateJson(Reminders::state())};
}

ActionResult Actions::remindersUninstall() {
    QStringList removed;
    QString error;
    if (!Reminders::uninstall(&removed, &error))
        return {false, error, {}, {}};
    QJsonObject payload = stateJson(Reminders::state());
    payload.insert(QStringLiteral("removed"), QJsonArray::fromStringList(removed));
    return {true, {}, removed.isEmpty() ? tr("Reminders were not installed") : tr("Reminders are off"), payload};
}
