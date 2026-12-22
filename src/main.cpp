// galley — a fast text editor that never loses unsaved work.

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QIcon>
#include <QKeySequence>
#include <QLockFile>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <cstdio>
#include <signal.h>
#include <sys/stat.h>

#include "app.h"
#include "portalfilepicker.h"
#include "remote.h"
#include "theme.h"
#include "translator.h"

namespace {

const char Version[] = GALLEY_VERSION;
const char Usage[] =
    "Usage: galley [options] [file[:line] ...]\n"
    "\n"
    "Opens files in Galley, starting it if needed. With - it reads standard input\n"
    "into a new document.\n"
    "\n"
    "  -w, --wait       return once the files are closed (for EDITOR and git)\n"
    "  -l, --line N     go to line N of the file that follows; +N does the same\n"
    "  -h, --help       show this\n"
    "  -v, --version    show the version\n";

QString stateFolder() {
    const QString own = qEnvironmentVariable("GALLEY_STATE");
    return own.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::GenericStateLocation) + "/galley" : own;
}

QString socketPath() {
    const QString own = qEnvironmentVariable("GALLEY_STATE");
    return own.isEmpty() ? Remote::defaultSocket() : own + "/socket";
}

// Whether the command has to read this itself: a pipe is read once, and
// /dev/fd/63, from <(command), is another file in another process.
bool isOurs(const QString &path) {
    struct stat info;
    return path.startsWith("/dev/fd/") || path.startsWith("/proc/self/fd/") || path == "/dev/stdin"
           || (::stat(QFile::encodeName(path).constData(), &info) == 0 && S_ISFIFO(info.st_mode));
}

// The command: hands the files to the running editor, or starts it first.
int client(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    app.setApplicationName("galley");
    for (int i = 1; i < argc; ++i)
        if (!QUtf8StringView(argv[i]).isValidUtf8()) {
            fprintf(stderr, "galley: %s: the name isn't UTF-8; rename the file to open it\n", argv[i]);
            return 1;
        }
    Remote::Request request;
    request.activationToken = qEnvironmentVariable("XDG_ACTIVATION_TOKEN");
    qint64 line = 0;
    bool options = true;
    const QStringList arguments = app.arguments().mid(1);
    const auto takeLine = [&](const QString &text) {
        bool ok = false;
        line = text.toLongLong(&ok);
        return ok && line > 0;
    };
    for (int i = 0; i < arguments.size(); ++i) {
        const QString &argument = arguments[i];
        if (options && argument == "--") {
            options = false;
        } else if (options && (argument == "-h" || argument == "--help")) {
            fputs(Usage, stdout);
            return 0;
        } else if (options && (argument == "-v" || argument == "--version")) {
            printf("galley %s\n", Version);
            return 0;
        } else if (options && (argument == "-w" || argument == "--wait")) {
            request.wait = true;
        } else if (options && (argument == "-l" || argument == "--line" || argument.startsWith("--line="))) {
            if (!takeLine(argument.contains('=') ? argument.section('=', 1) : arguments.value(++i))) {
                fputs("galley: --line needs a number\n", stderr);
                return 1;
            }
        } else if (options && argument.size() > 1 && argument[0] == '+' && takeLine(argument.mid(1))) {
        } else if (options && argument == "-") {
            QFile input;
            if (!input.open(stdin, QIODevice::ReadOnly))
                return 1;
            request.texts << input.readAll();
        } else if (options && argument.size() > 1 && argument[0] == '-') {
            fprintf(stderr, "galley: unknown option %s\n%s", qPrintable(argument), Usage);
            return 1;
        } else {
            Remote::File file = Remote::parseFile(argument.startsWith("file://") ? QUrl(argument).toLocalFile() : argument,
                                                  QDir::currentPath());
            if (isOurs(file.path)) {
                QFile input(file.path);
                if (!input.open(QIODevice::ReadOnly)) {
                    fprintf(stderr, "galley: %s: %s\n", qPrintable(file.path), qPrintable(input.errorString()));
                    return 1;
                }
                request.texts << input.readAll();
                line = 0;
                continue;
            }
            if (line > 0)
                file.line = std::exchange(line, 0);
            request.files << file;
        }
    }

    bool lost = false;
    if (Remote::send(socketPath(), request, &lost))
        return lost ? 1 : 0;
    // The editor is its own process, so closing the terminal, or waiting for
    // one file among many, has nothing to do with it.
    QProcess editor;
    editor.setProgram(QCoreApplication::applicationFilePath());
    editor.setArguments({"--editor"});
    editor.setWorkingDirectory(QDir::homePath());
    editor.setStandardInputFile(QProcess::nullDevice());
    editor.setStandardOutputFile(QProcess::nullDevice());
    editor.setStandardErrorFile(QProcess::nullDevice());
    qint64 pid = 0;
    if (!editor.startDetached(&pid)) {
        fprintf(stderr, "galley: could not start: %s\n", qPrintable(editor.errorString()));
        return 1;
    }
    QElapsedTimer waited;
    for (waited.start(); waited.elapsed() < 15000; QThread::msleep(20)) {
        if (QFile::exists(socketPath()) && Remote::send(socketPath(), request, &lost))
            return lost ? 1 : 0;
        if (::kill(pid_t(pid), 0) != 0 && errno == ESRCH) {
            // It gave up. When another one holds the lock, that one is
            // starting, and will answer; otherwise nobody will.
            QLockFile lock(stateFolder() + "/lock");
            lock.setStaleLockTime(0);
            if (lock.tryLock(0))
                break;
        }
    }
    const bool display = qEnvironmentVariableIsSet("WAYLAND_DISPLAY") || qEnvironmentVariableIsSet("DISPLAY");
    fputs(display ? "galley: the editor did not start\n"
                  : "galley: the editor did not start: there is no display (WAYLAND_DISPLAY is not set)\n", stderr);
    return 1;
}

} // namespace

int main(int argc, char *argv[]) {
    // `omarchy agent look app` wants the window itself, not the command.
    const bool look = qEnvironmentVariableIsSet("OMARCHY_LOOK_SCREENSHOT");
    if (!look && (argc < 2 || qstrcmp(argv[1], "--editor") != 0))
        return client(argc, argv);

    QGuiApplication app(argc, argv);
    app.setApplicationName("galley");
    app.setApplicationVersion(Version);

    // Matches the window to galley.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon. The compiled-in copy covers
    // a run from build/, and needs qt6-svg's icon engine.
    app.setDesktopFileName("galley");
    app.setWindowIcon(QIcon::fromTheme("galley", QIcon(":/galley.svg")));

    QQuickStyle::setStyle("Material");

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    // One editor owns the recovery files. The lock knows a dead owner from a
    // live one, also after a reboot.
    const QString state = stateFolder();
    QDir().mkpath(state);
    QLockFile lock(state + "/lock");
    lock.setStaleLockTime(0);
    if (!lock.tryLock(0)) {
        fputs("galley: already running\n", stderr);
        return 1;
    }

    Theme theme;
    PortalFilePicker picker;
    App galley(state, QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/galley/galley.conf",
               &picker);

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    galley.install(engine);
    galley.workspace.restoreSession();
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    Remote remote(&galley.workspace);
    if (!look && !remote.listen(socketPath()))
        galley.workspace.setMessage(Workspace::tr("The galley command can't reach this window."));
    if (look)
        for (const QString &argument : app.arguments().mid(1)) {
            const Remote::File file = Remote::parseFile(argument, QDir::currentPath());
            galley.workspace.openPath(file.path, file.line);
        }

    // `omarchy agent look app` runs the app offscreen with these set, to see
    // the window without a display: size it to OMARCHY_LOOK_SIZE when given,
    // press the keys in OMARCHY_LOOK_KEYS through the window's Shortcuts,
    // save it once it has settled, and quit.
    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, key = QKeySequence(keys[i])] {
                for (QObject *shortcut : engine.rootObjects().constFirst()->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") == 0
                        && shortcut->property("enabled").toBool()
                        && QKeySequence(shortcut->property("sequence").toString()) == key) {
                        QMetaObject::invokeMethod(shortcut, "activated");
                        break;
                    }
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [&engine, shot] {
            if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()))
                window->grabWindow().save(shot);
            QCoreApplication::quit();
        });
    }

    return app.exec();
}
