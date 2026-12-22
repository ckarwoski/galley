#pragma once

#include <QFont>
#include <QHash>
#include <QObject>
#include <QStringList>

// The installed fonts the text can be set in.
class Fonts : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    // Whether its letters are all as wide. Fonts say so themselves, but some
    // that are don't, and some without any letters do, so this measures them.
    static bool isMonospace(const QFont &font);

    Q_INVOKABLE QStringList monospace();

private:
    QHash<QString, bool> m_known; // measuring hundreds of fonts takes a moment
};
