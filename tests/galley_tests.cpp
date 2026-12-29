#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QSemaphore>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QFontMetricsF>
#include <QtTest>

#include <dlfcn.h>
#include <mutex>

#include <QClipboard>
#include <QMimeData>
#include <QProcess>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app.h"
#include "portalfilepicker.h"
#include "remote.h"
#include "theme.h"
#include "translator.h"

// Stand in for the ones in libc, to see in what order things reach the disk.
static std::mutex diskMutex;
static QStringList diskLog;
static void logDisk(const QString &what) {
    const std::lock_guard lock(diskMutex);
    diskLog << what;
}
extern "C" int fsync(int fd) {
    logDisk("sync " + QFile::symLinkTarget("/proc/self/fd/" + QString::number(fd)));
    return reinterpret_cast<int (*)(int)>(dlsym(RTLD_NEXT, "fsync"))(fd);
}
extern "C" int rename(const char *from, const char *to) noexcept {
    logDisk("rename " + QFile::decodeName(to));
    return reinterpret_cast<int (*)(const char *, const char *)>(dlsym(RTLD_NEXT, "rename"))(from, to);
}

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

QByteArray read(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("<unreadable>");
}

class FakePicker : public FilePicker {
public:
    QString savePath;
    void openFiles(const QString &) override {}
    void saveFile(const QString &, const QString &) override {
        if (!savePath.isEmpty())
            emit saveSelected(savePath);
    }
};

// A view and a document with this text, no window needed.
struct Editing {
    QTemporaryDir dir;
    Document document;
    EditorView view;
    explicit Editing(const QByteArray &text) : document(dir.path() + "/document") {
        write(dir.path() + "/file", text);
        document.open(dir.path() + "/file");
        view.setSize({600, 400});
        view.setDocument(&document);
    }
    QByteArray text() const { return document.text().bytes(); }
    void column(qint64 line1, qint64 cell1, qint64 line2, qint64 cell2) {
        Selection s;
        s.column = true;
        s.anchorLine = line1;
        s.anchorCell = cell1;
        s.caretLine = line2;
        s.caretCell = cell2;
        view.select(s);
    }
    void key(int key, Qt::KeyboardModifiers modifiers = {}, const QString &text = {}) {
        QKeyEvent press(QEvent::KeyPress, key, modifiers, text), release(QEvent::KeyRelease, key, modifiers, text);
        QCoreApplication::sendEvent(&view, &press);
        QCoreApplication::sendEvent(&view, &release);
    }
};

// Holds up background work, so a test can act before it is done.
class Held {
public:
    Held() : m_threads(QThreadPool::globalInstance()->maxThreadCount()) {
        QThreadPool::globalInstance()->waitForDone();
        QThreadPool::globalInstance()->setMaxThreadCount(1);
        QThreadPool::globalInstance()->start([this] { m_go.acquire(); });
    }
    ~Held() {
        m_go.release();
        QThreadPool::globalInstance()->waitForDone();
        QThreadPool::globalInstance()->setMaxThreadCount(m_threads);
    }

private:
    QSemaphore m_go;
    int m_threads;
};

// Runs in a second process: edits, then dies without a chance to clean up.
int crash(const QString &folder) {
    Workspace workspace(folder + "/state");
    workspace.restoreSession();
    Document *named = workspace.openPath(folder + "/named.txt");
    named->apply({{0, 3, "ONE"}}, Selection::at(3));
    named->apply({{3, 0, "!"}}, Selection::at(4));
    Document *untitled = workspace.newWith("never saved\n");
    untitled->apply({{0, 5, "NEVER"}}, Selection::at(5));
    ::kill(::getpid(), SIGKILL);
    return 0;
}

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. It walks the code a token at a time, so a string never hides a
// comment or the other way round, C++'s adjacent literals join, and QML's
// single quotes count. A text that isn't a literal can't be in a catalog.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                // The arguments after the text, to the call's closing parenthesis.
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

} // namespace

class GalleyTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void textMatchesASimpleModel() {
        // Random edits, compared with the same edits on a plain byte array.
        QRandomGenerator random(7);
        QByteArray model;
        for (int i = 0; i < 3000; ++i)
            model += random.bounded(12) == 0 ? "\n" : random.bounded(15) == 0 ? "\r\n" : QByteArray(1, char('a' + random.bounded(26)));
        Text text = Text::fromBytes(model);
        QList<std::pair<Text, QByteArray>> old;
        for (int round = 0; round < 4000; ++round) {
            const int pos = random.bounded(int(model.size()) + 1);
            const int removed = std::min<int>(random.bounded(30), int(model.size()) - pos);
            QByteArray with;
            for (int i = random.bounded(round % 500 == 0 ? 40000 : 25); i > 0; --i)
                with += random.bounded(8) == 0 ? '\n' : char('A' + random.bounded(26));
            model.replace(pos, removed, with);
            text.replace(pos, removed, with);
            QCOMPARE(text.size(), model.size());
            if (round % 50 == 0) {
                QCOMPARE(text.bytes(), model);
                old.append({text, model});
                const QList<QByteArray> lines = model.split('\n');
                QCOMPARE(text.lineCount(), lines.size());
                qint64 start = 0;
                for (int i = 0; i < lines.size(); ++i) {
                    if (i % 37 == 0) {
                        QCOMPARE(text.lineStart(i), start);
                        QCOMPARE(text.lineOf(start), i);
                        QCOMPARE(text.lineOf(start + lines[i].size()), i);
                    }
                    start += lines[i].size() + 1;
                }
            }
        }
        // Versions kept along the way never changed.
        for (const auto &[version, bytes] : old)
            QCOMPARE(version.bytes(), bytes);
    }

    void manyEditsMatchDoingThemOneByOne() {
        QRandomGenerator random(7);
        QByteArray model;
        for (int i = 0; i < 3000; ++i)
            model += "    line " + QByteArray::number(i) + (i % 7 ? "\n" : "\r\n");
        Text text = Text::fromBytes(model);
        for (int round = 0; round < 12; ++round) {
            // Few and many edits take different ways.
            const int spread = round % 3 == 0 ? 2000 : 40;
            std::vector<Edit> edits;
            for (qint64 pos = random.bounded(spread); pos < model.size(); pos += 1 + random.bounded(spread)) {
                Edit edit{pos, std::min<qint64>(random.bounded(6), model.size() - pos), {}};
                if (random.bounded(2))
                    edit.inserted = QByteArray("a\nbc\n").left(random.bounded(6));
                edits.push_back(edit);
                pos += edit.removed;
            }
            const Text before = text;
            const QByteArray was = model;
            text.replace(edits);
            for (auto it = edits.rbegin(); it != edits.rend(); ++it)
                model.replace(it->pos, it->removed, it->inserted);
            QCOMPARE(text.bytes(), model);
            QCOMPARE(before.bytes(), was);
            QCOMPARE(text.lineCount(), model.count('\n') + 1);
            for (int i = 0; i < 50; ++i) {
                const qint64 pos = random.bounded(int(model.size()) + 1);
                const qint64 line = model.left(pos).count('\n');
                QCOMPARE(text.lineOf(pos), line);
                QCOMPARE(text.lineStart(line), pos == 0 ? 0 : model.lastIndexOf('\n', pos - 1) + 1);
            }
        }
    }

    // Deleting something from every line once left a tree as deep as there
    // were lines, and the next edit took seconds.
    void theTreeStaysShallow() {
        constexpr int Lines = 5000;
        const Text whole = Text::fromBytes(QByteArray("    text\n").repeated(Lines));
        std::vector<Edit> edits;
        for (int i = 0; i < Lines; ++i)
            edits.push_back({i * 9, 4, {}});
        Text single = whole, bulk = whole;
        for (auto it = edits.rbegin(); it != edits.rend(); ++it)
            single.replace(it->pos, it->removed, it->inserted);
        bulk.replace(edits);
        QCOMPARE(single.bytes(), QByteArray("text\n").repeated(Lines));
        QCOMPARE(bulk.bytes(), single.bytes());
        // Around 30 for this many pieces.
        QVERIFY2(single.depth() < 100, qPrintable(QString::number(single.depth())));
        QVERIFY2(bulk.depth() < 100, qPrintable(QString::number(bulk.depth())));
    }

    void undoAndTheJournalReplayEverything() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/file", "one\ntwo\nthree\n"));
        QRandomGenerator random(3);
        QByteArray expected, atStart;
        std::vector<QByteArray> undone;
        {
            Document document(dir.path() + "/document");
            document.open(dir.path() + "/file");
            atStart = document.text().bytes();
            for (int i = 0; i < 600; ++i) {
                const int what = random.bounded(10);
                if (what == 0) {
                    document.undo();
                } else if (what == 1) {
                    document.redo();
                } else {
                    const qint64 pos = random.bounded(int(document.text().size()) + 1);
                    const qint64 removed = std::min<qint64>(random.bounded(4), document.text().size() - pos);
                    document.apply({{pos, removed, QByteArray::number(i)}}, Selection::at(pos), what > 5);
                }
            }
            expected = document.text().bytes();
        }
        Document restored(dir.path() + "/document");
        QVERIFY(restored.restore());
        QCOMPARE(restored.text().bytes(), expected);
        QVERIFY(restored.dirty());
        QCOMPARE(restored.path(), dir.path() + "/file");
        while (restored.canUndo())
            restored.undo();
        QCOMPARE(restored.text().bytes(), atStart);
        QVERIFY(!restored.dirty());
        // Nothing of this touched the file.
        QCOMPARE(read(dir.path() + "/file"), QByteArray("one\ntwo\nthree\n"));
    }

    void aKilledEditorLosesNothing() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/named.txt", "one\ntwo\n"));
        QProcess child;
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert("GALLEY_CRASH_IN", dir.path());
        child.setProcessEnvironment(environment);
        child.start(QCoreApplication::applicationFilePath());
        QVERIFY(child.waitForFinished());
        QCOMPARE(child.exitStatus(), QProcess::CrashExit);

        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        QStringList texts;
        for (int i = 0; i < workspace.count(); ++i) {
            texts << QString::fromUtf8(workspace.at(i)->text().bytes());
            QVERIFY(workspace.at(i)->dirty());
        }
        texts.sort();
        QCOMPARE(texts, QStringList({"NEVER saved\n", "ONE!\ntwo\n"}));
        QCOMPARE(read(dir.path() + "/named.txt"), QByteArray("one\ntwo\n"));
    }

    void aJournalCutShortKeepsWhatCameBefore() {
        QTemporaryDir dir;
        const QString folder = dir.path() + "/document";
        qint64 whole;
        {
            Document document(folder);
            document.apply({{0, 0, "kept"}}, Selection::at(4));
            whole = QFileInfo(folder + "/journal").size();
            document.apply({{4, 0, " lost"}}, Selection::at(9));
        }
        const qint64 all = QFileInfo(folder + "/journal").size();
        const QByteArray log = read(folder + "/journal");
        // Wherever a power failure cuts the last record, the rest is there.
        for (qint64 cut = whole; cut < all; cut += 5) {
            QVERIFY(write(folder + "/journal", log.left(cut)));
            Document document(folder);
            QVERIFY(document.restore());
            QCOMPARE(document.text().bytes(), QByteArray("kept"));
            document.apply({{4, 0, " on"}}, Selection::at(7));
            Document again(folder);
            QVERIFY(again.restore());
            QCOMPARE(again.text().bytes(), QByteArray("kept on"));
        }
    }

    void unsavedChangesSurviveTheFileChanging() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "mine\n"));
        {
            Document document(dir.path() + "/document");
            document.open(path);
            document.apply({{4, 0, " edited"}}, Selection::at(11));
        }
        QVERIFY(write(path, "theirs, and longer\n"));
        Document document(dir.path() + "/document");
        QVERIFY(document.restore());
        QCOMPARE(document.text().bytes(), QByteArray("mine edited\n"));
        QVERIFY(document.conflict());
        document.loadTheirs();
        QCOMPARE(document.text().bytes(), QByteArray("theirs, and longer\n"));
        QVERIFY(!document.dirty());
        document.undo(); // even that can be taken back
        QCOMPARE(document.text().bytes(), QByteArray("mine edited\n"));
        QVERIFY(document.dirty());
    }

    void savingKeepsTheBytesAndAsksAboutConflicts() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file";
        // Bytes that aren't UTF-8, and mixed line endings, come out as they went in.
        const QByteArray odd("a\xff\xfe\xc3\r\nb\n\x01\xc2\xa0\0z", 14);
        QVERIFY(write(path, odd));
        QFile::setPermissions(path, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        Document document(dir.path() + "/document");
        document.open(path);
        document.apply({{0, 0, "x"}}, Selection::at(1));
        QSignalSpy saved(&document, &Document::saved);
        document.save();
        QVERIFY(saved.wait());
        QCOMPARE(read(path), "x" + odd);
        QVERIFY(!document.dirty());
        QVERIFY(QFile::permissions(path) & QFile::ExeOwner);

        document.apply({{0, 1, "y"}}, Selection::at(1));
        QVERIFY(write(path, "someone else's\n"));
        QSignalSpy conflict(&document, &Document::saveConflict);
        document.save();
        QVERIFY(conflict.wait());
        QCOMPARE(read(path), QByteArray("someone else's\n"));
        document.save({}, true);
        QVERIFY(saved.wait());
        QCOMPARE(read(path), "y" + odd);
    }

    void savingKeepsTheFileTheSameFile() {
        QTemporaryDir dir;
        const auto edit = [&](const QString &path) {
            Document document(dir.path() + "/document");
            document.open(path);
            const qint64 size = document.text().size();
            document.apply({{0, size, "new\n"}}, Selection::at(0)); // shorter than it was
            QSignalSpy saved(&document, &Document::saved);
            document.save();
            const bool done = saved.wait() && !document.dirty();
            document.discard();
            return done;
        };
        const QByteArray old("something longer\n");
        const QString one = dir.path() + "/one", two = dir.path() + "/two";
        QVERIFY(write(one, old));
        QVERIFY(QFile::link("one", dir.path() + "/symbolic"));
        QVERIFY(edit(dir.path() + "/symbolic"));
        QVERIFY(QFileInfo(dir.path() + "/symbolic").isSymLink());
        QCOMPARE(read(one), QByteArray("new\n"));

        QVERIFY(write(one, old));
        QCOMPARE(::link(one.toUtf8(), two.toUtf8()), 0);
        QVERIFY(edit(one));
        QCOMPARE(read(two), QByteArray("new\n"));

        if (::geteuid() == 0)
            QSKIP("root may write to any folder");
        const QString folder = dir.path() + "/folder";
        QVERIFY(QDir().mkpath(folder) && write(folder + "/file", old));
        QCOMPARE(::chmod(folder.toUtf8(), 0555), 0);
        const bool done = edit(folder + "/file");
        ::chmod(folder.toUtf8(), 0755);
        QVERIFY(done);
        QCOMPARE(read(folder + "/file"), QByteArray("new\n"));
    }

    void pipesAreNotOpened() {
        QTemporaryDir dir;
        QCOMPARE(::mkfifo((dir.path() + "/pipe").toUtf8(), 0600), 0);
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        QVERIFY(!workspace.openPath(dir.path() + "/pipe")); // and doesn't wait for a writer
        QVERIFY(workspace.message().contains("not a regular file"));
    }

    void filesInMemoryKeepTheirRecoveryThere() {
        QTemporaryDir memory("/dev/shm/galley-XXXXXX"), dir;
        if (!memory.isValid())
            QSKIP("no /dev/shm");
        const QByteArray runtime = qgetenv("XDG_RUNTIME_DIR");
        const auto back = qScopeGuard([&] { qputenv("XDG_RUNTIME_DIR", runtime); });
        qputenv("XDG_RUNTIME_DIR", memory.path().toUtf8());
        const QString secret = memory.path() + "/secret", state = dir.path() + "/state";
        QVERIFY(write(secret, "hunter2\n"));
        const auto onDisk = [&] { return QDir(state + "/documents").entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(); };
        {
            Workspace workspace(state);
            workspace.restoreSession();
            Document *document = workspace.openPath(secret);
            document->apply({{0, 0, "x"}}, Selection::at(1));
            QVERIFY(document->folder().startsWith(memory.path()));
            QCOMPARE(onDisk(), 0);
        }
        Workspace workspace(state);
        workspace.restoreSession();
        QCOMPARE(workspace.count(), 1);
        Document *document = workspace.current();
        QCOMPARE(document->text().bytes(), QByteArray("xhunter2\n"));
        QCOMPARE(onDisk(), 0);
        // Saved to a disk, it is an ordinary document from then on.
        QSignalSpy saved(document, &Document::saved);
        document->save(dir.path() + "/plain", true);
        QVERIFY(saved.wait());
        document->apply({{0, 0, "y"}}, Selection::at(1));
        QVERIFY(document->folder().startsWith(state));
        Document again(document->folder());
        QVERIFY(again.restore());
        QCOMPARE(again.text().bytes(), QByteArray("yxhunter2\n"));
        QVERIFY(again.dirty());
    }

    void makefilesTakeTabs() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/Makefile", "A = b \\\n    c\n"));
        Document document(dir.path() + "/document");
        document.open(dir.path() + "/Makefile");
        QVERIFY(!document.softTabs);
        document.open(dir.path() + "/new.mk");
        QVERIFY(!document.softTabs);
    }

    void questionsAreAboutTheirDocument() {
        QTemporaryDir dir;
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        for (const QString name : {"a", "b", "c"}) {
            QVERIFY(write(dir.path() + "/" + name, "old\n"));
            workspace.openPath(dir.path() + "/" + name)->apply({{0, 0, "new "}}, Selection::at(0));
        }
        Document *b = workspace.at(1), *c = workspace.at(2);
        QSignalSpy close(&workspace, &Workspace::askToClose), overwrite(&workspace, &Workspace::askToOverwrite);
        {
            Held held;
            workspace.saveAndClose(workspace.at(0));
            workspace.close(1);
        }
        QTRY_COMPARE(workspace.count(), 2); // a is saved and gone, and the tabs have moved
        QCOMPARE(close.size(), 1);
        QCOMPARE(close[0][0].value<Document *>(), b);
        workspace.closeWithoutSaving(b);
        QCOMPARE(workspace.count(), 1);
        QCOMPARE(workspace.at(0), c);
        QCOMPARE(c->text().bytes(), QByteArray("new old\n"));
        workspace.closeWithoutSaving(b); // an answer that comes too late
        QCOMPARE(workspace.count(), 1);

        Document *d = workspace.openPath(dir.path() + "/b");
        d->apply({{0, 0, "mine "}}, Selection::at(0));
        workspace.setCurrentIndex(0);
        QVERIFY(write(dir.path() + "/c", "someone else's\n"));
        workspace.save();
        QTRY_COMPARE(overwrite.size(), 1);
        QCOMPARE(overwrite[0][0].value<Document *>(), c);
        workspace.setCurrentIndex(1); // as `galley b` does meanwhile
        workspace.saveAnyway(c);
        QTRY_COMPARE(read(dir.path() + "/c"), QByteArray("new old\n"));
        QCOMPARE(read(dir.path() + "/b"), QByteArray("old\n"));
        QTRY_VERIFY(!c->saving());
    }

    void aFileThatCouldNotBeReadIsNotSavedOver() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/large";
        const QByteArray bytes = QByteArray("some text\n").repeated(int(Document::LargeFile / 10 + 100));
        QVERIFY(write(path, bytes));
        Document document(dir.path() + "/document");
        QSignalSpy failed(&document, &Document::failed);
        {
            Held held;
            document.open(path);
            QVERIFY(QFile::rename(path, path + "-away"));
        }
        QTRY_COMPARE(failed.size(), 1);
        QVERIFY(!document.loading());
        QVERIFY(!document.editable());
        QCOMPARE(document.text().size(), 0);
        QVERIFY(QFile::rename(path + "-away", path));
        document.save();
        QCOMPARE(failed.size(), 2);
        QVERIFY(!document.saving());
        QVERIFY(read(path) == bytes);
        document.checkDisk(); // back again, so it loads after all
        QTRY_VERIFY(document.editable());
        QVERIFY(document.text().bytes() == bytes);

        // Opens, but every read of the first page fails.
        Document broken(dir.path() + "/broken");
        QSignalSpy unread(&broken, &Document::failed);
        broken.open("/proc/self/mem");
        QCOMPARE(unread.size(), 1);
        QVERIFY(!broken.editable());
    }

    void unreadableRecoveryFilesAreKept() {
        QTemporaryDir dir;
        const QString state = dir.path() + "/state", path = dir.path() + "/file";
        QVERIFY(write(path, "the file\n"));
        for (const QString id : {"named", "untitled"}) {
            QVERIFY(QDir().mkpath(state + "/documents/" + id));
            QVERIFY(write(state + "/documents/" + id + "/journal", "damaged"));
            // Large, so it is read in the background.
            QVERIFY(write(state + "/documents/" + id + "/base-0", QByteArray(Document::LargeFile + 1, 'x')));
        }
        QVERIFY(write(state + "/session.json", "{\"documents\":[{\"id\":\"named\",\"path\":\"" + path.toUtf8()
                                                   + "\"},{\"id\":\"untitled\"}]}"));
        Workspace workspace(state);
        workspace.restoreSession();
        QCOMPARE(workspace.count(), 2);
        QTRY_VERIFY(workspace.at(0)->editable() && workspace.at(1)->editable());
        QCOMPARE(workspace.at(0)->text().bytes(), QByteArray("the file\n"));
        QVERIFY(workspace.message().contains("unreadable-"));
        for (int i : {1, 0}) {
            workspace.at(i)->apply({{0, 0, "typed"}}, Selection::at(0));
            workspace.closeWithoutSaving(workspace.at(i));
        }
        for (const QString id : {"named", "untitled"}) {
            QCOMPARE(read(state + "/unreadable-" + id + "/journal"), QByteArray("damaged"));
            QCOMPARE(QFileInfo(state + "/unreadable-" + id + "/base-0").size(), Document::LargeFile + 1);
        }
    }

    void keepingMineIsNotSaving() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "old\n"));
        {
            Document document(dir.path() + "/document");
            document.open(path);
            document.apply({{0, 0, "mine "}}, Selection::at(0));
            QVERIFY(write(path, "someone else's\n"));
            document.checkDisk();
            QVERIFY(document.conflict());
            document.keepMine();
            document.undo();
            QCOMPARE(document.text().bytes(), QByteArray("old\n"));
            QVERIFY(document.dirty()); // the file holds something else
        }
        Document restored(dir.path() + "/document");
        QVERIFY(restored.restore());
        QCOMPARE(restored.text().bytes(), QByteArray("old\n"));
        QVERIFY(restored.dirty());
        QSignalSpy saved(&restored, &Document::saved);
        restored.save();
        QVERIFY(saved.wait());
        QVERIFY(!restored.dirty());
        QCOMPARE(read(path), QByteArray("old\n"));
    }

    void aFileChangedBackIsNoConflict() {
        Editing e("old\n");
        const QString path = e.dir.path() + "/file";
        e.document.apply({{0, 0, "mine "}}, Selection::at(0));
        QVERIFY(write(path, "theirs, longer\n"));
        e.document.checkDisk();
        QVERIFY(e.document.conflict());
        QVERIFY(write(path, "old\n"));
        e.document.checkDisk();
        QVERIFY(!e.document.conflict());
        QVERIFY(e.document.dirty());
        QCOMPARE(e.text(), QByteArray("mine old\n"));
        QSignalSpy saved(&e.document, &Document::saved);
        e.document.save(); // and without a question
        QVERIFY(saved.wait());
        QCOMPARE(read(path), QByteArray("mine old\n"));
        // Another change is one again.
        e.document.apply({{0, 0, "all "}}, Selection::at(0));
        QVERIFY(write(path, "other\n"));
        e.document.checkDisk();
        QVERIFY(e.document.conflict());
    }

    void aFileThatWasAwayIsNoticed() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/log";
        QVERIFY(write(path, "old\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        Document *document = workspace.openPath(path);
        QVERIFY(QFile::rename(path, path + ".1"));
        QTRY_VERIFY(document->dirty()); // the only copy now
        QTest::qWait(400);
        QVERIFY(write(path, "new, and longer\n"));
        QTRY_VERIFY(document->conflict());
        document->loadTheirs();
        QCOMPARE(document->text().bytes(), QByteArray("new, and longer\n"));
        QVERIFY(write(path, "and it is watched again\n"));
        QTRY_COMPARE(document->text().bytes(), QByteArray("and it is watched again\n"));
    }

    void wordsEndAtAnyPunctuation() {
        const auto steps = [](const QByteArray &text) {
            Editing e(text);
            QByteArrayList ahead, back;
            for (qint64 at = 0; at < text.size();) {
                e.key(Qt::Key_Right, Qt::ControlModifier);
                const qint64 to = e.document.selection.caret;
                ahead << text.mid(at, to - at);
                if (to <= at)
                    break;
                at = to;
            }
            for (qint64 at = text.size(); at > 0;) {
                e.key(Qt::Key_Left, Qt::ControlModifier);
                const qint64 to = e.document.selection.caret;
                back.prepend(text.mid(to, at - to));
                if (to >= at)
                    break;
                at = to;
            }
            return QList<QByteArrayList>{ahead, back};
        };
        QCOMPARE(steps("“hello”—world… next"), QList<QByteArrayList>({{"“", "hello", "”—", "world", "…", " next"},
                                                                     {"“", "hello", "”—", "world", "… ", "next"}}));
        QCOMPARE(steps("中文，日本。x"), QList<QByteArrayList>(2, {"中文", "，", "日本", "。", "x"}));
        QCOMPARE(steps("cafe\u0301\u00a0👩‍👩‍👧❤️ok"),
                 QList<QByteArrayList>({{"cafe\u0301", "\u00a0👩‍👩‍👧❤️", "ok"}, {"cafe\u0301\u00a0", "👩‍👩‍👧❤️", "ok"}}));
        QCOMPARE(steps("a\x80\xff" "b c"), QList<QByteArrayList>({{"a\x80\xff" "b", " c"}, {"a\x80\xff" "b ", "c"}}));
    }

    void loadingFromDiskWaitsForTheCommand() {
        Editing e("old\n");
        const QString path = e.dir.path() + "/file";
        e.document.apply({{0, 0, "mine "}}, Selection::at(0));
        QVERIFY(write(path, "theirs, longer\n"));
        e.document.checkDisk();
        QVERIFY(e.document.conflict());
        e.document.setLocked(true);
        e.document.loadTheirs();
        QCOMPARE(e.text(), QByteArray("mine old\n"));
        QVERIFY(e.document.dirty());
        QVERIFY(e.document.conflict());
        e.document.setLocked(false);
        // Nor is anything given up for a file that is gone.
        QVERIFY(QFile::rename(path, path + "-away"));
        e.document.loadTheirs();
        QCOMPARE(e.text(), QByteArray("mine old\n"));
        QVERIFY(e.document.dirty());
        QVERIFY(QFile::rename(path + "-away", path));
        e.document.loadTheirs();
        QCOMPARE(e.text(), QByteArray("theirs, longer\n"));
        QVERIFY(!e.document.dirty());
        QVERIFY(!e.document.conflict());
    }

    void aFullDiskDoesNotSpoilTheJournal() {
        QTemporaryDir dir;
        const QByteArray bytes(100000, 'a');
        QVERIFY(write(dir.path() + "/file", bytes));
        Document document(dir.path() + "/document");
        document.open(dir.path() + "/file");
        QSignalSpy failed(&document, &Document::recoveryFailed);
        // A limit on the size of files stands in for a disk that is full.
        const auto handler = ::signal(SIGXFSZ, SIG_IGN);
        rlimit before;
        QCOMPARE(::getrlimit(RLIMIT_FSIZE, &before), 0);
        const rlimit small{50000, before.rlim_max};
        QCOMPARE(::setrlimit(RLIMIT_FSIZE, &small), 0);
        document.apply({{0, 0, "x"}}, Selection::at(1));
        ::setrlimit(RLIMIT_FSIZE, &before);
        ::signal(SIGXFSZ, handler);
        QCOMPARE(failed.size(), 1);
        document.undo();
        document.apply({{0, 0, "precious "}}, Selection::at(9));
        QVERIFY(write(dir.path() + "/file", "changed")); // no help from the original
        Document restored(dir.path() + "/document");
        QVERIFY(restored.restore());
        QCOMPARE(restored.text().bytes(), "precious " + bytes);
    }

    void cleanDocumentsFollowTheFile() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "one\ntwo\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        Document *document = workspace.openPath(path);
        QCOMPARE(workspace.count(), 1); // the blank tab made way
        document->selection = Selection::at(7);
        QVERIFY(write(path, "zero\none\ntwo\n"));
        QTRY_COMPARE(document->text().bytes(), QByteArray("zero\none\ntwo\n"));
        QCOMPARE(document->selection.caret, 12);
        QVERIFY(!document->dirty());
        // Gone from disk: the text here is the only copy left.
        QFile::remove(path);
        QTRY_VERIFY(document->dirty());
    }

    void largeFilesLoadBesideTheWindow() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/large";
        QByteArray bytes;
        for (int i = 0; bytes.size() < Document::LargeFile + 1000; ++i)
            bytes += "line " + QByteArray::number(i) + "\n";
        QVERIFY(write(path, bytes));
        {
            Document document(dir.path() + "/document");
            QSignalSpy loaded(&document, &Document::loaded);
            document.open(path);
            QVERIFY(document.loading());
            QVERIFY(document.text().size() > 0); // the beginning is there at once
            document.apply({{0, 0, "no"}}, Selection::at(0));
            QVERIFY(document.text().at(0) == 'l'); // and can't be edited yet
            QVERIFY(loaded.wait());
            QVERIFY(document.text().bytes() == bytes);
            document.apply({{5, 1, "ZERO"}}, Selection::at(9));
        }
        QVERIFY(write(path, "replaced")); // the recovery copy stands alone
        Document restored(dir.path() + "/document");
        QSignalSpy loaded(&restored, &Document::loaded);
        QVERIFY(restored.restore());
        QVERIFY(loaded.count() > 0 || loaded.wait());
        QVERIFY(restored.text().bytes() == bytes.replace(5, 1, "ZERO"));
        QVERIFY(restored.conflict());
    }

    void columnsSelectTypeAndDelete() {
        Editing e("alpha 1\nbe 2\n\ngamma 3\n");
        e.column(0, 1, 3, 3);
        QCOMPARE(e.view.selectedText(), QByteArray("lp\ne \n\nam"));
        // Typing goes in every row, reaching past the end of short lines.
        e.key(Qt::Key_X, {}, "X");
        QCOMPARE(e.text(), QByteArray("aXha 1\nbX2\n X\ngXma 3\n"));
        e.key(Qt::Key_Y, {}, "Y");
        QCOMPARE(e.text(), QByteArray("aXYha 1\nbXY2\n XY\ngXYma 3\n"));
        e.key(Qt::Key_Backspace);
        QCOMPARE(e.text(), QByteArray("aXha 1\nbX2\n X\ngXma 3\n"));
        e.view.undo(); // the typing is one step
        QCOMPARE(e.text(), QByteArray("alpha 1\nbe 2\n\ngamma 3\n"));
        QVERIFY(e.view.columnMode());
        QCOMPARE(e.view.selectedText(), QByteArray("lp\ne \n\nam"));
        e.key(Qt::Key_Delete);
        QCOMPARE(e.text(), QByteArray("aha 1\nb2\n\ngma 3\n"));
    }

    void columnsCountCellsNotBytes() {
        Editing e("\tx\nä€ü|\n12345\n");
        e.document.tabSize = 4;
        e.column(1, 1, 2, 3);
        QCOMPARE(e.view.selectedText(), QByteArray("€ü\n23"));
        e.column(0, 4, 2, 5);
        QCOMPARE(e.view.selectedText(), QByteArray("x\n\n5"));
    }

    void charactersSitOnTheGrid() {
        // Columns are drawn by cell and text by the shaper: they must agree,
        // to well under a pixel at the end of a long line, on any screen.
        for (const double ratio : {1.0, 1.25, 1.5, 1.6, 2.0})
            for (const double size : {11.0, 14.0, 17.0}) {
                const TypeMetrics metrics = TypeMetrics::make({}, size, 1.35, true, ratio, 4);
                const ShapedLine line(QByteArray(200, 'x'), metrics);
                QVERIFY(std::abs(line.xAt(200) - 200 * metrics.cell) < 0.5);
                const ShapedLine tabbed("\tx => y", metrics);
                QVERIFY(std::abs(tabbed.xAt(1) - 4 * metrics.cell) < 0.1);
                QVERIFY(std::abs(tabbed.xAt(7) - 10 * metrics.cell) < 0.2);
            }
    }

    void monospaceFontsAreMeasured() {
        Fonts fonts;
        const QStringList found = fonts.monospace();
        for (const QString &family : found) {
            const QFontMetricsF metrics{QFont(family)};
            QVERIFY2(std::abs(metrics.horizontalAdvance('i') - metrics.horizontalAdvance('W')) < 0.1, qPrintable(family));
        }
        QVERIFY(!found.contains("Monospace", Qt::CaseInsensitive));
        QCOMPARE(fonts.monospace(), found);
    }

    void invisiblesAreMarkedWhereTheyAre() {
        const TypeMetrics metrics = TypeMetrics::make({}, 14, 1.35, true, 1, 4);
        const auto marks = [&](const QByteArray &bytes, const QByteArray &ending, bool grid = false) {
            const ShapedLine line(bytes, metrics);
            QStringList found;
            const auto shown = ShapedLine::invisibles(bytes, ending, grid ? nullptr : &line, metrics, Qt::red);
            for (const auto &run : shown->runs())
                found << QString::number(run.x / metrics.cell, 'f', 1) + run.layout->text();
            found.sort();
            return found;
        };
        QCOMPARE(marks("plain", {}), QStringList());
        QCOMPARE(marks("", "\n"), QStringList{"0.0¬"});
        QCOMPARE(marks("a b  c", "\r\n"), (QStringList{"1.0· ··", "6.0␍¬"}));
        QCOMPARE(marks("\ta\tb", "\n"), (QStringList{"0.0→", "5.0→", "9.0¬"}));
        // On a grid a tab is one cell.
        QCOMPARE(marks("\ta b", "\n", true), (QStringList{"0.0→", "2.0·", "4.0¬"}));
        QCOMPARE(marks("a\u00a0b", {}), QStringList{"1.0°"});
        QCOMPARE(marks("ab\u200bcd", {}), QStringList{"1.5¦"});
        QCOMPARE(marks("👩\u200d💻", {}), QStringList());
        // Each one without width stands out in its own color.
        const auto two = ShapedLine::invisibles("a\u200bb\u200bc", {}, nullptr, metrics, Qt::red);
        QCOMPARE(two->runs().size(), size_t(2));
        for (const auto &run : two->runs()) {
            const auto formats = run.layout->formats();
            QCOMPARE(formats.size(), 1);
            QCOMPARE(formats[0].start, 0);
            QCOMPARE(formats[0].length, 1);
            QCOMPARE(formats[0].format.foreground().color(), QColor(Qt::red));
        }
    }

    void aSelectionTurnsIntoAColumnAndBack() {
        Editing e("abcd\nefgh\n");
        e.view.select(Selection::range(1, 8));
        // Alt alone does nothing: the desktop's own shortcuts look like that.
        e.key(Qt::Key_Alt, Qt::AltModifier);
        QVERIFY(!e.view.columnMode());
        e.view.toggleColumn();
        QVERIFY(e.view.columnMode());
        QCOMPARE(e.view.selectedText(), QByteArray("bc\nfg"));
        e.view.toggleColumn();
        QVERIFY(!e.view.columnMode());
        QCOMPARE(e.view.selectedText(), QByteArray("bcd\nefg"));
        e.view.select(Selection::at(1));
        e.key(Qt::Key_Down, Qt::AltModifier | Qt::ShiftModifier);
        e.key(Qt::Key_Right, Qt::AltModifier | Qt::ShiftModifier);
        QCOMPARE(e.view.selectedText(), QByteArray("b\nf"));
    }

    void textIsCarriedAndDropped() {
        Editing e("one two three\n");
        e.view.carry({4, 8}, 0, false);
        QCOMPARE(e.text(), QByteArray("two one three\n"));
        QCOMPARE(e.view.selectedText(), QByteArray("two "));
        e.view.undo(); // one step
        QCOMPARE(e.text(), QByteArray("one two three\n"));
        e.view.carry({0, 4}, 8, false);
        QCOMPARE(e.text(), QByteArray("two one three\n"));
        QCOMPARE(e.view.selectedText(), QByteArray("one "));
        e.view.carry({4, 8}, 6, false); // onto itself
        QCOMPARE(e.text(), QByteArray("two one three\n"));
        e.view.carry({4, 8}, 0, true);
        QCOMPARE(e.text(), QByteArray("one two one three\n"));

        // From another window, at the place under the mouse.
        e.view.select(Selection::at(0));
        const QRectF start = e.view.inputMethodQuery(Qt::ImCursorRectangle).toRectF();
        QMimeData text;
        text.setText("new ");
        QDropEvent drop(start.center(), Qt::CopyAction, &text, Qt::LeftButton, {});
        QCoreApplication::sendEvent(&e.view, &drop);
        QVERIFY(drop.isAccepted());
        QCOMPARE(e.text(), QByteArray("new one two one three\n"));

        // Files are opened, not put in the text.
        QSignalSpy files(&e.view, &EditorView::urlsDropped);
        QMimeData urls;
        urls.setUrls({QUrl::fromLocalFile("/etc/hostname")});
        QDropEvent open(start.center(), Qt::CopyAction, &urls, Qt::LeftButton, {});
        QCoreApplication::sendEvent(&e.view, &open);
        QCOMPARE(files.size(), 1);
        QCOMPARE(e.text(), QByteArray("new one two one three\n"));
    }

    void pressingOnTheSelectionPutsTheCaretThere() {
        Editing e("one two three\n");
        e.view.select(Selection::at(5));
        const QPointF at = e.view.inputMethodQuery(Qt::ImCursorRectangle).toRectF().center();
        e.view.select(Selection::range(4, 8));
        const auto send = [&](QEvent::Type type, Qt::MouseButtons held) {
            QMouseEvent event(type, at, at, Qt::LeftButton, held, {});
            QCoreApplication::sendEvent(&e.view, &event);
        };
        send(QEvent::MouseButtonPress, Qt::LeftButton);
        QCOMPARE(e.view.selectedText(), QByteArray("two ")); // it may be dragged
        send(QEvent::MouseButtonRelease, {});
        QVERIFY(!e.view.hasSelection());
        QCOMPARE(e.document.selection.caret, 5);
    }

    void charactersAreCountedNotBytes() {
        Editing e("h\xc3\xa9\xc3\xa9\r\n");
        e.view.selectAll();
        QCOMPARE(e.view.selectedBytes(), 7);
        QCOMPARE(e.view.selectedCharacters(), 4);
    }

    void indentationCanBeChosen() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/file", "a\n  b\n"));
        {
            Workspace workspace(dir.path() + "/state");
            workspace.restoreSession();
            Document *document = workspace.openPath(dir.path() + "/file");
            QVERIFY(document->softTabs);
            QCOMPARE(document->tabSize, 2);
            document->chooseIndent(-8);
            QVERIFY(!document->softTabs);
            QCOMPARE(document->tabSize, 8);
        }
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        Document *document = workspace.current();
        QCOMPARE(document->chosenIndent(), -8); // kept with the tab
        QVERIFY(!document->softTabs);
        QCOMPARE(document->tabSize, 8);
        document->chooseIndent(0);
        QVERIFY(document->softTabs);
        QCOMPARE(document->tabSize, 2);
        QVERIFY(!document->dirty());
    }

    void tabsWithOneNameSayWhereTheyAre() {
        QTemporaryDir dir;
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        for (const QString folder : {"/x/a", "/y/a", "/y/b"}) {
            QVERIFY(QDir().mkpath(dir.path() + folder));
            QVERIFY(write(dir.path() + folder + "/main.py", "\n"));
        }
        const auto place = [&](int row) { return workspace.data(workspace.index(row), Workspace::PlaceRole).toString(); };
        workspace.openPath(dir.path() + "/x/a/main.py");
        QCOMPARE(place(0), QString());
        workspace.openPath(dir.path() + "/y/b/main.py");
        QCOMPARE(place(0), QString("a"));
        QCOMPARE(place(1), QString("b"));
        workspace.openPath(dir.path() + "/y/a/main.py");
        QCOMPARE(place(0), QString("x/a"));
        QCOMPARE(place(2), QString("y/a"));
        workspace.close(2);
        workspace.close(1);
        QCOMPARE(place(0), QString());
    }

    void closedFilesOpenAgain() {
        QTemporaryDir dir;
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        for (const QString name : {"/a", "/b", "/c"}) {
            QVERIFY(write(dir.path() + name, "text\n"));
            workspace.openPath(dir.path() + name);
        }
        for (int i = 0; i < 3; ++i)
            workspace.close(0);
        QVERIFY(QFile::remove(dir.path() + "/c")); // passed over
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->path(), dir.path() + "/b");
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->path(), dir.path() + "/a");
        workspace.reopenClosed();
        QCOMPARE(workspace.count(), 2);
    }

    void quietTextCanBeRead() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "background = \"#1a1b26\"\nforeground = \"#a9b1d6\"\n"
                                                         "dark_foreground = \"#565f89\"\nlighter_background = \"#24283b\"\n"));
        Theme theme(dir.path());
        const auto luminance = [](const QColor &c) {
            const auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
            return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
        };
        const QColor quiet = theme.secondaryForeground();
        QVERIFY((luminance(quiet) + .05) / (luminance(QColor("#24283b")) + .05) >= 4.45);
        QVERIFY(luminance(quiet) < luminance(theme.foreground()));
    }

    void textFollowsTheDesktopsSize() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.textScale(), 1.0);
        QVERIFY(write(dir.path() + "/shell.toml", "[bar]\nbase-size = 40\n[font]\nbase-size = 18 # large\n"));
        QTRY_COMPARE(theme.textScale(), 1.5);

        Settings settings(dir.path() + "/galley.conf");
        QCOMPARE(settings.fontSize(), 14.0);
        settings.setTextScale(1.5);
        QCOMPARE(settings.fontSize(), 21.0);
        QVERIFY(write(dir.path() + "/own.conf", "[font]\nsize=10\n"));
        Settings own(dir.path() + "/own.conf");
        own.setTextScale(1.5);
        QCOMPARE(own.fontSize(), 10.0);
    }

    void holdingAltShowsACrosshair() {
        Editing e("abcd\n");
        const auto send = [&](QEvent::Type type) {
            QKeyEvent event(type, Qt::Key_Alt, Qt::AltModifier);
            QCoreApplication::sendEvent(&e.view, &event);
        };
        const auto hover = [&](double x, Qt::KeyboardModifiers modifiers) {
            QHoverEvent event(QEvent::HoverMove, {x, 10}, {x, 10}, {x, 9}, modifiers);
            QCoreApplication::sendEvent(&e.view, &event);
        };
        hover(200, {});
        QCOMPARE(e.view.cursor().shape(), Qt::IBeamCursor);
        send(QEvent::KeyPress);
        QCOMPARE(e.view.cursor().shape(), Qt::CrossCursor);
        hover(201, Qt::AltModifier);
        QCOMPARE(e.view.cursor().shape(), Qt::CrossCursor);
        send(QEvent::KeyRelease);
        QCOMPARE(e.view.cursor().shape(), Qt::IBeamCursor);
        // Alt+Tab: the release never arrives.
        send(QEvent::KeyPress);
        QFocusEvent leave(QEvent::FocusOut);
        QCoreApplication::sendEvent(&e.view, &leave);
        QCOMPARE(e.view.cursor().shape(), Qt::IBeamCursor);
        hover(5, Qt::AltModifier); // line numbers select lines, never columns
        QCOMPARE(e.view.cursor().shape(), Qt::ArrowCursor);
    }

    void columnsPasteAsColumns() {
        Editing e("ab|\ncd|\nx");
        e.column(0, 0, 1, 2);
        e.view.copy();
        e.view.select(Selection::at(9)); // the end of the last, short line
        e.view.paste();
        QCOMPARE(e.text(), QByteArray("ab|\ncd|\nxab\n cd"));
        e.view.undo();
        QCOMPARE(e.text(), QByteArray("ab|\ncd|\nx"));
        // Ordinary lines pasted on a column go one to a row.
        QGuiApplication::clipboard()->setText("1\n22");
        e.column(0, 2, 1, 2);
        e.view.paste();
        QCOMPARE(e.text(), QByteArray("ab1 |\ncd22|\nx"));
    }

    void columnsStepBackOverWideCharacters() {
        for (const auto &[bytes, cell, after] : {std::tuple{"\tx\n\tx\n", 4, "yx\nyx\n"}, {"漢x\n漢x\n", 2, "yx\nyx\n"},
                                                 {"abx\nabx\n", 2, "ayx\nayx\n"}}) {
            Editing e(bytes);
            e.column(0, cell, 1, cell);
            e.key(Qt::Key_Backspace);
            e.key(Qt::Key_Y, {}, "y");
            QCOMPARE(e.text(), QByteArray(after));
        }
    }

    void anyCharacterCanBeTyped() {
        Editing e("");
        for (const QString &text : {QString("é"), QString("😀"), QString(QChar(0xe0b0)), QString("\x1b"), QString("\x7f")})
            e.key(0, {}, text);
        QCOMPARE(e.text(), QByteArray("é😀\uE0B0"));
    }

    void aWholeLineIsIndentedAndMovedWhole() {
        Editing e("aaa\nbbb\nccc");
        e.view.select(Selection::range(0, 4));
        e.view.moveLines(1);
        QCOMPARE(e.view.selectedText(), QByteArray("aaa\n"));
        e.view.duplicate();
        QCOMPARE(e.text(), QByteArray("bbb\naaa\naaa\nccc"));
        e.view.moveLines(1); // to the end, where there is no newline
        QCOMPARE(e.text(), QByteArray("bbb\naaa\nccc\naaa"));
        QCOMPARE(e.view.selectedText(), QByteArray("aaa"));
        e.view.moveLines(-1);
        QCOMPARE(e.text(), QByteArray("bbb\naaa\naaa\nccc"));
        e.document.softTabs = true;
        e.document.tabSize = 4;
        e.view.select(Selection::range(4, 0));
        e.key(Qt::Key_Tab);
        QCOMPARE(e.text(), QByteArray("    bbb\naaa\naaa\nccc"));
        e.key(Qt::Key_Backtab, Qt::ShiftModifier);
        QCOMPARE(e.text(), QByteArray("bbb\naaa\naaa\nccc"));
    }

    void aPastedColumnLeavesTheCaretAfterIt() {
        const auto after = [](const QByteArray &text, qint64 line, qint64 cell, qint64 rows, int pastes) {
            Editing e(text);
            e.document.tabSize = 4;
            e.column(0, 0, 1, 2);
            e.view.copy();
            if (rows)
                e.column(line, cell, line + rows - 1, cell);
            else
                e.view.select(Selection::at(e.document.text().lineStart(line) + cell));
            for (int i = 0; i < pastes; ++i)
                e.view.paste();
            e.key(0, {}, "-");
            const QByteArray typed = e.text();
            e.view.undo(); // the typing alone, and then each paste
            for (int i = 0; i < pastes; ++i)
                e.view.undo();
            return e.text() == text ? typed : "not undone: " + e.text();
        };
        QCOMPARE(after("ab\ncd\n1\n2\n", 2, 0, 0, 1), QByteArray("ab\ncd\nab-1\ncd-2\n"));
        QCOMPARE(after("ab\ncd\n1\n2\n", 2, 0, 2, 2), QByteArray("ab\ncd\nabab-1\ncdcd-2\n"));
        // Of unequal length, at the end of the lines, and past the last one.
        QCOMPARE(after("ab\nc\nx\ny", 2, 1, 0, 1), QByteArray("ab\nc\nxab-\nyc -"));
        QCOMPARE(after("ab\ncd\nx", 2, 1, 0, 2), QByteArray("ab\ncd\nxabab-\n cdcd-"));
        // Beside a tab that the column goes through.
        QCOMPARE(after("ab\ncd\nabcdef\n\tfoo\n", 2, 3, 2, 2), QByteArray("ab\ncd\nabcabab-def\n\tcdcd-foo\n"));
        // What a command puts there is selected, for the next one.
        Editing e("b\na\n");
        e.column(0, 0, 1, 1);
        e.view.replaceSelectionOrAll("a\nb\n");
        QCOMPARE(e.view.selectedText(), QByteArray("a\nb"));
    }

    void aColumnThroughATabKeepsItsOrder() {
        for (const int cell : {1, 2, 3}) {
            Editing e("abcdef\n\tfoo()\nabcdef\n");
            e.document.tabSize = 4;
            e.column(0, cell, 2, cell);
            for (const char c : QByteArray("xyz"))
                e.key(0, {}, QString(QChar(c)));
            const QByteArray row = QByteArray("abcdef").insert(cell, "xyz");
            const QByteArray tabbed = cell < 2 ? "xyz\tfoo()" : "\txyzfoo()";
            QCOMPARE(e.text(), row + "\n" + tabbed + "\n" + row + "\n");
            for (int i = 0; i < 3; ++i)
                e.key(Qt::Key_Backspace);
            QCOMPARE(e.text(), QByteArray("abcdef\n\tfoo()\nabcdef\n"));
        }
        // A tab deleted in one row leaves the others where they are.
        Editing e("abcdef\n\tfoo\nabcdef\n");
        e.document.tabSize = 4;
        e.column(0, 4, 2, 4);
        e.key(Qt::Key_Backspace);
        e.key(Qt::Key_Backspace);
        QCOMPARE(e.text(), QByteArray("abef\nfoo\nabef\n"));
        e.view.undo();
        QCOMPARE(e.text(), QByteArray("abcdef\n\tfoo\nabcdef\n"));
        // Ordinary carets do join lines.
        e.view.select(Selection::at(7));
        e.key(Qt::Key_Backspace);
        QCOMPARE(e.text(), QByteArray("abcdef\tfoo\nabcdef\n"));
    }

    void movingLinesKeepsTheirEndings() {
        Editing e("a\nb\r\nc\nd");
        e.view.goToLine(2);
        e.view.moveLines(1);
        QCOMPARE(e.text(), QByteArray("a\nc\r\nb\nd"));
        e.view.moveLines(-1);
        QCOMPARE(e.text(), QByteArray("a\nb\r\nc\nd"));
        QCOMPARE(e.document.selection.caret, 2);
    }

    void theCaretStaysBetweenCharacters() {
        Editing e("abc\n");
        e.view.select(Selection::at(1));
        e.view.replaceSelectionOrAll("é\n");
        e.key(Qt::Key_X, {}, "x");
        QCOMPARE(e.text(), QByteArray("xé\n"));
        const Text text = Text::fromBytes("a\x80\x80é😀");
        QCOMPARE(text.characterStart(2), 2); // not part of any
        QCOMPARE(text.characterStart(4), 3);
        QCOMPARE(text.characterStart(8), 5);
        QCOMPARE(text.characterStart(9), 9);
    }

    void settingsKeepWhatPeopleWrote() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/conf/galley.conf";
        {
            Settings settings(path);
            settings.zoom(1);
            QCOMPARE(settings.fontSize(), 15.0);
        }
        QCOMPARE(read(path), QByteArray("[view]\nzoom=1\n"));
        QVERIFY(write(path, "# mine\n[font]\n; for the laptop\nsize = 12 ; small\nligatures=false\n\n[other]\nsize=1\n"));
        {
            Settings settings(path);
            QCOMPARE(settings.fontSize(), 12.0);
            settings.zoom(1);
            settings.zoom(1);
            settings.setInvisibles(true);
        }
        QCOMPARE(read(path), QByteArray("# mine\n[font]\n; for the laptop\nsize = 12 ; small\nligatures=false\n\n[other]\nsize=1\n"
                                        "\n[view]\ninvisibles=true\nzoom=2\n"));
        {
            Settings again(path);
            QCOMPARE(again.fontSize(), 14.0);
            QVERIFY(again.invisibles());
            QVERIFY(!again.ligatures());
            // Back to the size in the file, also after going past the smallest.
            again.zoom(0);
            QCOMPARE(again.fontSize(), 12.0);
            for (int i = 0; i < 10; ++i)
                again.zoom(-1);
            QCOMPARE(again.fontSize(), 6.0);
            again.zoom(1);
            QCOMPARE(again.fontSize(), 7.0);
        }
        // A name with characters that mean something in the file.
        for (const QString &family : {QString("Odd; \"Mono\", 2"), QString("Plain Mono"), QString()}) {
            Settings(path).setFontFamily(family);
            QCOMPARE(Settings(path).fontFamily(), family);
            QCOMPARE(Settings(path).fontSize(), 7.0);
        }
        QVERIFY(read(path).contains("\nfamily=\n"));
        QCOMPARE(Settings::withValue("[font]\r\nfamily=x\r\n\r\n[view]\r\n", "font", "size", "9"),
                 QByteArray("[font]\r\nfamily=x\r\nsize=9\r\n\r\n[view]\r\n"));
    }

    void pastingKeepsTheBytes() {
        Editing e("x\xe9y\n");
        e.view.selectAll();
        e.view.cut();
        e.view.paste();
        QCOMPARE(e.text(), QByteArray("x\xe9y\n"));
    }

    void editingKeys() {
        Editing e("    one\n    two\n");
        e.view.select(Selection::at(7));
        e.key(Qt::Key_Return);
        QCOMPARE(e.text(), QByteArray("    one\n    \n    two\n"));
        e.key(Qt::Key_Backspace); // a whole soft tab
        QCOMPARE(e.text(), QByteArray("    one\n\n    two\n"));
        e.view.selectAll();
        e.key(Qt::Key_Backtab, Qt::ShiftModifier);
        QCOMPARE(e.text(), QByteArray("one\n\ntwo\n"));
        e.view.select(Selection::at(0));
        e.view.moveLines(1);
        QCOMPARE(e.text(), QByteArray("\none\ntwo\n"));
        e.view.moveLines(1);
        QCOMPARE(e.text(), QByteArray("\ntwo\none\n"));
        e.view.duplicate();
        QCOMPARE(e.text(), QByteArray("\ntwo\none\none\n"));
        while (e.document.canUndo())
            e.view.undo();
        QCOMPARE(e.text(), QByteArray("    one\n    two\n"));
        QVERIFY(!e.document.dirty());
    }

    void movingStepsOverWholeCharacters() {
        // A family emoji is one character of 25 bytes; e and its accent are one.
        const QByteArray family = "\U0001F468\u200D\U0001F469\u200D\U0001F467";
        Editing e(family + "e\u0301z\r\nnext");
        e.key(Qt::Key_Right);
        QCOMPARE(e.document.selection.caret, family.size());
        e.key(Qt::Key_Right);
        QCOMPARE(e.document.selection.caret, family.size() + 3);
        e.key(Qt::Key_Right);
        e.key(Qt::Key_Right); // both halves of \r\n
        QCOMPARE(e.document.selection.caret, family.size() + 6);
        e.key(Qt::Key_Left);
        QCOMPARE(e.document.selection.caret, family.size() + 4);
    }

    static void click(EditorView &view, const QPointF &at, Qt::KeyboardModifiers modifiers = {}, const QPointF &to = {-1, -1}) {
        const auto send = [&](QEvent::Type type, const QPointF &p, Qt::MouseButton button, Qt::MouseButtons buttons) {
            QMouseEvent event(type, p, p, p, button, buttons, modifiers);
            QCoreApplication::sendEvent(&view, &event);
        };
        send(QEvent::MouseButtonPress, at, Qt::LeftButton, Qt::LeftButton);
        if (to.x() >= 0)
            send(QEvent::MouseMove, to, Qt::NoButton, Qt::LeftButton);
        send(QEvent::MouseButtonRelease, to.x() >= 0 ? to : at, Qt::LeftButton, {});
    }
    // The middle of the row a position is on, where a click puts the caret.
    static QPointF pointOf(EditorView &view, qint64 pos) {
        const Selection kept = view.document()->selection;
        view.select(Selection::at(pos));
        const QRectF caret = view.inputMethodQuery(Qt::ImCursorRectangle).toRectF();
        view.select(kept);
        return {caret.x() + 1, caret.center().y()};
    }

    void columnsComeApartIntoCarets() {
        Editing e("one\ntwo\nthree\n");
        e.column(0, 1, 2, 1);
        e.key(Qt::Key_Right);
        QCOMPARE(e.view.carets(), 3);
        QVERIFY(!e.view.columnMode());
        e.key(Qt::Key_X, {}, "x");
        QCOMPARE(e.text(), QByteArray("onxe\ntwxo\nthxree\n"));
        e.key(Qt::Key_End);
        e.key(Qt::Key_Y, {}, "y");
        QCOMPARE(e.text(), QByteArray("onxey\ntwxoy\nthxreey\n"));
        e.key(Qt::Key_Home);
        e.key(Qt::Key_Return);
        QCOMPARE(e.text(), QByteArray("\nonxey\n\ntwxoy\n\nthxreey\n"));
        e.view.undo();
        QCOMPARE(e.view.carets(), 3);
        e.key(Qt::Key_End);
        e.key(Qt::Key_Backspace, Qt::ControlModifier);
        QCOMPARE(e.text(), QByteArray("\n\n\n"));
        while (e.document.canUndo())
            e.view.undo();
        QCOMPARE(e.text(), QByteArray("one\ntwo\nthree\n"));
        // A selected column keeps each row's part.
        e.column(0, 0, 1, 2);
        e.key(Qt::Key_End, Qt::ControlModifier); // all of them meet at the end
        QCOMPARE(e.view.carets(), 1);
        QCOMPARE(e.document.selection.caret, 14);
    }

    void caretsAreAddedAndTakenAway() {
        Editing e("one two one\none\n");
        click(e.view, pointOf(e.view, 0));
        click(e.view, pointOf(e.view, 4), Qt::ControlModifier);
        click(e.view, pointOf(e.view, 12), Qt::ControlModifier);
        QCOMPARE(e.view.carets(), 3);
        e.key(Qt::Key_X, {}, "-");
        QCOMPARE(e.text(), QByteArray("-one -two one\n-one\n"));
        click(e.view, pointOf(e.view, 6), Qt::ControlModifier); // on the second
        QCOMPARE(e.view.carets(), 2);
        // Dragging adds a selection, and swallows what it runs over.
        click(e.view, pointOf(e.view, 5), Qt::ControlModifier, pointOf(e.view, 9));
        QCOMPARE(e.view.carets(), 3);
        QCOMPARE(e.view.selectedText(), QByteArray("\n-two\n"));
        click(e.view, pointOf(e.view, 13), Qt::ControlModifier, pointOf(e.view, 0));
        QCOMPARE(e.view.carets(), 2);
        QCOMPARE(e.view.selectedText(), QByteArray("-one -two one\n"));
        click(e.view, pointOf(e.view, 3));
        QCOMPARE(e.view.carets(), 1);
        e.view.undo();

        // The word, then the next ones like it.
        e.view.select(Selection::at(1));
        e.view.selectNext();
        QCOMPARE(e.view.selectedText(), QByteArray("one"));
        e.view.selectNext();
        e.view.selectNext();
        e.view.selectNext(); // there are no more
        QCOMPARE(e.view.selectedText(), QByteArray("one\none\none"));
        const auto tapShift = [&] { e.key(Qt::Key_Shift, Qt::ShiftModifier); };
        tapShift();
        QCOMPARE(e.view.carets(), 3);
        tapShift();
        QCOMPARE(e.view.carets(), 2);
        tapShift(); // the first of the next two
        QCOMPARE(e.view.carets(), 2);
        e.key(Qt::Key_X, {}, "1");
        QCOMPARE(e.text(), QByteArray("1 two 1\none\n"));
        e.view.deselectLast();
        QCOMPARE(e.view.carets(), 1);
        QCOMPARE(e.document.selection.caret, 1); // the first of the carets stays
        e.view.undo();
        QCOMPARE(e.view.selectedText(), QByteArray("one\none"));
        e.key(Qt::Key_Escape);
        QCOMPARE(e.view.carets(), 1);
    }

    void caretsCutPasteTabAndDuplicate() {
        Editing e("aa bb cc\n1\n22\n333\n");
        e.view.selectAllOf({{0, 2}, {6, 8}, {3, 5}}); // in any order
        e.view.cut();
        QCOMPARE(e.text(), QByteArray("  \n1\n22\n333\n"));
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("aa\nbb\ncc"));
        e.column(1, 0, 3, 0);
        e.key(Qt::Key_End);
        e.view.paste();
        QCOMPARE(e.text(), QByteArray("  \n1aa\n22bb\n333cc\n"));
        e.key(Qt::Key_Tab);
        QCOMPARE(e.text(), QByteArray("  \n1aa \n22bb    \n333cc   \n"));
        e.view.undo();
        // Lines from elsewhere go one to a caret, and round again.
        QGuiApplication::clipboard()->setText("x\ny\n");
        e.view.paste();
        QCOMPARE(e.text(), QByteArray("  \n1aax\n22bby\n333ccx\n"));
        e.view.undo();
        e.view.duplicate();
        QCOMPARE(e.text(), QByteArray("  \n1aa\n1aa\n22bb\n22bb\n333cc\n333cc\n"));
        e.key(Qt::Key_X, {}, "!");
        QCOMPARE(e.text(), QByteArray("  \n1aa\n1aa!\n22bb\n22bb!\n333cc\n333cc!\n"));

        Editing tabs("ab\n");
        tabs.view.selectAllOf({{0, 0}, {1, 1}});
        tabs.key(Qt::Key_Tab);
        QCOMPARE(tabs.text(), QByteArray("    a   b\n"));
    }

    void caretsEditLikeOneByOne() {
        // Random edits at random carets against the same on a byte array.
        QRandomGenerator random(5);
        for (int round = 0; round < 300; ++round) {
            QByteArray model;
            for (int i = random.bounded(60); i >= 0; --i)
                model += random.bounded(7) == 0 ? '\n' : random.bounded(4) == 0 ? ' ' : char('a' + random.bounded(26));
            Editing e(model);
            std::vector<Range> ranges;
            for (int i = random.bounded(5); i >= 0; --i)
                ranges.push_back({random.bounded(int(model.size()) + 1), random.bounded(int(model.size()) + 1)});
            e.view.selectAllOf(ranges);
            const std::vector<Range> selected = e.view.selectedRanges();
            for (size_t i = 1; i < selected.size(); ++i)
                QVERIFY(selected[i].from() >= selected[i - 1].to());
            for (const Range &range : ranges) // nothing that was selected got lost
                QVERIFY(std::any_of(selected.begin(), selected.end(), [&](const Range &r) { return r.from() <= range.from() && r.to() >= range.to(); }));
            for (auto it = selected.rbegin(); it != selected.rend(); ++it)
                model.replace(it->from(), it->to() - it->from(), "<>");
            const QByteArray before = e.text();
            e.view.insert("<>");
            QCOMPARE(e.text(), model);
            QCOMPARE(e.view.carets(), qint64(selected.size()));
            for (const Range &range : e.view.selectedRanges())
                QCOMPARE(model.mid(range.caret - 2, 2), QByteArray("<>"));
            e.view.undo();
            QCOMPARE(e.text(), before);
            QCOMPARE(e.view.selectedRanges(), selected);
        }
    }

    void caretsSurviveTheJournal() {
        QTemporaryDir dir;
        {
            Document document(dir.path() + "/document");
            document.apply({{0, 0, "ab"}}, Selection::at(2));
            Selection two = Selection::at(4);
            two.others = {{1, 1}};
            document.selection = Selection::at(2);
            document.selection.others = {{0, 0}};
            document.apply({{0, 0, "x"}, {2, 0, "x"}}, two);
        }
        Document restored(dir.path() + "/document");
        QVERIFY(restored.restore());
        QCOMPARE(restored.text().bytes(), QByteArray("xabx"));
        restored.undo();
        QCOMPARE(restored.selection.others, std::vector<Range>({{0, 0}}));
        restored.redo();
        QCOMPARE(restored.selection.caret, 4);
        QCOMPARE(restored.selection.others, std::vector<Range>({{1, 1}}));
    }

    void commandsFilterEverySelection() {
        Editing e("b a\nc\n");
        Filter filter(e.dir.path() + "/commands");
        QSignalSpy done(&filter, &Filter::done);
        e.view.selectAllOf({{0, 1}, {2, 3}, {4, 5}});
        filter.run(&e.view, "sort");
        QVERIFY(done.wait());
        QCOMPARE(e.text(), QByteArray("a b\nc\n"));
        const auto filtered = [&](const QByteArray &text, std::vector<Range> ranges, const char *command) {
            Editing with(text);
            Filter filter(with.dir.path() + "/commands");
            QSignalSpy done(&filter, &Filter::done);
            with.view.selectAllOf(ranges);
            filter.run(&with.view, command);
            return done.wait() ? with.text() : QByteArray("failed");
        };
        // Empty results stay empty, also at the end.
        const QByteArray holes = "[1]\n[]\n[3]\n[]\n";
        const std::vector<Range> inside{{1, 2}, {5, 5}, {8, 9}, {12, 12}};
        for (const char *same : {"cat", "sed s/x//", "awk '{ print }'"})
            QCOMPARE(filtered(holes, inside, same), holes);
        QCOMPARE(filtered(holes, inside, "head -1"), QByteArray("[1]\n[]\n[]\n[]\n"));
        // Selections of several lines keep them.
        for (const QByteArray text : {"a\nb\n--\nc\nd\n", "a\r\nb\r\n--\r\nc\r\nd\r\n"}) {
            const qint64 second = text.indexOf("c");
            const qint64 line = text.indexOf("b");
            for (const qint64 ending : {qint64(0), line - 1}) { // without the last line ending, and with it
                const std::vector<Range> blocks{{0, line + 1 + ending}, {second, second + line + 1 + ending}};
                QCOMPARE(filtered(text, blocks, "cat"), text);
                QCOMPARE(filtered(text, blocks, "tr a-z A-Z"), text.toUpper());
            }
        }
        QCOMPARE(filtered("a\nb\n--\nc\nd\n", {{0, 3}, {7, 10}}, "cat; echo; echo e"), QByteArray("a\nb\n--\nc\nd\ne\n"));
        // Numbers for a list, as TextMate's notes put it.
        e.view.selectAllOf({{0, 0}, {4, 4}});
        filter.run(&e.view, "seq 100");
        QVERIFY(done.wait());
        QCOMPARE(e.text(), QByteArray("1a b\n2c\n"));
        QCOMPARE(e.view.carets(), 2);
    }

    void commentsComeAndGo() {
        const auto toggles = [](const char *language, const QByteArray &text, const QByteArray &commented) {
            Editing e(text);
            e.document.chooseLanguage(language);
            e.view.selectAll();
            e.view.toggleComment();
            QCOMPARE(e.text(), commented);
            e.view.toggleComment();
            QCOMPARE(e.text(), text);
        };
        toggles("python", "  a\n\n    b\n", "  # a\n\n  #   b\n");
        toggles("lua", "x = 1 -- y\n", "-- x = 1 -- y\n");
        toggles("css", "a { }\n  b: c; /* d */\n", "/* a { } */\n/*   b: c; /* d *\\/ */\n");
        toggles("markdown", "one --> two\n", "<!-- one --\\> two -->\n");
        toggles("ini", "# a\nb=c\r\n", "# # a\n# b=c\r\n");
        Editing e("one\ntwo\n");
        e.document.chooseLanguage("shell");
        e.view.select(Selection::at(1));
        e.view.toggleComment();
        QCOMPARE(e.text(), QByteArray("# one\ntwo\n"));
        QCOMPARE(e.document.selection.caret, 3); // still after the o
        e.view.selectAllOf({{3, 3}, {7, 7}});
        e.view.toggleComment();
        QCOMPARE(e.text(), QByteArray("# # one\n# two\n"));
        QCOMPARE(e.view.carets(), 2);
        e.key(Qt::Key_X, {}, "x");
        QCOMPARE(e.text(), QByteArray("# # oxne\n# txwo\n"));
        QCOMPARE(commentMarks("source.rust").open, QByteArray("//"));
    }

    void wrappingKeepsTrackOfEveryLine() {
        // After any edit, the rows are what they'd be from scratch, and going
        // down one at a time visits all of them.
        const QList<QByteArray> pieces{"word ", "\n", "\r\n", "\t", "a-very-long-word-that-does-not-fit-on-a-row-of-its-own-here", "漢字 ", "é", "👨‍👩‍👧", "    "};
        QRandomGenerator random(9);
        QByteArray start;
        for (int i = 0; i < 500; ++i)
            start += pieces[random.bounded(int(pieces.size()))];
        Editing e(start);
        e.view.setWrap(true);
        const double row = [&] {
            Editing one("x\n"), two("x\n\n");
            return two.view.contentHeight() - one.view.contentHeight();
        }();
        QVERIFY(e.view.contentHeight() > row * double(e.document.text().lineCount() + 20));
        QCOMPARE(e.view.contentWidth(), e.view.width());
        for (int round = 0; round < 200; ++round) {
            const qint64 size = e.document.text().size();
            const auto place = [&] { return e.document.text().characterStart(random.bounded(int(size) + 1)); };
            if (round % 7 == 6) {
                e.view.undo();
            } else if (round % 11 == 10) {
                e.view.redo();
            } else {
                qint64 from = place(), to = random.bounded(3) ? from : place();
                if (random.bounded(5))
                    to = std::min(to, e.document.text().characterStart(std::min(size, from + 30)));
                e.view.selectAllOf({{place(), place()}, {from, to}});
                if (random.bounded(4))
                    e.view.selectAllOf({{from, to}});
                e.view.insert(pieces[random.bounded(int(pieces.size()))]);
            }
            EditorView fresh;
            fresh.setSize(e.view.size());
            fresh.setWrap(true);
            fresh.setDocument(&e.document);
            QCOMPARE(e.view.contentHeight(), fresh.contentHeight());
        }
        e.key(Qt::Key_Home, Qt::ControlModifier);
        double y = e.view.inputMethodQuery(Qt::ImCursorRectangle).toRectF().y() + e.view.scrollY();
        for (int steps = 1; steps < int(e.view.contentHeight() / row) - 1; ++steps) {
            e.key(Qt::Key_Down);
            const double now = e.view.inputMethodQuery(Qt::ImCursorRectangle).toRectF().y() + e.view.scrollY();
            QVERIFY2(std::abs(now - y - row) < 0.01, qPrintable(QString("%1: %2 after %3").arg(steps).arg(now).arg(y)));
            y = now;
        }
        // A click goes where the caret was drawn.
        for (int i = 0; i < 200; ++i) {
            e.view.select(Selection::at(random.bounded(int(e.document.text().size()))));
            e.key(Qt::Key_Left); // onto a whole character
            const qint64 caret = e.document.selection.caret;
            const QRectF at = e.view.inputMethodQuery(Qt::ImCursorRectangle).toRectF();
            click(e.view, {at.x(), at.center().y()});
            QCOMPARE(e.document.selection.caret, caret);
        }
    }

    void leftFromInsideALineEnding() {
        Editing e("one\r\ntwo\r\n");
        e.view.select(Selection::range(4, 5)); // as a search for \n does
        e.key(Qt::Key_Left);
        QCOMPARE(e.document.selection.caret, 4);
        e.key(Qt::Key_Left);
        QCOMPARE(e.document.selection.caret, 3);
    }

    void wrappedRowsBreakAtWords() {
        QCOMPARE(wrapLine("one two three", 7, 4), std::vector<int>({0, 8})); // the space may hang over
        QCOMPARE(wrapLine("abcdefghij", 4, 4), std::vector<int>({0, 4, 8}));
        QCOMPARE(wrapLine("a bcdefgh", 4, 4), std::vector<int>({0, 2, 6}));
        QCOMPARE(wrapLine("漢字漢", 4, 4), std::vector<int>({0, 6}));
        QCOMPARE(wrapLine("", 4, 4), std::vector<int>({0}));
        // Emoji are two wide, and stay whole.
        QCOMPARE(wrapLine("✅⭐✅", 4, 4), std::vector<int>({0, 6}));
        QCOMPARE(wrapLine("a❤️❤️", 4, 4), std::vector<int>({0, 7}));
        QCOMPARE(wrapLine("1️⃣1️⃣1️⃣", 5, 4), std::vector<int>({0, 14}));
        QCOMPARE(wrapLine("🇫🇷🇩🇪🇫🇷", 5, 4), std::vector<int>({0, 16}));
        QCOMPARE(wrapLine("🇫🇷🇩🇪", 3, 4), std::vector<int>({0, 8}));
        Editing e(QByteArray("word ").repeated(60) + "\nend\n");
        e.view.setWrap(true);
        const auto y = [&] { return e.view.inputMethodQuery(Qt::ImCursorRectangle).toRectF().y(); };
        const double top = y();
        e.key(Qt::Key_End);
        QCOMPARE(y(), top); // the end of the row
        const qint64 end = e.document.selection.caret;
        QVERIFY(end > 10 && end < 100);
        e.key(Qt::Key_End);
        QCOMPARE(e.document.selection.caret, 300); // of the line
        e.view.select(Selection::at(end + 3));
        QVERIFY(y() > top);
        e.key(Qt::Key_Home);
        QCOMPARE(e.document.selection.caret, end + 1);
        e.key(Qt::Key_Home);
        QCOMPARE(e.document.selection.caret, 0);
        QCOMPARE(e.view.caretLine(), 1);
        e.view.goToLine(2);
        QCOMPARE(e.document.selection.caret, 301);
        // Columns still count cells of the whole line.
        e.column(0, end + 1, 0, end + 5);
        QCOMPARE(e.view.selectedText(), QByteArray("word"));
        const QByteArray whole = e.text();
        e.view.setWrap(false);
        QCOMPARE(e.text(), whole);
    }

    void wrappingIsQuick() {
        QByteArray line = "some words of a log that goes on for longer than the window is wide, as they do, and then on\n";
        Editing e(line.repeated(60000) + QByteArray(2 * 1000 * 1000, 'x')); // 7.5 MB, one line of it enormous
        QElapsedTimer timer;
        timer.start();
        e.view.setWrap(true);
        QVERIFY2(timer.elapsed() < 1000, qPrintable(QString::number(timer.elapsed())));
        timer.restart();
        e.view.select(Selection::at(10));
        for (int i = 0; i < 100; ++i)
            e.key(Qt::Key_A, {}, i % 10 ? "a" : " ");
        e.key(Qt::Key_End, Qt::ControlModifier);
        for (int i = 0; i < 100; ++i)
            e.key(Qt::Key_A, {}, "a");
        QVERIFY2(timer.elapsed() < 1500, qPrintable(QString::number(timer.elapsed())));
    }

    void searchStaysInTheSelection() {
        Editing e("a a a\na a\na\n");
        Finder finder;
        finder.setView(&e.view);
        e.view.select(Selection::range(2, 9));
        finder.setActive(true);
        finder.setInSelection(true);
        QVERIFY(finder.inSelection());
        finder.setPattern("a");
        QTRY_COMPARE(finder.count(), 4);
        // What is replaced can be longer: the end moves along.
        finder.setProperty("replacement", "aaa");
        finder.replace();
        QTRY_COMPARE(finder.count(), 6);
        QCOMPARE(e.text(), QByteArray("a aaa a\na a\na\n"));
        QSignalSpy replaced(&finder, &Finder::replaced);
        finder.setProperty("replacement", "b");
        finder.replaceAll();
        QVERIFY(replaced.wait());
        QCOMPARE(e.text(), QByteArray("a bbb b\nb b\na\n"));
        e.view.undo();
        QTRY_COMPARE(finder.count(), 6);
        // Every match becomes a selection.
        finder.selectAll();
        QCOMPARE(e.view.carets(), 6);
        finder.setInSelection(false);
        QTRY_COMPARE(finder.count(), 8);
        // The rows of a column are a selection too.
        e.column(0, 0, 2, 1);
        finder.setInSelection(true);
        QTRY_COMPARE(finder.count(), 3);
        finder.setActive(false);
        QVERIFY(!finder.inSelection());
        finder.selectAll(); // after the bar was closed
        QTRY_COMPARE(e.view.carets(), 8);
    }

    void closedFilesKeepTheirHistory() {
        // Not under /tmp, whose files leave nothing behind.
        QTemporaryDir dir(QDir::currentPath() + "/closed-XXXXXX");
        const QString path = dir.path() + "/file.txt", closed = dir.path() + "/state/closed";
        QVERIFY(write(path, "one\n"));
        const auto kept = [&] { return QDir(closed).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(); };
        {
            Workspace workspace(dir.path() + "/state");
            Document *document = workspace.openPath(path);
            document->apply({{0, 3, "two"}}, Selection::at(3));
            document->apply({{0, 3, "three"}}, Selection::at(5));
            document->save();
            QTRY_VERIFY(!document->dirty());
            document->undo();
            document->redo();
            workspace.close(workspace.currentIndex());
            QCOMPARE(kept(), 1);
        }
        Workspace workspace(dir.path() + "/state");
        Document *document = workspace.openPath(path);
        QCOMPARE(kept(), 0); // it is in use
        QVERIFY(!document->dirty());
        QCOMPARE(document->text().bytes(), QByteArray("three\n"));
        document->undo();
        QCOMPARE(document->text().bytes(), QByteArray("two\n"));
        QVERIFY(document->dirty());
        document->undo();
        QCOMPARE(document->text().bytes(), QByteArray("one\n"));
        document->redo();
        document->redo();
        QVERIFY(!document->dirty());
        // Written again with the same text, it is still the same file.
        workspace.close(workspace.currentIndex());
        QTest::qWait(20);
        QVERIFY(write(path, "three\n"));
        document = workspace.openPath(path);
        QVERIFY(document->canUndo());
        QVERIFY(!document->conflict());
        // With another text, the history is of something else.
        workspace.close(workspace.currentIndex());
        QVERIFY(write(path, "other\n"));
        document = workspace.openPath(path);
        QCOMPARE(document->text().bytes(), QByteArray("other\n"));
        QVERIFY(!document->canUndo());
        QCOMPARE(kept(), 0);
        // Changes that were thrown away are no part of the file's history.
        document->apply({{0, 0, "secret"}}, Selection::at(0));
        workspace.closeWithoutSaving(document);
        QCOMPARE(kept(), 0);
        // And so it does when none is to be kept.
        document = workspace.openPath(path);
        document->apply({{0, 0, "x"}}, Selection::at(0));
        document->save();
        QTRY_VERIFY(!document->dirty());
        workspace.close(workspace.currentIndex());
        QCOMPARE(kept(), 1);
        workspace.keepClosed(0);
        QCOMPARE(kept(), 0);
    }

    void commandsFilterText() {
        Editing e("c\na\nb\n");
        Filter filter(e.dir.path() + "/commands");
        QSignalSpy done(&filter, &Filter::done);
        filter.run(&e.view, "sort");
        QVERIFY(e.document.locked());
        QVERIFY(done.wait());
        QCOMPARE(e.text(), QByteArray("a\nb\nc\n"));
        // Part of a line stays part of a line.
        e.view.select(Selection::range(2, 3));
        filter.run(&e.view, "tr a-z A-Z; echo");
        QVERIFY(done.wait());
        QCOMPARE(e.text(), QByteArray("a\nB\nc\n"));
        QCOMPARE(e.view.selectedText(), QByteArray("B"));
        e.view.undo();
        QCOMPARE(e.text(), QByteArray("a\nb\nc\n"));
        // A column's rows go in as lines and come back as rows.
        e.document.apply({{0, 6, "1-c-x\n2-a-y\n3-b-z\n"}}, Selection::at(0));
        e.column(0, 2, 2, 3);
        filter.run(&e.view, "sort");
        QVERIFY(done.wait());
        QCOMPARE(e.text(), QByteArray("1-a-x\n2-b-y\n3-c-z\n"));
        QCOMPARE(filter.history().first(), QString("sort"));
    }

    void failedCommandsChangeNothing() {
        Editing e("text\n");
        Filter filter(e.dir.path() + "/commands");
        QSignalSpy changed(&filter, &Filter::changed);
        filter.run(&e.view, "echo partial; echo broken >&2; exit 3");
        QTRY_VERIFY(!filter.running());
        QCOMPARE(e.text(), QByteArray("text\n"));
        QVERIFY(filter.error().contains("3") && filter.error().contains("broken"));
        // The failure of an early command in the pipe counts too.
        filter.run(&e.view, "no-such-command-here | sort");
        QTRY_VERIFY(!filter.running());
        QCOMPARE(e.text(), QByteArray("text\n"));
        QVERIFY(filter.canUseAnyway());
        filter.run(&e.view, "echo partial; exit 1");
        QTRY_VERIFY(!filter.running());
        filter.useAnyway();
        QCOMPARE(e.text(), QByteArray("partial\n"));
        // Cancelling stops everything it started and gives the text back.
        filter.run(&e.view, "sleep 100 | sleep 100");
        QTest::qWait(100);
        filter.cancel();
        QVERIFY(!filter.running());
        QVERIFY(e.document.editable());
        QCOMPARE(e.text(), QByteArray("partial\n"));
    }

    void bigInputDoesNotDeadlock() {
        QByteArray big;
        for (int i = 0; i < 300000; ++i)
            big += QByteArray::number(i) + "\n";
        Editing e(big);
        Filter filter(e.dir.path() + "/commands");
        QSignalSpy done(&filter, &Filter::done);
        filter.run(&e.view, "cat");
        QVERIFY(done.wait(20000));
        QVERIFY(e.text() == big);
        // A command that stops reading early is not a failure.
        filter.run(&e.view, "cat | head -2");
        QVERIFY(done.wait(20000));
        QCOMPARE(e.text(), QByteArray("0\n1\n"));
    }

    // Every scope the piece of text is in, wherever it is.
    static QStringList scopesOf(const QString &language, const QByteArray &text, const QByteArray &piece) {
        Languages languages(QString{});
        const auto tokenizer = languages.tokenizer(language);
        QStringList found;
        int state = Tokenizer::Start;
        bool first = true;
        for (const QByteArray &line : text.split('\n')) {
            std::vector<ScopedSpan> spans;
            state = tokenizer->tokenize(state, line, first, &spans);
            first = false;
            const qsizetype at = line.indexOf(piece);
            for (const ScopedSpan &span : spans)
                if (at >= span.from && at < span.to)
                    for (const QByteArray &name : tokenizer->scopeNames(span.scopes))
                        found << QString::fromUtf8(name);
        }
        return found;
    }

    void grammarsScopeWhatTheyShould_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QByteArray>("text");
        QTest::addColumn<QByteArray>("piece");
        QTest::addColumn<QString>("scope");
        const auto row = [](const char *name, const char *language, const QByteArray &text, const char *piece, const char *scope) {
            QTest::newRow(name) << QString(language) << text << QByteArray(piece) << QString(scope);
        };
        const char *python = "@cache\ndef area(r: float) -> str:\n    \"\"\"Say\n    more\"\"\"\n    return f\"{r * 2:.1f} m\"  # note\n";
        row("python keyword", "python", python, "return", "keyword.control.flow.python");
        row("python function", "python", python, "area", "entity.name.function.python");
        row("python docstring, second line", "python", python, "more", "string.quoted.docstring.multi.python");
        row("python comment", "python", python, "note", "comment.line.number-sign.python");
        const char *yaml = "key: value\nlist:\n  - 12\ntext: |\n  block: not a key\nafter: yes # why\n";
        row("yaml key", "yaml", yaml, "key", "entity.name.tag.yaml");
        row("yaml number", "yaml", yaml, "12", "constant.numeric.integer.yaml");
        row("yaml block scalar", "yaml", yaml, "block", "string.unquoted.block.yaml");
        row("yaml after a block", "yaml", yaml, "after", "entity.name.tag.yaml");
        row("yaml comment", "yaml", yaml, "why", "comment.line.number-sign.yaml");
        const char *ansible = "- hosts: web\n  tasks:\n    - name: Say \"{{ user | default('x') }}\"\n      when: item is defined and n > 3\n"
                              "      debug:\n        msg: \"{{ greeting | upper }}\"\n";
        row("ansible keyword", "ansible", ansible, "hosts", "keyword.other.ansible");
        row("ansible jinja", "ansible", ansible, "greeting", "meta.embedded.inline.jinja");
        row("ansible jinja opens", "ansible", ansible, "{{ greeting", "punctuation.section.embedded.begin.jinja");
        row("ansible string in jinja", "ansible", ansible, "'x'", "string.quoted.single.jinja");
        row("ansible filter in jinja", "ansible", ansible, "default(", "entity.name.function.filter.jinja");
        row("ansible condition", "ansible", ansible, "when", "keyword.other.special-method.ansible");
        const char *markdown = "# Title\n\nSome **bold** and `code` [text](http://x.y)\n\n- item\n\n> quoted\n\n```python\ndef f(): pass\n```\n\nplain *lean*\n";
        row("markdown heading", "markdown", markdown, "Title", "markup.heading.markdown");
        row("markdown bold", "markdown", markdown, "bold", "markup.bold.markdown");
        row("markdown code", "markdown", markdown, "code", "markup.inline.raw.string.markdown");
        row("markdown quote", "markdown", markdown, "quoted", "markup.quote.markdown");
        row("markdown fence has python", "markdown", markdown, "def", "storage.type.function.python");
        row("markdown after a fence", "markdown", markdown, "lean", "markup.italic.markdown");
        row("markdown front matter", "markdown", "---\ntitle: x\n---\n# H\n", "title", "entity.name.tag.yaml");
        row("shell", "shell", "if [ -n \"$x\" ]; then echo hi; fi\n", "if", "keyword.control.if.shell");
        const char *lua = "-- why\nlocal o = require(\"x\")\nhl.bind(\"SUPER\", function() return nil end)\n--[[ a\nb ]]\n";
        row("lua comment", "lua", lua, "why", "comment.line.double-dash.lua");
        row("lua keyword", "lua", lua, "local", "keyword.local.lua");
        row("lua string", "lua", lua, "SUPER", "string.quoted.double.lua");
        row("lua long comment", "lua", lua, "b ]]", "comment.block.lua");
        const char *toml = "[a.b]\nkey = \"v\" # c\non = true\n";
        row("toml table", "toml", toml, "a.b", "support.type.property-name.table.toml");
        row("toml key", "toml", toml, "key", "support.type.property-name.toml");
        row("toml constant", "toml", toml, "true", "constant.language.boolean.toml");
        const char *ini = "; c\n[Desktop Entry]\nComment=Don't stop\nExec=x\n";
        row("ini section", "ini", ini, "Desktop", "entity.name.section.group-title.ini");
        row("ini after an apostrophe", "ini", ini, "Exec", "keyword.other.definition.ini");
        row("css property", "css", "a:hover { color: #fff; }\n", "color", "support.type.property-name.css");
        const char *diff = "diff --git a/f b/f\nindex 1234567..89abcde 100644\n--- a/f\n+++ b/f\n@@ -1,2 +1,2 @@ top\n same\n-old\n+new\n";
        row("diff file", "diff", diff, "--git", "meta.diff.header.git");
        row("diff range", "diff", diff, "-1,2", "meta.diff.range.unified");
        row("diff removed", "diff", diff, "old", "markup.deleted.diff");
        row("diff added", "diff", diff, "new", "markup.inserted.diff");
        const QByteArray commit = "Subject " + QByteArray(44, 'x') + "soon " + QByteArray(20, 'x') + "late\n\nBody\n# On branch main\n"
                                  "#\tmodified:   f\n#\tdeleted:    g\n# ---- >8 ----\n" + QByteArray(diff);
        row("commit subject, long", "git-commit", commit, "oon", "invalid.deprecated.line-too-long.git-commit");
        row("commit subject, too long", "git-commit", commit, "late", "invalid.illegal.line-too-long.git-commit");
        row("commit comment", "git-commit", commit, "branch", "comment.line.number-sign.git-commit");
        row("commit file", "git-commit", commit, "modified", "markup.changed.git-commit");
        row("commit has a diff", "git-commit", commit, "+new", "markup.inserted.diff");
        row("json", "json", "{\"a\": [1, true]}\n", "true", "constant.language.json");
    }

    void grammarsScopeWhatTheyShould() {
        QFETCH(QString, language);
        QFETCH(QByteArray, text);
        QFETCH(QByteArray, piece);
        QFETCH(QString, scope);
        const QStringList found = scopesOf(language, text, piece);
        QVERIFY2(found.contains(scope), qPrintable(found.join(' ')));
    }

    void languagesAreRecognized() {
        const Languages languages(QString{});
        QCOMPARE(languages.detect("/x/README.md", ""), QString("markdown"));
        QCOMPARE(languages.detect("/x/tool", "#!/usr/bin/env python3\n"), QString("python"));
        QCOMPARE(languages.detect("/x/config.yml", "a: 1\n"), QString("yaml"));
        QCOMPARE(languages.detect("/x/roles/web/tasks/main.yml", ""), QString("ansible"));
        QCOMPARE(languages.detect("/x/deploy.yml", "---\n- hosts: all\n"), QString("ansible"));
        QCOMPARE(languages.detect("/x/deploy.yml", "---\n- name: Deploy\n  hosts: all\n"), QString("ansible"));
        QCOMPARE(languages.detect("/x/docker-compose.yml", "services:\n  db:\n    image: x\n"), QString("yaml"));
        QCOMPARE(languages.detect("/x/notes.txt", "hello\n"), QString());
        QCOMPARE(languages.detect("/x/hypr/bindings.lua", ""), QString("lua"));
        QCOMPARE(languages.detect("/x/alacritty.toml", ""), QString("toml"));
        QCOMPARE(languages.detect("/x/hyprsunset.conf", ""), QString("ini"));
        QCOMPARE(languages.detect("/x/style.css", ""), QString("css"));
        QCOMPARE(languages.detect("/x/fix.patch", ""), QString("diff"));
        QCOMPARE(languages.detect("/x/.git/COMMIT_EDITMSG", "\n# Please enter\n"), QString("git-commit"));
        QCOMPARE(languages.detect("", "commit 12\n\n    Why\n\ndiff --git a/f b/f\n"), QString("diff"));
        QCOMPARE(languages.detect("", "--- a\n+++ b\n@@ -1 +1 @@\n"), QString("diff"));
        QCOMPARE(languages.detect("", "- a list\n--- \n"), QString());
        QCOMPARE(languages.detect("/x/notes.txt", "diff --git a/f b/f\n"), QString());

        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/r.json", R"({"scopeName": "source.r", "fileTypes": ["R", "Dockerfile", "json.r"]})"));
        QVERIFY(write(dir.path() + "/rl.json", R"({"scopeName": "source.a", "fileTypes": ["r"]})"));
        const Languages more(dir.path());
        QCOMPARE(more.detect("/x/a.R", ""), QString("source.r"));
        QCOMPARE(more.detect("/x/a.r", ""), QString("source.a"));
        QCOMPARE(more.detect("/x/a.json.r", ""), QString("source.r"));
        QCOMPARE(more.detect("/x/Dockerfile", ""), QString("source.r"));
        QCOMPARE(more.detect("/x/a.JSON", ""), QString("json"));
        QCOMPARE(more.detect("/x/json", ""), QString("json")); // whole names too, as in TextMate
    }

    void aDiffFromAPipeIsColored() {
        QTemporaryDir dir;
        const QByteArray diff = "diff --git a/f b/f\n--- a/f\n+++ b/f\n@@ -1 +1 @@\n-old\n+new\n";
        {
            Workspace workspace(dir.path() + "/state");
            workspace.restoreSession();
            QCOMPARE(workspace.newWith(diff)->language(), QString("diff"));
            QCOMPARE(workspace.newWith("hello\n")->language(), QString());
        }
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        QCOMPARE(workspace.at(1)->language(), QString("diff"));
    }

    void theVersionIsTheSameDateEverywhere() {
        const QString version = GALLEY_VERSION, root = QFileInfo(QFINDTESTDATA("../CMakeLists.txt")).absolutePath();
        const auto match = QRegularExpression("^(\\d{8})(\\.[1-9]\\d*)?$").match(version);
        QVERIFY2(match.hasMatch(), qPrintable(version));
        QVERIFY(QDate::fromString(match.captured(1), "yyyyMMdd").isValid());
        const auto newest = QRegularExpression("^## (\\S+)", QRegularExpression::MultilineOption).match(read(root + "/CHANGELOG.md"));
        QCOMPARE(newest.captured(1), version);
        QVERIFY(read(root + "/pkgbuild/PKGBUILD").contains("\npkgver=" + version.toUtf8() + "\n"));
    }

    void editingColorsAsIfFromScratch() {
        // Pieces that open and close things, put in and taken out at random,
        // some of them before the last change was worked through.
        const QList<QByteArray> pieces{"\"\"\"", "'''", "\n", "def f(a):\n", "# c\n", "\"", "(", ")\n", "x = 1\n", "```python\n", "```\n", "> q\n", "- a\n", "  "};
        QRandomGenerator random(11);
        for (const char *language : {"python", "markdown"}) {
            QTemporaryDir dir;
            Document document(dir.path() + "/document");
            document.chooseLanguage(language);
            QByteArray start;
            for (int i = 0; i < 400; ++i)
                start += pieces[random.bounded(int(pieces.size()))];
            document.apply({{0, 0, start}}, Selection::at(0));
            for (int round = 0; round < 150; ++round) {
                const qint64 size = document.text().size(), pos = random.bounded(int(size) + 1);
                if (round % 9 == 8)
                    document.undo();
                else if (round % 13 == 12)
                    document.redo();
                else
                    document.apply({{pos, std::min<qint64>(random.bounded(12), size - pos), pieces[random.bounded(int(pieces.size()))]}},
                                   Selection::at(pos), round % 5 == 4);
                if (round % 3 == 0)
                    continue;
                QTRY_VERIFY(document.highlighter().finished());
                Highlighter fresh;
                fresh.setLanguage(language);
                fresh.reset(document.text());
                QTRY_VERIFY(fresh.finished());
                for (qint64 line = 0; line < document.text().lineCount(); ++line) {
                    const auto got = document.highlighter().line(line), want = fresh.line(line);
                    QVERIFY((got ? *got : StyledLine()) == (want ? *want : StyledLine()));
                }
            }
        }
    }

    void searchFindsAndReplaces() {
        const Text text = Text::fromBytes("one Two\r\ntwo \xff twofold\n");
        SearchQuery query{"two", false, false, false};
        QCOMPARE(searchText(text, query, 100).matches.size(), size_t(3));
        query.wholeWord = true;
        QCOMPARE(searchText(text, query, 100).matches.size(), size_t(2));
        query.caseSensitive = true;
        QCOMPARE(searchText(text, query, 100).matches.size(), size_t(1));
        QCOMPARE(searchText(text, {"^", true}, 100).matches.size(), size_t(2));
        QCOMPARE(searchText(text, {"$", true}, 100).matches.front().pos, 7);
        // Whole lines selected end before the next one starts.
        const Text four = Text::fromBytes("a\nb\n\nc\n");
        const std::vector<Range> two{{0, 4}}, both{{0, 2}, {2, 4}}, part{{0, 3}};
        QCOMPARE(searchText(four, {"^", true}, 100, nullptr, 0, &two).matches.size(), size_t(2));
        QCOMPARE(searchText(four, {"$", true}, 100, nullptr, 0, &two).matches.size(), size_t(2));
        QCOMPARE(searchText(four, {"^", true}, 100, nullptr, 0, &both).matches.size(), size_t(2));
        QCOMPARE(searchText(four, {"$", true}, 100, nullptr, 0, &part).matches.size(), size_t(2));
        QVERIFY(!searchText(text, {"(", true}, 100).error.isEmpty());
        QCOMPARE(searchText(Text::fromBytes("a\\Eb"), {"\\E", false}, 100).matches.size(), size_t(1));

        QString error;
        Text swapped = Text::fromBytes("key=value\nname=x\n");
        const auto edits = replaceEdits(swapped, {"(\\w+)=(\\w+)", true}, "$2\\t${1}", "\n", 0, swapped.size(), &error);
        for (auto it = edits.rbegin(); it != edits.rend(); ++it)
            swapped.replace(it->pos, it->removed, it->inserted);
        QCOMPARE(swapped.bytes(), QByteArray("value\tkey\nx\tname\n"));
    }

    void searchGetsThroughWhatIsNotUtf8() {
        // One line too long to search at once, with no character to cut it at.
        QByteArray bytes(65 * 1024 * 1024, '\x80');
        bytes += "two";
        std::atomic<bool> cancel{false};
        const SearchResult result = searchText(Text::fromBytes(bytes), {"two", false}, 100, &cancel);
        QCOMPARE(result.matches.size(), size_t(1));
        QCOMPARE(result.matches.front().pos, 65 * 1024 * 1024);
    }

    void aLargeTextIsSearchedAsOne() {
        // Past 64 MB it is searched in windows, which shouldn't show.
        const QByteArray line = QByteArray(999, 'x') + "\n";
        const qint64 lines = 70 * 1024, size = lines * line.size();
        const Text text = Text::fromBytes(line.repeated(lines));
        const auto count = [&](const char *pattern) { return qint64(searchText(text, {pattern, true}, 1000000).matches.size()); };
        QCOMPARE(count("\\n+\\z"), 1);
        QCOMPARE(count("x\\Z"), 1);
        QCOMPARE(count("\\Ax"), 1);
        QCOMPARE(count("^"), lines);
        QCOMPARE(count("$"), lines + 1); // and the end
        QCOMPARE(count("(?<!\\n)^"), 1);
        QCOMPARE(count("x\\nx"), lines - 1); // also where two windows meet
        QCOMPARE(count("\\Q\\z\\E"), 0);
        // One line that is cut where it has no end.
        const Text one = Text::fromBytes(QByteArray(size, 'x'));
        for (const char *edge : {"^", "$", "\\A", "\\z"})
            QCOMPARE(searchText(one, {edge, true}, 100).matches.size(), size_t(1));
    }

    void emptyMatchesAreQuick() {
        const Text text = Text::fromBytes(QByteArray("some words to a line, and more of them\n").repeated(100000));
        QElapsedTimer timer;
        timer.start();
        QString error;
        QCOMPARE(replaceEdits(text, {"^", true}, ">", "\n", 0, text.size(), &error).size(), size_t(100000));
        QVERIFY2(timer.elapsed() < 5000, qPrintable(QString::number(timer.elapsed()))); // it took minutes
    }

    void replacingCanBeCancelled() {
        const QByteArray bytes = QByteArray("a line\n").repeated(50000);
        Editing e(bytes);
        Finder finder;
        finder.setView(&e.view);
        finder.setActive(true);
        finder.setPattern("a");
        QTRY_COMPARE(finder.count(), 50000);
        finder.setProperty("replacement", "b");
        QSignalSpy replaced(&finder, &Finder::replaced);
        {
            const Held held;
            finder.replaceAll();
            QVERIFY(finder.replacing());
            QVERIFY(!e.document.editable());
            finder.cancelReplacing();
        }
        QTRY_VERIFY(!finder.replacing());
        QVERIFY(e.document.editable());
        QCOMPARE(e.text(), bytes);
        QVERIFY(!finder.error().isEmpty());
        QCOMPARE(replaced.count(), 0);
        QTRY_COMPARE(finder.count(), 50000); // it says so after searching again too
        QVERIFY(!finder.error().isEmpty());
        finder.next();
        QVERIFY(finder.error().isEmpty());
        finder.replaceAll(); // and again, to the end
        QVERIFY(replaced.wait());
        QCOMPARE(replaced[0][0].toInt(), 50000);
        QCOMPARE(e.text(), QByteArray("b line\n").repeated(50000));
    }

    void replacingKeepsLineEndingsWhole() {
        const auto replaced = [](const QByteArray &bytes, const QString &pattern, const QString &with) {
            Text text = Text::fromBytes(bytes);
            QString error;
            text.replace(replaceEdits(text, {pattern, true}, with, "\r\n", 0, text.size(), &error));
            return text.bytes();
        };
        QCOMPARE(replaced("a\r\nb\r\n", "$", ";"), QByteArray("a;\r\nb;\r\n;"));
        QCOMPARE(replaced("a\r\n\r\nb", "^", "> "), QByteArray("> a\r\n> \r\n> b"));
        QCOMPARE(replaced("a\n\nb", "$", ";"), QByteArray("a;\n;\nb;"));
        QCOMPARE(replaced("\u00e9\r", "$", ";"), QByteArray("\u00e9;\r;"));
        // The \n alone is a match of its own, also after an empty one.
        QCOMPARE(replaced("a\r\nb", "x*|\\n", ";"), QByteArray(";a;\r;;b;"));
        QCOMPARE(replaced("a\r\nb", "$|\\n", ";"), QByteArray("a;\r;b;"));
        QCOMPARE(replaced("\r\nb", "^|\\n", ";"), QByteArray(";\r;;b"));
    }

    void replacingOneSeesTheTextAroundIt() {
        const auto replaced = [](const QByteArray &bytes, const QString &pattern, int steps = 0) {
            Editing e(bytes);
            Finder finder;
            finder.setView(&e.view);
            finder.setActive(true);
            finder.setRegex(true);
            finder.setPattern(pattern);
            finder.setProperty("replacement", "<$0>");
            if (!QTest::qWaitFor([&] { return finder.position() == 1; }))
                return QByteArray("not found");
            for (int i = 0; i < steps; ++i)
                finder.next();
            finder.replace();
            return e.text();
        };
        QCOMPARE(replaced("foo\nbar\n", "foo(?=\\n)"), QByteArray("<foo>\nbar\n"));
        QCOMPARE(replaced("foo\nbar\n", "(?<=\\n)bar"), QByteArray("foo\n<bar>\n"));
        QCOMPARE(replaced("foobar foobar\n", "foo\\Kbar", 1), QByteArray("foobar foo<bar>\n"));
        // The line alone would match otherwise: bcd rather than cd.
        QCOMPARE(replaced("a\nbcd\n", "\\nb|bcd|cd", 1), QByteArray("a\nb<cd>\n"));
    }

    void aSearchThatFailsReplacesNothing() {
        // The first match is found before the long run exhausts the matcher.
        const QByteArray bytes = "ab " + QByteArray(300000, 'a') + " ab\n";
        const SearchQuery query{"(?:a|X)+b", true};
        QString error;
        const Text text = Text::fromBytes(bytes);
        const SearchResult found = searchText(text, query, 100);
        if (found.error.isEmpty())
            QSKIP("this PCRE2 gets through it");
        QCOMPARE(found.matches.size(), size_t(1));
        QVERIFY(replaceEdits(text, query, "R", "\n", 0, text.size(), &error).empty());
        QVERIFY(!error.isEmpty());
        Editing e(bytes);
        Finder finder;
        finder.setView(&e.view);
        finder.setRegex(true);
        finder.setPattern("(?:a|X)+b");
        QSignalSpy replaced(&finder, &Finder::replaced);
        finder.replaceAll();
        QVERIFY(replaced.wait());
        QCOMPARE(replaced[0][0].toInt(), 0);
        QVERIFY(e.text() == bytes);
        QVERIFY(e.document.editable());
    }

    void filterToNewTabLeavesReplaceAllItsLock() {
        Editing e("foo\nfoo\n");
        Finder finder;
        finder.setView(&e.view);
        finder.setPattern("foo");
        finder.setProperty("replacement", "longer");
        Filter filter(e.dir.path() + "/commands");
        QSignalSpy replaced(&finder, &Finder::replaced);
        {
            Held held;
            finder.replaceAll();
            QVERIFY(!e.document.editable());
            filter.run(&e.view, "cat", true);
            QVERIFY(!e.document.editable());
            QTRY_VERIFY(!filter.running());
            QVERIFY(!e.document.editable());
            e.key(Qt::Key_X, {}, "x"); // would move what is being replaced
            QCOMPARE(e.text(), QByteArray("foo\nfoo\n"));
        }
        QTRY_COMPARE(replaced.count(), 1);
        QCOMPARE(e.text(), QByteArray("longer\nlonger\n"));
        QVERIFY(e.document.editable());
    }

    void finderForgetsMovesWhenClosed() {
        Editing e("foo 1\nfoo 2\nfoo 3\nfoo 4\n");
        Finder finder;
        finder.setView(&e.view);
        // Closed before the search was done: finding again goes one on.
        finder.setActive(true);
        finder.setPattern("foo");
        QVERIFY(finder.busy());
        finder.setActive(false);
        e.view.select(Selection::at(5));
        finder.next();
        QTRY_VERIFY(!finder.busy());
        QCOMPARE(finder.position(), 2);
        // Nor does a step asked for back then happen when it is opened again.
        finder.setCaseSensitive(true);
        finder.next();
        QVERIFY(finder.busy());
        finder.setActive(false);
        e.view.select(Selection::at(5));
        finder.setActive(true);
        QTRY_VERIFY(!finder.busy());
        QCOMPARE(e.document.selection.caret, qint64(5));
        QVERIFY(!e.view.hasSelection());
    }

    void shiftWithTheWheelIsNoTap() {
        Editing e("a a a\n");
        e.view.selectAllOf({{0, 1}, {2, 3}, {4, 5}});
        QCOMPARE(e.view.carets(), 3);
        for (int i = 0; i < 2; ++i) {
            QKeyEvent press(QEvent::KeyPress, Qt::Key_Shift, Qt::ShiftModifier), release(QEvent::KeyRelease, Qt::Key_Shift, Qt::NoModifier);
            QWheelEvent wheel({50, 50}, {50, 50}, {}, {0, -120}, Qt::NoButton, Qt::ShiftModifier, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(&e.view, &press);
            QCoreApplication::sendEvent(&e.view, &wheel);
            QCoreApplication::sendEvent(&e.view, &release);
        }
        QCOMPARE(e.view.carets(), 3);
    }

    void finderStepsAndReplaces() {
        Editing e("a.b a.b\naxb\n");
        Finder finder;
        finder.setView(&e.view);
        finder.setActive(true);
        finder.setPattern("a.b");
        QTRY_COMPARE(finder.count(), 2);
        QCOMPARE(finder.position(), 1);
        finder.next();
        QCOMPARE(finder.position(), 2);
        finder.next();
        QCOMPARE(finder.position(), 1); // round again
        finder.setRegex(true);
        QTRY_COMPARE(finder.count(), 3);
        finder.setProperty("replacement", "-$0-");
        finder.replace();
        QCOMPARE(e.text(), QByteArray("-a.b- a.b\naxb\n"));
        QTRY_COMPARE(finder.position(), 2);
        QSignalSpy replaced(&finder, &Finder::replaced);
        finder.replaceAll();
        QVERIFY(replaced.wait());
        QCOMPARE(e.text(), QByteArray("--a.b-- -a.b-\n-axb-\n"));
        e.view.undo();
        QCOMPARE(e.text(), QByteArray("-a.b- a.b\naxb\n"));
    }

    void enormousLinesStayQuick() {
        QByteArray bytes(40 * 1000 * 1000, 'x');
        bytes.replace(20 * 1000 * 1000, 2, "\u00e9");
        Editing e(bytes);
        QTRY_VERIFY(!e.document.loading());
        QElapsedTimer timer;
        timer.start();
        e.key(Qt::Key_End);
        for (int i = 0; i < 200; ++i)
            e.key(Qt::Key_A, {}, "a");
        for (int i = 0; i < 200; ++i)
            e.key(Qt::Key_Left);
        QVERIFY2(timer.elapsed() < 1000, qPrintable(QString::number(timer.elapsed())));
        QCOMPARE(e.document.selection.caret, bytes.size());
        e.view.select(Selection::at(20 * 1000 * 1000));
        e.key(Qt::Key_Right); // over both bytes of the é
        QCOMPARE(e.document.selection.caret, 20 * 1000 * 1000 + 2);
    }

    void theCommandParsesFilesAndLines() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/odd:12", ""));
        QCOMPARE(Remote::parseFile("odd:12", dir.path()).line, 0);
        QCOMPARE(Remote::parseFile("odd:12:3", dir.path()).line, 3);
        QCOMPARE(Remote::parseFile("odd:12:3", dir.path()).path, dir.path() + "/odd:12");
        QCOMPARE(Remote::parseFile("file.c:12:5", dir.path()).line, 12);
        QCOMPARE(Remote::parseFile("file.c:12", dir.path()).path, dir.path() + "/file.c");
        QCOMPARE(Remote::parseFile("plain", dir.path()).line, 0);
        // The parent of a link is the parent of where it leads.
        QVERIFY(QDir().mkpath(dir.path() + "/a/b") && QFile::link("a/b", dir.path() + "/link"));
        QCOMPARE(Remote::parseFile("link/../note", dir.path()).path, QFileInfo(dir.path()).canonicalFilePath() + "/a/note");
        QCOMPARE(Remote::parseFile("./gone/../note", dir.path()).path, dir.path() + "/note");
    }

    void theCommandWaitsUntilTheTabCloses() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/message", "text\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        Remote remote(&workspace);
        QVERIFY(remote.listen(dir.path() + "/socket"));
        QLocalSocket client;
        client.connectToServer(dir.path() + "/socket");
        QVERIFY(client.waitForConnected());
        client.write("{\"files\":[{\"path\":\"" + dir.path().toUtf8() + "/message\"}],\"wait\":true}\n");
        QTRY_VERIFY(client.canReadLine());
        QCOMPARE(client.readLine(), QByteArray("ok\n"));
        QCOMPARE(workspace.current()->path(), dir.path() + "/message");
        QTest::qWait(50);
        QCOMPARE(client.state(), QLocalSocket::ConnectedState);
        workspace.close(workspace.currentIndex());
        QTRY_VERIFY(client.canReadLine());
        QCOMPARE(client.readLine(), QByteArray("closed\n"));
    }

    void quittingWhileACommandWaits() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/message", "text\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        QLocalSocket client;
        {
            Remote remote(&workspace);
            QVERIFY(remote.listen(dir.path() + "/socket"));
            client.connectToServer(dir.path() + "/socket");
            QVERIFY(client.waitForConnected());
            client.write("{\"files\":[{\"path\":\"" + dir.path().toUtf8() + "/message\"}],\"wait\":true}\n");
            QTRY_VERIFY(client.canReadLine());
        }
        QTRY_COMPARE(client.state(), QLocalSocket::UnconnectedState);
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        // The fake Hyprland lives outside the theme directory, whose changes
        // the Theme also follows.
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        // Once on start, and once more when the event socket connects.
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        // Events arrive in pieces; only a whole configreloaded line counts.
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        // Before the first pick there is no ~/.config/omarchy to watch.
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "pt\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Guardar"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        // An untranslated counted string falls back to English, with English rules.
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        // en.json is what translators work from: every text the sources
        // translate is in it, as itself or, when counted, as its English
        // plural forms, and nothing else is.
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        // A catalog may lack a string (it shows in English meanwhile), but what
        // it has translates something in en.json, with the same placeholders,
        // and a counted string has every form its language uses.
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            // Some languages reach a form only at a million ("many" in French).
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    // A form other than "other" may say its number in words.
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void aWordPastedOnAColumnGoesInEveryRow() {
        Editing e("one 11 a\ntwo 22 b\nsix 33 c\n");
        QGuiApplication::clipboard()->setText("XX");
        // With the keys, which set all of the selection as the mouse does.
        e.view.select(Selection::at(4));
        for (int key : {Qt::Key_Down, Qt::Key_Down, Qt::Key_Right, Qt::Key_Right})
            e.key(key, Qt::AltModifier | Qt::ShiftModifier);
        QCOMPARE(e.view.selectedText(), QByteArray("11\n22\n33"));
        e.view.paste();
        // As typing it does. What is beside the column isn't selected.
        QCOMPARE(e.text(), QByteArray("one XX a\ntwo XX b\nsix XX c\n"));
        e.key(Qt::Key_X, {}, "!");
        QCOMPARE(e.text(), QByteArray("one XX! a\ntwo XX! b\nsix XX! c\n"));
        e.view.undo(); // only the typing
        QCOMPARE(e.text(), QByteArray("one XX a\ntwo XX b\nsix XX c\n"));
    }

    void aColumnPastedOnCaretsGoesOneRowToEach() {
        Editing e("ab\ncd\n1\n2\n");
        e.column(0, 0, 1, 2);
        e.view.copy();
        e.view.selectAllOf({{7, 7}, {9, 9}}); // the ends of "1" and "2"
        QCOMPARE(e.view.carets(), qint64(2));
        e.view.paste();
        QCOMPARE(e.text(), QByteArray("ab\ncd\n1ab\n2cd\n"));
    }

    void duplicatingBesideACaretSelectsTheCopies() {
        Editing e("abcdef\nxyz\n");
        e.view.selectAllOf({{1, 1}, {3, 5}}); // a caret, and "de" after it on the line
        e.view.duplicate();
        QCOMPARE(e.text(), QByteArray("abcdedef\nabcdef\nxyz\n"));
        const std::vector<Range> after = e.view.selectedRanges();
        QCOMPARE(after.size(), size_t(2));
        QCOMPARE(after[0], (Range{5, 7}));   // the copy of "de"
        QCOMPARE(after[1], (Range{10, 10})); // after the "a" of the copied line

        Editing end("abc\n");
        end.view.selectAllOf({{0, 0}, {1, 3}}); // up to the end of the line
        end.view.duplicate();
        QCOMPARE(end.text(), QByteArray("abcbc\nabc\n"));
        QCOMPARE(end.view.selectedRanges(), (std::vector<Range>{{3, 5}, {6, 6}}));
    }

    void replacingInTheSelectionReplacesWhatWasFound() {
        Editing e("x\n\n\ny");
        Finder finder;
        finder.setView(&e.view);
        e.view.select(Selection::range(2, 4)); // the last two of three newlines
        finder.setActive(true);
        finder.setInSelection(true);
        finder.setRegex(true);
        finder.setPattern("\\n\\n");
        QTRY_COMPARE(finder.count(), 1);
        finder.setProperty("replacement", "-");
        QSignalSpy replaced(&finder, &Finder::replaced);
        finder.replaceAll();
        QVERIFY(replaced.wait());
        QCOMPARE(replaced[0][0].toInt(), 1);
        QCOMPARE(e.text(), QByteArray("x\n-y"));
        // One at a time as well.
        e.view.undo();
        QTRY_COMPARE(finder.count(), 1);
        e.view.select(Selection::range(2, 4));
        QCOMPARE(finder.position(), 1);
        finder.replace();
        QCOMPARE(e.text(), QByteArray("x\n-y"));
    }

    void undoLeavesTheSearchInItsSelections() {
        Editing e("a a a");
        Finder finder;
        finder.setView(&e.view);
        e.view.selectAllOf({{0, 1}, {4, 5}}); // not the one between
        finder.setActive(true);
        finder.setInSelection(true);
        finder.setPattern("a");
        QTRY_COMPARE(finder.count(), 2);
        QSignalSpy replaced(&finder, &Finder::replaced);
        finder.setProperty("replacement", "b");
        finder.replaceAll();
        QVERIFY(replaced.wait());
        QCOMPARE(e.text(), QByteArray("b a b"));
        e.view.undo();
        finder.setProperty("replacement", "c");
        finder.replaceAll();
        QVERIFY(replaced.wait());
        QCOMPARE(e.text(), QByteArray("c a c"));

        // So many that they are made as one large edit.
        const QByteArray many(12000, 'a');
        Editing large(many + "\na\n" + many);
        finder.setActive(false);
        finder.setView(&large.view);
        large.view.selectAllOf({{0, 12000}, {12003, 24003}});
        finder.setActive(true);
        finder.setInSelection(true);
        QTRY_COMPARE(finder.count(), 24000);
        const QByteArray replacedOnce = QByteArray(12000, 'c') + "\na\n" + QByteArray(12000, 'c');
        finder.replaceAll();
        QVERIFY(replaced.wait());
        QCOMPARE(large.text(), replacedOnce);
        large.view.undo();
        QTRY_COMPARE(finder.count(), 24000);
        large.view.redo();
        QCOMPARE(large.text(), replacedOnce);
        finder.setPattern("c");
        QTRY_COMPARE(finder.count(), 24000);
    }

    void changesAddUp() {
        // Two rounds of random edits as one list, against the texts themselves.
        QRandomGenerator random(11);
        const auto edits = [&](qint64 size) {
            std::vector<Edit> list;
            for (qint64 at = random.bounded(4); at <= size; at += 1 + random.bounded(6)) {
                const qint64 removed = random.bounded(int(std::min<qint64>(4, size - at + 1)));
                list.push_back({at, removed, QByteArray(random.bounded(4), char('A' + random.bounded(26)))});
                at += removed;
            }
            return list;
        };
        const auto changes = [](const std::vector<Edit> &list) {
            std::vector<Change> result;
            for (const Edit &edit : list)
                result.push_back({edit.pos, edit.removed, edit.inserted.size()});
            return result;
        };
        // What they leave alone is the same in both.
        const auto fits = [](const std::vector<Change> &list, const QByteArray &before, const QByteArray &after) {
            qint64 from = 0, to = 0;
            for (const Change &change : list) {
                const qint64 same = change.pos - from;
                if (same < 0 || change.removed < 0 || change.added < 0 || before.mid(from, same) != after.mid(to, same))
                    return false;
                from = change.pos + change.removed;
                to += same + change.added;
            }
            return before.mid(from) == after.mid(to);
        };
        for (int round = 0; round < 3000; ++round) {
            QByteArray bytes;
            for (int i = random.bounded(30); i > 0; --i)
                bytes += char('a' + random.bounded(26));
            Text text = Text::fromBytes(bytes);
            const auto first = edits(text.size());
            text.replace(first);
            const auto second = edits(text.size());
            text.replace(second);
            const auto both = followedBy(changes(first), changes(second));
            QVERIFY(fits(both, bytes, text.bytes()));
            QVERIFY(fits(reversed(both), text.bytes(), bytes));
        }
        // Edits apart from each other stay apart.
        QCOMPARE(followedBy({{0, 1, 1}, {4, 1, 1}}, {{1, 0, 1}, {5, 0, 1}}).size(), size_t(2));
    }

    void typingAfterReplaceAllIsItsOwnStep() {
        Editing e("a a\n");
        Finder finder;
        finder.setView(&e.view);
        finder.setActive(true);
        finder.setPattern("a");
        QTRY_COMPARE(finder.count(), 2);
        e.view.select(Selection::at(4));
        e.key(Qt::Key_X, {}, "x");
        QTRY_COMPARE(finder.count(), 2);
        QSignalSpy replaced(&finder, &Finder::replaced);
        finder.setProperty("replacement", "b");
        finder.replaceAll();
        QVERIFY(replaced.wait());
        QCOMPARE(e.text(), QByteArray("b b\nx"));
        e.key(Qt::Key_Y, {}, "y");
        QCOMPARE(e.text(), QByteArray("yb b\nx"));
        e.view.undo();
        QCOMPARE(e.text(), QByteArray("b b\nx")); // only the typing
    }

    void lineEndingsFollowTheFile() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "one\r\ntwo\r\n"));
        Document document(dir.path() + "/document");
        document.open(path);
        EditorView view;
        view.setSize({600, 400});
        view.setDocument(&document);
        QVERIFY(document.crlf());
        QVERIFY(write(path, "one\ntwo\n")); // as dos2unix does
        document.checkDisk();
        QCOMPARE(document.text().bytes(), QByteArray("one\ntwo\n"));
        view.select(Selection::at(3));
        QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, {}, "\r");
        QCoreApplication::sendEvent(&view, &enter);
        QCOMPARE(document.text().bytes(), QByteArray("one\n\ntwo\n"));
        view.undo();
        view.undo(); // the file as it was before
        QCOMPARE(document.text().bytes(), QByteArray("one\r\ntwo\r\n"));
        QVERIFY(document.crlf());
        view.redo();
        QVERIFY(!document.crlf());
    }

    void aTabInAColumnLeavesTheCaretAfterIt() {
        Editing e("abcdef\nabcdef\n");
        e.document.softTabs = false;
        e.column(0, 2, 1, 2);
        e.key(Qt::Key_Tab);
        QCOMPARE(e.text(), QByteArray("ab\tcdef\nab\tcdef\n"));
        e.key(Qt::Key_X, {}, "!");
        QCOMPARE(e.text(), QByteArray("ab\t!cdef\nab\t!cdef\n"));
    }

    void aSavedFileIsOnDiskBeforeTheJournalSaysSo() {
        QTemporaryDir dir;
        const QString folder = QDir(dir.path()).canonicalPath() + "/files", path = folder + "/file";
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(write(path, "old\n"));
        Document document(dir.path() + "/document");
        document.open(path);
        document.apply({{0, 3, "new"}}, Selection::at(3));
        {
            const std::lock_guard lock(diskMutex);
            diskLog.clear();
        }
        QSignalSpy saved(&document, &Document::saved);
        document.save();
        QVERIFY(saved.wait());
        const std::lock_guard lock(diskMutex);
        const qsizetype renamed = diskLog.indexOf("rename " + path);
        QVERIFY2(renamed >= 0, qPrintable(diskLog.join('\n')));
        QVERIFY2(diskLog.indexOf("sync " + folder, renamed) > renamed, qPrintable(diskLog.join('\n')));
    }

    void anOlderFileAfterAPowerCutLosesNothing() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "old\n"));
        {
            Workspace workspace(dir.path() + "/state");
            workspace.restoreSession();
            Document *document = workspace.openPath(path);
            document->apply({{0, 3, "new work"}}, Selection::at(8));
            document->save();
            QTRY_VERIFY(!document->dirty() && !document->saving());
        }
        // The new file never got its name.
        QVERIFY(QFile::remove(path));
        QVERIFY(write(path, "old\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        Document *document = workspace.current();
        QCOMPARE(document->path(), path);
        QCOMPARE(document->text().bytes(), QByteArray("old\n"));
        QVERIFY(!document->dirty());
        document->undo();
        QCOMPARE(document->text().bytes(), QByteArray("new work\n"));
        QVERIFY(document->dirty());
    }

    void savingAsAFileInAnotherTabIsRefused() {
        QTemporaryDir dir;
        const QString a = dir.path() + "/a", b = dir.path() + "/b", link = dir.path() + "/link";
        QVERIFY(write(a, "a\n") && write(b, "b\n") && QFile::link(b, link));
        FakePicker picker;
        Workspace workspace(dir.path() + "/state", &picker);
        workspace.restoreSession();
        Document *other = workspace.openPath(b);
        other->apply({{0, 0, "unsaved "}}, Selection::at(0));
        Document *document = workspace.openPath(a);
        for (const QString &path : {b, link}) { // by another name it is the same file
            workspace.clearMessage();
            picker.savePath = path;
            workspace.saveAs();
            QVERIFY(workspace.message().contains(path));
            QVERIFY(!document->saving());
            QCOMPARE(document->path(), a);
        }
        QCOMPARE(read(b), QByteArray("b\n"));
        QVERIFY(!other->conflict());
        // Its own name, and one nobody has, are fine.
        for (const QString &path : {a, dir.path() + "/c"}) {
            picker.savePath = path;
            workspace.saveAs();
            QTRY_VERIFY(!document->saving());
            QCOMPARE(document->path(), path);
            QCOMPARE(read(path), QByteArray("a\n"));
        }
    }

    void tabsClosedWithoutSavingComeBack() {
        // Not under /tmp, whose files leave nothing behind.
        QTemporaryDir dir(QDir::currentPath() + "/discarded-XXXXXX");
        const QString path = dir.path() + "/file", state = dir.path() + "/state";
        QVERIFY(write(path, "file\n"));
        const auto kept = [&] { return QDir(state + "/discarded").entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(); };
        {
            Workspace workspace(state);
            workspace.restoreSession();
            Document *draft = workspace.newWith("a draft");
            draft->apply({{0, 1, "my"}}, Selection::at(2));
            workspace.closeWithoutSaving(draft);
            Document *document = workspace.openPath(path);
            document->apply({{0, 0, "changed "}}, Selection::at(8));
            workspace.closeWithoutSaving(document);
            QCOMPARE(kept(), 2);
        }
        Workspace workspace(state); // also after a restart
        workspace.restoreSession();
        QCOMPARE(workspace.count(), 1);
        // With the file open, only what isn't in its way comes back.
        Document *open = workspace.openPath(path);
        QCOMPARE(open->text().bytes(), QByteArray("file\n"));
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->text().bytes(), QByteArray("my draft"));
        QVERIFY(workspace.current()->path().isEmpty());
        QVERIFY(workspace.current()->dirty());
        workspace.current()->undo();
        QCOMPARE(workspace.current()->text().bytes(), QByteArray("a draft"));
        workspace.reopenClosed();
        QVERIFY(workspace.message().contains(path));
        QCOMPARE(workspace.count(), 2);
        workspace.close(int(0));
        QCOMPARE(workspace.count(), 1);
        workspace.reopenClosed(); // it made way, as asked
        QCOMPARE(workspace.current()->path(), path);
        QCOMPARE(workspace.current()->text().bytes(), QByteArray("changed file\n"));
        workspace.closeWithoutSaving(workspace.current());
        QCOMPARE(kept(), 1);
        // Without having been asked, the last one closed comes first.
        workspace.openPath(path);
        workspace.close(workspace.currentIndex());
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->text().bytes(), QByteArray("file\n"));
        workspace.close(workspace.currentIndex());
        QCOMPARE(kept(), 1);
        // None are kept when none are to be, or for a temporary file.
        QVERIFY(workspace.keepsDiscarded(path));
        QVERIFY(workspace.keepsDiscarded({}));
        QVERIFY(!workspace.keepsDiscarded("/tmp/file"));
        workspace.keepClosed(0);
        QCOMPARE(kept(), 0);
        QVERIFY(!workspace.keepsDiscarded({}));
        workspace.closeWithoutSaving(workspace.newWith("gone"));
        QCOMPARE(kept(), 0);
    }

    void textThatWasNotSavedOutlastsManyClosedFiles() {
        QTemporaryDir dir(QDir::currentPath() + "/discarded-XXXXXX");
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        workspace.closeWithoutSaving(workspace.newWith("a draft"));
        for (int i = 0; i < 60; ++i) {
            const QString path = dir.path() + "/" + QString::number(i);
            QVERIFY(write(path, "text\n"));
            workspace.openPath(path);
            workspace.close(workspace.currentIndex());
        }
        for (int i = 0; i < 50; ++i)
            workspace.reopenClosed();
        QCOMPARE(workspace.current()->path(), dir.path() + "/10");
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->text().bytes(), QByteArray("a draft"));
    }

    void anotherProgramsChangeRightAfterASaveIsSeen() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file", other = dir.path() + "/other";
        for (const bool inPlace : {false, true}) {
            QFile::remove(path);
            QVERIFY(write(path, "file\n"));
            if (inPlace) // a file with another name is written in place
                QVERIFY(::link(QFile::encodeName(path).constData(), QFile::encodeName(other).constData()) == 0);
            Document document(dir.path() + (inPlace ? "/two" : "/one"));
            document.open(path);
            document.apply({{0, 0, "my "}}, Selection::at(3));
            document.save();
            // Written, but this thread doesn't know yet.
            QThreadPool::globalInstance()->waitForDone();
            QCOMPARE(read(path), QByteArray("my file\n"));
            QVERIFY(write(path, "formatted\n"));
            QTRY_VERIFY(!document.saving());
            QCOMPARE(document.text().bytes(), QByteArray("formatted\n"));
            QVERIFY(!document.dirty());
        }
    }

    void aSaveKnowsItsOwnFile() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "file\n"));
        QVERIFY(::chmod(QFile::encodeName(path).constData(), 02750) == 0);
        Document document(dir.path() + "/document");
        document.open(path);
        for (const bool inPlace : {false, true}) {
            if (inPlace)
                QVERIFY(::link(QFile::encodeName(path).constData(), QFile::encodeName(path + "2").constData()) == 0);
            document.apply({{0, 0, "my "}}, Selection::at(3));
            document.save();
            QTRY_VERIFY(!document.saving());
            QVERIFY(!document.dirty() && !document.conflict());
            struct stat info;
            QVERIFY(::stat(QFile::encodeName(path).constData(), &info) == 0);
            QCOMPARE(int(info.st_mode & 07777), 02750);
        }
        QCOMPARE(read(path), QByteArray("my my file\n"));
    }

    void aCaretFromBeforeACrashIsNotInsideACharacter() {
        QTemporaryDir dir;
        const QString folder = dir.path() + "/document";
        {
            Document document(folder);
            document.apply({{0, 0, "\u00e9\u00e9\u00e9"}}, Selection::at(6));
        }
        Document document(folder);
        document.selection = Selection::range(1, 3); // as an older session has it
        QVERIFY(document.restore());
        QCOMPARE(document.selection.anchor, 0);
        QCOMPARE(document.selection.caret, 2);
    }

    void aFileInAClosedFolderIsNotNew() {
        if (::geteuid() == 0)
            QSKIP("root can enter every folder");
        QTemporaryDir dir;
        const QString folder = dir.path() + "/private", path = folder + "/file";
        QVERIFY(QDir().mkpath(folder));
        QVERIFY(write(path, "text\n"));
        const auto mode = [&](mode_t to) { return ::chmod(QFile::encodeName(folder).constData(), to) == 0; };
        const auto back = qScopeGuard([&] { mode(0700); });
        QVERIFY(mode(0));
        Document document(dir.path() + "/document");
        QSignalSpy failed(&document, &Document::failed);
        document.open(path);
        QCOMPARE(failed.count(), 1);
        QVERIFY(mode(0700));
        document.checkDisk(); // now it can be read
        QCOMPARE(document.text().bytes(), QByteArray("text\n"));
        document.open(dir.path() + "/new"); // and this one is new
        QCOMPARE(failed.count(), 1);
    }

    void changesToAFileComeBackOverIt() {
        QTemporaryDir dir(QDir::currentPath() + "/discarded-XXXXXX");
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "file\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        Document *document = workspace.openPath(path);
        document->apply({{0, 0, "changed "}}, Selection::at(8));
        workspace.closeWithoutSaving(document);
        workspace.reopenClosed();
        document = workspace.current();
        QCOMPARE(document->path(), path);
        QCOMPARE(document->text().bytes(), QByteArray("changed file\n"));
        QVERIFY(document->dirty());
        QVERIFY(!document->conflict());
        QCOMPARE(read(path), QByteArray("file\n"));
        document->save();
        QTRY_COMPARE(read(path), QByteArray("changed file\n"));
        QTRY_VERIFY(!document->saving());
    }

    void closedFilesOpenAgainAfterARestart() {
        QTemporaryDir dir(QDir::currentPath() + "/closed-XXXXXX");
        const QString state = dir.path() + "/state";
        {
            Workspace workspace(state);
            workspace.restoreSession();
            for (const QString name : {"/a", "/b"}) {
                QVERIFY(write(dir.path() + name, "text\n"));
                workspace.openPath(dir.path() + name);
            }
            // A temporary file leaves no trace of its name.
            QTemporaryDir passing("/tmp/galley-XXXXXX");
            QVERIFY(write(passing.path() + "/secret", "text\n"));
            workspace.openPath(passing.path() + "/secret");
            while (!workspace.current()->path().isEmpty())
                workspace.close(0);
        }
        QVERIFY(!read(state + "/session.json").contains("secret"));
        Workspace workspace(state);
        workspace.restoreSession();
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->path(), dir.path() + "/b");
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->path(), dir.path() + "/a");
    }

    void aMissingFileIsSpokenOf() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file", state = dir.path() + "/state";
        QVERIFY(write(path, "text\n"));
        {
            Workspace workspace(state);
            workspace.restoreSession();
            workspace.openPath(path);
        }
        QVERIFY(QFile::rename(path, path + ".away"));
        Workspace workspace(state);
        workspace.restoreSession();
        QVERIFY(workspace.message().contains(path));
        workspace.reopenClosed();
        QVERIFY(workspace.current()->path().isEmpty());
        // Its disk is there again.
        QVERIFY(QFile::rename(path + ".away", path));
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->path(), path);
    }

    void theSameTabIsShownWhenFilesAreGone() {
        QTemporaryDir dir;
        const QString state = dir.path() + "/state";
        QVERIFY(QDir().mkpath(state));
        QByteArray entries;
        for (int i = 0; i < 5; ++i) {
            const QString path = dir.path() + "/file" + QString::number(i);
            if (i != 0 && i != 2) // those two were deleted since
                QVERIFY(write(path, "text\n"));
            entries += QByteArray(i ? "," : "") + "{\"id\":\"d" + QByteArray::number(i) + "\",\"path\":\"" + path.toUtf8() + "\"}";
        }
        QVERIFY(write(state + "/session.json", "{\"current\":3,\"documents\":[" + entries + "]}"));
        Workspace workspace(state);
        workspace.restoreSession();
        QCOMPARE(workspace.count(), 3);
        QCOMPARE(workspace.current()->title(), QString("file3"));
    }

    void aSaveEndingAfterItsTabClosedRemovesNothing() {
        // Not under /tmp, whose files leave nothing behind.
        QTemporaryDir dir(QDir::currentPath() + "/closing-XXXXXX");
        const QString path = dir.path() + "/file", state = dir.path() + "/state", here = dir.path() + "/here";
        QVERIFY(write(path, "file\n"));
        QVERIFY(QDir().mkpath(here + "/folder"));
        QVERIFY(write(here + "/precious", "text\n"));
        // What went wrong emptied the working directory: let it be this one.
        const QString before = QDir::currentPath();
        const auto back = qScopeGuard([&] { QDir::setCurrent(before); });
        QVERIFY(QDir::setCurrent(here));
        Workspace workspace(state);
        workspace.restoreSession();
        Document *document = workspace.openPath(path);
        document->apply({{0, 0, "changed "}}, Selection::at(8));
        QPointer<Document> closed(document);
        document->save();
        QThreadPool::globalInstance()->waitForDone(); // written, but not yet told
        workspace.closeWithoutSaving(document);
        QTRY_VERIFY(!closed);
        QCOMPARE(read(here + "/precious"), QByteArray("text\n"));
        QVERIFY(QFile::exists(here + "/folder"));
        QVERIFY(!Document::canRestore(state + "/documents"));
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->text().bytes(), QByteArray("changed file\n"));
    }

    void aClosedDocumentStartsNoRecovery() {
        QTemporaryDir dir;
        Document document(dir.path() + "/document");
        QVERIFY(write(dir.path() + "/file", "text\n"));
        document.open(dir.path() + "/file");
        document.discard();
        document.apply({{0, 0, "late "}}, Selection::at(0));
        QVERIFY(!QFile::exists(dir.path() + "/document"));
        document.moveRecovery({});
        QVERIFY(QFile::exists(dir.path() + "/file"));
    }

    void anUnreadableCopyIsMadeUpForByTheFile() {
        QCOMPARE(Text::fromStorage(nullptr).size(), 0);
        if (::geteuid() == 0)
            QSKIP("root can read everything");
        QTemporaryDir dir;
        const QString path = dir.path() + "/file", folder = dir.path() + "/document";
        QVERIFY(write(path, "hello\n"));
        {
            Document document(folder);
            document.open(path);
            document.apply({{0, 1, "J"}}, Selection::at(1));
        }
        const auto copies = QDir(folder).entryInfoList({"base-*"}, QDir::Files);
        QCOMPARE(copies.size(), 1);
        QVERIFY(QFile::setPermissions(copies[0].filePath(), {}));
        {
            Document document(folder);
            QVERIFY(document.restore());
            QCOMPARE(document.text().bytes(), QByteArray("Jello\n"));
        }
        QVERIFY(write(path, "another\n"));
        Document document(folder);
        QVERIFY(!document.restore());
    }

    void settingsThatAreNotNumbersAreNotZero() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/galley.conf";
        for (const QByteArray bad : {"", "30d", "nan", "1,5"}) {
            QVERIFY(write(path, "[history]\ndays=" + bad + "\n[font]\nsize=" + bad + "\nlineHeight=" + bad + "\n[view]\nzoom=" + bad + "\n"));
            const Settings settings(path);
            QCOMPARE(settings.historyDays(), 30);
            QCOMPARE(settings.fontSize(), 14.0);
            QCOMPARE(settings.lineHeight(), 1.35);
        }
        QVERIFY(write(path, "[history]\ndays=0\n[font]\nsize=20\n"));
        const Settings settings(path);
        QCOMPARE(settings.historyDays(), 0);
        QCOMPARE(settings.fontSize(), 20.0);
    }

    void savingSomewhereElseEntirelyLeavesTheFile() {
        QCOMPARE(PortalFilePicker::localPath("file:///a/b%20c"), QString("/a/b c"));
        QCOMPARE(PortalFilePicker::localPath("sftp://host/a"), QString());
        QCOMPARE(PortalFilePicker::localPath("file:///a%00b"), QString());
        struct : FilePicker {
            void openFiles(const QString &) override {}
            void saveFile(const QString &, const QString &) override { emit saveSelected({}); }
        } picker;
        QTemporaryDir dir;
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "file\n"));
        Workspace workspace(dir.path() + "/state", &picker);
        workspace.restoreSession();
        Document *document = workspace.openPath(path);
        document->apply({{0, 0, "changed "}}, Selection::at(8));
        workspace.saveAs();
        QVERIFY(!document->saving());
        QCOMPARE(read(path), QByteArray("file\n"));
    }

    void oneLargeDiscardedTabLeavesTheOthers() {
        QTemporaryDir dir;
        const QString state = dir.path() + "/state", old = state + "/closed/old", large = state + "/discarded/large";
        QVERIFY(QDir().mkpath(old));
        QVERIFY(write(old + "/journal", "text"));
        QTest::qWait(20);
        QVERIFY(QDir().mkpath(large));
        QVERIFY(write(large + "/base-0", {}));
        QVERIFY(QFile::resize(large + "/base-0", 300ll * 1024 * 1024)); // takes no room
        Workspace workspace(state);
        workspace.keepClosed(30);
        QVERIFY(!QFile::exists(large)); // more than is kept in all
        QVERIFY(QFile::exists(old));
    }

    void wrappedRowsFollowTheTabSize() {
        Editing e((QByteArray(20, '\t') + "word word word word word\n").repeated(5));
        e.view.setProperty("wrap", true);
        const auto fresh = [&] {
            EditorView view;
            view.setSize(e.view.size());
            view.setProperty("wrap", true);
            view.setDocument(&e.document);
            return view.contentHeight();
        };
        double height = 0;
        for (const int indent : {-8, -2, -8}) {
            e.document.chooseIndent(indent);
            QVERIFY(e.view.contentHeight() != height);
            height = e.view.contentHeight();
            QCOMPARE(height, fresh());
            e.key(Qt::Key_Home, Qt::ControlModifier);
            for (int i = 0; i < 40; ++i)
                e.key(Qt::Key_Down);
            QCOMPARE(e.view.caretLine(), 6);
        }
    }

    void whatIsScrolledPastIsNotHighlighted() {
        Editing e(QByteArray(1000, 'a') + "\n");
        QQuickWindow window;
        window.resize(600, 400);
        e.view.setParentItem(window.contentItem());
        e.view.setSelectionColor(Qt::red);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        const auto red = [&](const Selection &selection) {
            e.document.selection = selection;
            e.view.update();
            const QImage image = window.grabWindow();
            int count = 0;
            for (int y = 0; y < image.height(); ++y)
                for (int x = 0; x < image.width(); ++x)
                    count += image.pixelColor(x, y) == QColor(Qt::red);
            return count;
        };
        QVERIFY(red(Selection::range(0, 80)) > 0); // and how wide the line is, known once drawn
        e.view.setProperty("scrollX", 3000.0);
        QCOMPARE(e.view.property("scrollX").toDouble() > 2000, true);
        QCOMPARE(red(Selection::range(0, 80)), 0);
        QVERIFY(red(Selection::range(0, 1000)) > 0);
        e.view.setParentItem(nullptr);
    }

    void dialogsAndTheFindBarKeepWhatTheyHave() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        Theme theme(dir.path());
        App galley(dir.path() + "/state", dir.path() + "/galley.conf", nullptr);
        QVERIFY(write(dir.path() + "/a", "foo fooo bar\n"));
        QVERIFY(write(dir.path() + "/b", "other\n"));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        galley.install(engine);
        galley.workspace.restoreSession();
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        auto *editor = qobject_cast<EditorView *>(item(window->contentItem(), "editor"));
        Document *b = galley.workspace.openPath(dir.path() + "/b"), *a = galley.workspace.openPath(dir.path() + "/a");

        // A layout may report the keys for this in several ways at once.
        QTest::keyClick(window, Qt::Key_Bar, Qt::ControlModifier);
        QTRY_COMPARE(window->property("bar").toString(), QString("filter"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_COMPARE(window->property("bar").toString(), QString());
        QVERIFY(QMetaObject::invokeMethod(window->findChild<QObject *>("filterShortcut"), "activatedAmbiguously"));
        QCOMPARE(window->property("bar").toString(), QString("filter"));
        QTest::keyClick(window, Qt::Key_Escape);

        // Going from finding to replacing keeps the expression.
        const auto pattern = [&] { return galley.finder.property("pattern").toString(); };
        QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
        QTRY_VERIFY(item(window->contentItem(), "findField")->hasActiveFocus());
        galley.finder.setRegex(true);
        for (const char c : QByteArray("fo+"))
            QTest::keyClick(window, c);
        QTRY_COMPARE(galley.finder.position(), 1);
        for (const auto key : {Qt::Key_H, Qt::Key_F}) {
            QTest::keyClick(window, key, Qt::ControlModifier);
            QCOMPARE(pattern(), QString("fo+"));
            QVERIFY(galley.finder.property("regex").toBool());
        }
        editor->forceActiveFocus(); // the match is still selected
        QTest::keyClick(window, Qt::Key_H, Qt::ControlModifier);
        QCOMPARE(pattern(), QString("fo+"));
        // Something else selected in the text is what to find next.
        editor->forceActiveFocus();
        editor->select(Selection::range(9, 12));
        QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
        QCOMPARE(pattern(), QString("bar"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(editor->hasActiveFocus());

        // Another tab coming up doesn't take the keyboard from a question.
        a->apply({{0, 0, "mine "}}, Selection::at(0));
        QVERIFY(write(dir.path() + "/a", "theirs, and longer\n"));
        a->save();
        auto *question = window->findChild<QObject *>("overwriteDialog");
        QTRY_VERIFY(question->property("opened").toBool());
        galley.workspace.openPath(dir.path() + "/b");
        QCOMPARE(galley.workspace.current(), b);
        QVERIFY(!editor->hasActiveFocus());
        QTest::keyClick(window, 'q');
        QCOMPARE(b->text().bytes(), QByteArray("other\n"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!question->property("visible").toBool());
        QTRY_VERIFY(editor->hasActiveFocus());
    }

    void keysStayWithWhatIsOpen() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        Theme theme(dir.path());
        App galley(dir.path() + "/state", dir.path() + "/galley.conf", nullptr);
        QVERIFY(write(dir.path() + "/a", "foo foo\n"));
        QVERIFY(write(dir.path() + "/b", "foo foo\n"));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        galley.install(engine);
        galley.workspace.restoreSession();
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        galley.workspace.openPath(dir.path() + "/b");
        Document *a = galley.workspace.openPath(dir.path() + "/a");
        const auto bar = [&] { return window->property("bar").toString(); };
        const auto label = [&] { return item(window->contentItem(), "findCount")->property("text").toString(); };
        QCOMPARE(item(window->contentItem(), "filterError")->property("textFormat").toInt(), int(Qt::PlainText));

        QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
        for (const char c : QByteArray("foo"))
            QTest::keyClick(window, c);
        QTRY_COMPARE(galley.finder.count(), 2);
        const int count = galley.workspace.count();
        const bool wrap = galley.settings.property("wrap").toBool();
        QStringList wrong;
        for (const char *name : {"closeDialog", "overwriteDialog", "help", "fontPicker"}) {
            auto *popup = window->findChild<QObject *>(name);
            for (const QKeyCombination key : {Qt::CTRL | Qt::Key_N, Qt::CTRL | Qt::SHIFT | Qt::Key_D, Qt::CTRL | Qt::Key_L,
                                              Qt::CTRL | Qt::Key_PageDown, Qt::CTRL | Qt::Key_1, Qt::ALT | Qt::Key_Z,
                                              QKeyCombination(Qt::Key_Escape)}) {
                QVERIFY(QMetaObject::invokeMethod(popup, "open"));
                QTRY_VERIFY(popup->property("opened").toBool());
                QTest::keyClick(window, key.key(), key.keyboardModifiers());
                const bool escape = key.key() == Qt::Key_Escape;
                if (galley.workspace.count() != count || galley.workspace.current() != a || a->text().bytes() != "foo foo\n" || bar() != "find"
                    || galley.settings.property("wrap").toBool() != wrap || popup->property("opened").toBool() == escape)
                    wrong << QString(name) + " " + QKeySequence(key).toString();
                while (galley.workspace.count() > count)
                    galley.workspace.closeWithoutSaving(galley.workspace.current());
                while (a->dirty())
                    a->undo();
                galley.workspace.setCurrentIndex(count - 1);
                galley.settings.setProperty("wrap", wrap);
                QMetaObject::invokeMethod(popup, "close");
                window->setProperty("bar", "find");
                galley.finder.setActive(true);
            }
        }
        QCOMPARE(wrong.join(", "), QString());

        // While it replaces, it says so, and Escape stops just that.
        QTRY_COMPARE(galley.finder.count(), 2);
        for (int i = 0; i < 2; ++i) {
            {
                const Held held;
                galley.finder.replaceAll();
                QCOMPARE(label(), QString("Replacing… Esc cancels"));
                QVERIFY(galley.finder.error().isEmpty()); // the one before was cancelled
                QTest::keyClick(window, Qt::Key_Escape);
                QCOMPARE(bar(), QString("find"));
            }
            QTRY_COMPARE(label(), QString("Cancelled."));
            QCOMPARE(a->text().bytes(), QByteArray("foo foo\n"));
        }
    }

    void draggingPastTheEdgeEndsWithTheDrag() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        Theme theme(dir.path());
        App galley(dir.path() + "/state", dir.path() + "/galley.conf", nullptr);
        QVERIFY(write(dir.path() + "/long", QByteArray("word word word\n").repeated(2000)));
        QVERIFY(write(dir.path() + "/short", "short\n"));
        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        galley.install(engine);
        galley.workspace.restoreSession();
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        auto *editor = qobject_cast<EditorView *>(item(window->contentItem(), "editor"));
        Document *brief = galley.workspace.openPath(dir.path() + "/short");
        galley.workspace.openPath(dir.path() + "/long");
        QTest::qWait(50);
        const QPoint inside = editor->mapToScene({120, 60}).toPoint();
        const QPoint below = editor->mapToScene({120, editor->height() + 10}).toPoint();
        const auto dragBelow = [&](Qt::KeyboardModifiers modifiers) {
            const double from = editor->scrollY();
            QTest::mouseEvent(QTest::MouseMove, window, Qt::LeftButton, modifiers, below);
            return QTest::qWaitFor([&] { return editor->scrollY() > from; });
        };

        // Without the mouse, it stops.
        QTest::mousePress(window, Qt::LeftButton, {}, inside);
        QVERIFY(dragBelow({}));
        QVERIFY(window->mouseGrabberItem());
        window->mouseGrabberItem()->ungrabMouse();
        const double stopped = editor->scrollY();
        QTest::qWait(100);
        QCOMPARE(editor->scrollY(), stopped);
        QTest::mouseRelease(window, Qt::LeftButton, {}, below);

        // The second click of a double one takes away the caret of the first.
        editor->setProperty("scrollY", 0);
        editor->select(Selection::at(0));
        QTest::mouseClick(window, Qt::LeftButton, Qt::ControlModifier, inside);
        QTest::mousePress(window, Qt::LeftButton, Qt::ControlModifier, inside);
        QMouseEvent twice(QEvent::MouseButtonDblClick, QPointF(inside), QPointF(inside), QPointF(inside), Qt::LeftButton,
                          Qt::LeftButton, Qt::ControlModifier);
        QCoreApplication::sendEvent(window, &twice);
        QVERIFY(dragBelow(Qt::ControlModifier));
        QTest::mouseRelease(window, Qt::LeftButton, Qt::ControlModifier, below);

        // Another tab doesn't go on with the selection of this one.
        editor->setProperty("scrollY", 0);
        editor->select(Selection::at(0));
        QTest::mousePress(window, Qt::LeftButton, {}, inside);
        QVERIFY(dragBelow({}));
        galley.workspace.openPath(dir.path() + "/short");
        QCOMPARE(galley.workspace.current(), brief);
        QTest::qWait(100);
        QCOMPARE(brief->selection.anchor, 0);
        QCOMPARE(brief->selection.caret, 0);
        QTest::mouseRelease(window, Qt::LeftButton, {}, below);
    }

    void wholeLineSelectionsAreFilteredWhole() {
        Editing e("b\na\nkeep\nd\nc\n");
        Selection s = Selection::range(9, 13);
        s.others = {{0, 4}};
        e.view.select(s);
        QCOMPARE(e.view.selectedText(), QByteArray("b\na\nd\nc\n"));
        e.view.replaceSelectionOrAll("# b\n# a\n# d\n# c\n");
        QCOMPARE(e.text(), QByteArray("# b\n# a\nkeep\n# d\n# c\n"));
        e.document.undo();
        e.view.select(s);
        e.view.replaceSelectionOrAll("a\nb\nc\nd\n");
        QCOMPARE(e.text(), QByteArray("a\nb\nkeep\nc\nd\n"));
        e.document.undo();
        e.view.select(s);
        e.view.replaceSelectionOrAll("one\n"); // fewer than there were
        QCOMPARE(e.text(), QByteArray("one\nkeep\n"));
    }

    void theLastLineIsIndentedWithoutItsEnd() {
        Editing e("one\ntwo");
        e.view.select(Selection::range(4, 7));
        e.key(Qt::Key_Tab);
        QCOMPARE(e.text(), QByteArray("one\n    two"));
        Editing words("a\nb a\na");
        words.view.selectAllOf({{0, 1}, {4, 5}, {6, 7}});
        words.key(Qt::Key_Tab);
        QCOMPARE(words.text(), QByteArray("    \nb   \n    "));
    }

    void aNewLineInAColumnGoesInEveryRow() {
        Editing e("one\ntwo\nthree\n");
        e.column(0, 1, 2, 1);
        e.key(Qt::Key_Return);
        QCOMPARE(e.text(), QByteArray("o\nne\nt\nwo\nt\nhree\n"));
    }

    void undoForgetsWhereUpAndDownWereGoing() {
        Editing e("ab\n0123456789\n0123456789\n");
        e.view.select(Selection::at(1));
        e.key(Qt::Key_Q, {}, "q");
        e.view.select(Selection::at(14));
        e.key(Qt::Key_Up);
        e.document.undo();
        QCOMPARE(e.document.selection.caret, 1);
        e.key(Qt::Key_Down);
        QCOMPARE(e.document.selection.caret, 4);
    }

    void twoCommentsOnALineAreNotOne() {
        Editing e("/* a */ color: red; /* b */\n");
        e.document.chooseLanguage("css");
        e.view.toggleComment();
        QCOMPARE(e.text(), QByteArray("/* /* a *\\/ color: red; /* b *\\/ */\n"));
        e.view.toggleComment();
        QCOMPARE(e.text(), QByteArray("/* a */ color: red; /* b */\n"));
    }

    void oneLineKeepsTheLineEndings() {
        Editing e("one\r\ntwo\r\n");
        e.view.selectAll();
        e.view.insert("x");
        e.view.insert("y");
        e.document.undo();
        QCOMPARE(e.text(), QByteArray("x"));
        QVERIFY(e.document.crlf());
    }

    void pastedTextBringsItsIndentation() {
        QTemporaryDir dir;
        Document document(dir.path() + "/document");
        document.apply({{0, 0, "a {\n\tb\n\tc\n}\n"}}, Selection::at(0));
        QVERIFY(!document.softTabs);
        Document other(dir.path() + "/other");
        other.apply({{0, 0, "a"}}, Selection::at(0));
        other.apply({{1, 0, ":\n  b\n  c\n"}}, Selection::at(0));
        QCOMPARE(other.tabSize, 4);
        QSignalSpy saved(&other, &Document::saved);
        other.save(dir.path() + "/x.py");
        QVERIFY(saved.wait());
        QCOMPARE(other.tabSize, 2);
        other.save(dir.path() + "/Makefile");
        QVERIFY(saved.wait());
        QVERIFY(!other.softTabs);
        other.save(dir.path() + "/x.py");
        QVERIFY(saved.wait());
        QVERIFY(other.softTabs);
    }

    void aLongLineIsStillScrolledAfterItsTabWasLeft() {
        Editing e(QByteArray(3000, 'x') + "\n");
        e.view.goToLine(1);
        e.key(Qt::Key_End);
        const double x = e.view.scrollX();
        QVERIFY(x > 1000);
        QTemporaryDir dir;
        Document other(dir.path() + "/document");
        e.view.setDocument(&other);
        e.view.setDocument(&e.document);
        QCOMPARE(e.view.scrollX(), x);
        // Larger text moves the caret, and what is shown with it.
        for (const int size : {20, 21}) {
            e.view.setProperty("fontSize", size);
            const double caret = e.view.inputMethodQuery(Qt::ImCursorRectangle).toRectF().x();
            QVERIFY(caret > 0 && caret < e.view.width());
        }
    }

    void changesDuringACommandAreSeenAfterIt() {
        Editing e("one\n");
        e.document.setLocked(true);
        QVERIFY(write(e.dir.path() + "/file", "theirs, longer\n"));
        e.document.checkDisk();
        QCOMPARE(e.text(), QByteArray("one\n"));
        e.document.setLocked(false);
        e.document.apply({{0, 0, "my "}}, Selection::at(3));
        QTRY_VERIFY(e.document.conflict());
        QCOMPARE(e.text(), QByteArray("my one\n"));
    }

    void aFilePutBackAsItWasIsNoConflict() {
        Editing e("one\n");
        const QString path = e.dir.path() + "/file";
        e.document.apply({{0, 0, "my "}}, Selection::at(3));
        QVERIFY(QFile::rename(path, path + ".backup"));
        QVERIFY(write(path, "theirs, longer\n"));
        e.document.checkDisk();
        QVERIFY(e.document.conflict());
        QVERIFY(QFile::remove(path) && QFile::rename(path + ".backup", path));
        e.document.checkDisk();
        QVERIFY(!e.document.conflict());
    }

    void aTouchedFileIsStillTheSavedOneAfterACrash() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "one\n"));
        Document document(dir.path() + "/document");
        document.open(path);
        document.apply({{0, 0, "my "}}, Selection::at(3));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadWrite));
        QVERIFY(file.setFileTime(QDateTime::currentDateTime().addSecs(60), QFileDevice::FileModificationTime));
        file.close();
        document.checkDisk();
        document.syncNow();
        QVERIFY(QDir().mkpath(dir.path() + "/copy"));
        for (const QString &name : QDir(document.folder()).entryList(QDir::Files))
            QVERIFY(QFile::copy(document.folder() + "/" + name, dir.path() + "/copy/" + name));
        Document again(dir.path() + "/copy");
        QVERIFY(again.restore());
        QTRY_VERIFY(!again.loading());
        QCOMPARE(again.text().bytes(), QByteArray("my one\n"));
        QVERIFY(again.dirty());
        again.undo();
        QVERIFY(!again.dirty());
    }

    void aFileIsNoticedWhenItsFolderComesBack() {
        QTemporaryDir dir;
        const QString folder = dir.path() + "/a/b";
        QVERIFY(QDir().mkpath(folder) && write(folder + "/file", "one\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        Document *document = workspace.openPath(folder + "/file");
        QVERIFY(QDir(dir.path() + "/a").removeRecursively());
        QTRY_VERIFY(document->dirty());
        QTest::qWait(300);
        QVERIFY(QDir().mkpath(folder) && write(folder + "/file", "two two\n"));
        QTRY_VERIFY(document->conflict() || document->text().bytes() == "two two\n");
    }

    void everyDiscardedVersionCanBeReached() {
        QTemporaryDir dir(QDir::currentPath() + "/versions-XXXXXX");
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "file\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        for (const QByteArray name : {"1 ", "2 ", "3 "}) {
            Document *document = workspace.openPath(path);
            document->apply({{0, 0, name}}, Selection::at(0));
            workspace.closeWithoutSaving(document);
        }
        QByteArray seen;
        for (int i = 0; i < 4; ++i) {
            workspace.reopenClosed();
            seen += workspace.current()->text().bytes().left(1);
            workspace.reopenClosed(); // it is in the way of the next
            workspace.closeWithoutSaving(workspace.current());
        }
        QCOMPARE(seen, QByteArray("3213"));
    }

    void aClosedFileGoesOnWhereItWas() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/file", "one\ntwo\nthree\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        Document *document = workspace.openPath(dir.path() + "/file");
        document->chooseLanguage("lua");
        document->chooseIndent(-8);
        document->selection = Selection::at(6);
        workspace.close(workspace.count() - 1);
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->chosenLanguage(), QString("lua"));
        QCOMPARE(workspace.current()->chosenIndent(), -8);
        QCOMPARE(workspace.current()->selection.caret, 6);
    }

    void aColumnIsACaretAfterARestart() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/file", "one\ntwo\nthree\n"));
        {
            Workspace workspace(dir.path() + "/state");
            workspace.restoreSession();
            EditorView view;
            view.setDocument(workspace.openPath(dir.path() + "/file"));
            view.selectAll();
            view.toggleColumn();
            QVERIFY(view.document()->selection.column);
        }
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        const Selection s = workspace.current()->selection;
        QCOMPARE(s.anchor, s.caret);
    }

    void everyFileThatDoesNotOpenIsNamed() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.path() + "/a") && QDir().mkpath(dir.path() + "/b"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        workspace.openUrls({QUrl::fromLocalFile(dir.path() + "/a"), QUrl::fromLocalFile(dir.path() + "/b")});
        QVERIFY(workspace.message().contains(dir.path() + "/a ") && workspace.message().contains(dir.path() + "/b "));
        QCoreApplication::processEvents();
        workspace.openPath(dir.path() + "/b");
        QVERIFY(!workspace.message().contains(dir.path() + "/a "));
    }

    void twoTabsReplaceAtOnce() {
        const QByteArray bytes = QByteArray("a line\n").repeated(2000);
        Editing e(bytes);
        QTemporaryDir dir;
        auto other = std::make_unique<Document>(dir.path() + "/document");
        other->apply({{0, 0, bytes}}, Selection::at(0));
        auto closed = std::make_unique<Document>(dir.path() + "/closed");
        closed->apply({{0, 0, bytes}}, Selection::at(0));
        Finder finder;
        finder.setView(&e.view);
        finder.setActive(true);
        finder.setPattern("a");
        finder.setProperty("replacement", "b");
        {
            const Held held;
            finder.replaceAll();
            e.view.setDocument(closed.get());
            QVERIFY(!finder.replacing());
            finder.replaceAll();
            e.view.setDocument(other.get());
            closed.reset();
            finder.replaceAll();
            QVERIFY(finder.replacing());
        }
        const QByteArray after = QByteArray("b line\n").repeated(2000);
        QTRY_COMPARE(other->text().bytes(), after);
        QTRY_COMPARE(e.text(), after);
        QTRY_VERIFY(!finder.replacing());
        e.view.setDocument(nullptr);
    }

    void aLongLineAfterTheSeamIsSeen() {
        // Past 64 MB, windows of 16 MB end at a line; here a short one follows,
        // and then one longer than what is looked at around it.
        constexpr qint64 Window = 16 * 1024 * 1024;
        QByteArray bytes = QByteArray(1023, '.') + "\n";
        bytes = bytes.repeated(66 * 1024);
        const QByteArray seam = "first\nshort\n" + QByteArray(9000, 'x') + "end\n";
        bytes.replace(Window - 6, seam.size(), seam);
        SearchQuery query;
        query.pattern = "first\\nshort\\nx+end";
        query.regex = true;
        const SearchResult result = searchText(Text::fromBytes(bytes), query, 10, nullptr, 0, nullptr);
        QCOMPARE(result.matches.size(), size_t(0)); // more than 8 KB on is not looked at
        query.pattern = "first\\nshort\\nx{4000}";
        QCOMPARE(searchText(Text::fromBytes(bytes), query, 10, nullptr, 0, nullptr).matches.size(), size_t(1));
        query.pattern = "first(?!\\nshort\\nx{1000})";
        QCOMPARE(searchText(Text::fromBytes(bytes), query, 10, nullptr, 0, nullptr).matches.size(), size_t(0));
    }

    void theSeamIsNoBeginningOrEnd() {
        const auto count = [](const Text &text, const QString &pattern) {
            return searchText(text, {pattern, true}, 100).matches.size();
        };
        // Bytes that go on with characters that never began.
        const Text bytes = Text::fromBytes(QByteArray(66 * 1024 * 1024, '\x80') + "x");
        QCOMPARE(count(bytes, "\\A"), size_t(1));
        QCOMPARE(count(bytes, "^"), size_t(1));
        // An end that is only in a comment, and one that is not.
        const Text lines = Text::fromBytes((QByteArray(1023, '.') + "\n").repeated(66 * 1024));
        QCOMPARE(count(lines, "(?#not \\z)\\n\\z"), size_t(1));
    }

    void theUsersGrammarsGoFirst() {
        QTemporaryDir dir;
        const auto put = [&](const QString &name, const QByteArray &json) { return write(dir.path() + "/" + name + ".json", json); };
        QVERIFY(put("good", R"({"scopeName":"source.good","name":"Good","fileTypes":["docker-compose.yml","PKGBUILD"],"patterns":[]})"));
        QVERIFY(put("shell", R"({"scopeName":"source.shell","name":"My Shell","fileTypes":["sh","ebuild"],"patterns":[]})"));
        QVERIFY(put("yaml", R"({"scopeName":"source.yaml","name":"My YAML","fileTypes":["yml"],"patterns":[]})"));
        QVERIFY(put("zzz", R"({"scopeName":"source.zzz","name":"ZZZ","fileTypes":["css"],"patterns":[]})"));
        QVERIFY(put("lua", R"({"scopeName":"source.lua","name":"Broken Lua"})"));
        QVERIFY(put("cap", R"x({"scopeName":"source.cap","name":"Cap","patterns":[{"match":"(\\w+)","captures":{
            "0":{"patterns":[{"include":"$self"}]},"1":{"patterns":[{"include":"$self"}]}}}]})x"));
        Languages languages(dir.path());
        QCOMPARE(languages.detect("/x/docker-compose.yml", ""), QString("source.good"));
        QCOMPARE(languages.detect("/x/PKGBUILD", ""), QString("source.good"));
        QCOMPARE(languages.detect("/x/a.ebuild", ""), QString("shell"));
        QCOMPARE(languages.find("shell")->name, QString("My Shell"));
        QCOMPARE(languages.detect("/x/a.css", ""), QString("source.zzz"));
        QCOMPARE(languages.detect("/x/a.yml", ""), QString("yaml"));
        QCOMPARE(languages.detect("/x/roles/web/tasks/main.yml", ""), QString("ansible"));
        QCOMPARE(languages.find("lua")->name, QString("Lua"));
        std::vector<ScopedSpan> spans;
        languages.tokenizer("lua")->tokenize(Tokenizer::Start, "local a = 1", true, &spans);
        QVERIFY(spans.size() > 1);
        QElapsedTimer timer;
        timer.start();
        const auto runaway = languages.tokenizer("source.cap");
        for (int i = 0; i < 5; ++i)
            runaway->tokenize(Tokenizer::Start, "one two three four five six", true, nullptr);
        QVERIFY(timer.elapsed() < 5000);
    }

    void manyCaretsLeaveFewPieces() {
        QByteArray bytes;
        for (int i = 0; i < 2000; ++i)
            bytes += QByteArray::number(i) + (i % 3 ? " short\n" : QByteArray(300, 'x') + "\n");
        Text text = Text::fromBytes(bytes);
        for (int step = 0; step < 60; ++step) {
            std::vector<Edit> edits;
            QByteArray wanted;
            qint64 at = 0;
            for (qint64 line = 0; line < 2000; ++line) {
                const qint64 pos = text.lineEnd(line);
                const qint64 removed = step % 7 == 6 ? 1 : 0;
                const QByteArray with = step % 7 == 6 ? "" : step % 5 == 4 ? "\nn" : "a";
                edits.push_back({pos - removed, removed, with});
                wanted += bytes.mid(at, pos - removed - at) + with;
                at = pos;
            }
            wanted += bytes.mid(at);
            text.replace(edits);
            bytes = wanted;
            QCOMPARE(text.lineCount(), bytes.count('\n') + 1);
        }
        QCOMPARE(text.bytes(), bytes);
        int runs = 0;
        text.forEachRun(0, text.size(), [&](const char *, qint64) { return ++runs > 0; });
        QVERIFY2(runs < 10000, qPrintable(QString::number(runs)));
        for (const qint64 line : {1, 700, 1999, 5000})
            QCOMPARE(text.lineOf(text.lineStart(line)), line);
    }

    void hiddenTabsAreNotColoredYet() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/a.py", "a = 1\n") && write(dir.path() + "/b.py", "b = 1\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        EditorView view;
        Document *a = workspace.openPath(dir.path() + "/a.py");
        Document *b = workspace.openPath(dir.path() + "/b.py");
        QTest::qWait(20);
        QVERIFY(!a->highlighter().finished());
        view.setDocument(a);
        QTRY_VERIFY(a->highlighter().finished());
        view.setDocument(b);
        a->apply({{0, 0, "'''\n"}}, Selection::at(0));
        QVERIFY(!a->highlighter().finished());
        view.setDocument(a);
        QTRY_VERIFY(a->highlighter().finished());
        view.setDocument(nullptr);
    }

    void aFileBeingRestoredIsNotOpenedAgain() {
        QTemporaryDir dir(QDir::currentPath() + "/restoring-XXXXXX");
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "one\n"));
        {
            Workspace workspace(dir.path() + "/state");
            workspace.restoreSession();
            Document *document = workspace.openPath(path);
            document->apply({{0, 0, QByteArray(9 * 1024 * 1024, 'x')}}, Selection::at(0));
        }
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        QVERIFY(workspace.current()->loading());
        QCOMPARE(workspace.current()->title(), QString("file"));
        workspace.openPath(path);
        QCOMPARE(workspace.count(), 1);
        QTRY_VERIFY(!workspace.current()->loading());
        QCOMPARE(workspace.current()->text().size(), 9 * 1024 * 1024 + 4);
        QVERIFY(workspace.current()->dirty());
    }

    void aFilterCanPrintMoreThanItGot() {
        Editing e("a\nb\nc\nd\n");
        Selection s = Selection::range(4, 6);
        s.others = {{0, 2}};
        e.view.select(s);
        e.view.replaceSelectionOrAll("a\na\nc\nc\n");
        QCOMPARE(e.text(), QByteArray("a\na\nb\nc\nc\nd\n"));
        e.document.undo();
        e.view.select(s);
        e.view.replaceSelectionOrAll("1\n2\n3\n"); // no telling whose
        QCOMPARE(e.text(), QByteArray("1\nb\n2\n3\nd\n"));
        e.document.undo();
        Selection words = Selection::range(4, 5); // a list for them, not a text
        words.others = {{0, 1}};
        e.view.select(words);
        e.view.replaceSelectionOrAll("1\n2\n3\n4\n");
        QCOMPARE(e.text(), QByteArray("1\nb\n2\nd\n"));
    }

    void aFilterWithoutOutputLeavesNoLine() {
        Editing e("a1\nb2\nc3\nd4\n");
        Selection s = Selection::range(6, 7);
        s.others = {{0, 3}};
        e.view.select(s);
        e.view.replaceSelectionOrAll("");
        QCOMPARE(e.text(), QByteArray("b2\n3\nd4\n"));
        e.document.undo();
        s.others = {{0, 3}, {3, 6}};
        e.view.select(s);
        e.view.replaceSelectionOrAll("x\n");
        QCOMPARE(e.text(), QByteArray("x\n3\nd4\n"));
    }

    void readingGoesOnWhenTheFileGrows() {
        QByteArray bytes;
        for (int i = 0; i < 1000; ++i)
            bytes += "line " + QByteArray::number(i) + "\n";
        for (const bool wrapped : {false, true}) {
            Editing e(bytes);
            e.view.setWrap(wrapped);
            const QString path = e.dir.path() + "/file";
            e.view.select(Selection::at(3));
            QWheelEvent wheel({50, 50}, {50, 50}, {}, {0, -120 * 50}, Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
            QCoreApplication::sendEvent(&e.view, &wheel);
            const double y = e.view.scrollY();
            QVERIFY(y > 1000);
            QVERIFY(write(path, bytes + "more\n"));
            e.document.checkDisk();
            QVERIFY(e.text().endsWith("more\n"));
            QCOMPARE(e.view.scrollY(), y);
            QVERIFY(write(path, "new\nnew\n" + bytes + "more\n")); // the same lines, further down
            e.document.checkDisk();
            QVERIFY(e.text().startsWith("new\nnew\n"));
            const double row = (e.view.scrollY() - y) / 2;
            QVERIFY(row > 10 && row < 40);
            QVERIFY(write(path, "short\n"));
            e.document.checkDisk();
            QCOMPARE(e.view.scrollY(), 0.0);
        }
    }

    void aCleanFileDeletedBeforeARestartIsNoConflict() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/file";
        QVERIFY(write(path, "one\n"));
        {
            Workspace workspace(dir.path() + "/state");
            workspace.restoreSession();
            Document *document = workspace.openPath(path);
            QVERIFY(QFile::remove(path));
            document->checkDisk();
            QVERIFY(document->dirty());
            document->apply({{0, 0, "my "}}, Selection::at(3));
        }
        QVERIFY(write(path, "one\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        QCOMPARE(workspace.current()->text().bytes(), QByteArray("my one\n"));
        QVERIFY(workspace.current()->dirty() && !workspace.current()->conflict());
        workspace.current()->undo();
        QVERIFY(!workspace.current()->dirty());
    }

    void everyLargeFileGoesToItsLine() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/a", QByteArray("a large file\n").repeated(800000)));
        QVERIFY(write(dir.path() + "/b", QByteArray("a large file\n").repeated(800000)));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        EditorView view;
        view.setSize({600, 400});
        connect(&workspace, &Workspace::currentChanged, &view, [&] { view.setDocument(workspace.current()); });
        connect(&workspace, &Workspace::goToLine, &view, &EditorView::goToLine);
        Document *a = workspace.openPath(dir.path() + "/a", 300000), *b = workspace.openPath(dir.path() + "/b", 200000);
        QTRY_VERIFY(!a->loading() && !b->loading());
        QCOMPARE(view.caretLine(), 200000);
        workspace.setCurrentIndex(0);
        QTRY_VERIFY(view.scrollY() > 1000);
        QCOMPARE(view.caretLine(), 300000);
        view.goToLine(5); // and only the first time
        workspace.setCurrentIndex(1);
        QCoreApplication::processEvents();
        QCOMPARE(view.caretLine(), 200000);
        workspace.setCurrentIndex(0);
        QCoreApplication::processEvents();
        QCOMPARE(view.caretLine(), 5);
        view.setDocument(nullptr);
    }

    void linesFromAFilterEndLikeTheOthers() {
        Editing e("a\r\nb\r\nc\r\nd\r\n");
        Selection s = Selection::range(6, 9);
        s.others = {{0, 3}};
        e.view.select(s);
        e.view.replaceSelectionOrAll("1\n2\n3\n4\n");
        QCOMPARE(e.text(), QByteArray("1\r\n2\r\nb\r\n3\r\n4\r\nd\r\n"));
        e.document.undo();
        e.view.select(s);
        e.view.replaceSelectionOrAll("a\r\na\r\nc\r\nc\r\n");
        QCOMPARE(e.text(), QByteArray("a\r\na\r\nb\r\nc\r\nc\r\nd\r\n"));
        e.document.undo();
        e.view.select(s);
        e.view.replaceSelectionOrAll("pre\na\r\npre\nc\r\n"); // some of each
        QCOMPARE(e.text(), QByteArray("pre\r\na\r\nb\r\npre\r\nc\r\nd\r\n"));
        e.document.undo();
        s = Selection::range(6, 7);
        s.others = {{0, 1}};
        e.view.select(s);
        e.view.replaceSelectionOrAll("a\r\r\nc\r\r\n"); // only one \r is of the line's end
        QCOMPARE(e.text(), QByteArray("a\r\r\nb\r\nc\r\r\nd\r\n"));
        // Where \n is the rule, the exceptions stay.
        Editing mixed("z\na\r\nb\nc\nd\ne\n");
        s = Selection::range(7, 9);
        s.others = {{2, 5}};
        mixed.view.select(s);
        mixed.view.replaceSelectionOrAll("a\r\nc\n");
        QCOMPARE(mixed.text(), QByteArray("z\na\r\nb\nc\nd\ne\n"));
        s = Selection::range(7, 8);
        s.others = {{5, 6}};
        mixed.view.select(s);
        mixed.view.replaceSelectionOrAll("x\r\ny\r\n"); // but no line is split
        QCOMPARE(mixed.text(), QByteArray("z\na\r\nx\ny\nd\ne\n"));
    }

    void movesByWordTakeOverlongBytesOneByOne() {
        // Not a space, although its bits say so, nor half of a pair.
        for (const QByteArray &bytes : {QByteArray("a\xe0\x80\xa0" "b c"), QByteArray("a\xed\xa0\x80" "b c")}) {
            Editing e(bytes);
            e.view.select(Selection::at(0));
            e.key(Qt::Key_Right, Qt::ControlModifier);
            QCOMPARE(e.document.selection.caret, 5);
        }
    }

    void whatIsSelectedWhileLoadingStays() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/large";
        QVERIFY(write(path, QByteArray("a line\n").repeated(4 * 1024 * 1024)));
        std::vector<Range> others;
        const auto after = [&](Selection wanted, const std::function<void(Document &)> &act) {
            Document document(dir.path() + "/state");
            document.selection = wanted;
            {
                const Held held;
                document.open(path);
                act(document);
            }
            [&] { QTRY_VERIFY(!document.loading()); }();
            others = document.selection.others;
            return std::pair(document.selection.anchor, document.selection.caret);
        };
        const auto nothing = [](Document &) {};
        using Ends = std::pair<qint64, qint64>;
        QCOMPARE(after(Selection::range(10, 500000), nothing), Ends(10, 500000));
        QCOMPARE(after(Selection::range(500000, 10), nothing), Ends(500000, 10));
        qint64 size = 0;
        const auto all = [&](Document &d) { d.selection = Selection::range(0, size = d.text().size()); };
        QCOMPARE(after(Selection::range(10, 500000), all).first, 0);
        QVERIFY(size < 500000);
        const auto click = [](Document &d) { d.selection = Selection::at(10); };
        QCOMPARE(after(Selection::range(500000, 10), click), Ends(10, 10));
        // It can have become shorter since its beginning was read.
        const auto shorter = [&](Document &d) {
            d.selection = Selection::range(5000, 6000);
            d.selection.others = {{3000, 4000}};
            QVERIFY(write(path, "\u00e9\u00e9\n"));
        };
        QCOMPARE(after(Selection::range(10, 500000), shorter), Ends(5, 5));
        QVERIFY(others.empty());
        // The beginning of one long line can end inside a character.
        QVERIFY(write(path, "x" + QByteArray("\u00e9").repeated(8 * 1024 * 1024)));
        QCOMPARE(after(Selection::range(10, 500000), all), Ends(0, 256 * 1024 - 1));
        QCOMPARE(size, 256 * 1024);
    }

    void whatMadeWayIsOnlyForItsOwnTab() {
        QTemporaryDir dir(QDir::currentPath() + "/discarded-XXXXXX");
        const QString a = dir.path() + "/a", c = dir.path() + "/c";
        QVERIFY(write(a, "a\n") && write(c, "c\n"));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        Document *document = workspace.openPath(a);
        document->apply({{0, 0, "changed "}}, Selection::at(8));
        workspace.closeWithoutSaving(document);
        document = workspace.openPath(a);
        workspace.reopenClosed();
        QVERIFY(workspace.message().contains(a));
        document->save(dir.path() + "/b");
        QTRY_COMPARE(document->path(), dir.path() + "/b");
        workspace.openPath(c);
        workspace.close(workspace.currentIndex());
        workspace.reopenClosed();
        QCOMPARE(workspace.current()->path(), c);
    }

    void aWheelNotchIsThreeLines() {
        Editing e(QByteArray("line\n").repeated(500));
        quint64 now = 0;
        const auto turn = [&](QPoint pixels, Qt::ScrollPhase phase, int angle = -120) {
            const double before = e.view.scrollY();
            QWheelEvent wheel({50, 50}, {50, 50}, pixels, {0, angle}, Qt::NoButton, Qt::NoModifier, phase, false);
            wheel.setTimestamp(now += 5);
            QCoreApplication::sendEvent(&e.view, &wheel);
            return e.view.scrollY() - before;
        };
        const double notch = turn({}, Qt::NoScrollPhase);
        QVERIFY(notch > 40);
        QCOMPARE(turn({0, -15}, Qt::NoScrollPhase), notch); // as sway sends it
        QCOMPARE(turn({0, -15}, Qt::ScrollUpdate), 15.0);   // a touchpad
        now += 5000; // a TrackPoint
        QCOMPARE(turn({0, -10}, Qt::NoScrollPhase), 10.0);
        double slowly = 0;
        for (const auto [pixels, angle] : {std::pair{-1, -16}, {-2, -19}, {-1, -14}, {0, -4}, {-3, -34}})
            slowly += turn({0, pixels}, Qt::NoScrollPhase, angle);
        QCOMPARE(slowly, 7.0);
        QCOMPARE(turn({}, Qt::NoScrollPhase), notch); // and a wheel again
        now += 5000; // a wheel with finer steps
        double finely = 0;
        for (int i = 0; i < 8; ++i)
            finely += turn({0, -2}, Qt::NoScrollPhase, -15);
        QVERIFY(std::abs(finely - notch) < 5);
    }

    void aDropIntoAnotherTextTakesNothingFromIt() {
        Editing e("0123456789\nend\n");
        struct Dropped : EditorView {
            using EditorView::dropEvent;
        };
        // Nothing is being dragged from this text, as after a reload.
        QMimeData mime;
        mime.setText("beta");
        QDropEvent drop(QPointF(100, 5), Qt::CopyAction | Qt::MoveAction, &mime, Qt::LeftButton, Qt::NoModifier);
        (e.view.*(&Dropped::dropEvent))(&drop);
        QCOMPARE(e.text().size(), 19);
        QVERIFY(e.text().contains("beta") && e.text().endsWith("\nend\n"));
    }

    void aDeletedFileThatComesBackIsNoConflict() {
        for (const bool crashed : {false, true}) {
            QTemporaryDir dir;
            const QString path = dir.path() + "/file";
            QVERIFY(write(path, "one\n"));
            Document first(dir.path() + "/document"), second(dir.path() + "/copy");
            first.open(path);
            first.apply({{0, 0, "my "}}, Selection::at(3));
            QVERIFY(QFile::rename(path, path + ".away"));
            first.checkDisk();
            QVERIFY(first.dirty() && !first.conflict());
            Document *document = &first;
            if (crashed) {
                first.syncNow();
                QVERIFY(QDir().mkpath(dir.path() + "/copy"));
                for (const QString &name : QDir(first.folder()).entryList(QDir::Files))
                    QVERIFY(QFile::copy(first.folder() + "/" + name, second.folder() + "/" + name));
                QVERIFY(second.restore());
                QVERIFY(second.dirty());
                document = &second;
            }
            QVERIFY(QFile::rename(path + ".away", path));
            document->checkDisk();
            QVERIFY(!document->conflict());
            QVERIFY(document->dirty());
            document->undo();
            QVERIFY(!document->dirty());
            document->redo();
            QVERIFY(QFile::remove(path));
            document->checkDisk();
            QVERIFY(write(path, "another\n")); // but this is one
            document->checkDisk();
            QVERIFY(document->conflict());
        }
    }

    void aLargeFileGoesOnWhereItWas() {
        QTemporaryDir dir;
        const QString path = dir.path() + "/large";
        QByteArray bytes;
        for (int i = 0; i < 300000; ++i)
            bytes += QByteArray::number(i) + " of a large file, with some text\n";
        QVERIFY(bytes.size() > Document::LargeFile && write(path, bytes));
        Workspace workspace(dir.path() + "/state");
        workspace.restoreSession();
        EditorView view;
        view.setSize({600, 400});
        connect(&workspace, &Workspace::currentChanged, &view, [&] { view.setDocument(workspace.current()); });
        connect(&workspace, &Workspace::goToLine, &view, &EditorView::goToLine);
        Document *document = workspace.openPath(path, 200000);
        QVERIFY(document->loading());
        workspace.openPath(path, 250000); // asked again before it is there
        QCOMPARE(workspace.count(), 1);
        QTRY_VERIFY(!document->loading());
        QTRY_COMPARE(view.caretLine(), 250000);
        const double y = view.scrollY();
        QVERIFY(y > 1000);
        workspace.close(0);
        workspace.reopenClosed();
        QVERIFY(workspace.current()->loading());
        QTRY_VERIFY(!workspace.current()->loading());
        QCOMPARE(view.caretLine(), 250000);
        QCOMPARE(view.scrollY(), y);
        view.setDocument(nullptr);
    }

    void emptyMatchesAreNotTooMany() {
        Editing e("foo bar\nfoo\n");
        Finder finder;
        finder.setView(&e.view);
        finder.setActive(true);
        finder.setRegex(true);
        finder.setPattern("\\w*");
        QTRY_VERIFY(!finder.busy());
        QSignalSpy selected(&finder, &Finder::allSelected);
        finder.selectAll();
        QCOMPARE(selected.count(), 1);
        QVERIFY(e.view.carets() < finder.count());
        QVERIFY(!finder.tooMany());
    }

    void lettersStandOnOneLineWhateverIsBesideThem() {
        const TypeMetrics metrics = TypeMetrics::make({}, 14, 1.35, true, 1, 4);
        const auto base = [&](const QByteArray &bytes) {
            const ShapedLine line(bytes, metrics);
            const QTextLine text = line.runs().front().layout->lineAt(0);
            return text.y() + text.ascent();
        };
        QCOMPARE(base("EEEE \u6f22\u5b57"), base("EEEE abc"));
    }

    void aStringInTomlEndsWithItsLine() {
        QVERIFY(!scopesOf("toml", "a = \"open\nb = 1\n", "b").join(' ').contains("string"));
        QVERIFY(!scopesOf("toml", "a = 'open\nb = 1\n", "b").join(' ').contains("string"));
        QVERIFY(scopesOf("toml", "a = \"\"\"open\nb = 1\n", "b").join(' ').contains("string"));
    }

    void theLongestColoredLineCarriesOn() {
        Editing e("/*" + QByteArray(4094, 'x') + "\nstill\n");
        e.document.chooseLanguage("css");
        QTRY_VERIFY(e.document.highlighter().line(1));
        const auto line = e.document.highlighter().line(1);
        QVERIFY(!line->empty());
        QCOMPARE(line->front().style.role, e.document.highlighter().line(0)->front().style.role);
    }

    void theTextSizeIsFollowedFromAFolderMadeLater() {
        QTemporaryDir dir;
        Theme theme(dir.path() + "/config/current");
        const double before = theme.property("textScale").toDouble();
        QVERIFY(QDir().mkpath(dir.path() + "/config/current"));
        QVERIFY(write(dir.path() + "/config/current/shell.toml", "[font]\nbase-size = 24\n"));
        QTRY_VERIFY(theme.property("textScale").toDouble() > before);
    }

    void windowLoadsAndAnswersTheKeyboard() {
        // A temp language and theme, so the test never depends on the desktop's.
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        FakePicker picker;
        App galley(dir.path() + "/state", dir.path() + "/galley.conf", &picker);
        QVERIFY(write(dir.path() + "/file.txt", "banana\napple\ncherry\n"));

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        galley.install(engine);
        galley.workspace.restoreSession();
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        auto *editor = qobject_cast<EditorView *>(item(window->contentItem(), "editor"));
        QVERIFY(editor);
        const auto text = [&] { return galley.workspace.current()->text().bytes(); };

        // Typing works straight away, and undo takes it back.
        for (const char c : QByteArray("hi"))
            QTest::keyClick(window, c);
        QCOMPARE(text(), QByteArray("hi"));
        QTest::keyClick(window, Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(text(), QByteArray());

        // Filter the whole text from the keyboard.
        galley.workspace.openPath(dir.path() + "/file.txt");
        QTest::keyClick(window, Qt::Key_Bar, Qt::ControlModifier | Qt::ShiftModifier);
        auto *command = item(window->contentItem(), "commandField");
        QTRY_VERIFY(command->hasActiveFocus());
        for (const char c : QByteArray("sort"))
            QTest::keyClick(window, c);
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(text(), QByteArray("apple\nbanana\ncherry\n"));
        QTRY_VERIFY(editor->hasActiveFocus());

        // Ctrl+Y does again what was undone, as Ctrl+Shift+Z does.
        QTest::keyClick(window, Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(text(), QByteArray("banana\napple\ncherry\n"));
        QTest::keyClick(window, Qt::Key_Y, Qt::ControlModifier);
        QCOMPARE(text(), QByteArray("apple\nbanana\ncherry\n"));
        QVERIFY(window->title().startsWith("● file.txt"));

        // The keypad's Enter goes to a line too.
        QTest::keyClick(window, Qt::Key_L, Qt::ControlModifier);
        QTRY_VERIFY(item(window->contentItem(), "lineField")->hasActiveFocus());
        QTest::keyClick(window, Qt::Key_3, Qt::KeypadModifier);
        QTest::keyClick(window, Qt::Key_Enter, Qt::KeypadModifier);
        QTRY_VERIFY(editor->hasActiveFocus());
        QCOMPARE(editor->caretLine(), 3);

        // Alt+C makes a column of a selection.
        editor->select(Selection::range(0, 8));
        QTest::keyClick(window, Qt::Key_C, Qt::AltModifier);
        QVERIFY(editor->columnMode());
        QTest::keyClick(window, Qt::Key_C, Qt::AltModifier);
        QVERIFY(!editor->columnMode());

        // Invisible characters show and hide, and the choice is kept.
        const QImage before = window->grabWindow();
        QTest::keyClick(window, Qt::Key_I, Qt::ControlModifier | Qt::ShiftModifier);
        QVERIFY(editor->property("invisibles").toBool());
        QVERIFY(window->grabWindow() != before);
        QTRY_VERIFY(Settings(dir.path() + "/galley.conf").invisibles());
        QCOMPARE(text(), QByteArray("apple\nbanana\ncherry\n"));
        QTest::keyClick(window, Qt::Key_I, Qt::ControlModifier | Qt::ShiftModifier);
        QVERIFY(!editor->property("invisibles").toBool());

        // Drag a column with the mouse.
        const auto point = [&](int line, int cell) {
            const QRectF caret = editor->inputMethodQuery(Qt::ImCursorRectangle).toRectF();
            const double height = caret.height();
            editor->select(Selection::at(0));
            const QPointF first = editor->inputMethodQuery(Qt::ImCursorRectangle).toRectF().topLeft();
            editor->select(Selection::at(1));
            const double width = editor->inputMethodQuery(Qt::ImCursorRectangle).toRectF().x() - first.x();
            return editor->mapToScene({first.x() + cell * width, first.y() + (line + 0.5) * height}).toPoint();
        };
        const QPoint from = point(0, 1), to = point(2, 3);
        QTest::mousePress(window, Qt::LeftButton, Qt::AltModifier, from);
        QTest::mouseEvent(QTest::MouseMove, window, Qt::LeftButton, Qt::AltModifier, to);
        QTest::mouseRelease(window, Qt::LeftButton, Qt::AltModifier, to);
        QVERIFY(editor->columnMode());
        QCOMPARE(editor->selectedText(), QByteArray("pp\nan\nhe"));
        QTest::keyClick(window, '#');
        QCOMPARE(text(), QByteArray("a#le\nb#ana\nc#rry\n"));

        // Right-click on a column keeps it, and the menu filters it.
        editor->undo();
        QCOMPARE(editor->selectedText(), QByteArray("pp\nan\nhe"));
        const QPoint inside = (from + to) / 2;
        QTest::mouseClick(window, Qt::RightButton, {}, inside);
        auto *menu = window->findChild<QObject *>("editMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        QCOMPARE(editor->selectedText(), QByteArray("pp\nan\nhe"));
        auto *filterItem = window->findChild<QQuickItem *>("filterItem");
        QVERIFY(filterItem);
        QTest::mouseClick(window, Qt::LeftButton, {},
                          filterItem->mapToScene({filterItem->width() / 2, filterItem->height() / 2}).toPoint());
        QTRY_VERIFY(command->hasActiveFocus());
        command->setProperty("text", "tr a-z A-Z");
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(text(), QByteArray("aPPle\nbANana\ncHErry\n"));
        QTRY_VERIFY(editor->hasActiveFocus());
        // Elsewhere it moves the caret there first.
        QTest::mouseClick(window, Qt::RightButton, {}, inside + QPoint(250, 0));
        QTRY_VERIFY(menu->property("opened").toBool());
        QVERIFY(!editor->hasSelection());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("visible").toBool());
        QTRY_VERIFY(editor->hasActiveFocus());
        while (galley.workspace.current()->canUndo())
            editor->undo();
        galley.workspace.current()->apply({{0, 0, "a#le\nb#ana\nc#rry\n"}, {0, 20, {}}}, Selection::at(0));

        // The language is the file's until another is chosen.
        auto *language = item(window->contentItem(), "languageLabel");
        QCOMPARE(language->property("text").toString(), QString("Plain text"));
        auto *languages = window->findChild<QObject *>("languageMenu");
        QTest::mouseClick(window, Qt::LeftButton, {},
                          language->mapToScene({language->width() / 2, language->height() / 2}).toPoint());
        QTRY_VERIFY(languages->property("opened").toBool());
        for (int i = 0; i < languages->property("count").toInt(); ++i) {
            QQuickItem *entry = nullptr;
            QMetaObject::invokeMethod(languages, "itemAt", Q_RETURN_ARG(QQuickItem *, entry), Q_ARG(int, i));
            QVERIFY(!entry || entry->property("text").toString() != "Git commit message");
            if (entry && entry->property("text").toString() == "Python")
                QTest::mouseClick(window, Qt::LeftButton, {},
                                  entry->mapToScene({entry->width() / 2, entry->height() / 2}).toPoint());
        }
        QTRY_COMPARE(language->property("text").toString(), QString("Python"));
        QTRY_VERIFY(editor->hasActiveFocus());
        galley.workspace.current()->chooseLanguage({});

        // Closing asks; D throws the changes away.
        QTest::keyClick(window, Qt::Key_W, Qt::ControlModifier);
        auto *dialog = window->findChild<QObject *>("closeDialog");
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(text(), QByteArray("a#le\nb#ana\nc#rry\n"));

        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier);
        galley.workspace.current()->apply({{0, 0, "scrap"}}, Selection::at(0));
        QTest::keyClick(window, Qt::Key_W, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_D);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_COMPARE(text(), QByteArray("a#le\nb#ana\nc#rry\n"));

        // Tab and the arrows go between the answers, and Enter picks one.
        const auto name = [&] { return window->activeFocusItem() ? window->activeFocusItem()->objectName() : QString(); };
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier);
        galley.workspace.current()->apply({{0, 0, "scrap"}}, Selection::at(0));
        const int open = galley.workspace.count();
        QTest::keyClick(window, Qt::Key_W, Qt::ControlModifier);
        QTRY_COMPARE(name(), QString("saveAndClose"));
        QTest::keyClick(window, Qt::Key_Tab);
        QTRY_COMPARE(name(), QString("discardButton"));
        QTest::keyClick(window, Qt::Key_Left);
        QTRY_COMPARE(name(), QString("saveAndClose"));
        QTest::keyClick(window, Qt::Key_Right);
        QTRY_COMPARE(name(), QString("discardButton"));
        QTest::keyClick(window, Qt::Key_Return);
        QTRY_COMPARE(galley.workspace.count(), open - 1);
        QTRY_VERIFY(!dialog->property("visible").toBool());

        // Save As, through the picker, then find.
        picker.savePath = dir.path() + "/other.txt";
        QTest::keyClick(window, Qt::Key_S, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(read(picker.savePath), text());
        QTRY_VERIFY(!galley.workspace.current()->dirty());
        QTest::keyClick(window, Qt::Key_Home, Qt::ControlModifier);
        QTest::keyClick(window, Qt::Key_F, Qt::ControlModifier);
        QTRY_VERIFY(item(window->contentItem(), "findField")->hasActiveFocus());
        QTest::keyClick(window, '#');
        QTRY_COMPARE(item(window->contentItem(), "findCount")->property("text").toString(), QString("1 of 3"));
        QTest::keyClick(window, Qt::Key_F3);
        QTRY_COMPARE(item(window->contentItem(), "findCount")->property("text").toString(), QString("2 of 3"));
        QTest::keyClick(window, Qt::Key_F3, Qt::ShiftModifier);
        QTRY_COMPARE(item(window->contentItem(), "findCount")->property("text").toString(), QString("1 of 3"));
        // A button under the mouse says what it does.
        auto *findNext = item(window->contentItem(), "findNext");
        QTest::mouseMove(window, findNext->mapToScene({findNext->width() / 2, findNext->height() / 2}).toPoint());
        QTRY_VERIFY(findNext->property("hovered").toBool());
        const auto tipShows = [&] {
            const auto children = findNext->findChildren<QObject *>();
            return std::any_of(children.begin(), children.end(), [](QObject *child) {
                return child->inherits("QQuickToolTip") && child->property("opened").toBool();
            });
        };
        QTRY_VERIFY(tipShows());
        QTest::mouseMove(window, {300, 300});
        QTRY_VERIFY(!tipShows());
        // Replacing shows on Ctrl+H, and says what it did.
        auto *replaceField = item(window->contentItem(), "replaceField");
        QVERIFY(!replaceField->isVisible());
        QTest::keyClick(window, Qt::Key_H, Qt::ControlModifier);
        QTRY_VERIFY(replaceField->hasActiveFocus());
        QTest::keyClick(window, '+');
        QTest::keyClick(window, Qt::Key_Enter, Qt::ControlModifier | Qt::KeypadModifier);
        QTRY_COMPARE(item(window->contentItem(), "findCount")->property("text").toString(), QString("3 replaced"));
        QCOMPARE(text(), QByteArray("a+le\nb+ana\nc+rry\n"));
        editor->undo();
        QTRY_COMPARE(item(window->contentItem(), "findCount")->property("text").toString(), QString("1 of 3"));
        QTRY_VERIFY(!galley.workspace.current()->dirty());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(editor->hasActiveFocus());

        // A tab goes where it is dragged, and Ctrl+Shift+PgUp takes it back.
        QTest::keyClick(window, Qt::Key_N, Qt::ControlModifier);
        QCOMPARE(galley.workspace.count(), 2);
        QTest::qWait(50);
        auto *strip = item(window->contentItem(), "tabs");
        const QPoint first = strip->mapToScene({20, 15}).toPoint();
        Document *carried = galley.workspace.at(0);
        QTest::mousePress(window, Qt::LeftButton, {}, first);
        for (int x = 20; x <= 300; x += 20)
            QTest::mouseMove(window, first + QPoint(x, 0));
        QTest::mouseRelease(window, Qt::LeftButton, {}, first + QPoint(300, 0));
        QCOMPARE(galley.workspace.at(1), carried);
        QCOMPARE(galley.workspace.current(), carried);
        QTest::keyClick(window, Qt::Key_PageUp, Qt::ControlModifier | Qt::ShiftModifier);
        QCOMPARE(galley.workspace.at(0), carried);
        galley.workspace.close(1);
        QCOMPARE(galley.workspace.count(), 1);

        QTest::keyClick(window, Qt::Key_W, Qt::ControlModifier);
        QCOMPARE(galley.workspace.current()->path(), QString());
        QTest::keyClick(window, Qt::Key_T, Qt::ControlModifier | Qt::ShiftModifier);
        QCOMPARE(galley.workspace.current()->path(), picker.savePath);
        QTest::keyClick(window, Qt::Key_W, Qt::ControlModifier);

        auto *help = window->findChild<QObject *>("help");
        QTest::keyClick(window, Qt::Key_F1);
        QTRY_VERIFY(help->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        // The keys that open it close it too.
        for (const QKeyCombination key : {QKeyCombination(Qt::Key_F1), Qt::CTRL | Qt::Key_Question, Qt::CTRL | Qt::SHIFT | Qt::Key_Slash}) {
            QTest::keyClick(window, key.key(), key.keyboardModifiers());
            QTRY_VERIFY(help->property("opened").toBool());
            QTest::keyClick(window, key.key(), key.keyboardModifiers());
            QTRY_VERIFY(!help->property("visible").toBool());
            QTRY_VERIFY(editor->hasActiveFocus());
        }

        // The font picker shows each font in the text; Escape goes back, and
        // Enter keeps it.
        auto *fontPicker = window->findChild<QObject *>("fontPicker");
        const auto family = [&] { return editor->property("fontFamily").toString(); };
        const auto openFonts = [&] {
            QTest::keyClick(window, Qt::Key_Comma, Qt::ControlModifier);
            QTRY_VERIFY(window->findChild<QObject *>("viewMenu")->property("opened").toBool());
            auto *fontItem = window->findChild<QQuickItem *>("fontItem");
            QVERIFY(fontItem);
            QTest::mouseClick(window, Qt::LeftButton, {},
                              fontItem->mapToScene({fontItem->width() / 2, fontItem->height() / 2}).toPoint());
            QTRY_VERIFY(fontPicker->property("opened").toBool());
        };
        const QStringList families = galley.fonts.monospace();
        if (!families.isEmpty()) {
            openFonts();
            QCOMPARE(family(), QString());
            QTest::keyClick(window, Qt::Key_Down);
            QCOMPARE(family(), families.first());
            QCOMPARE(galley.settings.fontFamily(), QString());
            QTest::keyClick(window, Qt::Key_Escape);
            QTRY_VERIFY(!fontPicker->property("visible").toBool());
            QCOMPARE(family(), QString());
            QTRY_VERIFY(editor->hasActiveFocus());

            openFonts();
            for (const QChar c : families.last())
                QTest::keyClick(window, c.toLatin1());
            QCOMPARE(family(), families.last());
            QTest::keyClick(window, Qt::Key_Return);
            QTRY_VERIFY(!fontPicker->property("visible").toBool());
            QCOMPARE(family(), families.last());
            QTRY_COMPARE(Settings(dir.path() + "/galley.conf").fontFamily(), families.last());

            // Finding nothing keeps nothing, and the first row is the desktop's.
            openFonts();
            for (const char c : QByteArray("zzz"))
                QTest::keyClick(window, c);
            QTest::keyClick(window, Qt::Key_Return);
            QVERIFY(fontPicker->property("opened").toBool());
            QCOMPARE(family(), families.last());
            for (int i = 0; i < 3; ++i)
                QTest::keyClick(window, Qt::Key_Backspace);
            QCOMPARE(family(), families.last());
            QTest::keyClick(window, Qt::Key_PageUp);
            for (qsizetype i = 0; i < families.size(); ++i)
                QTest::keyClick(window, Qt::Key_Up);
            QTest::keyClick(window, Qt::Key_Return);
            QTRY_VERIFY(!fontPicker->property("visible").toBool());
            QCOMPARE(galley.settings.fontFamily(), QString());
        }

        // The status bar's reminder opens them too.
        auto *reminder = item(window->contentItem(), "shortcutsLabel");
        QCOMPARE(reminder->property("text").toString(), QString("F1 Shortcuts"));
        QTest::mouseClick(window, Qt::LeftButton, {},
                          reminder->mapToScene({reminder->width() / 2, reminder->height() / 2}).toPoint());
        QTRY_VERIFY(help->property("opened").toBool());
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
};

int main(int argc, char **argv) {
    if (qEnvironmentVariableIsSet("GALLEY_CRASH_IN")) {
        QCoreApplication app(argc, argv);
        return crash(qEnvironmentVariable("GALLEY_CRASH_IN"));
    }
    QGuiApplication app(argc, argv);
    GalleyTests tests;
    return QTest::qExec(&tests, argc, argv);
}
#include "galley_tests.moc"
