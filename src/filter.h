#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QStringList>

#include "editorview.h"

// Runs text through a shell command and puts the output in its place. The
// text changes only if the command succeeds, or the user says to take the
// output of one that didn't.
class Filter : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool running READ running NOTIFY changed)
    Q_PROPERTY(QString error READ error NOTIFY changed)
    // grep finding nothing and diff finding something both "fail" with 1.
    Q_PROPERTY(bool canUseAnyway READ canUseAnyway NOTIFY changed)
    Q_PROPERTY(QStringList history READ history NOTIFY changed)

public:
    // historyFile remembers commands between launches.
    explicit Filter(const QString &historyFile, QObject *parent = nullptr);
    ~Filter() override;

    bool running() const { return m_process != nullptr; }
    QString error() const { return m_error; }
    bool canUseAnyway() const { return m_failed; }
    QStringList history() const { return m_history; }

    // toNew leaves the text alone and hands the output to newDocument.
    Q_INVOKABLE void run(EditorView *view, const QString &command, bool toNew = false);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void useAnyway();
    Q_INVOKABLE void clearError();
    void documentClosed(Document *document);

signals:
    void changed();
    void done();
    void newDocument(const QByteArray &bytes);

private:
    void feed();
    void finish(const QString &error);
    void deliver();
    void kill();

    static constexpr qint64 MostOutput = 512 * 1024 * 1024;
    QString m_historyFile;
    QStringList m_history;
    QPointer<QProcess> m_process;
    QPointer<EditorView> m_view;
    QPointer<Document> m_document;
    Text m_input;
    Text m_before; // what the command was given, and where
    Selection m_selection;
    qint64 m_fed = 0, m_end = 0;
    QByteArray m_output, m_errors;
    QString m_error;
    bool m_toNew = false, m_failed = false;
};
