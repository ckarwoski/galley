#pragma once

#include <QObject>
#include <QStringList>

// Asks the user for files. Abstract, so tests can answer instead.
class FilePicker : public QObject {
    Q_OBJECT

public:
    explicit FilePicker(QObject *parent = nullptr) : QObject(parent) {}

    virtual void openFiles(const QString &folder) = 0;
    virtual void saveFile(const QString &folder, const QString &name) = 0;

signals:
    void openSelected(const QStringList &paths);
    void saveSelected(const QString &path);
    void failed(const QString &message);
};
