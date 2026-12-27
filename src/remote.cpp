#include "remote.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalSocket>
#include <QRegularExpression>
#include <QStandardPaths>

Remote::Remote(Workspace *workspace, QObject *parent) : QObject(parent), m_workspace(workspace) {
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    connect(&m_server, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket *client = m_server.nextPendingConnection())
            accept(client);
    });
    connect(workspace, &Workspace::documentClosed, this, [this](Document *document) {
        for (auto it = m_waiting.begin(); it != m_waiting.end();) {
            it->remove(document);
            if (it->isEmpty()) {
                QLocalSocket *client = it.key();
                it = m_waiting.erase(it);
                client->write("closed\n");
                client->disconnectFromServer();
            } else {
                ++it;
            }
        }
    });
}

QString Remote::defaultSocket() {
    return QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation) + "/galley.sock";
}

bool Remote::listen(const QString &socket) {
    // The caller holds the lock, so a socket that is there was left behind.
    QLocalServer::removeServer(socket);
    return m_server.listen(socket);
}

void Remote::accept(QLocalSocket *client) {
    connect(client, &QLocalSocket::disconnected, this, [this, client] {
        m_waiting.remove(client);
        client->deleteLater();
    });
    const auto read = [this, client] {
        if (client->canReadLine())
            handle(client, client->readLine());
    };
    connect(client, &QLocalSocket::readyRead, this, read);
    read();
}

void Remote::handle(QLocalSocket *client, const QByteArray &line) {
    const QJsonObject request = QJsonDocument::fromJson(line).object();
    // Lets the compositor see that the user asked for this window.
    if (const QByteArray token = request.value("token").toString().toUtf8(); !token.isEmpty())
        qputenv("XDG_ACTIVATION_TOKEN", token);
    QSet<Document *> opened;
    for (const QJsonValue &value : request.value("files").toArray()) {
        const QJsonObject file = value.toObject();
        if (Document *document = m_workspace->openPath(file.value("path").toString(), file.value("line").toInteger()))
            opened << document;
    }
    for (const QJsonValue &text : request.value("texts").toArray())
        opened << m_workspace->newWith(QByteArray::fromBase64(text.toString().toLatin1()));
    emit m_workspace->raiseRequested();
    client->write("ok\n");
    if (request.value("wait").toBool() && !opened.isEmpty())
        m_waiting.insert(client, opened);
    else
        client->disconnectFromServer();
}

Remote::File Remote::parseFile(const QString &argument, const QString &folder) {
    const auto absolute = [&](const QString &path) { return QDir::isAbsolutePath(path) ? path : folder + "/" + path; };
    if (!QFileInfo::exists(absolute(argument))) {
        // A file whose own name ends in a number comes first.
        static const QRegularExpression lineOnly("^(.+):(\\d+):?$");
        if (const auto match = lineOnly.match(argument); match.hasMatch() && QFileInfo::exists(absolute(match.captured(1))))
            return {plainPath(absolute(match.captured(1))), match.captured(2).toLongLong()};
        static const QRegularExpression withLine("^(.+?):(\\d+)(?::\\d+)?:?$");
        const auto match = withLine.match(argument);
        if (match.hasMatch())
            return {plainPath(absolute(match.captured(1))), match.captured(2).toLongLong()};
    }
    return {plainPath(absolute(argument)), 0};
}

bool Remote::send(const QString &socket, const Request &request, bool *lost) {
    QLocalSocket server;
    server.connectToServer(socket);
    if (!server.waitForConnected(1000))
        return false;
    QJsonArray files;
    for (const File &file : request.files)
        files << QJsonObject{{"path", file.path}, {"line", file.line}};
    QJsonObject json{{"files", files}, {"wait", request.wait}, {"token", request.activationToken}};
    QJsonArray texts;
    for (const QByteArray &text : request.texts)
        texts << QString::fromLatin1(text.toBase64());
    json.insert("texts", texts);
    server.write(QJsonDocument(json).toJson(QJsonDocument::Compact) + "\n");
    const auto line = [&](int timeout) {
        while (!server.canReadLine())
            if (!server.waitForReadyRead(timeout))
                break;
        return server.readLine();
    };
    const bool heard = line(30000) == "ok\n";
    const bool closed = !request.wait || line(-1) == "closed\n";
    if (lost)
        *lost = !heard || !closed;
    return true;
}
