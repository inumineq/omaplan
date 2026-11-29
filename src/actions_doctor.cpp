// `omaplan doctor` and the MCP tool `doctor`: read-only checks of everything
// Omaplan depends on, one row each in the table below. Nothing here writes:
// the database is opened read-only and never created or migrated, no engine
// is started, and systemctl is only asked whether the reminders timer runs.

#include "actions.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QProcess>
#include <QSqlError>
#include <QSqlQuery>
#include <algorithm>
#include <functional>
#include <limits>
#include <memory>
#include <optional>

#include "config.h"
#include "engine.h"
#include "reminders.h"
#include "skill.h"
#include "snapshot.h"
#include "store.h"

namespace {

// A message in English, for --json and MCP, and in the interface language,
// for the terminal. Named tr so the catalog test finds its literals.
struct Text {
    QString en, local;
    Text arg(const QString &a) const { return {en.arg(a), local.arg(a)}; }
    Text arg(qlonglong n) const { return arg(QString::number(n)); }
};

const char *const kContext = "Doctor";
const auto tr = [](const char *source) {
    return Text{QString::fromUtf8(source), QCoreApplication::translate(kContext, source)};
};

enum class Status { Ok, Problem, Skipped };

struct Outcome {
    Status status;
    Text detail;
};

Outcome ok(const Text &detail) { return {Status::Ok, detail}; }
Outcome problem(const Text &detail) { return {Status::Problem, detail}; }
Outcome skipped(const Text &detail) { return {Status::Skipped, detail}; }

// What the checks share: the database, opened read-only once by the first
// check, and whether its contents can be read with this build's schema.
struct Context {
    QString databasePath;
    std::unique_ptr<Store> store; // null: there is no database, or it does not open
    bool schemaIsCurrent = false;
    std::optional<Reminders::State> reminders; // asked of systemctl once
};

const Reminders::State &remindersState(Context &c) {
    if (!c.reminders)
        c.reminders = Reminders::state();
    return *c.reminders;
}

Outcome needsDatabase(const Context &c) {
    return c.store ? skipped(tr("the schema is not this build's; checked after the migration"))
                   : skipped(tr("needs the database"));
}

Outcome checkDatabase(Context &c) {
    if (!QFileInfo::exists(c.databasePath))
        return ok(tr("no database yet at %1; the first change creates it").arg(c.databasePath));
    auto store = std::make_unique<Store>(c.databasePath);
    QString error;
    if (!store->openReadOnly(&error))
        return problem(tr("cannot open %1: %2").arg(c.databasePath).arg(error));
    QSqlQuery query(store->database());
    QStringList messages;
    if (query.exec(QStringLiteral("PRAGMA integrity_check")))
        while (query.next())
            messages << query.value(0).toString();
    if (messages != QStringList{QStringLiteral("ok")})
        return problem(tr("the integrity check of %1 failed: %2")
                           .arg(c.databasePath)
                           .arg(messages.isEmpty() ? store->database().lastError().text() : messages.mid(0, 5).join(QStringLiteral("; "))));
    c.store = std::move(store);
    return ok(tr("%1 opens and passes the integrity check").arg(c.databasePath));
}

Outcome checkSchema(Context &c) {
    if (!c.store)
        return needsDatabase(c);
    const int version = c.store->schemaVersion();
    const int current = Store::currentSchemaVersion();
    c.schemaIsCurrent = version == current;
    if (version == current)
        return ok(tr("version %1, this build's").arg(version));
    if (version < current)
        return ok(tr("version %1; the next command migrates it to %2").arg(version).arg(current));
    return problem(tr("version %1 comes from a newer Omaplan; this build (%2) reads up to version %3")
                       .arg(version).arg(QCoreApplication::applicationVersion()).arg(current));
}

Outcome checkJournal(Context &c) {
    if (!c.store)
        return needsDatabase(c);
    QSqlQuery query(c.store->database());
    const QString mode = query.exec(QStringLiteral("PRAGMA journal_mode")) && query.next()
                             ? query.value(0).toString().toLower() : QString();
    if (mode == QLatin1String("wal"))
        return ok(tr("WAL"));
    return problem(tr("the journal mode is %1, not WAL").arg(mode.isEmpty() ? QStringLiteral("?") : mode));
}

// The bug class of "Undo an update even when its history predates today's
// rules": every entry must parse and have a side to restore.
Outcome checkHistory(Context &c) {
    if (!c.store || !c.schemaIsCurrent)
        return needsDatabase(c);
    QString error;
    const QList<Store::Change> changes = c.store->changes(std::numeric_limits<int>::max(), &error);
    if (!error.isEmpty())
        return problem(tr("the change history cannot be read: %1").arg(error));
    QStringList broken;
    for (const Store::Change &change : changes)
        if (change.damaged || (!change.hasBefore && !change.hasAfter))
            broken << QString::number(change.id);
    if (!broken.isEmpty())
        return problem(tr("changes that cannot be undone: %1").arg(broken.join(QStringLiteral(", "))));
    return ok(tr("every change in the history can be undone (%1)").arg(changes.size()));
}

Outcome checkTasks(Context &c) {
    if (!c.store || !c.schemaIsCurrent)
        return needsDatabase(c);
    QString error;
    const QList<Task> tasks = c.store->tasks(&error);
    if (!error.isEmpty())
        return problem(tr("the tasks cannot be read: %1").arg(error));
    QStringList invalid;
    for (const Task &task : tasks)
        if (const QString why = task.validate(); !why.isEmpty())
            invalid << QStringLiteral("%1 (%2)").arg(task.id, why);
    if (!invalid.isEmpty())
        return problem(tr("tasks that break today's rules: %1").arg(invalid.join(QStringLiteral(", "))));
    return ok(tr("every task passes today's rules (%1)").arg(tasks.size()));
}

Outcome checkConfigReads(Context &) {
    const ConfigFile file;
    if (!QFileInfo::exists(file.path()))
        return ok(tr("no config.toml at %1; the defaults apply").arg(file.path()));
    QStringList unreadable, unknown;
    if (!file.check(&unreadable, &unknown))
        return problem(tr("%1 cannot be read").arg(file.path()));
    if (!unreadable.isEmpty())
        return problem(tr("lines in %1 that Omaplan cannot read: %2").arg(file.path()).arg(unreadable.join(QStringLiteral("; "))));
    return ok(tr("%1 reads cleanly").arg(file.path()));
}

Outcome checkConfigKeys(Context &) {
    const ConfigFile file;
    QStringList unreadable, unknown;
    if (!QFileInfo::exists(file.path()) || !file.check(&unreadable, &unknown))
        return skipped(tr("needs a readable config.toml"));
    if (!unknown.isEmpty())
        return problem(tr("unknown settings: %1").arg(unknown.join(QStringLiteral(", "))));
    return ok(tr("every setting is known"));
}

Outcome checkConfigPrivate(Context &) {
    const QFileInfo file(AppConfig::defaultPath());
    if (!file.exists())
        return skipped(tr("needs a config.toml"));
    if (file.permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther))
        return problem(tr("%1 can be read by other users").arg(file.absoluteFilePath()));
    return ok(tr("only you can read it"));
}

Outcome checkSnapshotWritable(Context &c) {
    const QString path = Snapshot::path(c.databasePath);
    if (path.isEmpty())
        return skipped(tr("an in-memory database has no snapshot"));
    // The file, or the nearest folder that exists: the write creates the rest.
    QFileInfo target(path);
    while (!target.exists() && target.absolutePath() != target.absoluteFilePath())
        target = QFileInfo(target.absolutePath());
    const bool writable = target.isWritable() && (target.isDir() || QFileInfo(target.absolutePath()).isWritable());
    if (!writable)
        return problem(tr("%1 cannot be written").arg(path));
    return ok(tr("%1 can be written").arg(path));
}

Outcome checkSnapshotFresh(Context &c) {
    if (!c.store || !c.schemaIsCurrent)
        return needsDatabase(c);
    const QString path = Snapshot::path(c.databasePath);
    Store::Change newest;
    if (!c.store->newestChange(&newest))
        return ok(tr("no changes yet"));
    const QFileInfo snapshot(path);
    if (!snapshot.exists())
        return problem(tr("%1 is missing").arg(path));
    if (snapshot.lastModified() < newest.at)
        return problem(tr("%1 is older than the latest change (%2)").arg(path).arg(newest.at.toString(Qt::ISODate)));
    return ok(tr("%1 holds the latest change").arg(path));
}

// Only whether the tool is there: an engine is never started here.
Outcome checkEngine(Context &) {
    const AppConfig config = AppConfig::load();
    QString error;
    const auto engine = createEngine(config.engine, {}, {}, &error);
    if (!engine)
        return problem(Text{error, error});
    if (!engine->available())
        return problem(tr("%1 (engine.default = %2) needs the %3 command, which is not on PATH")
                           .arg(engine->displayName()).arg(config.engine).arg(engine->requiredTool()));
    return ok(tr("%1 (engine.default = %2) is available").arg(engine->displayName()).arg(config.engine));
}

Outcome checkSkill(Context &) {
    const QList<Skill::Copy> copies = Skill::installedCopies(QDir::homePath());
    if (copies.isEmpty())
        return ok(tr("not installed in any agent directory (optional: omaplan skill install)"));
    QStringList outdated, customized, current;
    for (const Skill::Copy &copy : copies)
        (copy.state == Skill::Copy::State::Current    ? current
         : copy.state == Skill::Copy::State::Outdated ? outdated
                                                      : customized) << copy.path;
    if (!outdated.isEmpty())
        return problem(tr("an older version in %1").arg(outdated.join(QStringLiteral(", "))));
    if (!customized.isEmpty())
        return problem(tr("an edited copy in %1").arg(customized.join(QStringLiteral(", "))));
    return ok(tr("the bundled version in %1").arg(current.join(QStringLiteral(", "))));
}

Outcome checkReminders(Context &c) {
    const Reminders::State &state = remindersState(c);
    if (!state.installed)
        return ok(tr("off: Omaplan does not notify (omaplan reminders install turns them on)"));
    const QString binary = QProcess::splitCommand(state.execStart).value(0);
    if (!QFileInfo(binary).isExecutable())
        return problem(tr("the timer runs %1, which is not there any more").arg(binary));
    if (!state.known)
        return problem(tr("installed, but systemctl cannot say whether the timer runs"));
    if (!state.enabled || !state.active)
        return problem(tr("installed, but the timer is not running"));
    return ok(tr("on: the timer runs every minute"));
}

Outcome checkNotifier(Context &c) {
    if (!remindersState(c).installed)
        return skipped(tr("needs the reminders"));
    if (Reminders::notifier().isEmpty())
        return problem(tr("busctl is not on PATH, so reminders cannot be sent"));
    return ok(tr("%1 sends them").arg(Reminders::notifier()));
}

struct Check {
    const char *name;
    std::function<Outcome(Context &)> run;
    Text fix;
};

// In order: later checks read what the database check opened.
const QList<Check> &checks() {
    static const QList<Check> table = {
        {"database", checkDatabase,
         tr("Restore omaplan.db from a backup, or move it aside to start a new plan; plan.json still holds the last snapshot.")},
        {"schema", checkSchema,
         tr("Install the Omaplan release that wrote this database or a newer one; omaplan --version shows this build.")},
        {"journal", checkJournal,
         tr("Run any omaplan command once, which switches the database to WAL, and keep it on a local disk.")},
        {"history", checkHistory,
         tr("Undo stops at these entries; the tasks themselves are not affected. Report it with the output of omaplan --version.")},
        {"tasks", checkTasks,
         tr("Correct each task with omaplan show <id> and omaplan edit <id>; undo keeps working meanwhile.")},
        {"config.reads", checkConfigReads,
         tr("Correct or remove those lines in config.toml; omaplan config path shows where it is.")},
        {"config.keys", checkConfigKeys,
         tr("Remove or rename those keys; omaplan config list shows every setting Omaplan knows.")},
        {"config.private", checkConfigPrivate,
         tr("Make it private: chmod 600 on config.toml (omaplan config path shows where it is).")},
        {"snapshot.writable", checkSnapshotWritable,
         tr("Fix the folder's permissions, or point the snapshot elsewhere: omaplan config set snapshot.path <path>.")},
        {"snapshot.fresh", checkSnapshotFresh,
         tr("Run omaplan snapshot to write it now; if it falls behind again, see snapshot.writable.")},
        {"engine", checkEngine,
         tr("Install the engine's tool, or choose an installed engine: omaplan engines, then omaplan config set engine.default <id>.")},
        {"skill", checkSkill,
         tr("Run omaplan skill install; add --force to replace an edited copy.")},
        {"reminders", checkReminders,
         tr("Run omaplan reminders install again: it rewrites the timer for this omaplan and starts it.")},
        {"notifier", checkNotifier,
         tr("Install systemd's busctl, which sends the notifications, or run omaplan reminders uninstall.")},
    };
    return table;
}

QString statusName(Status status) {
    return status == Status::Ok ? QStringLiteral("ok") : status == Status::Problem ? QStringLiteral("problem")
                                                                                   : QStringLiteral("skipped");
}

} // namespace

ActionResult Actions::doctor() {
    Context context;
    context.databasePath = m_store->path();
    QJsonArray rows;
    QStringList lines, problems;
    const QString labels[] = {tr("ok"), tr("problem"), tr("skipped")};
    const int width = int(std::max({labels[0].size(), labels[1].size(), labels[2].size()}));
    for (const Check &check : checks()) {
        const Outcome outcome = check.run(context);
        const QString name = QString::fromLatin1(check.name);
        rows.append(QJsonObject{{QStringLiteral("name"), name},
                                {QStringLiteral("status"), statusName(outcome.status)},
                                {QStringLiteral("detail"), outcome.detail.en},
                                {QStringLiteral("fix"), check.fix.en}});
        const QString &label = labels[int(outcome.status)];
        lines << QStringLiteral("%1  %2  %3").arg(label, -width).arg(name, -18).arg(outcome.detail.local);
        if (outcome.status == Status::Problem)
            problems << tr("%1: %2\n  Fix: %3").arg(name, outcome.detail.local, check.fix.local);
    }
    const QJsonObject payload{{QStringLiteral("ok"), problems.isEmpty()},
                              {QStringLiteral("checks"), rows}};
    // ok = healthy; the error lists each problem with its fix, for stderr.
    return {problems.isEmpty(), problems.join(QLatin1Char('\n')), lines.join(QLatin1Char('\n')), payload};
}
