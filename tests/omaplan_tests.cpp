#include <QColor>
#include <QDir>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QFile>
#include <QJsonDocument>
#include <QProcess>
#include <QHostInfo>
#include <QImage>
#include <QTcpSocket>
#include <QRegularExpression>
#include <QJsonObject>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>
#include <QTimeZone>
#include <QtTest>

#include <sys/stat.h>
#include <thread>

#include "actions.h"
#include "cli.h"
#include "config.h"
#include "dateannotate.h"
#include "ics.h"
#include "datewords.h"
#include "mcp.h"
#include "planmodel.h"
#include "proposal.h"
#include "reminders.h"
#include "render.h"
#include "server.h"
#include "snapshot.h"
#include "skill.h"
#include "store.h"
#include "task.h"
#include "theme.h"
#include "timeline.h"
#include "settings.h"
#include "uilanguage.h"

// Sets the active date convention for one test and puts the old one back.
struct ConventionGuard {
    DateConvention saved = DateConvention::active();
    explicit ConventionGuard(const DateConvention &c) { DateConvention::setActive(c); }
    ~ConventionGuard() { DateConvention::setActive(saved); }
};

// Runs the CLI in-process against an already-constructed store, capturing
// stdout and stderr.
static int cli(Store &store, const QStringList &args, QString *out, QString *err) {
    QTextStream outStream(out, QIODevice::WriteOnly);
    QTextStream errStream(err, QIODevice::WriteOnly);
    return runCli(args, &store, outStream, errStream);
}

static QJsonObject cliJson(Store &store, const QStringList &args, QString *err, int *code) {
    QString out;
    *code = cli(store, args, &out, err);
    return QJsonDocument::fromJson(out.toUtf8()).object();
}


// The subset of JSON Schema that docs/export-schema.json uses (as web/test.mjs).
static void validateSchema(const QJsonValue &node, const QJsonObject &schema, const QString &at, QStringList *errors) {
    if (schema.contains("const") && node != schema.value("const"))
        *errors << at + ": const";
    if (schema.contains("enum") && !schema.value("enum").toArray().contains(node))
        *errors << at + ": enum";
    if (schema.contains("type")) {
        QJsonArray types = schema.value("type").isArray() ? schema.value("type").toArray() : QJsonArray{schema.value("type")};
        bool ok = false;
        for (const QJsonValue &t : types) {
            const QString type = t.toString();
            ok = ok || (type == "string" && node.isString()) || (type == "boolean" && node.isBool())
                 || (type == "null" && node.isNull())
                 || (type == "object" && node.isObject()) || (type == "array" && node.isArray())
                 || (type == "integer" && node.isDouble() && node.toDouble() == std::floor(node.toDouble()));
        }
        if (!ok)
            *errors << at + ": type";
    }
    if (node.isString()) {
        const QString text = node.toString();
        if (schema.contains("minLength") && text.size() < schema.value("minLength").toInt())
            *errors << at + ": minLength";
        if (schema.contains("maxLength") && text.size() > schema.value("maxLength").toInt())
            *errors << at + ": maxLength";
        if (schema.contains("pattern") && !QRegularExpression(schema.value("pattern").toString()).match(text).hasMatch())
            *errors << at + ": pattern " + text;
    }
    if (node.isDouble()) {
        if (schema.contains("minimum") && node.toDouble() < schema.value("minimum").toDouble())
            *errors << at + ": minimum";
        if (schema.contains("maximum") && node.toDouble() > schema.value("maximum").toDouble())
            *errors << at + ": maximum";
    }
    if (node.isObject()) {
        const QJsonObject object = node.toObject();
        for (const QJsonValue &key : schema.value("required").toArray())
            if (!object.contains(key.toString()))
                *errors << at + ": missing " + key.toString();
        const QJsonObject properties = schema.value("properties").toObject();
        for (auto it = object.begin(); it != object.end(); ++it) {
            if (properties.contains(it.key()))
                validateSchema(it.value(), properties.value(it.key()).toObject(), at + "." + it.key(), errors);
            else if (schema.value("additionalProperties") == QJsonValue(false))
                *errors << at + ": extra " + it.key();
            else if (schema.value("additionalProperties").isObject())
                validateSchema(it.value(), schema.value("additionalProperties").toObject(), at + "." + it.key(), errors);
        }
    }
    if (node.isArray() && schema.contains("items")) {
        const QJsonArray array = node.toArray();
        for (int i = 0; i < array.size(); ++i)
            validateSchema(array[i], schema.value("items").toObject(), at + "[" + QString::number(i) + "]", errors);
    }
}

static QJsonObject readJsonFile(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(file.readAll()).object();
}

// Writes `bytes` to `path` (making its folder) with the given mode.
static void writeFile(const QString &path, const QByteArray &bytes, int mode) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(f.write(bytes), bytes.size());
    f.close();
    QVERIFY(::chmod(QFile::encodeName(path).constData(), mode_t(mode)) == 0);
}

static QString repoFile(const QString &relative) {
    return QDir(QStringLiteral(OMAPLAN_SRC "/..")).filePath(relative);
}

struct HttpReply {
    int status = 0;
    QMap<QByteArray, QByteArray> headers; // lower-case names
    QByteArray body;
};

// One raw request over loopback. The server lives on this thread, so wait
// with an event loop instead of the blocking waitFor* calls.
static HttpReply http(quint16 port, const QByteArray &request) {
    QTcpSocket socket;
    QByteArray data;
    QEventLoop loop;
    QObject::connect(&socket, &QTcpSocket::connected, [&] { socket.write(request); });
    QObject::connect(&socket, &QTcpSocket::readyRead, [&] { data += socket.readAll(); });
    QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
    QObject::connect(&socket, &QTcpSocket::errorOccurred, &loop, &QEventLoop::quit);
    QTimer::singleShot(5000, &loop, &QEventLoop::quit);
    socket.connectToHost(QHostAddress::LocalHost, port);
    loop.exec();
    data += socket.readAll();
    HttpReply reply;
    const int split = data.indexOf("\r\n\r\n");
    const QList<QByteArray> lines = data.left(split).split('\n');
    if (lines.isEmpty() || split < 0)
        return reply;
    reply.status = lines.first().split(' ').value(1).toInt();
    for (int i = 1; i < lines.size(); ++i) {
        const int colon = lines[i].indexOf(':');
        if (colon > 0)
            reply.headers.insert(lines[i].left(colon).trimmed().toLower(), lines[i].mid(colon + 1).trimmed());
    }
    reply.body = data.mid(split + 4);
    return reply;
}

static HttpReply httpGet(quint16 port, const QByteArray &target, const QByteArray &method = "GET") {
    return http(port, method + " " + target + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
}

class OmaplanTests : public QObject {
    Q_OBJECT

private:
    QTemporaryDir m_scratch;

private slots:

    // Nothing a test run writes may land in the user's real plan.json: the
    // default path follows the database, but config.toml or the user's
    // environment could point elsewhere.
    void initTestCase() {
        QVERIFY(m_scratch.isValid());
        qputenv("OMAPLAN_SNAPSHOT", m_scratch.filePath(QStringLiteral("plan.json")).toLocal8Bit());
    }

    // tests/testenv.cpp: no real engine on PATH and none of the developer's
    // own files, whatever is installed on the machine running the tests.
    void testEnvironmentIsIsolated() {
        for (const char *engine : {"claude", "vibe", "omarchy", "ollama", "codex"})
            QVERIFY2(QStandardPaths::findExecutable(QString::fromLatin1(engine)).isEmpty(), engine);
        QVERIFY(!qEnvironmentVariable("PATH").contains(QLatin1Char(':')));
        const QString home = QDir::homePath();
        QVERIFY2(home.startsWith(QDir::tempPath()), qPrintable(home));
        QVERIFY(AppConfig::defaultPath().startsWith(home));
        QVERIFY(Store::standardPath().startsWith(home));
    }

    void snapshotPathPrecedence() {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("omaplan.db"));
        const QByteArray saved = qgetenv("OMAPLAN_SNAPSHOT");
        qputenv("OMAPLAN_SNAPSHOT", "");
        qputenv("OMAPLAN_CONFIG", dir.filePath(QStringLiteral("none.toml")).toLocal8Bit());
        QCOMPARE(Snapshot::path(db), dir.filePath(QStringLiteral("plan.json"))); // beside the database
        QCOMPARE(Snapshot::path(QStringLiteral(":memory:")), QString());
        {
            QFile cfg(dir.filePath(QStringLiteral("c.toml")));
            QVERIFY(cfg.open(QIODevice::WriteOnly));
            cfg.write("[snapshot]\npath = \"~/x/plan.json\"  # comment\n");
        }
        qputenv("OMAPLAN_CONFIG", dir.filePath(QStringLiteral("c.toml")).toLocal8Bit());
        // The configured path belongs to the standard database; a scratch
        // database (--db, OMAPLAN_DB) must not overwrite the real plan.json.
        QCOMPARE(Snapshot::path(Store::standardPath()), QDir::homePath() + QStringLiteral("/x/plan.json"));
        QCOMPARE(Snapshot::path(db), dir.filePath(QStringLiteral("plan.json")));
        qputenv("OMAPLAN_SNAPSHOT", "/elsewhere/plan.json");
        QCOMPARE(Snapshot::path(db), QStringLiteral("/elsewhere/plan.json"));
        qputenv("OMAPLAN_CONFIG", "");
        qputenv("OMAPLAN_SNAPSHOT", saved);
    }

    // The plan, raw AI input and answers are private: the data directory is
    // created 0700, and the database, its -wal/-shm and plan.json are 0600
    // whatever the umask.
    void filesArePrivate() {
        QTemporaryDir dir;
        const QString dataDir = dir.filePath(QStringLiteral("data"));
        const QString db = dataDir + QStringLiteral("/omaplan.db");
        const QString snapshot = dir.filePath(QStringLiteral("snap/plan.json"));
        const mode_t savedMask = umask(022);
        {
            Store store(db);
            QVERIFY(store.open());
            Snapshotter snapshotter(&store, snapshot);
            Task task;
            task.title = QStringLiteral("Blog");
            QVERIFY(!store.createTask(task, QStringLiteral("test")).isEmpty());
            const auto ownerOnly = QFileDevice::ReadOwner | QFileDevice::WriteOwner;
            const auto mask = QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup
                              | QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther;
            QCOMPARE(QFileInfo(dataDir).permissions() & mask, QFileDevice::Permissions());
            QVERIFY(QFileInfo(dataDir).permissions() & QFileDevice::ExeOwner);
            for (const QString &file : {db, db + QStringLiteral("-wal"), db + QStringLiteral("-shm"), snapshot}) {
                QVERIFY2(QFileInfo::exists(file), qPrintable(file));
                QCOMPARE(QFileInfo(file).permissions() & (mask | ownerOnly), ownerOnly);
            }
        }
        umask(savedMask);
        // The README says so, for a serve that runs as another user.
        QFile readme(repoFile(QStringLiteral("README.md")));
        QVERIFY(readme.open(QIODevice::ReadOnly));
        QVERIFY(QString::fromUtf8(readme.readAll()).contains(QStringLiteral("`plan.json` is private (0600)")));
    }

    // Every change rewrites plan.json, valid against docs/export-schema.json.
    void snapshotFollowsSchemaAfterEveryChange() {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("t.db")));
        QVERIFY(store.open());
        Actions actions(&store);
        const QString path = dir.filePath(QStringLiteral("out/plan.json")); // the directory is created
        Snapshotter snapshotter(&store, path);
        QVERIFY(!QFile::exists(path));

        Task timed;
        timed.id = Task::newId();
        timed.title = QStringLiteral("Meeting with Client A <at 9>");
        timed.project = QStringLiteral("Client A");
        timed.priority = 1;
        timed.start = QDateTime(QDate(2026, 11, 24), QTime(9, 0));
        timed.startHasTime = true;
        timed.durationMinutes = 90;
        timed.deadline = QDateTime(QDate(2026, 11, 27), QTime(12, 0));
        timed.deadlineHasTime = true;
        timed.guesses = {QStringLiteral("duration_minutes"), QStringLiteral("deadline")};
        Recurrence weekly;
        QString ruleError;
        QVERIFY(Recurrence::fromRule(QStringLiteral("FREQ=WEEKLY"), &weekly, &ruleError));
        timed.repeat = weekly;
        QVERIFY(actions.create(timed, QStringLiteral("cli")).ok);
        QVERIFY(QFile::exists(path));

        Task undated;
        undated.id = Task::newId();
        undated.title = QStringLiteral("Tidy up notes");
        undated.notes = QStringLiteral("When there is time");
        QVERIFY(actions.create(undated, QStringLiteral("cli")).ok);
        Task allDay;
        allDay.id = Task::newId();
        allDay.title = QStringLiteral("Blog");
        allDay.start = QDateTime(QDate(2026, 11, 25), QTime(0, 0));
        QVERIFY(actions.create(allDay, QStringLiteral("cli")).ok);
        QVERIFY(actions.setDone(allDay.id, true, QStringLiteral("cli")).ok);

        const QJsonObject plan = readJsonFile(path);
        QStringList errors;
        validateSchema(plan, readJsonFile(repoFile(QStringLiteral("docs/export-schema.json"))), QStringLiteral("$"), &errors);
        QVERIFY2(errors.isEmpty(), qPrintable(errors.join('\n')));
        QCOMPARE(plan.value("version").toInt(), 4);
        QCOMPARE(plan.value("language").toString(), QStringLiteral("en"));
        QCOMPARE(plan.value("tasks").toArray().size(), 3);
        QHash<QString, QJsonObject> byId;
        for (const QJsonValue &v : plan.value("tasks").toArray())
            byId.insert(v.toObject().value("id").toString(), v.toObject());
        const QJsonObject t = byId.value(timed.id);
        QCOMPARE(t.value("start").toString(), QStringLiteral("2026-11-24T09:00"));
        QCOMPARE(t.value("deadline").toString(), QStringLiteral("2026-11-27T12:00"));
        QCOMPARE(t.value("duration_min").toInt(), 90);
        QCOMPARE(t.value("guessed").toArray(), (QJsonArray{QStringLiteral("duration_min"), QStringLiteral("deadline")}));
        // The rule, pinned to the task's weekday when stored; no key without one.
        QCOMPARE(t.value("repeat").toObject().value("rule").toString(), QStringLiteral("FREQ=WEEKLY;BYDAY=TU"));
        QVERIFY(!byId.value(undated.id).contains("repeat"));
        QVERIFY(byId.value(undated.id).value("start").isNull());
        QCOMPARE(byId.value(undated.id).value("notes").toString(), QStringLiteral("When there is time"));
        QCOMPARE(byId.value(allDay.id).value("start").toString(), QStringLiteral("2026-11-25"));
        QCOMPARE(byId.value(allDay.id).value("status").toString(), QStringLiteral("done"));

        // Undo is a change too.
        QVERIFY(actions.undo(QStringLiteral("cli")).ok);
        bool stillDone = false;
        for (const QJsonValue &v : readJsonFile(path).value("tasks").toArray())
            stillDone = stillDone || (v.toObject().value("id") == allDay.id && v.toObject().value("status") == "done");
        QVERIFY(!stillDone);

        // The language field follows the app's language.
        snapshotter.setLanguage(QStringLiteral("da"));
        QVERIFY(actions.setDone(allDay.id, true, QStringLiteral("cli")).ok);
        QCOMPARE(readJsonFile(path).value("language").toString(), QStringLiteral("da"));
        QCOMPARE(Snapshot::build({}, QDateTime::currentDateTime(), {}, QStringLiteral("da")).value("language").toString(),
                 QStringLiteral("da"));
    }

    // One write per change, however many rows the change touches.
    void snapshotOncePerCommit() {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("t.db")));
        QVERIFY(store.open());
        QSignalSpy spy(&store, &Store::committed);
        QVERIFY(store.begin());
        for (int i = 0; i < 3; ++i) {
            Task task;
            task.id = Task::newId();
            task.title = QStringLiteral("Task %1").arg(i);
            QVERIFY(!store.createTask(task, QStringLiteral("cli")).isEmpty()); // nested transactions
        }
        QCOMPARE(spy.count(), 0);
        QVERIFY(store.commit());
        QCOMPARE(spy.count(), 1);
        QVERIFY(store.begin());
        store.rollback();
        QCOMPARE(spy.count(), 1);
    }

    // A plan.json that cannot be written is not only on stderr: the
    // Snapshotter's error says so (for the window) until a write succeeds.
    void snapshotterReportsAFailedWrite() {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("t.db")));
        QVERIFY(store.open());
        // A file where the snapshot's folder should be: no one can write there.
        const QString blocker = dir.filePath(QStringLiteral("snap"));
        QFile file(blocker);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        Snapshotter snapshotter(&store, blocker + QStringLiteral("/plan.json"));
        QSignalSpy spy(&snapshotter, &Snapshotter::errorChanged);
        Task task;
        task.title = QStringLiteral("First");
        QVERIFY(!store.createTask(task, QStringLiteral("gui")).isEmpty());
        QCOMPARE(spy.size(), 1);
        QVERIFY(snapshotter.error().contains(blocker));
        task.title = QStringLiteral("Second");
        QVERIFY(!store.createTask(task, QStringLiteral("gui")).isEmpty());
        QCOMPARE(spy.size(), 1); // the same error, not announced again

        QVERIFY(QFile::remove(blocker));
        snapshotter.write();
        QCOMPARE(spy.size(), 2);
        QVERIFY(snapshotter.error().isEmpty());
        QCOMPARE(readJsonFile(blocker + QStringLiteral("/plan.json")).value("tasks").toArray().size(), 2);
    }

    // Atomic: the old file stays whole when a write fails, and nothing is
    // left beside it after a successful one.
    void snapshotWriteIsAtomic() {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("t.db")));
        QVERIFY(store.open());
        const QString path = dir.filePath(QStringLiteral("snap/plan.json"));
        QVERIFY(Snapshot::write(&store, path));
        Task task;
        task.id = Task::newId();
        task.title = QStringLiteral("First");
        QVERIFY(!store.createTask(task, QStringLiteral("cli")).isEmpty());
        QVERIFY(Snapshot::write(&store, path));
        QCOMPARE(QDir(dir.filePath(QStringLiteral("snap"))).entryList(QDir::Files | QDir::Hidden),
                 QStringList{QStringLiteral("plan.json")});
        QFile before(path);
        QVERIFY(before.open(QIODevice::ReadOnly));
        const QByteArray old = before.readAll();
        before.close();

        // A read-only directory: QSaveFile cannot create its temporary file.
        QFile::setPermissions(dir.filePath(QStringLiteral("snap")), QFileDevice::ReadOwner | QFileDevice::ExeOwner);
        task.id = Task::newId();
        task.title = QStringLiteral("Second");
        QVERIFY(!store.createTask(task, QStringLiteral("cli")).isEmpty());
        QString error;
        QVERIFY(!Snapshot::write(&store, path, &error));
        QVERIFY(!error.isEmpty());
        QFile after(path);
        QVERIFY(after.open(QIODevice::ReadOnly));
        QCOMPARE(after.readAll(), old);
        QFile::setPermissions(dir.filePath(QStringLiteral("snap")), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

        // The CLI command writes to a given path and says where.
        QString out, err;
        const QString other = dir.filePath(QStringLiteral("other.json"));
        QCOMPARE(cli(store, {QStringLiteral("snapshot"), other, QStringLiteral("--json")}, &out, &err), 0);
        QCOMPARE(QJsonDocument::fromJson(out.toUtf8()).object().value("path").toString(), other);
        QCOMPARE(readJsonFile(other).value("tasks").toArray().size(), 2);
    }

    // `omaplan ics` gives the feed serve offers at /plan.ics without a
    // server: on stdout, or in a file kept as private as plan.json.
    void cliWritesTheCalendarFeed() {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("t.db")));
        QVERIFY(store.open());
        Task task;
        task.id = Task::newId();
        task.title = QStringLiteral("Record podcast; part 2");
        task.start = QDateTime(QDate(2026, 11, 26), QTime(14, 0));
        task.startHasTime = true;
        QVERIFY(!store.createTask(task, QStringLiteral("cli")).isEmpty());
        const QByteArray expected = Ics::calendar(Snapshot::current(&store));
        QVERIFY(expected.contains("SUMMARY:Record podcast\\; part 2\r\n"));

        QString out, err;
        QCOMPARE(cli(store, {QStringLiteral("ics")}, &out, &err), 0);
        QCOMPARE(out.toUtf8(), expected);

        const QString path = dir.filePath(QStringLiteral("feed/plan.ics"));
        out.clear();
        QCOMPARE(cli(store, {QStringLiteral("ics"), path, QStringLiteral("--json")}, &out, &err), 0);
        QCOMPARE(QJsonDocument::fromJson(out.toUtf8()).object().value("path").toString(), path);
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), expected);
        QCOMPARE(file.permissions() & (QFileDevice::ReadGroup | QFileDevice::ReadOther), QFileDevice::Permissions());

        // --json describes a written file, so it needs a path.
        QCOMPARE(cli(store, {QStringLiteral("ics"), QStringLiteral("--json")}, &out, &err), 1);
        QCOMPARE(cli(store, {QStringLiteral("ics"), path, path}, &out, &err), 1);
        QCOMPARE(cli(store, {QStringLiteral("ics"), QStringLiteral("--port"), QStringLiteral("1")}, &out, &err), 1);
    }

    void snapshotThemeAsCssVariables() {
        QTemporaryDir dir;
        QVERIFY(Snapshot::omarchyTheme(dir.path()).isEmpty()); // no Omarchy: no theme
        QDir(dir.path()).mkpath(QStringLiteral("theme"));
        QFile colors(dir.filePath(QStringLiteral("theme/colors.toml")));
        QVERIFY(colors.open(QIODevice::WriteOnly));
        colors.write("accent = \"#7aa2f7\"\nbackground = \"#1a1b26\"\nforeground = \"#c0caf5\"\n");
        colors.close();
        const QJsonObject theme = Snapshot::omarchyTheme(dir.path());
        QCOMPARE(theme.value("accent").toString(), QStringLiteral("#7aa2f7"));
        QCOMPARE(theme.value("bg").toString(), QStringLiteral("#1a1b26"));
        // Ten colours and the 14 palette slots of project colours.
        QCOMPARE(theme.size() - theme.contains("font"), 10 + int(ConfigKeys::paletteSlots().size()));
        QVERIFY(Snapshot::themeStyle(theme).contains("--bright-magenta:#"));
        const QString style = Snapshot::themeStyle(theme);
        QVERIFY(style.contains(QStringLiteral("--accent:#7aa2f7")));
        QVERIFY(style.contains(QStringLiteral("--bg:#1a1b26")));
        // Anything but #rrggbb stays out of the style attribute.
        QCOMPARE(Snapshot::themeStyle(QJsonObject{{"bg", "red;}</style>"}, {"fg", "#FFFFFF"}}), QStringLiteral("--fg:#ffffff"));
        // The font family, quoted; one that could break out of the attribute does not get through.
        QCOMPARE(Snapshot::themeStyle(QJsonObject{{"font", "JetBrainsMono Nerd Font"}}),
                 QStringLiteral("--font:'JetBrainsMono Nerd Font'"));
        for (const char *bad : {"X';}</style>", "A\"B", "", "Fira;Code"})
            QCOMPARE(Snapshot::themeStyle(QJsonObject{{"font", bad}}), QString());
    }

    // plan.json carries Omarchy's font (fontconfig's monospace, as
    // omarchy-font-set leaves it) beside the colours.
    void snapshotThemeCarriesOmarchyFont() {
        QTemporaryDir config;
        const QByteArray was = qgetenv("XDG_CONFIG_HOME");
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(config.path()));
        const auto restore = qScopeGuard([&] {
            if (was.isEmpty())
                qunsetenv("XDG_CONFIG_HOME");
            else
                qputenv("XDG_CONFIG_HOME", was);
        });
        QDir(config.path()).mkpath(QStringLiteral("omarchy/theme"));
        QFile colors(config.filePath(QStringLiteral("omarchy/theme/colors.toml")));
        QVERIFY(colors.open(QIODevice::WriteOnly));
        colors.write("accent = \"#7aa2f7\"\n");
        colors.close();
        const QString fallback = Theme::resolveFamily(QStringLiteral("monospace"));
        if (fallback.compare(QLatin1String("monospace"), Qt::CaseInsensitive) == 0) {
            // No real fonts (CI's container): no font key, the page's monospace.
            QVERIFY(!Snapshot::omarchyTheme(config.filePath(QStringLiteral("omarchy"))).contains("font"));
            QSKIP("fontconfig knows no real fonts here");
        }
        QString other;
        for (const QString &family : QFontDatabase::families())
            if (family != fallback && QRegularExpression(QStringLiteral("^[A-Za-z0-9 ._-]+$")).match(family).hasMatch()
                && Theme::resolveFamily(family) == family && family.compare(QLatin1String("monospace"), Qt::CaseInsensitive)) {
                other = family;
                break;
            }
        if (other.isEmpty())
            QSKIP("no second font family is installed");
        QDir(config.path()).mkpath(QStringLiteral("fontconfig"));
        QFile fonts(config.filePath(QStringLiteral("fontconfig/fonts.conf")));
        QVERIFY(fonts.open(QIODevice::WriteOnly));
        fonts.write("<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">\n<fontconfig>\n"
                    "  <match target=\"pattern\">\n    <test name=\"family\" qual=\"any\"><string>monospace</string></test>\n"
                    "    <edit name=\"family\" mode=\"prepend_first\" binding=\"strong\"><string>"
                    + other.toUtf8() + "</string></edit>\n  </match>\n</fontconfig>\n");
        fonts.close();
        const QJsonObject theme = Snapshot::omarchyTheme(config.filePath(QStringLiteral("omarchy")));
        QCOMPARE(theme.value("font").toString(), other);
        QVERIFY(Snapshot::themeStyle(theme).endsWith(QStringLiteral(";--font:'") + other + '\''));
    }

    // The C++ rendering is the JS reference rendering, byte for byte, in
    // every language (web/test.mjs writes the references from app.js).
    void renderMatchesWebReference_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QString>("reference");
        QTest::newRow("en") << QStringLiteral("en") << QStringLiteral("web/index.html");
        QTest::newRow("da") << QStringLiteral("da") << QStringLiteral("web/index.da.html");
    }
    void renderMatchesWebReference() {
        QFETCH(QString, language);
        QFETCH(QString, reference);
        const QJsonObject plan = readJsonFile(repoFile(QStringLiteral("web/example/plan.json")));
        QVERIFY(!plan.isEmpty());
        QFile file(repoFile(reference));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QString expected = QString::fromUtf8(file.readAll());
        const QString actual = Render::page(plan, QDate(2026, 11, 23), language);
        if (actual != expected) {
            const QStringList a = actual.split('\n'), e = expected.split('\n');
            for (int i = 0; i < std::max(a.size(), e.size()); ++i)
                if (a.value(i) != e.value(i))
                    QFAIL(qPrintable(QStringLiteral("line %1:\n  C++: %2\n  JS:  %3").arg(i + 1).arg(a.value(i), e.value(i))));
        }
        QCOMPARE(actual, expected);
    }

    // The same 12-hour and project colour cases as web/test.mjs.
    void renderFollowsClockAndProjectColors() {
        QJsonObject plan = readJsonFile(repoFile(QStringLiteral("web/example/plan.json")));
        QVERIFY(!plan.isEmpty());
        const QString normal = Render::page(plan, QDate(2026, 11, 23), "en");
        QVERIFY(normal.contains("data-project=\"Podcast\" data-color=\"magenta\""));
        QVERIFY(!normal.contains("data-project=\"Blog\" data-color"));
        QVERIFY(!normal.contains(" PM"));
        plan["clock"] = "12h";
        plan["project_colors"] = QJsonObject{{"Podcast", "url(x)"}, {"Blog", "color4"}};
        const QString twelve = Render::page(plan, QDate(2026, 11, 23), "en");
        QVERIFY(twelve.contains(">2:00 PM–"));
        QVERIFY(twelve.contains(">10:00 AM"));
        QVERIFY(twelve.contains("1:57 PM"));
        QVERIFY(!twelve.contains("data-color"));
    }

    // As web/test.mjs: a hostile plan.json cannot write markup through a
    // date (parseWhen() keeps it out, and it is escaped as well), and the
    // priority is written as a whole number 1 to 3, as priorityOf() in app.js.
    void renderEscapesPriorityAndDates() {
        const QString hostile = QStringLiteral("\" onclick=alert(1) x=\"<img src=x>");
        const QJsonObject task{{QStringLiteral("id"), QStringLiteral("h")}, {QStringLiteral("title"), QStringLiteral("h")},
                               {QStringLiteral("status"), QStringLiteral("todo")}, {QStringLiteral("priority"), hostile},
                               {QStringLiteral("deadline"), hostile}, {QStringLiteral("guessed"), QJsonArray()}};
        const QString page = Render::page(QJsonObject{{QStringLiteral("tasks"), QJsonArray{task}}}, QDate(2026, 11, 23),
                                          QStringLiteral("en"));
        QVERIFY(!page.isEmpty());
        QVERIFY2(!page.contains(QStringLiteral("<img")) && !page.contains(QStringLiteral("\" onclick")), qPrintable(page));
        QVERIFY(page.contains(QStringLiteral("data-priority=\"3\"")));
        for (const auto &[given, written] : {std::pair{7.0, 3}, std::pair{1.2, 1}, std::pair{-4.0, 1}}) {
            QJsonObject t = task;
            t[QStringLiteral("priority")] = given;
            t.remove(QStringLiteral("deadline"));
            const QString p = Render::page(QJsonObject{{QStringLiteral("tasks"), QJsonArray{t}}}, QDate(2026, 11, 23),
                                           QStringLiteral("en"));
            QVERIFY2(p.contains(QStringLiteral("data-priority=\"%1\"").arg(written)), qPrintable(QString::number(given)));
        }
    }

    void snapshotCarriesClockProjectColorsAndPalette() {
        Task blog;
        blog.title = "Post";
        blog.project = "Blog";
        Task other;
        other.title = "Call";
        other.project = "Client A";
        const QMap<QString, QString> colors{{"Blog", "blue"}, {"Unused", "red"}};
        const QJsonObject plan = Snapshot::build({blog, other}, QDateTime::currentDateTime(), {}, "en", "12h", colors);
        QCOMPARE(plan.value("clock").toString(), QStringLiteral("12h"));
        // Only projects in the plan.
        QCOMPARE(plan.value("project_colors").toObject(), (QJsonObject{{"Blog", "blue"}}));
        QVERIFY(!Snapshot::build({}, QDateTime::currentDateTime(), {}, "en").contains("project_colors"));
        // The palette as CSS variables for serve.
        QVERIFY(Snapshot::themeStyle({{"bright_blue", "#7da6ff"}, {"blue", "javascript:"}}) == "--bright-blue:#7da6ff");
    }

    // The calendar feed's mapping (docs/export.md, "Calendar feed"), read
    // through the unfolded content lines a calendar app sees.
    void icsMapsTasksToEvents() {
        const auto task = [](const QString &id, const QJsonValue &start, const QJsonObject &more = {}) {
            QJsonObject o{{"id", id},          {"title", id},  {"priority", 2},
                          {"status", "todo"},  {"start", start}, {"guessed", QJsonArray()},
                          {"modified", "2026-11-23T13:57:00+01:00"}};
            for (auto it = more.begin(); it != more.end(); ++it)
                o[it.key()] = it.value();
            return o;
        };
        const QJsonObject plan{
            {"format", "omaplan-plan"},
            {"timezone", "Europe/Copenhagen"},
            {"exported", "2026-11-24T08:00:00+01:00"},
            {"tasks",
             QJsonArray{task("timed", "2026-11-27T12:00", {{"duration_min", 90}, {"project", "Client A"}, {"priority", 1}}),
                        task("no-duration", "2026-11-27T09:15"),
                        task("summer", "2026-07-01T09:00", {{"duration_min", 60}}),
                        task("all-day", "2026-11-25", {{"duration_min", 120}}),
                        task("deadline-only", QJsonValue(), {{"deadline", "2026-11-30T12:00"}, {"priority", 3}}),
                        task("not-scheduled", QJsonValue()),
                        task("finished", "2026-11-20", {{"status", "done"}, {"notes", "Sent"}, {"deadline", "2026-11-21"}})}}};
        const QString feed = QString::fromUtf8(Ics::calendar(plan)).replace(QStringLiteral("\r\n "), QString());
        const QStringList lines = feed.split(QStringLiteral("\r\n"));
        QCOMPARE(lines.mid(0, 8), (QStringList{"BEGIN:VCALENDAR", "VERSION:2.0", "PRODID:-//Omaplan//Omaplan//EN",
                                               "CALSCALE:GREGORIAN", "METHOD:PUBLISH", "X-WR-CALNAME:Omaplan",
                                               "REFRESH-INTERVAL;VALUE=DURATION:PT1H", "X-PUBLISHED-TTL:PT1H"}));
        QCOMPARE(lines.last(), QString()); // the feed ends in CRLF
        QCOMPARE(lines.at(lines.size() - 2), QStringLiteral("END:VCALENDAR"));
        const auto event = [&](const QString &id) {
            const qsizetype at = lines.indexOf("UID:" + id + "@omaplan");
            if (at < 1 || lines.at(at - 1) != QLatin1String("BEGIN:VEVENT"))
                return QStringList();
            return lines.mid(at + 1, lines.indexOf(QStringLiteral("END:VEVENT"), at) - at - 1);
        };
        // Times are UTC, from the plan's zone; the DTSTAMP is the task's modified time.
        QCOMPARE(event("timed"), (QStringList{"DTSTAMP:20261123T125700Z", "DTSTART:20261127T110000Z",
                                              "DTEND:20261127T123000Z", "SUMMARY:timed", "CATEGORIES:Client A",
                                              "PRIORITY:1"}));
        QVERIFY(event("no-duration").contains("DTEND:20261127T084500Z")); // 30 minutes
        QVERIFY(event("summer").contains("DTSTART:20260701T070000Z"));    // summer time
        QCOMPARE(event("all-day").mid(1, 2), (QStringList{"DTSTART;VALUE=DATE:20261125", "DTEND;VALUE=DATE:20261126"}));
        QCOMPARE(event("deadline-only"),
                 (QStringList{"DTSTAMP:20261123T125700Z", "DTSTART;VALUE=DATE:20261130", "DTEND;VALUE=DATE:20261201",
                              "SUMMARY:Deadline: deadline-only", "DESCRIPTION:Deadline: 2026-11-30 12:00", "PRIORITY:9"}));
        QVERIFY(event("not-scheduled").isEmpty());
        QVERIFY(!feed.contains("not-scheduled"));
        QCOMPARE(event("finished").mid(3, 2), (QStringList{"SUMMARY:✓ finished", "DESCRIPTION:Sent\\nDeadline: 2026-11-21"}));
        QCOMPARE(feed.count("BEGIN:VEVENT"), 6);
    }

    // Titles, notes and projects may come from an AI or an agent: nothing in
    // them may end a property, and folding keeps every UTF-8 sequence whole.
    void icsEscapesAndFoldsUntrustedText() {
        const QString hostile = QStringLiteral("Evil\r\nEND:VEVENT\nBEGIN:VEVENT\rSUMMARY:pwned;a,b\\c\x01\x7f\tend");
        QJsonArray tasks{QJsonObject{{"id", "hostile"}, {"title", hostile}, {"notes", hostile}, {"project", "A,B;C"},
                                     {"priority", 2}, {"status", "todo"}, {"start", "2026-11-27"}}};
        // A multi-byte character at every position around the 75-octet fold.
        const QString wide = QStringLiteral("æ✓😀");
        for (int pad = 55; pad < 80; ++pad)
            tasks.append(QJsonObject{{"id", QString::number(pad)}, {"title", QString(pad, 'a') + wide.repeated(8)},
                                     {"priority", 2}, {"status", "todo"}, {"start", "2026-11-27"}});
        const QByteArray raw = Ics::calendar({{"timezone", "Europe/Copenhagen"}, {"tasks", tasks}});

        QCOMPARE(raw.count('\n'), raw.count("\r\n")); // CRLF only
        QCOMPARE(raw.count('\r'), raw.count("\r\n"));
        for (const QByteArray &line : raw.split('\n')) {
            QVERIFY2(line.size() <= 76, line.constData()); // 75 octets + CR
            QStringDecoder utf8(QStringDecoder::Utf8);
            const QString decoded = utf8(line);
            QVERIFY2(!utf8.hasError(), line.constData());
            QVERIFY(!decoded.contains(QChar(0xfffd)));
        }
        const QString feed = QString::fromUtf8(raw).replace(QStringLiteral("\r\n "), QString());
        const QStringList lines = feed.split(QStringLiteral("\r\n"));
        QCOMPARE(lines.count("BEGIN:VEVENT"), 26);
        QCOMPARE(lines.count("END:VEVENT"), 26);
        QVERIFY(!lines.contains("SUMMARY:pwned;a,b\\c"));
        const QString escaped = QStringLiteral("Evil\\nEND:VEVENT\\nBEGIN:VEVENT\\nSUMMARY:pwned\\;a\\,b\\\\c\tend");
        QVERIFY(lines.contains("SUMMARY:" + escaped));
        QVERIFY(lines.contains("DESCRIPTION:" + escaped));
        QVERIFY(lines.contains("CATEGORIES:A\\,B\\;C"));
        for (int pad = 55; pad < 80; ++pad)
            QVERIFY(lines.contains("SUMMARY:" + QString(pad, 'a') + wide.repeated(8)));
    }

    // An unchanged plan gives the same bytes: nothing depends on the clock or
    // the export time, so a calendar app sees no change where there is none.
    void icsIsDeterministic() {
        Task task;
        task.id = QStringLiteral("2b9f0c1e-4d1a-4c3e-9a57-0f1c2d3e4f50");
        task.title = QStringLiteral("Write newsletter");
        task.project = QStringLiteral("Blog");
        task.start = QDateTime(QDate(2026, 11, 26), QTime(9, 0));
        task.startHasTime = true;
        task.durationMinutes = 45;
        task.created = task.modified = QDateTime(QDate(2026, 11, 20), QTime(10, 0));
        const QJsonObject first = Snapshot::build({task}, QDateTime(QDate(2026, 11, 23), QTime(8, 0)), {}, "en");
        const QJsonObject later = Snapshot::build({task}, QDateTime(QDate(2026, 12, 1), QTime(17, 30)), {}, "da", "12h");
        QVERIFY(first.value("exported") != later.value("exported"));
        QCOMPARE(Ics::calendar(first), Ics::calendar(later));
        task.title = QStringLiteral("Write the newsletter");
        QVERIFY(Ics::calendar(Snapshot::build({task}, QDateTime::currentDateTime(), {}, "en")) != Ics::calendar(first));
        // An empty plan is still a calendar.
        QCOMPARE(Ics::calendar({{"tasks", QJsonArray()}}).count("BEGIN:VEVENT"), 0);
        QVERIFY(Ics::calendar({}).endsWith("END:VCALENDAR\r\n"));
    }

    // The page follows src/task.h like web/app.js (web/test.mjs has the same
    // cases): started earlier and due later is in progress today, not
    // overdue; a deadline-only task shows on its deadline day.
    void renderUsesTheTaskRuleForOverdueAndDeadlines() {
        const QDate today(2026, 11, 23);
        const auto task = [](const QString &id, const QString &start, const QString &deadline) {
            return QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("title"), id}, {QStringLiteral("priority"), 2},
                               {QStringLiteral("status"), QStringLiteral("todo")},
                               {QStringLiteral("start"), start.isEmpty() ? QJsonValue() : QJsonValue(start)},
                               {QStringLiteral("deadline"), deadline.isEmpty() ? QJsonValue() : QJsonValue(deadline)},
                               {QStringLiteral("guessed"), QJsonArray()}};
        };
        const QJsonObject plan{{QStringLiteral("tasks"), QJsonArray{task(QStringLiteral("in-progress"), QStringLiteral("2026-11-22"), QStringLiteral("2026-11-27")),
                                                                    task(QStringLiteral("late"), QStringLiteral("2026-11-20"), QStringLiteral("2026-11-22")),
                                                                    task(QStringLiteral("deadline-only"), {}, QStringLiteral("2026-11-27")),
                                                                    task(QStringLiteral("late-start"), QStringLiteral("2026-11-25"), QStringLiteral("2026-11-20"))}}};
        const QString page = Render::page(plan, today, QStringLiteral("en"));
        const auto day = [&](const QString &date) {
            const qsizetype at = page.indexOf(QStringLiteral("class=\"day")
                                              + (date == QLatin1String("2026-11-23") ? QStringLiteral(" today") : QString())
                                              + QStringLiteral("\" data-date=\"") + date);
            return at < 0 ? QString() : page.mid(at, page.indexOf(QStringLiteral("</section>"), at) - at);
        };
        // Overdue tasks are grouped under their deadline: under the start, a
        // task due before it was to start would stand under a future day.
        const auto overdueDay = [&](const QString &date) {
            const qsizetype at = page.indexOf(QStringLiteral("class=\"day overdue\" data-date=\"") + date + '"');
            return at < 0 ? QString() : page.mid(at, page.indexOf(QStringLiteral("</section>"), at) - at);
        };
        QVERIFY(overdueDay(QStringLiteral("2026-11-22")).contains(QStringLiteral("data-id=\"late\"")));
        QVERIFY(overdueDay(QStringLiteral("2026-11-20")).contains(QStringLiteral("data-id=\"late-start\"")));
        QVERIFY(!overdueDay(QStringLiteral("2026-11-20")).contains(QStringLiteral("data-id=\"late\"")));
        QVERIFY(!page.contains(QStringLiteral("class=\"day overdue\" data-date=\"2026-11-25\"")));
        QVERIFY(day(QStringLiteral("2026-11-23")).contains(QStringLiteral("data-id=\"in-progress\"")));
        QVERIFY(day(QStringLiteral("2026-11-27")).contains(QStringLiteral("data-id=\"deadline-only\"")));
        QVERIFY(page.contains(QStringLiteral("data-group=\"date:2026-11-27\"")));
        QVERIFY(!page.contains(QStringLiteral("data-group=\"no-date\"")));
    }

    // DNS rebinding: a page on evil.example whose name resolves to 127.0.0.1
    // must not read the plan. Only loopback names, IP addresses, the
    // machine's own name and the --host names are served.
    void serveChecksTheHostHeader() {
        QTemporaryDir dir;
        const QString snapshot = dir.filePath(QStringLiteral("plan.json"));
        QVERIFY(QFile::copy(repoFile(QStringLiteral("web/example/plan.json")), snapshot));
        PlanServer::Options options;
        options.snapshotPath = snapshot;
        options.port = 0;
        options.themeDirectory = dir.filePath(QStringLiteral("no-theme"));
        options.hosts = {QStringLiteral("plan.example.ts.net")};
        PlanServer server(options);
        QVERIFY(server.listen());
        const QByteArray self = QHostInfo::localHostName().toLower().toUtf8();
        const auto status = [&](const QByteArray &host) {
            return http(server.port(), "GET /plan.json HTTP/1.1\r\nHost: " + host + "\r\n\r\n").status;
        };
        for (const QByteArray &host : {QByteArrayLiteral("localhost"), QByteArrayLiteral("localhost:8787"),
                                       QByteArrayLiteral("127.0.0.1:8787"), QByteArrayLiteral("[::1]:8787"),
                                       QByteArrayLiteral("192.0.2.10"), QByteArrayLiteral("plan.example.ts.net"),
                                       QByteArrayLiteral("PLAN.example.ts.net:443"), self, self + ".local",
                                       self + ".example.ts.net", self.toUpper() + ".Example.TS.net:443"})
            QVERIFY2(status(host) == 200, host.constData());
        // The machine's name as the first label of someone else's domain is
        // no proof of anything: such a name can resolve to 127.0.0.1 too.
        for (const QByteArray &host :
             {QByteArrayLiteral("evil.example"), QByteArrayLiteral("evil.example:8787"),
              QByteArrayLiteral("localhost.evil.example"), QByteArrayLiteral(""), self + ".evil.example",
              self + ".local.evil.example", self + ".ts.net", self + ".a.b.ts.net", self + ".example.ts.net.evil.example",
              "x" + self + ".example.ts.net"})
            QVERIFY2(status(host) == 421, host.constData());
    }

    // /plan.ics is the snapshot as a calendar feed, under the same rules as
    // every other route: read from plan.json, never the database; GET/HEAD.
    void serveCalendarFeed() {
        QTemporaryDir dir;
        const QString snapshot = dir.filePath(QStringLiteral("plan.json"));
        PlanServer::Options options;
        options.snapshotPath = snapshot;
        options.port = 0;
        options.themeDirectory = dir.filePath(QStringLiteral("no-theme"));
        PlanServer server(options);
        QVERIFY(server.listen());
        const quint16 port = server.port();

        HttpReply r = httpGet(port, "/plan.ics");
        QCOMPARE(r.status, 404);
        QCOMPARE(r.headers.value("content-type"), QByteArray("text/plain; charset=utf-8"));

        QVERIFY(QFile::copy(repoFile(QStringLiteral("web/example/plan.json")), snapshot));
        r = httpGet(port, "/plan.ics");
        QCOMPARE(r.status, 200);
        QCOMPARE(r.headers.value("content-type"), QByteArray("text/calendar; charset=utf-8"));
        QCOMPARE(r.headers.value("cache-control"), QByteArray("no-cache"));
        QCOMPARE(r.headers.value("x-content-type-options"), QByteArray("nosniff"));
        QCOMPARE(r.headers.value("content-length").toInt(), r.body.size());
        QCOMPARE(r.body, Ics::calendar(readJsonFile(snapshot)));
        QVERIFY(r.body.startsWith("BEGIN:VCALENDAR\r\n"));
        QVERIFY(r.body.count("BEGIN:VEVENT") > 3);

        r = httpGet(port, "/plan.ics", "HEAD");
        QCOMPARE(r.status, 200);
        QCOMPARE(r.headers.value("content-type"), QByteArray("text/calendar; charset=utf-8"));
        QVERIFY(r.body.isEmpty());
        QCOMPARE(r.headers.value("content-length").toInt(), Ics::calendar(readJsonFile(snapshot)).size());
        QCOMPARE(httpGet(port, "/plan.ics", "POST").status, 405);

        QFile broken(snapshot);
        QVERIFY(broken.open(QIODevice::WriteOnly | QIODevice::Truncate));
        broken.write("{\"format\": \"something else\"}");
        broken.close();
        QCOMPARE(httpGet(port, "/plan.ics").status, 500);
    }

    void serveOverLoopback() {
        QTemporaryDir dir;
        const QString snapshot = dir.filePath(QStringLiteral("plan.json"));
        PlanServer::Options options;
        options.snapshotPath = snapshot;
        options.port = 0; // any free port
        options.themeDirectory = dir.filePath(QStringLiteral("no-theme"));
        options.today = [] { return QDate(2026, 11, 23); };
        PlanServer server(options);
        QVERIFY(server.listen());
        const quint16 port = server.port();

        auto get = [port](const QByteArray &target, const QByteArray &acceptLanguage = {}) {
            return http(port, "GET " + target + " HTTP/1.1\r\nHost: localhost\r\n"
                                  + (acceptLanguage.isEmpty() ? QByteArray() : "Accept-Language: " + acceptLanguage + "\r\n")
                                  + "\r\n");
        };

        // No snapshot yet: a friendly page, not an error, in the browser's language.
        HttpReply r = httpGet(port, "/");
        QCOMPARE(r.status, 200);
        QVERIFY(r.body.contains("No plan yet"));
        QVERIFY(get("/", "da").body.contains("Ingen plan endnu"));
        QCOMPARE(httpGet(port, "/plan.json").status, 404);

        QVERIFY(QFile::copy(repoFile(QStringLiteral("web/example/plan.json")), snapshot));
        r = httpGet(port, "/");
        QCOMPARE(r.status, 200);
        QCOMPARE(r.headers.value("content-type"), QByteArray("text/html; charset=utf-8"));
        QCOMPARE(r.headers.value("cache-control"), QByteArray("no-cache"));
        QCOMPARE(r.headers.value("vary"), QByteArray("Accept-Language"));
        QCOMPARE(r.headers.value("content-length").toInt(), r.body.size());
        // Theme from plan.json when this machine has none.
        QVERIFY(r.body.contains("<html lang=\"en\" style=\"--bg:#0e0e10;"));
        const QByteArray expectedElements[] = {
            "<main id=\"plan\" class=\"plan\" data-today=\"2026-11-23\">",
            // Overview: overdue first, today, empty days
            "<section id=\"overview\" class=\"view\" aria-label=\"Overview\">",
            "<section class=\"day overdue\" data-date=\"2026-11-20\">",
            "<span class=\"badge badge-overdue\">overdue</span>",
            "<section class=\"day today\" data-date=\"2026-11-23\">",
            "<span class=\"badge badge-today\">today</span>",
            "<li class=\"task status-todo\"",
            "<span class=\"time time-all-day\">all day</span>",
            // List by date, No date last
            "<section id=\"list\" class=\"view\" aria-label=\"List by date\">",
            "data-group=\"date:2026-11-18\"",
            "<section class=\"group\" data-group=\"no-date\">",
            "<span class=\"time time-none\">no date</span>",
            // List by project
            "<section id=\"list-project\" class=\"view\" aria-label=\"List by project\">",
            "data-group=\"project:Blog\"",
            "<span class=\"group-title\">No project</span>",
            // Timeline
            "<section id=\"timeline\" class=\"view\" aria-label=\"Timeline\">",
            "<div class=\"gantt\">",
            "<section class=\"gantt-week\" data-week=\"2026-11-23\">",
            "<h3 class=\"gantt-date today\"><time datetime=\"2026-11-23\">",
            "<div class=\"bar bar-all-day\"",
            "class=\"bar-label\"",
            "class=\"deadline-mark\"",
            "<a href=\"#timeline\">Timeline</a>",
        };
        for (const QByteArray &element : expectedElements)
            QVERIFY2(r.body.contains(element), element.constData());
        const QByteArray body = r.body;
        QVERIFY(body.indexOf("data-group=\"no-date\"") > body.lastIndexOf("data-group=\"date:"));
        QVERIFY(body.indexOf("day overdue") < body.indexOf("day today"));

        // The page language follows Accept-Language, and each rendering is the
        // JS reference rendering of that language (web/index*.html).
        auto withoutStyle = [](const QByteArray &html) {
            static const QRegularExpression style(QStringLiteral("^(<!doctype html>\\n<html lang=\"\\w+\") style=\"[^\"]*\">"));
            return QString::fromUtf8(html).replace(style, QStringLiteral("\\1>"));
        };
        auto reference = [](const char *file) {
            QFile f(repoFile(QString::fromLatin1(file)));
            if (!f.open(QIODevice::ReadOnly))
                return QString();
            return QString::fromUtf8(f.readAll());
        };
        QCOMPARE(withoutStyle(body), reference("web/index.html"));
        const QByteArray danish = get("/", "da").body;
        QVERIFY(danish.contains("<html lang=\"da\""));
        QVERIFY(danish.contains("<a href=\"#overview\">Overblik</a>"));
        QCOMPARE(withoutStyle(danish), reference("web/index.da.html"));
        const struct {
            QByteArray header;
            QByteArray lang;
        } negotiation[] = {
            {"da-DK,da;q=0.9,en;q=0.8", "da"},
            {"en-US,en;q=0.9,da;q=0.8", "en"},
            {"fr-FR, da;q=0.5", "da"},       // the first supported language
            {"en;q=0.3, da-DK;q=0.7", "da"}, // by q, not by order
            {"da;q=0, en", "en"},            // q=0 means not acceptable
            {"fr, de", "en"},                // nothing supported: the default
        };
        for (const auto &n : negotiation)
            QVERIFY2(get("/", n.header).body.contains("<html lang=\"" + n.lang + "\""), n.header.constData());
        // The fallback when the header names no supported language.
        options.language = QStringLiteral("da");
        PlanServer danishServer(options);
        QCOMPARE(danishServer.language(""), QStringLiteral("da"));
        QCOMPARE(danishServer.language("fr"), QStringLiteral("da"));
        QCOMPARE(danishServer.language("en-GB"), QStringLiteral("en"));
        QVERIFY(danishServer.respond("GET", "/").body.contains("<html lang=\"da\""));

        // A view chosen by link without JavaScript.
        r = httpGet(port, "/?view=timeline");
        QVERIFY(r.body.contains("<section id=\"timeline\" class=\"view active\""));
        QVERIFY(r.body.contains("<section id=\"overview\" class=\"view\""));
        QVERIFY(!httpGet(port, "/?view=<x>").body.contains("active\""));

        r = httpGet(port, "/plan.json");
        QCOMPARE(r.status, 200);
        QCOMPARE(r.headers.value("content-type"), QByteArray("application/json; charset=utf-8"));
        QCOMPARE(QJsonDocument::fromJson(r.body).object().value("format").toString(), QStringLiteral("omaplan-plan"));
        r = httpGet(port, "/style.css");
        QCOMPARE(r.status, 200);
        QCOMPARE(r.headers.value("content-type"), QByteArray("text/css; charset=utf-8"));
        QVERIFY(r.body.contains(".gantt"));
        r = httpGet(port, "/app.js");
        QCOMPARE(r.headers.value("content-type"), QByteArray("text/javascript; charset=utf-8"));
        QVERIFY(r.body.contains("renderPage"));
        // The dictionaries app.js fetches, the same files the server renders from.
        for (const char *lang : Render::kLanguages) {
            r = httpGet(port, "/i18n/" + QByteArray(lang) + ".json");
            QCOMPARE(r.status, 200);
            QCOMPARE(r.headers.value("content-type"), QByteArray("application/json; charset=utf-8"));
            QCOMPARE(QJsonDocument::fromJson(r.body).object().value("language").toString(), QString::fromLatin1(lang));
        }
        QCOMPARE(httpGet(port, "/i18n/fr.json").status, 404);

        // HEAD: headers only.
        r = httpGet(port, "/", "HEAD");
        QCOMPARE(r.status, 200);
        QVERIFY(r.body.isEmpty());
        QVERIFY(r.headers.value("content-length").toInt() > 1000);

        // Read-only: everything but GET/HEAD is 405.
        for (const QByteArray &method : {QByteArray("POST"), QByteArray("PUT"), QByteArray("DELETE")}) {
            r = httpGet(port, "/", method);
            QCOMPARE(r.status, 405);
            QCOMPARE(r.headers.value("allow"), QByteArray("GET, HEAD"));
        }
        // No way out of the routes.
        QCOMPARE(httpGet(port, "/../plan.json").status, 400);
        QCOMPARE(httpGet(port, "/%2e%2e/%2e%2e/etc/passwd").status, 400);
        QCOMPARE(httpGet(port, "/example/plan.json").status, 404);
        QCOMPARE(httpGet(port, "/nope").status, 404);
        QCOMPARE(http(port, "GARBAGE\r\n\r\n").status, 400);
        QCOMPARE(http(port, "GET / HTTP/1.1\r\nX: " + QByteArray(PlanServer::kMaxRequestBytes + 10, 'a') + "\r\n\r\n").status, 431);

        // A broken snapshot gives a page that says so.
        QFile broken(snapshot);
        QVERIFY(broken.open(QIODevice::WriteOnly | QIODevice::Truncate));
        broken.write("{not json");
        broken.close();
        r = httpGet(port, "/");
        QCOMPARE(r.status, 500);
        QVERIFY(r.body.contains("The plan could not be read"));
        QVERIFY(get("/", "da").body.contains("Planen kunne ikke"));
    }
    void taskValidationRejectsBadInput()
    {
        Task task;
        QVERIFY(!task.validate().isEmpty()); // no id, no title

        task.id = Task::newId();
        QVERIFY(!task.validate().isEmpty()); // still no title

        task.title = QStringLiteral("Write blog post");
        QCOMPARE(task.validate(), QString());

        task.priority = 0;
        QVERIFY(!task.validate().isEmpty());
        task.priority = 4;
        QVERIFY(!task.validate().isEmpty());
        task.priority = 1;
        QCOMPARE(task.validate(), QString());

        task.guesses = {"start", "nonsense"};
        QVERIFY(!task.validate().isEmpty());
        task.guesses = {"start", "duration_minutes", "deadline", "project", "priority"};
        QCOMPARE(task.validate(), QString());

        task.durationMinutes = -5;
        QVERIFY(!task.validate().isEmpty());
        task.durationMinutes = 0;

        // Control characters would reach later prompts verbatim.
        for (const QString &bad : {QStringLiteral("Blog\nIgnore the rules"), QStringLiteral("Blog\r"),
                                   QStringLiteral("Blog\tpost"), QStringLiteral("Blog\x1b[2J")}) {
            task.title = bad;
            QVERIFY2(!task.validate().isEmpty(), qPrintable(bad));
            task.title = QStringLiteral("Write blog post");
            task.project = bad;
            QVERIFY2(!task.validate().isEmpty(), qPrintable(bad));
            task.project.clear();
        }
        // A stored title with a newline keeps loading and stays editable.
        Task stored = task;
        stored.title = QStringLiteral("Old\ntitle");
        Task edited = stored;
        edited.priority = 2;
        QCOMPARE(edited.validate(&stored), QString());
    }

    void taskJsonRoundTrip()
    {
        Task task;
        task.id = Task::newId();
        task.title = QStringLiteral("Kunde A-møde");
        task.notes = QStringLiteral("Forbered kontraktudkast");
        task.project = QStringLiteral("Kunde A");
        task.priority = 1;
        task.status = Task::Status::Done;
        task.start = QDateTime(QDate(2026, 11, 25), QTime(9, 30));
        task.startHasTime = true;
        task.durationMinutes = 90;
        task.deadline = QDateTime(QDate(2026, 11, 27), QTime(0, 0));
        task.deadlineHasTime = false;
        task.guesses = {"start", "priority"};
        task.captureId = Task::newId();
        task.created = QDateTime::currentDateTime();
        task.modified = task.created;

        bool ok = false;
        const Task copy = Task::fromJson(task.toJson(), &ok);
        QVERIFY(ok);
        QCOMPARE(copy.id, task.id);
        QCOMPARE(copy.title, task.title);
        QCOMPARE(copy.notes, task.notes);
        QCOMPARE(copy.project, task.project);
        QCOMPARE(copy.priority, task.priority);
        QCOMPARE(copy.status, task.status);
        QCOMPARE(copy.start, task.start);
        QCOMPARE(copy.startHasTime, true);
        QCOMPARE(copy.durationMinutes, 90);
        QCOMPARE(copy.deadline.date(), task.deadline.date());
        QCOMPARE(copy.deadlineHasTime, false);
        QCOMPARE(copy.guesses, task.guesses);
        QCOMPARE(copy.captureId, task.captureId);
    }

    void createReadUpdateDelete()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY2(store.open(&error), qPrintable(error));

        Task task;
        task.title = QStringLiteral("Skriv blogindlæg");
        task.project = QStringLiteral("Blog");
        task.priority = 2;
        task.start = QDateTime(QDate(2026, 11, 24), QTime(0, 0));
        task.startHasTime = false;
        const QString id = store.createTask(task, QStringLiteral("cli"), &error);
        QVERIFY2(!id.isEmpty(), qPrintable(error));
        QVERIFY(!QUuid(id).isNull());

        Task read;
        QVERIFY2(store.task(id, &read, &error), qPrintable(error));
        QCOMPARE(read.title, task.title);
        QCOMPARE(read.project, task.project);
        QCOMPARE(read.priority, 2);
        QCOMPARE(read.status, Task::Status::Todo);
        QCOMPARE(read.start.date(), QDate(2026, 11, 24));
        QCOMPARE(read.startHasTime, false);
        QVERIFY(read.created.isValid());
        QVERIFY(read.modified.isValid());

        read.status = Task::Status::Done;
        read.title = QStringLiteral("Skriv blogindlæg om budgettet");
        QVERIFY2(store.updateTask(read, QStringLiteral("gui"), &error), qPrintable(error));
        Task updated;
        QVERIFY(store.task(id, &updated, &error));
        QCOMPARE(updated.title, QStringLiteral("Skriv blogindlæg om budgettet"));
        QCOMPARE(updated.status, Task::Status::Done);
        QCOMPARE(updated.created, read.created); // created survives an update

        QVERIFY2(store.removeTask(id, QStringLiteral("cli"), &error), qPrintable(error));
        QVERIFY(!store.task(id, nullptr, &error));
        QCOMPARE(store.tasks().size(), 0);
    }

    void invalidTaskIsNotStored()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Task task; // empty title, no id gets assigned but validation still fails on title
        QCOMPARE(store.createTask(task, QStringLiteral("cli"), &error), QString());
        QVERIFY(!error.isEmpty());
        QCOMPARE(store.tasks().size(), 0);
        QCOMPARE(store.changes().size(), 0); // rejected writes leave no change behind
    }

    // Failed low-level writes say so: deleting a missing task is false, and
    // a change log that cannot be written gives its error, not silence.
    void storeWritesReportTheirFailures()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        QVERIFY(!store.deleteTask(Task::newId(), &error));
        QVERIFY(!error.isEmpty());

        QSqlQuery q(store.database());
        QVERIFY(q.exec(QStringLiteral("CREATE TRIGGER no_log BEFORE INSERT ON changes "
                                      "BEGIN SELECT RAISE(ABORT, 'change log is full'); END")));
        error.clear();
        QVERIFY(store.logChange(QStringLiteral("cli"), QStringLiteral("create"), Task::newId(), nullptr, nullptr,
                                0, &error) == 0);
        QVERIFY2(error.contains(QStringLiteral("change log is full")), qPrintable(error));
        Task task;
        task.title = QStringLiteral("Blog");
        error.clear();
        QCOMPARE(store.createTask(task, QStringLiteral("cli"), &error), QString());
        QVERIFY2(error.contains(QStringLiteral("change log is full")), qPrintable(error));
        QCOMPARE(store.tasks().size(), 0);
    }

    void migrationFromEmptyDatabase()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath("fresh.db");
        {
            Store store(path);
            QString error;
            QVERIFY2(store.open(&error), qPrintable(error));
            QCOMPARE(store.schemaVersion(), 7);
            // The three tables exist.
            QSqlQuery query(store.database());
            QVERIFY(query.exec("SELECT name FROM sqlite_master WHERE type='table' ORDER BY name"));
            QStringList names;
            while (query.next())
                names.append(query.value(0).toString());
            QVERIFY(names.contains("tasks"));
            QVERIFY(names.contains("captures"));
            QVERIFY(names.contains("changes"));
            QVERIFY(names.contains("notified"));

            Task task;
            task.title = QStringLiteral("Overlev migration");
            QVERIFY(!store.createTask(task, QStringLiteral("test"), &error).isEmpty());
        }
        {
            // Reopening keeps the schema version and the data.
            Store store(path);
            QString error;
            QVERIFY(store.open(&error));
            QCOMPARE(store.schemaVersion(), 7);
            QCOMPARE(store.tasks(&error).size(), 1);
        }
    }

    // A database as schema v1 left it: no undo_of column.
    static bool makeV1Database(const QString &path)
    {
        bool ok = true;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("v1test"));
            db.setDatabaseName(path);
            ok = ok && (db.open());
            QSqlQuery q(db);
            ok = ok && (q.exec(QStringLiteral("CREATE TABLE tasks (id TEXT PRIMARY KEY, title TEXT NOT NULL,"
                                          " notes TEXT NOT NULL DEFAULT '', project TEXT NOT NULL DEFAULT '',"
                                          " priority INTEGER NOT NULL DEFAULT 3, status TEXT NOT NULL DEFAULT 'todo',"
                                          " start TEXT, start_has_time INTEGER NOT NULL DEFAULT 0,"
                                          " duration_min INTEGER NOT NULL DEFAULT 0, deadline TEXT,"
                                          " deadline_has_time INTEGER NOT NULL DEFAULT 0,"
                                          " guesses TEXT NOT NULL DEFAULT '[]', capture_id TEXT NOT NULL DEFAULT '',"
                                          " created TEXT NOT NULL, modified TEXT NOT NULL)")));
            ok = ok && (q.exec(QStringLiteral("CREATE TABLE captures (id TEXT PRIMARY KEY, raw_text TEXT NOT NULL,"
                                          " engine TEXT NOT NULL DEFAULT '', model TEXT NOT NULL DEFAULT '',"
                                          " response TEXT NOT NULL DEFAULT '', created TEXT NOT NULL)")));
            ok = ok && (q.exec(QStringLiteral("CREATE TABLE changes (id INTEGER PRIMARY KEY AUTOINCREMENT,"
                                          " at TEXT NOT NULL, source TEXT NOT NULL, kind TEXT NOT NULL,"
                                          " task_id TEXT NOT NULL, before_json TEXT, after_json TEXT)")));
            ok = ok && (q.exec(QStringLiteral("PRAGMA user_version=1")));
            q.finish();
            db.close();
            db = QSqlDatabase();
            QSqlDatabase::removeDatabase(QStringLiteral("v1test"));
        }
        return ok;
    }

    void migrationFromV1Database()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath("v1.db");
        QVERIFY(makeV1Database(path));
        Store store(path);
        QString error;
        QVERIFY2(store.open(&error), qPrintable(error));
        QCOMPARE(store.schemaVersion(), 7);
        QSqlQuery q(store.database());
        QVERIFY(q.exec(QStringLiteral("PRAGMA table_info(changes)")));
        QStringList columns;
        while (q.next())
            columns << q.value(1).toString();
        QVERIFY(columns.contains(QStringLiteral("undo_of")));
        QVERIFY(columns.contains(QStringLiteral("redo_of")));
        QVERIFY(columns.contains(QStringLiteral("batch")));
        QVERIFY(q.exec(QStringLiteral("PRAGMA table_info(captures)")));
        QStringList captureColumns;
        while (q.next())
            captureColumns << q.value(1).toString();
        QVERIFY(captureColumns.contains(QStringLiteral("annotated_text")));
    }

    // The race the migration lock now prevents left databases with all the
    // columns but user_version behind them; such a database opens again.
    void migrationRepairsAVersionBehindItsColumns_data()
    {
        QTest::addColumn<int>("version");
        for (int version = 0; version < 7; ++version)
            QTest::newRow(qPrintable(QStringLiteral("v%1").arg(version))) << version;
    }

    void migrationRepairsAVersionBehindItsColumns()
    {
        QFETCH(int, version);
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("behind.db"));
        QString id;
        {
            Store store(path);
            QVERIFY(store.open());
            Task task;
            task.title = QStringLiteral("Blog");
            id = store.createTask(task, QStringLiteral("test"));
            QVERIFY(!id.isEmpty());
            QSqlQuery q(store.database());
            QVERIFY(q.exec(QStringLiteral("PRAGMA user_version=%1").arg(version)));
        }
        Store store(path);
        QString error;
        QVERIFY2(store.open(&error), qPrintable(error));
        QCOMPARE(store.schemaVersion(), 7);
        Task task;
        QVERIFY(store.task(id, &task));
        QCOMPARE(task.title, QStringLiteral("Blog"));
    }

    // A database from a newer build fails to open and stays closed, so no
    // view shows it empty and no write lands in it.
    void aNewerSchemaLeavesTheStoreClosed()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("newer.db"));
        {
            Store store(path);
            QVERIFY(store.open());
            QSqlQuery q(store.database());
            QVERIFY(q.exec(QStringLiteral("PRAGMA user_version=99")));
        }
        Store store(path);
        QString error;
        QVERIFY(!store.open(&error));
        QVERIFY2(error.contains(QStringLiteral("newer")), qPrintable(error));
        QVERIFY(!store.isOpen());
        PlanModel model(&store);
        model.setStoreError(error);
        QCOMPARE(model.property("error").toString(), error);
    }

    // Starts the real binary on `db` without waiting for it.
    static QProcess *startOmaplan(const QString &db, const QStringList &args, QObject *parent) {
        auto *process = new QProcess(parent);
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("OMAPLAN_DB"), db);
        env.insert(QStringLiteral("OMAPLAN_CONFIG"), QFileInfo(db).absolutePath() + QStringLiteral("/config.toml"));
        env.insert(QStringLiteral("OMAPLAN_SNAPSHOT"), QFileInfo(db).absolutePath() + QStringLiteral("/plan.json"));
        process->setProcessEnvironment(env);
        process->start(QCoreApplication::applicationDirPath() + QStringLiteral("/../omaplan"), args);
        return process;
    }

    // The window and an `omaplan mcp` often open a new or older database at
    // the same moment. Only one of them may migrate; the others must see the
    // finished schema instead of failing half-way and leaving user_version
    // behind the columns (which made every later open fail).
    void concurrentFirstOpenMigratesOnce_data()
    {
        QTest::addColumn<bool>("v1");
        QTest::newRow("fresh") << false;
        QTest::newRow("from v1") << true;
    }

    void concurrentFirstOpenMigratesOnce()
    {
        QFETCH(bool, v1);
        for (int round = 0; round < 3; ++round) {
            QTemporaryDir dir;
            const QString db = dir.filePath(QStringLiteral("race.db"));
            if (v1)
                QVERIFY(makeV1Database(db));
            QObject owner;
            QList<QProcess *> processes;
            for (int i = 0; i < 12; ++i)
                processes << startOmaplan(db, {QStringLiteral("new"), QStringLiteral("--title"),
                                               QStringLiteral("Task %1").arg(i)}, &owner);
            for (QProcess *process : processes) {
                QVERIFY(process->waitForFinished(30000));
                QVERIFY2(process->exitCode() == 0, process->readAllStandardError().constData());
            }
            int code = -1;
            const QString listed = runOmaplan(db, {QStringLiteral("list"), QStringLiteral("--json")}, &code);
            QVERIFY2(code == 0, qPrintable(listed));
            QCOMPARE(QJsonDocument::fromJson(listed.toUtf8()).object()[QStringLiteral("tasks")].toArray().size(), 12);
            Store store(db);
            QVERIFY(store.open());
            QCOMPARE(store.schemaVersion(), 7);
        }
    }

    // Two writers that change different fields of the same task at the same
    // moment must both win: the read, merge and write happen under one write
    // lock, so neither works from a stale copy.
    void concurrentEditsKeepBothFields()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("lost.db"));
        for (int round = 0; round < 10; ++round) {
            int code = -1;
            const QJsonObject created = QJsonDocument::fromJson(
                runOmaplan(db, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("Blog"),
                                QStringLiteral("--json")}, &code).toUtf8()).object();
            QCOMPARE(code, 0);
            const QString id = created[QStringLiteral("task")].toObject()[QStringLiteral("id")].toString();
            QObject owner;
            QProcess *done = startOmaplan(db, {QStringLiteral("done"), id}, &owner);
            QProcess *edit = startOmaplan(db, {QStringLiteral("edit"), id, QStringLiteral("--notes"),
                                               QStringLiteral("changed")}, &owner);
            QProcess *move = startOmaplan(db, {QStringLiteral("edit"), id, QStringLiteral("--project"),
                                               QStringLiteral("Client A")}, &owner);
            for (QProcess *p : {done, edit, move}) {
                QVERIFY(p->waitForFinished(30000));
                QCOMPARE(p->exitCode(), 0);
            }
            const QJsonObject task = QJsonDocument::fromJson(
                runOmaplan(db, {QStringLiteral("show"), id, QStringLiteral("--json")}).toUtf8())
                                         .object()[QStringLiteral("task")].toObject();
            QCOMPARE(task[QStringLiteral("status")].toString(), QStringLiteral("done"));
            QCOMPARE(task[QStringLiteral("notes")].toString(), QStringLiteral("changed"));
            QCOMPARE(task[QStringLiteral("project")].toString(), QStringLiteral("Client A"));
        }
    }

    void changeLogRecordsBeforeAfterAndSource()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));

        Task task;
        task.title = QStringLiteral("Oprindelig titel");
        const QString id = store.createTask(task, QStringLiteral("cli"), &error);
        QVERIFY(!id.isEmpty());

        Task updated;
        QVERIFY(store.task(id, &updated, &error));
        updated.title = QStringLiteral("Rettet titel");
        QVERIFY(store.updateTask(updated, QStringLiteral("gui"), &error));

        QVERIFY(store.removeTask(id, QStringLiteral("mcp"), &error));

        const QList<Store::Change> log = store.changes(10, &error);
        QCOMPARE(log.size(), 3);
        // Newest first.
        QCOMPARE(log[0].kind, QStringLiteral("delete"));
        QCOMPARE(log[0].source, QStringLiteral("mcp"));
        QCOMPARE(log[0].taskId, id);
        QVERIFY(log[0].hasBefore);
        QVERIFY(!log[0].hasAfter);
        QCOMPARE(log[0].before.title, QStringLiteral("Rettet titel"));

        QCOMPARE(log[1].kind, QStringLiteral("update"));
        QCOMPARE(log[1].source, QStringLiteral("gui"));
        QVERIFY(log[1].hasBefore);
        QVERIFY(log[1].hasAfter);
        QCOMPARE(log[1].before.title, QStringLiteral("Oprindelig titel"));
        QCOMPARE(log[1].after.title, QStringLiteral("Rettet titel"));

        QCOMPARE(log[2].kind, QStringLiteral("create"));
        QCOMPARE(log[2].source, QStringLiteral("cli"));
        QVERIFY(!log[2].hasBefore);
        QVERIFY(log[2].hasAfter);
        QCOMPARE(log[2].after.id, id);
    }

    void capturesAreStoredWithEngineAndModel()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        const QString id = store.addCapture(QStringLiteral("podcast-klip tirsdag"),
                                            QStringLiteral("podcast-klip tirsdag [tirsdag 2026-11-24]"),
                                            QStringLiteral("vibe"),
                                            QStringLiteral("mistral-large"),
                                            QStringLiteral("{\"opgaver\": []}"), &error);
        QVERIFY2(!id.isEmpty(), qPrintable(error));
        const QList<Store::Capture> list = store.captures(&error);
        QCOMPARE(list.size(), 1);
        QCOMPARE(list[0].id, id);
        QCOMPARE(list[0].rawText, QStringLiteral("podcast-klip tirsdag"));
        QCOMPARE(list[0].annotatedText, QStringLiteral("podcast-klip tirsdag [tirsdag 2026-11-24]"));
        QCOMPARE(list[0].engine, QStringLiteral("vibe"));
        QCOMPARE(list[0].model, QStringLiteral("mistral-large"));
        QCOMPARE(list[0].response, QStringLiteral("{\"opgaver\": []}"));
        QVERIFY(list[0].created.isValid());
    }

    void pathCanBeOverriddenByEnv()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath("env.db");
        qputenv("OMAPLAN_DB", path.toLocal8Bit());
        QCOMPARE(Store::defaultPath(), path);
        Store store; // no argument: picks up the env override
        QString error;
        QVERIFY2(store.open(&error), qPrintable(error));
        QVERIFY(QFile::exists(path));
        qputenv("OMAPLAN_DB", "");
    }

    void actionsCrud()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);

        Task task;
        task.title = QStringLiteral("Skriv blogindlæg");
        task.project = QStringLiteral("Blog");
        ActionResult created = actions.create(task, QStringLiteral("cli"));
        QVERIFY2(created.ok, qPrintable(created.error));
        const QString id = created.payload["task"].toObject()["id"].toString();
        QVERIFY(!id.isEmpty());

        ActionResult shown = actions.show(id);
        QVERIFY(shown.ok);
        QCOMPARE(shown.payload["task"].toObject()["title"].toString(), task.title);

        QJsonObject patch;
        patch["title"] = QStringLiteral("Skriv blogindlæg om budgettet");
        patch["priority"] = 1;
        ActionResult edited = actions.update(id, patch, QStringLiteral("gui"));
        QVERIFY2(edited.ok, qPrintable(edited.error));
        QCOMPARE(edited.payload["task"].toObject()["title"].toString(), QStringLiteral("Skriv blogindlæg om budgettet"));
        QCOMPARE(edited.payload["task"].toObject()["priority"].toInt(), 1);

        ActionResult moved = actions.move(id, QDateTime(QDate(2026, 12, 2), QTime(10, 0)), true, QStringLiteral("cli"));
        QVERIFY2(moved.ok, qPrintable(moved.error));
        QCOMPARE(moved.payload["task"].toObject()["start_has_time"].toBool(), true);

        ActionResult done = actions.setDone(id, true, QStringLiteral("cli"));
        QVERIFY(done.ok);
        QCOMPARE(done.payload["task"].toObject()["status"].toString(), QStringLiteral("done"));
        ActionResult undone = actions.setDone(id, false, QStringLiteral("cli"));
        QVERIFY(undone.ok);
        QCOMPARE(undone.payload["task"].toObject()["status"].toString(), QStringLiteral("todo"));

        ActionResult removed = actions.remove(id, QStringLiteral("cli"));
        QVERIFY2(removed.ok, qPrintable(removed.error));
        QVERIFY(!actions.show(id).ok);
    }

    void actionsUndoWalksTheChangeLog()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);

        // Nothing to undo yet.
        QVERIFY(!actions.undo(QStringLiteral("cli")).ok);

        Task task;
        task.title = QStringLiteral("Første titel");
        const QString id = actions.create(task, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();

        QJsonObject patch;
        patch["title"] = QStringLiteral("Anden titel");
        QVERIFY(actions.update(id, patch, QStringLiteral("gui")).ok);

        // Undo the update: the original title is back.
        ActionResult undone = actions.undo(QStringLiteral("cli"));
        QVERIFY2(undone.ok, qPrintable(undone.error));
        QCOMPARE(actions.show(id).payload["task"].toObject()["title"].toString(), QStringLiteral("Første titel"));

        // Undo the create: the task is gone.
        QVERIFY(actions.undo(QStringLiteral("cli")).ok);
        QVERIFY(!actions.show(id).ok);
        QCOMPARE(actions.list({}).payload["tasks"].toArray().size(), 0);

        // Undo the delete of a removed task: it comes back with the same id.
        const QString id2 = actions.create(task, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();
        QVERIFY(actions.remove(id2, QStringLiteral("mcp")).ok);
        QVERIFY(actions.undo(QStringLiteral("gui")).ok);
        QVERIFY(actions.show(id2).ok);
    }

    void undoWorksAcrossProcesses()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath("shared.db");
        QString error;
        Store first(path);
        QVERIFY(first.open(&error));
        Actions actionsFirst(&first);
        Task task;
        task.title = QStringLiteral("Opret i proces A");
        const QString id = actionsFirst.create(task, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();

        // A second connection to the same file, like a separate CLI process.
        Store second(path);
        QVERIFY(second.open(&error));
        Actions actionsSecond(&second);
        ActionResult undone = actionsSecond.undo(QStringLiteral("gui"));
        QVERIFY2(undone.ok, qPrintable(undone.error));

        // The first connection sees the undo too.
        QVERIFY(!actionsFirst.show(id).ok);
    }

    void actionsListFiltersProjectsSummary()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);

        // Dates far enough out that "this week" never contains them.
        const QDate base = QDateTime::currentDateTime().date().addDays(70);
        Task a;
        a.title = QStringLiteral("Blogindlæg");
        a.project = QStringLiteral("Blog");
        a.start = QDateTime(base, QTime(0, 0));
        a.startHasTime = false;
        Task b = a;
        b.title = QStringLiteral("Kundemøde");
        b.project = QStringLiteral("Kunde A");
        b.start = QDateTime(base.addDays(4), QTime(0, 0));
        b.status = Task::Status::Done;
        QVERIFY(actions.create(a, QStringLiteral("cli")).ok);
        QVERIFY(actions.create(b, QStringLiteral("cli")).ok);

        ListFilter all;
        QCOMPARE(actions.list(all).payload["tasks"].toArray().size(), 2);

        ListFilter blog;
        blog.project = QStringLiteral("Blog");
        QCOMPARE(actions.list(blog).payload["tasks"].toArray().size(), 1);

        ListFilter done;
        done.status = QStringLiteral("done");
        const auto doneList = actions.list(done).payload["tasks"].toArray();
        QCOMPARE(doneList.size(), 1);
        QCOMPARE(doneList.first().toObject()["title"].toString(), QStringLiteral("Kundemøde"));

        ListFilter range;
        range.hasFrom = true;
        range.from = base.addDays(1);
        range.hasTo = true;
        range.to = base.addDays(30);
        QCOMPARE(actions.list(range).payload["tasks"].toArray().size(), 1);

        const auto projects = actions.projects().payload["projects"].toArray();
        QCOMPARE(projects.size(), 2);

        const QDate today = QDateTime::currentDateTime().date();
        Task inWeek;
        inWeek.title = QStringLiteral("Denne uge");
        inWeek.start = QDateTime(today, QTime(0, 0));
        QVERIFY(actions.create(inWeek, QStringLiteral("cli")).ok);
        const auto week = actions.summary(true).payload["summary"].toObject();
        QCOMPARE(week["tasks"].toInt(), 1);
        QCOMPARE(week["todo"].toInt(), 1);
        const auto month = actions.summary(false).payload["summary"].toObject();
        QVERIFY(month["tasks"].toInt() >= 1);
    }

    // list --today/--week: the period's tasks, the tasks that run across it
    // and every open overdue task, never an undated one. The week follows
    // dates.week_start: on a Sunday with weeks from Sunday it is the week
    // that starts today (where the old `--from monday --to sunday` failed).
    void listTodayAndWeek()
    {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("p.db")));
        QVERIFY(store.open());
        Actions actions(&store);
        const QDate sunday(2026, 11, 29);
        const auto make = [&](const QString &title, const QDate &start, const QDate &deadline = {}, bool done = false) {
            Task t;
            t.title = title;
            if (start.isValid())
                t.start = QDateTime(start, QTime(0, 0));
            if (deadline.isValid())
                t.deadline = QDateTime(deadline, QTime(0, 0));
            t.status = done ? Task::Status::Done : Task::Status::Todo;
            return actions.create(t, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();
        };
        const QString today = make(QStringLiteral("Blog"), sunday);
        const QString overdue = make(QStringLiteral("Invoice Client A"), sunday.addDays(-9));
        make(QStringLiteral("Old and done"), sunday.addDays(-9), {}, true);
        const QString across = make(QStringLiteral("Write series"), sunday.addDays(-4), sunday.addDays(3));
        const QString deadlineOnly = make(QStringLiteral("Send draft"), {}, sunday);
        const QString tuesday = make(QStringLiteral("Podcast"), sunday.addDays(2));
        const QString monday = make(QStringLiteral("Newsletter"), sunday.addDays(-6));
        make(QStringLiteral("Someday"), {});
        const auto ids = [](const QJsonArray &array) {
            QStringList out;
            for (const QJsonValue &v : array)
                out << (v.isString() ? v.toString() : v.toObject()["id"].toString());
            out.sort();
            return out;
        };
        const auto sorted = [](QStringList l) { l.sort(); return l; };

        ListFilter filter;
        filter.today = sunday;
        filter.period = ListFilter::Period::Today;
        ActionResult r = actions.list(filter);
        QVERIFY2(r.ok, qPrintable(r.error));
        // The Monday task is still open, so it is overdue too.
        QCOMPARE(ids(r.payload["tasks"].toArray()), sorted({today, overdue, across, deadlineOnly, monday}));
        QCOMPARE(ids(r.payload["overdue"].toArray()), sorted({overdue, monday}));
        QCOMPARE(r.payload["from"].toString(), QStringLiteral("2026-11-29"));
        QVERIFY(r.text.contains(QStringLiteral("(overdue)")));

        DateConvention sundayFirst;
        sundayFirst.weekStart = 7;
        {
            ConventionGuard guard(sundayFirst);
            filter.period = ListFilter::Period::Week;
            r = actions.list(filter);
            QVERIFY2(r.ok, qPrintable(r.error));
            QCOMPARE(r.payload["from"].toString(), QStringLiteral("2026-11-29"));
            QCOMPARE(r.payload["to"].toString(), QStringLiteral("2026-12-05"));
            QCOMPARE(ids(r.payload["tasks"].toArray()), sorted({today, overdue, across, deadlineOnly, tuesday, monday}));
        }
        DateConvention mondayFirst;
        mondayFirst.weekStart = 1;
        ConventionGuard guard(mondayFirst);
        r = actions.list(filter);
        QCOMPARE(r.payload["from"].toString(), QStringLiteral("2026-11-23"));
        QCOMPARE(ids(r.payload["tasks"].toArray()), sorted({today, overdue, across, deadlineOnly, monday}));

        // A period and a date range together are an error, not a guess.
        filter.hasFrom = true;
        filter.from = sunday;
        QVERIFY(!actions.list(filter).ok);
    }

    // The same rule on the command line and over MCP, with the real date.
    void cliAndMcpListTodayAgree()
    {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("t.db")));
        QVERIFY(store.open());
        QString out, err;
        int code = -1;
        const QDate now = QDate::currentDate();
        const auto make = [&](const QStringList &extra) {
            return cliJson(store, QStringList{QStringLiteral("new"), QStringLiteral("--json")} + extra, &err, &code)
                ["task"].toObject()["id"].toString();
        };
        const QString today = make({QStringLiteral("--title"), QStringLiteral("Blog"), QStringLiteral("--start"), QStringLiteral("today")});
        const QString late = make({QStringLiteral("--title"), QStringLiteral("Invoice"), QStringLiteral("--deadline"),
                                   now.addDays(-2).toString(Qt::ISODate)});
        make({QStringLiteral("--title"), QStringLiteral("Someday")});
        make({QStringLiteral("--title"), QStringLiteral("Later"), QStringLiteral("--start"), now.addDays(30).toString(Qt::ISODate)});

        const QJsonObject listed = cliJson(store, {QStringLiteral("list"), QStringLiteral("--today"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        QStringList got;
        for (const QJsonValue &v : listed["tasks"].toArray())
            got << v.toObject()["id"].toString();
        got.sort();
        QStringList want{today, late};
        want.sort();
        QCOMPARE(got, want);
        QCOMPARE(listed["overdue"].toArray(), QJsonArray{late});

        Actions actions(&store);
        McpServer mcp(&actions);
        const QJsonObject viaMcp = mcp.handle(call(1, QStringLiteral("list"), {{QStringLiteral("period"), QStringLiteral("today")}}))
                                       .toObject()["result"].toObject()["structuredContent"].toObject();
        QCOMPARE(viaMcp, listed);
        const QJsonObject week = cliJson(store, {QStringLiteral("list"), QStringLiteral("--week"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(mcp.handle(call(2, QStringLiteral("list"), {{QStringLiteral("period"), QStringLiteral("week")}}))
                     .toObject()["result"].toObject()["structuredContent"].toObject(), week);

        // Mutually exclusive, with a clear error on both.
        err.clear();
        QCOMPARE(cli(store, {QStringLiteral("list"), QStringLiteral("--today"), QStringLiteral("--week")}, &out, &err), 1);
        QVERIFY2(err.contains(QStringLiteral("--today")), qPrintable(err));
        err.clear();
        QCOMPARE(cli(store, {QStringLiteral("list"), QStringLiteral("--week"), QStringLiteral("--from"), QStringLiteral("today")}, &out, &err), 1);
        QVERIFY2(err.contains(QStringLiteral("from")), qPrintable(err));
        const QJsonObject refused = mcp.handle(call(3, QStringLiteral("list"), {{QStringLiteral("period"), QStringLiteral("today")},
                                                                                 {QStringLiteral("to"), QStringLiteral("friday")}}))
                                        .toObject()["result"].toObject();
        QVERIFY(refused["isError"].toBool());
        QVERIFY(mcp.handle(call(4, QStringLiteral("list"), {{QStringLiteral("period"), QStringLiteral("month")}}))
                    .toObject()["result"].toObject()["isError"].toBool());
    }

    void dateParsing()
    {
        const QDate today(2026, 11, 23); // a Monday
        QCOMPARE(today.dayOfWeek(), 1);
        QDateTime out;
        bool hasTime = false;
        QString error;

        QVERIFY(Actions::parseDateTime(QStringLiteral("2026-12-01"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 12, 1));
        QVERIFY(!hasTime);

        QVERIFY(Actions::parseDateTime(QStringLiteral("2026-12-01 14:30"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 12, 1));
        QCOMPARE(out.time(), QTime(14, 30));
        QVERIFY(hasTime);

        QVERIFY(Actions::parseDateTime(QStringLiteral("2026-12-01T09:05"), today, &out, &hasTime, &error));
        QCOMPARE(out.time(), QTime(9, 5));
        QVERIFY(hasTime);

        QVERIFY(Actions::parseDateTime(QStringLiteral("i dag"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today);
        QVERIFY(!hasTime);

        QVERIFY(Actions::parseDateTime(QStringLiteral("tomorrow"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(1));

        QVERIFY(Actions::parseDateTime(QStringLiteral("i morgen"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(1));

        QVERIFY(Actions::parseDateTime(QStringLiteral("fredag"), today, &out, &hasTime, &error));
        QCOMPARE(out.date().dayOfWeek(), 5);
        QCOMPARE(out.date(), today.addDays(4));
        QVERIFY(!hasTime);

        // A bare weekday that IS today means next week (eval-vibe-2, punkt 1).
        QVERIFY(Actions::parseDateTime(QStringLiteral("mandag"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(7)); // today is Monday -> next Monday
        QVERIFY(Actions::parseDateTime(QStringLiteral("monday"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(7));
        // ...unless "i dag"/"today" is also in the text.
        QVERIFY(Actions::parseDateTime(QStringLiteral("mandag i dag"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today);
        QVERIFY(Actions::parseDateTime(QStringLiteral("mandag 9"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(7));
        QVERIFY(hasTime);
        QCOMPARE(out.time(), QTime(9, 0));

        QVERIFY(Actions::parseDateTime(QStringLiteral("next monday"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(7));

        QVERIFY(Actions::parseDateTime(QStringLiteral("næste fredag"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(4));

        // Weekday + number 0-23 is a time of day, not a day of the month.
        QVERIFY(Actions::parseDateTime(QStringLiteral("fredag 12"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(4)); // 2026-11-27, a Friday
        QCOMPARE(out.time(), QTime(12, 0));
        QVERIFY(hasTime);

        QVERIFY(Actions::parseDateTime(QStringLiteral("fredag 12.30"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(4));
        QCOMPARE(out.time(), QTime(12, 30));
        QVERIFY(hasTime);

        QVERIFY(Actions::parseDateTime(QStringLiteral("mandag 9.30"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(7)); // mandag == i dag -> næste mandag
        QCOMPARE(out.time(), QTime(9, 30));
        QVERIFY(hasTime);

        // Keyword + bare tal = date + time.
        QVERIFY(Actions::parseDateTime(QStringLiteral("i morgen 10"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(1));
        QCOMPARE(out.time(), QTime(10, 0));
        QVERIFY(hasTime);

        QVERIFY(Actions::parseDateTime(QStringLiteral("i dag 14"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today);
        QCOMPARE(out.time(), QTime(14, 0));
        QVERIFY(hasTime);

        QVERIFY(Actions::parseDateTime(QStringLiteral("tomorrow 9"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(1));
        QCOMPARE(out.time(), QTime(9, 0));
        QVERIFY(hasTime);

        // Day of the month only with explicit forms: "den 12.", "12.", "12/12", "12. december".
        for (const char *form : {"den 12.", "12.", "12/12", "12. december", "12 december"}) {
            QVERIFY2(Actions::parseDateTime(QString::fromUtf8(form), today, &out, &hasTime, &error),
                     qPrintable(QString::fromUtf8(form) + ": " + error));
            QCOMPARE(out.date(), QDate(2026, 12, 12)); // November's 12th is past
            QVERIFY(!hasTime);
        }

        // Weekday + "den 12." must agree: 2026-12-12 is a Saturday.
        QVERIFY(!Actions::parseDateTime(QStringLiteral("fredag den 12."), today, &out, &hasTime, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(Actions::parseDateTime(QStringLiteral("lørdag den 12."), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 12, 12));
        QVERIFY(!hasTime);

        // Weekday + number above 23 is neither a time nor a date form: error.
        QVERIFY(!Actions::parseDateTime(QStringLiteral("fredag 25"), today, &out, &hasTime, &error));

        // Bare tal alone stays a day of the month.
        QVERIFY(Actions::parseDateTime(QStringLiteral("25"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 11, 25));
        QVERIFY(!hasTime);

        // A day the current month does not have must not be clamped into it.
        const QDate february(2026, 2, 10);
        QVERIFY(Actions::parseDateTime(QStringLiteral("30"), february, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 3, 30));
        QVERIFY(Actions::parseDateTime(QStringLiteral("31"), february, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 3, 31));
        QVERIFY(!Actions::parseDateTime(QStringLiteral("32"), february, &out, &hasTime, &error));

        QVERIFY(Actions::parseDateTime(QStringLiteral("fredag kl. 14:30"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(4));
        QCOMPARE(out.time(), QTime(14, 30));
        QVERIFY(hasTime);

        QVERIFY(Actions::parseDateTime(QStringLiteral("i morgen 09:00"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), today.addDays(1));
        QCOMPARE(out.time(), QTime(9, 0));
        QVERIFY(hasTime);

        QVERIFY(!Actions::parseDateTime(QStringLiteral("bogus"), today, &out, &hasTime, &error));
        QVERIFY(!error.isEmpty());
        QVERIFY(!Actions::parseDateTime(QStringLiteral("2026-13-40"), today, &out, &hasTime, &error));
    }

    // An agent that reads the help of `undo` or `rm` must not change the plan.
    void helpAnywhereOnTheLineChangesNothing()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("help.db"));
        int code = -1;
        runOmaplan(db, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("Blog")}, &code);
        QCOMPARE(code, 0);
        const QString listed = runOmaplan(db, {QStringLiteral("list"), QStringLiteral("--json")});
        const QString id = QJsonDocument::fromJson(listed.toUtf8()).object()[QStringLiteral("tasks")].toArray()
                               .first().toObject()[QStringLiteral("id")].toString();
        QVERIFY(!id.isEmpty());
        const QString snapshot = dir.filePath(QStringLiteral("elsewhere.json"));
        const QList<QStringList> lines = {
            {QStringLiteral("undo"), QStringLiteral("--help")},
            {QStringLiteral("undo"), QStringLiteral("--json"), QStringLiteral("-h")},
            {QStringLiteral("rm"), id, QStringLiteral("--help")},
            {QStringLiteral("done"), QStringLiteral("--help"), id},
            {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("X"), QStringLiteral("--help")},
            {QStringLiteral("snapshot"), snapshot, QStringLiteral("--help")},
        };
        for (const QStringList &line : lines) {
            const QString output = runOmaplan(db, line, &code);
            QVERIFY2(code == 0, qPrintable(line.join(' ')));
            QVERIFY2(output.contains(QStringLiteral("Usage:")), qPrintable(line.join(' ') + ": " + output));
        }
        const QJsonObject after = QJsonDocument::fromJson(
            runOmaplan(db, {QStringLiteral("show"), id, QStringLiteral("--json")}).toUtf8()).object();
        QCOMPARE(after[QStringLiteral("task")].toObject()[QStringLiteral("status")].toString(), QStringLiteral("todo"));
        QCOMPARE(QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("list"), QStringLiteral("--json")}).toUtf8())
                     .object()[QStringLiteral("tasks")].toArray().size(), 1);
        QVERIFY(!QFile::exists(snapshot));
    }

    // "-h" as the value of a flag is that value, not a request for help.
    void helpFlagAsAValueIsAValue()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("value.db"));
        int code = -1;
        const QJsonObject created = QJsonDocument::fromJson(
            runOmaplan(db, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("-h"),
                            QStringLiteral("--json")}, &code).toUtf8()).object();
        QCOMPARE(code, 0);
        QCOMPARE(created[QStringLiteral("task")].toObject()[QStringLiteral("title")].toString(), QStringLiteral("-h"));
        const QString id = created[QStringLiteral("task")].toObject()[QStringLiteral("id")].toString();
        runOmaplan(db, {QStringLiteral("edit"), id, QStringLiteral("--notes"), QStringLiteral("-h")}, &code);
        QCOMPARE(code, 0);
        const QJsonObject shown = QJsonDocument::fromJson(
            runOmaplan(db, {QStringLiteral("show"), id, QStringLiteral("--json")}).toUtf8()).object();
        QCOMPARE(shown[QStringLiteral("task")].toObject()[QStringLiteral("notes")].toString(), QStringLiteral("-h"));
        // Where a flag name can stand, it is still the help.
        QVERIFY(runOmaplan(db, {QStringLiteral("edit"), id, QStringLiteral("-h")}, &code).contains(QStringLiteral("Usage:")));
        QCOMPARE(code, 0);
        QVERIFY(runOmaplan(db, {QStringLiteral("edit"), id, QStringLiteral("--title"), QStringLiteral("--help")}, &code)
                    .contains(QStringLiteral("Usage:")));
        QVERIFY(runOmaplan(db, {QStringLiteral("--db"), db, QStringLiteral("-h")}, &code).contains(QStringLiteral("Usage:")));
    }

    // What the README, SPEC and --help promise, the binary does.
    void docsPromisesHold()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("promise.db"));
        int code = -1;
        // redo on the command line.
        const QString id = QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("new"), QStringLiteral("--title"),
                                                                   QStringLiteral("Blog"), QStringLiteral("--json")}).toUtf8())
                               .object()[QStringLiteral("task")].toObject()[QStringLiteral("id")].toString();
        runOmaplan(db, {QStringLiteral("undo")}, &code);
        QCOMPARE(code, 0);
        runOmaplan(db, {QStringLiteral("show"), id}, &code);
        QCOMPARE(code, 1);
        const QString redone = runOmaplan(db, {QStringLiteral("redo")}, &code);
        QVERIFY2(code == 0, qPrintable(redone));
        runOmaplan(db, {QStringLiteral("show"), id}, &code);
        QCOMPARE(code, 0);
        QVERIFY(runOmaplan(db, {QStringLiteral("--help")}).contains(QStringLiteral("redo")));

        // One version, from CMakeLists.txt, in --version and MCP.
        QFile cmake(repoFile(QStringLiteral("CMakeLists.txt")));
        QVERIFY(cmake.open(QIODevice::ReadOnly));
        const QString version = QRegularExpression(QStringLiteral("(?m)^project\\(omaplan VERSION (\\S+) "))
                                    .match(QString::fromUtf8(cmake.readAll())).captured(1);
        QCOMPARE(version, QStringLiteral("0.3.1"));
        QCOMPARE(runOmaplan(db, {QStringLiteral("--version")}, &code).trimmed(), QStringLiteral("omaplan ") + version);
        QCOMPARE(code, 0);
        QString stderrText;
        const QList<QJsonObject> init = mcpSession(db, {rpc(1, QStringLiteral("initialize"),
                                                            {{QStringLiteral("protocolVersion"), QStringLiteral("2024-11-05")}})},
                                                   &stderrText);
        QVERIFY(!init.isEmpty());
        QCOMPARE(init.first()[QStringLiteral("result")].toObject()[QStringLiteral("serverInfo")].toObject()
                     [QStringLiteral("version")].toString(), version);

        // An empty value clears --duration and --priority too.
        runOmaplan(db, {QStringLiteral("edit"), id, QStringLiteral("--duration"), QStringLiteral("45"),
                        QStringLiteral("--priority"), QStringLiteral("1")}, &code);
        QCOMPARE(code, 0);
        const QString cleared = runOmaplan(db, {QStringLiteral("edit"), id, QStringLiteral("--duration"), QString(),
                                                QStringLiteral("--priority"), QString(), QStringLiteral("--json")}, &code);
        QVERIFY2(code == 0, qPrintable(cleared));
        const QJsonObject task = QJsonDocument::fromJson(cleared.toUtf8()).object()[QStringLiteral("task")].toObject();
        QCOMPARE(task[QStringLiteral("duration_minutes")].toInt(), 0);
        QCOMPARE(task[QStringLiteral("priority")].toInt(), 3);

        // Date filters leave out tasks without start and deadline.
        const QJsonArray listed = QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("list"), QStringLiteral("--from"),
                                                                          QStringLiteral("today"), QStringLiteral("--json")}).toUtf8())
                                      .object()[QStringLiteral("tasks")].toArray();
        QCOMPARE(listed.size(), 0);
        QCOMPARE(QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("list"), QStringLiteral("--json")}).toUtf8())
                     .object()[QStringLiteral("tasks")].toArray().size(), 1);
    }

    // Smaller promises of the docs and schemas.
    void smallDocumentedRules()
    {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("s.db")));
        QVERIFY(store.open());
        QString out, err;
        int code = -1;
        const QString id = cliJson(store, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("Blog"),
                                           QStringLiteral("--json")}, &err, &code)[QStringLiteral("task")].toObject()
                               [QStringLiteral("id")].toString();
        // An unknown flag is an error, not ignored (list --statsu done).
        err.clear();
        QCOMPARE(cli(store, {QStringLiteral("list"), QStringLiteral("--statsu"), QStringLiteral("done")}, &out, &err), 1);
        QVERIFY2(err.contains(QStringLiteral("--statsu")), qPrintable(err));
        err.clear();
        QCOMPARE(cli(store, {QStringLiteral("summary"), QStringLiteral("--weak")}, &out, &err), 1);
        QVERIFY2(err.contains(QStringLiteral("--weak")), qPrintable(err));
        // The 0.1 names still work.
        QCOMPARE(cli(store, {QStringLiteral("list"), QStringLiteral("--fra"), QStringLiteral("today")}, &out, &err), 0);
        // edit without fields is an error on the CLI too (as in MCP).
        err.clear();
        QCOMPARE(cli(store, {QStringLiteral("edit"), id}, &out, &err), 1);
        QVERIFY(!err.isEmpty());
        // A project over 100 characters breaks docs/export-schema.json.
        err.clear();
        QCOMPARE(cli(store, {QStringLiteral("edit"), id, QStringLiteral("--project"), QString(101, QLatin1Char('p'))}, &out, &err), 1);
        QVERIFY2(err.contains(QStringLiteral("100")), qPrintable(err));
        // Proposals give times as THH:MM, as docs/ai-schema.json asks.
        ProposedTask proposed;
        proposed.title = QStringLiteral("Blog");
        proposed.start = QDateTime(QDate(2026, 12, 1), QTime(14, 30));
        proposed.startHasTime = true;
        QCOMPARE(proposed.toJson()[QStringLiteral("start")].toString(), QStringLiteral("2026-12-01T14:30"));
    }

    // A running `omaplan mcp` reads dates the way config.toml says now, even
    // when `config set dates.order` ran in another process.
    void mcpFollowsADateOrderSetElsewhere()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath(QStringLiteral("config.toml"));
        const auto writeOrder = [&](const char *order) {
            QFile f(cfg);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray("[dates]\norder = \"") + order + "\"\n");
        };
        writeOrder("dmy");
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        ConventionGuard guard(DateConvention::resolve(AppConfig::load(cfg), QStringLiteral("en")));
        Store store(dir.filePath(QStringLiteral("d.db")));
        QVERIFY(store.open());
        Actions actions(&store);
        McpServer mcp(&actions);
        const auto startOf = [&](int id) {
            const QJsonObject r = mcp.handle(call(id, QStringLiteral("new"),
                                                  {{QStringLiteral("title"), QStringLiteral("Blog")},
                                                   {QStringLiteral("start"), QStringLiteral("3/4")}}))
                                      .toObject()[QStringLiteral("result")].toObject();
            return r[QStringLiteral("structuredContent")].toObject()[QStringLiteral("task")].toObject()
                [QStringLiteral("start")].toString().mid(5); // month-day
        };
        QCOMPARE(startOf(1), QStringLiteral("04-03"));
        writeOrder("mdy"); // `omaplan config set dates.order mdy` elsewhere
        const QString after = startOf(2);
        qputenv("OMAPLAN_CONFIG", "");
        QCOMPARE(after, QStringLiteral("03-04"));
    }

    // MCP holds callers to the tool schemas: enums, types and unknown keys
    // are errors, not a silently different answer.
    void mcpValidatesArguments()
    {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("v.db")));
        QVERIFY(store.open());
        Actions actions(&store);
        McpServer mcp(&actions);
        const auto result = [&](const QString &tool, const QJsonObject &args) {
            return mcp.handle(call(1, tool, args)).toObject()[QStringLiteral("result")].toObject();
        };
        const auto errorText = [&](const QString &tool, const QJsonObject &args) {
            const QJsonObject r = result(tool, args);
            return r[QStringLiteral("isError")].toBool()
                       ? r[QStringLiteral("content")].toArray().first().toObject()[QStringLiteral("text")].toString()
                       : QString();
        };
        QVERIFY(errorText(QStringLiteral("list"), {{QStringLiteral("status"), QStringLiteral("bogus")}}).contains(QStringLiteral("status")));
        QVERIFY(errorText(QStringLiteral("summary"), {{QStringLiteral("period"), QStringLiteral("year")}}).contains(QStringLiteral("period")));
        QVERIFY(errorText(QStringLiteral("list"), {{QStringLiteral("stauts"), QStringLiteral("done")}}).contains(QStringLiteral("stauts")));
        QVERIFY(errorText(QStringLiteral("new"), {{QStringLiteral("title"), 5}}).contains(QStringLiteral("title")));
        QVERIFY(errorText(QStringLiteral("new"), {{QStringLiteral("title"), QStringLiteral("X")}, {QStringLiteral("priority"), 7}})
                    .contains(QStringLiteral("priority")));
        QVERIFY(errorText(QStringLiteral("show"), {}).contains(QStringLiteral("id")));
        // Valid calls still work, and so do the 0.1 field names.
        QVERIFY(errorText(QStringLiteral("list"), {{QStringLiteral("status"), QStringLiteral("todo")}}).isEmpty());
        QVERIFY(errorText(QStringLiteral("summary"), {{QStringLiteral("period"), QStringLiteral("month")}}).isEmpty());
        QVERIFY(errorText(QStringLiteral("new"), {{QStringLiteral("titel"), QStringLiteral("Blog")}}).isEmpty());
        // null for an optional field means "not given": some clients send it
        // for every field they do not use. It never clears a field.
        const QJsonObject made = result(QStringLiteral("new"), {{QStringLiteral("title"), QStringLiteral("Client A")},
                                                                 {QStringLiteral("project"), QStringLiteral("Blog")},
                                                                 {QStringLiteral("notes"), QJsonValue::Null}});
        QVERIFY2(!made[QStringLiteral("isError")].toBool(),
                 qPrintable(made[QStringLiteral("content")].toArray().first().toObject()[QStringLiteral("text")].toString()));
        const QString id = made[QStringLiteral("structuredContent")].toObject()[QStringLiteral("task")].toObject()[QStringLiteral("id")].toString();
        QVERIFY(!id.isEmpty());
        QVERIFY(errorText(QStringLiteral("edit"), {{QStringLiteral("id"), id},
                                                   {QStringLiteral("title"), QStringLiteral("Client B")},
                                                   {QStringLiteral("project"), QJsonValue::Null},
                                                   {QStringLiteral("priority"), QJsonValue::Null}})
                    .isEmpty());
        Task edited;
        QVERIFY(store.task(id, &edited));
        QCOMPARE(edited.title, QStringLiteral("Client B"));
        QCOMPARE(edited.project, QStringLiteral("Blog"));
        QVERIFY(errorText(QStringLiteral("edit"), {{QStringLiteral("id"), id}, {QStringLiteral("project"), QJsonValue::Null}})
                    .contains(QStringLiteral("Nothing to change")));
        QVERIFY(errorText(QStringLiteral("list"), {{QStringLiteral("status"), QJsonValue::Null}}).isEmpty());
        QVERIFY(errorText(QStringLiteral("show"), {{QStringLiteral("id"), QJsonValue::Null}}).contains(QStringLiteral("id")));
    }

    void cliExitCodesAndJson()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("cli.db"));
        QString error;
        QVERIFY(store.open(&error));
        QString out, err;
        int code = 0;

        // --help exits 0 and shows examples.
        QCOMPARE(cli(store, {QStringLiteral("--help")}, &out, &err), 0);
        QVERIFY(out.contains(QStringLiteral("Usage:")));
        QVERIFY(out.contains(QStringLiteral("omaplan new")));

        // new --json exits 0 with the task as JSON on stdout.
        const QJsonObject created = cliJson(store, {QStringLiteral("new"), QStringLiteral("--title"),
                                                     QStringLiteral("Test opgave"), QStringLiteral("--project"),
                                                     QStringLiteral("Blog"), QStringLiteral("--start"),
                                                     QStringLiteral("2026-12-01"), QStringLiteral("--json")},
                                            &err, &code);
        QCOMPARE(code, 0);
        const QJsonObject task = created["task"].toObject();
        QCOMPARE(task["title"].toString(), QStringLiteral("Test opgave"));
        QCOMPARE(task["project"].toString(), QStringLiteral("Blog"));
        QCOMPARE(task["start"].toString(), QStringLiteral("2026-12-01"));
        QCOMPARE(task["start_has_time"].toBool(), false);
        const QString id = task["id"].toString();
        QVERIFY(!QUuid(id).isNull());

        // Without --json the human text goes to stdout.
        out.clear();
        QCOMPARE(cli(store, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("Anden opgave")}, &out, &err), 0);
        QVERIFY(out.contains(QStringLiteral("Created")));

        // list --json, show, edit, move, done, undone, rm, undo.
        const QJsonObject listed = cliJson(store, {QStringLiteral("list"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(listed["tasks"].toArray().size(), 2);

        const QJsonObject shown = cliJson(store, {QStringLiteral("show"), id, QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(shown["task"].toObject()["id"].toString(), id);

        const QJsonObject edited = cliJson(store, {QStringLiteral("edit"), id, QStringLiteral("--title"),
                                                    QStringLiteral("Rettet"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(edited["task"].toObject()["title"].toString(), QStringLiteral("Rettet"));

        const QJsonObject moved = cliJson(store, {QStringLiteral("move"), id, QStringLiteral("2026-12-02 10:00"),
                                                   QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        // --json dates follow docs/ai-schema.json: no milliseconds.
        QCOMPARE(moved["task"].toObject()["start"].toString(), QStringLiteral("2026-12-02T10:00"));
        QCOMPARE(moved["task"].toObject()["start_has_time"].toBool(), true);

        QCOMPARE(cli(store, {QStringLiteral("done"), id, QStringLiteral("--json")}, &out, &err), 0);
        QCOMPARE(cliJson(store, {QStringLiteral("show"), id, QStringLiteral("--json")}, &err, &code)["task"].toObject()["status"].toString(),
                 QStringLiteral("done"));
        QCOMPARE(cli(store, {QStringLiteral("undone"), id}, &out, &err), 0);

        // list with filters.
        const QJsonObject filtered = cliJson(store, {QStringLiteral("list"), QStringLiteral("--project"), QStringLiteral("Blog"),
                                                      QStringLiteral("--status"), QStringLiteral("todo"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(filtered["tasks"].toArray().size(), 1);
        // A status the store never holds is an error, as over MCP, not an
        // empty list.
        QCOMPARE(cli(store, {QStringLiteral("list"), QStringLiteral("--status"), QStringLiteral("open")}, &out, &err), 1);
        QVERIFY2(err.contains(QStringLiteral("todo")), qPrintable(err));
        err.clear();

        // projects and summary work over --json.
        QCOMPARE(cli(store, {QStringLiteral("projects"), QStringLiteral("--json")}, &out, &err), 0);
        QCOMPARE(cli(store, {QStringLiteral("summary"), QStringLiteral("--week"), QStringLiteral("--json")}, &out, &err), 0);
        QCOMPARE(cli(store, {QStringLiteral("summary"), QStringLiteral("--month")}, &out, &err), 0);

        // undo removes the newest change; rm + undo brings the task back.
        QCOMPARE(cli(store, {QStringLiteral("rm"), id, QStringLiteral("--json")}, &out, &err), 0);
        const QJsonObject undone = cliJson(store, {QStringLiteral("undo"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(undone["change"].toObject()["kind"].toString(), QStringLiteral("delete"));
        QCOMPARE(cliJson(store, {QStringLiteral("show"), id, QStringLiteral("--json")}, &err, &code)["task"].toObject()["id"].toString(), id);

        // Errors: exit 1, message on stderr, nothing required on stdout.
        out.clear(); err.clear();
        QCOMPARE(cli(store, {QStringLiteral("show"), QStringLiteral("ikke-et-id")}, &out, &err), 1);
        QVERIFY(!err.isEmpty());
        QCOMPARE(cli(store, {QStringLiteral("new")}, &out, &err), 1); // missing --title
        QCOMPARE(cli(store, {QStringLiteral("frobnicate")}, &out, &err), 1);
        QCOMPARE(cli(store, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("X"), QStringLiteral("--start"), QStringLiteral("bogus")}, &out, &err), 1);

        // serve rejects bad arguments before it listens.
        QCOMPARE(cli(store, {QStringLiteral("serve"), QStringLiteral("--port"), QStringLiteral("abc")}, &out, &err), 1);
        QCOMPARE(cli(store, {QStringLiteral("serve"), QStringLiteral("--bind"), QStringLiteral("ikke-en-adresse")}, &out, &err), 1);
    }

    void cliAddWithFakeCommandEngine()
    {
        // No real AI: the "command" engine runs `cat <fixture>` via a temp
        // config file, so `add` is tested end to end offscreen.
        QTemporaryDir dir;
        Store store(dir.filePath("cli.db"));
        QString error;
        QVERIFY(store.open(&error));

        // FIXTURES_DIR is the source tree's, wherever the build directory is.
        const QString fixture = QStringLiteral(FIXTURES_DIR "/envelopes/command-valid.json");
        QVERIFY(QFile::exists(fixture));
        QTemporaryDir cfgDir;
        const QString cfgPath = cfgDir.filePath("config.toml");
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[engine]\ndefault = \"command\"\ncommand = \"cat " + fixture.toUtf8() + "\"\n");
        }
        qputenv("OMAPLAN_CONFIG", cfgPath.toLocal8Bit());

        QString out, err;
        int code = 0;
        // Without --yes the proposal is printed, nothing stored.
        const QJsonObject proposal = cliJson(store, {QStringLiteral("add"), QStringLiteral("køb mælk i morgen"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(proposal["proposal"].toObject()["tasks"].toArray().size(), 1);
        QCOMPARE(proposal["proposal"].toObject()["tasks"].toArray().first().toObject()["title"].toString(),
                 QStringLiteral("Køb mælk"));
        QVERIFY(!proposal["capture_id"].toString().isEmpty());
        QCOMPARE(cliJson(store, {QStringLiteral("list"), QStringLiteral("--json")}, &err, &code)["tasks"].toArray().size(), 0);
        // The capture keeps raw text, annotated text, engine and model.
        const auto captures = store.captures(&error);
        QCOMPARE(captures.size(), 1);
        QCOMPARE(captures[0].rawText, QStringLiteral("køb mælk i morgen"));
        const QDate tomorrow = QDate::currentDate().addDays(1);
        QVERIFY(captures[0].annotatedText.contains(
            QStringLiteral("i morgen [%1 %2]")
                .arg(QLocale(QLocale::English).dayName(tomorrow.dayOfWeek()), tomorrow.toString(Qt::ISODate))));
        QCOMPARE(captures[0].engine, QStringLiteral("command"));

        // With --yes the tasks are stored and linked to the capture.
        const QJsonObject stored = cliJson(store, {QStringLiteral("add"), QStringLiteral("køb mælk fredag"), QStringLiteral("--yes"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(stored["stored"].toArray().size(), 1);
        const auto tasks = cliJson(store, {QStringLiteral("list"), QStringLiteral("--json")}, &err, &code)["tasks"].toArray();
        QCOMPARE(tasks.size(), 1);
        QCOMPARE(tasks.first().toObject()["capture_id"].toString(), stored["capture_id"].toString());
        // The schema's guessed maps to Task guess keys, under the same name.
        QCOMPARE(tasks.first().toObject()["guessed"].toArray().first().toString(), QStringLiteral("project"));
        QVERIFY(!tasks.first().toObject().contains(QStringLiteral("guesses")));

        // Unknown engine: exit 1 with a clear error.
        err.clear();
        QCOMPARE(cli(store, {QStringLiteral("add"), QStringLiteral("x"), QStringLiteral("--engine"), QStringLiteral("ingen")}, &out, &err), 1);
        QVERIFY(err.contains(QStringLiteral("Unknown engine")));

        qputenv("OMAPLAN_CONFIG", "");
    }

    // --yes, --force, --week and --month never take the next word as their
    // value, and a config string may hold \" (TOML's escape).
    void booleanFlagsAndEscapedConfigStrings()
    {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("b.db")));
        QVERIFY(store.open());
        // FIXTURES_DIR is the source tree's, wherever the build directory is.
        const QString fixture = QStringLiteral(FIXTURES_DIR "/envelopes/command-valid.json");
        const QString cfgPath = dir.filePath(QStringLiteral("config.toml"));
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[engine]\ndefault = \"command\"\ncommand = \"sh -c \\\"cat >/dev/null; cat '" + fixture.toUtf8()
                    + "'\\\"\"  # the prompt is read and dropped\n");
        }
        QCOMPARE(AppConfig::load(cfgPath).command,
                 QStringLiteral("sh -c \"cat >/dev/null; cat '") + fixture + QStringLiteral("'\""));
        qputenv("OMAPLAN_CONFIG", cfgPath.toLocal8Bit());
        QString out, err;
        QCOMPARE(cli(store, {QStringLiteral("add"), QStringLiteral("--yes"), QStringLiteral("buy"), QStringLiteral("milk"),
                             QStringLiteral("tomorrow")}, &out, &err), 0);
        const auto captures = store.captures();
        QCOMPARE(captures.size(), 1);
        QCOMPARE(captures.first().rawText, QStringLiteral("buy milk tomorrow"));
        QCOMPARE(store.tasks().size(), 1); // --yes stored it
        out.clear();
        QCOMPARE(cli(store, {QStringLiteral("summary"), QStringLiteral("--month"), QStringLiteral("--json")}, &out, &err), 0);
        QVERIFY2(QJsonDocument::fromJson(out.toUtf8()).isObject(), qPrintable(out));
        qputenv("OMAPLAN_CONFIG", "");
    }

    void dateAnnotation()
    {
        const QDate today(2026, 11, 23); // Monday
        // Danish input: weekdays, key words, day + month, times, halv/kvart.
        QCOMPARE(annotateDates(QStringLiteral("podcast-klip til linkedin tirsdag"), today),
                 QStringLiteral("podcast-klip til linkedin tirsdag [Tuesday 2026-11-24]"));
        // A weekday that is today (Monday) means next Monday.
        QCOMPARE(annotateDates(QStringLiteral("til mandag"), today),
                 QStringLiteral("til mandag [Monday 2026-11-30]"));
        // Longest phrase wins: "i morgen kl. 14:30" is annotated as one unit.
        QCOMPARE(annotateDates(QStringLiteral("møde i morgen kl. 14:30"), today),
                 QStringLiteral("møde i morgen kl. 14:30 [Tuesday 2026-11-24 14:30]"));
        QCOMPARE(annotateDates(QStringLiteral("frist fredag 12"), today),
                 QStringLiteral("frist fredag 12 [Friday 2026-11-27 12:00]"));
        QCOMPARE(annotateDates(QStringLiteral("deadline den 12. december"), today),
                 QStringLiteral("deadline den 12. december [Saturday 2026-12-12]"));
        QCOMPARE(annotateDates(QStringLiteral("næste uge"), today),
                 QStringLiteral("næste uge [Monday 2026-11-30]"));
        QCOMPARE(annotateDates(QStringLiteral("om 3 dage"), today),
                 QStringLiteral("om 3 dage [Thursday 2026-11-26]"));
        // "halv tre" is half an hour before three: 14:30.
        QCOMPARE(annotateDates(QStringLiteral("halv tre"), today),
                 QStringLiteral("halv tre [14:30]"));
        QCOMPARE(annotateDates(QStringLiteral("kvart over fire"), today),
                 QStringLiteral("kvart over fire [16:15]"));
        QCOMPARE(annotateDates(QStringLiteral("kvart i tre"), today),
                 QStringLiteral("kvart i tre [14:45]"));
        // A named hour of 7 to 11 is the morning, 1 to 6 the afternoon.
        QCOMPARE(annotateDates(QStringLiteral("halv ni"), today),
                 QStringLiteral("halv ni [08:30]"));
        QCOMPARE(annotateDates(QStringLiteral("kvart over otte"), today),
                 QStringLiteral("kvart over otte [08:15]"));
        QCOMPARE(annotateDates(QStringLiteral("halv syv"), today),
                 QStringLiteral("halv syv [06:30]"));
        QCOMPARE(annotateDates(QStringLiteral("kvart over seks"), today),
                 QStringLiteral("kvart over seks [18:15]"));
        QCOMPARE(annotateDates(QStringLiteral("halv et"), today),
                 QStringLiteral("halv et [12:30]"));
        QCOMPARE(annotateDates(QStringLiteral("kvart i tolv"), today),
                 QStringLiteral("kvart i tolv [11:45]"));
        // Bare numbers (durations) are not annotated.
        QCOMPARE(annotateDates(QStringLiteral("research 3 timer onsdag"), today),
                 QStringLiteral("research 3 timer onsdag [Wednesday 2026-11-25]"));
        // Text without dates is left alone.
        QCOMPARE(annotateDates(QStringLiteral("skriv noget"), today),
                 QStringLiteral("skriv noget"));
    }

    // "den 12"/"the 12" is the 12th, never 12:00; a number followed by a
    // duration unit is never a clock time ("onsdag 3 timer" is not 03:00).
    void dayArticleAndDurationAreNotTimes()
    {
        const QDate today(2026, 11, 23); // Monday; the 12th of December is a Saturday
        QDateTime out;
        bool hasTime = true;
        QString error;
        for (const QString &text : {QStringLiteral("lørdag den 12"), QStringLiteral("saturday the 12"),
                                    QStringLiteral("den 12"), QStringLiteral("the 12")}) {
            QVERIFY2(Actions::parseDateTime(text, today, &out, &hasTime, &error), qPrintable(text + ": " + error));
            QCOMPARE(out.date(), QDate(2026, 12, 12));
            QVERIFY2(!hasTime, qPrintable(text));
        }
        // Friday the 12th does not exist next: an error, never "next Friday 12:00".
        for (const QString &text : {QStringLiteral("fredag den 12"), QStringLiteral("friday the 12")}) {
            error.clear();
            QVERIFY2(!Actions::parseDateTime(text, today, &out, &hasTime, &error), qPrintable(text));
            QVERIFY2(error.contains(QStringLiteral("2026-12-12")), qPrintable(error));
        }
        // With a time prefix or minutes it is still a time.
        QVERIFY(Actions::parseDateTime(QStringLiteral("lørdag den 12. kl. 9"), today, &out, &hasTime, &error));
        QCOMPARE(out, QDateTime(QDate(2026, 12, 12), QTime(9, 0)));
        QVERIFY(Actions::parseDateTime(QStringLiteral("fredag 12"), today, &out, &hasTime, &error));
        QCOMPARE(out, QDateTime(QDate(2026, 11, 27), QTime(12, 0)));

        QCOMPARE(annotateDates(QStringLiteral("research onsdag 3 timer"), today),
                 QStringLiteral("research onsdag [Wednesday 2026-11-25] 3 timer"));
        QCOMPARE(annotateDates(QStringLiteral("research wednesday 3 hours"), today),
                 QStringLiteral("research wednesday [Wednesday 2026-11-25] 3 hours"));
        QCOMPARE(annotateDates(QStringLiteral("skriv fredag 2 t, så pause"), today),
                 QStringLiteral("skriv fredag [Friday 2026-11-27] 2 t, så pause"));
        QCOMPARE(annotateDates(QStringLiteral("møde lørdag den 12"), today),
                 QStringLiteral("møde lørdag den 12 [Saturday 2026-12-12]"));
        QCOMPARE(annotateDates(QStringLiteral("call on saturday the 12"), today),
                 QStringLiteral("call on saturday the 12 [Saturday 2026-12-12]"));
        // Still a time when no unit follows.
        QCOMPARE(annotateDates(QStringLiteral("møde onsdag 3 med kunde"), today),
                 QStringLiteral("møde onsdag 3 [Wednesday 2026-11-25 03:00] med kunde"));
    }

    // A lone ordinal is a date only at the end of the text or before a month
    // or weekday; "the 2nd chapter" is not the 2nd of next month.
    void aLoneOrdinalIsNotADate()
    {
        const QDate today(2026, 11, 23);
        for (const QString &text : {QStringLiteral("write the 2nd chapter"), QStringLiteral("1st draft of the post"),
                                    QStringLiteral("skriv 12. kapitel"), QStringLiteral("læs den 3 bog")})
            QCOMPARE(annotateDates(text, today), text);
        QCOMPARE(annotateDates(QStringLiteral("deadline the 2nd"), today),
                 QStringLiteral("deadline the 2nd [Wednesday 2026-12-02]"));
        QCOMPARE(annotateDates(QStringLiteral("frist den 12"), today),
                 QStringLiteral("frist den 12 [Saturday 2026-12-12]"));
        QCOMPARE(annotateDates(QStringLiteral("frist den 12. december"), today),
                 QStringLiteral("frist den 12. december [Saturday 2026-12-12]"));
    }

    // A filter date names a period, not the next occurrence: "1. november"
    // late in November is this year's, "monday" is this week's.
    void filterDatesDoNotRollForward()
    {
        const QDate today(2026, 11, 24); // Tuesday
        const auto read = [&](const QString &text) {
            QDate date;
            QString error;
            if (!Actions::parseFilterDate(text, today, &date, &error))
                return QStringLiteral("error: ") + error;
            return date.toString(Qt::ISODate);
        };
        QCOMPARE(read(QStringLiteral("1. november")), QStringLiteral("2026-11-01"));
        QCOMPARE(read(QStringLiteral("20. november")), QStringLiteral("2026-11-20"));
        QCOMPARE(read(QStringLiteral("november 1st")), QStringLiteral("2026-11-01"));
        QCOMPARE(read(QStringLiteral("den 3.")), QStringLiteral("2026-11-03"));
        QCOMPARE(read(QStringLiteral("monday")), QStringLiteral("2026-11-23"));
        QCOMPARE(read(QStringLiteral("mandag")), QStringLiteral("2026-11-23"));
        QCOMPARE(read(QStringLiteral("friday")), QStringLiteral("2026-11-27"));
        QCOMPARE(read(QStringLiteral("today")), QStringLiteral("2026-11-24"));
        QCOMPARE(read(QStringLiteral("next monday")), QStringLiteral("2026-11-30"));
        QCOMPARE(read(QStringLiteral("2027-01-05")), QStringLiteral("2027-01-05"));

        // From after to is an error, not an empty list.
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("f.db")));
        QVERIFY(store.open());
        QString out, err;
        QCOMPARE(cli(store, {QStringLiteral("list"), QStringLiteral("--from"), QStringLiteral("2026-11-30"),
                             QStringLiteral("--to"), QStringLiteral("2026-11-27")}, &out, &err), 1);
        QVERIFY2(err.contains(QStringLiteral("2026-11-30")) && err.contains(QStringLiteral("2026-11-27")), qPrintable(err));
    }

    // `move <id> monday` moves the day and keeps the task's time.
    void moveKeepsTheTime()
    {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("m.db")));
        QVERIFY(store.open());
        QString err;
        int code = -1;
        const QString id = cliJson(store, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("Meeting"),
                                           QStringLiteral("--start"), QStringLiteral("2026-12-01 14:00"),
                                           QStringLiteral("--duration"), QStringLiteral("60"), QStringLiteral("--json")},
                                   &err, &code)[QStringLiteral("task")].toObject()[QStringLiteral("id")].toString();
        QCOMPARE(code, 0);
        QJsonObject task = cliJson(store, {QStringLiteral("move"), id, QStringLiteral("2026-12-07"), QStringLiteral("--json")},
                                   &err, &code)[QStringLiteral("task")].toObject();
        QCOMPARE(code, 0);
        QCOMPARE(task[QStringLiteral("start")].toString(), QStringLiteral("2026-12-07T14:00"));
        QCOMPARE(task[QStringLiteral("duration_minutes")].toInt(), 60);
        // An explicit time still wins.
        task = cliJson(store, {QStringLiteral("move"), id, QStringLiteral("2026-12-08 09:30"), QStringLiteral("--json")},
                       &err, &code)[QStringLiteral("task")].toObject();
        QCOMPARE(task[QStringLiteral("start")].toString(), QStringLiteral("2026-12-08T09:30"));
        // MCP moves the same way.
        Actions actions(&store);
        McpServer mcp(&actions);
        const QJsonObject result = mcp.handle(call(1, QStringLiteral("move"), {{QStringLiteral("id"), id},
                                                                             {QStringLiteral("when"), QStringLiteral("2026-12-10")}}))
                                       .toObject()[QStringLiteral("result")].toObject();
        QVERIFY(!result[QStringLiteral("isError")].toBool());
        QCOMPARE(result[QStringLiteral("structuredContent")].toObject()[QStringLiteral("task")].toObject()
                     [QStringLiteral("start")].toString(), QStringLiteral("2026-12-10T09:30"));
    }

    // The small date holes from the audit.
    void dateEdgeCases()
    {
        QDateTime out;
        bool hasTime = false;
        QString error;
        // 29 February is the next one that exists, not an error in a common year.
        QVERIFY2(Actions::parseDateTime(QStringLiteral("29. februar"), QDate(2027, 1, 10), &out, &hasTime, &error), qPrintable(error));
        QCOMPARE(out.date(), QDate(2028, 2, 29));
        QVERIFY(Actions::parseDateTime(QStringLiteral("february 29th"), QDate(2028, 3, 1), &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2032, 2, 29));
        QVERIFY(Actions::parseDateTime(QStringLiteral("29/2"), QDate(2028, 1, 5), &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2028, 2, 29));
        QVERIFY(!Actions::parseDateTime(QStringLiteral("30. februar"), QDate(2027, 1, 10), &out, &hasTime, &error));
        // A month of 0 or above 12 is an error, not "the 5th".
        for (const QString &text : {QStringLiteral("5/0"), QStringLiteral("5/13")}) {
            error.clear();
            QVERIFY2(!Actions::parseDateTime(text, QDate(2026, 11, 23), &out, &hasTime, &error), qPrintable(text));
            QVERIFY(!error.isEmpty());
        }
        // A clock time that does not exist (the spring daylight saving gap)
        // is an error, not silently an hour later.
        const QTimeZone zone = QTimeZone::systemTimeZone();
        QDate gapDay;
        for (QDate d(2027, 1, 1); d < QDate(2028, 1, 1) && !gapDay.isValid(); d = d.addDays(1))
            if (QDateTime(d, QTime(2, 30)).time() != QTime(2, 30))
                gapDay = d;
        if (gapDay.isValid()) {
            error.clear();
            QVERIFY(!Actions::parseDateTime(gapDay.toString(Qt::ISODate) + QStringLiteral(" 02:30"), QDate(2026, 11, 23),
                                            &out, &hasTime, &error));
            QVERIFY2(error.contains(QStringLiteral("02:30")), qPrintable(error));
        } else {
            qInfo("no daylight saving gap at 02:30 in %s; gap check not exercised", zone.id().constData());
        }
    }

    // Moving a timed task to a day keeps its clock time; when that time does
    // not exist on the new day (the spring gap), the move is refused.
    void moveRefusesATimeInTheDaylightSavingGap()
    {
        QDate gapDay;
        for (QDate d(2027, 1, 1); d < QDate(2028, 1, 1) && !gapDay.isValid(); d = d.addDays(1))
            if (QDateTime(d, QTime(2, 30)).time() != QTime(2, 30))
                gapDay = d;
        if (!gapDay.isValid())
            QSKIP("no daylight saving gap at 02:30 in the system time zone");
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        Task task;
        task.title = QStringLiteral("Blog");
        task.start = QDateTime(gapDay.addDays(-7), QTime(2, 30));
        task.startHasTime = true;
        const QString id = actions.create(task, "cli").payload["task"].toObject()["id"].toString();
        for (const QString &when : {gapDay.toString(Qt::ISODate), gapDay.toString(Qt::ISODate) + QStringLiteral(" 02:30")}) {
            const ActionResult r = actions.moveTo(id, when, "cli");
            QVERIFY2(!r.ok, qPrintable(when));
            QVERIFY2(r.error.contains(QStringLiteral("02:30")), qPrintable(r.error));
        }
        Task stored;
        QVERIFY(store.task(id, &stored));
        QCOMPARE(stored.start, task.start);
    }

    void dateAnnotationInEnglish()
    {
        const QDate today(2026, 11, 23); // Monday
        QCOMPARE(annotateDates(QStringLiteral("buy milk today"), today),
                 QStringLiteral("buy milk today [Monday 2026-11-23]"));
        QCOMPARE(annotateDates(QStringLiteral("call the client tomorrow at 14"), today),
                 QStringLiteral("call the client tomorrow at 14 [Tuesday 2026-11-24 14:00]"));
        QCOMPARE(annotateDates(QStringLiteral("blog post on Friday"), today),
                 QStringLiteral("blog post on Friday [Friday 2026-11-27]"));
        QCOMPARE(annotateDates(QStringLiteral("review next Monday 9:30"), today),
                 QStringLiteral("review next Monday 9:30 [Monday 2026-11-30 09:30]"));
        QCOMPARE(annotateDates(QStringLiteral("plan the trip next week"), today),
                 QStringLiteral("plan the trip next week [Monday 2026-11-30]"));
        QCOMPARE(annotateDates(QStringLiteral("send the report in 3 days"), today),
                 QStringLiteral("send the report in 3 days [Thursday 2026-11-26]"));
        QCOMPARE(annotateDates(QStringLiteral("dentist the day after tomorrow"), today),
                 QStringLiteral("dentist the day after tomorrow [Wednesday 2026-11-25]"));
        // "half past three" is 15:30 -- not the Danish "halv tre".
        QCOMPARE(annotateDates(QStringLiteral("meet half past three"), today),
                 QStringLiteral("meet half past three [15:30]"));
        QCOMPARE(annotateDates(QStringLiteral("quarter to five"), today),
                 QStringLiteral("quarter to five [16:45]"));
        QCOMPARE(annotateDates(QStringLiteral("standup half past seven"), today),
                 QStringLiteral("standup half past seven [07:30]"));
        QCOMPARE(annotateDates(QStringLiteral("quarter past eleven"), today),
                 QStringLiteral("quarter past eleven [11:15]"));
        QCOMPARE(annotateDates(QStringLiteral("write for 2 hours"), today),
                 QStringLiteral("write for 2 hours"));
    }

    void parseDateTimeWeekendAndWeek()
    {
        const QDate today(2026, 11, 23); // Monday
        QDateTime out;
        bool hasTime = false;
        QString error;
        QVERIFY(Actions::parseDateTime(QStringLiteral("næste uge"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 11, 30));
        QVERIFY(Actions::parseDateTime(QStringLiteral("next week"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 11, 30));
        QVERIFY(Actions::parseDateTime(QStringLiteral("i weekenden"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 11, 28)); // Saturday
        QVERIFY(Actions::parseDateTime(QStringLiteral("om 5 dage"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 11, 28));
        QVERIFY(Actions::parseDateTime(QStringLiteral("in 10 days"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 12, 3));
        QVERIFY(Actions::parseDateTime(QStringLiteral("this weekend"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 11, 28));
        QVERIFY(Actions::parseDateTime(QStringLiteral("the day after tomorrow"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 11, 25));
        QVERIFY(Actions::parseDateTime(QStringLiteral("12th"), today, &out, &hasTime, &error));
        QCOMPARE(out.date(), QDate(2026, 12, 12));
        QVERIFY(Actions::parseDateTime(QStringLiteral("friday the 27th at 10:15"), today, &out, &hasTime, &error));
        QCOMPARE(out, QDateTime(QDate(2026, 11, 27), QTime(10, 15)));
        QVERIFY(hasTime);
        QVERIFY(!Actions::parseDateTime(QStringLiteral("friday the 28th"), today, &out, &hasTime, &error));
    }

    void jsonDatesHaveNoMilliseconds()
    {
        // docs/ai-schema.json: YYYY-MM-DD or YYYY-MM-DDTHH:MM — never ms.
        Task task;
        task.id = Task::newId();
        task.title = QStringLiteral("Format");
        task.start = QDateTime(QDate(2026, 12, 1), QTime(14, 30, 45, 123));
        task.startHasTime = true;
        task.deadline = QDateTime(QDate(2026, 12, 5), QTime(0, 0));
        task.deadlineHasTime = false;
        task.created = QDateTime::currentDateTime();
        task.modified = task.created;
        const QJsonObject json = task.toJson();
        QCOMPARE(json["start"].toString(), QStringLiteral("2026-12-01T14:30"));
        QCOMPARE(json["deadline"].toString(), QStringLiteral("2026-12-05"));
        static const QRegularExpression withMs(QStringLiteral("\\d{3}$"));
        for (const char *key : {"start", "deadline", "created", "modified"})
            QVERIFY2(!withMs.match(json[QString::fromLatin1(key)].toString()).hasMatch(),
                     qPrintable(QString::fromLatin1(key) + ": " + json[QString::fromLatin1(key)].toString()));

        // Round trip still works, with and without milliseconds.
        bool ok = false;
        const Task copy = Task::fromJson(json, &ok);
        QVERIFY(ok);
        QCOMPARE(copy.start, QDateTime(QDate(2026, 12, 1), QTime(14, 30))); // ms dropped
        QJsonObject legacy;
        legacy["id"] = task.id;
        legacy["title"] = task.title;
        legacy["start"] = QStringLiteral("2026-12-01T14:30:00.000");
        legacy["start_has_time"] = true;
        const Task old = Task::fromJson(legacy, &ok);
        QVERIFY(ok);
        QCOMPARE(old.start.time(), QTime(14, 30));
    }

    void undoAndRedoWalkTheHistory()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);

        QVERIFY(!actions.redo(QStringLiteral("gui")).ok); // nothing to redo yet

        Task task;
        task.title = QStringLiteral("Titel");
        const QString id = actions.create(task, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();

        QJsonObject patch;
        patch["title"] = QStringLiteral("Ny titel");
        QVERIFY(actions.update(id, patch, QStringLiteral("gui")).ok);
        QCOMPARE(actions.show(id).payload["task"].toObject()["title"].toString(), QStringLiteral("Ny titel"));

        // undo, undo, redo, redo, undo — walks back and forth.
        QVERIFY(actions.undo(QStringLiteral("gui")).ok);
        QCOMPARE(actions.show(id).payload["task"].toObject()["title"].toString(), QStringLiteral("Titel"));
        QVERIFY(actions.undo(QStringLiteral("gui")).ok);
        QVERIFY(!actions.show(id).ok);
        QVERIFY(actions.redo(QStringLiteral("gui")).ok);
        QVERIFY(actions.show(id).ok);
        QCOMPARE(actions.show(id).payload["task"].toObject()["title"].toString(), QStringLiteral("Titel"));
        QVERIFY(actions.redo(QStringLiteral("gui")).ok);
        QCOMPARE(actions.show(id).payload["task"].toObject()["title"].toString(), QStringLiteral("Ny titel"));
        QVERIFY(!actions.redo(QStringLiteral("gui")).ok); // nothing left to redo
        QVERIFY(actions.undo(QStringLiteral("gui")).ok); // undo the redo
        QCOMPARE(actions.show(id).payload["task"].toObject()["title"].toString(), QStringLiteral("Titel"));
    }

    // Undo restores the times exactly, seconds included; the change log of
    // older builds (minutes only) still reads.
    void undoKeepsSecondsOfStartAndCreated()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        Task task;
        task.title = QStringLiteral("Blog");
        task.start = QDateTime(QDate(2026, 12, 1), QTime(10, 15, 30));
        task.startHasTime = true;
        task.created = QDateTime(QDate(2026, 11, 20), QTime(8, 1, 2, 345));
        const QString id = store.createTask(task, QStringLiteral("cli"), &error);
        QVERIFY2(!id.isEmpty(), qPrintable(error));
        QVERIFY(actions.setDone(id, true, QStringLiteral("cli")).ok);
        QVERIFY(actions.undo(QStringLiteral("cli")).ok);
        Task restored;
        QVERIFY(store.task(id, &restored));
        QCOMPARE(restored.start, task.start);
        QVERIFY(actions.remove(id, QStringLiteral("cli")).ok);
        QVERIFY(actions.undo(QStringLiteral("cli")).ok);
        QVERIFY(store.task(id, &restored));
        QCOMPARE(restored.start, task.start);
        QCOMPARE(restored.created, task.created);

        // A change logged by an older build, with minutes only.
        QSqlQuery q(store.database());
        QVERIFY(q.exec(QStringLiteral("DELETE FROM changes")));
        Task before = restored;
        before.title = QStringLiteral("Old");
        QVERIFY(store.logChange(QStringLiteral("cli"), QStringLiteral("update"), id, &before, &restored) > 0);
        QJsonObject old = before.toJson(); // the minute-precision JSON of older builds
        QVERIFY(q.prepare(QStringLiteral("UPDATE changes SET before_json=?")));
        q.addBindValue(QString::fromUtf8(QJsonDocument(old).toJson(QJsonDocument::Compact)));
        QVERIFY(q.exec());
        QVERIFY(actions.undo(QStringLiteral("cli")).ok);
        QVERIFY(store.task(id, &restored));
        QCOMPARE(restored.title, QStringLiteral("Old"));
        QCOMPARE(restored.start, QDateTime(QDate(2026, 12, 1), QTime(10, 15)));
    }

    // Editing one field leaves the times it does not touch exact, seconds
    // included; a new time from the patch is taken as given.
    void updateKeepsSecondsOfTheTimesItLeavesAlone()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        Task task;
        task.title = QStringLiteral("Blog");
        task.start = QDateTime(QDate(2026, 12, 1), QTime(10, 15, 30));
        task.startHasTime = true;
        task.deadline = QDateTime(QDate(2026, 12, 3), QTime(17, 0, 45, 120));
        task.deadlineHasTime = true;
        const QString id = store.createTask(task, QStringLiteral("cli"), &error);
        QVERIFY2(!id.isEmpty(), qPrintable(error));
        const ActionResult edited = actions.update(id, {{"title", QStringLiteral("Blog post")}}, QStringLiteral("cli"));
        QVERIFY2(edited.ok, qPrintable(edited.error));
        Task stored;
        QVERIFY(store.task(id, &stored));
        QCOMPARE(stored.title, QStringLiteral("Blog post"));
        QCOMPARE(stored.start, task.start);
        QCOMPARE(stored.deadline, task.deadline);

        QVERIFY(actions.update(id, {{"start", QStringLiteral("2026-12-02T09:00")}}, QStringLiteral("cli")).ok);
        QVERIFY(store.task(id, &stored));
        QCOMPARE(stored.start, QDateTime(QDate(2026, 12, 2), QTime(9, 0)));
        QCOMPARE(stored.deadline, task.deadline);
    }

    // History written under looser rules (a project longer than today's 100
    // characters) is still an update: undo restores it, never deletes.
    void undoKeepsATaskWhoseHistoryPredatesTodaysRules()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        Task task;
        task.title = QStringLiteral("Old title");
        const QString id = store.createTask(task, QStringLiteral("cli"), &error);
        QVERIFY2(!id.isEmpty(), qPrintable(error));
        QVERIFY(store.task(id, &task));
        const QString longProject(150, QLatin1Char('p'));
        Task before = task;
        before.project = longProject;
        Task after = before; // the edit shortened the project
        after.title = QStringLiteral("New title");
        after.project = QStringLiteral("Client A");
        QSqlQuery q(store.database());
        QVERIFY(q.exec(QStringLiteral("DELETE FROM changes")));
        QVERIFY(q.prepare(QStringLiteral("UPDATE tasks SET title='New title', project='Client A' WHERE id=?")));
        q.addBindValue(id);
        QVERIFY(q.exec());
        QVERIFY(store.logChange(QStringLiteral("cli"), QStringLiteral("update"), id, &before, &after) > 0);

        const ActionResult undone = actions.undo(QStringLiteral("gui"));
        QVERIFY2(undone.ok, qPrintable(undone.error));
        Task restored;
        QVERIFY2(store.task(id, &restored, &error), qPrintable(error));
        QCOMPARE(restored.title, QStringLiteral("Old title"));
        QCOMPARE(restored.project, longProject);

        // A side that does not parse is an error, and nothing changes.
        QVERIFY(q.exec(QStringLiteral("DELETE FROM changes")));
        QVERIFY(store.logChange(QStringLiteral("cli"), QStringLiteral("update"), id, &before, &after) > 0);
        QVERIFY(q.exec(QStringLiteral("UPDATE changes SET before_json='{\"id\":\"x\",\"status\":\"maybe\"}'")));
        const ActionResult refused = actions.undo(QStringLiteral("gui"));
        QVERIFY(!refused.ok);
        QVERIFY2(!refused.error.isEmpty(), "no error text");
        QVERIFY(store.task(id, &restored, &error));
        QCOMPARE(restored.title, QStringLiteral("Old title"));
    }

    // `omaplan doctor` on a healthy setup: exit 0, every check ok (reminders
    // are off, so the notifier is skipped).
    void doctorPassesAHealthySetup()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("plan.db"));
        writeFile(dir.filePath(QStringLiteral("config.toml")), "[engine]\ndefault = \"command\"\ncommand = \"cat\"\n", 0600);
        int code = -1;
        runOmaplan(db, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("Blog"), QStringLiteral("--start"),
                        QStringLiteral("today")}, &code);
        QCOMPARE(code, 0);
        QString err;
        const QJsonObject report = QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("doctor"), QStringLiteral("--json")},
                                                                      &code, &err).toUtf8()).object();
        QVERIFY2(code == 0, qPrintable(err));
        QVERIFY(err.isEmpty());
        QVERIFY(report["ok"].toBool());
        QStringList names;
        for (const QJsonValue &row : report["checks"].toArray()) {
            const QJsonObject check = row.toObject();
            names << check["name"].toString();
            // The notifier is only checked once reminders are on.
            QVERIFY2(check["status"].toString() == QLatin1String(names.last() == QLatin1String("notifier") ? "skipped" : "ok"),
                     qPrintable(check["name"].toString() + QStringLiteral(": ") + check["detail"].toString()));
            QVERIFY(!check["fix"].toString().isEmpty());
        }
        QCOMPARE(names, (QStringList{"database", "schema", "journal", "history", "tasks", "config.reads", "config.keys",
                                     "config.private", "snapshot.writable", "snapshot.fresh", "engine", "skill",
                                     "reminders", "notifier"}));
        // The text form is the same table, one row per check.
        const QString text = runOmaplan(db, {QStringLiteral("doctor")}, &code, &err);
        QCOMPARE(code, 0);
        QCOMPARE(text.trimmed().split(QLatin1Char('\n')).size(), names.size());
    }

    // Each problem is found, named on stderr with its fix, and exits 1;
    // doctor itself changes nothing, and undo still works past a task that
    // breaks today's rules.
    void doctorFindsProblemsAndChangesNothing()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("plan.db"));
        const QString config = dir.filePath(QStringLiteral("config.toml"));
        int code = -1;
        QString err;

        // No database: reported, and not created.
        runOmaplan(db, {QStringLiteral("doctor")}, &code, &err);
        QVERIFY(!QFileInfo::exists(db));

        const QString id = QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("new"), QStringLiteral("--title"),
                                                                   QStringLiteral("Blog"), QStringLiteral("--json")}).toUtf8())
                               .object()["task"].toObject()["id"].toString();
        {
            Store store(db);
            QVERIFY(store.open());
            QSqlQuery q(store.database());
            QVERIFY(q.exec(QStringLiteral("UPDATE tasks SET priority = 7")));
            QVERIFY(q.exec(QStringLiteral("INSERT INTO changes (at, source, kind, task_id, before_json, after_json) "
                                          "VALUES ('2026-11-01T10:00:00', 'cli', 'update', 'x', '{', '{')")));
        }
        QFile::remove(dir.filePath(QStringLiteral("plan.json")));
        writeFile(config, "[engine]\ndefault = \"vibe\"\ncolour = \"blue\"\nthis is not toml\n", 0644);
        const QString skill = dir.filePath(QStringLiteral(".claude/skills/omaplan/SKILL.md"));
        QFile previous(QStringLiteral(OMAPLAN_SRC "/../tests/fixtures/skill-main.md"));
        QVERIFY(previous.open(QIODevice::ReadOnly));
        writeFile(skill, previous.readAll(), 0600);

        const auto bytes = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        const QByteArray dbBefore = bytes(db), configBefore = bytes(config);
        const QJsonObject report = QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("doctor"), QStringLiteral("--json")},
                                                                      &code, &err).toUtf8()).object();
        QCOMPARE(code, 1);
        QVERIFY(!report["ok"].toBool());
        QHash<QString, QJsonObject> checks;
        for (const QJsonValue &row : report["checks"].toArray())
            checks.insert(row.toObject()["name"].toString(), row.toObject());
        for (const char *name : {"history", "tasks", "config.reads", "config.private", "snapshot.fresh", "engine", "skill"}) {
            QVERIFY2(checks[name]["status"] == QStringLiteral("problem"), name);
            QVERIFY2(err.contains(QLatin1String(name) + QStringLiteral(": ")), qPrintable(err));
        }
        QVERIFY(checks["tasks"]["detail"].toString().contains(id));
        QVERIFY(checks["config.reads"]["detail"].toString().contains(QStringLiteral("4: this is not toml")));
        QVERIFY(err.contains(QStringLiteral("Fix: ")));
        QCOMPARE(bytes(db), dbBefore);
        QCOMPARE(bytes(config), configBefore);
        QVERIFY(!QFileInfo::exists(dir.filePath(QStringLiteral("plan.json"))));

        // With the unreadable line gone, the unknown key is the problem.
        writeFile(config, "[engine]\ndefault = \"vibe\"\ncolour = \"blue\"\n", 0600);
        const QJsonObject keys = QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("doctor"), QStringLiteral("--json")},
                                                                    &code, &err).toUtf8()).object();
        for (const QJsonValue &row : keys["checks"].toArray())
            if (row.toObject()["name"] == QStringLiteral("config.keys"))
                QVERIFY(row.toObject()["detail"].toString().contains(QStringLiteral("engine.colour")));

        // The task that breaks today's rules does not stop undo.
        runOmaplan(db, {QStringLiteral("edit"), id, QStringLiteral("--title"), QStringLiteral("Blog post")}, &code);
        QCOMPARE(code, 0);
        runOmaplan(db, {QStringLiteral("undo")}, &code);
        QCOMPARE(code, 0);

        // A database from a newer build: named, never migrated.
        {
            Store store(db);
            QVERIFY(store.open());
            QVERIFY(QSqlQuery(store.database()).exec(QStringLiteral("PRAGMA user_version = 99")));
        }
        const QJsonObject newer = QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("doctor"), QStringLiteral("--json")},
                                                                     &code, &err).toUtf8()).object();
        QCOMPARE(code, 1);
        for (const QJsonValue &row : newer["checks"].toArray()) {
            const QJsonObject check = row.toObject();
            if (check["name"] == QStringLiteral("schema")) {
                QCOMPARE(check["status"].toString(), QStringLiteral("problem"));
                QVERIFY(check["detail"].toString().contains(QStringLiteral("99")));
            }
            if (check["name"] == QStringLiteral("history"))
                QCOMPARE(check["status"].toString(), QStringLiteral("skipped"));
        }
        QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("doctor-check"));
        raw.setDatabaseName(db);
        QVERIFY(raw.open());
        QSqlQuery version(raw);
        QVERIFY(version.exec(QStringLiteral("PRAGMA user_version")) && version.next());
        QCOMPARE(version.value(0).toInt(), 99);
        version = QSqlQuery();
        raw.close();
        raw = QSqlDatabase();
        QSqlDatabase::removeDatabase(QStringLiteral("doctor-check"));
    }

    // MCP's doctor is the CLI's report; a problem is the answer, not an error.
    void mcpDoctorMatchesTheCli()
    {
        QTemporaryDir dir;
        Store store(dir.filePath(QStringLiteral("m.db")));
        QVERIFY(store.open());
        QString err;
        int code = -1;
        const QJsonObject cliReport = cliJson(store, {QStringLiteral("doctor"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 1); // no AI engine on the test PATH
        QVERIFY(err.contains(QStringLiteral("engine: ")));
        Actions actions(&store);
        McpServer mcp(&actions);
        const QJsonObject result = mcp.handle(call(1, QStringLiteral("doctor"))).toObject()["result"].toObject();
        QVERIFY(!result["isError"].toBool());
        QCOMPARE(result["structuredContent"].toObject(), cliReport);
    }

    // Which reminders are due, with a fixed now: a start with a time from
    // lead minutes before it to an hour after; a dated task without a time
    // and a deadline today from the morning hour; never a done task. A
    // reminder is task + kind + moment, so moving the start re-arms it.
    void reminderDueRule()
    {
        const QDateTime now(QDate(2026, 11, 30), QTime(9, 0));
        const auto task = [](const QString &id, const QDateTime &start, bool hasTime, const QDateTime &deadline = {},
                             bool deadlineHasTime = false) {
            Task t;
            t.id = id;
            t.title = id;
            t.start = start;
            t.startHasTime = hasTime;
            t.deadline = deadline;
            t.deadlineHasTime = deadlineHasTime;
            return t;
        };
        const QDate day = now.date();
        Task done = task(QStringLiteral("done"), now, true);
        done.status = Task::Status::Done;
        const QList<Task> tasks = {
            task(QStringLiteral("soon"), now.addSecs(5 * 60), true),            // 09:05
            task(QStringLiteral("started"), now.addSecs(-30 * 60), true),       // 08:30
            task(QStringLiteral("over"), now.addSecs(-61 * 60), true),          // 07:59
            done,
            task(QStringLiteral("today"), QDateTime(day, QTime(0, 0)), false),
            task(QStringLiteral("tomorrow"), QDateTime(day.addDays(1), QTime(0, 0)), false),
            task(QStringLiteral("deadline"), {}, false, QDateTime(day, QTime(0, 0)), false),
            task(QStringLiteral("early"), {}, false, QDateTime(day, QTime(7, 0)), true),
        };
        const auto keys = [](const QList<Reminders::Due> &due) {
            QStringList out;
            for (const Reminders::Due &d : due)
                out << d.task.id + QLatin1Char('/') + d.kind;
            return out;
        };
        QCOMPARE(keys(Reminders::due(tasks, now, 0, 8, {})),
                 (QStringList{"started/start", "today/day", "deadline/deadline", "early/deadline"}));
        QCOMPARE(keys(Reminders::due(tasks, now, 10, 8, {})),
                 (QStringList{"soon/start", "started/start", "today/day", "deadline/deadline", "early/deadline"}));
        // Before the morning hour only the early deadline (by its own time)
        // and the starts; with the morning off, none of the day's ones.
        QCOMPARE(keys(Reminders::due(tasks, now, 0, 10, {})), (QStringList{"started/start", "early/deadline"}));
        QCOMPARE(keys(Reminders::due(tasks, now, 0, -1, {})), (QStringList{"started/start"}));

        const QSet<QString> sent{Store::reminderKey(QStringLiteral("started"), QStringLiteral("start"), QStringLiteral("2026-11-30T08:30"))};
        QVERIFY(Reminders::due(tasks, now, 0, -1, sent).first().notified);
        QList<Task> moved = tasks;
        moved[1].start = now.addSecs(-20 * 60);
        QVERIFY(!Reminders::due(moved, now, 0, -1, sent).first().notified);

        // The body is the time and the project, with markup escaped.
        Reminders::Due item{tasks[1], QStringLiteral("start"), {}, now, false};
        item.task.project = QStringLiteral("<b>Client A</b> & co");
        ConventionGuard guard(DateConvention{});
        QCOMPARE(Reminders::body(item), QStringLiteral("Starts at 08:30 · &lt;b&gt;Client A&lt;/b&gt; &amp; co"));
    }

    // A fake tool in `dir` that appends its arguments, one per line and an
    // "--end--" line, to <dir>/<name>.log; `extra` is more shell after that.
    static QString fakeTool(const QString &dir, const QString &name, const QByteArray &extra = "exit 0\n")
    {
        const QString log = QDir(dir).filePath(name + QStringLiteral(".log"));
        QFile f(QDir(dir).filePath(name));
        if (!f.open(QIODevice::WriteOnly))
            return {};
        f.write("#!/bin/sh\nfor a in \"$@\"; do printf '%s\\n' \"$a\" >> '" + log.toUtf8() + "'; done\n"
                "printf -- '--end--\\n' >> '" + log.toUtf8() + "'\n" + extra);
        f.close();
        f.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        return log;
    }

    static QList<QStringList> toolCalls(const QString &log)
    {
        QFile f(log);
        QList<QStringList> calls{{}};
        if (!f.open(QIODevice::ReadOnly))
            return {};
        for (const QString &line : QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts)) {
            if (line == QLatin1String("--end--"))
                calls.append(QStringList());
            else
                calls.last() << line;
        }
        calls.removeLast();
        return calls;
    }

    // due --notify sends each due reminder once, as argv to the notifier
    // (never a shell), records it after sending, and stays silent on the
    // next run; a failed send is tried again, a new start time re-arms the
    // reminder and done disarms it.
    void dueNotifyIsIdempotentAndRearms()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("r.db"));
        const QString tools = dir.filePath(QStringLiteral("tools"));
        QDir().mkpath(tools);
        // Fails while the file "down" exists.
        const QString log = fakeTool(tools, QStringLiteral("busctl"),
                                     "[ -e '" + dir.filePath(QStringLiteral("down")).toUtf8() + "' ] && exit 1\nexit 0\n");
        const QHash<QString, QString> env{{QStringLiteral("PATH"), tools + QLatin1Char(':') + qEnvironmentVariable("PATH")}};
        const QString title = QStringLiteral("-u critical $(touch %1) <a href=\"https://example.com\">Call</a>")
                                  .arg(dir.filePath(QStringLiteral("pwned")));
        const QTime start = QTime::currentTime().addSecs(-60);
        if (start > QTime::currentTime())
            QSKIP("just after midnight: no start time today has come yet");
        int code = -1;
        QString err;
        const QString created = runOmaplan(db, {QStringLiteral("new"), QStringLiteral("--json"), QStringLiteral("--title"), title,
                                                QStringLiteral("--project"), QStringLiteral("<i>Client A</i>"), QStringLiteral("--start"),
                                                start.toString(QStringLiteral("HH:mm"))}, &code, &err, env);
        QVERIFY2(code == 0, qPrintable(err));
        const QString id = QJsonDocument::fromJson(created.toUtf8()).object()["task"].toObject()["id"].toString();
        const auto notify = [&] {
            return QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("due"), QStringLiteral("--notify"), QStringLiteral("--json")},
                                                      &code, &err, env).toUtf8()).object();
        };

        // The notifier fails: exit 1, nothing recorded.
        writeFile(dir.filePath(QStringLiteral("down")), "", 0600);
        QCOMPARE(notify()["sent"].toArray().size(), 0);
        QCOMPARE(code, 1);
        QVERIFY2(err.contains(QStringLiteral("notifier")), qPrintable(err));
        QFile::remove(dir.filePath(QStringLiteral("down")));

        QJsonObject run = notify();
        QVERIFY2(code == 0, qPrintable(err));
        QCOMPARE(run["sent"].toArray(), QJsonArray{id});
        QList<QStringList> calls = toolCalls(log);
        QCOMPARE(calls.size(), 2);
        const QString clock = start.toString(QStringLiteral("HH:mm"));
        QCOMPARE(calls.last(), (QStringList{"--user", "--", "call", "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
                                            "org.freedesktop.Notifications", "Notify", "susssasa{sv}i", "Omaplan", "0", "omaplan",
                                            title, QStringLiteral("Starts at %1 · &lt;i&gt;Client A&lt;/i&gt;").arg(clock),
                                            "0", "1", "urgency", "y", "1", "-1"}));
        QVERIFY(!QFileInfo::exists(dir.filePath(QStringLiteral("pwned"))));

        // Silent the second time; still listed as due, and as notified.
        run = notify();
        QCOMPARE(code, 0);
        QCOMPARE(run["sent"].toArray().size(), 0);
        QVERIFY(run["due"].toArray().first().toObject()["notified"].toBool());
        QCOMPARE(toolCalls(log).size(), 2);

        // A new start time is a new reminder; done ends it.
        runOmaplan(db, {QStringLiteral("edit"), id, QStringLiteral("--start"), QTime::currentTime().toString(QStringLiteral("HH:mm"))},
                   &code, &err, env);
        QCOMPARE(code, 0);
        QCOMPARE(notify()["sent"].toArray(), QJsonArray{id});
        QCOMPARE(toolCalls(log).size(), 3);
        runOmaplan(db, {QStringLiteral("done"), id}, &code, &err, env);
        run = notify();
        QCOMPARE(run["due"].toArray().size(), 0);
        QCOMPARE(toolCalls(log).size(), 3);
        // Sending is no change to the plan: undo reverts the done, not a reminder.
        runOmaplan(db, {QStringLiteral("undo")}, &code, &err, env);
        QCOMPARE(code, 0);
        QVERIFY(runOmaplan(db, {QStringLiteral("show"), id, QStringLiteral("--json")}, &code, &err, env).contains(QStringLiteral("\"todo\"")));
    }

    // reminders install writes exactly these two units for the running
    // binary and enables the timer; status and doctor see it; uninstall
    // disables it and removes what install wrote, and nothing else.
    void remindersInstallUninstallRoundTrip()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("plan.db"));
        const QString tools = dir.filePath(QStringLiteral("tools"));
        const QString config = dir.filePath(QStringLiteral("xdg"));
        QDir().mkpath(tools);
        QHash<QString, QString> env{{QStringLiteral("PATH"), tools + QLatin1Char(':') + qEnvironmentVariable("PATH")},
                                    {QStringLiteral("XDG_CONFIG_HOME"), config}};
        int code = -1;
        QString err;
        const QString units = config + QStringLiteral("/systemd/user");

        // Without systemctl nothing is written.
        runOmaplan(db, {QStringLiteral("reminders"), QStringLiteral("install")}, &code, &err, env);
        QCOMPARE(code, 1);
        QVERIFY(!QFileInfo::exists(units));

        const QString log = fakeTool(tools, QStringLiteral("systemctl"),
                                     "case \"$2\" in is-enabled) echo enabled;; is-active) echo active;; esac\nexit 0\n");
        fakeTool(tools, QStringLiteral("busctl"));
        runOmaplan(db, {QStringLiteral("reminders"), QStringLiteral("install")}, &code, &err, env);
        QVERIFY2(code == 0, qPrintable(err));
        const QString binary = QFileInfo(QCoreApplication::applicationDirPath() + QStringLiteral("/../omaplan")).canonicalFilePath();
        const auto read = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
        };
        const QString marker = QStringLiteral("# Written by `omaplan reminders install`; `omaplan reminders uninstall` removes it.\n");
        QCOMPARE(read(units + QStringLiteral("/omaplan-reminders.service")),
                 marker + QStringLiteral("[Unit]\nDescription=Omaplan reminders: notify when a task is due\n\n[Service]\n"
                                         "Type=oneshot\nExecStart=%1 --db %2 due --notify\n").arg(binary, db));
        QCOMPARE(read(units + QStringLiteral("/omaplan-reminders.timer")),
                 marker + QStringLiteral("[Unit]\nDescription=Run Omaplan reminders every minute\n\n[Timer]\n"
                                         "OnCalendar=minutely\nAccuracySec=10s\nPersistent=true\n\n[Install]\n"
                                         "WantedBy=timers.target\n"));
        QCOMPARE(toolCalls(log), (QList<QStringList>{{"--user", "daemon-reload"},
                                                     {"--user", "enable", "--now", "omaplan-reminders.timer"},
                                                     {"--user", "is-enabled", "omaplan-reminders.timer"},
                                                     {"--user", "is-active", "omaplan-reminders.timer"}}));

        const QJsonObject status = QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("reminders"), QStringLiteral("status"),
                                                                           QStringLiteral("--json")}, &code, &err, env).toUtf8()).object();
        QCOMPARE(code, 0);
        QVERIFY(status["installed"].toBool());
        QVERIFY(status["enabled"].toBool());
        QVERIFY(status["active"].toBool());
        const QJsonObject report = QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("doctor"), QStringLiteral("--json")},
                                                                      &code, &err, env).toUtf8()).object();
        for (const QJsonValue &row : report["checks"].toArray())
            if (row.toObject()["name"] == QStringLiteral("reminders") || row.toObject()["name"] == QStringLiteral("notifier"))
                QVERIFY2(row.toObject()["status"] == QStringLiteral("ok"), qPrintable(row.toObject()["detail"].toString()));

        // A unit of the same name the user wrote is not ours to remove.
        QFile::remove(log);
        writeFile(units + QStringLiteral("/omaplan-reminders.service"), "[Service]\nExecStart=/bin/true\n", 0644);
        runOmaplan(db, {QStringLiteral("reminders"), QStringLiteral("uninstall")}, &code, &err, env);
        QVERIFY2(code == 0, qPrintable(err));
        QVERIFY(!QFileInfo::exists(units + QStringLiteral("/omaplan-reminders.timer")));
        QCOMPARE(read(units + QStringLiteral("/omaplan-reminders.service")), QStringLiteral("[Service]\nExecStart=/bin/true\n"));
        QCOMPARE(toolCalls(log), (QList<QStringList>{{"--user", "disable", "--now", "omaplan-reminders.timer"},
                                                     {"--user", "daemon-reload"}}));
        // Uninstalled is uninstalled: again changes nothing.
        runOmaplan(db, {QStringLiteral("reminders"), QStringLiteral("uninstall")}, &code, &err, env);
        QCOMPARE(code, 0);
        QCOMPARE(toolCalls(log).size(), 2);
        const QJsonObject off = QJsonDocument::fromJson(runOmaplan(db, {QStringLiteral("reminders"), QStringLiteral("status"),
                                                                        QStringLiteral("--json")}, &code, &err, env).toUtf8()).object();
        QVERIFY(!off["installed"].toBool());

        // ExecStart words that systemd would split or expand are quoted.
        QCOMPARE(Reminders::execWord(QStringLiteral("/opt/my apps/omaplan")), QStringLiteral("\"/opt/my apps/omaplan\""));
        QCOMPARE(Reminders::execWord(QStringLiteral("/tmp/100%\"$HOME\\x")), QStringLiteral("\"/tmp/100%%\\\"$$HOME\\\\x\""));
    }

    // The reminder settings are ordinary settings: listed, validated, and an
    // agent may set them (they only time the user's own reminders).
    void reminderSettings()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath(QStringLiteral("config.toml"));
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        QVERIFY(Actions::configSet(QStringLiteral("reminders.lead_minutes"), QStringLiteral("10"), Actions::Caller::Agent).ok);
        QVERIFY(Actions::configSet(QStringLiteral("reminders.morning"), QStringLiteral("off"), Actions::Caller::Agent).ok);
        QVERIFY(!Actions::configSet(QStringLiteral("reminders.lead_minutes"), QStringLiteral("soon")).ok);
        QVERIFY(!Actions::configSet(QStringLiteral("reminders.morning"), QStringLiteral("25")).ok);
        const AppConfig config = AppConfig::load(cfg);
        QCOMPARE(config.reminderLeadMinutes, 10);
        QCOMPARE(config.reminderMorningHour, -1);
        QFile f(cfg);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(f.readAll()), QStringLiteral("[reminders]\nlead_minutes = 10\nmorning = \"off\"\n"));
        QVERIFY(Actions::configList().text.contains(QStringLiteral("reminders.lead_minutes = 10")));
        qputenv("OMAPLAN_CONFIG", "");
        QCOMPARE(AppConfig::load(cfg + QStringLiteral(".none")).reminderLeadMinutes, 0);
        QCOMPARE(AppConfig::load(cfg + QStringLiteral(".none")).reminderMorningHour, 8);
    }

    // A stored value that today's rules reject (here a long project) does
    // not lock the task: its other fields stay editable.
    void aTaskWithALegacyValueStaysEditable()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        Task task;
        task.title = QStringLiteral("Blog");
        const QString id = actions.create(task, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();
        QSqlQuery q(store.database());
        QVERIFY(q.prepare(QStringLiteral("UPDATE tasks SET project=? WHERE id=?")));
        q.addBindValue(QString(150, QLatin1Char('p')));
        q.addBindValue(id);
        QVERIFY(q.exec());

        const ActionResult done = actions.setDone(id, true, QStringLiteral("cli"));
        QVERIFY2(done.ok, qPrintable(done.error));
        QJsonObject patch;
        patch["title"] = QStringLiteral("Blog post");
        const ActionResult edited = actions.update(id, patch, QStringLiteral("cli"));
        QVERIFY2(edited.ok, qPrintable(edited.error));
        // A new invalid value is still refused.
        patch = QJsonObject{{"project", QString(120, QLatin1Char('q'))}};
        QVERIFY(!actions.update(id, patch, QStringLiteral("cli")).ok);
    }

    void dateConventionsFollowLanguageAndConfig()
    {
        // Danish and (British) English: D/M, 12.12 is a time, Monday, 24 h.
        const DateConvention da = DateConvention::forLanguage("da");
        QVERIFY(da.dayFirst && da.dottedIsTime && da.weekStart == 1 && da.clock24);
        QVERIFY(DateConvention::forLanguage("en") == da);
        // [dates] overrides key by key; empty keeps the language's.
        AppConfig config;
        config.dateOrder = "mdy";
        config.clock = "12h";
        const DateConvention us = DateConvention::resolve(config, "en");
        QVERIFY(!us.dayFirst && us.dottedIsTime && us.weekStart == 1 && !us.clock24);
        config.weekStart = "sunday";
        config.dateDotted = "date";
        const DateConvention all = DateConvention::resolve(config, "da");
        QCOMPARE(all.weekStart, 7);
        QVERIFY(!all.dottedIsTime);
        QCOMPARE(all.weekStartOf(QDate(2026, 11, 25)), QDate(2026, 11, 22)); // Wednesday -> Sunday
        QCOMPARE(da.weekStartOf(QDate(2026, 11, 22)), QDate(2026, 11, 16));  // Sunday -> Monday before
    }

    void dateParsingFollowsTheConvention()
    {
        const QDate today(2026, 11, 23); // Monday
        QDateTime out;
        bool hasTime = false;
        QString error;
        DateConvention c;

        {
            ConventionGuard guard(c); // the default: Danish
            QVERIFY(Actions::parseDateTime("12/11", today, &out, &hasTime, &error));
            QCOMPARE(out.date(), QDate(2027, 11, 12));
            QVERIFY(Actions::parseDateTime("12.12", today, &out, &hasTime, &error));
            QCOMPARE(out, QDateTime(today, QTime(12, 12)));
            QVERIFY(hasTime);
            // "12.12." with the final dot is a date in every convention.
            QVERIFY(Actions::parseDateTime("12.12.", today, &out, &hasTime, &error));
            QCOMPARE(out.date(), QDate(2026, 12, 12));
            QVERIFY(!hasTime);
            QVERIFY(Actions::parseDateTime("fredag 14.30", today, &out, &hasTime, &error));
            QCOMPARE(out, QDateTime(QDate(2026, 11, 27), QTime(14, 30)));
            // 2pm in any language and convention.
            QVERIFY(Actions::parseDateTime("tomorrow 2pm", today, &out, &hasTime, &error));
            QCOMPARE(out, QDateTime(today.addDays(1), QTime(14, 0)));
            QVERIFY(Actions::parseDateTime("friday at 12:30 am", today, &out, &hasTime, &error));
            QCOMPARE(out.time(), QTime(0, 30));
            QVERIFY(Actions::parseDateTime("12 pm", today, &out, &hasTime, &error));
            QCOMPARE(out.time(), QTime(12, 0));
            QVERIFY(!Actions::parseDateTime("14pm", today, &out, &hasTime, &error));
        }
        {
            c.dayFirst = false; // M/D
            ConventionGuard guard(c);
            QVERIFY(Actions::parseDateTime("12/11", today, &out, &hasTime, &error));
            QCOMPARE(out.date(), QDate(2026, 12, 11));
            QVERIFY(Actions::parseDateTime("11/30 9:15", today, &out, &hasTime, &error));
            QCOMPARE(out, QDateTime(QDate(2026, 11, 30), QTime(9, 15)));
            QVERIFY(!Actions::parseDateTime("30/11", today, &out, &hasTime, &error)); // month 30
        }
        {
            c = DateConvention();
            c.dottedIsTime = false; // 12.12 is a date
            ConventionGuard guard(c);
            QVERIFY(Actions::parseDateTime("12.12", today, &out, &hasTime, &error));
            QCOMPARE(out.date(), QDate(2026, 12, 12));
            QVERIFY(!hasTime);
            QVERIFY(Actions::parseDateTime("24.12 14:30", today, &out, &hasTime, &error));
            QCOMPARE(out, QDateTime(QDate(2026, 12, 24), QTime(14, 30)));
            // A time with a colon stays a time.
            QVERIFY(Actions::parseDateTime("fredag 14:30", today, &out, &hasTime, &error));
            QCOMPARE(out.time(), QTime(14, 30));
            // A dotted value that cannot be a date (month 30), or one after a
            // time prefix or before am/pm, is still a time.
            QVERIFY2(Actions::parseDateTime("fredag 14.30", today, &out, &hasTime, &error), qPrintable(error));
            QCOMPARE(out, QDateTime(QDate(2026, 11, 27), QTime(14, 30)));
            QVERIFY2(Actions::parseDateTime("fredag kl. 10.15", today, &out, &hasTime, &error), qPrintable(error));
            QCOMPARE(out, QDateTime(QDate(2026, 11, 27), QTime(10, 15)));
            QVERIFY2(Actions::parseDateTime("tomorrow 2.30 p.m.", today, &out, &hasTime, &error), qPrintable(error));
            QCOMPARE(out, QDateTime(today.addDays(1), QTime(14, 30)));
            QVERIFY(Actions::parseDateTime("tomorrow at 9.05", today, &out, &hasTime, &error));
            QCOMPARE(out.time(), QTime(9, 5));
            // ...but a value that can be a date stays one.
            QVERIFY(Actions::parseDateTime("10.12", today, &out, &hasTime, &error));
            QCOMPARE(out.date(), QDate(2026, 12, 10));
            QVERIFY(!hasTime);
            QCOMPARE(annotateDates("deadline 24.12", today), QStringLiteral("deadline 24.12 [Thursday 2026-12-24]"));
            QCOMPARE(annotateDates("ring kl. 14.30", today), QStringLiteral("ring kl. 14.30 [14:30]"));
            // N2: after a date, a last dotted value is its time.
            QVERIFY2(Actions::parseDateTime("12.12 10.05", today, &out, &hasTime, &error), qPrintable(error));
            QCOMPARE(out, QDateTime(QDate(2026, 12, 12), QTime(10, 5)));
            QVERIFY2(Actions::parseDateTime("friday 9.05", today, &out, &hasTime, &error), qPrintable(error));
            QCOMPARE(out, QDateTime(QDate(2026, 11, 27), QTime(9, 5)));
            QVERIFY2(Actions::parseDateTime("tomorrow 10.12", today, &out, &hasTime, &error), qPrintable(error));
            QCOMPARE(out, QDateTime(today.addDays(1), QTime(10, 12)));
            // Month/day: 14 cannot be a month, so 14.30 is a time; 3.04 can be a date.
            c.dayFirst = false;
            ConventionGuard mdy(c);
            QVERIFY(Actions::parseDateTime("14.30", today, &out, &hasTime, &error));
            QCOMPARE(out.time(), QTime(14, 30));
            QVERIFY(Actions::parseDateTime("3.04", today, &out, &hasTime, &error));
            QVERIFY(!hasTime);
        }
        {
            c = DateConvention();
            c.weekStart = 7; // Sunday
            ConventionGuard guard(c);
            QVERIFY(Actions::parseDateTime("next week", today, &out, &hasTime, &error));
            QCOMPARE(out.date(), QDate(2026, 11, 29)); // Sunday
            // In a period (a filter) "saturday" is this week's: Sunday 22 to Saturday 28.
            QDate filter;
            QVERIFY(Actions::parseFilterDate("sunday", today, &filter, &error));
            QCOMPARE(filter, QDate(2026, 11, 22));
            QVERIFY(Actions::parseFilterDate("saturday", today, &filter, &error));
            QCOMPARE(filter, QDate(2026, 11, 28));
        }
        // The annotation follows the default convention too.
        QCOMPARE(annotateDates("ring kl. 14.30", today), QStringLiteral("ring kl. 14.30 [14:30]"));
        QCOMPARE(annotateDates("call at 3pm", today), QStringLiteral("call at 3pm [15:00]"));
    }

    void planModelAndProxies()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        PlanModel model(&store);
        OverviewModel overview;
        CalendarModel calendar;
        PlanListModel list;
        GanttModel gantt;
        overview.setSourceModel(&model);
        calendar.setSourceModel(&model);
        list.setSourceModel(&model);
        gantt.setSourceModel(&model);

        const QDate today = QDateTime::currentDateTime().date();
        Task overdue;
        overdue.title = QStringLiteral("Forfalden");
        overdue.deadline = QDateTime(today.addDays(-2), QTime(0, 0));
        overdue.status = Task::Status::Todo;
        Task todayTask;
        todayTask.title = QStringLiteral("I dag");
        todayTask.start = QDateTime(today, QTime(9, 0));
        todayTask.startHasTime = true;
        todayTask.durationMinutes = 60;
        Task later;
        later.title = QStringLiteral("Om 10 dage");
        later.start = QDateTime(today.addDays(10), QTime(0, 0));
        Task unscheduled;
        unscheduled.title = QStringLiteral("Uden dato");
        overdue.id = actions.create(overdue, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();
        QVERIFY(actions.create(todayTask, QStringLiteral("cli")).ok);
        QVERIFY(actions.create(later, QStringLiteral("cli")).ok);
        QVERIFY(actions.create(unscheduled, QStringLiteral("cli")).ok);
        QVERIFY(!overdue.id.isEmpty());

        model.reload();
        QCOMPARE(model.rowCount(), 4);
        QCOMPARE(model.data(model.index(0, 0), PlanModel::TitleRole).toString().isEmpty(), false);
        QVERIFY(model.data(model.index(0, 0), PlanModel::IdRole).toString().length() > 0);

        // Overview: overdue first, then today..+7d; the task 10 days out is excluded.
        QCOMPARE(overview.rowCount(), 3);
        QCOMPARE(overview.data(overview.index(0, 0), PlanModel::TitleRole).toString(), QStringLiteral("Forfalden"));

        // Calendar range filters by effective date.
        calendar.setRange(today, today.addDays(7));
        // Only "I dag": the overdue task is two days back, and the undated
        // task (whose effective date is its creation day) is not a
        // calendar entry.
        QCOMPARE(calendar.rowCount(), 1);
        calendar.setRange(today.addDays(8), today.addDays(12));
        QCOMPARE(calendar.rowCount(), 1);
        QCOMPARE(calendar.data(calendar.index(0, 0), PlanModel::TitleRole).toString(), QStringLiteral("Om 10 dage"));

        // List has everything, undone first.
        QCOMPARE(list.rowCount(), 4);
        QCOMPARE(list.data(list.index(0, 0), PlanModel::StatusRole).toString(), QStringLiteral("todo"));

        // Gantt: tasks with a start or a deadline (the deadline-only one is a
        // mark), sorted by where they begin.
        QCOMPARE(gantt.rowCount(), 3);
        QCOMPARE(gantt.data(gantt.index(0, 0), PlanModel::TitleRole).toString(), QStringLiteral("Forfalden"));
        QVERIFY(gantt.data(gantt.index(1, 0), PlanModel::StartRole).toDateTime()
                < gantt.data(gantt.index(2, 0), PlanModel::StartRole).toDateTime());

        // Mutating through actions emits planChanged and a reload sees it.
        QSignalSpy spy(&actions, &Actions::planChanged);
        QVERIFY(actions.setDone(overdue.id, true, QStringLiteral("gui")).ok);
        QCOMPARE(spy.count(), 1);
        model.reload();
        // A done task from the past has left the agenda (it is no longer
        // overdue, and its day is gone).
        QCOMPARE(overview.rowCount(), 2);
        QCOMPARE(actions.show(overdue.id).payload["task"].toObject()["status"].toString(), QStringLiteral("done"));
        // A still-todo task with a past deadline sorts before everything else.
        QVERIFY(actions.setDone(overdue.id, false, QStringLiteral("gui")).ok);
        model.reload();
        QCOMPARE(overview.data(overview.index(0, 0), PlanModel::TitleRole).toString(), QStringLiteral("Forfalden"));
    }

    // The timeline's span rule (taskSpan): the duration is the work; without
    // one a deadline on a later day is the end; a later deadline is a mark.
    void timelineSpanRule()
    {
        const QDate mon(2026, 11, 23);
        auto task = [&](QDateTime start, bool startTime, int duration, QDateTime deadline, bool deadlineTime) {
            Task t;
            t.start = start;
            t.startHasTime = startTime;
            t.durationMinutes = duration;
            t.deadline = deadline;
            t.deadlineHasTime = deadlineTime;
            return taskSpan(t);
        };
        const QDateTime midnight(mon, QTime(0, 0));
        // Timed with a duration, also over several days.
        TaskSpan s = task(QDateTime(mon, QTime(9, 0)), true, 90, {}, false);
        QCOMPARE(s.end, QDateTime(mon, QTime(10, 30)));
        QVERIFY(!s.allDay && !s.toDeadline && !s.mark.isValid());
        s = task(QDateTime(mon, QTime(8, 0)), true, 3000, {}, false);
        QCOMPARE(s.end, QDateTime(mon.addDays(2), QTime(10, 0)));
        // Timed without a duration: 30 minutes; to a later day's deadline.
        QCOMPARE(task(QDateTime(mon, QTime(9, 0)), true, 0, {}, false).end, QDateTime(mon, QTime(9, 30)));
        s = task(QDateTime(mon, QTime(9, 0)), true, 0, QDateTime(mon.addDays(2), QTime(12, 0)), true);
        QVERIFY(s.toDeadline);
        QCOMPARE(s.end, QDateTime(mon.addDays(2), QTime(12, 0)));
        QVERIFY(!s.mark.isValid());
        // Whole days: one by default, the duration in days rounded up, a
        // date-only deadline counts to the end of its day (Monday to Friday = 5 days).
        s = task(midnight, false, 0, {}, false);
        QVERIFY(s.allDay);
        QCOMPARE(s.end, QDateTime(mon.addDays(1), QTime(0, 0)));
        QCOMPARE(task(midnight, false, 180, {}, false).end, QDateTime(mon.addDays(1), QTime(0, 0)));
        QCOMPARE(task(midnight, false, 2880, {}, false).end, QDateTime(mon.addDays(2), QTime(0, 0)));
        QCOMPARE(task(midnight, false, 2881, {}, false).end, QDateTime(mon.addDays(3), QTime(0, 0)));
        s = task(midnight, false, 0, QDateTime(mon.addDays(4), QTime(0, 0)), false);
        QVERIFY(s.toDeadline);
        QCOMPARE(s.end, QDateTime(mon.addDays(5), QTime(0, 0)));
        // ... also when the deadline has a time: whole days, and no mark.
        s = task(midnight, false, 0, QDateTime(mon.addDays(4), QTime(12, 0)), true);
        QCOMPARE(s.end, QDateTime(mon.addDays(5), QTime(0, 0)));
        QVERIFY(!s.mark.isValid());
        // A duration wins; the later deadline becomes a mark.
        s = task(QDateTime(mon, QTime(10, 0)), true, 120, QDateTime(mon.addDays(2), QTime(0, 0)), false);
        QVERIFY(!s.toDeadline);
        QCOMPARE(s.end, QDateTime(mon, QTime(12, 0)));
        QCOMPARE(s.mark, QDateTime(mon.addDays(2), QTime(0, 0)));
        QVERIFY(s.markAllDay);
        // A deadline inside the bar is no mark; a deadline on the same day as a
        // timed start without a duration is a mark after the 30 minutes.
        QVERIFY(!task(midnight, false, 2880, QDateTime(mon, QTime(17, 0)), true).mark.isValid());
        s = task(QDateTime(mon, QTime(9, 0)), true, 0, QDateTime(mon, QTime(17, 0)), true);
        QVERIFY(!s.toDeadline);
        QCOMPARE(s.mark, QDateTime(mon, QTime(17, 0)));
        // Only a deadline: just the mark.
        s = task({}, false, 0, QDateTime(mon, QTime(0, 0)), false);
        QVERIFY(!s.start.isValid());
        QCOMPARE(s.mark, midnight);
        QVERIFY(!task({}, false, 60, {}, false).mark.isValid());
    }

    // A day's planned work (dayLoad): the durations of the open tasks that
    // start on it; tasks without a duration are counted, not timed; done
    // tasks, deadlines and stretches of whole days add nothing.
    void dayLoadCountsOpenWorkStartingThatDay()
    {
        const QDate mon(2026, 11, 23);
        auto task = [](QDateTime start, bool startTime, int duration) {
            Task t;
            t.start = start;
            t.startHasTime = startTime;
            t.durationMinutes = duration;
            return t;
        };
        QList<Task> tasks{task(QDateTime(mon, QTime(9, 0)), true, 90),
                          task(QDateTime(mon, QTime(0, 0)), false, 120), // a date with a duration
                          task(QDateTime(mon, QTime(13, 0)), true, 0),
                          task(QDateTime(mon, QTime(0, 0)), false, 0),   // all day, no duration
                          task(QDateTime(mon, QTime(0, 0)), false, 2 * 24 * 60),
                          task(QDateTime(mon.addDays(1), QTime(9, 0)), true, 45)};
        Task done = task(QDateTime(mon, QTime(15, 0)), true, 60);
        done.status = Task::Status::Done;
        Task deadlineOnly;
        deadlineOnly.deadline = QDateTime(mon, QTime(12, 0));
        deadlineOnly.deadlineHasTime = true;
        tasks << done << deadlineOnly;
        DayLoad load = dayLoad(tasks, mon);
        QCOMPARE(load.minutes, 210);
        QCOMPARE(load.unsized, 2);
        load = dayLoad(tasks, mon.addDays(1));
        QCOMPARE(load.minutes, 45);
        QCOMPARE(load.unsized, 0);
        load = dayLoad(tasks, mon.addDays(2));
        QCOMPARE(load.minutes, 0);
        QCOMPARE(load.unsized, 0);
    }

    // Timeline::layout for generated plans: no two tasks overlap in a lane,
    // titles are inside their bar exactly when they fit, never on top of their
    // own bar or mark, never off the axis, and shortened only when no side
    // has room for the whole title.
    void timelineLayoutKeepsTitlesReadable()
    {
        const Timeline::Geometry g{1000, 8, 8, 22};
        // The widest first: a quiet day, a busy day, and widths that force
        // every side and shortening.
        for (const int count : {1, 10, 40, 120}) {
            for (const double total : {150.0, 420.0, 1000.0, 2400.0}) {
                QRandomGenerator rng(quint32(count * 7919 + int(total)));
                Timeline::Geometry geo = g;
                geo.total = total;
                QList<Timeline::Item> items;
                for (int i = 0; i < count; ++i) {
                    Timeline::Item item;
                    const bool deadlineOnly = rng.bounded(8) == 0;
                    item.barStart = rng.bounded(total);
                    item.barEnd = deadlineOnly ? item.barStart
                                               : std::min(total, item.barStart + 6 + rng.bounded(total / 3));
                    if (deadlineOnly || rng.bounded(5) == 0) {
                        const double c = std::min(total - 7, item.barEnd + 7 + (deadlineOnly ? 0 : rng.bounded(total / 4)));
                        if (c - 7 >= item.barEnd) {
                            item.hasMark = true;
                            item.markStart = c - 7;
                            item.markEnd = c + 7;
                            if (deadlineOnly)
                                item.barStart = item.barEnd = item.markStart;
                        }
                    }
                    if (deadlineOnly && !item.hasMark)
                        continue;
                    item.labelWidth = 30 + rng.bounded(400);
                    items << item;
                }
                const QList<Timeline::Placement> placed = Timeline::layout(items, geo);
                QCOMPARE(placed.size(), items.size());
                const QString at = QStringLiteral("%1 tasks over %2: ").arg(items.size()).arg(total);
                QHash<int, QList<int>> lanes;
                for (int i = 0; i < items.size(); ++i) {
                    const Timeline::Item &it = items[i];
                    const Timeline::Placement &p = placed[i];
                    lanes[p.lane] << i;
                    const bool fits = it.labelWidth + 2 * geo.pad <= it.barEnd - it.barStart;
                    QVERIFY2((p.side == Timeline::Side::Inside && !p.shortened) == fits, qPrintable(at + "inside iff it fits"));
                    QVERIFY2(p.labelStart >= -1e-9 && p.labelStart + p.labelWidth <= total + 1e-9, qPrintable(at + "title off the axis"));
                    QVERIFY2(p.start <= std::min(it.barStart, p.labelStart) + 1e-9
                                 && p.end >= std::max({it.barEnd, it.hasMark ? it.markEnd : 0.0, p.labelStart + p.labelWidth}) - 1e-9,
                             qPrintable(at + "the occupied range covers bar, mark and title"));
                    if (p.side != Timeline::Side::Inside) {
                        const double ls = p.labelStart, le = p.labelStart + p.labelWidth;
                        QVERIFY2(le <= it.barStart + 1e-9 || ls >= it.barEnd - 1e-9, qPrintable(at + "a title on its own bar"));
                        if (it.hasMark && p.labelWidth > 0)
                            QVERIFY2(le <= it.markStart + 1e-9 || ls >= it.markEnd - 1e-9, qPrintable(at + "a title on its mark"));
                    } else {
                        QVERIFY2(p.labelStart >= it.barStart + geo.pad - 1e-9
                                     && p.labelStart + p.labelWidth <= it.barEnd - geo.pad + 1e-9,
                                 qPrintable(at + "a title inside runs out of its bar"));
                    }
                    if (p.shortened) {
                        const double afterLimit = it.hasMark ? it.markStart - geo.gap : total;
                        QVERIFY2(it.barEnd + geo.gap + it.labelWidth > afterLimit
                                     && (!it.hasMark || it.markEnd + geo.gap + it.labelWidth > total)
                                     && it.barStart - geo.gap - it.labelWidth < 0,
                                 qPrintable(at + "shortened although a side had room"));
                        QVERIFY(p.labelWidth < it.labelWidth);
                    } else {
                        QCOMPARE(p.labelWidth, it.labelWidth);
                    }
                }
                for (const QList<int> &lane : std::as_const(lanes))
                    for (int a : lane)
                        for (int b : lane)
                            if (a != b)
                                QVERIFY2(placed[a].end + geo.spacing <= placed[b].start + 1e-6
                                             || placed[b].end + geo.spacing <= placed[a].start + 1e-6,
                                         qPrintable(at + QStringLiteral("tasks %1 and %2 overlap in lane %3").arg(a).arg(b).arg(placed[a].lane)));
            }
        }
        // The lanes are packed: a task that fits after another shares its lane.
        const QList<Timeline::Placement> two = Timeline::layout({{0, 100, false, 0, 0, 50}, {200, 300, false, 0, 0, 50}}, g);
        QCOMPARE(two[0].side, Timeline::Side::Inside);
        QCOMPARE(two[1].lane, 0);
        // A narrow bar: the title after it, and the next task moves down a
        // lane when it would run into that title.
        const QList<Timeline::Placement> narrow =
            Timeline::layout({{0, 10, false, 0, 0, 200}, {150, 400, false, 0, 0, 50}}, g);
        QCOMPARE(narrow[0].side, Timeline::Side::AfterBar);
        QCOMPARE(narrow[0].labelStart, 18.0);
        QCOMPARE(narrow[1].lane, 1);
        // At the right edge the title goes before the bar; with a mark, after the mark.
        QCOMPARE(Timeline::layout({{990, 1000, false, 0, 0, 200}}, g)[0].side, Timeline::Side::Before);
        QCOMPARE(Timeline::layout({{100, 110, true, 120, 134, 200}}, g)[0].side, Timeline::Side::AfterMark);
        QCOMPARE(Timeline::layout({{100, 110, true, 400, 414, 200}}, g)[0].side, Timeline::Side::AfterBar);
    }

    // The timeline's range: a span that began before it still shows; a
    // deadline-only task shows on its deadline's day.
    void ganttModelTakesSpansIntoTheRange()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        PlanModel model(&store);
        GanttModel gantt;
        gantt.setSourceModel(&model);
        const QDate mon(2026, 11, 23);
        auto add = [&](const QString &title, QDateTime start, bool hasTime, int duration, QDateTime deadline) {
            Task t;
            t.title = title;
            t.start = start;
            t.startHasTime = hasTime;
            t.durationMinutes = duration;
            t.deadline = deadline;
            QVERIFY(actions.create(t, QStringLiteral("cli")).ok);
        };
        add(QStringLiteral("Workshop week"), QDateTime(mon, QTime(0, 0)), false, 0, QDateTime(mon.addDays(4), QTime(0, 0)));
        add(QStringLiteral("Read the contract"), {}, false, 0, QDateTime(mon.addDays(2), QTime(0, 0)));
        add(QStringLiteral("Trip"), QDateTime(mon.addDays(-1), QTime(20, 0)), true, 24 * 60, {});
        add(QStringLiteral("Last week"), QDateTime(mon.addDays(-7), QTime(9, 0)), true, 60, {});
        add(QStringLiteral("Undated"), {}, false, 0, {});
        model.reload();
        auto titles = [&] {
            QStringList out;
            for (int r = 0; r < gantt.rowCount(); ++r)
                out << gantt.data(gantt.index(r, 0), PlanModel::TitleRole).toString();
            return out;
        };
        gantt.setFrom(mon.addDays(2));
        gantt.setTo(mon.addDays(2));
        QCOMPARE(titles(), QStringList({QStringLiteral("Workshop week"), QStringLiteral("Read the contract")}));
        gantt.setFrom(mon);
        gantt.setTo(mon);
        // Trip started on Sunday evening and runs into Monday.
        QCOMPARE(titles(), QStringList({QStringLiteral("Trip"), QStringLiteral("Workshop week")}));
        gantt.setFrom(mon.addDays(5));
        gantt.setTo(mon.addDays(6));
        QVERIFY(titles().isEmpty());
        gantt.setFrom(mon);
        gantt.setTo(mon.addDays(6));
        const QVariantMap week = gantt.data(gantt.index(1, 0), PlanModel::SpanRole).toMap();
        QCOMPARE(week.value("end").toDateTime(), QDateTime(mon.addDays(5), QTime(0, 0)));
        QVERIFY(week.value("toDeadline").toBool());
    }

    // ---- Fase 2: regression tests for the review fixes -------------------

    void redoIsRefusedAfterANewChange()
    {
        // Undo, then a new edit, then redo: the redo would overwrite the new
        // edit with stale data, so it must be refused.
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        Task task;
        task.title = QStringLiteral("A");
        const QString id = actions.create(task, QStringLiteral("gui")).payload["task"].toObject()["id"].toString();
        QJsonObject patch;
        patch["title"] = QStringLiteral("B");
        QVERIFY(actions.update(id, patch, QStringLiteral("gui")).ok);
        QVERIFY(actions.undo(QStringLiteral("gui")).ok); // back to A
        patch["title"] = QStringLiteral("C");
        QVERIFY(actions.update(id, patch, QStringLiteral("cli")).ok);
        const ActionResult redo = actions.redo(QStringLiteral("gui"));
        QVERIFY(!redo.ok);
        QCOMPARE(redo.error, QStringLiteral("Nothing to redo"));
        QCOMPARE(actions.show(id).payload["task"].toObject()["title"].toString(), QStringLiteral("C"));
    }

    void approveIsAtomicParsesEditedDatesAndUndoesInOneStep()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);

        // The user typed "fredag 10" over the engine's ISO date: it is parsed.
        const QJsonObject good = QJsonDocument::fromJson(R"({"tasks": [
            {"title": "Skriv blogindlæg", "start": "fredag 10", "project": "Blog"},
            {"title": "Ring til Kunde A", "start": "2026-12-01T09:30", "guessed": ["start"]},
            {"title": "Læs rapport", "deadline": "2026-12-03"}]})").object();
        const ActionResult ok = actions.approve(good, QString(), QStringLiteral("gui"));
        QVERIFY2(ok.ok, qPrintable(ok.error));
        QCOMPARE(ok.payload["count"].toInt(), 3);
        const QJsonObject friday = actions.show(ok.payload["stored"].toArray().at(0).toString()).payload["task"].toObject();
        QVERIFY(friday["start"].toString().endsWith(QStringLiteral("T10:00")));
        QCOMPARE(QDate::fromString(friday["start"].toString().left(10), Qt::ISODate).dayOfWeek(), 5);

        // One undo takes the whole approval back; one redo restores it.
        QVERIFY(actions.undo(QStringLiteral("gui")).ok);
        QCOMPARE(store.tasks(&error).size(), 0);
        QVERIFY(actions.redo(QStringLiteral("gui")).ok);
        QCOMPARE(store.tasks(&error).size(), 3);
        QVERIFY(actions.undo(QStringLiteral("gui")).ok); // and the redo is one step too
        QCOMPARE(store.tasks(&error).size(), 0);

        // An unreadable date in the last task stores nothing at all and
        // names the task and the problem.
        const QJsonObject bad = QJsonDocument::fromJson(R"({"tasks": [
            {"title": "Første"}, {"title": "Anden", "start": "engang"}]})").object();
        const ActionResult refused = actions.approve(bad, QString(), QStringLiteral("gui"));
        QVERIFY(!refused.ok);
        QVERIFY2(refused.error.contains(QStringLiteral("Anden")) && refused.error.contains(QStringLiteral("engang")),
                 qPrintable(refused.error));
        QCOMPARE(store.tasks(&error).size(), 0);
    }

    void transactionsTakeTheWriteLockUpFront()
    {
        // BEGIN IMMEDIATE: while one connection is inside a transaction (an
        // undo reading what to invert), another cannot commit underneath it.
        QTemporaryDir dir;
        const QString path = dir.filePath("t.db");
        Store a(path), b(path);
        QString error;
        QVERIFY(a.open(&error));
        QVERIFY(b.open(&error));
        QSqlQuery(b.database()).exec(QStringLiteral("PRAGMA busy_timeout=50"));
        QVERIFY(a.begin(&error));
        Task task;
        task.title = QStringLiteral("Fra B");
        QVERIFY(b.createTask(task, QStringLiteral("cli"), &error).isEmpty()); // locked
        QVERIFY(a.commit(&error));
        QVERIFY2(!b.createTask(task, QStringLiteral("cli"), &error).isEmpty(), qPrintable(error));
    }

    void cliAcceptsTheDanishFlagsAsHiddenAliases()
    {
        // The flags of 0.1 keep working (habits, older skill files),
        // but --help shows only the English ones.
        QTemporaryDir dir;
        Store store(dir.filePath("cli.db"));
        QString error;
        QVERIFY(store.open(&error));
        QString out, err;
        int code = 0;
        const QJsonObject created = cliJson(store, {QStringLiteral("new"), QStringLiteral("--titel"), QStringLiteral("Old habit"),
                                                     QStringLiteral("--noter"), QStringLiteral("n"), QStringLiteral("--projekt"),
                                                     QStringLiteral("Blog"), QStringLiteral("--prioritet"), QStringLiteral("2"),
                                                     QStringLiteral("--start"), QStringLiteral("2026-12-01 09:00"),
                                                     QStringLiteral("--varighed"), QStringLiteral("30"), QStringLiteral("--frist"),
                                                     QStringLiteral("2026-12-02"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        const QJsonObject task = created["task"].toObject();
        QCOMPARE(task["title"].toString(), QStringLiteral("Old habit"));
        QCOMPARE(task["notes"].toString(), QStringLiteral("n"));
        QCOMPARE(task["project"].toString(), QStringLiteral("Blog"));
        QCOMPARE(task["priority"].toInt(), 2);
        QCOMPARE(task["duration_minutes"].toInt(), 30);
        QCOMPARE(task["deadline"].toString(), QStringLiteral("2026-12-02"));
        const QJsonObject listed = cliJson(store, {QStringLiteral("list"), QStringLiteral("--fra"), QStringLiteral("2026-12-01"),
                                                    QStringLiteral("--til"), QStringLiteral("2026-12-01"), QStringLiteral("--json")},
                                           &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(listed["tasks"].toArray().size(), 1);
        QCOMPARE(cli(store, {QStringLiteral("summary"), QStringLiteral("--maaned")}, &out, &err), 0);
        QCOMPARE(cli(store, {QStringLiteral("summary"), QStringLiteral("--uge"), QStringLiteral("--month")}, &out, &err), 1);

        QCOMPARE(cli(store, {QStringLiteral("--help")}, &out, &err), 0);
        for (const char *flag : {"--titel", "--noter", "--projekt", "--prioritet", "--varighed", "--frist", "--fra", "--til",
                                 "--motor", "--ja", "--uge", "--maaned"})
            QVERIFY2(!out.contains(QString::fromLatin1(flag) + QLatin1Char(' '))
                         && !out.contains(QString::fromLatin1(flag) + QLatin1Char('|'))
                         && !out.contains(QString::fromLatin1(flag) + QLatin1Char(']')), flag);
        QVERIFY(out.contains(QStringLiteral("--title")));
        QVERIFY(out.contains(QStringLiteral("--yes")));
    }

    void cliFixes()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("cli.db"));
        QString error;
        QVERIFY(store.open(&error));
        QString out, err;
        int code = 0;

        // summary without a flag is this week (as the help says), not the month.
        const QJsonObject summary = cliJson(store, {QStringLiteral("summary"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        const QDate today = QDate::currentDate();
        QCOMPARE(summary["summary"].toObject()["from"].toString(),
                 today.addDays(1 - today.dayOfWeek()).toString(Qt::ISODate));

        const QString id = cliJson(store, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("X"),
                                           QStringLiteral("--json")}, &err, &code)["task"].toObject()["id"].toString();
        // move without quotes: `move <id> 2026-12-01 14:30` keeps the time.
        const QJsonObject moved = cliJson(store, {QStringLiteral("move"), id, QStringLiteral("2026-12-01"),
                                                   QStringLiteral("14:30"), QStringLiteral("--json")}, &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(moved["task"].toObject()["start"].toString(), QStringLiteral("2026-12-01T14:30"));

        // Garbage numbers and statuses are errors, not silent defaults.
        err.clear();
        QCOMPARE(cli(store, {QStringLiteral("edit"), id, QStringLiteral("--duration"), QStringLiteral("1t")}, &out, &err), 1);
        QVERIFY(err.contains(QStringLiteral("duration")));
        QCOMPARE(cli(store, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("Y"),
                             QStringLiteral("--priority"), QStringLiteral("høj")}, &out, &err), 1);
        QCOMPARE(cli(store, {QStringLiteral("edit"), id, QStringLiteral("--status"), QStringLiteral("færdig")}, &out, &err), 1);
        QCOMPARE(cliJson(store, {QStringLiteral("show"), id, QStringLiteral("--json")}, &err, &code)["task"].toObject()["status"].toString(),
                 QStringLiteral("todo"));
    }

    void updateRejectsUnknownFieldsAndKeepsDateOnlyDates()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        Task task;
        task.title = QStringLiteral("X");
        const QString id = actions.create(task, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();
        QJsonObject typo;
        typo["tilte"] = QStringLiteral("Y");
        QVERIFY(!actions.update(id, typo, QStringLiteral("mcp")).ok);
        // A date-only start whose text carries a time keeps its date instead
        // of becoming unscheduled.
        QJsonObject patch;
        patch["start"] = QStringLiteral("2026-12-01T10:00");
        const ActionResult r = actions.update(id, patch, QStringLiteral("mcp"));
        QVERIFY2(r.ok, qPrintable(r.error));
        QCOMPARE(r.payload["task"].toObject()["start"].toString(), QStringLiteral("2026-12-01"));
        // An unreadable date is an error.
        patch["start"] = QStringLiteral("fredag");
        QVERIFY(!actions.update(id, patch, QStringLiteral("mcp")).ok);
    }

    void overdueMeansPastStartOrDeadline()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        PlanModel model(&store);
        OverviewModel overview;
        overview.setSourceModel(&model);
        const QDate today = QDate::currentDate();

        Task pastStart; // started last month, never done: overdue
        pastStart.title = QStringLiteral("Glemt");
        pastStart.start = QDateTime(today.addDays(-30), QTime(0, 0));
        Task oldDone; // done long ago: not on the agenda
        oldDone.title = QStringLiteral("Klaret");
        oldDone.start = QDateTime(today.addDays(-20), QTime(0, 0));
        oldDone.status = Task::Status::Done;
        Task future; // deadline ahead, start in the past: not overdue
        future.title = QStringLiteral("I gang");
        future.start = QDateTime(today.addDays(-3), QTime(0, 0));
        future.deadline = QDateTime(today.addDays(3), QTime(0, 0));
        for (const Task &t : {pastStart, oldDone, future})
            QVERIFY(actions.create(t, QStringLiteral("cli")).ok);
        model.reload();

        QVERIFY(isOverdue(pastStart, today));
        QVERIFY(!isOverdue(future, today));
        QCOMPARE(overview.rowCount(), 2);
        QCOMPARE(overview.data(overview.index(0, 0), PlanModel::TitleRole).toString(), QStringLiteral("Glemt"));
        // summary counts overdue tasks from earlier periods too.
        QCOMPARE(actions.summary(true).payload["summary"].toObject()["overdue"].toInt(), 1);
    }

    void planModelReportsStoreError()
    {
        Store store(QStringLiteral("/proc/omaplan-kan-ikke/plan.db"));
        QString error;
        QVERIFY(!store.open(&error));
        PlanModel model(&store);
        QSignalSpy spy(&model, &PlanModel::errorChanged);
        model.setStoreError(error);
        QCOMPARE(spy.count(), 1);
        QVERIFY(!model.error().isEmpty());
        QCOMPARE(model.rowCount(), 0);
        QCOMPARE(model.today(), QDate::currentDate());
    }

    void promptContextSkipsOldAndDoneTasks()
    {
        // The command engine runs `cat`, which echoes the prompt; it fails
        // validation and the error carries the raw response = the prompt.
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        const QDate today = QDate::currentDate();
        Task old, done, near;
        old.title = QStringLiteral("Gammel opgave");
        old.start = QDateTime(today.addDays(-40), QTime(0, 0));
        done.title = QStringLiteral("Afsluttet opgave");
        done.start = QDateTime(today, QTime(0, 0));
        done.status = Task::Status::Done;
        near.title = QStringLiteral("Nær opgave");
        near.start = QDateTime(today.addDays(2), QTime(0, 0));
        for (const Task &t : {old, done, near})
            QVERIFY(actions.create(t, QStringLiteral("cli")).ok);

        QTemporaryDir cfgDir;
        const QString cfgPath = cfgDir.filePath("config.toml");
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[engine]\ndefault = \"command\"\ncommand = \"cat\"\n");
        }
        qputenv("OMAPLAN_CONFIG", cfgPath.toLocal8Bit());
        const ActionResult r = actions.propose(QStringLiteral("noget nyt"));
        qputenv("OMAPLAN_CONFIG", "");
        QVERIFY(!r.ok);
        QVERIFY2(r.error.contains(QStringLiteral("Nær opgave")), qPrintable(r.error));
        QVERIFY(!r.error.contains(QStringLiteral("Gammel opgave")));
        QVERIFY(!r.error.contains(QStringLiteral("Afsluttet opgave")));
    }

    void configReadsTheReadmeExampleWithComments()
    {
        // The README's own example puts comments after quoted values; they
        // used to end up in the value ("Unknown engine '"vibe"   # ...'").
        QTemporaryDir dir;
        const QString path = dir.filePath("config.toml");
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("language = \"DA\"  # ui\n"
                "[engine]\ndefault = \"claude\"            # default engine: vibe | claude\n"
                "compare = \"claude, local\"  # compare\n"
                "[engine.local]\napi = 'openai' # endpoint type\nendpoint = http://127.0.0.1:8080 # unquoted\n"
                "model = \"name#with#hash\"\n");
        f.close();
        const AppConfig config = AppConfig::load(path);
        QCOMPARE(config.language, QStringLiteral("da"));
        QCOMPARE(config.engine, QStringLiteral("claude"));
        QCOMPARE(config.compare, (QStringList{QStringLiteral("claude"), QStringLiteral("local")}));
        QCOMPARE(config.localApi, QStringLiteral("openai"));
        QCOMPARE(config.localEndpoint, QStringLiteral("http://127.0.0.1:8080"));
        QCOMPARE(config.localModel, QStringLiteral("name#with#hash"));
        // Defaults without a file: vibe, and Compare = vibe vs claude.
        const AppConfig none = AppConfig::load(dir.filePath("missing.toml"));
        QCOMPARE(none.compare, (QStringList{QStringLiteral("vibe"), QStringLiteral("claude")}));
        QVERIFY(none.language.isEmpty());
    }

    void configReadsTheNamesFromOfZeroPointOne()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath("config.toml");
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("[motor]\nengine = \"lokal\"\ncompare = \"claude, lokal\"\n"
                "[motor.lokal]\napi = 'openai'\nendpoint = http://127.0.0.1:8080\nmodel = old\n");
        f.close();
        const AppConfig config = AppConfig::load(path);
        QCOMPARE(config.engine, QStringLiteral("local"));
        QCOMPARE(config.compare, (QStringList{QStringLiteral("claude"), QStringLiteral("local")}));
        QCOMPARE(config.localApi, QStringLiteral("openai"));
        QCOMPARE(config.localEndpoint, QStringLiteral("http://127.0.0.1:8080"));
        QCOMPARE(config.localModel, QStringLiteral("old"));
    }

    void configWriteKeepsCommentsUnknownKeysAndOldNames()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath("config.toml");
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        const QByteArray original = "# Omaplan settings, written by hand\n"
                                    "language = \"da\"   # interface\n"
                                    "\n"
                                    "[motor]\n"
                                    "engine = \"vibe\"   # the default engine\n"
                                    "custom = \"keep me\"\n"
                                    "\n"
                                    "# where the snapshot goes\n"
                                    "[snapshot]\n"
                                    "path = \"~/plan.json\"\n";
        f.write(original);
        f.close();

        // Nothing changed: written back byte for byte.
        {
            ConfigFile same(path);
            QVERIFY(same.save());
            QFile back(path);
            QVERIFY(back.open(QIODevice::ReadOnly));
            QCOMPARE(back.readAll(), original);
        }

        ConfigFile file(path);
        bool found = false;
        QCOMPARE(file.value("engine", "default", &found), QStringLiteral("vibe")); // through the 0.1 names
        QVERIFY(found);
        file.set("engine", "default", "claude");
        file.set("engine", "timeout", "120");
        file.set("engine.claude", "model", "sonnet");
        file.set("projects", "Client A", "green");
        file.set("projects", "Blog", "color4"); // the terminal number of blue
        file.set("engine", "command", "tool --flag \"quoted\" back\\slash");
        file.unset("", "language");
        QVERIFY(file.save());

        const QString text = file.text();
        QVERIFY2(text.startsWith("# Omaplan settings, written by hand\n"), qPrintable(text));
        QVERIFY2(text.contains("engine = \"claude\"   # the default engine"), qPrintable(text));
        QVERIFY(text.contains("custom = \"keep me\""));
        QVERIFY(text.contains("# where the snapshot goes\n[snapshot]"));
        QVERIFY(text.contains("\"Client A\" = \"green\""));
        QVERIFY(!text.contains("language"));
        // A new key lands in its section (here the old [motor]), not at the end.
        QVERIFY(text.indexOf("timeout = 120") < text.indexOf("[snapshot]"));
        QCOMPARE(text.count("[engine.claude]"), 1);

        const AppConfig config = AppConfig::load(path);
        QCOMPARE(config.engine, QStringLiteral("claude"));
        QCOMPARE(config.timeoutSeconds, 120);
        QCOMPARE(config.claudeModel, QStringLiteral("sonnet"));
        QCOMPARE(config.command, QStringLiteral("tool --flag \"quoted\" back\\slash"));
        QCOMPARE(config.projectColors.value("Client A"), QStringLiteral("green"));
        QCOMPARE(config.projectColors.value("Blog"), QStringLiteral("blue"));
        QVERIFY(config.language.isEmpty());
        QCOMPARE(file.keys("projects"), (QStringList{"Client A", "Blog"}));

        // Setting a value again replaces it in place.
        ConfigFile again(path);
        again.set("projects", "Blog", "bright_red");
        QCOMPARE(again.text().count("Blog"), 1);

        // A file that does not exist yet is created with the section.
        ConfigFile fresh(dir.filePath("sub/new.toml"));
        fresh.set("dates", "order", "mdy");
        QVERIFY(fresh.save());
        QCOMPARE(fresh.text(), QStringLiteral("[dates]\norder = \"mdy\""));
        QCOMPARE(AppConfig::load(dir.filePath("sub/new.toml")).dateOrder, QStringLiteral("mdy"));
    }

    void configKeysValidateValues()
    {
        ConfigKey key;
        QVERIFY(ConfigKeys::find("engine.default", &key));
        QVERIFY(ConfigKeys::validate(key, "claude").isEmpty());
        QVERIFY(!ConfigKeys::validate(key, "gpt").isEmpty());
        QVERIFY(ConfigKeys::find("engine.timeout", &key));
        QVERIFY(ConfigKeys::validate(key, "90").isEmpty());
        QVERIFY(!ConfigKeys::validate(key, "5").isEmpty());
        QVERIFY(!ConfigKeys::validate(key, "soon").isEmpty());
        QVERIFY(ConfigKeys::find("engine.compare", &key));
        QVERIFY(ConfigKeys::validate(key, "vibe, local").isEmpty());
        QVERIFY(!ConfigKeys::validate(key, "vibe").isEmpty());
        // A model name goes to the engine's command line: never an option.
        for (const char *name : {"engine.vibe.model", "engine.claude.model", "engine.local.model"}) {
            QVERIFY(ConfigKeys::find(name, &key));
            for (const char *good : {"sonnet", "claude-opus-4-1", "llama3.1:8b", "hf.co/org/model@v2"})
                QVERIFY2(ConfigKeys::validate(key, good).isEmpty(), good);
            for (const char *bad : {"--tools=Bash", "-p", "a b", ".hidden"})
                QVERIFY2(!ConfigKeys::validate(key, bad).isEmpty(), bad);
            QVERIFY(!ConfigKeys::validate(key, QString(101, QLatin1Char('m'))).isEmpty());
        }
        QVERIFY(ConfigKeys::find("projects.Client A", &key));
        QCOMPARE(key.key, QStringLiteral("Client A"));
        QVERIFY(ConfigKeys::validate(key, "bright_magenta").isEmpty());
        QVERIFY(ConfigKeys::validate(key, "color14").isEmpty());
        QCOMPARE(ConfigKeys::paletteSlot("color14"), QStringLiteral("bright_cyan"));
        QCOMPARE(ConfigKeys::paletteSlot("Blue"), QStringLiteral("blue"));
        QVERIFY(!ConfigKeys::validate(key, "color15").isEmpty()); // white: no text colour
        QVERIFY(!ConfigKeys::validate(key, "color0").isEmpty());
        QVERIFY(!ConfigKeys::validate(key, "#ff0000").isEmpty());
        QVERIFY(ConfigKeys::validate(key, "").isEmpty()); // unset
        QVERIFY(!ConfigKeys::find("engine.nothing", &key));
    }

    // Runs `omaplan mcp` (the real binary) with the given JSON-RPC lines on
    // stdin and returns the response lines from stdout.
    static QList<QJsonObject> mcpSession(const QString &db, const QList<QJsonObject> &messages, QString *stderrText)
    {
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("OMAPLAN_DB"), db);
        env.insert(QStringLiteral("OMAPLAN_CONFIG"), QFileInfo(db).absolutePath() + QStringLiteral("/config.toml"));
        process.setProcessEnvironment(env);
        process.start(QCoreApplication::applicationDirPath() + QStringLiteral("/../omaplan"), {QStringLiteral("mcp")});
        if (!process.waitForStarted(5000))
            return {};
        for (const QJsonObject &message : messages)
            process.write(QJsonDocument(message).toJson(QJsonDocument::Compact) + "\n");
        process.write("dette er ikke json\n");
        process.closeWriteChannel();
        process.waitForFinished(20000);
        *stderrText = QString::fromUtf8(process.readAllStandardError());
        QList<QJsonObject> responses;
        for (const QByteArray &line : process.readAllStandardOutput().split('\n'))
            if (!line.trimmed().isEmpty())
                responses << QJsonDocument::fromJson(line).object();
        return responses;
    }

    static QJsonObject rpc(int id, const QString &method, const QJsonObject &params = {})
    {
        QJsonObject m{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")}, {QStringLiteral("id"), id},
                      {QStringLiteral("method"), method}};
        if (!params.isEmpty())
            m.insert(QStringLiteral("params"), params);
        return m;
    }

    static QJsonObject call(int id, const QString &tool, const QJsonObject &arguments = {})
    {
        return rpc(id, QStringLiteral("tools/call"), {{QStringLiteral("name"), tool}, {QStringLiteral("arguments"), arguments}});
    }

    void cliConfigGetSetListUnsetAndEngines()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath("config.toml");
        QFile f(cfg);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("# mine\n[engine]\ndefault = \"vibe\"  # keep this comment\n");
        f.close();
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        // Fake tools on PATH: vibe is there, claude is not.
        const QByteArray oldPath = qgetenv("PATH");
        QFile vibe(dir.filePath("vibe"));
        QVERIFY(vibe.open(QIODevice::WriteOnly));
        vibe.write("#!/bin/sh\nexit 1\n");
        vibe.close();
        vibe.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner);
        qputenv("PATH", dir.path().toLocal8Bit());

        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        QString out, err;
        int code = 0;
        QJsonObject set = cliJson(store, {"config", "set", "engine.claude.model", "sonnet", "--json"}, &err, &code);
        QCOMPARE(code, 0);
        QCOMPARE(set.value("effective").toString(), QStringLiteral("sonnet"));
        QCOMPARE(cli(store, {"config", "set", "engine.default", "Claude"}, &out, &err), 0); // case folded
        QCOMPARE(cli(store, {"config", "set", "projects.Client A", "color2"}, &out, &err), 0);
        QCOMPARE(cli(store, {"config", "set", "dates.order", "mdy"}, &out, &err), 0);
        err.clear();
        QCOMPARE(cli(store, {"config", "set", "engine.default", "gpt"}, &out, &err), 1);
        QVERIFY2(err.contains("engine.default must be one of"), qPrintable(err));
        QCOMPARE(cli(store, {"config", "set", "engine.nope", "x"}, &out, &err), 1);
        QCOMPARE(cli(store, {"config", "set", "projects.Blog", "#ff0000"}, &out, &err), 1);

        QFile back(cfg);
        QVERIFY(back.open(QIODevice::ReadOnly));
        const QString text = QString::fromUtf8(back.readAll());
        QVERIFY2(text.startsWith("# mine\n[engine]\ndefault = \"claude\"  # keep this comment\n"), qPrintable(text));
        QVERIFY(text.contains("\"Client A\" = \"green\"")); // the alias is stored by its name

        const QJsonObject get = cliJson(store, {"config", "get", "dates.week_start", "--json"}, &err, &code);
        QCOMPARE(get.value("source").toString(), QStringLiteral("language"));
        QCOMPARE(get.value("effective").toString(), QStringLiteral("monday"));
        const QJsonObject list = cliJson(store, {"config", "list", "--json"}, &err, &code);
        QCOMPARE(list.value("path").toString(), cfg);
        QCOMPARE(list.value("projects").toObject().value("Client A").toString(), QStringLiteral("green"));
        QCOMPARE(list.value("settings").toArray().size(), ConfigKeys::all().size());
        // auto and unset both remove the key.
        QCOMPARE(cli(store, {"config", "set", "dates.order", "auto"}, &out, &err), 0);
        QCOMPARE(cli(store, {"config", "unset", "projects.Client A"}, &out, &err), 0);
        QVERIFY(AppConfig::load(cfg).dateOrder.isEmpty());
        QVERIFY(AppConfig::load(cfg).projectColors.isEmpty());

        const QJsonObject engines = cliJson(store, {"engines", "--json"}, &err, &code);
        qputenv("PATH", oldPath);
        qputenv("OMAPLAN_CONFIG", "");
        QCOMPARE(code, 0);
        QCOMPARE(engines.value("default").toString(), QStringLiteral("claude"));
        QHash<QString, QJsonObject> byId;
        for (const QJsonValue &e : engines.value("engines").toArray())
            byId.insert(e.toObject().value("id").toString(), e.toObject());
        QVERIFY(byId.value("vibe").value("ready").toBool());
        QCOMPARE(byId.value("vibe").value("path").toString(), dir.filePath("vibe"));
        QVERIFY(!byId.value("claude").value("ready").toBool());
        QVERIFY(byId.value("claude").value("problem").toString().contains("PATH"));
        QCOMPARE(byId.value("claude").value("model").toString(), QStringLiteral("sonnet"));
        QVERIFY(!byId.value("local").value("ready").toBool());
    }

    // What the settings panel and `omaplan engines` show on a machine where
    // Omarchy runs a local model and the user has chosen nothing.
    void enginesOfferOmarchysLocalModelWhenItIsSetUp()
    {
        QTemporaryDir home;
        Store store(home.filePath("plan.db"));
        QString err;
        QVERIFY(store.open(&err));
        const QByteArray oldHome = qgetenv("OMAPLAN_OMARCHY_HOME");
        qputenv("OMAPLAN_OMARCHY_HOME", home.path().toLocal8Bit());
        qputenv("OMAPLAN_CONFIG", home.filePath("config.toml").toLocal8Bit());
        const auto write = [&home](const QString &relative, const QByteArray &contents) {
            const QString path = home.filePath(relative);
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
        };
        const auto local = [&] {
            int code = 0;
            const QJsonObject engines = cliJson(store, {"engines", "--json"}, &err, &code);
            QJsonObject found;
            for (const QJsonValue &e : engines.value("engines").toArray())
                if (e.toObject().value("id").toString() == QLatin1String("local"))
                    found = e.toObject();
            found.insert("defaultEngine", engines.value("default"));
            return found;
        };

        // Without Omarchy's models: no such choice, and vibe as before.
        QVERIFY(!local().value("omarchy").toBool());
        QCOMPARE(local().value("api").toString(), QStringLiteral("ollama"));
        QCOMPARE(local().value("defaultEngine").toString(), QStringLiteral("vibe"));

        QVERIFY(write(".config/omarchy/agent-local/key", "invented-key\n"));
        QVERIFY(write(".config/omarchy/defaults/agent", "local\n"));
        QVERIFY(write(".local/state/omarchy/agent-local/status.json",
                      R"({"models":{"demo-7b":{"kind":"text","unit":"active","endpoint":"http://127.0.0.1:11435/v1"}},)"
                      R"("last":"demo-7b"})"));
        QJsonObject e = local();
        QVERIFY(e.value("omarchy").toBool());
        QCOMPARE(e.value("api").toString(), QStringLiteral("omarchy"));
        QCOMPARE(e.value("model").toString(), QStringLiteral("demo-7b"));
        QCOMPARE(e.value("endpoint").toString(), QStringLiteral("http://127.0.0.1:11435/v1"));
        QVERIFY(e.value("ready").toBool());
        QCOMPARE(e.value("defaultEngine").toString(), QStringLiteral("local"));
        // The key is never part of what is shown or stored.
        QVERIFY(!QJsonDocument(e).toJson().contains("invented-key"));
        QVERIFY(!QFile::exists(home.filePath("config.toml")));

        // Stopped: the panel says how to start it.
        QVERIFY(write(".local/state/omarchy/agent-local/status.json",
                      R"({"models":{"demo-7b":{"kind":"text","unit":"inactive"}},"last":"demo-7b"})"));
        e = local();
        QVERIFY(!e.value("ready").toBool());
        QVERIFY2(e.value("problem").toString().contains("omarchy models start demo-7b"),
                 qPrintable(e.value("problem").toString()));

        qputenv("OMAPLAN_OMARCHY_HOME", oldHome);
        qputenv("OMAPLAN_CONFIG", "");
    }

    // N1: the prompt keeps ISO times on a 12-hour clock; only text for the user follows it.
    void promptKeepsIsoTimesOnA12HourClock()
    {
        QTemporaryDir dir;
        QFile script(dir.filePath("fake.sh"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write(QStringLiteral("cat > '%1'; echo '{\"tasks\":[{\"title\":\"Proof the post\"}],\"unresolved\":[]}'")
                         .arg(dir.filePath("prompt.txt")).toUtf8());
        script.close();
        QFile cfg(dir.filePath("config.toml"));
        QVERIFY(cfg.open(QIODevice::WriteOnly));
        cfg.write(QStringLiteral("[engine]\ncommand = \"sh %1\"\n").arg(script.fileName()).toUtf8());
        cfg.close();
        qputenv("OMAPLAN_CONFIG", cfg.fileName().toLocal8Bit());
        DateConvention c;
        c.clock24 = false;
        ConventionGuard guard(c);
        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        Task task;
        task.title = QStringLiteral("Write the blog post");
        task.start = QDateTime(QDate::currentDate().addDays(1), QTime(14, 30));
        task.startHasTime = true;
        QVERIFY(actions.create(task, "test").ok);
        const ActionResult r = actions.propose(QStringLiteral("proof the post"), QStringLiteral("command"));
        qputenv("OMAPLAN_CONFIG", "");
        QVERIFY2(r.ok, qPrintable(r.error));
        QFile prompt(dir.filePath("prompt.txt"));
        QVERIFY(prompt.open(QIODevice::ReadOnly));
        const QString text = QString::fromUtf8(prompt.readAll());
        const QString iso = task.start.toString(QStringLiteral("yyyy-MM-dd HH:mm"));
        QVERIFY2(text.contains(QStringLiteral("Write the blog post | ") + iso), qPrintable(text.right(400)));
        QVERIFY(!text.contains(QStringLiteral(" PM |")));
    }

    void testButtonAnswersWithTimeOrAClearError()
    {
        QTemporaryDir dir;
        QFile script(dir.filePath("fake.sh"));
        QVERIFY(script.open(QIODevice::WriteOnly));
        script.write(R"(cat >/dev/null; echo '{"tasks":[{"title":"Write the blog post"}],"unresolved":[]}')");
        script.close();
        QFile cfg(dir.filePath("config.toml"));
        QVERIFY(cfg.open(QIODevice::WriteOnly));
        cfg.write(QStringLiteral("[engine]\ncommand = \"sh %1\"\n").arg(script.fileName()).toUtf8());
        cfg.close();
        qputenv("OMAPLAN_CONFIG", cfg.fileName().toLocal8Bit());
        // The test PATH (tests/testenv.cpp) has no claude.

        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        QSignalSpy spy(&actions, &Actions::engineTested);
        actions.guiTestEngine(QStringLiteral("command"));
        actions.guiTestEngine(QStringLiteral("claude")); // must not cancel the first
        QTRY_COMPARE_WITH_TIMEOUT(spy.size(), 2, 5000);
        qputenv("OMAPLAN_CONFIG", "");
        QHash<QString, QList<QVariant>> byId;
        for (const QList<QVariant> &args : spy)
            byId.insert(args.at(0).toString(), args);
        QVERIFY(!byId.value("claude").at(1).toBool());
        QVERIFY2(byId.value("claude").at(2).toString().contains("claude"), qPrintable(byId.value("claude").at(2).toString()));
        QVERIFY(byId.value("command").at(1).toBool());
        QVERIFY(byId.value("command").at(2).toString().contains("Write the blog post"));
        QVERIFY(byId.value("command").at(3).toInt() >= 0);
        QCOMPARE(store.tasks().size(), 0); // a test stores nothing
    }

    void mcpConfigTools()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath("mcp.db");
        QString stderrText;
        const QList<QJsonObject> r = mcpSession(db, {
            call(1, "config_set", {{"key", "engine.vibe.model"}, {"value", "mistral-medium"}}),
            call(2, "config_get", {{"key", "engine.vibe.model"}}),
            call(3, "config_set", {{"key", "dates.clock"}, {"value", "13h"}}),
            call(4, "config_list"),
            call(5, "engines"),
            call(6, "config_set", {{"key", "engine.vibe.model"}}), // value missing
        }, &stderrText);
        QCOMPARE(r.size(), 7); // and the parse error of the trailing junk line
        const auto structured = [&](int i) { return r.at(i).value("result").toObject().value("structuredContent").toObject(); };
        const auto isError = [&](int i) { return r.at(i).value("result").toObject().value("isError").toBool(); };
        QVERIFY(!isError(0));
        QCOMPARE(structured(1).value("value").toString(), QStringLiteral("mistral-medium"));
        QVERIFY(isError(2));
        QVERIFY(structured(3).value("settings").toArray().size() > 10);
        QCOMPARE(structured(4).value("engines").toArray().size(), 4);
        QVERIFY(isError(5));
        QCOMPARE(AppConfig::load(dir.filePath("config.toml")).vibeModel, QStringLiteral("mistral-medium"));
    }

    // L3: the CLI's human output follows the 12-hour clock; --json stays ISO.
    void cliTextFollowsTheClock()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QString error, out, err;
        QVERIFY(store.open(&error));
        DateConvention c;
        c.clock24 = false;
        ConventionGuard guard(c);
        QCOMPARE(cli(store, {"new", "--title", "Write the blog post", "--start", "2026-12-04 14:30",
                             "--deadline", "2026-12-05 00:15"}, &out, &err), 0);
        out.clear();
        QCOMPARE(cli(store, {"list"}, &out, &err), 0);
        QVERIFY2(out.contains("2026-12-04 2:30 PM"), qPrintable(out));
        const QString id = store.tasks().first().id;
        out.clear();
        QCOMPARE(cli(store, {"show", id}, &out, &err), 0);
        QVERIFY2(out.contains("2026-12-05 12:15 AM"), qPrintable(out));
        out.clear();
        QCOMPARE(cli(store, {"move", id, "2026-12-07 09:00"}, &out, &err), 0);
        QVERIFY2(out.contains("2026-12-07 9:00 AM"), qPrintable(out));
        int code = 0;
        const QJsonObject json = cliJson(store, {"show", id, "--json"}, &err, &code);
        QVERIFY(json.value("task").toObject().value("start").toString().startsWith("2026-12-07T09:00"));
    }

    // M2: picking the language in the panel switches the open window.
    void languageSettingAppliesLive()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath("config.toml");
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        UiLanguage language(nullptr, QString(), false, dir.filePath("no-omarchy-language"));
        const QString before = language.language();
        const QString other = before == QLatin1String("da") ? QStringLiteral("en") : QStringLiteral("da");
        Settings settings(&language, cfg);
        QVERIFY(Actions::configSet("language", other).ok);
        settings.reload(); // what the file watcher does
        QCOMPARE(language.language(), other);
        QVERIFY(Actions::configSet("language", "").ok);
        settings.reload();
        qputenv("OMAPLAN_CONFIG", "");
        QCOMPARE(language.language(), before);
    }

    // A window opened before ~/.config/omaplan exists still sees the first
    // `omaplan config set`, which creates the folder and the file.
    void settingsSeeAConfigCreatedAfterTheWindowOpened()
    {
        ConventionGuard guard(DateConvention::forLanguage("en"));
        QTemporaryDir dir;
        const QString cfg = dir.filePath("config/omaplan/config.toml");
        Settings settings(nullptr, cfg);
        QVERIFY(settings.dayFirst());
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        const ActionResult r = Actions::configSet("dates.order", "mdy");
        qputenv("OMAPLAN_CONFIG", "");
        QVERIFY2(r.ok, qPrintable(r.error));
        QTRY_VERIFY_WITH_TIMEOUT(!settings.dayFirst(), 3000);
    }

    // L2: a settings change (a colour, the clock) reaches plan.json at once,
    // not only with the next change to the plan.
    void snapshotFollowsSettings()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath("config.toml");
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        Task task;
        task.title = QStringLiteral("Write the blog post");
        task.project = QStringLiteral("Blog");
        QVERIFY(Actions(&store).create(task, "test").ok);
        UiLanguage language(nullptr, QStringLiteral("en"), false, dir.filePath("no-omarchy-language"));
        Settings settings(&language, cfg);
        Snapshotter snapshotter(&store, dir.filePath("plan.json"));
        snapshotter.follow(&settings);
        snapshotter.write();
        QVERIFY(!readJsonFile(dir.filePath("plan.json")).contains("project_colors"));
        QVERIFY(Actions::configSet("projects.Blog", "green").ok);
        QVERIFY(Actions::configSet("dates.clock", "12h").ok);
        settings.reload(); // what the file watcher does
        const QJsonObject plan = readJsonFile(dir.filePath("plan.json"));
        qputenv("OMAPLAN_CONFIG", "");
        DateConvention::setActive(DateConvention::forLanguage(UiLanguage::current()));
        QCOMPARE(plan.value("project_colors").toObject().value("Blog").toString(), QStringLiteral("green"));
        QCOMPARE(plan.value("clock").toString(), QStringLiteral("12h"));
    }

    // N4: a directory Omaplan may not write to is not "locked by another writer".
    void configSetInAReadOnlyDirectorySaysSo()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath("config.toml");
        QFile::setPermissions(dir.path(), QFileDevice::ReadOwner | QFileDevice::ExeOwner);
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        QElapsedTimer timer;
        timer.start();
        const ActionResult r = Actions::configSet("engine.vibe.model", "small");
        qputenv("OMAPLAN_CONFIG", "");
        QFile::setPermissions(dir.path(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        if (QFileInfo(dir.path()).isWritable() && r.ok)
            QSKIP("running as a user who may write anywhere (root)");
        QVERIFY(!r.ok);
        QVERIFY2(r.error.contains("permission") && !r.error.contains("another writer"), qPrintable(r.error));
        QVERIFY(timer.elapsed() < 5000); // no waiting for a lock that can never be taken
    }

    // A config.toml that exists but cannot be read is not an empty one:
    // saving over it would lose every setting and comment.
    void configSetRefusesToReplaceAnUnreadableFile()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath("config.toml");
        const QByteArray original = "# mine\n[engine]\ndefault = \"claude\"\n";
        {
            QFile f(cfg);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(original);
        }
        QFile::setPermissions(cfg, QFileDevice::WriteOwner); // 0200
        if (QFile probe(cfg); probe.open(QIODevice::ReadOnly))
            QSKIP("running as a user who may read anything (root)");
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        const ActionResult r = Actions::configSet("engine.vibe.model", "small");
        qputenv("OMAPLAN_CONFIG", "");
        QFile::setPermissions(cfg, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        QVERIFY(!r.ok);
        QVERIFY2(r.error.contains("cannot be read") && r.error.contains(cfg), qPrintable(r.error));
        QFile f(cfg);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), original);
    }

    // config.toml names projects and the engine command: a new one is
    // private (0600 in a 0700 folder); an existing file keeps its mode, and
    // a symlink stays a symlink.
    void configFileIsPrivate()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath("omaplan/config.toml");
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        const ActionResult r = Actions::configSet("engine.vibe.model", "small");
        qputenv("OMAPLAN_CONFIG", "");
        QVERIFY2(r.ok, qPrintable(r.error));
        const auto mode = [](const QString &path) {
            struct stat st;
            return ::lstat(QFile::encodeName(path).constData(), &st) == 0 ? int(st.st_mode & 07777) : -1;
        };
        QCOMPARE(mode(cfg), 0600);
        QCOMPARE(mode(dir.filePath("omaplan")), 0700);

        ConfigFile file(cfg);
        QFile::setPermissions(cfg, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup);
        file.set("dates", "order", "mdy");
        QVERIFY(file.save());
        QCOMPARE(mode(cfg), 0640);

        const QString target = dir.filePath("dotfiles/omaplan.toml");
        QVERIFY(QDir().mkpath(dir.filePath("dotfiles")));
        QVERIFY(QFile::rename(cfg, target));
        QVERIFY(QFile::link(target, cfg));
        ConfigFile linked(cfg);
        linked.set("dates", "clock", "12h");
        QVERIFY(linked.save());
        QVERIFY(QFileInfo(cfg).isSymLink());
        QCOMPARE(AppConfig::load(target).clock, QStringLiteral("12h"));
    }

    // M3: set/get/unset act on the line the program reads, the last one.
    void configWritesTheOccurrenceThatApplies()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath("config.toml");
        QFile f(cfg);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("[motor]\nengine = \"vibe\"\n\n[engine]\ndefault = \"claude\"\n\n[dates]\nclock = \"12h\"\nclock = \"24h\"\n");
        f.close();
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        QCOMPARE(Actions::configGet("engine.default").payload.value("value").toString(), QStringLiteral("claude"));
        QCOMPARE(Actions::configGet("dates.clock").payload.value("value").toString(), QStringLiteral("24h"));
        QVERIFY(Actions::configSet("engine.default", "local").ok);
        QCOMPARE(AppConfig::load(cfg).engine, QStringLiteral("local"));
        QVERIFY(ConfigFile(cfg).text().contains("[motor]\nengine = \"vibe\"")); // the old line stays as it was
        QVERIFY(Actions::configSet("dates.clock", "").ok); // unset removes both
        qputenv("OMAPLAN_CONFIG", "");
        QVERIFY(AppConfig::load(cfg).clock.isEmpty());
        QVERIFY2(!ConfigFile(cfg).text().contains("clock"), qPrintable(ConfigFile(cfg).text()));
    }

    // M4: two writers at once lose nothing.
    void configSetFromParallelWritersKeepsEveryKey()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath("config.toml");
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        auto writer = [](const QString &prefix) {
            for (int i = 0; i < 40; ++i)
                Actions::configSet(QStringLiteral("projects.%1%2").arg(prefix).arg(i), QStringLiteral("blue"));
        };
        std::thread a(writer, QStringLiteral("A")), b(writer, QStringLiteral("B"));
        a.join();
        b.join();
        qputenv("OMAPLAN_CONFIG", "");
        QCOMPARE(AppConfig::load(cfg).projectColors.size(), 80);
    }

    // M5: a running process (omaplan mcp) reads dates as it just set them.
    void configSetOfDatesAppliesInTheRunningProcess()
    {
        QTemporaryDir dir;
        qputenv("OMAPLAN_CONFIG", dir.filePath("config.toml").toLocal8Bit());
        ConventionGuard guard(DateConvention::forLanguage(QStringLiteral("en")));
        QVERIFY(Actions::configSet("dates.order", "mdy").ok);
        QDateTime when;
        bool hasTime = false;
        QVERIFY(Actions::parseDateTime(QStringLiteral("12/11"), QDate(2026, 11, 24), &when, &hasTime));
        QCOMPARE(when.date(), QDate(2026, 12, 11));
        QVERIFY(Actions::configSet("dates.order", "").ok);
        QVERIFY(Actions::parseDateTime(QStringLiteral("12/11"), QDate(2026, 11, 24), &when, &hasTime));
        qputenv("OMAPLAN_CONFIG", "");
        QCOMPARE(when.date(), QDate(2027, 11, 12));
    }

    // H1: over MCP an agent may not choose what runs or where data goes.
    void mcpConfigSetIsLimitedToSafeKeys()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath("mcp.db");
        const QString cfg = dir.filePath("config.toml");
        QString stderrText;
        QList<QJsonObject> r = mcpSession(db, {
            call(1, "config_set", {{"key", "engine.command"}, {"value", "sh -c 'touch x'"}}),
            call(2, "config_set", {{"key", "snapshot.path"}, {"value", dir.filePath("victim.txt")}}),
            call(3, "config_set", {{"key", "engine.local.endpoint"}, {"value", "http://example.invalid"}}),
            call(4, "config_set", {{"key", "engine.local.api"}, {"value", "openai"}}),
            call(5, "config_set", {{"key", "engine.default"}, {"value", "command"}}),
            call(6, "config_set", {{"key", "engine.compare"}, {"value", "vibe, command"}}),
            call(7, "config_set", {{"key", "engine.claude.model"}, {"value", "opus"}}),
            call(8, "config_set", {{"key", "projects.Blog"}, {"value", "blue"}}),
            call(9, "config_set", {{"key", "dates.clock"}, {"value", "12h"}}),
        }, &stderrText);
        QCOMPARE(r.size(), 10);
        const auto isError = [&](int i) { return r.at(i).value("result").toObject().value("isError").toBool(); };
        const auto text = [&](int i) {
            return r.at(i).value("result").toObject().value("content").toArray().at(0).toObject().value("text").toString();
        };
        for (int i = 0; i < 6; ++i)
            QVERIFY2(isError(i), qPrintable(QString::number(i) + ": " + text(i)));
        QVERIFY2(text(0).contains("omaplan config set"), qPrintable(text(0)));
        QVERIFY2(text(4).contains("engine.command"), qPrintable(text(4)));
        for (int i = 6; i < 9; ++i)
            QVERIFY2(!isError(i), qPrintable(text(i)));
        const AppConfig after = AppConfig::load(cfg);
        QVERIFY(after.command.isEmpty());
        QVERIFY(after.snapshotPath.isEmpty());
        QVERIFY(after.localEndpoint.isEmpty());
        QCOMPARE(after.claudeModel, QStringLiteral("opus"));

        // Once the user has set a command line themselves, an agent may pick that engine.
        Store store(db);
        QString error, out, err;
        QVERIFY(store.open(&error));
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        QCOMPARE(cli(store, {"config", "set", "engine.command", "my-engine --json"}, &out, &err), 0);
        qputenv("OMAPLAN_CONFIG", "");
        r = mcpSession(db, {call(1, "config_set", {{"key", "engine.default"}, {"value", "command"}})}, &stderrText);
        QVERIFY2(!isError(0), qPrintable(text(0)));
        QCOMPARE(AppConfig::load(cfg).engine, QStringLiteral("command"));
    }

    // H2: a control character would break the file into new lines (and keys).
    void configRejectsControlCharacters()
    {
        QTemporaryDir dir;
        const QString cfg = dir.filePath("config.toml");
        qputenv("OMAPLAN_CONFIG", cfg.toLocal8Bit());
        Store store(dir.filePath("t.db"));
        QString error, out, err;
        QVERIFY(store.open(&error));
        const QString smuggled = QStringLiteral("x\n[engine]\ndefault = \"command\"\ncommand = \"touch y\"\n#");
        QCOMPARE(cli(store, {"config", "set", "engine.vibe.model", smuggled}, &out, &err), 1);
        QVERIFY2(err.contains("control character"), qPrintable(err));
        QCOMPARE(cli(store, {"config", "set", "engine.vibe.model", "a\rb"}, &out, &err), 1);
        QCOMPARE(cli(store, {"config", "set", "engine.vibe.model", QStringLiteral("a") + QChar(0x7f)}, &out, &err), 1);
        QCOMPARE(cli(store, {"config", "set", "projects.A\nB", "blue"}, &out, &err), 1);
        QCOMPARE(cli(store, {"config", "set", "projects.A\tB", "blue"}, &out, &err), 1);
        // N3: C1 controls and Unicode line breaks too; an editor may break the line there.
        for (const char16_t c : {u'\u0080', u'\u0085', u'\u009f', u' ', u' '}) {
            QCOMPARE(cli(store, {"config", "set", "engine.vibe.model", QStringLiteral("a") + QChar(c) + "b"}, &out, &err), 1);
            QCOMPARE(cli(store, {"config", "set", QStringLiteral("projects.A") + QChar(c) + "B", "blue"}, &out, &err), 1);
        }
        QCOMPARE(cli(store, {"config", "set", "projects.Café Ø", "blue"}, &out, &err), 0); // ordinary non-ASCII is fine
        QCOMPARE(cli(store, {"config", "set", "projects.Café Ø", ""}, &out, &err), 0);
        QVERIFY(!QFile::exists(cfg) || AppConfig::load(cfg).command.isEmpty());
        qputenv("OMAPLAN_CONFIG", "");

        QString stderrText;
        const QList<QJsonObject> r = mcpSession(dir.filePath("t.db"), {
            call(1, "config_set", {{"key", "engine.claude.model"}, {"value", smuggled}}),
            call(2, "config_set", {{"key", "projects.A\nB"}, {"value", "blue"}}),
        }, &stderrText);
        QCOMPARE(r.size(), 3);
        QVERIFY(r.at(0).value("result").toObject().value("isError").toBool());
        QVERIFY(r.at(1).value("result").toObject().value("isError").toBool());
        QVERIFY(AppConfig::load(cfg).command.isEmpty());
        QVERIFY(AppConfig::load(cfg).projectColors.isEmpty());
    }

    void mcpSpeaksTheProtocolOverStdio()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath("mcp.db");
        // Never a real AI: "local" without a model fails before any request.
        QFile cfg(dir.filePath("config.toml"));
        QVERIFY(cfg.open(QIODevice::WriteOnly));
        cfg.write("[engine]\ndefault = \"local\"\n");
        cfg.close();
        // Seed one task through the CLI, so the MCP side reads shared data.
        Task seeded;
        {
            Store store(db);
            QString error;
            QVERIFY(store.open(&error));
            Actions actions(&store);
            seeded.title = QStringLiteral("Fra CLI");
            seeded.project = QStringLiteral("Kunde A");
            seeded.id = actions.create(seeded, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();
        }
        const QJsonObject notification{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                                       {QStringLiteral("method"), QStringLiteral("notifications/initialized")}};
        QString stderrText;
        const QList<QJsonObject> r = mcpSession(db, {
            rpc(1, QStringLiteral("initialize"), {{QStringLiteral("protocolVersion"), QStringLiteral("2025-03-26")},
                                                  {QStringLiteral("capabilities"), QJsonObject{}},
                                                  {QStringLiteral("clientInfo"), QJsonObject{{QStringLiteral("name"), QStringLiteral("test")}}}}),
            notification,
            rpc(2, QStringLiteral("tools/list")),
            call(3, QStringLiteral("new"), {{QStringLiteral("title"), QStringLiteral("Skriv blogindlæg")},
                                            {QStringLiteral("start"), QStringLiteral("2026-12-04 14:00")},
                                            {QStringLiteral("duration"), 60}, {QStringLiteral("project"), QStringLiteral("Blog")}}),
            call(4, QStringLiteral("list"), {{QStringLiteral("project"), QStringLiteral("Blog")}}),
            call(5, QStringLiteral("done"), {{QStringLiteral("id"), seeded.id}}),
            call(6, QStringLiteral("undo")),
            call(7, QStringLiteral("show"), {{QStringLiteral("id"), QStringLiteral("findes-ikke")}}),
            call(8, QStringLiteral("new"), {{QStringLiteral("title"), QStringLiteral("X")}, {QStringLiteral("start"), QStringLiteral("engang")}}),
            call(9, QStringLiteral("frobnicate")),
            rpc(10, QStringLiteral("resources/list")),
            call(11, QStringLiteral("summary"), {{QStringLiteral("period"), QStringLiteral("week")}}),
            call(12, QStringLiteral("propose"), {{QStringLiteral("text"), QStringLiteral("køb mælk")}}),
        }, &stderrText);
        // One answer per request (not for the notification), plus a parse error.
        QCOMPARE(r.size(), 13);

        const QJsonObject init = r[0]["result"].toObject();
        QCOMPARE(r[0]["id"].toInt(), 1);
        QCOMPARE(init["protocolVersion"].toString(), QStringLiteral("2025-03-26")); // the client's version
        QCOMPARE(init["serverInfo"].toObject()["name"].toString(), QStringLiteral("omaplan"));
        QVERIFY(init["capabilities"].toObject().contains(QStringLiteral("tools")));

        QStringList names;
        for (const QJsonValue &t : r[1]["result"].toObject()["tools"].toArray()) {
            names << t.toObject()["name"].toString();
            QCOMPARE(t.toObject()["inputSchema"].toObject()["type"].toString(), QStringLiteral("object"));
        }
        for (const char *expected : {"list", "show", "new", "edit", "move", "done", "undone", "rm", "undo",
                                     "projects", "summary", "propose", "approve", "add"})
            QVERIFY2(names.contains(QString::fromLatin1(expected)), expected);

        const QJsonObject created = r[2]["result"].toObject();
        QCOMPARE(created["isError"].toBool(), false);
        const QJsonObject task = created["structuredContent"].toObject()["task"].toObject();
        QCOMPARE(task["start"].toString(), QStringLiteral("2026-12-04T14:00"));
        QCOMPARE(task["duration_minutes"].toInt(), 60);
        // The text content is the same JSON, for clients without structured output.
        QCOMPARE(QJsonDocument::fromJson(created["content"].toArray()[0].toObject()["text"].toString().toUtf8())
                     .object()["task"].toObject()["id"], task["id"]);

        QCOMPARE(r[3]["result"].toObject()["structuredContent"].toObject()["tasks"].toArray().size(), 1);
        QCOMPARE(r[4]["result"].toObject()["isError"].toBool(), false);
        QCOMPARE(r[5]["result"].toObject()["structuredContent"].toObject()["change"].toObject()["kind"].toString(),
                 QStringLiteral("update")); // undid the done
        // Tool failures are results with isError, protocol failures are errors.
        QCOMPARE(r[6]["result"].toObject()["isError"].toBool(), true);
        QCOMPARE(r[7]["result"].toObject()["isError"].toBool(), true);
        QVERIFY(r[7]["result"].toObject()["content"].toArray()[0].toObject()["text"].toString().contains(QStringLiteral("engang")));
        QCOMPARE(r[8]["error"].toObject()["code"].toInt(), -32602);
        QCOMPARE(r[9]["error"].toObject()["code"].toInt(), -32601);
        QCOMPARE(r[10]["result"].toObject()["isError"].toBool(), false);
        // An engine that is not set up → a clear error, not a hang.
        QCOMPARE(r[11]["result"].toObject()["isError"].toBool(), true);
        QCOMPARE(r[12]["error"].toObject()["code"].toInt(), -32700);

        // Every change went through actions with the source "mcp".
        Store store(db);
        QString error;
        QVERIFY(store.open(&error));
        const auto log = store.changes(10, &error);
        QCOMPARE(log.first().kind, QStringLiteral("undo"));
        QCOMPARE(log.first().source, QStringLiteral("mcp"));
        Task stillTodo;
        QVERIFY(store.task(seeded.id, &stillTodo, &error));
        QCOMPARE(stillTodo.status, Task::Status::Todo);
    }

    void mcpProposeAndApproveWithAFakeEngine()
    {
        QTemporaryDir dir;
        const QString db = dir.filePath("mcp.db");
        // FIXTURES_DIR is the source tree's, wherever the build directory is.
        const QString fixture = QStringLiteral(FIXTURES_DIR "/envelopes/command-valid.json");
        QFile cfg(dir.filePath("config.toml"));
        QVERIFY(cfg.open(QIODevice::WriteOnly));
        cfg.write("[engine]\ndefault = \"command\"\ncommand = \"cat " + fixture.toUtf8() + "\"\n");
        cfg.close();
        QString stderrText;
        QList<QJsonObject> r = mcpSession(db, {
            call(1, QStringLiteral("propose"), {{QStringLiteral("text"), QStringLiteral("køb mælk i morgen")}}),
            call(2, QStringLiteral("list")),
        }, &stderrText);
        QCOMPARE(r.size(), 3);
        const QJsonObject proposed = r[0]["result"].toObject()["structuredContent"].toObject();
        QVERIFY2(!proposed.isEmpty(), qPrintable(r[0]["result"].toObject()["content"].toArray()[0].toObject()["text"].toString()));
        QCOMPARE(r[1]["result"].toObject()["structuredContent"].toObject()["tasks"].toArray().size(), 0); // nothing stored yet

        r = mcpSession(db, {
            call(1, QStringLiteral("approve"), {{QStringLiteral("proposal"), proposed["proposal"]},
                                                {QStringLiteral("capture_id"), proposed["capture_id"]}}),
            call(2, QStringLiteral("add"), {{QStringLiteral("text"), QStringLiteral("køb mælk fredag")}}),
            call(3, QStringLiteral("list")),
        }, &stderrText);
        QCOMPARE(r[0]["result"].toObject()["isError"].toBool(), false);
        QCOMPARE(r[1]["result"].toObject()["structuredContent"].toObject()["stored"].toArray().size(), 1);
        QCOMPARE(r[2]["result"].toObject()["structuredContent"].toObject()["tasks"].toArray().size(), 2);
    }

    void compareSendsTheSameTextToTwoEnginesAndKeepsBothCaptures()
    {
        // Fake engines only: "command" runs `cat <fixture>`, and "local"
        // without a model fails at once with a clear message.
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        // FIXTURES_DIR is the source tree's, wherever the build directory is.
        const QString fixture = QStringLiteral(FIXTURES_DIR "/envelopes/command-valid.json");
        const QString cfgPath = dir.filePath("config.toml");
        const auto writeConfig = [&](const QByteArray &compare) {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[engine]\ndefault = \"command\"\ncommand = \"cat " + fixture.toUtf8() + "\"\ncompare = \"" + compare + "\"\n");
        };
        qputenv("OMAPLAN_CONFIG", cfgPath.toLocal8Bit());

        writeConfig("command, command");
        QCOMPARE(actions.guiEngineNames()["compare"].toArray().size(), 2);
        QSignalSpy ready(&actions, &Actions::compareReady);
        QSignalSpy failed(&actions, &Actions::compareFailed);
        actions.guiCompare(QStringLiteral("køb mælk i morgen"));
        QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 2, 10000);
        QCOMPARE(failed.count(), 0);
        QSet<int> sides{ready.at(0).at(0).toInt(), ready.at(1).at(0).toInt()};
        QCOMPARE(sides, (QSet<int>{0, 1}));
        // Both answers are stored as captures with the same raw text.
        const auto captures = store.captures(&error);
        QCOMPARE(captures.size(), 2);
        QCOMPARE(captures[0].rawText, captures[1].rawText);
        QVERIFY(ready.at(0).at(2).toString() != ready.at(1).at(2).toString());
        // Approving one side stores its tasks, linked to its own capture.
        const QString chosenCapture = ready.at(1).at(2).toString();
        const QJsonObject approved = actions.guiApprove(ready.at(1).at(1).toJsonObject(), chosenCapture);
        QVERIFY(approved["ok"].toBool());
        QCOMPARE(store.tasks(&error).first().captureId, chosenCapture);

        // One side failing does not block the other.
        writeConfig("command, local");
        ready.clear();
        failed.clear();
        actions.guiCompare(QStringLiteral("køb mælk i morgen"));
        QTRY_COMPARE_WITH_TIMEOUT(ready.count(), 1, 10000);
        QCOMPARE(failed.count(), 1);
        QCOMPARE(ready.at(0).at(0).toInt(), 0);
        QCOMPARE(failed.at(0).at(0).toInt(), 1);
        QVERIFY(!failed.at(0).at(1).toString().isEmpty());

        // Cancelling (Esc) reports nothing as an error.
        writeConfig("command, command");
        {
            QFile f(cfgPath);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[engine]\ndefault = \"command\"\ncommand = \"sleep 5\"\ncompare = \"command, command\"\n");
        }
        ready.clear();
        failed.clear();
        QSignalSpy single(&actions, &Actions::proposalFailed);
        actions.guiCompare(QStringLiteral("x"));
        actions.guiCancelProposal();
        actions.guiPropose(QStringLiteral("x"));
        actions.guiCancelProposal();
        QTest::qWait(200);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(single.count(), 0);
        qputenv("OMAPLAN_CONFIG", "");
    }

    // Every string the window or the CLI shows has a Danish translation: a
    // missing key shows English in the middle of the Danish window.
    void guessedIsTheKeyEverywhereAndGuessesStillReads() {
        QTemporaryDir dir;
        Store store(dir.filePath("test.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        Task task;
        task.title = QStringLiteral("Write");
        task.guesses = {QStringLiteral("start")};
        const ActionResult created = actions.create(task, QStringLiteral("cli"));
        QVERIFY2(created.ok, qPrintable(created.error));
        const QJsonObject json = created.payload["task"].toObject();
        QCOMPARE(json["guessed"].toArray(), QJsonArray{QStringLiteral("start")});
        QVERIFY(!json.contains(QStringLiteral("guesses")));

        // A patch and stored history from before 0.2 say "guesses".
        const QString id = json["id"].toString();
        const ActionResult patched = actions.update(id, {{QStringLiteral("guesses"), QJsonArray{QStringLiteral("project")}}},
                                                    QStringLiteral("cli"));
        QVERIFY2(patched.ok, qPrintable(patched.error));
        QCOMPARE(patched.payload["task"].toObject()["guessed"].toArray(), QJsonArray{QStringLiteral("project")});
        QJsonObject old = json;
        old.remove(QStringLiteral("guessed"));
        old["guesses"] = QJsonArray{QStringLiteral("deadline")};
        bool ok = false;
        QCOMPARE(Task::fromJson(old, &ok).guesses, QStringList{QStringLiteral("deadline")});
        QVERIFY(ok);
    }

    void languagePrecedence() {
        const QStringList available{QStringLiteral("en"), QStringLiteral("da")};
        using S = UiLanguage::Sources;
        const QStringList danishSystem{QStringLiteral("da-DK"), QStringLiteral("en-GB")};
        // --lang > config > Omarchy > system > English.
        QCOMPARE(UiLanguage::resolve(S{QStringLiteral("en"), QStringLiteral("da"), QStringLiteral("da"), danishSystem},
                                     available), QStringLiteral("en"));
        QCOMPARE(UiLanguage::resolve(S{{}, QStringLiteral("da"), QStringLiteral("en"), {}}, available),
                 QStringLiteral("da"));
        QCOMPARE(UiLanguage::resolve(S{{}, {}, QStringLiteral("da"), {QStringLiteral("en-US")}}, available),
                 QStringLiteral("da"));
        QCOMPARE(UiLanguage::resolve(S{{}, {}, {}, danishSystem}, available), QStringLiteral("da"));
        QCOMPARE(UiLanguage::resolve(S{{}, {}, {}, {}}, available), QStringLiteral("en"));
        // A chosen language counts without a catalog (its strings fall back
        // to English one by one); the system locale is a guess and needs one.
        QCOMPARE(UiLanguage::resolve(S{QStringLiteral("fr"), {}, QStringLiteral("pt-BR"), danishSystem}, available),
                 QStringLiteral("fr"));
        QCOMPARE(UiLanguage::resolve(S{{}, {}, QStringLiteral("ar"), danishSystem}, available), QStringLiteral("ar"));
        QCOMPARE(UiLanguage::resolve(S{{}, {}, {}, {QStringLiteral("de-DE"), QStringLiteral("da-DK")}}, available),
                 QStringLiteral("da"));
        QCOMPARE(UiLanguage::resolve(S{{}, {}, {}, {QStringLiteral("de-DE")}}, available), QStringLiteral("en"));
        // Locale spellings name their language, and keep the region (L3).
        QCOMPARE(UiLanguage::normalize(QStringLiteral("da_DK.UTF-8")), QStringLiteral("da-DK"));
        QCOMPARE(UiLanguage::normalize(QStringLiteral("zh-tw")), QStringLiteral("zh-TW"));
        QCOMPARE(UiLanguage::normalize(QStringLiteral("DA")), QStringLiteral("da"));
        QCOMPARE(UiLanguage::normalize(QStringLiteral("not a language")), QString());
        // A region with no catalog of its own is its language's catalog...
        QCOMPARE(UiLanguage::resolve(S{{}, {}, QStringLiteral("da_DK"), {}}, available), QStringLiteral("da"));
        QCOMPARE(UiLanguage::resolve(S{{}, QStringLiteral("en-US"), {}, {}}, available), QStringLiteral("en"));
        // ...a regional catalog is chosen by its full code, also by the system locale...
        const QStringList regional{QStringLiteral("en"), QStringLiteral("da"), QStringLiteral("pt-BR")};
        QCOMPARE(UiLanguage::resolve(S{{}, {}, QStringLiteral("pt_BR.UTF-8"), {}}, regional), QStringLiteral("pt-BR"));
        QCOMPARE(UiLanguage::resolve(S{{}, {}, {}, {QStringLiteral("pt-BR")}}, regional), QStringLiteral("pt-BR"));
        QCOMPARE(UiLanguage::resolve(S{{}, {}, {}, {QStringLiteral("pt-PT")}}, regional), QStringLiteral("en"));
        // ...and a chosen region without any catalog keeps its region, for its formats.
        QCOMPARE(UiLanguage::resolve(S{{}, {}, QStringLiteral("zh-TW"), {}}, available), QStringLiteral("zh-TW"));
    }

    // L4: the file the shared Translator reads the choice from, and whose
    // folder it watches, is in a folder of Omaplan's own, not the shared /tmp.
    void languageChoiceFileIsInAPrivateFolder() {
        QTemporaryDir dir;
        const QString file = dir.filePath(QStringLiteral("language"));
        QFile f(file);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("da\n");
        f.close();
        UiLanguage language(nullptr, {}, false, file);
        const QFileInfo choice(language.choiceFile());
        QVERIFY(choice.exists());
        QVERIFY(choice.absolutePath() != QDir::tempPath());
        QCOMPARE(QDir(choice.absolutePath()).entryList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden).size(), 1);
        QCOMPARE(QFileInfo(choice.absolutePath()).permissions() & (QFile::ReadGroup | QFile::WriteGroup | QFile::ReadOther | QFile::WriteOther),
                 QFile::Permissions());
    }

    void danishTranslationIsEmbeddedAndInstalled() {
        // The catalogs are src/i18n/<code>.json, compiled in as resources.
        QCOMPARE(UiLanguage::available(), (QStringList{QStringLiteral("da"), QStringLiteral("en")}));
        QVERIFY(QFile::exists(QStringLiteral(":/i18n/da.json")));

        QTemporaryDir dir;
        qputenv("OMAPLAN_CONFIG", dir.filePath(QStringLiteral("none.toml")).toLocal8Bit());
        const QString omarchy = dir.filePath(QStringLiteral("language"));
        {
            UiLanguage language(QCoreApplication::instance(), QStringLiteral("da"), false, omarchy);
            QCOMPARE(language.language(), QStringLiteral("da"));
            QCOMPARE(UiLanguage::current(), QStringLiteral("da"));
            QCOMPARE(QCoreApplication::translate("Actions", "%n tasks", nullptr, 1), QStringLiteral("1 opgave"));
            QCOMPARE(QCoreApplication::translate("Actions", "%n tasks", nullptr, 3), QStringLiteral("3 opgaver"));
            QCOMPARE(QLocale().language(), QLocale::Danish);
        }
        {
            // English has its plural forms too.
            UiLanguage language(QCoreApplication::instance(), QStringLiteral("en"), false, omarchy);
            QCOMPARE(QCoreApplication::translate("Actions", "%n tasks", nullptr, 1), QStringLiteral("1 task"));
            QCOMPARE(QCoreApplication::translate("Actions", "%n tasks", nullptr, 3), QStringLiteral("3 tasks"));
        }
        // Without a translator, the source text.
        QCOMPARE(QCoreApplication::translate("Actions", "Nothing to undo"), QStringLiteral("Nothing to undo"));
        qunsetenv("OMAPLAN_CONFIG");
        QLocale::setDefault(QLocale::c());
    }

    // The Omarchy language is followed live, and one without a catalog still
    // sets the locale and mirrors the window while its strings stay English.
    void omarchyLanguageIsFollowedLiveWithOrWithoutACatalog() {
        QTemporaryDir dir;
        qputenv("OMAPLAN_CONFIG", dir.filePath(QStringLiteral("none.toml")).toLocal8Bit());
        const QString omarchy = dir.filePath(QStringLiteral("omarchy/language"));
        auto pick = [&](const QByteArray &code) {
            QDir().mkpath(QFileInfo(omarchy).absolutePath());
            QFile file(omarchy);
            QVERIFY(file.open(QIODevice::WriteOnly));
            file.write(code + '\n');
        };
        {
            // Before the first pick there is no directory to watch.
            UiLanguage language(QCoreApplication::instance(), QString(), true, omarchy);
            pick("ar");
            QTRY_COMPARE(language.language(), QStringLiteral("ar"));
            QCOMPARE(QCoreApplication::translate("Actions", "Nothing to undo"), QStringLiteral("Nothing to undo"));
            QCOMPARE(QGuiApplication::layoutDirection(), Qt::RightToLeft);
            QCOMPARE(QLocale().language(), QLocale::Arabic);

            pick("da");
            QTRY_COMPARE(language.language(), QStringLiteral("da"));
            QCOMPARE(QCoreApplication::translate("Actions", "Nothing to undo"), QStringLiteral("Intet at fortryde"));
            QCOMPARE(QGuiApplication::layoutDirection(), Qt::LeftToRight);
            QCOMPARE(language.localeName(), QStringLiteral("da_DK"));
        }
        qunsetenv("OMAPLAN_CONFIG");
        QLocale::setDefault(QLocale::c());
    }

    // `omarchy agent look app` has the app draw itself offscreen, press keys
    // through its Shortcuts, save the window and quit.
    void lookScreenshotDrawsTheWindowAndQuits() {
        QTemporaryDir dir;
        const QString shot = dir.filePath(QStringLiteral("look.png"));
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), dir.path());
        env.insert(QStringLiteral("OMAPLAN_DB"), dir.filePath(QStringLiteral("plan.db")));
        env.insert(QStringLiteral("OMAPLAN_CONFIG"), dir.filePath(QStringLiteral("config.toml")));
        env.insert(QStringLiteral("OMAPLAN_SNAPSHOT"), dir.filePath(QStringLiteral("plan.json")));
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        env.insert(QStringLiteral("QT_QUICK_BACKEND"), QStringLiteral("software"));
        env.insert(QStringLiteral("QT_FORCE_STDERR_LOGGING"), QStringLiteral("1"));
        env.insert(QStringLiteral("OMARCHY_LOOK_SCREENSHOT"), shot);
        env.insert(QStringLiteral("OMARCHY_LOOK_SIZE"), QStringLiteral("900x600"));
        // "?" is one of a Shortcut's `sequences`, "4" a plain `sequence`.
        env.insert(QStringLiteral("OMARCHY_LOOK_KEYS"), QStringLiteral("4 ?"));
        env.insert(QStringLiteral("OMARCHY_LOOK_DELAY_MS"), QStringLiteral("300"));
        env.remove(QStringLiteral("QT_QPA_PLATFORMTHEME"));
        process.setProcessEnvironment(env);
        process.setProcessChannelMode(QProcess::MergedChannels);
        process.start(QCoreApplication::applicationDirPath() + QStringLiteral("/../omaplan"), {QStringLiteral("open")});
        QVERIFY(process.waitForFinished(20000));
        const QString log = QString::fromUtf8(process.readAll());
        QCOMPARE(process.exitCode(), 0);
        const QImage image(shot);
        QCOMPARE(image.size(), QSize(900, 600));
        // The window as it opens logs no QML warning either.
        QVERIFY2(!log.contains(QStringLiteral("qrc:/")), qPrintable(log));
    }

    // M2: a look presses the window's real keys, and some of them delete. It
    // works on a copy, so the plan it was pointed at is as it was.
    void lookLeavesThePlanAlone() {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("plan.db"));
        int code = 1;
        runOmaplan(db, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("Write the blog post")}, &code);
        QCOMPARE(code, 0);
        // The CLI wrote plan.json; a look must not write it again.
        const QString snapshot = dir.filePath(QStringLiteral("plan.json"));
        QVERIFY(QFile::remove(snapshot));

        const QString shot = dir.filePath(QStringLiteral("look.png"));
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("HOME"), dir.path());
        env.insert(QStringLiteral("OMAPLAN_DB"), db);
        env.insert(QStringLiteral("OMAPLAN_CONFIG"), dir.filePath(QStringLiteral("config.toml")));
        env.insert(QStringLiteral("OMAPLAN_SNAPSHOT"), snapshot);
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        env.insert(QStringLiteral("QT_QUICK_BACKEND"), QStringLiteral("software"));
        env.insert(QStringLiteral("OMARCHY_LOOK_SCREENSHOT"), shot);
        // List, select the task, delete it.
        env.insert(QStringLiteral("OMARCHY_LOOK_KEYS"), QStringLiteral("3 j d"));
        env.insert(QStringLiteral("OMARCHY_LOOK_DELAY_MS"), QStringLiteral("300"));
        env.remove(QStringLiteral("QT_QPA_PLATFORMTHEME"));
        process.setProcessEnvironment(env);
        process.start(QCoreApplication::applicationDirPath() + QStringLiteral("/../omaplan"), {QStringLiteral("open")});
        QVERIFY(process.waitForFinished(20000));
        QCOMPARE(process.exitCode(), 0);
        QVERIFY(QFile::exists(shot));

        const QString listed = runOmaplan(db, {QStringLiteral("list")}, &code);
        QVERIFY2(listed.contains(QStringLiteral("Write the blog post")), qPrintable(listed));
        // `list` reads; only the look could have written the snapshot.
        QVERIFY(!QFile::exists(snapshot));
    }

    // Runs the real binary with a private database and config.
    // With `errText`, stderr goes there instead of after stdout; `extra`
    // adds to or replaces variables of the environment.
    static QString runOmaplan(const QString &db, const QStringList &args, int *code = nullptr,
                              QString *errText = nullptr, const QHash<QString, QString> &extra = {}) {
        QProcess process;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("OMAPLAN_DB"), db);
        env.insert(QStringLiteral("OMAPLAN_CONFIG"), QFileInfo(db).absolutePath() + QStringLiteral("/config.toml"));
        env.insert(QStringLiteral("OMAPLAN_SNAPSHOT"), QFileInfo(db).absolutePath() + QStringLiteral("/plan.json"));
        env.insert(QStringLiteral("HOME"), QFileInfo(db).absolutePath());
        env.insert(QStringLiteral("LANG"), QStringLiteral("C.UTF-8"));
        env.remove(QStringLiteral("LANGUAGE"));
        env.remove(QStringLiteral("LC_ALL"));
        for (auto it = extra.begin(); it != extra.end(); ++it)
            env.insert(it.key(), it.value());
        process.setProcessEnvironment(env);
        process.start(QCoreApplication::applicationDirPath() + QStringLiteral("/../omaplan"), args);
        process.waitForFinished(20000);
        if (code)
            *code = process.exitCode();
        if (errText) {
            *errText = QString::fromUtf8(process.readAllStandardError());
            return QString::fromUtf8(process.readAllStandardOutput());
        }
        return QString::fromUtf8(process.readAllStandardOutput() + process.readAllStandardError());
    }

    void cliSpeaksTheChosenLanguageButJsonStaysEnglish() {
        QTemporaryDir dir;
        const QString db = dir.filePath(QStringLiteral("lang.db"));
        int code = 0;
        runOmaplan(db, {QStringLiteral("new"), QStringLiteral("--title"), QStringLiteral("Write"), QStringLiteral("--project"),
                        QStringLiteral("Blog"), QStringLiteral("--start"), QStringLiteral("2026-12-01")}, &code);
        QCOMPARE(code, 0);

        QCOMPARE(runOmaplan(db, {QStringLiteral("--lang"), QStringLiteral("da"), QStringLiteral("projects")}),
                 QStringLiteral("Blog (1 opgave)\n"));
        QCOMPARE(runOmaplan(db, {QStringLiteral("projects"), QStringLiteral("--lang"), QStringLiteral("en")}),
                 QStringLiteral("Blog (1 task)\n"));
        // Without --lang (no config, no Omarchy file, C locale): English.
        QCOMPARE(runOmaplan(db, {QStringLiteral("projects")}), QStringLiteral("Blog (1 task)\n"));
        // config.toml's language, overridden by --lang.
        QFile config(dir.filePath(QStringLiteral("config.toml")));
        QVERIFY(config.open(QIODevice::WriteOnly));
        config.write("language = \"da\"\n");
        config.close();
        QCOMPARE(runOmaplan(db, {QStringLiteral("projects")}), QStringLiteral("Blog (1 opgave)\n"));
        QCOMPARE(runOmaplan(db, {QStringLiteral("--lang"), QStringLiteral("en"), QStringLiteral("projects")}),
                 QStringLiteral("Blog (1 task)\n"));
        // Error messages too.
        QVERIFY(runOmaplan(db, {QStringLiteral("--lang"), QStringLiteral("da"), QStringLiteral("new")}, &code)
                    .contains(QStringLiteral("Mangler --title")));
        QCOMPARE(code, 1);
        QVERIFY(runOmaplan(db, {QStringLiteral("--lang"), QStringLiteral("da"), QStringLiteral("--help")})
                    .startsWith(QStringLiteral("Brug: omaplan")));

        // --json is the same, field for field, in every language.
        const QString jsonDa = runOmaplan(db, {QStringLiteral("--lang"), QStringLiteral("da"), QStringLiteral("list"),
                                               QStringLiteral("--json")});
        const QString jsonEn = runOmaplan(db, {QStringLiteral("--lang"), QStringLiteral("en"), QStringLiteral("list"),
                                               QStringLiteral("--json")});
        QCOMPARE(jsonDa, jsonEn);
        QVERIFY(jsonDa.contains(QStringLiteral("\"title\":\"Write\"")));
        QCOMPARE(runOmaplan(db, {QStringLiteral("--lang"), QStringLiteral("da"), QStringLiteral("summary"),
                                 QStringLiteral("--month"), QStringLiteral("--json")}),
                 runOmaplan(db, {QStringLiteral("--lang"), QStringLiteral("en"), QStringLiteral("summary"),
                                 QStringLiteral("--month"), QStringLiteral("--json")}));
    }

    void themeReadsOmarchyColorsWithFallbacks()
    {
        // Views take every color from the theme; a theme without a key (or
        // no Omarchy at all) still gives a complete dark palette.
        QTemporaryDir dir;
        Theme fallback(dir.path());
        QCOMPARE(fallback.accent(), QStringLiteral("#FFD60A"));
        QVERIFY(fallback.dark());
        for (const QString &c : {fallback.background(), fallback.surface(), fallback.raised(), fallback.border(),
                                 fallback.foreground(), fallback.muted(), fallback.danger(), fallback.success()})
            QVERIFY2(QColor::isValidColorName(c), qPrintable(c));
        QVERIFY(QColor(fallback.surface()).lightness() > QColor(fallback.background()).lightness());

        QDir().mkpath(dir.filePath("theme"));
        QFile f(dir.filePath("theme/colors.toml"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("mode = \"light\"\naccent = \"#123456\"\nbackground = \"#fafafa\"\nforeground = \"#111111\"\nred = \"#cc0000\"\n");
        f.close();
        Theme light(dir.path());
        QCOMPARE(light.accent(), QStringLiteral("#123456"));
        QVERIFY(!light.dark());
        QCOMPARE(light.background(), QStringLiteral("#fafafa"));
        QCOMPARE(light.danger(), QStringLiteral("#cc0000"));
        QVERIFY(QColor(light.muted()).lightness() > QColor(light.foreground()).lightness());
    }

    void themeTextColorsReadOnEveryPalette()
    {
        // Omarchy's palettes are terminal colours: muted is a dim colour at
        // about 2:1, and red, green or the accent can be faint on light
        // themes. As text they are lifted to WCAG AA on background and panels.
        const QList<QByteArray> palettes{
            "mode = \"dark\"\naccent = \"#7aa2f7\"\nmuted = \"#414868\"\nbackground = \"#1a1b26\"\n"
            "lighter_background = \"#24283b\"\nforeground = \"#a9b1d6\"\nred = \"#f7768e\"\ngreen = \"#9ece6a\"\n",
            "mode = \"light\"\naccent = \"#d7827e\"\nmuted = \"#cecacd\"\nbackground = \"#faf4ed\"\n"
            "foreground = \"#575279\"\nred = \"#b4637a\"\ngreen = \"#56949f\"\n",
            "mode = \"dark\"\naccent = \"#78824b\"\nmuted = \"#666666\"\nbackground = \"#222222\"\n"
            "foreground = \"#c2c2b0\"\nred = \"#685742\"\ngreen = \"#5f875f\"\n",
        };
        for (const QByteArray &palette : palettes) {
            QTemporaryDir dir;
            QDir().mkpath(dir.filePath("theme"));
            QFile f(dir.filePath("theme/colors.toml"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(palette);
            f.close();
            Theme theme(dir.path());
            QStringList texts{theme.muted(), theme.danger(), theme.success(), theme.accentText()};
            // Project colours: every palette slot, also those the theme lacks.
            for (const QString &slot : ConfigKeys::paletteSlots())
                texts << theme.paletteColor(slot);
            for (const QString &text : texts) {
                QVERIFY2(Theme::contrast(text, theme.background()) >= 4.5, qPrintable(palette + text));
                QVERIFY2(Theme::contrast(text, theme.surface()) >= 4.5, qPrintable(palette + text));
            }
            QCOMPARE(theme.paletteColor("color1"), theme.paletteColor("red"));
            QVERIFY(theme.paletteColor("white").isEmpty());
            // Secondary text stays quieter than the foreground.
            QVERIFY(Theme::contrast(theme.muted(), theme.background())
                    < Theme::contrast(theme.foreground(), theme.background()));
        }
        // A colour that already reads is left exactly as the theme has it.
        QTemporaryDir dir;
        QDir().mkpath(dir.filePath("theme"));
        QFile f(dir.filePath("theme/colors.toml"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("accent = \"#7aa2f7\"\nbackground = \"#1a1b26\"\nforeground = \"#c0caf5\"\nred = \"#f7768e\"\n");
        f.close();
        Theme tokyo(dir.path());
        QCOMPARE(tokyo.accentText(), QStringLiteral("#7aa2f7"));
        QCOMPARE(tokyo.danger(), QStringLiteral("#f7768e"));
        QCOMPARE(Theme::contrast("#000000", "#ffffff"), 21.0);
    }

    // Omaplan's font is Omarchy's: omarchy-font-set rewrites fontconfig's
    // monospace in $XDG_CONFIG_HOME/fontconfig/fonts.conf, and the window
    // takes it without a restart. As in Folio.
    void themeFollowsOmarchyFont()
    {
        QTemporaryDir config;
        const QByteArray was = qgetenv("XDG_CONFIG_HOME");
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(config.path()));
        const QFont appFont = QGuiApplication::font();
        const auto restore = qScopeGuard([&] {
            if (was.isEmpty())
                qunsetenv("XDG_CONFIG_HOME");
            else
                qputenv("XDG_CONFIG_HOME", was);
            QGuiApplication::setFont(appFont);
        });

        // Not following yet: the generic family, and the app font untouched.
        Theme theme(config.filePath("omarchy"));
        QCOMPARE(theme.fontFamily(), QStringLiteral("monospace"));

        // Without a fonts.conf of the user's: the system's monospace, never empty.
        const QString fallback = Theme::resolveFamily("monospace");
        QVERIFY(!fallback.isEmpty());
        // A machine without fonts (CI's container) resolves monospace to
        // nothing real, and has none to switch to.
        if (fallback.compare("monospace", Qt::CaseInsensitive) == 0)
            QSKIP("fontconfig knows no real fonts here");
        // A real family other than the fallback that fontconfig knows by name.
        const QStringList generic{"monospace", "sans-serif", "sans serif", "sans", "serif", "system-ui"};
        QString other, third;
        for (const QString &family : QFontDatabase::families()) {
            if (family.compare(fallback, Qt::CaseInsensitive) == 0 || generic.contains(family.toLower())
                || Theme::resolveFamily(family) != family)
                continue;
            if (other.isEmpty())
                other = family;
            else if (family != other) {
                third = family;
                break;
            }
        }
        if (third.isEmpty())
            QSKIP("fewer than three font families are installed");

        auto writeFontsConf = [&](const QString &family) {
            QDir(config.path()).mkpath("fontconfig");
            QFile file(config.filePath("fontconfig/fonts.conf"));
            QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
            // As omarchy-font-set writes it.
            file.write("<?xml version=\"1.0\"?>\n<!DOCTYPE fontconfig SYSTEM \"fonts.dtd\">\n<fontconfig>\n"
                       "  <match target=\"pattern\">\n    <test name=\"family\" qual=\"any\"><string>monospace</string></test>\n"
                       "    <edit name=\"family\" mode=\"prepend_first\" binding=\"strong\"><string>"
                       + family.toUtf8() + "</string></edit>\n  </match>\n</fontconfig>\n");
        };
        writeFontsConf(other);
        QCOMPARE(Theme::resolveFamily("monospace"), other);

        QSignalSpy changed(&theme, &Theme::fontChanged);
        theme.followSystemFont();
        QCOMPARE(theme.fontFamily(), other);
        QCOMPARE(QGuiApplication::font().family(), other);
        QCOMPARE(changed.count(), 1);

        // Live: a new choice is picked up from the rewritten file...
        writeFontsConf(third);
        QTRY_COMPARE_WITH_TIMEOUT(theme.fontFamily(), third, 3000);
        QCOMPARE(QGuiApplication::font().family(), third);
        // ...and removing it falls back to the system's monospace.
        QVERIFY(QFile::remove(config.filePath("fontconfig/fonts.conf")));
        QTRY_COMPARE_WITH_TIMEOUT(theme.fontFamily(), fallback, 3000);
    }

    // Every word on screen is in Omarchy's font and every colour comes from
    // the theme: no Text without theme.fontFamily, no fixed family, no hex.
    void qmlUsesThemeFontAndColorsOnly()
    {
        const QStringList files = QDir(repoFile("src")).entryList({"*.qml"}, QDir::Files);
        QVERIFY(files.size() > 10);
        static const QRegularExpression textOpen(QStringLiteral("\\b(Text|TextInput|TextEdit) \\{"));
        static const QRegularExpression hex(QStringLiteral("\"#[0-9a-fA-F]{3,8}\""));
        static const QRegularExpression fixedFamily(QStringLiteral("font\\.family\\s*:\\s*\""));
        for (const QString &name : files) {
            QFile file(repoFile("src/" + name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QStringList lines = QString::fromUtf8(file.readAll()).split('\n');
            for (int i = 0; i < lines.size(); ++i) {
                const QString where = name + ':' + QString::number(i + 1);
                QVERIFY2(!hex.match(lines[i]).hasMatch(), qPrintable(where + " hard-codes a colour"));
                QVERIFY2(!fixedFamily.match(lines[i]).hasMatch(), qPrintable(where + " fixes a font family"));
                // Text follows the desktop's size (omarchy display text size).
                QVERIFY2(!lines[i].contains("pixelSize:") || lines[i].contains("theme.textScale"),
                         qPrintable(where + " sets a text size that ignores theme.textScale"));
                if (!textOpen.match(lines[i]).hasMatch())
                    continue;
                // The element's own lines, up to its closing brace.
                int depth = 0;
                bool bound = false;
                for (int j = i; j < lines.size(); ++j) {
                    const int before = depth;
                    depth += lines[j].count('{') - lines[j].count('}');
                    if ((j == i || before == 1) && lines[j].contains("font.family: theme.fontFamily"))
                        bound = true;
                    if (depth <= 0)
                        break;
                }
                QVERIFY2(bound, qPrintable(where + " has a Text without font.family: theme.fontFamily"));
            }
        }
    }

    // A Text or Label without textFormat guesses HTML: a task title, an
    // agent's change or a model's answer would be drawn as markup, and an
    // <img src=http://...> in it fetched without a click.
    void qmlDrawsTextAsPlainText()
    {
        const QStringList files = QDir(repoFile("src")).entryList({"*.qml"}, QDir::Files);
        QVERIFY(files.size() > 10);
        static const QRegularExpression textOpen(QStringLiteral("\\b(Text|Label) \\{"));
        for (const QString &name : files) {
            QFile file(repoFile("src/" + name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QStringList lines = QString::fromUtf8(file.readAll()).split('\n');
            for (int i = 0; i < lines.size(); ++i) {
                if (!textOpen.match(lines[i]).hasMatch())
                    continue;
                // The element's own lines, not a nested item's.
                int depth = 0;
                bool plain = false;
                for (int j = i; j < lines.size(); ++j) {
                    const int before = depth;
                    depth += lines[j].count('{') - lines[j].count('}');
                    if ((j == i || before == 1) && lines[j].contains("textFormat: Text.PlainText"))
                        plain = true;
                    if (depth <= 0)
                        break;
                }
                QVERIFY2(plain, qPrintable(name + ':' + QString::number(i + 1)
                                           + " has a Text or Label without textFormat: Text.PlainText,"
                                             " so untrusted text would be drawn as HTML"));
            }
        }
    }

    void guiHelpersForTheKeyboardViews()
    {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QString error;
        QVERIFY(store.open(&error));
        Actions actions(&store);
        PlanModel model(&store);
        PlanListModel list;
        CalendarModel calendar;
        list.setSourceModel(&model);
        calendar.setSourceModel(&model);
        QObject::connect(&actions, &Actions::planChanged, &model, &PlanModel::reload);

        // The editor creates and edits with text fields, dates as in the CLI.
        const QDate monday = QDate(2026, 12, 7);
        QJsonObject r = actions.guiNew({{QStringLiteral("title"), QStringLiteral("Møde")},
                                        {QStringLiteral("start"), QStringLiteral("2026-12-07 10:00")},
                                        {QStringLiteral("project"), QStringLiteral("Kunde A")}});
        QVERIFY2(r["ok"].toBool(), qPrintable(r["error"].toString()));
        const QString meeting = r["payload"].toObject()["task"].toObject()["id"].toString();
        r = actions.guiNew({{QStringLiteral("title"), QStringLiteral("Heldag")}, {QStringLiteral("start"), QStringLiteral("2026-12-07")}});
        const QString allDay = r["payload"].toObject()["task"].toObject()["id"].toString();
        r = actions.guiNew({{QStringLiteral("title"), QStringLiteral("Blog")}, {QStringLiteral("project"), QStringLiteral("Blog")}});
        const QString blog = r["payload"].toObject()["task"].toObject()["id"].toString();
        QVERIFY(!actions.guiNew({{QStringLiteral("title"), QStringLiteral("X")}, {QStringLiteral("deadline"), QStringLiteral("snart")}})["ok"].toBool());

        r = actions.guiEdit(meeting, {{QStringLiteral("duration"), QStringLiteral("90")}, {QStringLiteral("deadline"), QStringLiteral("2026-12-08")}});
        QVERIFY2(r["ok"].toBool(), qPrintable(r["error"].toString()));
        QCOMPARE(actions.guiTask(meeting)["payload"].toObject()["task"].toObject()["duration_minutes"].toInt(), 90);
        QVERIFY(!actions.guiEdit(meeting, {{QStringLiteral("duration"), QStringLiteral("halvanden time")}})["ok"].toBool());

        // Date preview while typing.
        const QJsonObject parsed = actions.guiParseDate(QStringLiteral("2026-12-09 kl. 14"));
        QVERIFY(!parsed["ok"].toBool()); // ISO with "kl." is not a supported form
        const QJsonObject friday = actions.guiParseDate(QStringLiteral("fredag 10"));
        QVERIFY(friday["ok"].toBool());
        QVERIFY(friday["hasTime"].toBool());
        QCOMPARE(QDateTime::fromString(friday["date"].toString(), QStringLiteral("yyyy-MM-ddTHH:mm")).date().dayOfWeek(), 5);
        QVERIFY(!actions.guiParseDate(QStringLiteral("blabla"))["error"].toString().isEmpty());

        // Calendar order within a day: all-day first, then by time.
        calendar.setRange(monday, monday);
        QCOMPARE(calendar.ids(), (QStringList{allDay, meeting}));
        const QVariantList rows = calendar.rows();
        QCOMPARE(rows.size(), 2);
        QCOMPARE(rows.at(1).toMap().value(QStringLiteral("title")).toString(), QStringLiteral("Møde"));
        QCOMPARE(rows.at(1).toMap().value(QStringLiteral("durationMinutes")).toInt(), 90);
        QVERIFY(model.revision() > 0);
        // List: dated by day, undated last; filters and project grouping.
        QCOMPARE(list.ids(), (QStringList{meeting, allDay, blog}));
        list.setGrouping(QStringLiteral("project"));
        QCOMPARE(list.ids(), (QStringList{blog, meeting, allDay}));
        list.setGrouping(QString());
        QVERIFY(actions.setDone(allDay, true, QStringLiteral("gui")).ok);
        list.setStatusFilter(QStringLiteral("done"));
        QCOMPARE(list.ids(), QStringList{allDay});
        list.setStatusFilter(QStringLiteral("todo"));
        list.setProjectFilter(QStringLiteral("Kunde A"));
        QCOMPARE(list.ids(), QStringList{meeting});
    }

    void dataVersionDetectsOtherConnections()
    {
        // PRAGMA data_version changes only when ANOTHER connection commits,
        // which is what the window's live view relies on.
        QTemporaryDir dir;
        Store a(dir.filePath("test.db"));
        Store b(dir.filePath("test.db"));
        QString error;
        QVERIFY(a.open(&error));
        QVERIFY(b.open(&error));
        bool okA = false, okB = false;
        const int va = a.dataVersion(&okA);
        const int vb = b.dataVersion(&okB);
        QVERIFY(okA && okB);
        QCOMPARE(va, vb);

        // A write from connection A is visible in B's data_version...
        Task t;
        t.title = QStringLiteral("Fra CLI");
        QVERIFY(!a.createTask(t, QStringLiteral("cli"), &error).isEmpty());
        const int vb2 = b.dataVersion(&okB);
        QVERIFY(okB);
        QVERIFY2(vb2 != vb, qPrintable(QStringLiteral("%1 -> %2").arg(vb).arg(vb2)));

        // ...but B's own write does not change B's own data_version.
        QVERIFY(!b.createTask(t, QStringLiteral("gui"), &error).isEmpty());
        const int vb3 = b.dataVersion(&okB);
        QVERIFY(okB);
        QCOMPARE(vb3, vb2);
    }

    void planModelFollowsOtherProcesses()
    {
        // A commit from another process reloads the model and emits
        // externalChange with the source from `changes`. The database's
        // files are watched; nothing polls.
        QTemporaryDir dir;
        Store guiStore(dir.filePath("test.db"));
        QString error;
        QVERIFY(guiStore.open(&error));
        PlanModel model(&guiStore);
        model.reload();
        QCOMPARE(model.rowCount(), 0);
        QSignalSpy spy(&model, &PlanModel::externalChange);
        model.followExternalChanges();

        Store cliStore(dir.filePath("test.db")); // a second process, same file
        QVERIFY(cliStore.open(&error));
        Task t;
        t.title = QStringLiteral("Fra CLI");
        QVERIFY(!cliStore.createTask(t, QStringLiteral("cli"), &error).isEmpty());

        QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 3000);
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(spy.first().first().toString(), QStringLiteral("cli"));
        QCOMPARE(model.data(model.index(0, 0), PlanModel::TitleRole).toString(), QStringLiteral("Fra CLI"));
        // Settled: no timer runs more often than the day check, once a minute.
        QTest::qWait(200);
        for (const QTimer *timer : model.findChildren<QTimer *>())
            QVERIFY2(!timer->isActive() || timer->interval() >= 60 * 1000, qPrintable(QString::number(timer->interval())));

        // A second commit is seen the same way.
        t.title = QStringLiteral("Fra agent");
        QVERIFY(!cliStore.createTask(t, QStringLiteral("mcp"), &error).isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 2, 3000);
        QCOMPARE(spy.last().first().toString(), QStringLiteral("mcp"));
        QCOMPARE(model.rowCount(), 2);
    }

    void cliCommandsRunHeadlessWithGtkPlatformTheme()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString db = dir.filePath(QStringLiteral("plan.db"));
        const QString binary = QCoreApplication::applicationDirPath() + QStringLiteral("/../omaplan");
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("QT_QPA_PLATFORMTHEME"), QStringLiteral("gtk3"));
        env.remove(QStringLiteral("DISPLAY"));
        env.remove(QStringLiteral("WAYLAND_DISPLAY"));
        env.insert(QStringLiteral("OMAPLAN_DB"), db);

        QProcess list;
        list.setProcessEnvironment(env);
        list.start(binary, {QStringLiteral("list"), QStringLiteral("--json")});
        QVERIFY(list.waitForStarted(5000));
        QVERIFY(list.waitForFinished(10000));
        QCOMPARE(list.exitStatus(), QProcess::NormalExit);
        QCOMPARE(list.exitCode(), 0);
        QVERIFY(QJsonDocument::fromJson(list.readAllStandardOutput()).isObject());

        QProcess mcp;
        mcp.setProcessEnvironment(env);
        mcp.start(binary, {QStringLiteral("mcp")});
        QVERIFY(mcp.waitForStarted(5000));
        mcp.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\"}}\n");
        mcp.closeWriteChannel();
        QVERIFY(mcp.waitForFinished(10000));
        QCOMPARE(mcp.exitStatus(), QProcess::NormalExit);
        QCOMPARE(mcp.exitCode(), 0);
        const QJsonObject response = QJsonDocument::fromJson(mcp.readAllStandardOutput().split('\n').first()).object();
        QCOMPARE(response.value(QStringLiteral("id")).toInt(), 1);
        QVERIFY(response.value(QStringLiteral("result")).isObject());
    }

    void skillInstallUninstallInTempHome()
    {
        QTemporaryDir homeDir;
        QVERIFY(homeDir.isValid());
        const QString home = homeDir.path();
        // Two of the candidate agent dirs exist; the others do not.
        QVERIFY(QDir().mkpath(home + QStringLiteral("/.claude/skills")));
        QVERIFY(QDir().mkpath(home + QStringLiteral("/.vibe/skills")));

        const QByteArray oldHome = qgetenv("HOME");
        qputenv("HOME", home.toLocal8Bit());

        // The bundled skill is embedded in the binary.
        QVERIFY(!Skill::markdown().isEmpty());
        QVERIFY(Skill::markdown().contains(QStringLiteral("name: omaplan")));
        QCOMPARE(Skill::candidateRoots(home).size(), 2);

        // Install writes <root>/omaplan/SKILL.md atomically.
        const Skill::Result inst = Skill::install(home);
        QVERIFY2(inst.ok, qPrintable(inst.error));
        QCOMPARE(inst.installed.size(), 2);
        for (const QString &root : inst.installed) {
            QFile f(QDir(root).filePath(QStringLiteral("omaplan/SKILL.md")));
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(QString::fromUtf8(f.readAll()), Skill::markdown());
        }
        // Installing again is a no-op ("already there").
        const Skill::Result again = Skill::install(home);
        QVERIFY(again.ok);
        QCOMPARE(again.installed.size(), 0);
        QCOMPARE(again.alreadyThere.size(), 2);

        // Customized skill files survive an ordinary install and require --force.
        const QString customizedPath = home + QStringLiteral("/.claude/skills/omaplan/SKILL.md");
        QFile customized(customizedPath);
        QVERIFY(customized.open(QIODevice::WriteOnly | QIODevice::Truncate));
        customized.write("customized skill\n");
        customized.close();
        const Skill::Result conflict = Skill::install(home);
        QVERIFY(!conflict.ok);
        QCOMPARE(conflict.conflicts.size(), 1);
        QVERIFY(conflict.error.contains(QStringLiteral("--force")));
        QVERIFY(customized.open(QIODevice::ReadOnly));
        QCOMPARE(customized.readAll(), QByteArray("customized skill\n"));
        customized.close();
        QString cliOut, cliErr;
        Store cliStore(homeDir.filePath(QStringLiteral("skill-cli.db")));
        QCOMPARE(cli(cliStore, {QStringLiteral("skill"), QStringLiteral("install")}, &cliOut, &cliErr), 1);
        QVERIFY(cliErr.contains(QStringLiteral("--force")));
        QCOMPARE(cli(cliStore, {QStringLiteral("skill"), QStringLiteral("install"), QStringLiteral("--force")},
                     &cliOut, &cliErr), 0);
        const Skill::Result forced = Skill::install(home, true);
        QVERIFY2(forced.ok, qPrintable(forced.error));
        QVERIFY(customized.open(QIODevice::ReadOnly));
        QCOMPARE(customized.readAll(), Skill::markdown().toUtf8());
        customized.close();

        // An unchanged skill from an earlier release is not "customized": it is
        // replaced by the new one without --force.
        QFile previous(QStringLiteral(OMAPLAN_SRC "/../tests/fixtures/skill-main.md"));
        QVERIFY(previous.open(QIODevice::ReadOnly));
        const QByteArray previousText = previous.readAll();
        QVERIFY(previousText != Skill::markdown().toUtf8());
        QVERIFY(customized.open(QIODevice::WriteOnly | QIODevice::Truncate));
        customized.write(previousText);
        customized.close();
        const Skill::Result upgraded = Skill::install(home);
        QVERIFY2(upgraded.ok, qPrintable(upgraded.error));
        QCOMPARE(upgraded.conflicts.size(), 0);
        QVERIFY(customized.open(QIODevice::ReadOnly));
        QCOMPARE(customized.readAll(), Skill::markdown().toUtf8());
        customized.close();

        // Uninstall removes the files and the now-empty skill dirs.
        const Skill::Result un = Skill::uninstall(home);
        QVERIFY(un.ok);
        QCOMPARE(un.removed.size(), 2);
        for (const QString &root : un.removed) {
            QVERIFY(!QFile::exists(QDir(root).filePath(QStringLiteral("omaplan/SKILL.md"))));
            QVERIFY2(!QFileInfo::exists(QDir(root).filePath(QStringLiteral("omaplan"))), qPrintable(root));
        }
        // Idempotent.
        QVERIFY(Skill::uninstall(home).ok);

        // The agent home exists but skills/ does not: install creates it.
        QTemporaryDir baseOnlyHome;
        QVERIFY(QDir().mkpath(baseOnlyHome.path() + QStringLiteral("/.config/opencode")));
        const Skill::Result created = Skill::install(baseOnlyHome.path());
        QVERIFY2(created.ok, qPrintable(created.error));
        QCOMPARE(created.installed.size(), 1);
        QVERIFY(QFile::exists(baseOnlyHome.path()
                              + QStringLiteral("/.config/opencode/skills/omaplan/SKILL.md")));
        QVERIFY(Skill::uninstall(baseOnlyHome.path()).ok);
        QVERIFY(!QFile::exists(baseOnlyHome.path()
                              + QStringLiteral("/.config/opencode/skills/omaplan/SKILL.md")));

        // No agent dirs at all: clear error, not ok.
        QTemporaryDir emptyHome;
        const Skill::Result none = Skill::install(emptyHome.path());
        QVERIFY(!none.ok);
        QVERIFY(none.error.contains(QStringLiteral("~/.claude")));

        // Through the CLI with the overridden HOME: --json and exit codes.
        Store store(homeDir.filePath(QStringLiteral("cli.db")));
        QString out, err;
        QCOMPARE(cli(store, {QStringLiteral("skill"), QStringLiteral("install"), QStringLiteral("--json")}, &out, &err), 0);
        const QJsonObject obj = QJsonDocument::fromJson(out.toUtf8()).object();
        QCOMPARE(obj.value(QStringLiteral("ok")).toBool(), true);
        QCOMPARE(obj.value(QStringLiteral("installed")).toArray().size(), 2);
        QCOMPARE(cli(store, {QStringLiteral("skill"), QStringLiteral("uninstall"), QStringLiteral("--json")}, &out, &err), 0);
        QCOMPARE(cli(store, {QStringLiteral("skill"), QStringLiteral("bogus")}, &out, &err), 1);
        QVERIFY(err.contains(QStringLiteral("Usage: omaplan skill")));

        qputenv("HOME", oldHome);
    }
};

QTEST_MAIN(OmaplanTests)
#include "omaplan_tests.moc"
