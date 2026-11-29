#include "store.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QUuid>
#include <QVariant>

static const int kSchemaVersion = 7;

// The database lives under the user's data directory; OMAPLAN_DB overrides the
// whole path so tests and one-off CLI runs can use a temporary file.
QString Store::defaultPath() {
    const QByteArray override = qgetenv("OMAPLAN_DB");
    if (!override.isEmpty())
        return QString::fromLocal8Bit(override);
    return standardPath();
}

QString Store::standardPath() {
    return QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).filePath("omaplan.db");
}

Store::Store(const QString &path, QObject *parent)
    : QObject(parent),
      m_path(path.isEmpty() ? defaultPath() : path),
      m_connectionName(QStringLiteral("omaplan-") + QUuid::createUuid().toString(QUuid::WithoutBraces)) {
}

Store::~Store() {
    close();
}

void Store::close() {
    if (m_db.isValid()) {
        const QString name = m_connectionName;
        m_db.close();
        m_db = QSqlDatabase();
        QSqlDatabase::removeDatabase(name);
    }
}

bool Store::open(QString *error) {
    if (m_db.isOpen())
        return true;

    const bool onDisk = m_path != QLatin1String(":memory:");
    if (onDisk) {
        const QString dir = QFileInfo(m_path).absolutePath();
        if (!makePrivateDirectory(dir)) {
            if (error) *error = QStringLiteral("cannot create directory %1").arg(dir);
            return false;
        }
        // The plan and the raw AI input and answers are private. SQLite
        // gives -wal and -shm the database file's permissions; files from
        // before 0.2 are tightened here too.
        const QString files[] = {m_path, m_path + QStringLiteral("-wal"), m_path + QStringLiteral("-shm")};
        QFile db(m_path);
        if (!db.exists() && db.open(QIODevice::WriteOnly))
            db.close();
        for (const QString &file : files)
            if (QFileInfo::exists(file))
                QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    }

    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_db.setDatabaseName(m_path);
    if (!m_db.open()) {
        if (error) *error = m_db.lastError().text();
        close();
        return false;
    }

    // WAL plus a busy timeout are what make concurrent writers from separate
    // processes (GUI, CLI, MCP) safe instead of failing with "database is
    // locked".
    // The busy timeout comes first so that switching to WAL waits for a
    // concurrent first open instead of failing.
    QSqlQuery pragma(m_db);
    pragma.exec(QStringLiteral("PRAGMA busy_timeout=5000"));
    pragma.exec(QStringLiteral("PRAGMA journal_mode=WAL"));
    pragma.exec(QStringLiteral("PRAGMA foreign_keys=ON"));
    pragma.exec(QStringLiteral("PRAGMA synchronous=NORMAL"));

    // A failed migration (e.g. a schema from a newer build) leaves the
    // store closed, so isOpen() is false and nothing writes into it.
    if (!migrate(error)) {
        close();
        return false;
    }
    return true;
}

bool Store::openReadOnly(QString *error) {
    if (m_db.isOpen())
        return true;
    if (!QFileInfo::exists(m_path)) {
        if (error) *error = QStringLiteral("no database at %1").arg(m_path);
        return false;
    }
    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_db.setDatabaseName(m_path);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"));
    if (!m_db.open()) {
        if (error) *error = m_db.lastError().text();
        close();
        return false;
    }
    return true;
}

int Store::currentSchemaVersion() {
    return kSchemaVersion;
}

bool Store::makePrivateDirectory(const QString &path) {
    QDir dir(path);
    if (dir.exists())
        return true;
    if (!dir.mkpath(QStringLiteral(".")))
        return false;
    QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    return true;
}

int Store::schemaVersion() const {
    QSqlQuery query(m_db);
    query.exec(QStringLiteral("PRAGMA user_version"));
    if (query.next())
        return query.value(0).toInt();
    return -1;
}

int Store::dataVersion(bool *ok) const {
    if (!m_db.isOpen()) {
        if (ok) *ok = false;
        return -1;
    }
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("PRAGMA data_version")) || !query.next()) {
        if (ok) *ok = false;
        return -1;
    }
    if (ok) *ok = true;
    return query.value(0).toInt();
}

// The whole migration is one BEGIN IMMEDIATE transaction, and the version is
// read again once the write lock is held: when several processes open a new
// or older database at once, one migrates and the others find the work done.
// An interrupted migration rolls back completely.
bool Store::migrate(QString *error) {
    int version = schemaVersion();
    if (version == kSchemaVersion)
        return true;
    if (version > kSchemaVersion) {
        if (error) *error = QStringLiteral("database schema version %1 is newer than this build (%2)")
                                .arg(version).arg(kSchemaVersion);
        return false;
    }

    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
        if (error) *error = query.lastError().text();
        return false;
    }
    if (!migrateLocked(query, error)) {
        QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK"));
        return false;
    }
    if (!query.exec(QStringLiteral("COMMIT"))) {
        if (error) *error = query.lastError().text();
        QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK"));
        return false;
    }
    return true;
}

bool Store::migrateLocked(QSqlQuery &query, QString *error) {
    int version = schemaVersion();
    if (version > kSchemaVersion) {
        if (error) *error = QStringLiteral("database schema version %1 is newer than this build (%2)")
                                .arg(version).arg(kSchemaVersion);
        return false;
    }
    // Adds a column unless it is there: the migration race of older builds
    // left databases with the columns but user_version behind them.
    const auto addColumn = [&](const QString &table, const QString &column, const QString &definition) {
        if (!query.exec(QStringLiteral("PRAGMA table_info(%1)").arg(table))) {
            if (error) *error = query.lastError().text();
            return false;
        }
        while (query.next())
            if (query.value(1).toString() == column)
                return true;
        if (query.exec(QStringLiteral("ALTER TABLE %1 ADD COLUMN %2 %3").arg(table, column, definition)))
            return true;
        if (error) *error = query.lastError().text();
        return false;
    };
    while (version < kSchemaVersion) {
        if (version == 0) {
            // Version 1: the three tables (see below).
            if (!createTables(query, error))
                return false;
        } else if (version == 1) {
            // Version 2: changes.undo_of links an undo to the change it
            // inverted, so repeated undo walks back through the history
            // instead of inverting the same change twice.
            if (!addColumn(QStringLiteral("changes"), QStringLiteral("undo_of"), QStringLiteral("INTEGER")))
                return false;
        } else if (version == 2) {
            // Version 3: changes.redo_of marks an undo as re-applied by a
            // redo, so redo walks forward through the undos.
            if (!addColumn(QStringLiteral("changes"), QStringLiteral("redo_of"), QStringLiteral("INTEGER")))
                return false;
        } else if (version == 3) {
            // Version 4: captures.annotated_text keeps the date-annotated
            // text next to the raw input, so a proposal stays traceable.
            if (!addColumn(QStringLiteral("captures"), QStringLiteral("annotated_text"), QStringLiteral("TEXT NOT NULL DEFAULT ''")))
                return false;
        } else if (version == 4) {
            // Version 5: changes.batch groups changes made as one step (an
            // approved AI proposal), so undo/redo handle them together.
            if (!addColumn(QStringLiteral("changes"), QStringLiteral("batch"), QStringLiteral("TEXT")))
                return false;
        } else if (version == 5) {
            // Version 6: notified holds the reminders `omaplan due --notify`
            // has sent, one row per task, kind and moment, so a second run
            // is silent and a task moved to a new time is reminded again.
            if (!query.exec(QStringLiteral(
                    "CREATE TABLE IF NOT EXISTS notified ("
                    "  task_id TEXT NOT NULL,"
                    "  kind TEXT NOT NULL,"
                    "  moment TEXT NOT NULL,"
                    "  at TEXT NOT NULL,"
                    "  PRIMARY KEY (task_id, kind, moment)"
                    ")"))) {
                if (error) *error = query.lastError().text();
                return false;
            }
        } else if (version == 6) {
            // Version 7: tasks.repeat_rule holds a task's repeat rule as
            // text (ADR 0007), empty for none.
            if (!addColumn(QStringLiteral("tasks"), QStringLiteral("repeat_rule"), QStringLiteral("TEXT NOT NULL DEFAULT ''")))
                return false;
        } else {
            if (error) *error = QStringLiteral("unknown schema version %1").arg(version);
            return false;
        }
        ++version;
    }
    if (!query.exec(QStringLiteral("PRAGMA user_version=%1").arg(version))) {
        if (error) *error = query.lastError().text();
        return false;
    }
    return true;
}

bool Store::createTables(QSqlQuery &query, QString *error) {
    if (!query.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS tasks ("
            "  id TEXT PRIMARY KEY,"
            "  title TEXT NOT NULL,"
            "  notes TEXT NOT NULL DEFAULT '',"
            "  project TEXT NOT NULL DEFAULT '',"
            "  priority INTEGER NOT NULL DEFAULT 3,"
            "  status TEXT NOT NULL DEFAULT 'todo',"
            "  start TEXT,"
            "  start_has_time INTEGER NOT NULL DEFAULT 0,"
            "  duration_min INTEGER NOT NULL DEFAULT 0,"
            "  deadline TEXT,"
            "  deadline_has_time INTEGER NOT NULL DEFAULT 0,"
            "  guesses TEXT NOT NULL DEFAULT '[]',"
            "  capture_id TEXT NOT NULL DEFAULT '',"
            "  created TEXT NOT NULL,"
            "  modified TEXT NOT NULL"
            ")"))) {
        if (error) *error = query.lastError().text();
        return false;
    }
    if (!query.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS captures ("
            "  id TEXT PRIMARY KEY,"
            "  raw_text TEXT NOT NULL,"
            "  engine TEXT NOT NULL DEFAULT '',"
            "  model TEXT NOT NULL DEFAULT '',"
            "  response TEXT NOT NULL DEFAULT '',"
            "  created TEXT NOT NULL"
            ")"))) {
        if (error) *error = query.lastError().text();
        return false;
    }
    if (!query.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS changes ("
            "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  at TEXT NOT NULL,"
            "  source TEXT NOT NULL,"
            "  kind TEXT NOT NULL,"
            "  task_id TEXT NOT NULL,"
            "  before_json TEXT,"
            "  after_json TEXT"
            ")"))) {
        if (error) *error = query.lastError().text();
        return false;
    }
    return true;
}

static QString isoNow() {
    return QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
}

// A default-constructed QString is null, which would violate NOT NULL text
// columns; store a real empty string instead.
static QString nn(const QString &text) {
    return text.isNull() ? QStringLiteral("") : text;
}

static QString isoOf(const QDateTime &dateTime) {
    return dateTime.isValid() ? dateTime.toString(Qt::ISODateWithMs) : QString();
}

Task Store::rowToTask(const QSqlQuery &query) const {
    Task task;
    task.id = query.value("id").toString();
    task.title = query.value("title").toString();
    task.notes = query.value("notes").toString();
    task.project = query.value("project").toString();
    task.priority = query.value("priority").toInt();
    bool statusOk = false;
    task.status = Task::statusFromString(query.value("status").toString(), &statusOk);
    Q_UNUSED(statusOk);
    task.startHasTime = query.value("start_has_time").toBool();
    const QString startText = query.value("start").toString();
    task.start = task.startHasTime ? QDateTime::fromString(startText, Qt::ISODateWithMs)
                                   : QDateTime(QDate::fromString(startText, Qt::ISODate), QTime(0, 0));
    task.durationMinutes = query.value("duration_min").toInt();
    task.deadlineHasTime = query.value("deadline_has_time").toBool();
    const QString deadlineText = query.value("deadline").toString();
    task.deadline = task.deadlineHasTime ? QDateTime::fromString(deadlineText, Qt::ISODateWithMs)
                                         : QDateTime(QDate::fromString(deadlineText, Qt::ISODate), QTime(0, 0));
    const QJsonArray guesses = QJsonDocument::fromJson(query.value("guesses").toByteArray()).array();
    for (const auto &value : guesses)
        task.guesses.append(value.toString());
    task.captureId = query.value("capture_id").toString();
    task.repeat = repeatFromText(query.value("repeat_rule").toString());
    task.created = QDateTime::fromString(query.value("created").toString(), Qt::ISODateWithMs);
    task.modified = QDateTime::fromString(query.value("modified").toString(), Qt::ISODateWithMs);
    return task;
}

bool Store::writeTask(const Task &task, bool replace, QString *error) {
    const QString startText = task.start.isValid()
            ? (task.startHasTime ? task.start.toString(Qt::ISODateWithMs)
                                 : task.start.date().toString(Qt::ISODate))
            : QString();
    const QString deadlineText = task.deadline.isValid()
            ? (task.deadlineHasTime ? task.deadline.toString(Qt::ISODateWithMs)
                                    : task.deadline.date().toString(Qt::ISODate))
            : QString();
    QJsonArray guesses;
    for (const QString &guess : task.guesses)
        guesses.append(guess);
    const QString guessesJson = QString::fromUtf8(QJsonDocument(guesses).toJson(QJsonDocument::Compact));

    QSqlQuery query(m_db);
    if (replace) {
        query.prepare(QStringLiteral(
            "UPDATE tasks SET title=?, notes=?, project=?, priority=?, status=?, start=?,"
            " start_has_time=?, duration_min=?, deadline=?, deadline_has_time=?, guesses=?,"
            " capture_id=?, repeat_rule=?, modified=? WHERE id=?"));
        query.addBindValue(nn(task.title));
        query.addBindValue(nn(task.notes));
        query.addBindValue(nn(task.project));
        query.addBindValue(task.priority);
        query.addBindValue(Task::statusToString(task.status));
        query.addBindValue(startText);
        query.addBindValue(task.startHasTime ? 1 : 0);
        query.addBindValue(task.durationMinutes);
        query.addBindValue(deadlineText);
        query.addBindValue(task.deadlineHasTime ? 1 : 0);
        query.addBindValue(guessesJson);
        query.addBindValue(nn(task.captureId));
        query.addBindValue(nn(repeatText(task.repeat)));
        query.addBindValue(isoNow());
        query.addBindValue(task.id);
    } else {
        query.prepare(QStringLiteral(
            "INSERT INTO tasks (id, title, notes, project, priority, status, start,"
            " start_has_time, duration_min, deadline, deadline_has_time, guesses,"
            " capture_id, repeat_rule, created, modified) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"));
        query.addBindValue(task.id);
        query.addBindValue(nn(task.title));
        query.addBindValue(nn(task.notes));
        query.addBindValue(nn(task.project));
        query.addBindValue(task.priority);
        query.addBindValue(Task::statusToString(task.status));
        query.addBindValue(startText);
        query.addBindValue(task.startHasTime ? 1 : 0);
        query.addBindValue(task.durationMinutes);
        query.addBindValue(deadlineText);
        query.addBindValue(task.deadlineHasTime ? 1 : 0);
        query.addBindValue(guessesJson);
        query.addBindValue(nn(task.captureId));
        query.addBindValue(nn(repeatText(task.repeat)));
        query.addBindValue(isoOf(task.created));
        query.addBindValue(isoOf(task.modified));
    }
    if (!query.exec()) {
        if (error) *error = query.lastError().text();
        return false;
    }
    return true;
}

bool Store::begin(QString *error) {
    if (m_txDepth > 0) {
        ++m_txDepth;
        return true;
    }
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
        if (error) *error = query.lastError().text();
        return false;
    }
    m_txDepth = 1;
    return true;
}

bool Store::commit(QString *error) {
    if (m_txDepth == 0) {
        if (error) *error = QStringLiteral("commit without an open transaction");
        return false;
    }
    if (--m_txDepth > 0)
        return true;
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("COMMIT"))) {
        if (error) *error = query.lastError().text();
        QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK"));
        return false;
    }
    emit committed();
    return true;
}

void Store::rollback() {
    if (m_txDepth == 0)
        return;
    m_txDepth = 0;
    QSqlQuery(m_db).exec(QStringLiteral("ROLLBACK"));
}

static bool hasValidId(const Task &task, QString *error) {
    if (!QUuid(task.id).isNull())
        return true;
    if (error) *error = QCoreApplication::translate("Task", "id is not a UUID: %1").arg(task.id);
    return false;
}

bool Store::insertTask(const Task &task, QString *error) {
    if (!hasValidId(task, error))
        return false;
    return writeTask(task, false, error);
}

bool Store::replaceTask(const Task &task, QString *error) {
    if (!hasValidId(task, error))
        return false;
    Task existing;
    if (!this->task(task.id, &existing, error))
        return false;
    Task updated = task;
    updated.created = existing.created; // created survives every update
    if (!writeTask(updated, true, error))
        return false;
    return true;
}

bool Store::deleteTask(const QString &id, QString *error) {
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("DELETE FROM tasks WHERE id=?"));
    query.addBindValue(id);
    if (!query.exec()) {
        if (error) *error = query.lastError().text();
        return false;
    }
    if (query.numRowsAffected() > 0)
        return true;
    if (error) *error = tr("No task with id %1").arg(id);
    return false;
}

// A task as the change log keeps it, to the millisecond, so undo restores
// it exactly. Rows from older builds, minutes only, still parse.
static QString changeJson(const Task &task) {
    return QString::fromUtf8(QJsonDocument(task.toExactJson()).toJson(QJsonDocument::Compact));
}

qlonglong Store::logChange(const QString &source, const QString &kind, const QString &taskId,
                           const Task *before, const Task *after, qlonglong undoOf, QString *error) {
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO changes (at, source, kind, task_id, before_json, after_json, undo_of, batch)"
        " VALUES (?,?,?,?,?,?,?,?)"));
    query.addBindValue(isoNow());
    query.addBindValue(source);
    query.addBindValue(kind);
    query.addBindValue(taskId);
    query.addBindValue(before ? changeJson(*before) : QString());
    query.addBindValue(after ? changeJson(*after) : QString());
    query.addBindValue(undoOf > 0 ? QVariant(undoOf) : QVariant());
    query.addBindValue(m_batch.isEmpty() ? QVariant() : QVariant(m_batch));
    if (!query.exec()) {
        if (error) *error = query.lastError().text();
        return 0;
    }
    return query.lastInsertId().toLongLong();
}

bool Store::markRedone(qlonglong undoId, qlonglong redoId, QString *error) {
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("UPDATE changes SET redo_of=? WHERE id=?"));
    query.addBindValue(redoId);
    query.addBindValue(undoId);
    if (!query.exec()) {
        if (error) *error = query.lastError().text();
        return false;
    }
    return true;
}

// A rule written without its pattern takes it from the task's date then;
// later moves keep it (Recurrence::pinnedTo).
static void anchorRepeat(Task *task) {
    if (auto *rule = std::get_if<Recurrence>(&task->repeat))
        *rule = rule->pinnedTo(seriesDate(*task));
}

QString Store::createTask(const Task &input, const QString &source, QString *error) {
    Task task = input;
    anchorRepeat(&task);
    if (task.id.isEmpty())
        task.id = Task::newId();
    const QString validation = task.validate();
    if (!validation.isEmpty()) {
        if (error) *error = validation;
        return {};
    }
    const QDateTime now = QDateTime::currentDateTime();
    if (!task.created.isValid())
        task.created = now;
    task.modified = now;

    if (!begin(error))
        return {};
    if (!insertTask(task, error) || !logChange(source, QStringLiteral("create"), task.id, nullptr, &task, 0, error)) {
        rollback();
        return {};
    }
    if (!commit(error)) {
        rollback();
        return {};
    }
    return task.id;
}

bool Store::updateTask(const Task &input, const QString &source, QString *error) {
    Task task = input;
    anchorRepeat(&task);
    if (!begin(error))
        return false;
    Task before;
    if (!this->task(task.id, &before, error)) {
        rollback();
        return false;
    }
    const QString validation = task.validate(&before);
    if (!validation.isEmpty()) {
        if (error) *error = validation;
        rollback();
        return false;
    }
    task.created = before.created;
    task.modified = QDateTime::currentDateTime();
    if (!writeTask(task, true, error) || !logChange(source, QStringLiteral("update"), task.id, &before, &task, 0, error)) {
        rollback();
        return false;
    }
    if (!commit(error)) {
        rollback();
        return false;
    }
    return true;
}

bool Store::removeTask(const QString &id, const QString &source, QString *error) {
    if (!begin(error))
        return false;
    Task before;
    if (!task(id, &before, error)) {
        rollback();
        return false;
    }
    if (!deleteTask(id, error) || !logChange(source, QStringLiteral("delete"), id, &before, nullptr, 0, error)) {
        rollback();
        return false;
    }
    if (!commit(error)) {
        rollback();
        return false;
    }
    return true;
}

bool Store::task(const QString &id, Task *out, QString *error) const {
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("SELECT * FROM tasks WHERE id=?"));
    query.addBindValue(id);
    if (!query.exec()) {
        if (error) *error = query.lastError().text();
        return false;
    }
    if (!query.next()) {
        if (error) *error = tr("No task with id %1").arg(id);
        return false;
    }
    if (out)
        *out = rowToTask(query);
    return true;
}

QList<Task> Store::tasks(QString *error) const {
    QList<Task> result;
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral(
            "SELECT * FROM tasks ORDER BY CASE WHEN start IS NULL OR start='' THEN 1 ELSE 0 END,"
            " start, created"))) {
        if (error) *error = query.lastError().text();
        return result;
    }
    while (query.next())
        result.append(rowToTask(query));
    return result;
}

QSet<QString> Store::notifiedReminders(QString *error) const {
    QSet<QString> keys;
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("SELECT task_id, kind, moment FROM notified"))) {
        if (error) *error = query.lastError().text();
        return keys;
    }
    while (query.next())
        keys.insert(reminderKey(query.value(0).toString(), query.value(1).toString(), query.value(2).toString()));
    return keys;
}

// Outside the change log and without committed(): a sent reminder is no
// change to the plan, so it is not undone and does not rewrite plan.json.
bool Store::markNotified(const QString &taskId, const QString &kind, const QString &moment, QString *error) {
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral("INSERT OR IGNORE INTO notified (task_id, kind, moment, at) VALUES (?,?,?,?)"));
    query.addBindValue(taskId);
    query.addBindValue(kind);
    query.addBindValue(moment);
    query.addBindValue(isoNow());
    if (!query.exec()) {
        if (error) *error = query.lastError().text();
        return false;
    }
    // A moment two days back can never be due again; keep the table small.
    query.prepare(QStringLiteral("DELETE FROM notified WHERE at < ?"));
    query.addBindValue(QDateTime::currentDateTime().addDays(-2).toString(Qt::ISODateWithMs));
    query.exec();
    return true;
}

QString Store::reminderKey(const QString &taskId, const QString &kind, const QString &moment) {
    return taskId + QLatin1Char('|') + kind + QLatin1Char('|') + moment;
}

QString Store::addCapture(const QString &rawText, const QString &annotatedText, const QString &engine,
                          const QString &model, const QString &response, QString *error) {
    const QString id = Task::newId();
    QSqlQuery query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO captures (id, raw_text, annotated_text, engine, model, response, created)"
        " VALUES (?,?,?,?,?,?,?)"));
    query.addBindValue(id);
    query.addBindValue(rawText);
    query.addBindValue(annotatedText);
    query.addBindValue(engine);
    query.addBindValue(model);
    query.addBindValue(response);
    query.addBindValue(isoNow());
    if (!query.exec()) {
        if (error) *error = query.lastError().text();
        return {};
    }
    return id;
}

static Store::Capture rowToCapture(const QSqlQuery &query) {
    Store::Capture capture;
    capture.id = query.value("id").toString();
    capture.rawText = query.value("raw_text").toString();
    capture.annotatedText = query.value("annotated_text").toString();
    capture.engine = query.value("engine").toString();
    capture.model = query.value("model").toString();
    capture.response = query.value("response").toString();
    capture.created = QDateTime::fromString(query.value("created").toString(), Qt::ISODateWithMs);
    return capture;
}

QList<Store::Capture> Store::captures(QString *error) const {
    QList<Capture> result;
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral("SELECT * FROM captures ORDER BY created"))) {
        if (error) *error = query.lastError().text();
        return result;
    }
    while (query.next())
        result.append(rowToCapture(query));
    return result;
}

bool Store::newestUnusedCapture(Capture *out, QString *error) const {
    QSqlQuery query(m_db);
    if (!query.exec(QStringLiteral(
            "SELECT * FROM captures c WHERE NOT EXISTS ("
            " SELECT 1 FROM tasks t JOIN captures used ON t.capture_id = used.id WHERE used.raw_text = c.raw_text)"
            " AND c.rowid = (SELECT rowid FROM captures ORDER BY created DESC, rowid DESC LIMIT 1)"))) {
        if (error) *error = query.lastError().text();
        return false;
    }
    if (!query.next())
        return false;
    *out = rowToCapture(query);
    return true;
}

Store::Change Store::rowToChange(const QSqlQuery &query) {
    Change change;
    change.id = query.value("id").toLongLong();
    change.at = QDateTime::fromString(query.value("at").toString(), Qt::ISODateWithMs);
    change.source = query.value("source").toString();
    change.kind = query.value("kind").toString();
    change.taskId = query.value("task_id").toString();
    change.undoOf = query.value("undo_of").toLongLong();
    change.redoOf = query.value("redo_of").toLongLong();
    change.batch = query.value("batch").toString();
    // Which sides are present decides what the change was (see
    // invertChange), so presence is the text, never whether it parses.
    // History is not checked against today's rules: it may predate them.
    const auto parse = [&change](const QString &json, Task *out) {
        if (json.isEmpty())
            return false;
        const QJsonDocument doc = QJsonDocument::fromJson(json.toUtf8());
        bool ok = false;
        *out = Task::fromJson(doc.object(), &ok);
        if (!doc.isObject() || !ok || QUuid(out->id).isNull())
            change.damaged = true;
        return true;
    };
    change.hasBefore = parse(query.value("before_json").toString(), &change.before);
    change.hasAfter = parse(query.value("after_json").toString(), &change.after);
    return change;
}

bool Store::selectChanges(const QString &sql, const QVariantList &binds, QList<Change> *out,
                          QString *error) const {
    QSqlQuery query(m_db);
    query.prepare(sql);
    for (const QVariant &value : binds)
        query.addBindValue(value);
    if (!query.exec()) {
        if (error) *error = query.lastError().text();
        return false;
    }
    while (query.next())
        out->append(rowToChange(query));
    return true;
}

QList<Store::Change> Store::changes(int limit, QString *error) const {
    QList<Change> result;
    selectChanges(QStringLiteral("SELECT * FROM changes ORDER BY id DESC LIMIT ?"), {limit}, &result, error);
    return result;
}

bool Store::newestChange(Change *out, QString *error) const {
    const QList<Change> newest = changes(1, error);
    if (newest.isEmpty())
        return false;
    *out = newest.first();
    return true;
}

// Expands the newest candidate to its whole batch (same filter), newest first.
bool Store::undoTargets(QList<Change> *out, QString *error) const {
    static const QString notUndone = QStringLiteral(
        "kind <> 'undo' AND id NOT IN (SELECT undo_of FROM changes WHERE undo_of IS NOT NULL)");
    QList<Change> newest;
    if (!selectChanges(QStringLiteral("SELECT * FROM changes WHERE %1 ORDER BY id DESC LIMIT 1").arg(notUndone),
                       {}, &newest, error))
        return false;
    if (newest.isEmpty()) {
        if (error) *error = tr("Nothing to undo");
        return false;
    }
    if (newest.first().batch.isEmpty()) {
        *out = newest;
        return true;
    }
    return selectChanges(QStringLiteral("SELECT * FROM changes WHERE %1 AND batch = ? ORDER BY id DESC").arg(notUndone),
                         {newest.first().batch}, out, error);
}

bool Store::redoTargets(QList<Change> *out, QString *error) const {
    // Undos older than the newest original change are no longer redoable.
    static const QString redoable = QStringLiteral(
        "kind = 'undo' AND redo_of IS NULL AND id > (SELECT COALESCE(MAX(id), 0) FROM changes"
        " WHERE kind IN ('create', 'update', 'delete'))");
    QList<Change> newest;
    if (!selectChanges(QStringLiteral("SELECT * FROM changes WHERE %1 ORDER BY id DESC LIMIT 1").arg(redoable),
                       {}, &newest, error))
        return false;
    if (newest.isEmpty()) {
        if (error) *error = tr("Nothing to redo");
        return false;
    }
    if (newest.first().batch.isEmpty()) {
        *out = newest;
        return true;
    }
    return selectChanges(QStringLiteral("SELECT * FROM changes WHERE %1 AND batch = ? ORDER BY id DESC").arg(redoable),
                         {newest.first().batch}, out, error);
}
