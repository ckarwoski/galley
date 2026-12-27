#pragma once

#include <QHash>
#include <QLocalServer>
#include <QPointer>
#include <QSet>

#include "workspace.h"

// The `galley` command talks to the one running editor over a local socket:
// it says what to open, and with --wait hears when that has been closed.
class Remote : public QObject {
    Q_OBJECT

public:
    struct File {
        QString path;
        qint64 line = 0;
    };
    struct Request {
        QList<File> files;
        QList<QByteArray> texts; // from standard input and pipes
        bool wait = false;
        QString activationToken;
    };

    explicit Remote(Workspace *workspace, QObject *parent = nullptr);
    bool listen(const QString &socket);

    static QString defaultSocket();
    // "notes.txt:12" is line 12, unless there is a file called that.
    static File parseFile(const QString &argument, const QString &folder);
    // Sends a request; false when no editor listens. Blocks until the files
    // are closed when the request says to wait.
    static bool send(const QString &socket, const Request &request, bool *lost = nullptr);

private:
    void accept(QLocalSocket *client);
    void handle(QLocalSocket *client, const QByteArray &line);

    Workspace *m_workspace;
    // Before the server, whose clients leave this when it is destroyed.
    QHash<QLocalSocket *, QSet<Document *>> m_waiting;
    QLocalServer m_server;
};
