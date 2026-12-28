#pragma once

#include <QDataStream>
#include <QObject>
#include <QTimer>
#include <vector>

#include "highlighter.h"
#include "text.h"

// A run of text between anchor and caret, or in column mode the rectangle
// between two corners, whose cells may lie past the end of short lines.
// Outside column mode there can be others beside it, which never overlap.
struct Selection {
    qint64 anchor = 0, caret = 0;
    bool column = false;
    qint64 anchorLine = 0, caretLine = 0, anchorCell = 0, caretCell = 0;
    std::vector<Range> others; // in the order they were added, all before this one

    qint64 from() const { return std::min(anchor, caret); }
    qint64 to() const { return std::max(anchor, caret); }
    static Selection at(qint64 pos) { return range(pos, pos); }
    static Selection range(qint64 anchor, qint64 caret) {
        Selection selection;
        selection.anchor = anchor;
        selection.caret = caret;
        return selection;
    }
};

// What tells one version of a file on disk from another.
struct DiskStamp {
    qint64 size = -1; // -1: no such file, or not a regular one
    qint64 modified = 0;
    bool operator==(const DiskStamp &other) const { return size == other.size && modified == other.modified; }
    bool operator!=(const DiskStamp &other) const { return !(*this == other); }
    static DiskStamp of(const QString &path);
    static DiskStamp of(int fd);
};

// An absolute path without "." and "..". Where a ".." follows a symbolic link
// it means what it means to the kernel: the parent of where the link leads.
QString plainPath(const QString &path);

// A text, its history, the file it belongs to, and the recovery journal that
// brings all of it back after a crash.
//
// The journal is a log of edits beside a private copy of the text they start
// from. Each edit is written as it happens, so a killed editor loses nothing,
// and is forced to disk moments later, for when the whole machine goes down.
class Document : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString title READ title NOTIFY stateChanged)
    Q_PROPERTY(QString path READ path NOTIFY stateChanged)
    Q_PROPERTY(int untitled MEMBER untitledNumber NOTIFY stateChanged)
    Q_PROPERTY(bool dirty READ dirty NOTIFY stateChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY stateChanged)
    Q_PROPERTY(bool saving READ saving NOTIFY stateChanged)
    Q_PROPERTY(bool conflict READ conflict NOTIFY stateChanged)
    Q_PROPERTY(bool editable READ editable NOTIFY stateChanged)
    Q_PROPERTY(bool crlf READ crlf NOTIFY stateChanged)
    // What was chosen, empty to go by the file; and what it comes to.
    Q_PROPERTY(QString chosenLanguage MEMBER m_chosenLanguage WRITE chooseLanguage NOTIFY stateChanged)
    // What Tab puts in and how wide a tab is. Chosen: so many spaces, or tabs
    // that wide when negative, or 0 to go by the file.
    Q_PROPERTY(int chosenIndent READ chosenIndent WRITE chooseIndent NOTIFY stateChanged)
    Q_PROPERTY(bool softTabs MEMBER softTabs NOTIFY stateChanged)
    Q_PROPERTY(int tabSize MEMBER tabSize NOTIFY stateChanged)
    Q_PROPERTY(QString language READ language NOTIFY stateChanged)
    Q_PROPERTY(QString languageName READ languageName NOTIFY stateChanged)

public:
    struct Version {
        Text text;
        Selection before, after; // around the edit that led here
        // What that edit left alone at both ends of the text.
        qint64 sameHead = 0, sameTail = 0;
        std::vector<Change> changes; // and what it did between them
    };

    // folder is this document's own place for recovery files.
    explicit Document(const QString &folder, QObject *parent = nullptr);
    ~Document() override;

    QString folder() const { return m_folder; }
    QString id() const;
    QString path() const { return m_path; }
    QString title() const;
    int untitledNumber = 0;
    bool dirty() const { return m_dirty; }
    bool loading() const { return m_loading; }
    bool saving() const { return m_saving; }
    bool conflict() const { return m_conflict; }
    bool crlf() const { return m_crlf; }
    QByteArray newline() const { return m_crlf ? "\r\n" : "\n"; }
    bool editable() const { return !m_loading && !m_locked && !m_unread && !m_closed; }
    // A running command holds the text still, so its output still fits.
    void setLocked(bool locked);
    bool locked() const { return m_locked; }

    Highlighter &highlighter() { return m_highlighter; }
    QString chosenLanguage() const { return m_chosenLanguage; }
    void chooseLanguage(const QString &id);
    int chosenIndent() const { return m_chosenIndent; }
    void chooseIndent(int indent);
    // Goes by the file and what it says, unless a language was chosen.
    void detectLanguage();
    QString language() const { return m_language; }
    QString languageName() const;

    const Text &text() const { return m_versions[m_current].text; }

    // Where the reader is. The view owns these; they travel with the document.
    Selection selection;
    double scrollX = 0, scrollY = 0;
    int tabSize = 4;
    bool softTabs = true;

    void open(const QString &path);
    // Brings back what the journal holds. False when there is nothing usable.
    // It can take a while, and goes by this path until the journal says.
    bool restore(const QString &path = {});
    static bool canRestore(const QString &folder);
    // Moves recovery files that can't be read out of the way of new ones, for a
    // person to look at. Returns where they are.
    QString setAside();
    // path only names the file; empty saves where the document lives.
    void save(const QString &path = {}, bool overwriteChanges = false);
    void checkDisk();
    Q_INVOKABLE void keepMine();
    Q_INVOKABLE void loadTheirs();
    // Removes the recovery files: the document was closed on purpose.
    void discard();
    // The document is being closed, but its history is worth having when the
    // file is opened again: puts the recovery files in this folder. False when
    // there is nothing to keep, or the text isn't what the file holds.
    bool keepHistory(const QString &folder);
    // The same for one closed without saving, unsaved text and all.
    bool keepDiscarded(const QString &folder);
    // Opens a file with the history kept there, if it still leads to what the
    // file holds.
    void openWithHistory(const QString &path, const QString &folder);
    // Moves the recovery files, starting them over from the text as it is.
    void moveRecovery(const QString &folder);
    bool needsJournal() const { return m_journalFd >= 0; }

    // merge folds the edit into the previous undo step. changes says more
    // exactly what is different, for an edit that also covers what is not.
    void apply(const std::vector<Edit> &edits, const Selection &after, bool merge = false, std::vector<Change> changes = {});
    bool canUndo() const { return m_current > 0 && editable(); }
    bool canRedo() const { return m_current + 1 < m_versions.size() && editable(); }
    void undo();
    void redo();

    // Forces the journal to disk now and waits for it.
    void syncNow();

    static constexpr qint64 LargeFile = 8 * 1024 * 1024;

signals:
    // Just before textChanged, when the text there was is now this different.
    // Without it, the text is another one altogether.
    void edited(const std::vector<Change> &changes);
    void textChanged();
    void stateChanged();
    void indentChanged();
    void selectionRestored();
    // The file is read again: just before the text changes like this, and after.
    void rereading(const std::vector<Change> &changes);
    void reread();
    void loaded();
    void saved();
    // The file is not what it was when the document last read it.
    void saveConflict();
    void failed(const QString &message);
    // What restore() began in the background came to nothing.
    void restoreFailed();
    void recoveryFailed(const QString &message);

private:
    struct Restored {
        bool ok = false;
        QString path;
        QString base;
        std::vector<Version> versions;
        size_t current = 0;
        Text saved;
        bool everSaved = false;
        bool away = false;
        DiskStamp stamp;
        qint64 validSize = 0;
        qint64 journalSize = 0;
    };
    static Restored replay(const QString &folder);
    void adopt(Restored restored);

    void reset(const Text &text);
    void openFailed(const QString &message);
    void updateDirty();
    void detectStyle();
    void detectNewline();
    static void push(std::vector<Version> &versions, size_t &current, const std::vector<Edit> &edits, bool merge,
                     const Selection &before, const Selection &after, std::vector<Change> changes);
    bool startJournal();
    void record(const QByteArray &payload);
    void recordSaved();
    void syncSoon();
    void sync(bool wait);
    void closeJournal();
    bool moveAway(const QString &folder);

    QString m_folder;
    QString m_path;
    std::vector<Version> m_versions;
    size_t m_current = 0;
    Text m_saved;
    bool m_everSaved = false; // m_saved is what the file holds
    bool m_away = false; // or what it held before it was deleted
    DiskStamp m_stamp;
    bool m_dirty = false, m_loading = false, m_saving = false, m_conflict = false, m_crlf = false, m_locked = false;
    bool m_closed = false; // its recovery files are gone or put away, and stay so
    bool m_unread = false; // the file could not be read, so the text isn't what it holds
    QString m_chosenLanguage, m_language;
    int m_chosenIndent = 0;
    Highlighter m_highlighter;
    int m_generation = 0; // a load that was overtaken is ignored

    QString m_base; // name of the private copy in m_folder, if there is one
    Text m_baseText; // and what it holds
    int m_journalFd = -1;
    qint64 m_journalSize = 0;
    // The versions the journal can reach by undo and redo.
    size_t m_firstRecorded = 0, m_lastRecorded = 0;
    QTimer m_syncSoon, m_syncLatest;
};
