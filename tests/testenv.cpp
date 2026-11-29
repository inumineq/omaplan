// Linked into every Qt test binary (CMakeLists.txt, omaplan_test()), so it
// holds for a suite run by ctest and for one started by hand. Before main()
// it points HOME, the XDG directories and PATH at a fresh directory: no test
// reads the developer's config.toml, Omarchy choices, fonts or database, and
// no test can find a real AI engine (claude, vibe, an Omarchy agent) on PATH.
#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringList>
#include <QTemporaryDir>

namespace {

// Plain tools the fake engines and fixtures run, linked from the system.
// Never an AI CLI: a test that needs claude or vibe writes a fake one.
const char *const kTools[] = {"sh", "bash", "cat", "sleep", "touch", "stat", "cp", "mv", "rm", "mkdir",
                              "chmod", "printf", "echo", "true", "false", "env", "tr", "head", "tail",
                              "sed", "grep", "wc", "kill", "ls", "dirname", "basename", "date", "tee", "pwd"};

struct TestEnvironment {
    QTemporaryDir root;

    TestEnvironment()
    {
        const QDir dir(root.path());
        const QString bin = dir.filePath(QStringLiteral("bin"));
        const QString run = dir.filePath(QStringLiteral("run"));
        dir.mkpath(bin);
        dir.mkpath(run);
        QFile::setPermissions(run, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        for (const char *tool : kTools) {
            const QString name = QString::fromLatin1(tool);
            for (const QString &system : {QStringLiteral("/usr/bin/"), QStringLiteral("/bin/")}) {
                if (QFileInfo(system + name).isExecutable()) {
                    QFile::link(system + name, QDir(bin).filePath(name));
                    break;
                }
            }
        }
        qputenv("PATH", QFile::encodeName(bin));
        qputenv("HOME", QFile::encodeName(dir.path()));
        qputenv("XDG_CONFIG_HOME", QFile::encodeName(dir.filePath(QStringLiteral(".config"))));
        qputenv("XDG_DATA_HOME", QFile::encodeName(dir.filePath(QStringLiteral(".local/share"))));
        qputenv("XDG_STATE_HOME", QFile::encodeName(dir.filePath(QStringLiteral(".local/state"))));
        qputenv("XDG_CACHE_HOME", QFile::encodeName(dir.filePath(QStringLiteral(".cache"))));
        qputenv("XDG_RUNTIME_DIR", QFile::encodeName(run));
        // Unset rather than empty: the default paths under the HOME above,
        // which is what a test that resets one to "" gets back.
        qunsetenv("OMAPLAN_CONFIG");
        qunsetenv("OMAPLAN_DB");
        qunsetenv("OMAPLAN_SNAPSHOT");
        qunsetenv("HYPRLAND_INSTANCE_SIGNATURE");
        // One zone for every run, and one with daylight saving time: a test
        // about the hour that does not exist needs it, and a zone changed
        // while a suite runs is not followed by the QML engine.
        qputenv("TZ", "Europe/Copenhagen");
    }
};

const TestEnvironment environment;

} // namespace
