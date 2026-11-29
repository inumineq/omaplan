// The settings panel in the real window, offscreen. Invented data, a fake
// command engine and a fake vibe on PATH (claude is not there); no test calls
// a real AI. Each test opens the panel from the closed window.
#include <QElapsedTimer>
#include <QFile>
#include <QFontMetricsF>
#include <QJsonObject>
#include <QGuiApplication>
#include <QJSValue>
#include <QRandomGenerator>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtTest>

#include "actions.h"
#include "config.h"
#include "planmodel.h"
#include "settings.h"
#include "snapshot.h"
#include "store.h"
#include "theme.h"
#include "uilanguage.h"

namespace {
// Every QML warning since the last check. Some runtime warnings (binding
// loops, "Unable to assign", TypeErrors) only reach the message handler, so
// it collects any warning that names a QML file besides QQmlEngine::warnings.
QStringList qmlWarnings;
QtMessageHandler previousHandler = nullptr;

void collectQmlWarnings(QtMsgType type, const QMessageLogContext &context, const QString &message) {
    static const QRegularExpression qmlLocation(QStringLiteral("qrc:/\\S+\\.qml"));
    if ((type == QtWarningMsg || type == QtCriticalMsg) && qmlLocation.match(message).hasMatch())
        qmlWarnings << message;
    previousHandler(type, context, message);
}
} // namespace

class PanelTests : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    QString m_cfg;
    std::unique_ptr<UiLanguage> m_language;
    std::unique_ptr<Theme> m_theme;
    std::unique_ptr<Settings> m_settings;
    std::unique_ptr<Store> m_store;
    std::unique_ptr<Actions> m_actions;
    std::unique_ptr<PlanModel> m_model;
    std::unique_ptr<QQmlApplicationEngine> m_engine;
    QQuickWindow *m_window = nullptr;
    QObject *m_panel = nullptr;

    static void pump(int ms = 120) {
        QElapsedTimer t;
        t.start();
        while (t.elapsed() < ms) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            QThread::msleep(5);
        }
    }
    void key(Qt::Key k, Qt::KeyboardModifiers m = Qt::NoModifier) { QTest::keyClick(m_window, k, m); pump(); }
    void type(const QString &text) {
        for (const QChar c : text) {
            QKeyEvent press(QEvent::KeyPress, Qt::Key_unknown, Qt::NoModifier, QString(c));
            QKeyEvent release(QEvent::KeyRelease, Qt::Key_unknown, Qt::NoModifier, QString(c));
            QCoreApplication::sendEvent(m_window, &press);
            QCoreApplication::sendEvent(m_window, &release);
        }
        pump();
    }
    // The visual tree, not QObject children: Repeater delegates have no QObject parent.
    static QQuickItem *find(QQuickItem *root, const QString &name) {
        for (QQuickItem *child : root->childItems()) {
            if (child->objectName() == name)
                return child;
            if (QQuickItem *found = find(child, name))
                return found;
        }
        return nullptr;
    }
    QQuickItem *item(const QString &name) const { return find(m_window->contentItem(), name); }
    QString focusName() const {
        QQuickItem *f = m_window->activeFocusItem();
        return f ? f->objectName() : QString();
    }
    // Clicks the middle of an item; it is scrolled into view first, and the
    // click must land where it is seen, not in a part a clipping parent cuts off.
    void click(QQuickItem *target) {
        if (target->activeFocusOnTab())
            target->forceActiveFocus();
        QQuickItem *flick = item(QStringLiteral("settingsFlick"));
        if (flick && flick->isAncestorOf(target)) {
            const QRectF r = target->mapRectToItem(flick, target->boundingRect());
            qreal y = flick->property("contentY").toReal();
            if (r.bottom() > flick->height())
                y += r.bottom() - flick->height();
            if (r.top() < 0)
                y += r.top();
            flick->setProperty("contentY", y);
        }
        pump();
        const QPointF centre = target->mapToScene(QPointF(target->width() / 2, target->height() / 2));
        for (QQuickItem *a = target->parentItem(); a; a = a->parentItem())
            QVERIFY2(!a->clip() || a->contains(a->mapFromScene(centre)),
                     qPrintable(QStringLiteral("%1 is cut off: its centre (%2, %3) is outside a clipping parent")
                                    .arg(target->objectName()).arg(centre.x()).arg(centre.y())));
        const QPoint p = centre.toPoint();
        QTest::mouseClick(m_window, Qt::LeftButton, {}, p);
        pump();
    }
    void writeConfig(const QByteArray &text) {
        QFile f(m_cfg);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(text);
        f.close();
        m_settings->reload();
        pump();
    }
    void openPanel(const char *section = "engine") {
        if (m_panel->property("visible").toBool())
            QMetaObject::invokeMethod(m_panel, "close");
        pump();
        key(Qt::Key_Comma, Qt::ControlModifier);
        m_panel->setProperty("section", section);
        pump();
    }
    QString fileText() const {
        QFile f(m_cfg);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    }
    // Any QML warning fails the test it was reported in.
    static void verifyNoQmlWarnings() {
        pump(50);
        QStringList found = std::exchange(qmlWarnings, {});
        found.removeDuplicates();
        QVERIFY2(found.isEmpty(), qPrintable(QStringLiteral("QML warnings:\n") + found.join(QLatin1Char('\n'))));
    }

private slots:
    void initTestCase() {
        previousHandler = qInstallMessageHandler(collectQmlWarnings);
        QVERIFY(m_dir.isValid());
        qputenv("OMAPLAN_DB", m_dir.filePath("plan.db").toLocal8Bit());
        qputenv("OMAPLAN_SNAPSHOT", m_dir.filePath("plan.json").toLocal8Bit());
        qputenv("XDG_CONFIG_HOME", m_dir.filePath("xdg").toLocal8Bit());
        QDir().mkpath(m_dir.filePath("bin"));
        QFile vibe(m_dir.filePath("bin/vibe"));
        QVERIFY(vibe.open(QIODevice::WriteOnly));
        vibe.write("#!/bin/sh\nexit 1\n");
        vibe.close();
        vibe.setPermissions(QFileDevice::ReadOwner | QFileDevice::ExeOwner);
        // The test PATH (tests/testenv.cpp) holds plain tools and no AI CLI.
        qputenv("PATH", QFile::encodeName(m_dir.filePath("bin")) + ':' + qgetenv("PATH"));
        // A slow fake engine: Test can be cancelled while it runs.
        QFile slow(m_dir.filePath("slow.sh"));
        QVERIFY(slow.open(QIODevice::WriteOnly));
        slow.write(QStringLiteral("cat >/dev/null; sleep 1.5; touch %1; echo '{\"tasks\":[],\"unresolved\":[]}'\n")
                       .arg(m_dir.filePath("slow-finished")).toUtf8());
        slow.close();
        m_cfg = m_dir.filePath("config.toml");
        qputenv("OMAPLAN_CONFIG", m_cfg.toLocal8Bit());
        QFile cfg(m_cfg);
        QVERIFY(cfg.open(QIODevice::WriteOnly));
        cfg.write(QStringLiteral("[engine]\ncommand = \"sh %1\"\n").arg(slow.fileName()).toUtf8());
        cfg.close();

        QQuickStyle::setStyle(QStringLiteral("Material"));
        // English from the Omarchy language, not --lang, so `language` in
        // config.toml can switch it live.
        QFile omarchyLanguage(m_dir.filePath("language"));
        QVERIFY(omarchyLanguage.open(QIODevice::WriteOnly));
        omarchyLanguage.write("en\n");
        omarchyLanguage.close();
        m_language = std::make_unique<UiLanguage>(qApp, QString(), false, m_dir.filePath("language"));
        QDir().mkpath(m_dir.filePath("omarchy/theme"));
        m_theme = std::make_unique<Theme>(m_dir.filePath("omarchy"));
        m_settings = std::make_unique<Settings>(m_language.get());
        registerQmlTypes();
        m_store = std::make_unique<Store>();
        QString error;
        QVERIFY2(m_store->open(&error), qPrintable(error));
        m_actions = std::make_unique<Actions>(m_store.get());
        for (const QString &project : {QStringLiteral("Blog"), QStringLiteral("constructor"), QStringLiteral("<b>Bold</b>"),
                                       QStringLiteral("A project with a rather long name that will not fit")}) {
            Task t;
            t.title = QStringLiteral("Task for ") + project;
            t.project = project;
            t.start = QDateTime(QDate::currentDate(), QTime(10, 0));
            t.startHasTime = true;
            m_actions->create(t, QStringLiteral("cli"));
        }
        m_model = std::make_unique<PlanModel>(m_store.get());
        connect(m_actions.get(), &Actions::planChanged, m_model.get(), &PlanModel::reload);
        m_model->reload();

        m_engine = std::make_unique<QQmlApplicationEngine>();
        connect(m_engine.get(), &QQmlEngine::warnings, this, [](const QList<QQmlError> &errors) {
            for (const QQmlError &error : errors)
                qmlWarnings << error.toString();
        });
        QQmlContext *context = m_engine->rootContext();
        context->setContextProperty(QStringLiteral("uiLanguage"), m_language.get());
        context->setContextProperty(QStringLiteral("theme"), m_theme.get());
        context->setContextProperty(QStringLiteral("actions"), m_actions.get());
        context->setContextProperty(QStringLiteral("planModel"), m_model.get());
        context->setContextProperty(QStringLiteral("settings"), m_settings.get());
        m_engine->load(QUrl(QStringLiteral("qrc:/Main.qml")));
        QVERIFY(!m_engine->rootObjects().isEmpty());
        m_window = qobject_cast<QQuickWindow *>(m_engine->rootObjects().first());
        QVERIFY(m_window);
        m_window->resize(1280, 800);
        m_window->show();
        m_window->requestActivate();
        pump(300);
        m_panel = item(QStringLiteral("settingsPanel"));
        QVERIFY(m_panel);
        verifyNoQmlWarnings();
    }
    void cleanup() { verifyNoQmlWarnings(); }

    // M1: saving a field in an engine card keeps the card, and the focus moves on.
    void savingAnEngineFieldKeepsTheFocus() {
        openPanel();
        QPointer<QQuickItem> field = item(QStringLiteral("field:engine.vibe.model"));
        QVERIFY(field);
        field->forceActiveFocus();
        type(QStringLiteral("medium"));
        key(Qt::Key_Tab);
        QCOMPARE(AppConfig::load(m_cfg).vibeModel, QStringLiteral("medium"));
        QVERIFY2(field, "the card was rebuilt");
        QCOMPARE(focusName(), QStringLiteral("test:claude"));
        // Enter saves too, and the field keeps the focus.
        QQuickItem *claude = item(QStringLiteral("field:engine.claude.model"));
        claude->forceActiveFocus();
        type(QStringLiteral("opus"));
        key(Qt::Key_Return);
        QCOMPARE(AppConfig::load(m_cfg).claudeModel, QStringLiteral("opus"));
        QCOMPARE(focusName(), QStringLiteral("field:engine.claude.model"));
    }

    // A chosen default engine can be given back: the first choice follows
    // Omarchy's default agent again by taking the line out of the file.
    void defaultEngineCanFollowOmarchyAgain() {
        const QByteArray before = fileText().toUtf8();
        ConfigFile file(m_cfg);
        file.set(QStringLiteral("engine"), QStringLiteral("default"), QStringLiteral("claude"));
        QVERIFY(file.save());
        m_settings->reload();
        pump();
        openPanel();
        QQuickItem *choice = item(QStringLiteral("choice:engine.default"));
        QVERIFY(choice);
        QCOMPARE(choice->property("value").toString(), QStringLiteral("claude"));
        choice->forceActiveFocus();
        key(Qt::Key_Left);
        QCOMPARE(AppConfig::load(m_cfg).engine, QStringLiteral("vibe"));
        QVERIFY(fileText().contains(QStringLiteral("default =")));
        key(Qt::Key_Left);
        QCOMPARE(choice->property("value").toString(), QStringLiteral("auto"));
        QVERIFY2(!fileText().contains(QStringLiteral("default =")), qPrintable(fileText()));
        // And back to a choice of one's own.
        key(Qt::Key_Right);
        QCOMPARE(choice->property("value").toString(), QStringLiteral("vibe"));
        QVERIFY(fileText().contains(QStringLiteral("default =")));
        writeConfig(before);
    }

    // M1: the first click on Test after typing in a field runs the test.
    void firstClickOnTestRunsIt() {
        openPanel();
        QSignalSpy spy(m_actions.get(), &Actions::engineTested);
        QQuickItem *field = item(QStringLiteral("field:engine.claude.model"));
        field->forceActiveFocus();
        type(QStringLiteral("x"));
        click(item(QStringLiteral("test:claude")));
        QTRY_COMPARE_WITH_TIMEOUT(spy.size(), 1, 3000); // claude is not on PATH: an error at once
        QCOMPARE(spy.at(0).at(0).toString(), QStringLiteral("claude"));
        QVERIFY(AppConfig::load(m_cfg).claudeModel.endsWith(QLatin1Char('x')));
    }

    // M6: Esc in a field restores the stored value; the next Esc closes. Nothing half-typed is saved.
    void escapeRestoresAFieldBeforeClosing() {
        openPanel();
        const QString before = fileText();
        QQuickItem *field = item(QStringLiteral("field:engine.command"));
        field->forceActiveFocus();
        type(QStringLiteral("oops"));
        key(Qt::Key_Escape);
        QVERIFY(m_panel->property("visible").toBool());
        QCOMPARE(field->property("text").toString(), AppConfig::load(m_cfg).command);
        key(Qt::Key_Escape);
        QVERIFY(!m_panel->property("visible").toBool());
        QCOMPARE(fileText(), before);
        // Closing with a half edit (the gear, a click outside) saves nothing either.
        openPanel();
        item(QStringLiteral("field:engine.command"))->forceActiveFocus();
        type(QStringLiteral("oops"));
        QMetaObject::invokeMethod(m_panel, "close");
        pump();
        QCOMPARE(fileText(), before);
        openPanel();
        QCOMPARE(item(QStringLiteral("field:engine.command"))->property("text").toString(), AppConfig::load(m_cfg).command);
        QMetaObject::invokeMethod(m_panel, "close");
    }

    // L8: the timeout field can be emptied (default again); 090 is written as 90.
    void timeoutFieldEmptiesAndNormalises() {
        openPanel();
        QQuickItem *field = item(QStringLiteral("field:engine.timeout"));
        field->forceActiveFocus();
        type(QStringLiteral("090"));
        key(Qt::Key_Return);
        QVERIFY2(fileText().contains("timeout = 90\n"), qPrintable(fileText()));
        key(Qt::Key_A, Qt::ControlModifier);
        key(Qt::Key_Backspace);
        key(Qt::Key_Return);
        QVERIFY2(!fileText().contains("timeout"), qPrintable(fileText()));
        // A rejected value goes back to the stored one; the error stays.
        type(QStringLiteral("5"));
        key(Qt::Key_Return);
        QCOMPARE(field->property("text").toString(), QString());
        QVERIFY(!m_panel->property("problem").toString().isEmpty());
        QMetaObject::invokeMethod(m_panel, "close");
    }

    // L10: a running Test can be cancelled, and closing the panel cancels it.
    void testCanBeCancelled() {
        openPanel();
        QFile::remove(m_dir.filePath("slow-finished"));
        click(item(QStringLiteral("test:command")));
        QCOMPARE(item(QStringLiteral("test:command"))->property("text").toString(), QStringLiteral("Stop"));
        click(item(QStringLiteral("test:command")));
        QCOMPARE(item(QStringLiteral("test:command"))->property("text").toString(), QStringLiteral("Test"));
        click(item(QStringLiteral("test:command")));
        QMetaObject::invokeMethod(m_panel, "close");
        pump(2500);
        QVERIFY2(!QFile::exists(m_dir.filePath("slow-finished")), "the engine kept running");
    }

    // A narrow window (a tiled one), like a wide fallback font, must not push
    // the panel's content past its right edge, where the Test buttons would be
    // cut off and could not be clicked.
    void panelFitsANarrowWindow() {
        const QSize before = m_window->size();
        m_window->resize(560, 800);
        pump();
        QQuickItem *flick = item(QStringLiteral("settingsFlick"));
        for (const char *section : {"engine", "dates", "projects"}) {
            openPanel(section);
            const qreal right = flick->mapToScene({flick->width(), 0}).x();
            // The first visible item that reaches past the panel's right edge.
            std::function<QQuickItem *(QQuickItem *)> overflowing = [&](QQuickItem *i) -> QQuickItem * {
                if (!i->isVisible() || i->width() <= 0)
                    return nullptr;
                if (i->mapToScene({i->width(), 0}).x() > right + 0.5)
                    return i;
                for (QQuickItem *c : i->childItems())
                    if (QQuickItem *found = overflowing(c))
                        return found;
                return nullptr;
            };
            QQuickItem *wide = overflowing(flick->childItems().first());
            QVERIFY2(!wide, wide ? qPrintable(QStringLiteral("%1: %2 \"%3\" ends at %4, the panel at %5")
                                                  .arg(QString::fromLatin1(section),
                                                       QString::fromLatin1(wide->metaObject()->className()),
                                                       wide->property("text").toString())
                                                  .arg(wide->mapToScene({wide->width(), 0}).x())
                                                  .arg(right))
                                 : "");
        }
        openPanel();
        QSignalSpy spy(m_actions.get(), &Actions::engineTested);
        click(item(QStringLiteral("test:claude")));
        QTRY_COMPARE_WITH_TIMEOUT(spy.size(), 1, 3000);
        QMetaObject::invokeMethod(m_panel, "close");
        m_window->resize(before);
        pump();
    }

    // L11: the panel opens at the top.
    void opensScrolledToTheTop() {
        openPanel();
        QQuickItem *flick = item(QStringLiteral("settingsFlick"));
        flick->setProperty("contentY", 200);
        QMetaObject::invokeMethod(m_panel, "close");
        openPanel();
        QCOMPARE(flick->property("contentY").toReal(), 0.0);
        QMetaObject::invokeMethod(m_panel, "close");
    }

    // L1, L11, L15: odd project names show as text, get their colour, and long ones fit.
    void projectNamesAreText() {
        writeConfig(QByteArrayLiteral("[projects]\nconstructor = \"green\"\n\"<b>Bold</b>\" = \"blue\"\n"));
        openPanel("projects");
        QQuickItem *odd = item(QStringLiteral("tag:constructor"));
        QVERIFY(odd);
        QCOMPARE(odd->property("tint").value<QColor>(), QColor(m_theme->paletteColor(QStringLiteral("green"))));
        QQuickItem *bold = item(QStringLiteral("tag:<b>Bold</b>"));
        QVERIFY(bold);
        QQuickItem *label = find(bold, QStringLiteral("tagLabel"));
        QCOMPARE(label->property("textFormat").toInt(), 0); // Text.PlainText
        QQuickItem *longTag = item(QStringLiteral("tag:A project with a rather long name that will not fit"));
        QQuickItem *firstSwatch = item(QStringLiteral("swatch:A project with a rather long name that will not fit:"));
        QVERIFY(longTag && firstSwatch);
        QVERIFY(longTag->mapToScene({longTag->width(), 0}).x() <= firstSwatch->mapToScene({0, 0}).x());

        // N5: the tag's right border is drawn: its last column looks like its
        // first, not like the panel behind it.
        pump(100);
        const QImage shot = m_window->grabWindow();
        const qreal dpr = shot.devicePixelRatio();
        for (const QString &name : {QStringLiteral("Blog"), QStringLiteral("constructor")}) {
            QQuickItem *tag = item(QStringLiteral("tag:") + name);
            const QPointF left = tag->mapToScene({0, tag->height() / 2});
            const QPointF right = tag->mapToScene({tag->width(), tag->height() / 2});
            const int y = int(left.y() * dpr);
            const QColor first = shot.pixelColor(int(std::floor(left.x() * dpr)), y);
            const QColor last = shot.pixelColor(int(std::ceil(right.x() * dpr)) - 1, y);
            QVERIFY2(qAbs(first.red() - last.red()) + qAbs(first.green() - last.green()) + qAbs(first.blue() - last.blue()) < 24,
                     qPrintable(QStringLiteral("%1: left %2, right %3, x %4").arg(name, first.name(), last.name()).arg(right.x())));
        }
        QMetaObject::invokeMethod(m_panel, "close");
    }

    // Text from the user, an agent or a model is drawn as written: "<b>x</b>"
    // is eight characters, not a bold x, so an <img src=http://...> is never
    // fetched either. In a task row, the toast and the proposal.
    void titlesAreShownAsText() {
        QObject *root = m_engine->rootObjects().first();
        root->setProperty("currentView", 0);
        const QString markup = QStringLiteral("<b>x</b>");
        Task t;
        t.title = markup;
        t.start = QDateTime(QDate::currentDate(), QTime(11, 0));
        t.startHasTime = true;
        const ActionResult created = m_actions->create(t, QStringLiteral("cli"));
        QVERIFY(created.ok);
        pump(200);
        QVERIFY(drawnAsWritten(textItem(m_window->contentItem(), markup)));

        root->setProperty("selectedId", created.payload.value("task").toObject().value("id").toString());
        key(Qt::Key_D);
        QVERIFY(drawnAsWritten(textItem(m_window->contentItem(), QStringLiteral("Deleted “%1” · Ctrl+Z brings it back").arg(markup))));

        QQuickItem *proposal = findType(m_window->contentItem(), "ProposalView");
        QVERIFY(proposal);
        const QVariantMap answer{{QStringLiteral("tasks"), QVariantList{QVariantMap{{QStringLiteral("title"), markup}}}},
                                 {QStringLiteral("unresolved"), QVariantList{markup}}};
        QMetaObject::invokeMethod(proposal, "openSingle", Q_ARG(QVariant, markup), Q_ARG(QVariant, answer),
                                  Q_ARG(QVariant, QString()));
        pump(200);
        QVERIFY(drawnAsWritten(textItem(m_window->contentItem(), QStringLiteral("Not understood: %1").arg(markup))));
        QMetaObject::invokeMethod(proposal, "close");
        pump();
    }

    // N5: Esc after switching section restores the hidden field and closes in one go.
    void escapeAfterASectionSwitchCloses() {
        openPanel("engine");
        QQuickItem *field = item(QStringLiteral("field:engine.vibe.model"));
        field->forceActiveFocus();
        type(QStringLiteral("half"));
        QTest::keyClick(m_window, Qt::Key_2, Qt::AltModifier);
        pump();
        QCOMPARE(m_panel->property("section").toString(), QStringLiteral("dates"));
        key(Qt::Key_Escape);
        QVERIFY(!m_panel->property("visible").toBool());
        QVERIFY(!fileText().contains("half"));
        QCOMPARE(field->property("text").toString(), QString());
    }

    // L3: the hour axes of the week calendar and the timeline follow the 12-hour clock.
    void hourAxesFollowTheClock() {
        writeConfig(QByteArrayLiteral("[dates]\nclock = \"12h\"\n"));
        QObject *root = m_engine->rootObjects().first();
        root->setProperty("calendarMode", "week");
        root->setProperty("currentView", 1);
        pump(300);
        QVERIFY(hasText(m_window->contentItem(), QStringLiteral("1 PM")));
        QVERIFY(!hasText(m_window->contentItem(), QStringLiteral("13:00")));
        root->setProperty("currentView", 3);
        pump(300);
        key(Qt::Key_Plus); // zoom in to one day: the hour ticks show
        key(Qt::Key_Plus);
        static const QRegularExpression twelve(QStringLiteral("^\\d{1,2} [AP]M$"));
        static const QRegularExpression twentyFour(QStringLiteral("^\\d{2}$"));
        QVERIFY(hasText(m_window->contentItem(), twelve));
        QVERIFY(!hasText(m_window->contentItem(), twentyFour));
        writeConfig(QByteArrayLiteral(""));
        pump(200);
        QVERIFY(hasText(m_window->contentItem(), twentyFour));
        root->setProperty("currentView", 0);
    }

    // Dropping a task in the week grid on a time that does not exist (the
    // spring daylight saving gap) is refused with the message `move` gives,
    // instead of storing the hour after. A time beside the gap still moves.
    void weekDropIntoTheDaylightSavingGapIsRefused() {
        const QDate gapDay(2027, 3, 28); // 02:00-03:00 does not exist
        QVERIFY2(QDateTime(gapDay, QTime(2, 30)).time() != QTime(2, 30), "no Europe/Copenhagen zone data");
        QObject *root = m_engine->rootObjects().first();
        QQuickItem *calendar = findType(m_window->contentItem(), "PlanCalendar");
        QVERIFY(calendar);
        Task t;
        t.title = QStringLiteral("Night shift");
        t.start = QDateTime(gapDay, QTime(1, 0));
        t.startHasTime = true;
        t.durationMinutes = 30;
        const QString id = m_actions->create(t, QStringLiteral("cli")).payload.value("task").toObject().value("id").toString();
        root->setProperty("calendarMode", "week");
        root->setProperty("currentView", 1);
        calendar->setProperty("anchorDate", QDateTime(gapDay, QTime(0, 0)));
        pump(300);
        const auto start = [&] { return m_actions->show(id).payload.value("task").toObject().value("start").toString(); };
        // Drags the task's block from 01:00 by `hours`, measured in the grid,
        // which the drop reads; a rebuilt block is found afresh each time.
        const auto dragDown = [&](qreal hours) {
            QPointer<QQuickItem> chip;
            QTRY_VERIFY_WITH_TIMEOUT((chip = textItem(m_window->contentItem(), QStringLiteral("Night shift"))), 3000);
            QQuickItem *flick = chip;
            while (flick && !flick->inherits("QQuickFlickable"))
                flick = flick->parentItem();
            QVERIFY(flick);
            flick->setProperty("contentY", 0); // 01:00 in view
            QTRY_VERIFY_WITH_TIMEOUT((chip = textItem(m_window->contentItem(), QStringLiteral("Night shift")))
                                         && chip->width() > 0 && chip->mapToScene(QPointF(0, 0)).y() > 0, 3000);
            QQuickItem *grid = flick->property("contentItem").value<QQuickItem *>()->childItems().value(0);
            QVERIFY(grid);
            const qreal hourHeight = calendar->property("hourHeight").toReal();
            const QPointF inGrid = chip->mapToItem(grid, QPointF(4, 4));
            QCOMPARE(qFloor(inGrid.y() / hourHeight), 1); // the block starts at 01:00
            const QPoint from = grid->mapToScene(inGrid).toPoint();
            const QPoint to = grid->mapToScene(inGrid + QPointF(0, hours * hourHeight)).toPoint();
            QTest::mousePress(m_window, Qt::LeftButton, {}, from);
            for (int step = 1; step <= 8; ++step) {
                QTest::mouseMove(m_window, from + (to - from) * step / 8);
                pump(20);
            }
            QTest::mouseRelease(m_window, Qt::LeftButton, {}, to);
            pump(300);
        };
        dragDown(1.5); // 01:00 -> 02:30
        QCOMPARE(start(), QStringLiteral("2027-03-28T01:00"));
        QVERIFY2(hasText(m_window->contentItem(),
                         QRegularExpression(QStringLiteral("^02:30 does not exist on 2027-03-28 \\(daylight saving time\\)"))),
                 "no error for the drop into the gap");
        dragDown(2); // 01:00 -> 03:00
        QCOMPARE(start(), QStringLiteral("2027-03-28T03:00"));

        QVERIFY(m_actions->remove(id, QStringLiteral("cli")).ok);
        calendar->setProperty("anchorDate", QDateTime(QDate::currentDate(), QTime(0, 0)));
        root->setProperty("currentView", 0);
        pump(100);
    }

    // The open tasks without a date wait above the week: dragged onto a time
    // (refused in the daylight saving gap, as every drop is) or a day, or
    // picked with j/k and put on the week shown with Shift+arrows, they are
    // scheduled, and Ctrl+Z makes them undated again. u hides them, and j/k
    // skip them then. Many of them scroll in two rows; none take no room.
    void undatedTasksAreScheduledFromTheWeek() {
        const QByteArray oldTz = qgetenv("TZ");
        qputenv("TZ", "Europe/Copenhagen");
        tzset();
        const QDate gapDay(2027, 3, 28); // a Sunday; 02:00-03:00 does not exist
        const QDate monday = gapDay.addDays(-6);
        QObject *root = m_engine->rootObjects().first();
        QQuickItem *calendar = findType(m_window->contentItem(), "PlanCalendar");
        QVERIFY(calendar);
        Task t;
        t.title = QStringLiteral("Sort the photo archive");
        const QString id = m_actions->create(t, QStringLiteral("cli")).payload.value("task").toObject().value("id").toString();
        root->setProperty("calendarMode", "week");
        root->setProperty("currentView", 1);
        calendar->setProperty("anchorDate", QDateTime(gapDay, QTime(0, 0)));
        pump(300);
        const auto start = [&] { return m_actions->show(id).payload.value("task").toObject().value("start").toString(); };
        QQuickItem *grid = item(QStringLiteral("weekGrid"));
        QQuickItem *strip = item(QStringLiteral("undatedFlick"));
        QVERIFY(grid && strip);
        QQuickItem *gridFlick = grid->parentItem()->parentItem();
        QVERIFY(gridFlick && gridFlick->inherits("QQuickFlickable"));
        // Drags the task's chip in the strip to the middle of `target`, or
        // to a point in the grid, with the grid scrolled to the top.
        const auto dragTo = [&](QQuickItem *target, const QPointF &inGrid) {
            QPointer<QQuickItem> chip;
            QTRY_VERIFY_WITH_TIMEOUT((chip = textItem(strip, t.title)) && chip->width() > 0, 3000);
            gridFlick->setProperty("contentY", 0);
            pump(50);
            const QPoint from = chip->mapToScene(QPointF(4, 4)).toPoint();
            const QPoint to = target ? target->mapToScene(QPointF(target->width() / 2, target->height() / 2)).toPoint()
                                     : grid->mapToScene(inGrid + QPointF(0, 4)).toPoint();
            QTest::mousePress(m_window, Qt::LeftButton, {}, from);
            for (int step = 1; step <= 8; ++step) {
                QTest::mouseMove(m_window, from + (to - from) * step / 8);
                pump(20);
            }
            QTest::mouseRelease(m_window, Qt::LeftButton, {}, to);
            pump(300);
        };
        const qreal gutter = calendar->property("gutter").toReal();
        const qreal weekCol = calendar->property("weekCol").toReal();
        const qreal hourHeight = calendar->property("hourHeight").toReal();
        const auto at = [&](int day, int minutes) {
            return QPointF(gutter + (day + 0.5) * weekCol, minutes / 60.0 * hourHeight);
        };

        dragTo(nullptr, at(6, 150)); // Sunday 02:30
        QCOMPARE(start(), QString());
        QVERIFY2(hasText(m_window->contentItem(),
                         QRegularExpression(QStringLiteral("^02:30 does not exist on 2027-03-28 \\(daylight saving time\\)"))),
                 "no error for the drop into the gap");
        dragTo(nullptr, at(2, 9 * 60)); // Wednesday 09:00
        QCOMPARE(start(), QStringLiteral("2027-03-24T09:00"));
        QVERIFY(!textItem(strip, t.title));
        key(Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(start(), QString());
        // Onto a day's header: the day, without a time.
        QQuickItem *tuesday = item(QStringLiteral("weekLoad:2027-03-23"));
        QVERIFY(tuesday);
        dragTo(tuesday, {});
        QCOMPARE(start(), QStringLiteral("2027-03-23"));
        key(Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(start(), QString());

        // From the keyboard: j reaches it in the strip, Shift+→ puts it on
        // the week's first day (today is not in it), Shift+↓ at 09:00.
        const auto selectIt = [&] {
            root->setProperty("selectedId", QString());
            for (int i = 0; i < 30 && root->property("selectedId").toString() != id; ++i)
                key(Qt::Key_J);
            return root->property("selectedId").toString() == id;
        };
        QVERIFY(selectIt());
        key(Qt::Key_Right, Qt::ShiftModifier);
        QCOMPARE(start(), monday.toString(Qt::ISODate));
        key(Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(start(), QString());
        QVERIFY(selectIt());
        key(Qt::Key_Down, Qt::ShiftModifier);
        QCOMPARE(start(), monday.toString(Qt::ISODate) + QStringLiteral("T09:00"));
        key(Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(start(), QString());

        // u hides the strip, and j/k no longer stop on it.
        key(Qt::Key_U);
        QVERIFY(!strip->isVisible());
        QVERIFY(!selectIt());
        key(Qt::Key_U);
        QVERIFY(strip->isVisible());

        // Many: two rows that scroll, and the week keeps its room.
        QStringList many;
        for (int i = 0; i < 40; ++i) {
            Task more;
            more.title = QStringLiteral("Undated task %1").arg(i + 1);
            many << m_actions->create(more, QStringLiteral("cli")).payload.value("task").toObject().value("id").toString();
        }
        pump(200);
        const qreal chipHeight = calendar->property("stripChipHeight").toReal();
        QVERIFY2(strip->height() <= 2 * chipHeight + 4 + 0.5, qPrintable(QString::number(strip->height())));
        QVERIFY(strip->property("contentHeight").toReal() > strip->height());
        QVERIFY2(gridFlick->height() >= 8 * hourHeight, qPrintable(QString::number(gridFlick->height())));
        // None: no strip at all.
        for (const QString &other : std::as_const(many))
            QVERIFY(m_actions->remove(other, QStringLiteral("cli")).ok);
        QVERIFY(m_actions->remove(id, QStringLiteral("cli")).ok);
        pump(200);
        QVERIFY(!item(QStringLiteral("undatedStrip"))->isVisible());

        calendar->setProperty("anchorDate", QDateTime(QDate::currentDate(), QTime(0, 0)));
        root->setProperty("currentView", 0);
        if (oldTz.isNull())
            qunsetenv("TZ");
        else
            qputenv("TZ", oldTz);
        tzset();
        pump(100);
    }

    // The week opens at 07:00 with that hour's label whole, not cut by the
    // top of the grid, also at a larger text size.
    void weekShowsTheFirstHourLabelWhole() {
        QObject *root = m_engine->rootObjects().first();
        root->setProperty("calendarMode", "month");
        root->setProperty("currentView", 1);
        pump(100);
        root->setProperty("calendarMode", "week");
        pump(300);
        const QString seven = QLocale().toString(QTime(7, 0), QStringLiteral("HH:mm"));
        QQuickItem *label = textItem(m_window->contentItem(), seven);
        QVERIFY(label);
        QQuickItem *grid = label->parentItem();
        while (grid && !grid->clip())
            grid = grid->parentItem();
        QVERIFY(grid);
        const QRectF r = label->mapRectToItem(grid, QRectF(0, 0, label->width(), label->height()));
        QVERIFY2(r.top() >= 0 && r.bottom() <= grid->height(), qPrintable(QStringLiteral("07:00 from %1 to %2").arg(r.top()).arg(r.bottom())));
        root->setProperty("currentView", 0);
        pump(100);
    }

    // A task's time stays whole in its row, also after the text size grows
    // under a row that is already laid out.
    void taskTimesStayWhole() {
        QObject *root = m_engine->rootObjects().first();
        root->setProperty("currentView", 0);
        Task t;
        t.title = QStringLiteral("Timed");
        t.start = QDateTime(QDate::currentDate(), QTime(9, 0));
        t.startHasTime = true;
        t.durationMinutes = 90;
        const ActionResult created = m_actions->create(t, QStringLiteral("cli"));
        QVERIFY(created.ok);
        pump(200);
        const QRegularExpression time(QStringLiteral("^09:00.10:30$"));
        const auto timeText = [&] {
            QQuickItem *found = nullptr;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *i) {
                if (i->isVisible() && i->inherits("QQuickText") && time.match(i->property("text").toString()).hasMatch())
                    found = i;
                for (QQuickItem *c : i->childItems())
                    walk(c);
            };
            walk(m_window->contentItem());
            return found;
        };
        QVERIFY(timeText());
        QVERIFY(!timeText()->property("truncated").toBool());

        const QString shell = m_dir.filePath(QStringLiteral("omarchy/shell.toml"));
        QFile f(shell);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("[font]\nbase-size = 18\n");
        f.close();
        QTRY_VERIFY_WITH_TIMEOUT(m_theme->textScale() > 1.0, 3000);
        pump(200);
        const bool truncated = timeText()->property("truncated").toBool();
        QVERIFY(QFile::remove(shell));
        QTRY_COMPARE_WITH_TIMEOUT(m_theme->textScale(), 1.0, 3000);
        QVERIFY(m_actions->remove(created.payload.value("task").toObject().value("id").toString(), QStringLiteral("cli")).ok);
        pump();
        QVERIFY2(!truncated, "the time in the row is cut off after the text grew");
    }

    // Dates and translated words re-render when the language or the first day
    // of the week changes while the window is open.
    void datesFollowLiveChanges() {
        QObject *root = m_engine->rootObjects().first();
        root->setProperty("currentView", 0);
        pump(200);
        const QDate today = QDate::currentDate();
        const QString english = QLocale(QLocale::English).toString(today, QStringLiteral("dddd d MMMM"));
        QString danish = QLocale(QLocale::Danish).toString(today, QStringLiteral("dddd d. MMMM"));
        danish[0] = danish[0].toUpper();
        static const QRegularExpression todayEnglish(QStringLiteral("^Today$"));
        static const QRegularExpression todayDanish(QStringLiteral("^I dag$"));
        QVERIFY(hasText(m_window->contentItem(), english));
        QVERIFY(hasText(m_window->contentItem(), todayEnglish));

        writeConfig(QByteArrayLiteral("language = \"da\"\n"));
        pump(200);
        QCOMPARE(m_language->language(), QStringLiteral("da"));
        QVERIFY2(hasText(m_window->contentItem(), danish), qPrintable(danish));
        QVERIFY(hasText(m_window->contentItem(), todayDanish));
        QVERIFY(!hasText(m_window->contentItem(), english));

        // The week title starts on the configured day: "Week 48 · 22–28 …" from a Sunday.
        root->setProperty("calendarMode", "week");
        root->setProperty("currentView", 1);
        writeConfig(QByteArrayLiteral("[dates]\nweek_start = \"sunday\"\n"));
        pump(200);
        const QDate sunday = today.addDays(-(today.dayOfWeek() % 7));
        QVERIFY2(hasText(m_window->contentItem(), QRegularExpression(QStringLiteral("^Week \\d+ · %1\\D").arg(sunday.day()))),
                 qPrintable(sunday.toString()));
        writeConfig(QByteArrayLiteral(""));
        pump(200);
        const QDate monday = today.addDays(1 - today.dayOfWeek());
        QVERIFY2(hasText(m_window->contentItem(), QRegularExpression(QStringLiteral("^Week \\d+ · %1\\D").arg(monday.day()))),
                 qPrintable(monday.toString()));
        root->setProperty("currentView", 0);
        pump(200);
        QVERIFY(hasText(m_window->contentItem(), english));
    }

    // A language with no catalog needs no code for its dates: its own day
    // and month names, in the English patterns.
    void datesNeedNoCodeForANewLanguage() {
        QObject *root = m_engine->rootObjects().first();
        const QDate today = QDate::currentDate();
        const QLocale german(QLocale::German);
        writeConfig(QByteArrayLiteral("language = \"de\"\n"));
        root->setProperty("currentView", 0);
        pump(200);
        QVERIFY2(hasText(m_window->contentItem(), german.toString(today, QStringLiteral("dddd d MMMM"))),
                 qPrintable(german.toString(today, QStringLiteral("dddd d MMMM"))));
        root->setProperty("calendarMode", "week");
        root->setProperty("currentView", 1);
        pump(200);
        const QDate monday = today.addDays(1 - today.dayOfWeek());
        const QDate sunday = monday.addDays(6);
        const QString range = monday.month() == sunday.month()
            ? QStringLiteral("%1–%2").arg(monday.day()).arg(german.toString(sunday, QStringLiteral("d MMMM yyyy")))
            : german.toString(monday, QStringLiteral("d MMM")) + QStringLiteral(" – ") + german.toString(sunday, QStringLiteral("d MMM yyyy"));
        QVERIFY2(hasText(m_window->contentItem(), QRegularExpression(QStringLiteral("^Week \\d+ · ") + QRegularExpression::escape(range) + '$')),
                 qPrintable(range));
        writeConfig(QByteArrayLiteral(""));
        root->setProperty("currentView", 0);
        pump(200);
    }

    // The timeline keeps every title readable: for generated plans of 1, 10
    // and 40 tasks, at each zoom (stepped with the keys), no bar, mark or
    // title overlaps another task's, a title is inside its bar exactly when
    // it fits, never on its own bar or mark, never cut off by the view, and
    // shortened only when the layout says so.
    void timelineKeepsTitlesReadable() {
        QObject *root = m_engine->rootObjects().first();
        root->setProperty("currentView", 3);
        QQuickItem *gantt = findType(m_window->contentItem(), "GanttView");
        QVERIFY(gantt);
        QMetaObject::invokeMethod(gantt, "goToday");
        const QDate monday = QDate::currentDate().addDays(1 - QDate::currentDate().dayOfWeek());
        static const QStringList titles = {
            QStringLiteral("Write the long feature article about the city budget"), QStringLiteral("Pay the invoice"),
            QStringLiteral("Record video"), QStringLiteral("Plan the workshop"), QStringLiteral("Call Client A about the draft"),
            QStringLiteral("Edit the podcast episode with the new intro"), QStringLiteral("Read the contract"),
            QStringLiteral("Team lunch"), QStringLiteral("Conference trip"), QStringLiteral("Tidy the desk")};
        for (const int count : {1, 10, 40}) {
            QStringList ids;
            QRandomGenerator rng{quint32(count)};
            for (int i = 0; i < count; ++i) {
                Task t;
                t.title = titles[i % titles.size()];
                t.project = i % 3 ? QStringLiteral("Blog") : QString();
                t.priority = 1 + i % 3;
                const QDate day = monday.addDays(rng.bounded(14));
                switch (i % 6) {
                case 0: // a span to a later deadline
                    t.start = QDateTime(day, QTime(0, 0));
                    t.deadline = QDateTime(day.addDays(1 + rng.bounded(4)), QTime(0, 0));
                    break;
                case 1: // only a deadline
                    t.deadline = QDateTime(day, QTime(0, 0));
                    break;
                case 2: // whole days
                    t.start = QDateTime(day, QTime(0, 0));
                    t.durationMinutes = rng.bounded(2) ? 2 * 24 * 60 : 0;
                    break;
                case 3: // a duration and a later deadline: a mark
                    t.start = QDateTime(day, QTime(8 + rng.bounded(8), 0));
                    t.startHasTime = true;
                    t.durationMinutes = 60;
                    t.deadline = QDateTime(day.addDays(2), QTime(0, 0));
                    break;
                default: // short, timed; some done
                    t.start = QDateTime(day, QTime(8 + rng.bounded(9), 15 * rng.bounded(4)));
                    t.startHasTime = true;
                    t.durationMinutes = 15 + 15 * rng.bounded(8);
                    t.status = rng.bounded(3) ? Task::Status::Todo : Task::Status::Done;
                }
                const ActionResult r = m_actions->create(t, QStringLiteral("cli"));
                QVERIFY2(r.ok, qPrintable(r.error));
                ids << r.payload["task"].toObject()["id"].toString();
            }
            pump(200);
            gantt->setProperty("zoomIndex", 3);
            for (int zoom = 3; zoom >= 0; --zoom) {
                if (zoom < 3)
                    key(Qt::Key_Plus);
                pump(150);
                QCOMPARE(gantt->property("zoomIndex").toInt(), zoom);
                verifyTimelineLayout(QStringLiteral("%1 tasks, zoom %2").arg(count).arg(zoom));
                if (QTest::currentTestFailed())
                    return;
            }
            for (const QString &id : std::as_const(ids))
                QVERIFY(m_actions->remove(id, QStringLiteral("cli")).ok);
            pump(100);
        }
        gantt->setProperty("zoomIndex", 2);
        root->setProperty("currentView", 0);
    }

    // Dragging a bar moves the task (a span to its deadline takes the
    // deadline along); dragging its right edge changes the duration, or the
    // deadline it runs to.
    void timelineDragsMoveAndResize() {
        QObject *root = m_engine->rootObjects().first();
        root->setProperty("currentView", 3);
        QQuickItem *gantt = findType(m_window->contentItem(), "GanttView");
        QVERIFY(gantt);
        // Day 3 of the week: room to move a day either way.
        const QDate monday = QDate::currentDate().addDays(1 - QDate::currentDate().dayOfWeek());
        gantt->setProperty("anchorDate", QDateTime(monday, QTime(0, 0)));
        gantt->setProperty("zoomIndex", 2);
        Task timed;
        timed.title = QStringLiteral("Drag the timed task");
        timed.start = QDateTime(monday.addDays(2), QTime(10, 0));
        timed.startHasTime = true;
        timed.durationMinutes = 60;
        Task span;
        span.title = QStringLiteral("Drag the span");
        span.start = QDateTime(monday.addDays(1), QTime(0, 0));
        span.deadline = QDateTime(monday.addDays(3), QTime(0, 0));
        const QString timedId = m_actions->create(timed, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();
        const QString spanId = m_actions->create(span, QStringLiteral("cli")).payload["task"].toObject()["id"].toString();
        pump(300);
        const qreal dayWidth = gantt->property("dayWidth").toReal();
        QVERIFY(dayWidth > 50);
        auto task = [&](const QString &id) { return m_actions->show(id).payload["task"].toObject(); };
        auto drag = [&](QQuickItem *handle, qreal dx) {
            QVERIFY(handle && handle->isVisible());
            const QPoint from = handle->mapToScene(QPointF(handle->width() / 2, handle->height() / 2)).toPoint();
            QTest::mousePress(m_window, Qt::LeftButton, {}, from);
            for (int step = 1; step <= 8; ++step) {
                QTest::mouseMove(m_window, from + QPoint(qRound(dx * step / 8), 0));
                pump(20);
            }
            QTest::mouseRelease(m_window, Qt::LeftButton, {}, from + QPoint(qRound(dx), 0));
            pump(200);
        };

        // Move the timed task a day on: same time, next day.
        drag(timelinePart(QStringLiteral("Drag the timed task"), "timelineGrip"), dayWidth);
        QCOMPARE(task(timedId)["start"].toString(), QDateTime(monday.addDays(3), QTime(10, 0)).toString("yyyy-MM-ddTHH:mm"));
        QCOMPARE(task(timedId)["duration_minutes"].toInt(), 60);
        // Stretch it by about two hours of the day's twelve.
        drag(timelinePart(QStringLiteral("Drag the timed task"), "timelineResize"), dayWidth / 6);
        QVERIFY2(task(timedId)["duration_minutes"].toInt() >= 150 && task(timedId)["duration_minutes"].toInt() <= 210,
                 qPrintable(QString::number(task(timedId)["duration_minutes"].toInt())));
        QCOMPARE(task(timedId)["start"].toString(), QDateTime(monday.addDays(3), QTime(10, 0)).toString("yyyy-MM-ddTHH:mm"));

        // The span moves back a day and its deadline with it.
        drag(timelinePart(QStringLiteral("Drag the span"), "timelineGrip"), -dayWidth);
        QCOMPARE(task(spanId)["start"].toString(), monday.toString(Qt::ISODate));
        QCOMPARE(task(spanId)["deadline"].toString(), monday.addDays(2).toString(Qt::ISODate));
        // Its right edge, a day on: a new deadline, still no duration.
        drag(timelinePart(QStringLiteral("Drag the span"), "timelineResize"), dayWidth);
        QCOMPARE(task(spanId)["deadline"].toString(), monday.addDays(3).toString(Qt::ISODate));
        QCOMPARE(task(spanId)["duration_minutes"].toInt(), 0);

        QVERIFY(m_actions->remove(timedId, QStringLiteral("cli")).ok);
        QVERIFY(m_actions->remove(spanId, QStringLiteral("cli")).ok);
        root->setProperty("currentView", 0);
        pump(100);
    }

    // The week calendar's and the timeline's day headers show the day's
    // planned work, following tasks added and finished, whole at a large
    // text size.
    void dayHeadersShowThePlannedHours() {
        QObject *root = m_engine->rootObjects().first();
        QQuickItem *calendar = findType(m_window->contentItem(), "PlanCalendar");
        QQuickItem *gantt = findType(m_window->contentItem(), "GanttView");
        QVERIFY(calendar && gantt);
        // Next week's Monday: no other test's tasks.
        const QDate monday = QDate::currentDate().addDays(8 - QDate::currentDate().dayOfWeek());
        const QString day = monday.toString(Qt::ISODate);
        root->setProperty("calendarMode", "week");
        root->setProperty("currentView", 1);
        calendar->setProperty("anchorDate", QDateTime(monday, QTime(0, 0)));
        gantt->setProperty("anchorDate", QDateTime(monday, QTime(0, 0)));
        gantt->setProperty("zoomIndex", 2);
        pump(200);
        // In full, as the header says it where there is room and on hover.
        const auto shown = [&](const QString &view) {
            QQuickItem *load = item(view + QLatin1Char(':') + day);
            return load ? load->property("fullText").toString() : QStringLiteral("<none>");
        };
        QCOMPARE(shown(QStringLiteral("weekLoad")), QString());

        const auto create = [&](const QString &title, QTime at, int minutes) {
            Task t;
            t.title = title;
            t.start = QDateTime(monday, at);
            t.startHasTime = true;
            t.durationMinutes = minutes;
            return m_actions->create(t, QStringLiteral("cli")).payload.value("task").toObject().value("id").toString();
        };
        const QString workshop = create(QStringLiteral("Plan the workshop"), QTime(9, 0), 90);
        pump();
        QCOMPARE(shown(QStringLiteral("weekLoad")), QStringLiteral("1 h 30 min"));
        const QString call = create(QStringLiteral("Call Client A"), QTime(11, 0), 0);
        const QString newsletter = create(QStringLiteral("Write newsletter"), QTime(13, 0), 45);
        pump();
        QCOMPARE(shown(QStringLiteral("weekLoad")), QStringLiteral("2 h 15 min +1 without duration"));
        QVERIFY(m_actions->setDone(workshop, true, QStringLiteral("cli")).ok);
        pump();
        QCOMPARE(shown(QStringLiteral("weekLoad")), QStringLiteral("45 min +1 without duration"));

        root->setProperty("currentView", 3);
        pump(200);
        QCOMPARE(shown(QStringLiteral("timelineLoad")), QStringLiteral("45 min +1 without duration"));

        // Larger text: the header says less rather than cutting it off.
        const QString shell = m_dir.filePath(QStringLiteral("omarchy/shell.toml"));
        QFile f(shell);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write("[font]\nbase-size = 18\n");
        f.close();
        QTRY_VERIFY_WITH_TIMEOUT(m_theme->textScale() > 1.0, 3000);
        gantt->setProperty("zoomIndex", 3);
        pump(200);
        QList<QQuickItem *> cut;
        for (const QString &view : {QStringLiteral("timelineLoad"), QStringLiteral("weekLoad")}) {
            root->setProperty("currentView", view == QLatin1String("weekLoad") ? 1 : 3);
            pump(200);
            QQuickItem *load = item(view + QLatin1Char(':') + day);
            QVERIFY(load && !load->property("text").toString().isEmpty());
            if (load->property("truncated").toBool())
                cut << load;
        }
        QVERIFY(QFile::remove(shell));
        QTRY_COMPARE_WITH_TIMEOUT(m_theme->textScale(), 1.0, 3000);
        for (const QString &id : {workshop, call, newsletter})
            QVERIFY(m_actions->remove(id, QStringLiteral("cli")).ok);
        gantt->setProperty("zoomIndex", 2);
        calendar->setProperty("anchorDate", QDateTime(QDate::currentDate(), QTime(0, 0)));
        gantt->setProperty("anchorDate", QDateTime(QDate::currentDate(), QTime(0, 0)));
        root->setProperty("currentView", 0);
        pump(100);
        QVERIFY2(cut.isEmpty(), "a day's planned hours are cut off at a large text size");
    }

    // A plan.json that cannot be written shows in the window's error banner,
    // and goes once a write succeeds again.
    void snapshotErrorShowsInTheWindow() {
        const QString blocker = m_dir.filePath(QStringLiteral("blocked"));
        QFile file(blocker); // a file where the snapshot's folder should be
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.close();
        // Lives as long as the engine that binds to it.
        auto *snapshotter = new Snapshotter(m_store.get(), blocker + QStringLiteral("/plan.json"), m_engine.get());
        m_engine->rootContext()->setContextProperty(QStringLiteral("snapshotter"), snapshotter);
        snapshotter->write();
        pump();
        static const QRegularExpression banner(QStringLiteral("^The read-only edition is not updated: .*blocked"));
        QVERIFY(hasText(m_window->contentItem(), banner));
        QVERIFY(QFile::remove(blocker));
        snapshotter->write();
        pump();
        QVERIFY(!hasText(m_window->contentItem(), banner));
    }

    // q and the window manager's close ask while the window holds work no
    // file has: here a draft kept in the input. Keeping it is the default.
    void quitAsksWhileWorkIsUnsaved() {
        QObject *root = m_engine->rootObjects().first();
        QQuickItem *confirm = findType(m_window->contentItem(), "ConfirmOverlay");
        QVERIFY(confirm);
        key(Qt::Key_N);
        type(QStringLiteral("blog post friday"));
        key(Qt::Key_Escape); // closes the input; the draft is kept

        key(Qt::Key_Q);
        QVERIFY(m_window->isVisible());
        QVERIFY(confirm->isVisible());
        QVERIFY(hasText(confirm, QStringLiteral("The text you wrote for new tasks is lost.")));
        QCOMPARE(focusName(), QStringLiteral("confirmKeep"));
        key(Qt::Key_Escape);
        QVERIFY(!confirm->isVisible());
        QVERIFY(m_window->isVisible());

        m_window->close();
        pump();
        QVERIFY(m_window->isVisible());
        QVERIFY(confirm->isVisible());
        key(Qt::Key_Return); // Keep working has the focus
        QVERIFY(!confirm->isVisible());
        QVERIFY(m_window->isVisible());

        key(Qt::Key_Q);
        key(Qt::Key_Tab);
        key(Qt::Key_Return); // Quit
        QVERIFY(!m_window->isVisible());

        // The rest of the suite goes on in the same window, without the draft.
        root->setProperty("quitConfirmed", false);
        QMetaObject::invokeMethod(findType(m_window->contentItem(), "InputOverlay"), "clearDraft");
        m_window->show();
        m_window->requestActivate();
        pump(300);
        QVERIFY(!root->property("hasUnsavedWork").toBool());
    }

    // The editor never throws edits away unasked: a click beside the form
    // does nothing, Esc asks, and Esc on the question keeps editing. Esc
    // closes at once when nothing changed.
    void editorAsksBeforeDiscardingEdits() {
        QObject *root = m_engine->rootObjects().first();
        QQuickItem *editor = findType(m_window->contentItem(), "TaskEditor");
        QQuickItem *confirm = findType(m_window->contentItem(), "ConfirmOverlay");
        QVERIFY(editor && confirm);
        Task t;
        t.title = QStringLiteral("Edit me");
        const QString id = m_actions->create(t, QStringLiteral("cli")).payload.value("task").toObject().value("id").toString();
        pump();

        QMetaObject::invokeMethod(root, "editTask", Q_ARG(QVariant, id));
        pump();
        key(Qt::Key_Escape);
        QVERIFY2(!editor->isVisible(), "nothing changed, yet Esc did not close");

        QMetaObject::invokeMethod(root, "editTask", Q_ARG(QVariant, id));
        pump();
        type(QStringLiteral("Edited"));
        QTest::mouseClick(m_window, Qt::LeftButton, {}, QPoint(8, m_window->height() - 8));
        pump();
        QVERIFY2(editor->isVisible(), "a click beside the form closed the editor");
        key(Qt::Key_Escape);
        QVERIFY(editor->isVisible());
        QVERIFY(confirm->isVisible());
        QCOMPARE(focusName(), QStringLiteral("confirmKeep"));
        key(Qt::Key_Escape); // the question's Esc keeps editing
        QVERIFY(!confirm->isVisible());
        QVERIFY(editor->isVisible());
        type(QStringLiteral(" more"));
        QVERIFY(hasText(editor, QStringLiteral("Edited more")));

        key(Qt::Key_Escape);
        key(Qt::Key_Tab); // to Discard
        QCOMPARE(focusName(), QStringLiteral("confirmDiscard"));
        key(Qt::Key_Return);
        QVERIFY(!confirm->isVisible());
        QVERIFY(!editor->isVisible());
        QCOMPARE(m_actions->show(id).payload.value("task").toObject().value("title").toString(), QStringLiteral("Edit me"));
        QVERIFY(!root->property("modal").toBool());
        QVERIFY(m_actions->remove(id, QStringLiteral("cli")).ok);
        pump();
    }

    // A proposal, and the user's edits to it, are never thrown away unasked:
    // Ctrl+R and Ctrl+E do nothing while there is one, and Esc asks. Once
    // every engine failed, they try again and open the editor. No engine runs.
    void proposalAsksBeforeDiscarding() {
        QQuickItem *proposal = findType(m_window->contentItem(), "ProposalView");
        QQuickItem *confirm = findType(m_window->contentItem(), "ConfirmOverlay");
        QQuickItem *input = findType(m_window->contentItem(), "InputOverlay");
        QQuickItem *editor = findType(m_window->contentItem(), "TaskEditor");
        QVERIFY(proposal && confirm && input && editor);
        const QVariantMap answer{{QStringLiteral("tasks"), QVariantList{QVariantMap{{QStringLiteral("title"), QStringLiteral("Proposed")}}}}};
        QMetaObject::invokeMethod(proposal, "openSingle", Q_ARG(QVariant, QStringLiteral("plan it")),
                                  Q_ARG(QVariant, answer), Q_ARG(QVariant, QString()));
        pump();
        QVERIFY(hasText(proposal, QStringLiteral("Proposed")));
        key(Qt::Key_R, Qt::ControlModifier);
        key(Qt::Key_E, Qt::ControlModifier);
        QVERIFY(proposal->isVisible());
        QVERIFY(!input->isVisible() && !editor->isVisible());

        key(Qt::Key_Escape);
        QVERIFY(confirm->isVisible());
        QVERIFY(proposal->isVisible());
        QCOMPARE(focusName(), QStringLiteral("confirmKeep"));
        key(Qt::Key_Escape); // keeps the proposal
        QVERIFY(!confirm->isVisible());
        QVERIFY(proposal->isVisible());
        QVERIFY(hasText(proposal, QStringLiteral("Proposed")));
        key(Qt::Key_Escape);
        key(Qt::Key_Tab);
        QCOMPARE(focusName(), QStringLiteral("confirmDiscard"));
        key(Qt::Key_Return); // Discard
        QVERIFY(!proposal->isVisible());
        QVERIFY(!confirm->isVisible());

        // An engine error: nothing to lose, so Esc closes, and the keys work.
        QMetaObject::invokeMethod(proposal, "showSingleError", Q_ARG(QVariant, QStringLiteral("plan it")),
                                  Q_ARG(QVariant, QStringLiteral("no answer")));
        pump();
        key(Qt::Key_E, Qt::ControlModifier);
        QVERIFY(!proposal->isVisible());
        QVERIFY(editor->isVisible());
        QMetaObject::invokeMethod(editor, "close");
        QMetaObject::invokeMethod(proposal, "showSingleError", Q_ARG(QVariant, QStringLiteral("plan it")),
                                  Q_ARG(QVariant, QStringLiteral("no answer")));
        pump();
        key(Qt::Key_R, Qt::ControlModifier);
        QVERIFY(!proposal->isVisible());
        QVERIFY(input->isVisible());
        key(Qt::Key_Escape);
        QMetaObject::invokeMethod(proposal, "showSingleError", Q_ARG(QVariant, QStringLiteral("plan it")),
                                  Q_ARG(QVariant, QStringLiteral("no answer")));
        pump();
        key(Qt::Key_Escape);
        QVERIFY(!proposal->isVisible());
        QVERIFY(!confirm->isVisible());
        QMetaObject::invokeMethod(input, "clearDraft");
        pump();
    }

    // A discarded proposal comes back with Alt+R in the input, from its
    // stored answer: the same tasks, the edits made before discarding, and
    // the engine never runs again. Once approved it no longer reopens, and
    // undoing the approval makes it reopenable again.
    void discardedProposalReopensWithoutTheEngine() {
        QQuickItem *proposal = findType(m_window->contentItem(), "ProposalView");
        QQuickItem *input = findType(m_window->contentItem(), "InputOverlay");
        QQuickItem *hint = item(QStringLiteral("reopenHint"));
        QVERIFY(proposal && input && hint);
        const QString before = fileText();
        const QString calls = m_dir.filePath(QStringLiteral("engine-calls"));
        QFile::remove(calls);
        QFile engine(m_dir.filePath(QStringLiteral("counting.sh")));
        QVERIFY(engine.open(QIODevice::WriteOnly));
        engine.write(QStringLiteral("cat >/dev/null; echo run >> %1; echo '{\"tasks\":[{\"title\":\"Write the blog post\"},"
                                    "{\"title\":\"Call Client A\"}],\"unresolved\":[]}'\n").arg(calls).toUtf8());
        engine.close();
        writeConfig(QStringLiteral("[engine]\ndefault = \"command\"\ncommand = \"sh %1\"\n").arg(engine.fileName()).toUtf8());
        const auto engineRuns = [&] {
            QFile f(calls);
            return f.open(QIODevice::ReadOnly) ? f.readAll().count('\n') : 0;
        };
        const auto discard = [&] {
            key(Qt::Key_Escape);
            key(Qt::Key_Tab);
            QCOMPARE(focusName(), QStringLiteral("confirmDiscard"));
            key(Qt::Key_Return);
            QVERIFY(!proposal->isVisible());
        };

        key(Qt::Key_N);
        QVERIFY(input->isVisible());
        type(QStringLiteral("blog post friday, call Client A"));
        key(Qt::Key_Return, Qt::ControlModifier);
        QTRY_VERIFY_WITH_TIMEOUT(proposal->isVisible(), 5000);
        QVERIFY(hasText(proposal, QStringLiteral("Write the blog post")));
        QCOMPARE(engineRuns(), 1);
        discard();
        QVERIFY(hasText(m_window->contentItem(), QStringLiteral("Proposal discarded · n, then Alt+R reopens it")));

        key(Qt::Key_N);
        QVERIFY(hint->isVisible());
        QCOMPARE(hint->property("text").toString(),
                 QStringLiteral("Alt+R reopens the last proposal, “blog post friday, call Client A”"));
        key(Qt::Key_R, Qt::AltModifier);
        QVERIFY(proposal->isVisible());
        QVERIFY(!input->isVisible());
        QVERIFY(hasText(proposal, QStringLiteral("Write the blog post")));
        QVERIFY(hasText(proposal, QStringLiteral("Call Client A")));
        QCOMPARE(engineRuns(), 1);

        // An edit made before discarding is there again after reopening.
        key(Qt::Key_Tab);
        key(Qt::Key_End);
        type(QStringLiteral(" today"));
        QVERIFY(hasText(proposal, QStringLiteral("Write the blog post today")));
        discard();
        key(Qt::Key_N);
        key(Qt::Key_R, Qt::AltModifier);
        QVERIFY(proposal->isVisible());
        QVERIFY(hasText(proposal, QStringLiteral("Write the blog post today")));
        QCOMPARE(engineRuns(), 1);

        // Approved: nothing to reopen, so Alt+R leaves the input open.
        key(Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(!proposal->isVisible());
        QCOMPARE(m_actions->reopenableText(), QString());
        key(Qt::Key_N);
        QVERIFY(!hint->isVisible());
        key(Qt::Key_R, Qt::AltModifier);
        QVERIFY(input->isVisible());
        QVERIFY(!proposal->isVisible());
        key(Qt::Key_Escape);
        // Undoing the approval takes the tasks away, so it reopens again.
        key(Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(m_actions->reopenableText(), QStringLiteral("blog post friday, call Client A"));
        QCOMPARE(engineRuns(), 1);

        writeConfig(before.toUtf8());
        QMetaObject::invokeMethod(input, "clearDraft");
        pump();
    }

    // Every proposed task can be reached from the keyboard: Ctrl+N types
    // into the new task's title, and Tab walks every field of every task,
    // each scrolled into view, also those far below the first.
    void proposalFieldsAreReachableAndShown() {
        QQuickItem *proposal = findType(m_window->contentItem(), "ProposalView");
        QVERIFY(proposal);
        QVariantList proposed;
        for (int i = 1; i <= 10; ++i)
            proposed << QVariantMap{{QStringLiteral("title"), QStringLiteral("Task %1").arg(i)}};
        const QVariantMap answer{{QStringLiteral("tasks"), proposed}};
        QMetaObject::invokeMethod(proposal, "openSingle", Q_ARG(QVariant, QStringLiteral("ten things")),
                                  Q_ARG(QVariant, answer), Q_ARG(QVariant, QString()));
        pump();
        QQuickItem *flick = item(QStringLiteral("proposalTasks:0"));
        QVERIFY(flick);
        const auto shown = [&] {
            QQuickItem *focus = m_window->activeFocusItem();
            if (!focus || !flick->isAncestorOf(focus) || !focus->inherits("QQuickTextInput"))
                return false;
            const QRectF r = focus->mapRectToItem(flick, focus->boundingRect());
            return r.top() >= 0 && r.bottom() <= flick->height();
        };

        key(Qt::Key_N, Qt::ControlModifier);
        QVERIFY2(shown(), "Ctrl+N: the new task's title has no focus, or is out of view");
        type(QStringLiteral("Eleventh"));
        const QVariantList tasks = proposal->property("columns").toList().first().toMap().value("tasks").toList();
        QCOMPARE(tasks.size(), 11);
        QCOMPARE(tasks.last().toMap().value("title").toString(), QStringLiteral("Eleventh"));

        // Every field a task has: around the whole proposal and back to the start.
        for (int i = 0; i < 11 * 7 + 3; ++i) {
            QTest::keyClick(m_window, Qt::Key_Tab);
            pump(40);
            QVERIFY2(shown(), qPrintable(QStringLiteral("Tab %1: the focus is out of view").arg(i + 1)));
        }
        // Nothing left to lose: the test closes it without the question.
        QMetaObject::invokeMethod(proposal, "close");
        pump();
    }

    // A proposal's task cards follow tasks added and removed in place.
    void proposalCardsFollowEdits() {
        QQuickItem *view = findType(m_window->contentItem(), "ProposalView");
        QVERIFY(view);
        const QVariantMap proposal{{QStringLiteral("tasks"), QVariantList{QVariantMap{{QStringLiteral("title"), QStringLiteral("Draft the agenda")}}}},
                                   {QStringLiteral("unresolved"), QVariantList{}}};
        QMetaObject::invokeMethod(view, "openSingle", Q_ARG(QVariant, QStringLiteral("draft the agenda")),
                                  Q_ARG(QVariant, proposal), Q_ARG(QVariant, QString()));
        pump();
        QCOMPARE(countType(view, "ProposalTask"), 1);
        QMetaObject::invokeMethod(view, "addTask", Q_ARG(QVariant, 0));
        pump();
        QCOMPARE(countType(view, "ProposalTask"), 2);
        QMetaObject::invokeMethod(view, "removeTask", Q_ARG(QVariant, 0), Q_ARG(QVariant, 0));
        pump();
        QCOMPARE(countType(view, "ProposalTask"), 1);
        QVERIFY(!hasText(view, QStringLiteral("Draft the agenda")));
        QMetaObject::invokeMethod(view, "close");
        pump();
    }

    // A proposal's repeat rule is shown as a sentence on its card, and the
    // user can change or remove it before approving.
    void proposalShowsAndEditsTheRepeatRule() {
        QQuickItem *view = findType(m_window->contentItem(), "ProposalView");
        QVERIFY(view);
        const QVariantMap task{{QStringLiteral("title"), QStringLiteral("Newsletter")},
                               {QStringLiteral("start"), QStringLiteral("2099-01-01")},
                               {QStringLiteral("repeat"), QStringLiteral("FREQ=WEEKLY;BYDAY=TH;UNTIL=20990131")}};
        const QVariantMap answer{{QStringLiteral("tasks"), QVariantList{task}}};
        QMetaObject::invokeMethod(view, "openSingle", Q_ARG(QVariant, QStringLiteral("newsletter every thursday in january")),
                                  Q_ARG(QVariant, answer), Q_ARG(QVariant, QString()));
        pump();
        QVERIFY(hasText(view, QStringLiteral("↻ Every Thursday until 31 January 2099")));
        // Tab into the card and on to the repeat field, its last: title,
        // start, minutes, deadline, project, priority, repeat.
        for (int i = 0; i < 7; ++i)
            key(Qt::Key_Tab);
        key(Qt::Key_A, Qt::ControlModifier);
        type(QStringLiteral("hver anden torsdag"));
        QVERIFY(hasText(view, QStringLiteral("↻ Every 2 weeks on Thursday")));
        QCOMPARE(view->property("columns").toList().first().toMap().value("tasks").toList().first().toMap()
                     .value("repeat").toString(), QStringLiteral("hver anden torsdag"));
        key(Qt::Key_A, Qt::ControlModifier);
        key(Qt::Key_Backspace);
        QVERIFY(hasText(view, QStringLiteral("Does not repeat")));
        type(QStringLiteral("now and then"));
        QVERIFY(hasText(view, QStringLiteral("not a repeat rule")));
        key(Qt::Key_A, Qt::ControlModifier);
        type(QStringLiteral("every thursday"));
        const int before = m_store->tasks().size();
        key(Qt::Key_Return, Qt::ControlModifier);
        QCOMPARE(m_store->tasks().size(), before + 1);
        bool stored = false;
        for (const Task &t : m_store->tasks())
            stored = stored || (t.title == QStringLiteral("Newsletter") && repeatText(t.repeat) == QStringLiteral("FREQ=WEEKLY;BYDAY=TH"));
        QVERIFY(stored);
        QVERIFY(!view->property("visible").toBool());
    }

    // A repeating task (created the way the CLI does) with `rule` as text.
    QString createRepeating(const QString &title, const QDateTime &start, bool hasTime, int minutes, const QString &rule) {
        Task t;
        t.title = title;
        t.start = start;
        t.startHasTime = hasTime;
        t.durationMinutes = minutes;
        Recurrence recurrence;
        QString error;
        if (!Recurrence::fromRule(rule, &recurrence, &error))
            return QString();
        t.repeat = recurrence;
        return m_actions->create(t, QStringLiteral("cli")).payload.value("task").toObject().value("id").toString();
    }
    QList<QQuickItem *> visibleItems(const QString &name) const {
        QList<QQuickItem *> all, shown;
        findAll(m_window->contentItem(), name, &all);
        for (QQuickItem *i : std::as_const(all))
            if (i->isVisible())
                shown << i;
        return shown;
    }

    // A repeating task's later occurrences in view are ghosts in the week,
    // the month and the timeline: computed by occurrences(), capped per task
    // so "daily" cannot fill a month, not counted in the planned hours, not
    // draggable, and Enter on one opens the task it repeats while x and d
    // leave it alone.
    void repeatingTasksShowGhostOccurrences() {
        QObject *root = m_engine->rootObjects().first();
        QQuickItem *calendar = findType(m_window->contentItem(), "PlanCalendar");
        QQuickItem *gantt = findType(m_window->contentItem(), "GanttView");
        QQuickItem *editor = findType(m_window->contentItem(), "TaskEditor");
        QVERIFY(calendar && gantt && editor);
        // A Monday far enough ahead that no other test has tasks there.
        const QDate monday = QDate::currentDate().addDays(8 - QDate::currentDate().dayOfWeek()).addDays(7 * 30);
        const QString id = createRepeating(QStringLiteral("Team sync"), QDateTime(monday, QTime(10, 0)), true, 30,
                                           QStringLiteral("FREQ=DAILY"));
        QVERIFY(!id.isEmpty());
        root->setProperty("calendarMode", "week");
        root->setProperty("currentView", 1);
        calendar->setProperty("anchorDate", QDateTime(monday, QTime(0, 0)));
        pump(300);
        QCOMPARE(visibleItems(QStringLiteral("ghostBlock")).size(), 6); // Tuesday to Sunday
        QCOMPARE(visibleItems(QStringLiteral("block")).size(), 1);
        // The planned hours count the task, not its ghosts.
        QCOMPARE(item(QStringLiteral("weekLoad:") + monday.toString(Qt::ISODate))->property("fullText").toString(),
                 QStringLiteral("30 min"));
        QCOMPARE(item(QStringLiteral("weekLoad:") + monday.addDays(1).toString(Qt::ISODate))->property("fullText").toString(),
                 QString());

        // A ghost stays where it is when dragged.
        QQuickItem *ghost = visibleItems(QStringLiteral("ghostBlock")).first();
        const QPoint from = ghost->mapToScene(QPointF(ghost->width() / 2, 6)).toPoint();
        const QPoint to = from + QPoint(int(calendar->property("weekCol").toReal()), 60);
        QTest::mousePress(m_window, Qt::LeftButton, {}, from);
        for (int step = 1; step <= 8; ++step) {
            QTest::mouseMove(m_window, from + (to - from) * step / 8);
            pump(20);
        }
        QTest::mouseRelease(m_window, Qt::LeftButton, {}, to);
        pump(200);
        QCOMPARE(m_actions->show(id).payload.value("task").toObject().value("start").toString(),
                 monday.toString(Qt::ISODate) + QStringLiteral("T10:00"));
        QVERIFY(root->property("selectedId").toString().startsWith(id + QLatin1Char('#')));

        // The keyboard reaches the ghosts; x and d leave the task alone and
        // say why, Enter opens the task they repeat.
        key(Qt::Key_X);
        key(Qt::Key_D);
        QCOMPARE(m_actions->show(id).payload.value("task").toObject().value("status").toString(), QStringLiteral("todo"));
        QVERIFY(hasText(m_window->contentItem(), QStringLiteral("A future occurrence: Enter opens the task it repeats")));
        root->setProperty("selectedId", QString());
        QSet<QString> ghosts;
        for (int i = 0; i < 12; ++i) {
            key(Qt::Key_J);
            if (root->property("selectedId").toString().contains(QLatin1Char('#')))
                ghosts << root->property("selectedId").toString();
        }
        QCOMPARE(ghosts.size(), 6);
        key(Qt::Key_Return);
        QVERIFY(editor->isVisible());
        QCOMPARE(editor->property("taskId").toString(), id);
        QVERIFY(hasText(editor, QStringLiteral("↻ Every day")));
        key(Qt::Key_Escape);
        QVERIFY(!editor->isVisible());

        // The month: capped, so a daily rule shows its next few days only.
        root->setProperty("calendarMode", "month");
        pump(300);
        QCOMPARE(calendar->property("ghostRows").toList().size(), PlanModel::kGhostsPerTask);
        QVERIFY(!visibleItems(QStringLiteral("ghostChip")).isEmpty());
        QVERIFY(visibleItems(QStringLiteral("ghostChip")).size() <= PlanModel::kGhostsPerTask);

        // The timeline's week.
        gantt->setProperty("anchorDate", QDateTime(monday, QTime(0, 0)));
        gantt->setProperty("zoomIndex", 2);
        root->setProperty("currentView", 3);
        pump(300);
        QCOMPARE(visibleItems(QStringLiteral("timelineGhost")).size(), 6);

        QVERIFY(m_actions->remove(id, QStringLiteral("cli")).ok);
        pump(200);
        QCOMPARE(visibleItems(QStringLiteral("timelineGhost")).size(), 0);

        // An overdue series shows no ghosts in the past: completing it would
        // skip those, so only today on.
        const QDate today = QDate::currentDate();
        const QString late = createRepeating(QStringLiteral("Stretch"), QDateTime(today.addDays(-5), QTime(8, 0)), true, 0,
                                             QStringLiteral("FREQ=DAILY"));
        pump(200);
        QList<QDate> days;
        for (const QVariant &g : m_model->ghosts(today.addDays(-10), today.addDays(2)))
            days << g.toMap().value("start").toDateTime().date();
        QCOMPARE(days, (QList<QDate>{today, today.addDays(1), today.addDays(2)}));
        QVERIFY(m_actions->remove(late, QStringLiteral("cli")).ok);
        root->setProperty("calendarMode", "week");
        calendar->setProperty("anchorDate", QDateTime(QDate::currentDate(), QTime(0, 0)));
        gantt->setProperty("anchorDate", QDateTime(QDate::currentDate(), QTime(0, 0)));
        root->setProperty("currentView", 0);
        root->setProperty("selectedId", QString());
        pump(100);
    }

    // Completing a repeating task in the window shows its next occurrence;
    // one Ctrl+Z removes it and reopens the task, one redo brings both back.
    void completingARepeatingTaskShowsTheNextOccurrence() {
        QObject *root = m_engine->rootObjects().first();
        const QDate today = QDate::currentDate();
        const QString id = createRepeating(QStringLiteral("Water the plants"), QDateTime(today, QTime(0, 0)), false, 0,
                                           QStringLiteral("FREQ=WEEKLY"));
        QVERIFY(!id.isEmpty());
        root->setProperty("currentView", 2);
        pump(300);
        const auto copies = [&] {
            QList<Task> out;
            for (const Task &t : m_store->tasks())
                if (t.title == QLatin1String("Water the plants"))
                    out << t;
            return out;
        };
        root->setProperty("selectedId", id);
        pump();
        key(Qt::Key_X);
        QList<Task> after = copies();
        QCOMPARE(after.size(), 2);
        const Task next = after.first().id == id ? after.last() : after.first();
        QCOMPARE(next.start.date(), today.addDays(7));
        QCOMPARE(next.status, Task::Status::Todo);
        const QString weekday = QLocale(QLocale::English).dayName(today.dayOfWeek());
        QVERIFY(hasText(m_window->contentItem(), QRegularExpression(QStringLiteral("↻ Every %1$").arg(weekday))));

        key(Qt::Key_Z, Qt::ControlModifier);
        after = copies();
        QCOMPARE(after.size(), 1);
        QCOMPARE(after.first().id, id);
        QCOMPARE(after.first().status, Task::Status::Todo);
        QVERIFY(hasText(m_window->contentItem(), QRegularExpression(QStringLiteral("^Undone"))));
        key(Qt::Key_Z, Qt::ControlModifier | Qt::ShiftModifier);
        QCOMPARE(copies().size(), 2);

        for (const Task &t : copies())
            QVERIFY(m_actions->remove(t.id, QStringLiteral("cli")).ok);
        root->setProperty("currentView", 0);
        root->setProperty("selectedId", QString());
        pump(100);
    }

    // The editor's repeat field takes words or a rule, says it back as a
    // sentence, refuses what it cannot read, and emptied, ends the repeat.
    // Deleting a repeating task says the rule goes with it.
    void editorEditsTheRepeatRule() {
        QObject *root = m_engine->rootObjects().first();
        QQuickItem *editor = findType(m_window->contentItem(), "TaskEditor");
        QVERIFY(editor);
        key(Qt::Key_A);
        QVERIFY(editor->isVisible());
        type(QStringLiteral("Newsletter"));
        key(Qt::Key_Tab);
        type(QStringLiteral("2099-01-01")); // a Thursday
        // Minutes, deadline, then the repeat field.
        key(Qt::Key_Tab);
        key(Qt::Key_Tab);
        key(Qt::Key_Tab);
        QVERIFY(hasText(editor, QStringLiteral("Does not repeat")));
        type(QStringLiteral("now and then"));
        key(Qt::Key_Return, Qt::ControlModifier);
        QVERIFY2(editor->isVisible(), "an unreadable rule was saved");
        QVERIFY(!editor->property("problem").toString().isEmpty());
        key(Qt::Key_A, Qt::ControlModifier);
        type(QStringLiteral("every thursday until 2099-01-31"));
        QVERIFY(hasText(editor, QStringLiteral("↻ Every Thursday until 31 January 2099")));
        key(Qt::Key_Return, Qt::ControlModifier);
        QVERIFY(!editor->isVisible());
        const QString id = root->property("selectedId").toString();
        const auto rule = [&] {
            Task t;
            return m_store->task(id, &t) ? repeatText(t.repeat) : QStringLiteral("<gone>");
        };
        QCOMPARE(rule(), QStringLiteral("FREQ=WEEKLY;BYDAY=TH;UNTIL=20990131"));

        // Reopened: the rule and its sentence; changed in Danish words.
        key(Qt::Key_Return);
        QVERIFY(editor->isVisible());
        QVERIFY(hasText(editor, QStringLiteral("FREQ=WEEKLY;BYDAY=TH;UNTIL=20990131")));
        QVERIFY(hasText(editor, QStringLiteral("↻ Every Thursday until 31 January 2099")));
        for (int i = 0; i < 4; ++i)
            key(Qt::Key_Tab);
        key(Qt::Key_A, Qt::ControlModifier);
        type(QStringLiteral("hver anden torsdag"));
        QVERIFY(hasText(editor, QStringLiteral("↻ Every 2 weeks on Thursday")));
        key(Qt::Key_Return);
        QCOMPARE(rule(), QStringLiteral("FREQ=WEEKLY;INTERVAL=2;BYDAY=TH"));

        // Emptied: no longer repeats.
        key(Qt::Key_Return);
        for (int i = 0; i < 4; ++i)
            key(Qt::Key_Tab);
        key(Qt::Key_A, Qt::ControlModifier);
        key(Qt::Key_Backspace);
        QVERIFY(hasText(editor, QStringLiteral("Does not repeat")));
        key(Qt::Key_Return);
        QCOMPARE(rule(), QString());

        // Deleting a repeating task names the rule in its message.
        QVERIFY(m_actions->update(id, QJsonObject{{QStringLiteral("repeat"), QStringLiteral("FREQ=WEEKLY")}}, QStringLiteral("cli")).ok);
        pump();
        root->setProperty("selectedId", id);
        key(Qt::Key_D);
        QVERIFY(hasText(m_window->contentItem(), QStringLiteral("Deleted “Newsletter” and its repeat rule · Ctrl+Z brings it back")));
        root->setProperty("selectedId", QString());
        pump(100);
    }

    void cleanupTestCase() {
        m_engine.reset();
        verifyNoQmlWarnings();
        qInstallMessageHandler(previousHandler);
    }

private:
    static void findAll(QQuickItem *root, const QString &name, QList<QQuickItem *> *out) {
        for (QQuickItem *child : root->childItems()) {
            if (child->objectName() == name)
                out->append(child);
            findAll(child, name, out);
        }
    }
    // The title of a timeline row (its `task`, a JS object from the model).
    static QString rowTitle(QQuickItem *row) {
        const QVariant task = row->property("task");
        return task.canConvert<QJSValue>() ? task.value<QJSValue>().property(QStringLiteral("title")).toString()
                                           : task.toMap().value(QStringLiteral("title")).toString();
    }
    // A part ("timelineGrip", "timelineResize", ...) of the timeline row showing `title`.
    QQuickItem *timelinePart(const QString &title, const char *part) const {
        QList<QQuickItem *> rows;
        findAll(m_window->contentItem(), QStringLiteral("timelineTask"), &rows);
        for (QQuickItem *row : std::as_const(rows))
            if (row->isVisible() && rowTitle(row) == title)
                return find(row, QString::fromLatin1(part));
        return nullptr;
    }
    // What the timeline draws, checked as drawn (in the lanes' coordinates).
    void verifyTimelineLayout(const QString &at) {
        QQuickItem *lanes = item(QStringLiteral("timelineLanes"));
        QVERIFY(lanes);
        QList<QQuickItem *> rows;
        findAll(lanes, QStringLiteral("timelineTask"), &rows);
        struct Part {
            QRectF rect;
            int row;
            QString what;
        };
        QList<Part> parts;
        const qreal pad = 8;
        for (int r = 0; r < rows.size(); ++r) {
            QQuickItem *row = rows[r];
            const QString title = rowTitle(row);
            const QString where = at + QStringLiteral(", “%1”: ").arg(title);
            QQuickItem *bar = find(row, QStringLiteral("timelineBar"));
            QQuickItem *mark = find(row, QStringLiteral("timelineMark"));
            QQuickItem *label = find(row, QStringLiteral("timelineLabel"));
            QVERIFY(bar && mark && label);
            const auto rectOf = [lanes](QQuickItem *i) { return i->mapRectToItem(lanes, QRectF(0, 0, i->width(), i->height())); };
            if (bar->isVisible())
                parts << Part{rectOf(bar), r, QStringLiteral("bar")};
            if (mark->isVisible())
                parts << Part{rectOf(mark), r, QStringLiteral("mark")};
            QVERIFY2(bar->isVisible() || mark->isVisible(), qPrintable(where + "neither bar nor mark"));
            if (label->width() <= 0)
                continue;
            const QRectF text = rectOf(label);
            const bool inside = label->property("inside").toBool();
            const bool shortened = label->property("shortened").toBool();
            QVERIFY2(text.left() >= -0.5 && text.right() <= lanes->width() + 0.5, qPrintable(where + "the title runs out of the view"));
            if (!shortened) {
                QVERIFY2(label->implicitWidth() <= label->width() + 0.5 && !label->property("truncated").toBool(),
                         qPrintable(where + "the title is cut off"));
                if (bar->isVisible())
                    QVERIFY2(inside == (label->width() + 2 * pad <= bar->width() + 0.01), qPrintable(where + "inside iff it fits"));
                else
                    QVERIFY(!inside);
            }
            if (inside) {
                QVERIFY2(rectOf(bar).contains(text.adjusted(0, 1, 0, -1)), qPrintable(where + "an inside title outside its bar"));
            } else {
                if (bar->isVisible())
                    QVERIFY2(rectOf(bar).intersected(text).width() < 0.5, qPrintable(where + "the title is on its own bar"));
                if (mark->isVisible())
                    QVERIFY2(rectOf(mark).intersected(text).width() < 0.5, qPrintable(where + "the title is on its mark"));
                parts << Part{text, r, QStringLiteral("title")};
            }
        }
        for (int a = 0; a < parts.size(); ++a)
            for (int b = a + 1; b < parts.size(); ++b) {
                if (parts[a].row == parts[b].row)
                    continue;
                const QRectF overlap = parts[a].rect.intersected(parts[b].rect);
                QVERIFY2(overlap.width() < 0.5 || overlap.height() < 0.5,
                         qPrintable(at + QStringLiteral(": the %1 of “%2” overlaps the %3 of “%4”")
                                             .arg(parts[a].what, rowTitle(rows[parts[a].row]), parts[b].what,
                                                  rowTitle(rows[parts[b].row]))));
            }
    }
    // QML types have class names like "ProposalTask_QMLTYPE_12".
    static bool isType(QQuickItem *item, const char *type) {
        return QByteArray(item->metaObject()->className()).startsWith(QByteArray(type) + "_QML");
    }
    static QQuickItem *findType(QQuickItem *root, const char *type) {
        for (QQuickItem *child : root->childItems()) {
            if (isType(child, type))
                return child;
            if (QQuickItem *found = findType(child, type))
                return found;
        }
        return nullptr;
    }
    static int countType(QQuickItem *root, const char *type) {
        int count = 0;
        for (QQuickItem *child : root->childItems())
            count += (isType(child, type) ? 1 : 0) + countType(child, type);
        return count;
    }
    // A visible text item showing exactly this text.
    static bool hasText(QQuickItem *root, const QString &text) {
        return hasText(root, QRegularExpression(QLatin1Char('^') + QRegularExpression::escape(text) + QLatin1Char('$')));
    }
    // The visible text item showing exactly this text, or null.
    static QQuickItem *textItem(QQuickItem *root, const QString &text) {
        for (QQuickItem *child : root->childItems()) {
            if (!child->isVisible())
                continue;
            if (child->property("text").toString() == text && child->property("textFormat").isValid())
                return child;
            if (QQuickItem *found = textItem(child, text))
                return found;
        }
        return nullptr;
    }
    // Drawn character for character: as wide as its text in its font, which
    // markup (a bold x for "<b>x</b>") is not.
    static bool drawnAsWritten(QQuickItem *text) {
        if (!text)
            return false;
        const QFontMetricsF metrics(text->property("font").value<QFont>());
        const qreal drawn = text->property("contentWidth").toReal();
        const qreal written = metrics.horizontalAdvance(text->property("text").toString());
        if (qAbs(drawn - written) <= 2)
            return true;
        qWarning("\"%s\" is %.1f px wide, as written it is %.1f px", qPrintable(text->property("text").toString()), drawn,
                 written);
        return false;
    }
    static bool hasText(QQuickItem *root, const QRegularExpression &text) {
        for (QQuickItem *child : root->childItems()) {
            if (!child->isVisible())
                continue;
            if (text.match(child->property("text").toString()).hasMatch() || hasText(child, text))
                return true;
        }
        return false;
    }
};

int main(int argc, char *argv[]) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("omaplan-panel-tests"));
    PanelTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_panel.moc"
