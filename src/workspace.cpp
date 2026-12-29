#include "workspace.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSaveFile>
#include <QUrl>
#include <QUuid>
#include <linux/magic.h>
#include <sys/vfs.h>

namespace {

// Password managers and the like edit in memory so that the text never
// reaches a disk.
bool onlyInMemory(const QString &path) {
    const QString folder = path.isEmpty() ? QString() : QFileInfo(QFileInfo(path).canonicalFilePath().isEmpty()
            ? path : QFileInfo(path).canonicalFilePath()).dir().canonicalPath() + "/";
    const QString runtime = QDir(qEnvironmentVariable("XDG_RUNTIME_DIR", "/dev/shm")).canonicalPath() + "/";
    struct statfs info;
    return (folder.startsWith("/dev/shm/") || (runtime != "/" && folder.startsWith(runtime)))
           && ::statfs(QFile::encodeName(folder).constData(), &info) == 0 && info.f_type == TMPFS_MAGIC;
}

QJsonObject entryOf(const Document *document) {
    const Selection &s = document->selection;
    return {{"id", document->id()},
            {"path", document->path()},
            {"untitled", document->untitledNumber},
            {"language", document->chosenLanguage()},
            {"indent", document->chosenIndent()},
            // A column would come back as all the text between its corners.
            {"anchor", s.column ? s.caret : s.anchor},
            {"caret", s.caret},
            {"scrollX", document->scrollX},
            {"scrollY", document->scrollY}};
}

void readEntry(const QJsonObject &entry, Document *document) {
    document->untitledNumber = entry.value("untitled").toInt();
    document->selection = Selection::range(entry.value("anchor").toInteger(), entry.value("caret").toInteger());
    document->chooseLanguage(entry.value("language").toString());
    document->chooseIndent(entry.value("indent").toInt());
    document->scrollX = entry.value("scrollX").toDouble();
    document->scrollY = entry.value("scrollY").toDouble();
}

} // namespace

Workspace::Workspace(const QString &stateFolder, FilePicker *picker, QObject *parent)
    : QAbstractListModel(parent), m_state(stateFolder), m_picker(picker) {
    QDir().mkpath(m_state + "/documents");
    // Recovery files hold the text of anything that was open.
    QFile::setPermissions(m_state, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    if (const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR"); !runtime.isEmpty())
        m_memory = runtime + "/galley-recovery/"
                   + QCryptographicHash::hash(QFileInfo(m_state).absoluteFilePath().toUtf8(), QCryptographicHash::Sha1).toHex().left(12);
    // Once the view has it too.
    connect(this, &Workspace::currentChanged, this, [this] {
        if (const qint64 line = m_lines.take(current()); line > 0)
            emit goToLine(line);
    }, Qt::QueuedConnection);
    m_saveSession.setSingleShot(true);
    m_saveSession.setInterval(500);
    connect(&m_saveSession, &QTimer::timeout, this, &Workspace::saveSession);
    // A file replaced by another is gone for a moment; look once it settles.
    m_checkDisk.setSingleShot(true);
    m_checkDisk.setInterval(150);
    connect(&m_checkDisk, &QTimer::timeout, this, &Workspace::checkDisk);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, [this] { m_checkDisk.start(); });
    // A busy folder doesn't put it off forever.
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, [this] {
        if (!m_checkDisk.isActive())
            m_checkDisk.start();
    });
    if (m_picker) {
        connect(m_picker, &FilePicker::openSelected, this, [this](const QStringList &paths) {
            for (const QString &path : paths)
                openPath(path);
        });
        connect(m_picker, &FilePicker::saveSelected, this, [this](const QString &path) {
            // An empty path would save over the file it has now.
            if (!m_savingAs || path.isEmpty())
                return;
            // Two tabs with one file would each save over the other.
            if (const Document *other = openAt(path); other && other != m_savingAs) {
                m_closing.clear();
                setMessage(tr("%1 is open in another tab. Close that tab first, or choose another name.").arg(path));
                return;
            }
            m_savingAs->save(path, true);
        });
        connect(m_picker, &FilePicker::failed, this, &Workspace::setMessage);
    }
}

Workspace::~Workspace() {
    if (!m_documents.isEmpty())
        saveSession();
}

QHash<int, QByteArray> Workspace::roleNames() const {
    return {{TitleRole, "title"}, {UntitledRole, "untitled"}, {DirtyRole, "dirty"}, {PathRole, "path"}, {PlaceRole, "place"}};
}

QVariant Workspace::data(const QModelIndex &index, int role) const {
    const Document *document = m_documents.value(index.row());
    if (!document)
        return {};
    switch (role) {
    case TitleRole:
        return document->title();
    case UntitledRole:
        return document->untitledNumber;
    case DirtyRole:
        return document->dirty();
    case PathRole:
        return document->path();
    case PlaceRole:
        return placeOf(document);
    default:
        return {};
    }
}

void Workspace::say(const QString &message, bool notice) {
    if (m_message == message && m_notice == notice)
        return;
    m_message = message;
    m_notice = notice;
    emit messageChanged();
}

// Several files can be opened at once, and each that fails is told of.
void Workspace::openFailed(const QString &message) {
    if (m_failures.isEmpty())
        QMetaObject::invokeMethod(this, [this] { m_failures.clear(); }, Qt::QueuedConnection);
    m_failures << message;
    setMessage(m_failures.join('\n'));
}

QString Workspace::placeOf(const Document *document) const {
    const auto folders = [](const Document *d) { return QFileInfo(d->path()).absolutePath().split('/', Qt::SkipEmptyParts); };
    QList<QStringList> others;
    for (const Document *other : m_documents)
        if (other != document && !other->path().isEmpty() && other->title() == document->title())
            others << folders(other);
    if (document->path().isEmpty() || others.isEmpty())
        return {};
    const QStringList own = folders(document);
    for (qsizetype depth = 1; depth <= own.size(); ++depth) {
        const QStringList end = own.last(depth);
        if (std::none_of(others.begin(), others.end(),
                         [&](const QStringList &other) { return other.last(std::min(depth, other.size())) == end; }))
            return end.join('/');
    }
    return "/" + own.join('/');
}

void Workspace::placesChanged() {
    if (!m_documents.isEmpty())
        emit dataChanged(index(0), index(count() - 1), {PlaceRole});
}

void Workspace::setCurrentIndex(int index) {
    if (index < 0 || index >= m_documents.size() || index == m_current)
        return;
    m_current = index;
    emit currentChanged();
    m_saveSession.start();
    current()->checkDisk();
}

void Workspace::next(int by) {
    if (!m_documents.isEmpty())
        setCurrentIndex(int((m_current + by + m_documents.size()) % m_documents.size()));
}

void Workspace::move(int from, int to) {
    if (from == to || from < 0 || to < 0 || from >= count() || to >= count())
        return;
    beginMoveRows({}, from, from, {}, to > from ? to + 1 : to);
    Document *shown = current();
    m_documents.move(from, to);
    m_current = int(m_documents.indexOf(shown));
    endMoveRows();
    emit currentChanged();
    m_saveSession.start();
}

QString Workspace::recoveryFolder(const QString &id, const QString &path) const {
    return (!m_memory.isEmpty() && onlyInMemory(path) ? m_memory : m_state + "/documents") + "/" + id;
}

void Workspace::keepClosed(int days) {
    m_keepDays = days;
    pruneClosed();
}

// Where the history of this file goes when it is closed. Empty when it is not
// to be kept: what is only in memory, or a temporary file (sudoedit and the
// like), shouldn't leave anything behind.
QString Workspace::closedFolder(const QString &path) const {
    if (m_keepDays <= 0 || path.isEmpty() || path.startsWith("/tmp/") || path.startsWith("/var/tmp/") || onlyInMemory(path))
        return {};
    return m_state + "/closed/" + QCryptographicHash::hash(path.toUtf8(), QCryptographicHash::Sha1).toHex();
}

bool Workspace::keepsDiscarded(const QString &path) const {
    return m_keepDays > 0 && (path.isEmpty() || !closedFolder(path).isEmpty());
}

void Workspace::pruneClosed() {
    constexpr qint64 MostKept = 256 * 1024 * 1024;
    const QDateTime oldest = QDateTime::currentDateTime().addDays(-m_keepDays);
    qint64 kept = 0;
    QFileInfoList all;
    for (const char *root : {"/closed", "/discarded"})
        all << QDir(m_state + root).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
    // The newest first.
    std::sort(all.begin(), all.end(), [](const QFileInfo &a, const QFileInfo &b) { return a.lastModified() > b.lastModified(); });
    for (const QFileInfo &closed : std::as_const(all)) {
        qint64 size = 0;
        for (const QFileInfo &file : QDir(closed.filePath()).entryInfoList(QDir::Files))
            size += file.size();
        // One that goes takes no room from the others.
        if (m_keepDays <= 0 || closed.lastModified() < oldest || kept + size > MostKept)
            QDir(closed.filePath()).removeRecursively();
        else
            kept += size;
    }
    m_closed.removeIf([&](const QJsonObject &e) {
        return e.contains("id") && !Document::canRestore(m_state + "/discarded/" + e.value("id").toString());
    });
}

Document *Workspace::make(const QString &id, const QString &path) {
    const QString name = id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : id;
    QString folder = recoveryFolder(name, path);
    // What there is to restore decides, wherever it would go today.
    for (const QString &root : {m_state + "/documents", m_memory})
        if (!id.isEmpty() && !root.isEmpty() && Document::canRestore(root + "/" + name))
            folder = root + "/" + name;
    auto *document = new Document(folder, this);
    document->highlighter().setShown(false); // until a view has it
    connect(document, &Document::stateChanged, this, [this, document] { changed(document); });
    connect(document, &Document::textChanged, &m_saveSession, qOverload<>(&QTimer::start));
    connect(document, &Document::failed, this, &Workspace::setMessage);
    connect(document, &Document::recoveryFailed, this, &Workspace::setMessage);
    connect(document, &Document::saveConflict, this, [this, document] {
        m_closing.clear();
        setCurrentIndex(int(m_documents.indexOf(document)));
        emit askToOverwrite(document);
    });
    connect(document, &Document::saved, this, [this, document] {
        document->untitledNumber = 0;
        document->moveRecovery(recoveryFolder(document->id(), document->path()));
        watch();
        changed(document);
        if (m_closing == document) {
            m_closing.clear();
            if (!document->dirty())
                remove(int(m_documents.indexOf(document)));
        }
    });
    return document;
}

void Workspace::changed(Document *document) {
    const int row = int(m_documents.indexOf(document));
    if (row >= 0)
        emit dataChanged(index(row), index(row));
    placesChanged(); // it may have another name now
    if (!m_restoring)
        m_saveSession.start();
}

void Workspace::add(Document *document) {
    beginInsertRows({}, count(), count());
    m_documents << document;
    endInsertRows();
    placesChanged();
    emit countChanged();
}

void Workspace::show(Document *document) {
    // An empty untitled tab was only there to have something to show.
    Document *blank = current();
    const bool replaces = blank && blank->path().isEmpty() && !blank->dirty() && !blank->loading() && blank->text().size() == 0
                          && !blank->canUndo();
    add(document);
    setCurrentIndex(count() - 1);
    if (replaces)
        remove(int(m_documents.indexOf(blank)));
    watch();
}

Document *Workspace::openAt(const QString &path) const {
    const QString real = QFileInfo(path).canonicalFilePath(); // empty when there is no such file
    for (Document *document : m_documents)
        if (!document->path().isEmpty()
            && (document->path() == path || (!real.isEmpty() && QFileInfo(document->path()).canonicalFilePath() == real)))
            return document;
    return nullptr;
}

int Workspace::nextUntitled() const {
    for (int number = 1;; ++number)
        if (std::none_of(m_documents.begin(), m_documents.end(),
                         [number](const Document *d) { return d->path().isEmpty() && d->untitledNumber == number; }))
            return number;
}

void Workspace::newDocument() { newWith({}); }

Document *Workspace::newWith(const QByteArray &bytes) {
    Document *document = make();
    document->untitledNumber = nextUntitled();
    add(document);
    setCurrentIndex(count() - 1);
    if (!bytes.isEmpty()) {
        document->apply({{0, 0, bytes}}, Selection::at(0));
        document->detectLanguage();
        emit document->stateChanged();
    }
    return document;
}

Document *Workspace::openPath(const QString &path, qint64 line, const QJsonObject &closed) {
    const QFileInfo info(path);
    const QString absolute = plainPath(QDir::isAbsolutePath(path) ? path : QDir::currentPath() + "/" + path);
    // Qt puts this character for what it can't decode, so the name is lost.
    if (path.contains(QChar::ReplacementCharacter) && !info.exists()) {
        openFailed(tr("%1 has a name that isn't UTF-8. Rename it to open it.").arg(absolute));
        return nullptr;
    }
    if (info.isDir()) {
        openFailed(tr("%1 is a folder.").arg(absolute));
        return nullptr;
    }
    if (Document *open = openAt(absolute)) {
        setCurrentIndex(int(m_documents.indexOf(open)));
        goToLineOf(open, line);
        return open;
    }
    Document *document = make({}, absolute);
    if (!closed.isEmpty())
        readEntry(closed, document);
    QString error;
    const auto failure = connect(document, &Document::failed, this, [&](const QString &message) { error = message; });
    document->openWithHistory(absolute, closedFolder(absolute));
    disconnect(failure);
    if (!error.isEmpty()) {
        openFailed(error);
        delete document;
        return nullptr;
    }
    show(document);
    goToLineOf(document, line);
    return document;
}

void Workspace::goToLineOf(Document *document, qint64 line) {
    if (line <= 0)
        return;
    if (!document->loading())
        goToLineNow(document, line);
    else
        connect(document, &Document::loaded, this, [this, document, line] { goToLineNow(document, line); }, Qt::SingleShotConnection);
}

void Workspace::goToLineNow(Document *document, qint64 line) {
    m_lines.remove(document);
    if (current() == document) {
        emit goToLine(line);
        return;
    }
    // A view has to scroll there, and it has another one now.
    const Text &text = document->text();
    document->selection = Selection::at(text.lineStart(std::clamp<qint64>(line, 1, text.lineCount()) - 1));
    m_lines[document] = line;
}

void Workspace::openUrls(const QList<QUrl> &urls) {
    for (const QUrl &url : urls)
        if (url.isLocalFile())
            openPath(url.toLocalFile());
}

QString Workspace::folderForDialogs() const {
    if (current() && !current()->path().isEmpty())
        return QFileInfo(current()->path()).absolutePath();
    return QDir::homePath();
}

void Workspace::openDialog() {
    if (m_picker)
        m_picker->openFiles(folderForDialogs());
}

void Workspace::askWhere(Document *document) {
    m_savingAs = document;
    if (m_picker)
        m_picker->saveFile(folderForDialogs(), document->title().isEmpty() ? tr("Untitled") + ".txt" : document->title());
}

void Workspace::save() {
    m_closing.clear();
    if (!current())
        return;
    if (current()->path().isEmpty())
        askWhere(current());
    else
        current()->save();
}

void Workspace::saveAs() {
    m_closing.clear();
    if (current())
        askWhere(current());
}

void Workspace::saveAnyway(Document *document) {
    if (m_documents.contains(document))
        document->save({}, true);
}

void Workspace::close(int index) {
    Document *document = m_documents.value(index);
    if (!document)
        return;
    const bool nothing = document->path().isEmpty() && document->text().size() == 0;
    if (document->saving() || (document->dirty() && !nothing)) {
        setCurrentIndex(index);
        emit askToClose(document);
        return;
    }
    remove(index);
}

void Workspace::closeWithoutSaving(Document *document) { remove(int(m_documents.indexOf(document))); }

void Workspace::saveAndClose(Document *document) {
    const int index = int(m_documents.indexOf(document));
    if (index < 0)
        return;
    setCurrentIndex(index);
    save();
    m_closing = document;
}

void Workspace::remove(int index) {
    Document *document = m_documents.value(index);
    if (!document)
        return;
    const auto isWanted = [&](const QJsonObject &e) { return !m_wanted.isEmpty() && e.value("id").toString() == m_wanted; };
    const auto waiting = std::find_if(m_closed.cbegin(), m_closed.cend(), isWanted);
    const bool madeWay = waiting != m_closed.cend() && openAt(waiting->value("path").toString()) == document;
    beginRemoveRows({}, index, index);
    m_documents.removeAt(index);
    m_lines.remove(document);
    endRemoveRows();
    placesChanged();
    // Unsaved text, or a tab closed before its own was read back.
    const bool unsaved = document->dirty() || (document->loading() && Document::canRestore(document->folder()));
    const QString discarded = unsaved && keepsDiscarded(document->path()) ? m_state + "/discarded/" + document->id() : QString();
    if (!document->path().isEmpty() || !discarded.isEmpty()) {
        QJsonObject entry = entryOf(document);
        if (discarded.isEmpty()) {
            entry.remove("id");
            m_closed.removeIf([&](const QJsonObject &e) { return !e.contains("id") && e.value("path") == entry.value("path"); });
        }
        m_closed << entry;
        // Those with text of their own stay until pruneClosed() takes it.
        const auto plain = [](const QJsonObject &e) { return !e.contains("id"); };
        if (std::count_if(m_closed.cbegin(), m_closed.cend(), plain) > 50)
            m_closed.erase(std::find_if(m_closed.cbegin(), m_closed.cend(), plain));
        // It made way for the text that wasn't saved, which is next then.
        const auto wanted = std::find_if(m_closed.cbegin(), m_closed.cend(), isWanted);
        if (madeWay && wanted != m_closed.cend() && !openAt(wanted->value("path").toString())) {
            m_closed.move(wanted - m_closed.cbegin(), m_closed.size() - 1);
            m_wanted.clear();
            // The one it took the place of waits behind the others of this
            // file, or the two would take turns and hide those.
            if (!discarded.isEmpty()) {
                const auto first = std::find_if(m_closed.cbegin(), m_closed.cend(), [&](const QJsonObject &e) {
                    return e.contains("id") && e.value("path") == entry.value("path");
                });
                m_closed.move(m_closed.size() - 2, first - m_closed.cbegin());
            }
        }
    }
    if (index < m_current || m_current >= m_documents.size())
        --m_current;
    emit countChanged();
    if (m_documents.isEmpty())
        newDocument();
    else
        emit currentChanged();
    emit documentClosed(document);
    // The session forgets it before its recovery files go.
    saveSession();
    const QString closed = closedFolder(document->path());
    if (discarded.isEmpty() ? !closed.isEmpty() && document->keepHistory(closed) : document->keepDiscarded(discarded))
        pruneClosed();
    else
        document->discard();
    // A save that ends before it is deleted has nothing left to do here.
    disconnect(document, nullptr, this, nullptr);
    document->deleteLater();
    watch();
}

void Workspace::reopenClosed() {
    QString inTheWay;
    for (qsizetype i = m_closed.size() - 1; i >= 0; --i) {
        const QJsonObject entry = m_closed[i];
        const QString path = entry.value("path").toString();
        const bool open = !path.isEmpty() && openAt(path);
        if (entry.contains("id")) {
            if (!Document::canRestore(m_state + "/discarded/" + entry.value("id").toString())) {
                m_closed.removeAt(i); // it was too old
            } else if (open) {
                if (inTheWay.isEmpty()) {
                    inTheWay = path;
                    m_wanted = entry.value("id").toString();
                }
            } else if (m_closed.removeAt(i); bringBackDiscarded(entry)) {
                return;
            }
        } else if (open) {
            m_closed.removeAt(i);
        } else if (QFile::exists(path)) { // or it may be there again later
            m_closed.removeAt(i);
            openPath(path, 0, entry);
            return;
        }
    }
    if (!inTheWay.isEmpty())
        setNotice(tr("Close %1 first to bring back the text that wasn't saved.").arg(inTheWay));
}

bool Workspace::bringBackDiscarded(const QJsonObject &entry) {
    const QString id = entry.value("id").toString(), path = entry.value("path").toString();
    const QString folder = recoveryFolder(id, path);
    QDir().mkpath(QFileInfo(folder).absolutePath());
    if (!QDir().rename(m_state + "/discarded/" + id, folder))
        return false;
    Document *document = make(id, path);
    readEntry(entry, document);
    if (!document->restore(path)) {
        setMessage(tr("Some recovery files could not be read. They were kept in %1").arg(document->setAside()));
        delete document;
        return false;
    }
    if (path.isEmpty() && std::any_of(m_documents.begin(), m_documents.end(), [&](const Document *d) {
            return d->path().isEmpty() && d->untitledNumber == document->untitledNumber;
        }))
        document->untitledNumber = nextUntitled();
    show(document);
    return true;
}

void Workspace::watch() {
    const QStringList files = m_watcher.files();
    QStringList closed = files;
    for (const Document *document : std::as_const(m_documents))
        closed.removeAll(document->path());
    if (!closed.isEmpty())
        m_watcher.removePaths(closed);
    for (const Document *document : std::as_const(m_documents))
        if (!document->path().isEmpty() && !files.contains(document->path()) && QFile::exists(document->path()))
            m_watcher.addPath(document->path());
    // A file that isn't there can't be watched, but its folder can, for when
    // it is again: a log that is rotated is away for a moment.
    QStringList away;
    for (const Document *document : std::as_const(m_documents))
        if (!document->path().isEmpty() && !QFile::exists(document->path()))
        {
            // The folder can be gone too, as in another branch.
            QString folder = QFileInfo(document->path()).absolutePath();
            while (!QFile::exists(folder) && folder != "/")
                folder = QFileInfo(folder).absolutePath();
            if (!away.contains(folder))
                away << folder;
        }
    const QStringList folders = m_watcher.directories();
    for (const QString &folder : folders)
        if (!away.contains(folder))
            m_watcher.removePath(folder);
    for (const QString &folder : std::as_const(away))
        if (!folders.contains(folder) && m_watcher.addPath(folder))
            m_checkDisk.start(); // it may have come back just before
}

void Workspace::checkDisk() {
    for (Document *document : std::as_const(m_documents))
        document->checkDisk();
    watch(); // a replaced file has to be watched again
}

QVariantList Workspace::languages() const {
    QVariantList list;
    // Git names its messages itself, so nobody has to choose that one.
    for (const Language &language : Languages::instance().all())
        if (language.id != "git-commit")
            list << QVariantMap{{"id", language.id}, {"name", language.name}};
    return list;
}

void Workspace::saveSession() {
    if (m_restoring)
        return;
    m_saveSession.stop();
    QJsonArray documents;
    for (const Document *document : std::as_const(m_documents))
        documents << entryOf(document);
    // Files that leave nothing behind aren't listed either.
    QJsonArray closed;
    for (const QJsonObject &entry : std::as_const(m_closed))
        if (entry.contains("id") || !closedFolder(entry.value("path").toString()).isEmpty())
            closed << entry;
    QSaveFile file(m_state + "/session.json");
    file.setDirectWriteFallback(false);
    const QByteArray json = QJsonDocument(QJsonObject{{"current", m_current}, {"documents", documents}, {"closed", closed}}).toJson();
    if (!file.open(QIODevice::WriteOnly) || file.write(json) != json.size() || !file.commit())
        setMessage(tr("Could not save the session: %1").arg(file.errorString()));
}

void Workspace::restoreSession() {
    m_restoring = true;
    QFile file(m_state + "/session.json");
    QJsonObject session;
    if (file.open(QIODevice::ReadOnly))
        session = QJsonDocument::fromJson(file.readAll()).object();
    for (const QJsonValue &entry : session.value("closed").toArray())
        m_closed << entry.toObject();
    QStringList known, unreadable, missing;
    const auto bringBack = [&](const QJsonObject &entry) {
        const QString id = entry.value("id").toString();
        const QString path = entry.value("path").toString();
        Document *document = make(id, path);
        readEntry(entry, document);
        const QString folder = document->folder();
        connect(document, &Document::restoreFailed, this, [this, document, path] {
            if (!path.isEmpty() && QFile::exists(path)) {
                document->open(path);
                watch();
            }
        });
        if (!document->restore(path)) {
            // Recovery files that can't be read are kept for a person to look at.
            if (Document::canRestore(folder)) {
                unreadable << document->setAside();
            }
            if (!path.isEmpty() && QFile::exists(path)) {
                QDir(document->folder()).removeRecursively();
                document->open(path);
            } else if (!path.isEmpty()) {
                // A file that is gone, and had no changes. Its disk may only
                // not be there yet, so it can be opened again like a closed one.
                delete document;
                missing << path;
                m_closed << QJsonObject{{"path", path}};
                return;
            }
        }
        if (!document->path().isEmpty() && Document::canRestore(document->folder()))
            document->moveRecovery(recoveryFolder(id, document->path()));
        if (document->path().isEmpty() && document->untitledNumber == 0)
            document->untitledNumber = nextUntitled();
        add(document);
    };
    const int shown = session.value("current").toInt();
    int current = shown;
    for (const QJsonValue &value : session.value("documents").toArray()) {
        known << value.toObject().value("id").toString();
        const int before = count();
        bringBack(value.toObject());
        if (count() == before && known.size() - 1 < shown)
            --current;
    }
    // Documents the session didn't get to list before a crash.
    for (const QString &root : {m_state + "/documents", m_memory}) {
        if (root.isEmpty())
            continue;
        for (const QString &id : QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (known.contains(id))
                continue;
            if (Document::canRestore(root + "/" + id)) {
                known << id;
                bringBack({{"id", id}});
            } else {
                QDir(root + "/" + id).removeRecursively();
            }
        }
    }
    m_restoring = false;
    QStringList problems;
    if (!unreadable.isEmpty())
        problems << tr("Some recovery files could not be read. They were kept in %1").arg(unreadable.join(", "));
    if (!missing.isEmpty())
        problems << tr("Not there any more, so not opened again: %1").arg(missing.join(", "));
    if (!problems.isEmpty())
        setMessage(problems.join('\n'));
    if (m_documents.isEmpty())
        newDocument();
    else
        setCurrentIndex(std::clamp(current, 0, count() - 1));
    watch();
}

void Workspace::quit() {
    for (Document *document : std::as_const(m_documents)) {
        if (document->saving()) { // a file being written is finished first
            connect(document, &Document::stateChanged, this, &Workspace::quit, Qt::SingleShotConnection);
            return;
        }
    }
    saveSession();
    for (Document *document : std::as_const(m_documents))
        document->syncNow();
    QCoreApplication::quit();
}
