#pragma once

#include <QAbstractListModel>
#include <QFileSystemWatcher>
#include <QJsonObject>
#include <QPointer>
#include <QTimer>
#include <functional>

#include "document.h"
#include "filepicker.h"

// The open documents, as a list for the tabs, and the session that brings
// them back: on the next launch, after a crash, and after a power failure.
class Workspace : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int currentIndex READ currentIndex WRITE setCurrentIndex NOTIFY currentChanged)
    Q_PROPERTY(Document *current READ current NOTIFY currentChanged)
    Q_PROPERTY(int count READ count NOTIFY countChanged)
    Q_PROPERTY(QVariantList languages READ languages CONSTANT)
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)
    // The message only tells something, and nothing went wrong.
    Q_PROPERTY(bool notice READ notice NOTIFY messageChanged)

public:
    enum Role { TitleRole = Qt::UserRole + 1, UntitledRole, DirtyRole, PathRole, PlaceRole };

    // stateFolder holds the session and the recovery files.
    explicit Workspace(const QString &stateFolder, FilePicker *picker = nullptr, QObject *parent = nullptr);
    ~Workspace() override;

    int rowCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : int(m_documents.size()); }
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    int count() const { return int(m_documents.size()); }
    int currentIndex() const { return m_current; }
    void setCurrentIndex(int index);
    Document *current() const { return m_current >= 0 ? m_documents[m_current] : nullptr; }
    Document *at(int index) const { return m_documents.value(index); }
    QString message() const { return m_message; }
    QVariantList languages() const; // to choose from
    bool notice() const { return m_notice; }
    Q_INVOKABLE void setMessage(const QString &message) { say(message, false); }
    Q_INVOKABLE void setNotice(const QString &message) { say(message, true); }

    // For how many days the undo history of a closed file, and a tab closed
    // without saving, are kept; 0 for not at all. The oldest also go when there
    // is a lot of it.
    void keepClosed(int days);
    // Whether reopenClosed() can bring back what is closed without saving.
    Q_INVOKABLE bool keepsDiscarded(const QString &path) const;

    void restoreSession();
    // closed is what the session kept of it, to go on from.
    Document *openPath(const QString &path, qint64 line = 0, const QJsonObject &closed = {});
    Document *newWith(const QByteArray &bytes);

    Q_INVOKABLE void newDocument();
    Q_INVOKABLE void openDialog();
    Q_INVOKABLE void openUrls(const QList<QUrl> &urls);
    Q_INVOKABLE void save();
    Q_INVOKABLE void saveAs();
    // Answers to askToOverwrite and askToClose. They name the document: tabs
    // come, go and move while a question is open.
    Q_INVOKABLE void saveAnyway(Document *document);
    Q_INVOKABLE void closeWithoutSaving(Document *document);
    Q_INVOKABLE void saveAndClose(Document *document);
    // Closes a tab, asking first through askToClose when that loses work.
    Q_INVOKABLE void close(int index);
    // Opens what was closed last and isn't open again, if any: a file, or a tab
    // that was closed without saving, with its text.
    Q_INVOKABLE void reopenClosed();
    Q_INVOKABLE void next(int by);
    Q_INVOKABLE void move(int from, int to);
    Q_INVOKABLE void checkDisk();
    Q_INVOKABLE void clearMessage() { setMessage({}); }
    // Nothing is asked: everything unsaved is there on the next launch.
    Q_INVOKABLE void quit();
    void saveSession();

signals:
    void currentChanged();
    void countChanged();
    void messageChanged();
    void askToClose(Document *document);
    void askToOverwrite(Document *document);
    void goToLine(qint64 line);
    void documentClosed(Document *document);
    void raiseRequested();

private:
    Document *make(const QString &id = {}, const QString &path = {});
    QString recoveryFolder(const QString &id, const QString &path) const;
    QString closedFolder(const QString &path) const;
    void pruneClosed();
    void add(Document *document);
    // Adds it and shows it, in place of a blank tab.
    void show(Document *document);
    bool bringBackDiscarded(const QJsonObject &entry);
    // The one with this file, by this name or another.
    Document *openAt(const QString &path) const;
    void remove(int index);
    void changed(Document *document);
    void say(const QString &message, bool notice);
    void openFailed(const QString &message);
    // Once the text is there.
    void goToLineOf(Document *document, qint64 line);
    void goToLineNow(Document *document, qint64 line);
    // The folders that tell a file from others with its name, when there are any.
    QString placeOf(const Document *document) const;
    void placesChanged();
    int nextUntitled() const;
    void watch();
    void askWhere(Document *document);
    QString folderForDialogs() const;

    QString m_state;
    QString m_memory; // recovery files of files that are only in memory
    FilePicker *m_picker;
    QList<Document *> m_documents;
    int m_current = -1;
    QString m_message;
    bool m_notice = false;
    QHash<const Document *, qint64> m_lines; // to go to when they are first shown
    QStringList m_failures; // of the files being opened together
    // As in the session, the last one closed last. Only those closed without
    // saving have an id, which names their recovery files.
    QList<QJsonObject> m_closed;
    QString m_wanted; // the id of the one a notice asked to make way for
    QTimer m_saveSession;
    QFileSystemWatcher m_watcher;
    QTimer m_checkDisk;
    QPointer<Document> m_savingAs;
    QPointer<Document> m_closing;
    bool m_restoring = false;
    int m_keepDays = 30;
};
