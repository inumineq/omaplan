#include "reminders.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocale>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>

#include "datewords.h"
#include "store.h"

namespace Reminders {

namespace {

QString isoMoment(const QDateTime &when, bool hasTime) {
    return hasTime ? when.toString(QStringLiteral("yyyy-MM-ddTHH:mm")) : when.date().toString(Qt::ISODate);
}

QString clockText(const QTime &time) {
    return QLocale::c().toString(time, DateConvention::active().clock24 ? QStringLiteral("HH:mm")
                                                                        : QStringLiteral("h:mm AP"));
}

// The first line of each unit, and how uninstall knows the file is ours.
const QString kMarker = QStringLiteral("# Written by `omaplan reminders install`; `omaplan reminders uninstall` removes it.");

} // namespace

QList<Due> due(const QList<Task> &tasks, const QDateTime &now, int leadMinutes, int morningHour,
               const QSet<QString> &notified) {
    QList<Due> out;
    const QDate today = now.date();
    const QDateTime morning = morningHour < 0 ? QDateTime() : QDateTime(today, QTime(morningHour, 0));
    const auto add = [&](const Task &task, const QString &kind, const QString &moment, const QDateTime &at) {
        out.append({task, kind, moment, at, notified.contains(Store::reminderKey(task.id, kind, moment))});
    };
    for (const Task &task : tasks) {
        if (task.status != Task::Status::Todo)
            continue;
        if (task.start.isValid() && task.startHasTime) {
            const QDateTime at = task.start.addSecs(-qint64(leadMinutes) * 60);
            if (at <= now && now < task.start.addSecs(kStartWindowMinutes * 60))
                add(task, QStringLiteral("start"), isoMoment(task.start, true), at);
        } else if (task.start.isValid() && task.start.date() == today && morning.isValid() && now >= morning) {
            add(task, QStringLiteral("day"), isoMoment(task.start, false), morning);
        }
        if (task.deadline.isValid() && task.deadline.date() == today && morning.isValid()) {
            // A deadline before the morning hour is announced by its own time.
            QDateTime at = morning;
            if (task.deadlineHasTime)
                at = std::min(at, task.deadline.addSecs(-qint64(leadMinutes) * 60));
            if (now >= at)
                add(task, QStringLiteral("deadline"), isoMoment(task.deadline, task.deadlineHasTime), at);
        }
    }
    return out;
}

QString escapeMarkup(const QString &text) {
    QString out = text;
    out.replace(QLatin1Char('&'), QStringLiteral("&amp;"))
        .replace(QLatin1Char('<'), QStringLiteral("&lt;"))
        .replace(QLatin1Char('>'), QStringLiteral("&gt;"));
    return out;
}

QString body(const Due &due) {
    QString when;
    if (due.kind == QLatin1String("start"))
        when = QCoreApplication::translate("Reminders", "Starts at %1").arg(clockText(due.task.start.time()));
    else if (due.kind == QLatin1String("day"))
        when = QCoreApplication::translate("Reminders", "Today");
    else if (due.task.deadlineHasTime)
        when = QCoreApplication::translate("Reminders", "Due today at %1").arg(clockText(due.task.deadline.time()));
    else
        when = QCoreApplication::translate("Reminders", "Due today");
    if (!due.task.project.isEmpty())
        when += QStringLiteral(" · ") + due.task.project;
    return escapeMarkup(when);
}

QString notifier() {
    return QStandardPaths::findExecutable(QStringLiteral("busctl"));
}

QStringList notifyArguments(const QString &summary, const QString &body) {
    // Notify(app_name, replaces_id, app_icon, summary, body, actions, hints,
    // expire_timeout), signature susssasa{sv}i, as Omarchy sends it. The
    // summary is plain text by the spec, so the title goes there unchanged.
    return {QStringLiteral("--user"), QStringLiteral("--"), QStringLiteral("call"),
            QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("/org/freedesktop/Notifications"),
            QStringLiteral("org.freedesktop.Notifications"), QStringLiteral("Notify"),
            QStringLiteral("susssasa{sv}i"),
            QStringLiteral("Omaplan"), QStringLiteral("0"), QStringLiteral("omaplan"), summary, body,
            QStringLiteral("0"),                                         // no actions
            QStringLiteral("1"), QStringLiteral("urgency"), QStringLiteral("y"), QStringLiteral("1"), // normal
            QStringLiteral("-1")};                                       // the daemon's timeout
}

bool notify(const QString &summary, const QString &body, QString *error) {
    const QString program = notifier();
    if (program.isEmpty()) {
        *error = QCoreApplication::translate("Reminders", "busctl was not found on PATH, so no notification can be sent");
        return false;
    }
    QProcess process;
    process.start(program, notifyArguments(summary, body));
    if (!process.waitForFinished(10000)) {
        process.kill();
        process.waitForFinished();
        *error = QCoreApplication::translate("Reminders", "the notifier did not answer: %1").arg(program);
        return false;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        *error = QCoreApplication::translate("Reminders", "the notifier failed: %1")
                     .arg(QString::fromUtf8(process.readAllStandardError()).trimmed());
        return false;
    }
    return true;
}

QString unitDirectory() {
    return QDir(QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)).filePath(QStringLiteral("systemd/user"));
}

QString serviceName() { return QStringLiteral("omaplan-reminders.service"); }
QString timerName() { return QStringLiteral("omaplan-reminders.timer"); }

QString execWord(const QString &word) {
    static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9/._+:@=,-]+$"));
    QString out = word;
    if (!plain.match(word).hasMatch()) {
        out.replace(QLatin1Char('\\'), QStringLiteral("\\\\")).replace(QLatin1Char('"'), QStringLiteral("\\\""));
        out = QLatin1Char('"') + out + QLatin1Char('"');
    }
    // systemd expands %-specifiers and $VARIABLES in ExecStart, quoted or not.
    return out.replace(QLatin1Char('%'), QStringLiteral("%%")).replace(QLatin1Char('$'), QStringLiteral("$$"));
}

QString serviceText(const QStringList &arguments) {
    QStringList words;
    for (const QString &argument : arguments)
        words << execWord(argument);
    return kMarker + QStringLiteral("\n"
                                    "[Unit]\n"
                                    "Description=Omaplan reminders: notify when a task is due\n"
                                    "\n"
                                    "[Service]\n"
                                    "Type=oneshot\n"
                                    "ExecStart=")
           + words.join(QLatin1Char(' ')) + QLatin1Char('\n');
}

QString timerText() {
    return kMarker + QStringLiteral("\n"
                                    "[Unit]\n"
                                    "Description=Run Omaplan reminders every minute\n"
                                    "\n"
                                    "[Timer]\n"
                                    "OnCalendar=minutely\n"
                                    "AccuracySec=10s\n"
                                    "Persistent=true\n"
                                    "\n"
                                    "[Install]\n"
                                    "WantedBy=timers.target\n");
}

QString systemctl() {
    return QStandardPaths::findExecutable(QStringLiteral("systemctl"));
}

namespace {

QString unitPath(const QString &name) {
    return QDir(unitDirectory()).filePath(name);
}

QString readFile(const QString &path, bool *exists = nullptr) {
    QFile file(path);
    const bool open = file.open(QIODevice::ReadOnly);
    if (exists)
        *exists = open;
    return open ? QString::fromUtf8(file.readAll()) : QString();
}

bool ours(const QString &path) {
    return readFile(path).startsWith(kMarker + QLatin1Char('\n'));
}

// `systemctl --user <args>`; its output in *output.
bool runSystemctl(const QStringList &args, QString *output, QString *error) {
    const QString program = systemctl();
    if (program.isEmpty()) {
        *error = QCoreApplication::translate("Reminders", "systemctl was not found on PATH");
        return false;
    }
    QProcess process;
    process.start(program, QStringList{QStringLiteral("--user")} + args);
    if (!process.waitForFinished(30000)) {
        process.kill();
        process.waitForFinished();
        *error = QCoreApplication::translate("Reminders", "systemctl did not answer");
        return false;
    }
    if (output)
        *output = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        *error = QStringLiteral("systemctl --user %1: %2")
                     .arg(args.join(QLatin1Char(' ')), QString::fromUtf8(process.readAllStandardError()).trimmed());
        return false;
    }
    return true;
}

bool writeUnit(const QString &name, const QString &text, QString *error) {
    QSaveFile file(unitPath(name));
    file.setDirectWriteFallback(false);
    const QByteArray bytes = text.toUtf8();
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit()) {
        *error = QStringLiteral("%1: %2").arg(unitPath(name), file.errorString());
        return false;
    }
    return true;
}

} // namespace

State state() {
    State s;
    s.installed = ours(unitPath(serviceName())) && ours(unitPath(timerName()));
    if (!s.installed)
        return s;
    static const QRegularExpression exec(QStringLiteral("(?m)^ExecStart=(.*)$"));
    s.execStart = exec.match(readFile(unitPath(serviceName()))).captured(1);
    if (systemctl().isEmpty())
        return s;
    // is-enabled and is-active answer with a word and a non-zero exit when
    // the answer is no; only the word counts.
    QString enabled, active, ignored;
    runSystemctl({QStringLiteral("is-enabled"), timerName()}, &enabled, &ignored);
    runSystemctl({QStringLiteral("is-active"), timerName()}, &active, &ignored);
    s.known = !enabled.isEmpty() || !active.isEmpty();
    s.enabled = enabled == QLatin1String("enabled");
    s.active = active == QLatin1String("active");
    return s;
}

bool install(const QStringList &arguments, QString *error) {
    if (systemctl().isEmpty()) {
        *error = QCoreApplication::translate("Reminders", "systemctl was not found on PATH; nothing was installed");
        return false;
    }
    if (!QDir().mkpath(unitDirectory())) {
        *error = QStringLiteral("cannot create %1").arg(unitDirectory());
        return false;
    }
    return writeUnit(serviceName(), serviceText(arguments), error) && writeUnit(timerName(), timerText(), error)
           && runSystemctl({QStringLiteral("daemon-reload")}, nullptr, error)
           && runSystemctl({QStringLiteral("enable"), QStringLiteral("--now"), timerName()}, nullptr, error);
}

bool uninstall(QStringList *removed, QString *error) {
    const QStringList names = {timerName(), serviceName()};
    bool any = false;
    for (const QString &name : names)
        any = any || ours(unitPath(name));
    if (!any)
        return true; // nothing of ours: already uninstalled
    if (!runSystemctl({QStringLiteral("disable"), QStringLiteral("--now"), timerName()}, nullptr, error))
        return false;
    for (const QString &name : names) {
        const QString path = unitPath(name);
        if (!ours(path))
            continue; // a unit of that name the user wrote stays
        if (!QFile::remove(path)) {
            *error = QStringLiteral("cannot remove %1").arg(path);
            return false;
        }
        removed->append(path);
    }
    return runSystemctl({QStringLiteral("daemon-reload")}, nullptr, error);
}

} // namespace Reminders
