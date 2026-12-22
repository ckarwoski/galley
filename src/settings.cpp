#include "settings.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSaveFile>

Settings::Settings(const QString &path, QObject *parent) : QObject(parent), m_path(path) {
    const QSettings file(path, QSettings::IniFormat);
    for (const QString &key : file.allKeys())
        m_values[key] = file.value(key);
    m_write.setSingleShot(true);
    m_write.setInterval(300);
    connect(&m_write, &QTimer::timeout, this, &Settings::write);
}

Settings::~Settings() {
    if (m_write.isActive())
        write();
}

void Settings::set(const QString &key, const QVariant &value) {
    m_values[key] = value;
    m_changed[key] = value.toString();
    m_write.start();
    emit changed();
}

// A value as an ini file has it: some characters mean something there.
static QByteArray written(QString value) {
    static const QRegularExpression special("[,;=\"\\\\]");
    if (!value.contains(special))
        return value.toUtf8();
    value.replace('\\', "\\\\").replace('"', "\\\"");
    return '"' + value.toUtf8() + '"';
}

void Settings::write() {
    m_write.stop();
    QByteArray contents;
    if (QFile file(m_path); file.exists()) {
        if (!file.open(QIODevice::ReadOnly))
            return;
        contents = file.readAll();
        if (file.error() != QFile::NoError)
            return;
    }
    for (auto it = m_changed.cbegin(); it != m_changed.cend(); ++it)
        contents = withValue(contents, it.key().section('/', 0, 0).toUtf8(), it.key().section('/', 1).toUtf8(), written(it.value()));
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    QSaveFile file(m_path);
    if (file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size() && file.commit())
        m_changed.clear();
}

// QSettings would write the file anew, without the comments people put in it.
QByteArray Settings::withValue(const QByteArray &contents, const QByteArray &section, const QByteArray &key,
                               const QByteArray &value) {
    const QByteArray newline = contents.contains("\r\n") ? "\r\n" : "\n";
    QList<QByteArray> lines = contents.split('\n');
    if (lines.last().isEmpty())
        lines.removeLast();
    bool inside = false;
    qsizetype known = -1, last = -1; // the line with the key, and the last one of the section with anything on it
    for (qsizetype i = 0; i < lines.size(); ++i) {
        if (lines[i].endsWith('\r'))
            lines[i].chop(1);
        const QByteArray line = lines[i].trimmed();
        if (line.startsWith('['))
            inside = line.startsWith('[' + section + ']');
        if (!inside || line.isEmpty())
            continue;
        last = i;
        if (const qsizetype equals = line.indexOf('='); equals > 0 && line.left(equals).trimmed() == key)
            known = i;
    }
    if (known >= 0) {
        // Only the value: the spaces and a comment beside it stay.
        QByteArray &line = lines[known];
        qsizetype from = line.indexOf('=') + 1;
        while (from < line.size() && (line[from] == ' ' || line[from] == '\t'))
            ++from;
        // A quoted value can have a ; of its own.
        qsizetype end = from;
        if (end < line.size() && line[end] == '"')
            for (++end; end < line.size() && line[end] != '"'; ++end)
                if (line[end] == '\\')
                    ++end;
        qsizetype to = line.indexOf(';', end);
        if (to < 0)
            to = line.size();
        while (to > from && (line[to - 1] == ' ' || line[to - 1] == '\t'))
            --to;
        line.replace(from, to - from, value);
    } else if (last >= 0) {
        lines.insert(last + 1, key + '=' + value);
    } else {
        if (!lines.isEmpty() && !lines.last().trimmed().isEmpty())
            lines << QByteArray();
        lines << '[' + section + ']' << key + '=' + value;
    }
    return lines.join(newline) + newline;
}
