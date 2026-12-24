#pragma once

#include <QObject>
#include <QMap>
#include <QSettings>
#include <QTimer>
#include <cmath>

// What the user can set, kept in ~/.config/galley/galley.conf, which is meant
// to be edited by hand too.
class Settings : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString fontFamily READ fontFamily WRITE setFontFamily NOTIFY changed)
    Q_PROPERTY(double fontSize READ fontSize NOTIFY changed)
    // How large the desktop's text is. Without a size of its own, so is this.
    Q_PROPERTY(double textScale MEMBER m_textScale WRITE setTextScale NOTIFY changed)
    Q_PROPERTY(double lineHeight READ lineHeight NOTIFY changed)
    Q_PROPERTY(bool ligatures READ ligatures NOTIFY changed)
    Q_PROPERTY(bool wrap READ wrap WRITE setWrap NOTIFY changed)
    Q_PROPERTY(bool invisibles READ invisibles WRITE setInvisibles NOTIFY changed)

public:
    explicit Settings(const QString &path, QObject *parent = nullptr);
    ~Settings() override;

    // Empty follows the desktop's monospace font.
    QString fontFamily() const { return m_values.value("font/family").toString(); }
    void setFontFamily(const QString &family) {
        if (family != fontFamily())
            set("font/family", family);
    }
    // The size that was set, and how far the text is zoomed from it.
    double fontSize() const { return qBound(6.0, baseSize() + decimal("view/zoom", 0), 72.0); }
    void setTextScale(double scale) {
        if (scale == m_textScale)
            return;
        m_textScale = scale;
        emit changed();
    }
    double lineHeight() const { return qBound(1.0, decimal("font/lineHeight", 1.35), 3.0); }
    bool ligatures() const { return m_values.value("font/ligatures", true).toBool(); }
    // For how many days the undo history of closed files is kept.
    int historyDays() const {
        bool ok = false;
        const int days = m_values.value("history/days").toInt(&ok);
        return ok ? qBound(0, days, 3650) : 30;
    }
    bool wrap() const { return m_values.value("view/wrap", false).toBool(); }
    void setWrap(bool wrapped) { set("view/wrap", wrapped); }
    bool invisibles() const { return m_values.value("view/invisibles", false).toBool(); }
    void setInvisibles(bool shown) {
        set("view/invisibles", shown);
    }

    Q_INVOKABLE void zoom(double by) {
        set("view/zoom", by == 0 ? 0.0 : qBound(6.0, fontSize() + by, 72.0) - baseSize());
    }

    // The contents of an ini file with one value changed and the rest left as it is.
    static QByteArray withValue(const QByteArray &contents, const QByteArray &section, const QByteArray &key,
                                const QByteArray &value);

signals:
    void changed();

private:
    // What isn't a number counts as not set, rather than as 0.
    double decimal(const QString &key, double otherwise) const {
        bool ok = false;
        const double value = m_values.value(key).toDouble(&ok);
        return ok && std::isfinite(value) ? value : otherwise;
    }
    double baseSize() const { return qBound(6.0, decimal("font/size", qRound(14 * m_textScale)), 72.0); }
    void set(const QString &key, const QVariant &value);
    void write();

    QString m_path;
    double m_textScale = 1;
    QMap<QString, QVariant> m_values;
    QMap<QString, QString> m_changed; // not in the file yet
    QTimer m_write;                   // zooming with the wheel is many changes at once
};
