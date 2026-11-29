// Repeat rules (ADR 0007): the rule text and words, the occurrence
// arithmetic, and what completing, undoing, editing and deleting a repeating
// task does through Actions, the CLI and MCP.

#include <QJsonArray>
#include <QJsonDocument>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTextStream>
#include <QtTest>

#include "actions.h"
#include "cli.h"
#include "datewords.h"
#include "ics.h"
#include "mcp.h"
#include "recurrence.h"
#include "reminders.h"
#include "snapshot.h"
#include "store.h"
#include "task.h"
#include "uilanguage.h"

namespace {

Recurrence rule(const QString &text) {
    Recurrence r;
    QString error;
    if (!Recurrence::fromRule(text, &r, &error))
        qWarning("rule %s: %s", qPrintable(text), qPrintable(error));
    return r;
}

Task repeating(const QDateTime &start, bool hasTime, const QString &ruleText) {
    Task task;
    task.id = Task::newId();
    task.title = QStringLiteral("Newsletter");
    task.start = start;
    task.startHasTime = hasTime;
    task.repeat = rule(ruleText);
    return task;
}

QList<QDate> dates(const QList<Occurrence> &list) {
    QList<QDate> out;
    for (const Occurrence &o : list)
        out << o.date;
    return out;
}

QDate d(int y, int m, int day) { return QDate(y, m, day); }

int cli(Store &store, const QStringList &args, QString *out, QString *err) {
    QTextStream o(out, QIODevice::WriteOnly), e(err, QIODevice::WriteOnly);
    return runCli(args, &store, o, e);
}

// The open task(s) of the store, in start order.
QList<Task> open(Store &store) {
    QList<Task> out;
    for (const Task &t : store.tasks())
        if (t.status == Task::Status::Todo)
            out << t;
    return out;
}

} // namespace

class RepeatTests : public QObject {
    Q_OBJECT
    std::unique_ptr<UiLanguage> m_language;

private slots:
    // English through the catalogs, as the CLI runs, so plural forms apply.
    void initTestCase() { m_language = std::make_unique<UiLanguage>(qApp, QStringLiteral("en"), false); }

    // --- The rule text -----------------------------------------------------

    void ruleTextIsCanonical_data() {
        QTest::addColumn<QString>("input");
        QTest::addColumn<QString>("canonical");
        QTest::newRow("weekly") << "FREQ=WEEKLY;BYDAY=TH" << "FREQ=WEEKLY;BYDAY=TH";
        QTest::newRow("prefix and case") << "rrule:freq=weekly;byday=th,mo" << "FREQ=WEEKLY;BYDAY=MO,TH";
        QTest::newRow("interval 1 left out") << "FREQ=DAILY;INTERVAL=1" << "FREQ=DAILY";
        QTest::newRow("order") << "UNTIL=20261130;BYDAY=TH;FREQ=WEEKLY;INTERVAL=2;WKST=SU"
                               << "FREQ=WEEKLY;INTERVAL=2;BYDAY=TH;WKST=SU;UNTIL=20261130";
        QTest::newRow("monthly") << "FREQ=MONTHLY;BYMONTHDAY=31;COUNT=5" << "FREQ=MONTHLY;BYMONTHDAY=31;COUNT=5";
        QTest::newRow("yearly") << "FREQ=YEARLY;BYMONTHDAY=29;BYMONTH=2" << "FREQ=YEARLY;BYMONTH=2;BYMONTHDAY=29";
        // A date-time UNTIL keeps its local date (23:59 UTC is the next day here).
        QTest::newRow("until utc") << "FREQ=DAILY;UNTIL=20261130T235959Z" << "FREQ=DAILY;UNTIL=20261201";
        QTest::newRow("time") << "FREQ=DAILY;BYMINUTE=30;BYHOUR=2" << "FREQ=DAILY;BYHOUR=2;BYMINUTE=30";
    }
    void ruleTextIsCanonical() {
        QFETCH(QString, input);
        QFETCH(QString, canonical);
        Recurrence r;
        QString error;
        QVERIFY2(Recurrence::fromRule(input, &r, &error), qPrintable(error));
        QCOMPARE(r.toRule(), canonical);
        Recurrence again;
        QVERIFY(Recurrence::fromRule(r.toRule(), &again, &error));
        QCOMPARE(again, r);
    }

    void ruleTextOutsideTheSubsetIsRefusedByName_data() {
        QTest::addColumn<QString>("input");
        QTest::addColumn<QString>("named");
        QTest::newRow("hourly") << "FREQ=HOURLY" << "FREQ=HOURLY";
        QTest::newRow("no freq") << "BYDAY=MO" << "FREQ";
        QTest::newRow("position") << "FREQ=WEEKLY;BYDAY=1MO" << "BYDAY=1MO";
        QTest::newRow("byday monthly") << "FREQ=MONTHLY;BYDAY=MO" << "BYDAY";
        QTest::newRow("bysetpos") << "FREQ=MONTHLY;BYSETPOS=-1" << "BYSETPOS";
        QTest::newRow("both ends") << "FREQ=DAILY;COUNT=2;UNTIL=20261201" << "UNTIL or COUNT";
        QTest::newRow("interval 0") << "FREQ=DAILY;INTERVAL=0" << "INTERVAL";
        QTest::newRow("two monthdays") << "FREQ=MONTHLY;BYMONTHDAY=1,15" << "BYMONTHDAY";
        QTest::newRow("bad until") << "FREQ=DAILY;UNTIL=tomorrow" << "UNTIL";
        QTest::newRow("twice") << "FREQ=DAILY;FREQ=WEEKLY" << "FREQ twice";
        QTest::newRow("hour alone") << "FREQ=DAILY;BYHOUR=9" << "BYHOUR and BYMINUTE";
        QTest::newRow("two hours") << "FREQ=DAILY;BYHOUR=9,17;BYMINUTE=0" << "BYHOUR and BYMINUTE";
    }
    void ruleTextOutsideTheSubsetIsRefusedByName() {
        QFETCH(QString, input);
        QFETCH(QString, named);
        Recurrence r;
        QString error;
        QVERIFY(!Recurrence::fromRule(input, &r, &error));
        QVERIFY2(error.contains(named, Qt::CaseInsensitive), qPrintable(error));
    }

    void wordsInEnglishAndDanish_data() {
        QTest::addColumn<QString>("words");
        QTest::addColumn<QString>("rule");
        QTest::newRow("every thursday") << "every thursday" << "FREQ=WEEKLY;BYDAY=TH";
        QTest::newRow("hver torsdag") << "hver torsdag" << "FREQ=WEEKLY;BYDAY=TH";
        QTest::newRow("thursdays") << "every Thursdays" << "FREQ=WEEKLY;BYDAY=TH";
        QTest::newRow("daily") << "daily" << "FREQ=DAILY";
        QTest::newRow("dagligt") << "dagligt" << "FREQ=DAILY";
        QTest::newRow("every day") << "every day" << "FREQ=DAILY";
        QTest::newRow("every 2 weeks") << "every 2 weeks" << "FREQ=WEEKLY;INTERVAL=2";
        QTest::newRow("hver 2. uge") << "hver 2. uge" << "FREQ=WEEKLY;INTERVAL=2";
        QTest::newRow("every other week") << "every other week" << "FREQ=WEEKLY;INTERVAL=2";
        QTest::newRow("hver anden torsdag") << "hver anden torsdag" << "FREQ=WEEKLY;INTERVAL=2;BYDAY=TH";
        QTest::newRow("on two days") << "every 2 weeks on monday and friday" << "FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,FR";
        QTest::newRow("mandag og torsdag") << "hver mandag og torsdag" << "FREQ=WEEKLY;BYDAY=MO,TH";
        QTest::newRow("weekdays") << "every weekday" << "FREQ=WEEKLY;BYDAY=MO,TU,WE,TH,FR";
        QTest::newRow("monthly until") << "monthly until 2027-03-01" << "FREQ=MONTHLY;UNTIL=20270301";
        QTest::newRow("månedligt indtil") << "månedligt indtil 1. marts" << "FREQ=MONTHLY;UNTIL=20270301";
        QTest::newRow("hvert år") << "hvert år" << "FREQ=YEARLY";
        QTest::newRow("every 3 months") << "every three months" << "FREQ=MONTHLY;INTERVAL=3";
        QTest::newRow("times") << "weekly 5 times" << "FREQ=WEEKLY;COUNT=5";
        QTest::newRow("gange") << "hver dag 3 gange" << "FREQ=DAILY;COUNT=3";
        QTest::newRow("until words") << "every thursday until 30 november" << "FREQ=WEEKLY;BYDAY=TH;UNTIL=20261130";
        QTest::newRow("rule text") << "FREQ=WEEKLY;BYDAY=TH" << "FREQ=WEEKLY;BYDAY=TH";
    }
    void wordsInEnglishAndDanish() {
        QFETCH(QString, words);
        QFETCH(QString, rule);
        Recurrence r;
        QString error;
        QVERIFY2(Actions::parseRepeat(words, d(2026, 11, 23), &r, &error), qPrintable(error));
        QCOMPARE(r.toRule(), rule);
    }

    void unreadableWordsAreRefused_data() {
        QTest::addColumn<QString>("words");
        QTest::newRow("nonsense") << "now and then";
        QTest::newRow("no unit") << "every";
        QTest::newRow("monday monthly") << "monthly on monday";
        QTest::newRow("bad until") << "weekly until someday";
        QTest::newRow("both ends") << "weekly 3 times until 2027-01-01";
        QTest::newRow("interval 100") << "every 100 days";
    }
    void unreadableWordsAreRefused() {
        QFETCH(QString, words);
        Recurrence r;
        QString error;
        QVERIFY(!Actions::parseRepeat(words, d(2026, 11, 23), &r, &error));
        QVERIFY(!error.isEmpty());
    }

    // Weeks of "every other week" begin on dates.week_start.
    void everyOtherWeekTakesTheWeekStartFromTheConvention() {
        const DateConvention saved = DateConvention::active();
        DateConvention sunday = saved;
        sunday.weekStart = 7;
        DateConvention::setActive(sunday);
        Recurrence r;
        QString error;
        const bool ok = Actions::parseRepeat(QStringLiteral("every other week on sunday and saturday"), d(2026, 11, 23), &r, &error);
        DateConvention::setActive(saved);
        QVERIFY2(ok, qPrintable(error));
        QCOMPARE(r.toRule(), QStringLiteral("FREQ=WEEKLY;INTERVAL=2;BYDAY=SA,SU;WKST=SU"));
    }

    void describeSaysTheRuleInASentence() {
        const QDate today(2026, 11, 23);
        QCOMPARE(rule("FREQ=WEEKLY;BYDAY=TH;UNTIL=20261130").describe(today), QStringLiteral("Every Thursday until 30 November"));
        QCOMPARE(rule("FREQ=WEEKLY;BYDAY=TH;UNTIL=20270130").describe(today),
                 QStringLiteral("Every Thursday until 30 January 2027"));
        QCOMPARE(rule("FREQ=DAILY").describe(today), QStringLiteral("Every day"));
        QCOMPARE(rule("FREQ=DAILY;INTERVAL=3;COUNT=4").describe(today), QStringLiteral("Every 3 days, 4 times"));
        QCOMPARE(rule("FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,TH").describe(today),
                 QStringLiteral("Every 2 weeks on Monday and Thursday"));
        QCOMPARE(rule("FREQ=MONTHLY;BYMONTHDAY=31").describe(today), QStringLiteral("Every month on day 31"));
        QCOMPARE(rule("FREQ=YEARLY;BYMONTH=2;BYMONTHDAY=29").describe(today), QStringLiteral("Every year on 29 February"));
        m_language = std::make_unique<UiLanguage>(qApp, QStringLiteral("da"), false);
        const QString danish = rule("FREQ=WEEKLY;BYDAY=TH;UNTIL=20261130").describe(today);
        const QString danishMonthly = rule("FREQ=MONTHLY;INTERVAL=2;BYMONTHDAY=31;COUNT=3").describe(today);
        m_language = std::make_unique<UiLanguage>(qApp, QStringLiteral("en"), false);
        QCOMPARE(danish, QStringLiteral("Hver torsdag indtil 30. november"));
        QCOMPARE(danishMonthly, QStringLiteral("Hver 2. måned den 31., 3 gange"));
    }

    // --- occurrences() -----------------------------------------------------

    void weeklyOnTwoDaysEveryOtherWeek() {
        // Monday 2026-11-23; weeks counted from that one.
        const Task task = repeating(QDateTime(d(2026, 11, 23), QTime(9, 0)), true, "FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,TH");
        QCOMPARE(dates(occurrences(task, {}, d(2026, 12, 31))),
                 (QList<QDate>{d(2026, 11, 26), d(2026, 12, 7), d(2026, 12, 10), d(2026, 12, 21), d(2026, 12, 24)}));
        // With weeks starting on Sunday, Sunday 29 November opens the next week.
        const Task sunday = repeating(QDateTime(d(2026, 11, 22), QTime(9, 0)), true, "FREQ=WEEKLY;INTERVAL=2;BYDAY=SU,SA;WKST=SU");
        QCOMPARE(dates(occurrences(sunday, {}, d(2026, 12, 20))),
                 (QList<QDate>{d(2026, 11, 28), d(2026, 12, 6), d(2026, 12, 12), d(2026, 12, 20)}));
    }

    void monthlyOnThe31stClampsToTheMonthsLastDay() {
        const Task task = repeating(QDateTime(d(2027, 1, 31), QTime(0, 0)), false, "FREQ=MONTHLY;BYMONTHDAY=31");
        QCOMPARE(dates(occurrences(task, {}, d(2027, 6, 30))),
                 (QList<QDate>{d(2027, 2, 28), d(2027, 3, 31), d(2027, 4, 30), d(2027, 5, 31), d(2027, 6, 30)}));
        // From the clamped 28 February the series returns to the 31st.
        Task clamped = task;
        clamped.start = QDateTime(d(2027, 2, 28), QTime(0, 0));
        QCOMPARE(occurrences(clamped, {}, {}, 1).first().date, d(2027, 3, 31));
    }

    void yearlyOnFebruary29() {
        const Task task = repeating(QDateTime(d(2028, 2, 29), QTime(0, 0)), false, "FREQ=YEARLY");
        QCOMPARE(dates(occurrences(task, {}, d(2032, 12, 31))),
                 (QList<QDate>{d(2029, 2, 28), d(2030, 2, 28), d(2031, 2, 28), d(2032, 2, 29)}));
    }

    void dailyKeepsItsWallTimeAcrossDaylightSaving() {
        // Europe/Copenhagen (tests/testenv.cpp): summer time from 28 March
        // 2027 and back on 31 October 2027.
        const Task spring = repeating(QDateTime(d(2027, 3, 27), QTime(9, 30)), true, "FREQ=DAILY;COUNT=3");
        const QList<Occurrence> s = occurrences(spring, {}, {});
        QCOMPARE(s.size(), 2);
        QCOMPARE(s[0].start, QDateTime(d(2027, 3, 28), QTime(9, 30)));
        QCOMPARE(s[0].start.offsetFromUtc(), 7200);
        QCOMPARE(spring.start.offsetFromUtc(), 3600);
        const Task autumn = repeating(QDateTime(d(2027, 10, 30), QTime(9, 30)), true, "FREQ=DAILY");
        const QList<Occurrence> a = occurrences(autumn, {}, d(2027, 10, 31));
        QCOMPARE(a.first().start, QDateTime(d(2027, 10, 31), QTime(9, 30)));
        QCOMPARE(a.first().start.offsetFromUtc(), 3600);
        QVERIFY(!a.first().shifted);
    }

    // 02:30 does not exist on 28 March 2027: that occurrence moves to 03:00,
    // the first minute after the gap, and the next day is 02:30 again.
    void anOccurrenceInTheDaylightSavingGapMovesToItsEnd() {
        const Task task = repeating(QDateTime(d(2027, 3, 27), QTime(2, 30)), true, "FREQ=DAILY");
        const QList<Occurrence> list = occurrences(task, {}, d(2027, 3, 29));
        QCOMPARE(list.size(), 2);
        QCOMPARE(list[0].start.time(), QTime(3, 0));
        QVERIFY(list[0].shifted);
        QCOMPARE(list[1].start.time(), QTime(2, 30));
        QVERIFY(!list[1].shifted);
    }

    // Completed through the gap: the occurrence on 28 March is at 03:00, and
    // its rule keeps 02:30, so the series is back at 02:30 the day after
    // and does not stay an hour late. Checked against python-dateutil's
    // expansion of the same RRULE (see the report of this change).
    void completingThroughTheGapKeepsTheSeriesTime() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        const Task task = repeating(QDateTime(d(2027, 3, 27), QTime(2, 30)), true, "FREQ=DAILY");
        QVERIFY(actions.create(task, QStringLiteral("cli")).ok);
        ActionResult done = actions.setDone(task.id, true, QStringLiteral("cli"), d(2027, 3, 27));
        QJsonObject next = done.payload["next"].toObject();
        QCOMPARE(next["start"].toString(), QStringLiteral("2027-03-28T03:00"));
        QCOMPARE(next["repeat"].toObject()["rule"].toString(), QStringLiteral("FREQ=DAILY;BYHOUR=2;BYMINUTE=30"));
        QCOMPARE(next["repeat"].toObject()["time"].toString(), QStringLiteral("02:30"));
        done = actions.setDone(next["id"].toString(), true, QStringLiteral("cli"), d(2027, 3, 28));
        next = done.payload["next"].toObject();
        QCOMPARE(next["start"].toString(), QStringLiteral("2027-03-29T02:30"));
        QCOMPARE(next["repeat"].toObject()["rule"].toString(), QStringLiteral("FREQ=DAILY"));
    }

    void untilCountWindowAndLimit() {
        const Task until = repeating(QDateTime(d(2026, 11, 5), QTime(0, 0)), false, "FREQ=WEEKLY;BYDAY=TH;UNTIL=20261126");
        QCOMPARE(dates(occurrences(until, {}, {})), (QList<QDate>{d(2026, 11, 12), d(2026, 11, 19), d(2026, 11, 26)}));
        // COUNT includes the task itself.
        const Task count = repeating(QDateTime(d(2026, 11, 5), QTime(0, 0)), false, "FREQ=WEEKLY;COUNT=3");
        QCOMPARE(dates(occurrences(count, {}, {})), (QList<QDate>{d(2026, 11, 12), d(2026, 11, 19)}));
        const Task once = repeating(QDateTime(d(2026, 11, 5), QTime(0, 0)), false, "FREQ=WEEKLY;COUNT=1");
        QVERIFY(occurrences(once, {}, {}).isEmpty());
        // A window keeps the index of the whole series; a limit caps it.
        const Task daily = repeating(QDateTime(d(2026, 11, 1), QTime(0, 0)), false, "FREQ=DAILY");
        const QList<Occurrence> window = occurrences(daily, d(2026, 11, 10), d(2026, 11, 30), 3);
        QCOMPARE(dates(window), (QList<QDate>{d(2026, 11, 10), d(2026, 11, 11), d(2026, 11, 12)}));
        QCOMPARE(window.first().index, 9);
        // No rule, or no date: nothing.
        Task plain = daily;
        plain.repeat = std::monostate{};
        QVERIFY(occurrences(plain, {}, d(2026, 12, 1)).isEmpty());
    }

    // The deadline keeps its distance from the start; a task with only a
    // deadline repeats on it.
    void theDeadlineMovesWithTheSeries() {
        Task task = repeating(QDateTime(d(2026, 11, 23), QTime(9, 0)), true, "FREQ=WEEKLY");
        task.deadline = QDateTime(d(2026, 11, 25), QTime(12, 0));
        task.deadlineHasTime = true;
        const Occurrence next = occurrences(task, {}, {}, 1).first();
        QCOMPARE(next.start, QDateTime(d(2026, 11, 30), QTime(9, 0)));
        QCOMPARE(next.deadline, QDateTime(d(2026, 12, 2), QTime(12, 0)));
        Task due = task;
        due.start = QDateTime();
        QCOMPARE(occurrences(due, {}, {}, 1).first().deadline, QDateTime(d(2026, 12, 2), QTime(12, 0)));
    }

    // --- Completing, undoing, editing, deleting -----------------------------

    void doneCreatesTheNextOccurrenceAndOneUndoTakesBothBack() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        Task task = repeating(QDateTime(d(2026, 11, 26), QTime(9, 0)), true, "FREQ=WEEKLY;UNTIL=20261231");
        task.durationMinutes = 60;
        task.project = QStringLiteral("Blog");
        task.priority = 2;
        task.notes = QStringLiteral("Issue notes");
        task.guesses = {QStringLiteral("start"), QStringLiteral("project")};
        QVERIFY(actions.create(task, QStringLiteral("cli")).ok);

        const ActionResult done = actions.setDone(task.id, true, QStringLiteral("gui"), d(2026, 11, 26));
        QVERIFY2(done.ok, qPrintable(done.error));
        const QJsonObject next = done.payload["next"].toObject();
        QCOMPARE(next["start"].toString(), QStringLiteral("2026-12-03T09:00"));
        QCOMPARE(next["repeat"].toObject()["rule"].toString(), QStringLiteral("FREQ=WEEKLY;BYDAY=TH;UNTIL=20261231"));
        QVERIFY2(done.text.contains(QStringLiteral("2026-12-03 09:00")), qPrintable(done.text));
        Task successor;
        QVERIFY(store.task(next["id"].toString(), &successor));
        QCOMPARE(successor.title, task.title);
        QCOMPARE(successor.notes, task.notes);
        QCOMPARE(successor.project, task.project);
        QCOMPARE(successor.priority, 2);
        QCOMPARE(successor.durationMinutes, 60);
        QCOMPARE(successor.guesses, QStringList{QStringLiteral("project")});
        Task finished;
        QVERIFY(store.task(task.id, &finished));
        QCOMPARE(finished.status, Task::Status::Done);
        QVERIFY(!hasRepeat(finished.repeat)); // the rule moved on

        const ActionResult undone = actions.undo(QStringLiteral("gui"));
        QVERIFY2(undone.ok, qPrintable(undone.error));
        QCOMPARE(store.tasks().size(), 1);
        QVERIFY(store.task(task.id, &finished));
        QCOMPARE(finished.status, Task::Status::Todo);
        QVERIFY(hasRepeat(finished.repeat));

        QVERIFY(actions.redo(QStringLiteral("gui")).ok);
        QCOMPARE(store.tasks().size(), 2);
        QCOMPARE(open(store).size(), 1);
        QCOMPARE(open(store).first().id, successor.id);
    }

    // Completed late, the next occurrence is the first that is not in the
    // past: the missed ones are skipped (and counted against COUNT), never
    // created as a backlog.
    void completingLateSkipsToTheNextFutureOccurrence() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        const Task task = repeating(QDateTime(d(2026, 11, 5), QTime(0, 0)), false, "FREQ=WEEKLY;COUNT=10");
        QVERIFY(actions.create(task, QStringLiteral("cli")).ok);
        // On Sunday 29 November: the 12th, 19th and 26th are past.
        const ActionResult done = actions.setDone(task.id, true, QStringLiteral("cli"), d(2026, 11, 29));
        QVERIFY2(done.ok, qPrintable(done.error));
        QCOMPARE(done.payload["next"].toObject()["start"].toString(), QStringLiteral("2026-12-03"));
        QCOMPARE(done.payload["skipped"].toInt(), 3);
        QCOMPARE(done.payload["next"].toObject()["repeat"].toObject()["count"].toInt(), 6);
        QVERIFY2(done.text.contains(QStringLiteral("skipped 3")), qPrintable(done.text));
        QCOMPARE(store.tasks().size(), 2);
        // Done on the day itself, today's occurrence is the next.
        const QString id = done.payload["next"].toObject()["id"].toString();
        const ActionResult early = actions.setDone(id, true, QStringLiteral("cli"), d(2026, 12, 1));
        QCOMPARE(early.payload["next"].toObject()["start"].toString(), QStringLiteral("2026-12-10"));
        QCOMPARE(early.payload["skipped"].toInt(), 0);
    }

    void theLastOccurrenceEndsTheSeries() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        const Task once = repeating(QDateTime(d(2026, 11, 26), QTime(0, 0)), false, "FREQ=WEEKLY;COUNT=1");
        QVERIFY(actions.create(once, QStringLiteral("cli")).ok);
        const ActionResult done = actions.setDone(once.id, true, QStringLiteral("cli"), d(2026, 11, 26));
        QVERIFY(done.ok);
        QVERIFY(done.payload["next"].isNull());
        QVERIFY2(done.text.contains(QStringLiteral("ended")), qPrintable(done.text));
        QCOMPARE(store.tasks().size(), 1);
        // Past UNTIL, likewise.
        const Task until = repeating(QDateTime(d(2026, 11, 26), QTime(0, 0)), false, "FREQ=WEEKLY;UNTIL=20261130");
        QVERIFY(actions.create(until, QStringLiteral("cli")).ok);
        QVERIFY(actions.setDone(until.id, true, QStringLiteral("cli"), d(2026, 11, 26)).payload["next"].isNull());
        QCOMPARE(store.tasks().size(), 2);
    }

    // Undone reopens just that occurrence: its successor keeps the rule, so
    // there is never a second series.
    void undoneReopensOnlyThatOccurrence() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        const Task task = repeating(QDateTime(d(2026, 11, 26), QTime(0, 0)), false, "FREQ=WEEKLY");
        QVERIFY(actions.create(task, QStringLiteral("cli")).ok);
        const QString next = actions.setDone(task.id, true, QStringLiteral("cli"), d(2026, 11, 26)).payload["next"].toObject()["id"].toString();
        const ActionResult reopened = actions.setDone(task.id, false, QStringLiteral("cli"));
        QVERIFY(reopened.ok);
        QCOMPARE(store.tasks().size(), 2);
        Task t, s;
        QVERIFY(store.task(task.id, &t) && store.task(next, &s));
        QCOMPARE(t.status, Task::Status::Todo);
        QVERIFY(!hasRepeat(t.repeat));
        QVERIFY(hasRepeat(s.repeat));
        // Done again is a plain done: no third task.
        QVERIFY(actions.setDone(task.id, true, QStringLiteral("cli")).payload.value("next").isUndefined());
        QCOMPARE(store.tasks().size(), 2);
    }

    // Deleting an occurrence deletes the task and with it the rule.
    void deletingAnOccurrenceEndsTheSeries() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        const Task task = repeating(QDateTime(d(2026, 11, 26), QTime(0, 0)), false, "FREQ=WEEKLY");
        QVERIFY(actions.create(task, QStringLiteral("cli")).ok);
        QVERIFY(actions.remove(task.id, QStringLiteral("cli")).ok);
        QVERIFY(store.tasks().isEmpty());
        QVERIFY(actions.undo(QStringLiteral("cli")).ok);
        Task back;
        QVERIFY(store.task(task.id, &back));
        QCOMPARE(repeatText(back.repeat), QStringLiteral("FREQ=WEEKLY;BYDAY=TH"));
    }

    // A rule is pinned to the date it was set on; moving the task keeps the
    // pattern (the series keeps its weekday), editing the rule re-pins it.
    void movingKeepsThePatternAndEditingTheRuleRepinsIt() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        Task task = repeating(QDateTime(d(2026, 11, 26), QTime(0, 0)), false, "FREQ=WEEKLY");
        QVERIFY(actions.create(task, QStringLiteral("gui")).ok);
        QVERIFY(store.task(task.id, &task));
        QCOMPARE(repeatText(task.repeat), QStringLiteral("FREQ=WEEKLY;BYDAY=TH"));
        // Dragged to Friday: this occurrence moves, the series stays on Thursdays.
        QVERIFY(actions.move(task.id, QDateTime(d(2026, 11, 27), QTime(0, 0)), false, QStringLiteral("gui")).ok);
        QVERIFY(store.task(task.id, &task));
        QCOMPARE(occurrences(task, {}, {}, 1).first().date, d(2026, 12, 3));
        // Setting the rule again takes the task's date now.
        QJsonObject patch;
        QString error;
        QVERIFY(Actions::patchFromFields({{QStringLiteral("repeat"), QStringLiteral("weekly")}}, &patch, &error));
        QVERIFY(actions.update(task.id, patch, QStringLiteral("gui")).ok);
        QVERIFY(store.task(task.id, &task));
        QCOMPARE(repeatText(task.repeat), QStringLiteral("FREQ=WEEKLY;BYDAY=FR"));
        // An empty value clears it.
        QVERIFY(Actions::patchFromFields({{QStringLiteral("repeat"), QString()}}, &patch, &error));
        QVERIFY(actions.update(task.id, patch, QStringLiteral("gui")).ok);
        QVERIFY(store.task(task.id, &task));
        QVERIFY(!hasRepeat(task.repeat));
    }

    void aRuleNeedsAStartOrADeadline() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        Task undated;
        undated.title = QStringLiteral("Blog");
        undated.repeat = rule("FREQ=DAILY");
        const ActionResult refused = actions.create(undated, QStringLiteral("cli"));
        QVERIFY(!refused.ok);
        QVERIFY2(refused.error.contains(QStringLiteral("start or a deadline")), qPrintable(refused.error));
        // Clearing the start of a repeating task is refused the same way.
        Task task = repeating(QDateTime(d(2026, 11, 26), QTime(0, 0)), false, "FREQ=DAILY");
        QVERIFY(actions.create(task, QStringLiteral("cli")).ok);
        QJsonObject patch;
        QString error;
        QVERIFY(Actions::patchFromFields({{QStringLiteral("start"), QString()}}, &patch, &error));
        QVERIFY(!actions.update(task.id, patch, QStringLiteral("cli")).ok);
        // A deadline is enough.
        QVERIFY(Actions::patchFromFields({{QStringLiteral("start"), QString()}, {QStringLiteral("deadline"), QStringLiteral("2026-11-27")}},
                                         &patch, &error));
        QVERIFY(actions.update(task.id, patch, QStringLiteral("cli")).ok);
    }

    // A rule this build cannot read (a newer build's, or edited by hand) is
    // kept verbatim, said to be unsupported, and never expanded or dropped.
    void anUnsupportedStoredRuleIsKeptVerbatim() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        Task task = repeating(QDateTime(d(2026, 11, 26), QTime(0, 0)), false, "FREQ=WEEKLY");
        QVERIFY(actions.create(task, QStringLiteral("cli")).ok);
        const QString newer = QStringLiteral("FREQ=MONTHLY;BYDAY=2TU");
        QSqlQuery q(store.database());
        QVERIFY(q.exec(QStringLiteral("UPDATE tasks SET repeat_rule='%1'").arg(newer)));

        const ActionResult shown = actions.show(task.id);
        QCOMPARE(shown.payload["task"].toObject()["repeat"].toObject(),
                 (QJsonObject{{"rule", newer}, {"supported", false}}));
        QVERIFY2(shown.text.contains(QStringLiteral("unsupported rule")), qPrintable(shown.text));
        QVERIFY(occurrences([&] { Task t; store.task(task.id, &t); return t; }(), {}, {}).isEmpty());
        // Editing another field keeps it; completing creates nothing and keeps it.
        QVERIFY(actions.update(task.id, {{"title", "Blog"}}, QStringLiteral("cli")).ok);
        QVERIFY(actions.setDone(task.id, true, QStringLiteral("cli")).ok);
        QCOMPARE(store.tasks().size(), 1);
        Task kept;
        QVERIFY(store.task(task.id, &kept));
        QCOMPARE(repeatText(kept.repeat), newer);
        // Undo restores it exactly too.
        QVERIFY(actions.undo(QStringLiteral("cli")).ok);
        QVERIFY(store.task(task.id, &kept));
        QCOMPARE(repeatText(kept.repeat), newer);
        // But it is never written anew.
        QVERIFY(!actions.update(task.id, {{"repeat", "FREQ=HOURLY"}}, QStringLiteral("cli")).ok);
    }

    // A schema 6 database gains the column, and its history (whose tasks
    // have no "repeat") still undoes.
    void aVersion6DatabaseMigratesAndItsHistoryUndoes() {
        QTemporaryDir dir;
        const QString path = dir.filePath("v6.db");
        QString id;
        {
            Store store(path);
            QVERIFY(store.open());
            Task task;
            task.title = QStringLiteral("Blog");
            task.start = QDateTime(d(2026, 11, 26), QTime(0, 0));
            id = store.createTask(task, QStringLiteral("cli"));
            QVERIFY(!id.isEmpty());
            Task edited;
            QVERIFY(store.task(id, &edited));
            edited.title = QStringLiteral("Blog post");
            QVERIFY(store.updateTask(edited, QStringLiteral("cli")));
            // Back to what version 6 wrote: no column, no "repeat" in the log.
            QSqlQuery q(store.database());
            QVERIFY(q.exec(QStringLiteral("ALTER TABLE tasks DROP COLUMN repeat_rule")));
            QVERIFY(q.exec(QStringLiteral("UPDATE changes SET before_json=json_remove(before_json, '$.repeat'),"
                                          " after_json=json_remove(after_json, '$.repeat')")));
            QVERIFY(q.exec(QStringLiteral("PRAGMA user_version=6")));
        }
        Store store(path);
        QString error;
        QVERIFY2(store.open(&error), qPrintable(error));
        QCOMPARE(store.schemaVersion(), 7);
        Actions actions(&store);
        QVERIFY(actions.undo(QStringLiteral("cli")).ok);
        Task task;
        QVERIFY(store.task(id, &task));
        QCOMPARE(task.title, QStringLiteral("Blog"));
        QVERIFY(!hasRepeat(task.repeat));
        // And the task can be given a rule.
        QVERIFY(actions.update(id, {{"repeat", "FREQ=WEEKLY"}}, QStringLiteral("cli")).ok);
    }

    // The next occurrence is a new task, so its reminder arms by itself.
    void theNextOccurrenceIsReminded() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        const Task task = repeating(QDateTime(d(2026, 11, 26), QTime(9, 0)), true, "FREQ=WEEKLY");
        QVERIFY(actions.create(task, QStringLiteral("cli")).ok);
        const QSet<QString> sent{Store::reminderKey(task.id, QStringLiteral("start"), QStringLiteral("2026-11-26T09:00"))};
        QVERIFY(Reminders::due(store.tasks(), QDateTime(d(2026, 11, 26), QTime(9, 0)), 0, 8, {}).size() == 1);
        const QString next = actions.setDone(task.id, true, QStringLiteral("cli"), d(2026, 11, 26)).payload["next"].toObject()["id"].toString();
        const QList<Reminders::Due> due = Reminders::due(store.tasks(), QDateTime(d(2026, 12, 3), QTime(9, 0)), 0, 8, sent);
        QCOMPARE(due.size(), 1);
        QCOMPARE(due.first().task.id, next);
        QVERIFY(!due.first().notified);
    }

    // An approved proposal stores the rule; the user may have typed words
    // over the engine's rule text on the card, and an unreadable one stops
    // the approval as an unreadable date does.
    // plan.json carries the rule; the calendar feed repeats the event with
    // an RRULE. A timed series is in the zone's wall time with a VTIMEZONE,
    // so it does not move an hour at a daylight saving change, and its
    // UNTIL is a UTC date-time as DTSTART is a date-time (RFC 5545 3.3.10);
    // an all-day one has a DATE UNTIL. A done occurrence keeps no rule, so
    // it and its successor never make two series. A rule this build cannot
    // read gives a single event.
    void theCalendarFeedRepeatsTheSeries() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        Task newsletter = repeating(QDateTime(d(2026, 12, 3), QTime(8, 30)), true, "FREQ=WEEKLY;BYDAY=TH;UNTIL=20261231");
        newsletter.durationMinutes = 30;
        QVERIFY(actions.create(newsletter, QStringLiteral("cli")).ok);
        Task month = repeating(QDateTime(d(2027, 1, 31), QTime(0, 0)), false, "FREQ=MONTHLY;COUNT=4");
        month.title = QStringLiteral("Month end report");
        QVERIFY(actions.create(month, QStringLiteral("cli")).ok);
        const ActionResult done = actions.setDone(newsletter.id, true, QStringLiteral("cli"), d(2026, 12, 3));
        QVERIFY(done.ok);
        const QString next = done.payload["next"].toObject()["id"].toString();
        // A newer build's rule, written to the database by hand.
        QSqlQuery query(store.database());
        QVERIFY(query.exec(QStringLiteral("UPDATE tasks SET repeat_rule='FREQ=MONTHLY;BYDAY=1MO' WHERE id='%1'").arg(month.id)));

        const QJsonObject plan = Snapshot::build(store.tasks(), QDateTime(d(2026, 12, 3), QTime(9, 0)), {}, "en");
        QCOMPARE(plan["version"].toInt(), 4);
        QJsonObject exported;
        for (const QJsonValue &t : plan["tasks"].toArray())
            if (t.toObject()["id"].toString() == next)
                exported = t.toObject()["repeat"].toObject();
        QCOMPARE(exported["rule"].toString(), QStringLiteral("FREQ=WEEKLY;BYDAY=TH;UNTIL=20261231"));
        QCOMPARE(exported["until"].toString(), QStringLiteral("2026-12-31"));

        const QString feed = QString::fromUtf8(Ics::calendar(plan)).replace(QStringLiteral("\r\n "), QString());
        const QStringList lines = feed.split(QStringLiteral("\r\n"));
        const auto event = [&](const QString &id) {
            const qsizetype at = lines.indexOf("UID:" + id + "@omaplan");
            return at < 0 ? QStringList() : lines.mid(at + 1, lines.indexOf(QStringLiteral("END:VEVENT"), at) - at - 1);
        };
        QCOMPARE(feed.count(QStringLiteral("BEGIN:VTIMEZONE")), 1);
        QVERIFY(lines.contains(QStringLiteral("TZID:Europe/Copenhagen")));
        QVERIFY(lines.contains(QStringLiteral("RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=-1SU")));
        QVERIFY(lines.contains(QStringLiteral("RRULE:FREQ=YEARLY;BYMONTH=10;BYDAY=-1SU")));
        const QStringList series = event(next);
        QVERIFY2(series.contains(QStringLiteral("DTSTART;TZID=Europe/Copenhagen:20261210T083000")), qPrintable(series.join('|')));
        QVERIFY(series.contains(QStringLiteral("DTEND;TZID=Europe/Copenhagen:20261210T090000")));
        // The end of 31 December in Copenhagen, in UTC.
        QVERIFY(series.contains(QStringLiteral("RRULE:FREQ=WEEKLY;BYDAY=TH;UNTIL=20261231T225959Z")));
        const QStringList finished = event(newsletter.id);
        QVERIFY(finished.contains(QStringLiteral("DTSTART:20261203T073000Z")));
        QVERIFY(finished.contains(QStringLiteral("SUMMARY:✓ Newsletter")));
        QVERIFY(!finished.join('|').contains(QStringLiteral("RRULE")));
        QCOMPARE(feed.count(QStringLiteral("RRULE:FREQ=WEEKLY")), 1);
        QVERIFY(!event(month.id).join('|').contains(QStringLiteral("RRULE")));

        // All day: UNTIL is a DATE; the 31st is the last day of shorter months.
        Task allDay = repeating(QDateTime(d(2027, 1, 31), QTime(0, 0)), false, "FREQ=MONTHLY;UNTIL=20270630");
        const QJsonObject dayPlan = Snapshot::build({allDay}, QDateTime(d(2026, 12, 3), QTime(9, 0)), {}, "en");
        const QString dayFeed = QString::fromUtf8(Ics::calendar(dayPlan));
        QVERIFY2(dayFeed.contains(QStringLiteral("RRULE:FREQ=MONTHLY;BYMONTHDAY=28,29,30,31;BYSETPOS=-1;UNTIL=20270630\r\n")),
                 qPrintable(dayFeed));
        QVERIFY(!dayFeed.contains(QStringLiteral("VTIMEZONE")));
        // A plan without a repeating task is the feed it always was.
        Task plain = allDay;
        plain.repeat = std::monostate{};
        QVERIFY(!Ics::calendar(Snapshot::build({plain}, QDateTime(d(2026, 12, 3), QTime(9, 0)), {}, "en")).contains("RRULE"));
    }

    void approvingAProposalStoresItsRule() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        const auto proposal = [](const QString &repeat) {
            return QJsonObject{{"tasks", QJsonArray{QJsonObject{{"title", "Newsletter"}, {"start", "2099-01-01"}, {"repeat", repeat}}}}};
        };
        QVERIFY(actions.approve(proposal("FREQ=WEEKLY;BYDAY=TH;UNTIL=20990131"), {}, QStringLiteral("gui")).ok);
        QVERIFY(actions.approve(proposal("hver anden torsdag"), {}, QStringLiteral("gui")).ok);
        QStringList rules;
        for (const Task &t : store.tasks())
            rules << repeatText(t.repeat);
        rules.sort();
        QCOMPARE(rules, (QStringList{"FREQ=WEEKLY;BYDAY=TH;UNTIL=20990131", "FREQ=WEEKLY;INTERVAL=2;BYDAY=TH"}));
        const ActionResult refused = actions.approve(proposal("now and then"), {}, QStringLiteral("gui"));
        QVERIFY(!refused.ok);
        QVERIFY2(refused.error.startsWith(QStringLiteral("Newsletter: ")), qPrintable(refused.error));
        QCOMPARE(store.tasks().size(), 2);
    }

    // --- CLI and MCP ---------------------------------------------------------

    void cliNewShowListDoneAndEdit() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        QString out, err;
        QCOMPARE(cli(store, {"new", "--title", "Newsletter", "--start", "2099-01-01 09:00", "--repeat", "hver torsdag",
                             "--json"}, &out, &err), 0);
        const QJsonObject created = QJsonDocument::fromJson(out.toUtf8()).object()["task"].toObject();
        const QString id = created["id"].toString();
        QCOMPARE(created["repeat"].toObject(),
                 (QJsonObject{{"rule", "FREQ=WEEKLY;BYDAY=TH"}, {"supported", true}, {"frequency", "weekly"},
                              {"interval", 1}, {"weekdays", QJsonArray{"thursday"}}, {"month_day", QJsonValue()},
                              {"month", QJsonValue()}, {"time", QJsonValue()}, {"until", QJsonValue()},
                              {"count", QJsonValue()}}));
        out.clear();
        QCOMPARE(cli(store, {"show", id}, &out, &err), 0);
        QVERIFY2(out.contains(QStringLiteral("repeat: Every Thursday")), qPrintable(out));
        out.clear();
        QCOMPARE(cli(store, {"list"}, &out, &err), 0);
        QVERIFY2(out.contains(QStringLiteral("(repeats)")), qPrintable(out));
        out.clear();
        QCOMPARE(cli(store, {"list", "--json"}, &out, &err), 0);
        QCOMPARE(QJsonDocument::fromJson(out.toUtf8()).object()["tasks"].toArray()[0].toObject()["repeat"].toObject()["rule"].toString(),
                 QStringLiteral("FREQ=WEEKLY;BYDAY=TH"));
        // 2099-01-01 is a Thursday; done names the next one.
        out.clear();
        QCOMPARE(cli(store, {"done", id}, &out, &err), 0);
        QVERIFY2(out.contains(QStringLiteral("Next:")) && out.contains(QStringLiteral("2099-01-08 09:00")), qPrintable(out));
        out.clear();
        QCOMPARE(cli(store, {"done", open(store).first().id, "--json"}, &out, &err), 0);
        QCOMPARE(QJsonDocument::fromJson(out.toUtf8()).object()["next"].toObject()["start"].toString(),
                 QStringLiteral("2099-01-15T09:00"));
        // An unreadable rule is an error at input; an empty one clears it.
        err.clear();
        QCOMPARE(cli(store, {"edit", open(store).first().id, "--repeat", "now and then"}, &out, &err), 1);
        QVERIFY2(err.contains(QStringLiteral("repeat")), qPrintable(err));
        QCOMPARE(cli(store, {"edit", open(store).first().id, "--repeat", ""}, &out, &err), 0);
        QVERIFY(!hasRepeat(open(store).first().repeat));
        err.clear();
        QCOMPARE(cli(store, {"new", "--title", "Blog", "--repeat", "daily"}, &out, &err), 1);
        QVERIFY2(err.contains(QStringLiteral("start or a deadline")), qPrintable(err));
    }

    void mcpTakesARepeatAndDoneReturnsTheNext() {
        QTemporaryDir dir;
        Store store(dir.filePath("t.db"));
        QVERIFY(store.open());
        Actions actions(&store);
        McpServer mcp(&actions);
        bool described = false;
        for (const QJsonValue &tool : McpServer::toolList()["tools"].toArray())
            if (tool["name"] == QStringLiteral("new"))
                described = tool["inputSchema"]["properties"]["repeat"]["description"].toString().contains(QStringLiteral("RRULE"));
        QVERIFY(described);
        const auto call = [&](int n, const QString &name, const QJsonObject &arguments) {
            return mcp.handle(QJsonObject{{"jsonrpc", "2.0"}, {"id", n}, {"method", "tools/call"},
                                          {"params", QJsonObject{{"name", name}, {"arguments", arguments}}}})
                .toObject()["result"].toObject();
        };
        const QJsonObject created = call(1, "new", {{"title", "Newsletter"}, {"start", "2099-01-01"}, {"repeat", "every thursday"}});
        QVERIFY(!created["isError"].toBool());
        const QString id = created["structuredContent"]["task"]["id"].toString();
        const QJsonObject done = call(2, "done", {{"id", id}});
        QCOMPARE(done["structuredContent"]["next"]["start"].toString(), QStringLiteral("2099-01-08"));
        QVERIFY(call(3, "new", {{"title", "X"}, {"start", "2099-01-01"}, {"repeat", "FREQ=SECONDLY"}})["isError"].toBool());
    }
};

QTEST_GUILESS_MAIN(RepeatTests)
#include "tst_repeat.moc"
