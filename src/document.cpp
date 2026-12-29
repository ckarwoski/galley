#include "document.h"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoopLocker>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QSaveFile>
#include <QThreadPool>
#include <QUuid>
#include <cstring>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <tuple>
#include <unistd.h>

namespace {

enum Record : quint8 { Header = 1, Edits, Undo, Redo, Saved, Stamp, Touched };
constexpr quint32 JournalVersion = 1;
// Past this, a clean document starts over from its file on the next launch
// rather than replaying a long history.
constexpr qint64 LongJournal = 32 * 1024 * 1024;

QDataStream &operator<<(QDataStream &out, const Selection &s) {
    return out << s.anchor << s.caret << s.column << s.anchorLine << s.caretLine << s.anchorCell << s.caretCell;
}
QDataStream &operator>>(QDataStream &in, Selection &s) {
    return in >> s.anchor >> s.caret >> s.column >> s.anchorLine >> s.caretLine >> s.anchorCell >> s.caretCell;
}
QDataStream &operator<<(QDataStream &out, const std::vector<Range> &ranges) {
    out << quint64(ranges.size());
    for (const Range &range : ranges)
        out << range.anchor << range.caret;
    return out;
}
QDataStream &operator>>(QDataStream &in, std::vector<Range> &ranges) {
    quint64 count = 0;
    in >> count;
    for (quint64 i = 0; i < count && in.status() == QDataStream::Ok; ++i) {
        Range range;
        in >> range.anchor >> range.caret;
        ranges.push_back(range);
    }
    return in;
}
QDataStream &operator<<(QDataStream &out, const DiskStamp &s) { return out << s.size << s.modified; }
QDataStream &operator>>(QDataStream &in, DiskStamp &s) { return in >> s.size >> s.modified; }

template <typename... Fields> QByteArray payload(Record type, const Fields &...fields) {
    QByteArray bytes;
    QDataStream out(&bytes, QIODevice::WriteOnly);
    out.setVersion(QDataStream::Qt_6_5);
    out << quint8(type);
    (void)(out << ... << fields);
    return bytes;
}

quint32 checksum(const QByteArray &bytes) {
    quint32 hash = 2166136261u; // FNV-1a
    for (const char c : bytes)
        hash = (hash ^ quint8(c)) * 16777619u;
    return hash;
}

bool writeAll(int fd, const char *data, qint64 size) {
    while (size > 0) {
        const ssize_t n = ::write(fd, data, size_t(size));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        data += n;
        size -= n;
    }
    return true;
}

bool writeText(int fd, const Text &text) {
    return text.forEachRun(0, text.size(), [fd](const char *data, qint64 n) { return writeAll(fd, data, n); });
}

QString systemError() { return QString::fromLocal8Bit(strerror(errno)); }

// A copy-on-write copy: instant, and takes no space, where the filesystem can.
bool cloneFile(const QString &from, const QString &to) {
    const int in = ::open(QFile::encodeName(from).constData(), O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return false;
    const int out = ::open(QFile::encodeName(to).constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    const bool cloned = out >= 0 && ::ioctl(out, FICLONE, in) == 0;
    ::close(in);
    if (out >= 0)
        ::close(out);
    if (!cloned)
        QFile::remove(to);
    return cloned;
}

// Saving normally puts a new file in the old one's place, so there is a whole
// one at every moment. That would cost some files what makes them that file:
// their other names, owner, or access lists; and it takes a folder that can be
// written. Those are written in place.
bool mustWriteInPlace(const QString &path) {
    struct stat file, folder;
    const QByteArray name = QFile::encodeName(QFileInfo(path).canonicalFilePath());
    const QByteArray parent = name.left(std::max<qsizetype>(1, name.lastIndexOf('/')));
    if (name.isEmpty() || ::stat(name.constData(), &file) != 0 || !S_ISREG(file.st_mode)
        || ::stat(parent.constData(), &folder) != 0)
        return false;
    const gid_t group = folder.st_mode & S_ISGID ? folder.st_gid : ::getegid();
    if (file.st_nlink > 1 || file.st_uid != ::geteuid() || file.st_gid != group || ::access(parent.constData(), W_OK) != 0)
        return true;
    const ssize_t size = ::listxattr(name.constData(), nullptr, 0);
    if (size <= 0)
        return false;
    QByteArray names(size, 0);
    names.truncate(std::max<ssize_t>(0, ::listxattr(name.constData(), names.data(), size_t(size))));
    for (const QByteArray &attribute : names.split('\0'))
        // Every file has this one where SELinux runs, and a new file gets its own.
        if (!attribute.isEmpty() && attribute != "security.selinux")
            return true;
    return false;
}

// The setuid, setgid and sticky bits, which writing to a file or replacing it
// takes away.
mode_t specialMode(const QString &path) {
    struct stat info;
    const bool special = ::stat(QFile::encodeName(path).constData(), &info) == 0 && S_ISREG(info.st_mode)
                         && (info.st_mode & (S_ISUID | S_ISGID | S_ISVTX));
    return special ? info.st_mode & 07777 : 0;
}

// Makes sure of the space before touching anything. torn says whether a
// failure left the file neither old nor new, stamp what was written.
bool writeInPlace(const QString &path, const Text &text, QString *error, bool *torn, DiskStamp *stamp) {
    const mode_t special = specialMode(path);
    const int fd = ::open(QFile::encodeName(path).constData(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        *error = systemError();
        return false;
    }
    bool written = text.size() == 0 || ::fallocate(fd, FALLOC_FL_KEEP_SIZE, 0, text.size()) == 0
                   || (errno != ENOSPC && errno != EDQUOT && errno != EFBIG);
    if (written) {
        written = writeText(fd, text) && ::ftruncate(fd, text.size()) == 0 && ::fsync(fd) == 0;
        *torn = !written;
        if (special)
            (void)::fchmod(fd, special);
        *stamp = DiskStamp::of(fd);
    }
    if (!written)
        *error = systemError();
    ::close(fd);
    return written;
}

// A new file under an old name is only there for good once its folder is on
// disk. Some filesystems, like btrfs, take half a minute to get to that.
void syncFolderOf(const QString &path) {
    const QString folder = QFileInfo(QFileInfo(path).canonicalFilePath()).absolutePath();
    const int fd = ::open(QFile::encodeName(folder).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}

bool isMakefile(const QString &path) {
    const QFileInfo info(path);
    static const QStringList names{"Makefile", "makefile", "GNUmakefile", "BSDmakefile"};
    return names.contains(info.fileName()) || info.suffix() == "mk";
}

bool looksUtf16(const QByteArray &head) { return head.startsWith("\xff\xfe") || head.startsWith("\xfe\xff"); }

} // namespace

QString plainPath(const QString &path) {
    if (path.split('/').contains("..")) {
        const qsizetype slash = path.lastIndexOf('/');
        const QString name = path.mid(slash + 1);
        const bool folder = name.isEmpty() || name == "." || name == "..";
        const QString real = QFileInfo(folder ? path : path.left(slash + 1)).canonicalFilePath();
        if (!real.isEmpty())
            return folder ? real : QDir::cleanPath(real + "/" + name);
    }
    return QDir::cleanPath(path);
}

DiskStamp DiskStamp::of(const QString &path) {
    struct stat info;
    if (path.isEmpty() || ::stat(QFile::encodeName(path).constData(), &info) != 0 || !S_ISREG(info.st_mode))
        return {};
    return {info.st_size, qint64(info.st_mtim.tv_sec) * 1000000000 + info.st_mtim.tv_nsec};
}

DiskStamp DiskStamp::of(int fd) {
    struct stat info;
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode))
        return {};
    return {info.st_size, qint64(info.st_mtim.tv_sec) * 1000000000 + info.st_mtim.tv_nsec};
}

Document::Document(const QString &folder, QObject *parent) : QObject(parent), m_folder(folder), m_versions(1) {
    m_syncSoon.setSingleShot(true);
    m_syncSoon.setInterval(300);
    m_syncLatest.setSingleShot(true);
    m_syncLatest.setInterval(2000);
    connect(&m_syncSoon, &QTimer::timeout, this, [this] { sync(false); });
    connect(&m_syncLatest, &QTimer::timeout, this, [this] { sync(false); });
}

Document::~Document() {
    if (m_syncSoon.isActive())
        sync(true);
    closeJournal();
}

QString Document::id() const { return QFileInfo(m_folder).fileName(); }

QString Document::title() const { return m_path.isEmpty() ? QString() : QFileInfo(m_path).fileName(); }

void Document::setLocked(bool locked) {
    m_locked = locked;
    emit stateChanged();
    // Changes to the file were passed over meanwhile. What the command did
    // comes first.
    if (!locked)
        QMetaObject::invokeMethod(this, &Document::checkDisk, Qt::QueuedConnection);
}

void Document::reset(const Text &text) {
    m_versions.assign(1, {text, {}, {}, 0, 0, {}});
    m_current = 0;
    m_saved = text;
    m_unread = false;
    const auto clamp = [&](qint64 &pos) { pos = text.characterStart(std::clamp<qint64>(pos, 0, text.size())); };
    clamp(selection.anchor);
    clamp(selection.caret);
    selection.column = false;
    selection.others.clear();
    detectStyle();
    detectLanguage();
}

void Document::detectLanguage() {
    m_language = m_chosenLanguage.isEmpty() ? Languages::instance().detect(m_path, text().read(0, 16 * 1024)) : m_chosenLanguage;
    // Empty lets the highlighter forget the old text before the new language.
    m_highlighter.reset({});
    m_highlighter.setLanguage(m_language);
    m_highlighter.reset(text());
}

void Document::chooseLanguage(const QString &id) {
    if (id == m_chosenLanguage)
        return;
    m_chosenLanguage = id;
    detectLanguage();
    emit stateChanged();
}

void Document::chooseIndent(int indent) {
    indent = std::clamp(indent, -16, 16);
    if (indent == m_chosenIndent)
        return;
    m_chosenIndent = indent;
    softTabs = true;
    tabSize = 4;
    detectStyle();
    emit indentChanged();
    emit stateChanged();
}

QString Document::languageName() const {
    const Language *language = Languages::instance().find(m_language);
    return language ? language->name : QString();
}

// The first line decides.
void Document::detectNewline() {
    // A single line doesn't say, so what it was before stays.
    if (text().lineCount() > 1)
        m_crlf = text().at(text().lineStart(1) - 2) == '\r';
    else if (m_path.isEmpty() && text().size() == 0)
        m_crlf = false;
}

// Line endings and indentation, from the first part of the text.
void Document::detectStyle() {
    detectNewline();
    if (m_chosenIndent != 0) {
        softTabs = m_chosenIndent > 0;
        tabSize = std::abs(m_chosenIndent);
        return;
    }
    const QByteArray head = text().read(0, 128 * 1024);
    if (isMakefile(m_path)) { // make takes nothing but tabs
        softTabs = false;
        return;
    }
    int tabs = 0, spaces = 0, last = 0;
    int widths[9] = {};
    for (qsizetype at = 0; at < head.size();) {
        qsizetype end = head.indexOf('\n', at);
        if (end < 0)
            end = head.size();
        if (head[at] == '\t') {
            ++tabs;
        } else {
            qsizetype i = at;
            while (i < end && head[i] == ' ')
                ++i;
            const int indent = int(std::min<qsizetype>(i - at, 1000));
            if (i < end && head[i] != '\r') {
                if (indent > 0)
                    ++spaces;
                if (indent > last && indent - last <= 8)
                    ++widths[indent - last];
                last = indent;
            }
        }
        at = end + 1;
    }
    if (tabs + spaces == 0)
        return;
    softTabs = spaces > tabs;
    if (softTabs) {
        int best = 4;
        for (const int width : {2, 3, 4, 8})
            if (widths[width] > widths[best])
                best = width;
        tabSize = best;
    }
}

// The text here isn't the file's, so it must not be saved over it.
void Document::openFailed(const QString &message) {
    m_unread = true;
    emit stateChanged();
    emit failed(message);
}

void Document::open(const QString &path) {
    m_path = path;
    const int generation = ++m_generation;
    closeJournal();
    m_conflict = false;
    m_stamp = DiskStamp::of(path);
    m_everSaved = true;
    m_away = false;

    // Reading a pipe or a device could wait, or go on, forever.
    if (m_stamp.size < 0 && QFileInfo::exists(path)) {
        openFailed(tr("%1 is not a regular file.").arg(path));
        return;
    }
    struct stat info;
    const int problem = m_stamp.size < 0 && ::stat(QFile::encodeName(path).constData(), &info) != 0 ? errno : 0;
    if (problem && problem != ENOENT && problem != ENOTDIR) {
        // It may well be there, in a folder that can't be entered.
        openFailed(tr("Could not open %1: %2").arg(path, QString::fromLocal8Bit(strerror(problem))));
        return;
    }
    if (m_stamp.size < 0) { // a new file, named in advance
        reset({});
        updateDirty();
        emit stateChanged();
        emit textChanged();
        emit loaded();
        return;
    }

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        openFailed(tr("Could not open %1: %2").arg(path, file.errorString()));
        return;
    }
    const bool large = m_stamp.size > LargeFile;
    QByteArray head = file.read(large ? 256 * 1024 : m_stamp.size + 1);
    if (!large)
        head += file.readAll();
    if (file.error() != QFile::NoError) {
        openFailed(tr("Could not open %1: %2").arg(path, file.errorString()));
        return;
    }
    if (looksUtf16(head)) {
        openFailed(tr("%1 is UTF-16, and Galley only edits UTF-8. Convert it with iconv first.").arg(path));
        return;
    }
    if (!large) {
        reset(Text::fromBytes(head));
        updateDirty();
        emit stateChanged();
        emit textChanged();
        emit loaded();
        return;
    }

    // Large: show the beginning at once, and the rest when it is ready. The
    // caret can belong further down.
    const Selection wanted = selection;
    reset(Text::fromBytes(head.left(head.lastIndexOf('\n') + 1 > 0 ? head.lastIndexOf('\n') + 1 : head.size())));
    m_loading = true;
    const Selection cut = selection;
    emit stateChanged();
    emit textChanged();
    QPointer<Document> self(this);
    const QString folder = m_folder;
    QThreadPool::globalInstance()->start([self, path, folder, generation, wanted, cut] {
        QString error, base;
        std::shared_ptr<Storage> storage;
        const DiskStamp stamp = DiskStamp::of(path);
        QDir().mkpath(folder);
        if (cloneFile(path, folder + "/base-0")) {
            base = "base-0";
            storage = Storage::fromPrivateFile(folder + "/" + base, &error);
        } else {
            // Mapping a file someone else may truncate is a crash waiting to
            // happen, so without a private copy it is read into memory.
            QFile file(path);
            const QByteArray bytes = file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
            if (file.error() == QFile::NoError)
                storage = Storage::fromBytes(bytes);
            else
                error = file.errorString();
        }
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, generation, storage, base, error, stamp, path, wanted, cut] {
                if (!self || self->m_generation != generation)
                    return;
                self->m_loading = false;
                if (!storage) {
                    // The beginning alone would pass for the whole file.
                    self->m_stamp = stamp;
                    self->reset({});
                    self->updateDirty();
                    emit self->textChanged();
                    self->openFailed(tr("Could not open %1: %2").arg(path, error));
                    return;
                }
                self->m_base = base;
                self->m_stamp = stamp;
                // Unless it was moved meanwhile.
                const Selection kept = self->selection;
                const bool back = kept.anchor == cut.anchor && kept.caret == cut.caret && !kept.column && kept.others.empty();
                const QByteArray beginning = self->text().bytes();
                if (back)
                    self->selection = Selection::range(wanted.anchor, wanted.caret);
                self->reset(Text::fromStorage(storage));
                self->m_baseText = self->text();
                // Of another text, as when it was written again since, only
                // what reset() made of it is sure to fit.
                if (!back && self->text().read(0, beginning.size()) == beginning) {
                    self->selection = kept;
                    // The beginning can have ended inside a character.
                    const auto whole = [&](qint64 &pos) { pos = self->text().characterStart(pos); };
                    whole(self->selection.anchor);
                    whole(self->selection.caret);
                    for (Range &range : self->selection.others) {
                        whole(range.anchor);
                        whole(range.caret);
                    }
                }
                self->updateDirty();
                emit self->stateChanged();
                emit self->textChanged();
                emit self->loaded();
            },
            Qt::QueuedConnection);
    });
}

void Document::updateDirty() {
    bool dirty = !text().sameVersion(m_saved);
    // Typing something and deleting it again is not a change.
    if (dirty && text().size() == m_saved.size() && text().size() <= 1024 * 1024)
        dirty = text().bytes() != m_saved.bytes();
    if (!m_path.isEmpty() && !m_everSaved)
        dirty = true;
    if (dirty != m_dirty) {
        m_dirty = dirty;
        emit stateChanged();
    }
}

static std::vector<Change> changesOf(const std::vector<Edit> &edits) {
    std::vector<Change> changes;
    changes.reserve(edits.size());
    for (const Edit &edit : edits)
        changes.push_back({edit.pos, edit.removed, edit.inserted.size()});
    return changes;
}

// Adds the version the edits lead to, or folds them into the current one.
void Document::push(std::vector<Version> &versions, size_t &current, const std::vector<Edit> &edits, bool merge,
                    const Selection &before, const Selection &after, std::vector<Change> changes) {
    Text next = versions[current].text;
    const qint64 head = edits.empty() ? next.size() : edits.front().pos;
    const qint64 tail = edits.empty() ? 0 : next.size() - edits.back().pos - edits.back().removed;
    next.replace(edits);
    if (merge) {
        Version &version = versions[current];
        version.text = next;
        version.after = after;
        version.sameHead = std::min(version.sameHead, head);
        version.sameTail = std::min(version.sameTail, tail);
        version.changes = followedBy(version.changes, changes);
    } else {
        versions.resize(current + 1);
        versions.push_back({next, before, after, head, tail, std::move(changes)});
        ++current;
    }
}

void Document::apply(const std::vector<Edit> &edits, const Selection &after, bool merge, std::vector<Change> changes) {
    if (!editable() || edits.empty())
        return;
    if (changes.empty())
        changes = changesOf(edits);
    merge = merge && m_current > 0 && m_current + 1 == m_versions.size();
    const bool journalled = m_journalFd >= 0 || startJournal();
    const bool first = text().size() == 0;

    push(m_versions, m_current, edits, merge, selection, after, changes);
    m_highlighter.edited(text(), m_versions[m_current].sameHead, m_versions[m_current].sameTail);

    if (journalled) {
        QByteArray bytes;
        QDataStream out(&bytes, QIODevice::WriteOnly);
        out.setVersion(QDataStream::Qt_6_5);
        out << quint8(Edits) << merge << selection << after << quint64(edits.size());
        for (const Edit &edit : edits)
            out << edit.pos << edit.removed << edit.inserted;
        // Last, and only when there are any: a journal without them is as it
        // was before there could be more than one selection.
        if (!selection.others.empty() || !after.others.empty())
            out << selection.others << after.others;
        m_lastRecorded = m_current;
        record(bytes);
    }
    selection = after;
    // Text pasted into an empty tab brings its indentation.
    if (first && m_chosenIndent == 0 && text().lineCount() > 1) {
        const auto was = std::tuple(softTabs, tabSize, m_crlf);
        detectStyle();
        if (was != std::tuple(softTabs, tabSize, m_crlf)) {
            emit indentChanged();
            emit stateChanged();
        }
    }
    updateDirty();
    emit edited(changes);
    emit textChanged();
}

void Document::undo() {
    if (!canUndo())
        return;
    selection = m_versions[m_current].before;
    --m_current;
    m_highlighter.edited(text(), m_versions[m_current + 1].sameHead, m_versions[m_current + 1].sameTail);
    if (m_journalFd >= 0 && m_current >= m_firstRecorded)
        record(payload(Undo));
    else
        startJournal();
    updateDirty();
    if (const bool crlf = m_crlf; detectNewline(), crlf != m_crlf) // back to before the file was converted
        emit stateChanged();
    emit edited(reversed(m_versions[m_current + 1].changes));
    emit textChanged();
    emit selectionRestored();
}

void Document::redo() {
    if (!canRedo())
        return;
    ++m_current;
    selection = m_versions[m_current].after;
    m_highlighter.edited(text(), m_versions[m_current].sameHead, m_versions[m_current].sameTail);
    if (m_journalFd >= 0 && m_current <= m_lastRecorded)
        record(payload(Redo));
    else
        startJournal();
    updateDirty();
    if (const bool crlf = m_crlf; detectNewline(), crlf != m_crlf)
        emit stateChanged();
    emit edited(m_versions[m_current].changes);
    emit textChanged();
    emit selectionRestored();
}

// Begins a journal at the current version. A new one replaces an old one in
// a single rename, so there is always one that is whole.
bool Document::startJournal() {
    if (m_closed) // work that was still under way can end after that
        return false;
    QDir().mkpath(m_folder);
    QFile::setPermissions(m_folder, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    const QString old = m_base;
    QString base;
    // What m_base names is only given up for a copy that is whole.
    const auto dropCopy = [&] {
        if (!base.isEmpty() && base != old)
            QFile::remove(m_folder + "/" + base);
    };
    const auto fail = [&] {
        const QString error = systemError();
        closeJournal();
        dropCopy();
        emit recoveryFailed(tr("Unsaved changes can't be protected: %1").arg(error));
        return false;
    };

    // An untouched large file already has its copy.
    if (!old.isEmpty() && text().size() > 0 && text().sameVersion(m_baseText)) {
        base = old;
    } else if (text().size() > 0) {
        base = QStringLiteral("base-%1").arg(old.isEmpty() ? 0 : old.mid(5).toInt() + 1);
        const int fd = ::open(QFile::encodeName(m_folder + "/" + base).constData(),
                              O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        const bool written = fd >= 0 && writeText(fd, text());
        if (fd >= 0)
            ::close(fd);
        if (!written)
            return fail();
    }

    if (m_journalFd >= 0)
        ::close(m_journalFd);
    const QString path = m_folder + "/journal";
    m_journalFd = ::open(QFile::encodeName(path + ".new").constData(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (m_journalFd < 0)
        return fail();
    m_journalSize = 0;
    m_firstRecorded = m_lastRecorded = m_current;
    const bool clean = text().sameVersion(m_saved) && m_everSaved;
    record(payload(Header, JournalVersion, m_path, base, text().size(), m_stamp, clean));
    if (m_journalFd < 0) {
        dropCopy();
        return false;
    }
    if (::rename(QFile::encodeName(path + ".new").constData(), QFile::encodeName(path).constData()) != 0)
        return fail();
    m_base = base;
    m_baseText = text();
    if (!old.isEmpty() && old != m_base)
        QFile::remove(m_folder + "/" + old);
    return true;
}

void Document::record(const QByteArray &bytes) {
    if (m_journalFd < 0)
        return;
    QByteArray framed;
    QDataStream out(&framed, QIODevice::WriteOnly);
    out << quint64(bytes.size()) << checksum(bytes);
    framed += bytes;
    if (!writeAll(m_journalFd, framed.constData(), framed.size())) {
        const QString error = systemError();
        // What is there still replays; the next edit starts a new journal,
        // from the text as it is then.
        (void)::ftruncate(m_journalFd, m_journalSize);
        ::close(m_journalFd);
        m_journalFd = -1;
        emit recoveryFailed(tr("Unsaved changes can't be protected: %1").arg(error));
        return;
    }
    m_journalSize += framed.size();
    syncSoon();
}

void Document::syncSoon() {
    m_syncSoon.start();
    if (!m_syncLatest.isActive())
        m_syncLatest.start();
}

void Document::sync(bool wait) {
    m_syncSoon.stop();
    m_syncLatest.stop();
    if (m_journalFd < 0)
        return;
    const int journal = ::fcntl(m_journalFd, F_DUPFD_CLOEXEC, 0);
    const QByteArray base = m_base.isEmpty() ? QByteArray() : QFile::encodeName(m_folder + "/" + m_base);
    const QByteArray folder = QFile::encodeName(m_folder);
    const auto work = [journal, base, folder] {
        const auto flush = [](const QByteArray &path) {
            const int fd = path.isEmpty() ? -1 : ::open(path.constData(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                ::fsync(fd);
                ::close(fd);
            }
        };
        flush(base); // costs nothing once it is on disk
        ::fdatasync(journal);
        ::close(journal);
        flush(folder);
    };
    if (wait)
        work();
    else
        QThreadPool::globalInstance()->start(work);
}

void Document::syncNow() { sync(true); }

void Document::closeJournal() {
    if (m_journalFd >= 0)
        ::close(m_journalFd);
    m_journalFd = -1;
    m_syncSoon.stop();
    m_syncLatest.stop();
}

void Document::discard() {
    ++m_generation;
    m_closed = true;
    closeJournal();
    if (!m_folder.isEmpty())
        QDir(m_folder).removeRecursively();
}

bool Document::keepHistory(const QString &folder) {
    if (m_path.isEmpty() || m_dirty || m_loading || m_saving || m_conflict || m_unread || m_journalFd < 0 || m_versions.size() < 2
        || std::max({text().size(), m_baseText.size(), m_journalSize}) > LargeFile)
        return false;
    return moveAway(folder);
}

bool Document::keepDiscarded(const QString &folder) {
    // While it is still being restored, all there is of it is in the files.
    if (m_loading ? !canRestore(m_folder) : m_journalFd < 0 && !startJournal())
        return false;
    return moveAway(folder);
}

bool Document::moveAway(const QString &folder) {
    if (folder.isEmpty() || m_folder.isEmpty()) // QDir("") is the working directory
        return false;
    sync(true);
    ++m_generation;
    closeJournal();
    QDir(folder).removeRecursively();
    QDir().mkpath(QFileInfo(folder).absolutePath());
    if (!QDir().rename(m_folder, folder))
        return false;
    ::utimensat(AT_FDCWD, QFile::encodeName(folder).constData(), nullptr, 0); // when it was closed
    m_folder.clear();
    m_closed = true;
    return true;
}

void Document::openWithHistory(const QString &path, const QString &folder) {
    if (canRestore(folder) && QDir().mkpath(QFileInfo(m_folder).absolutePath()) && QDir().rename(folder, m_folder)) {
        const DiskStamp stamp = DiskStamp::of(path);
        QFile file(path);
        if (stamp.size >= 0 && stamp.size <= LargeFile && file.open(QIODevice::ReadOnly)) {
            Restored restored = replay(m_folder);
            // Only the very same text will do: steps that lead elsewhere would
            // undo to something this file never was.
            if (restored.ok && restored.path == path && restored.versions[restored.current].text.bytes() == file.readAll()
                && file.error() == QFile::NoError) {
                restored.saved = restored.versions[restored.current].text;
                restored.everSaved = true;
                restored.stamp = stamp;
                adopt(std::move(restored));
                recordSaved();
                return;
            }
        }
        QDir(m_folder).removeRecursively();
    }
    open(path);
}

void Document::moveRecovery(const QString &folder) {
    // Without a folder of its own there is nothing to move, and an empty path
    // would name the working directory.
    if (m_closed || m_folder.isEmpty() || folder.isEmpty() || folder == m_folder || m_loading)
        return;
    const QString oldFolder = std::exchange(m_folder, folder), oldBase = std::exchange(m_base, {});
    closeJournal();
    if (startJournal()) {
        QDir(oldFolder).removeRecursively();
    } else {
        m_folder = oldFolder;
        m_base = oldBase;
    }
}

QString Document::setAside() {
    const QString aside = QDir::cleanPath(m_folder + "/../../unreadable-" + id());
    if (QDir().rename(m_folder, aside))
        return aside;
    // They stay, and this document goes elsewhere.
    return std::exchange(m_folder, m_folder + "-" + QUuid::createUuid().toString(QUuid::Id128));
}

bool Document::canRestore(const QString &folder) { return QFile::exists(folder + "/journal"); }

Document::Restored Document::replay(const QString &folder) {
    Restored result;
    QFile file(folder + "/journal");
    if (!file.open(QIODevice::ReadOnly))
        return result;
    const QByteArray log = file.readAll();
    result.journalSize = log.size();
    qsizetype at = 0;
    while (log.size() - at >= 12) {
        QDataStream frame(log.mid(at, 12));
        quint64 size;
        quint32 sum;
        frame >> size >> sum;
        // A record cut short by a power failure ends the journal.
        if (size > quint64(log.size() - at - 12))
            break;
        const QByteArray bytes = log.mid(at + 12, qsizetype(size));
        if (checksum(bytes) != sum)
            break;
        QDataStream in(bytes);
        in.setVersion(QDataStream::Qt_6_5);
        quint8 type;
        in >> type;
        if (type == Header) {
            quint32 version;
            qint64 length;
            bool clean;
            in >> version >> result.path >> result.base >> length >> result.stamp >> clean;
            if (version != JournalVersion)
                return result;
            Text text;
            if (length > 0) {
                QString error;
                const QString base = folder + "/" + result.base;
                std::shared_ptr<Storage> copy;
                if (QFileInfo(base).size() == length)
                    copy = Storage::fromPrivateFile(base, &error);
                // The copy may not have reached the disk, or can't be read, but
                // an untouched original is just as good.
                if (copy)
                    text = Text::fromStorage(copy);
                else if (QFile original(result.path); clean && DiskStamp::of(result.path) == result.stamp
                                                      && original.open(QIODevice::ReadOnly))
                    text = Text::fromBytes(original.readAll());
                if (text.size() != length)
                    return result;
            }
            result.versions.assign(1, {text, {}, {}, 0, 0, {}});
            result.everSaved = clean;
            if (clean || result.path.isEmpty())
                result.saved = clean ? text : Text();
            result.ok = true;
        } else if (!result.ok) {
            return result;
        } else if (type == Edits) {
            bool merge;
            Selection before, after;
            quint64 count;
            in >> merge >> before >> after >> count;
            std::vector<Edit> edits;
            for (quint64 i = 0; i < count && in.status() == QDataStream::Ok; ++i) {
                Edit edit;
                in >> edit.pos >> edit.removed >> edit.inserted;
                edits.push_back(edit);
            }
            if (in.status() == QDataStream::Ok && !in.atEnd())
                in >> before.others >> after.others;
            // The first edit after a new journal can continue a step that
            // the journal doesn't have.
            push(result.versions, result.current, edits, merge && result.current > 0, before, after, changesOf(edits));
        } else if (type == Undo) {
            if (result.current > 0)
                --result.current;
        } else if (type == Redo) {
            if (result.current + 1 < result.versions.size())
                ++result.current;
        } else if (type == Saved) {
            in >> result.path >> result.stamp;
            result.saved = result.versions[result.current].text;
            result.everSaved = true;
            result.away = false;
        } else if (type == Stamp) {
            in >> result.path >> result.stamp;
            result.away = false;
            result.everSaved = false; // the file holds something else
        } else if (type == Touched) {
            in >> result.path >> result.stamp; // and still what was saved
            result.away = result.stamp.size < 0;
        }
        at += 12 + qsizetype(size);
        result.validSize = at;
    }
    return result;
}

bool Document::restore(const QString &path) {
    if (!canRestore(m_folder))
        return false;
    const auto bases = QDir(m_folder).entryInfoList({"base-*"}, QDir::Files);
    qint64 largest = QFileInfo(m_folder + "/journal").size();
    for (const QFileInfo &base : bases)
        largest = std::max(largest, base.size());
    if (largest <= LargeFile) {
        Restored restored = replay(m_folder);
        if (!restored.ok)
            return false;
        adopt(std::move(restored));
        return true;
    }
    m_loading = true;
    m_path = path;
    const int generation = ++m_generation;
    QPointer<Document> self(this);
    const QString folder = m_folder;
    QThreadPool::globalInstance()->start([self, folder, generation] {
        auto restored = std::make_shared<Restored>(replay(folder));
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, generation, restored] {
                if (!self || self->m_generation != generation)
                    return;
                self->m_loading = false;
                if (restored->ok) {
                    self->adopt(std::move(*restored));
                    return;
                }
                self->m_path.clear();
                const QString aside = self->setAside();
                emit self->stateChanged();
                emit self->failed(tr("Some recovery files could not be read. They were kept in %1").arg(aside));
                emit self->restoreFailed();
            },
            Qt::QueuedConnection);
    });
    return true;
}

void Document::adopt(Restored restored) {
    m_path = restored.path;
    m_base = restored.base;
    m_versions = std::move(restored.versions);
    m_baseText = m_versions.front().text;
    m_current = restored.current;
    m_saved = restored.saved;
    m_away = restored.away && restored.everSaved;
    m_everSaved = (restored.everSaved && !m_away) || m_path.isEmpty();
    m_stamp = restored.stamp;
    m_firstRecorded = 0;
    m_lastRecorded = m_versions.size() - 1;
    // A text that is down to one line has its line endings from before.
    for (size_t i = m_current + 1; i-- > 0;)
        if (const Text &was = m_versions[i].text; was.lineCount() > 1) {
            m_crlf = was.at(was.lineStart(1) - 2) == '\r';
            break;
        }
    detectStyle();
    detectLanguage();
    updateDirty();

    // The file has all of a clean document. When it isn't the same file any
    // more, checkDisk() below loads it as an edit, so that what was here can
    // still be undone to.
    if (!m_dirty && !m_path.isEmpty() && restored.journalSize > LongJournal && m_stamp.size >= 0
        && DiskStamp::of(m_path) == m_stamp) {
        QDir(m_folder).removeRecursively();
        m_base.clear();
        open(m_path);
        return;
    }
    m_journalFd = ::open(QFile::encodeName(m_folder + "/journal").constData(), O_RDWR | O_APPEND | O_CLOEXEC);
    m_journalSize = restored.validSize;
    if (m_journalFd >= 0)
        (void)::ftruncate(m_journalFd, m_journalSize);
    // The session may have it from before the last edits.
    const auto clamp = [this](qint64 &pos) { pos = text().characterStart(std::clamp<qint64>(pos, 0, text().size())); };
    clamp(selection.anchor);
    clamp(selection.caret);
    emit stateChanged();
    emit textChanged();
    emit loaded();
    checkDisk();
}

void Document::recordSaved() { record(payload(Saved, m_path, m_stamp)); }

void Document::save(const QString &path, bool overwriteChanges) {
    if (m_saving || m_loading)
        return;
    const QString target = path.isEmpty() ? m_path : path;
    const bool elsewhere = target != m_path;
    if (m_unread && !elsewhere) {
        emit failed(tr("%1 could not be read, so saving would lose what is in it.").arg(target));
        return;
    }
    const Text snapshot = text();
    const DiskStamp expected = m_stamp;
    const bool inPlace = mustWriteInPlace(target);
    if (inPlace) {
        // Should the machine go down halfway, the journal has the text.
        if (m_journalFd < 0)
            startJournal();
        sync(true);
    }
    m_saving = true;
    emit stateChanged();
    QPointer<Document> self(this);
    // The locker keeps the application alive until the file is whole.
    auto locker = std::make_shared<QEventLoopLocker>();
    QThreadPool::globalInstance()->start([=] {
        QString error;
        bool changed = false, torn = false;
        // Taken from what was written, not from what is there afterwards:
        // that may already be another program's.
        DiskStamp stamp;
        if (!elsewhere && !overwriteChanges && DiskStamp::of(target) != expected && DiskStamp::of(target).size >= 0) {
            changed = true;
        } else if (inPlace) {
            writeInPlace(target, snapshot, &error, &torn, &stamp);
        } else {
            const mode_t special = specialMode(target);
            QSaveFile file(target);
            file.setDirectWriteFallback(false);
            bool written = file.open(QIODevice::WriteOnly)
                           && snapshot.forEachRun(0, snapshot.size(), [&](const char *data, qint64 n) {
                                  return file.write(data, n) == n;
                              })
                           && file.flush();
            if (written) {
                stamp = DiskStamp::of(file.handle());
                // commit() sets the mode without the special bits, and closes.
                const int same = special ? ::fcntl(file.handle(), F_DUPFD_CLOEXEC, 0) : -1;
                written = file.commit();
                if (same >= 0) {
                    if (written)
                        (void)::fchmod(same, special);
                    ::close(same);
                }
            }
            if (written)
                syncFolderOf(target); // before the journal says it is saved
            else
                error = file.errorString();
        }
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [=] {
                (void)locker;
                if (!self)
                    return;
                self->m_saving = false;
                if (changed) {
                    emit self->stateChanged();
                    emit self->saveConflict();
                    return;
                }
                if (!error.isEmpty()) {
                    if (torn && !elsewhere) { // what is there now is our doing, and not worth keeping
                        self->m_stamp = stamp;
                        self->m_everSaved = false;
                        self->updateDirty();
                    }
                    emit self->stateChanged();
                    emit self->failed(tr("Could not save %1: %2").arg(target, error));
                    return;
                }
                const bool renamed = self->m_path != target;
                self->m_path = target;
                if (renamed && self->m_chosenIndent == 0) {
                    self->softTabs = true; // unless the text or the name says otherwise
                    self->detectStyle();
                    emit self->indentChanged();
                }
                if (renamed && self->m_chosenLanguage.isEmpty()
                    && Languages::instance().detect(target, self->text().read(0, 16 * 1024)) != self->m_language)
                    self->detectLanguage();
                self->m_stamp = stamp;
                self->m_saved = snapshot;
                self->m_everSaved = true;
                self->m_away = false;
                self->m_conflict = false;
                self->m_unread = false;
                if (self->text().sameVersion(snapshot))
                    self->recordSaved();
                else if (self->m_journalFd >= 0)
                    // Typing went on meanwhile, and the journal can only mark
                    // the version it is at: still dirty, over the new file.
                    self->record(payload(Stamp, target, stamp));
                self->updateDirty();
                emit self->stateChanged();
                emit self->saved();
                // Changes made while saving were passed over.
                if (self)
                    self->checkDisk();
            },
            Qt::QueuedConnection);
    });
}

void Document::checkDisk() {
    if (m_path.isEmpty() || m_loading || m_saving || m_locked || m_closed)
        return;
    const DiskStamp now = DiskStamp::of(m_path);
    if (now == m_stamp) { // perhaps again, as when a backup is put back
        if (std::exchange(m_conflict, false))
            emit stateChanged();
        return;
    }
    if (m_unread) { // it changed, so perhaps it can be read now
        m_stamp = now;
        if (now.size >= 0)
            open(m_path);
        return;
    }
    if (now.size < 0) {
        // Deleted under us: this is the only copy now.
        if (std::exchange(m_conflict, false))
            emit stateChanged();
        if (m_everSaved) {
            // One that starts here begins with what the file held.
            if (m_journalFd < 0)
                startJournal();
            m_everSaved = false;
            m_away = true;
            m_stamp = now;
            record(payload(Touched, m_path, now));
            updateDirty();
        }
        return;
    }
    if (now.size == text().size() && now.size <= LargeFile) {
        QFile file(m_path);
        if (file.open(QIODevice::ReadOnly) && file.readAll() == text().bytes()) {
            m_stamp = now;
            m_saved = text();
            m_everSaved = true;
            m_away = false;
            m_conflict = false;
            recordSaved();
            updateDirty();
            emit stateChanged();
            return;
        }
    }
    if (m_dirty && (m_everSaved || m_away) && now.size == m_saved.size() && now.size <= LargeFile) {
        // Written again, or changed and changed back, as when git goes to
        // another branch and returns: these edits still fit it.
        QFile file(m_path);
        if (file.open(QIODevice::ReadOnly) && file.readAll() == m_saved.bytes()) {
            m_stamp = now;
            m_everSaved = true;
            m_away = false;
            m_conflict = false;
            if (m_journalFd >= 0)
                record(payload(Touched, m_path, now));
            updateDirty();
            emit stateChanged();
            return;
        }
    }
    if (m_conflict)
        return;
    if (m_dirty) {
        m_conflict = true;
        emit stateChanged();
    } else {
        loadTheirs();
    }
}

void Document::keepMine() {
    m_stamp = DiskStamp::of(m_path);
    m_away = false;
    m_everSaved = false; // undoing to what was saved isn't what the file holds now
    m_conflict = false;
    record(payload(Stamp, m_path, m_stamp));
    updateDirty();
    emit stateChanged();
}

void Document::loadTheirs() {
    if (!editable()) // a command is running on the text as it is
        return;
    const DiskStamp now = DiskStamp::of(m_path);
    const bool large = now.size > LargeFile || text().size() > LargeFile;
    QFile file(m_path);
    // Nothing is given up for a file that can't be read.
    const bool opened = now.size >= 0 && file.open(QIODevice::ReadOnly);
    const QByteArray theirs = opened && !large ? file.readAll() : QByteArray();
    if (!opened || file.error() != QFile::NoError) {
        emit failed(tr("Could not open %1: %2").arg(m_path, opened || now.size >= 0 ? file.errorString() : QString::fromLocal8Bit(strerror(ENOENT))));
        return;
    }
    m_conflict = false;
    if (large) {
        closeJournal();
        QDir(m_folder).removeRecursively();
        m_base.clear();
        open(m_path);
        return;
    }
    // An ordinary edit of just the part that differs, so it can be undone and
    // the reader stays where they were.
    const QByteArray mine = text().bytes();
    const qsizetype shorter = std::min(theirs.size(), mine.size());
    qsizetype head = 0, tail = 0;
    while (head < shorter && theirs[head] == mine[head])
        ++head;
    while (tail < shorter - head && theirs[theirs.size() - 1 - tail] == mine[mine.size() - 1 - tail])
        ++tail;
    const qint64 oldEnd = mine.size() - tail, shift = theirs.size() - mine.size();
    const auto moved = [&](qint64 pos) {
        return pos <= head ? pos : pos >= oldEnd ? pos + shift : std::min<qint64>(pos, theirs.size() - tail);
    };
    m_stamp = now;
    m_everSaved = true;
    m_away = false;
    emit rereading({{head, oldEnd - head, theirs.size() - tail - head}});
    if (head < shorter || theirs.size() != mine.size())
        apply({{head, oldEnd - head, theirs.mid(head, theirs.size() - tail - head)}},
              Selection::range(moved(selection.anchor), moved(selection.caret)));
    selection.anchor = text().characterStart(selection.anchor);
    selection.caret = text().characterStart(selection.caret);
    m_saved = text();
    detectNewline(); // it may have been converted
    recordSaved();
    updateDirty();
    emit stateChanged();
    emit reread();
}
