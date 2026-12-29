#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <atomic>
#include <memory>

#include "editorview.h"
#include "search.h"

// Find and replace in the document a view shows. The search runs beside the
// editor, so a pattern typed over a huge file never holds up the typing.
class Finder : public QObject {
    Q_OBJECT
    Q_PROPERTY(EditorView *view MEMBER m_view WRITE setView NOTIFY changed)
    Q_PROPERTY(bool active MEMBER m_active WRITE setActive NOTIFY changed)
    Q_PROPERTY(QString pattern READ pattern WRITE setPattern NOTIFY changed)
    Q_PROPERTY(QString replacement MEMBER m_replacement NOTIFY changed)
    Q_PROPERTY(bool regex READ regex WRITE setRegex NOTIFY changed)
    Q_PROPERTY(bool caseSensitive READ caseSensitive WRITE setCaseSensitive NOTIFY changed)
    Q_PROPERTY(bool wholeWord READ wholeWord WRITE setWholeWord NOTIFY changed)
    // Only looks in what was selected when this was turned on.
    Q_PROPERTY(bool inSelection READ inSelection WRITE setInSelection NOTIFY changed)
    Q_PROPERTY(bool busy READ busy NOTIFY resultChanged)
    Q_PROPERTY(bool replacing READ replacing NOTIFY resultChanged)
    Q_PROPERTY(int count READ count NOTIFY resultChanged)
    Q_PROPERTY(bool more READ more NOTIFY resultChanged)
    Q_PROPERTY(int position READ position NOTIFY resultChanged)
    Q_PROPERTY(QString error READ error NOTIFY resultChanged)

public:
    explicit Finder(QObject *parent = nullptr);
    ~Finder() override;

    void setView(EditorView *view);
    void setActive(bool active);
    QString pattern() const { return m_query.pattern; }
    void setPattern(const QString &v);
    bool regex() const { return m_query.regex; }
    void setRegex(bool v);
    bool caseSensitive() const { return m_query.caseSensitive; }
    void setCaseSensitive(bool v);
    bool wholeWord() const { return m_query.wholeWord; }
    void setWholeWord(bool v);
    bool inSelection() const { return !m_scope.empty(); }
    void setInSelection(bool v);
    bool busy() const { return m_busy; }
    // In the document it shows now.
    bool replacing() const;
    int count() const { return m_matches ? int(m_matches->size()) : 0; }
    bool more() const { return m_more; }
    // More than can be selected at once.
    Q_INVOKABLE bool tooMany() const { return count() > EditorView::MostCarets; }
    // Which match is selected, from 1; 0 when none is.
    int position() const;
    QString error() const { return m_replaceError.isEmpty() ? m_error : m_replaceError; }

    Q_INVOKABLE void next(int by = 1);
    Q_INVOKABLE void replace();
    // Turns every match into a selection, once the search is done.
    Q_INVOKABLE void selectAll();
    Q_INVOKABLE void replaceAll();
    // Leaves the text as it was.
    Q_INVOKABLE void cancelReplacing();
    // Takes a selection on one line as the pattern.
    Q_INVOKABLE void useSelection();

signals:
    void changed();
    void resultChanged();
    void replaced(int count);
    void allSelected();

private:
    void restart(bool jump);
    void run();
    void setScope(std::vector<Range> scope);
    std::shared_ptr<const std::vector<Range>> scope() const;

    static constexpr qint64 Limit = 1000000;
    QPointer<EditorView> m_view;
    QList<QMetaObject::Connection> m_connections;
    SearchQuery m_query;
    QString m_replacement;
    bool m_active = false, m_busy = false, m_more = false, m_jump = false;
    bool m_selectAll = false; // as is this
    std::vector<Range> m_scope; // from top to bottom; empty for all of the text
    int m_step = 0; // a move asked for while the search was still running
    QString m_error;
    QString m_replaceError; // stays while the text is searched again after it
    std::shared_ptr<const std::vector<Match>> m_matches;
    std::shared_ptr<std::atomic<bool>> m_cancel;
    // Cancels it, by the document it goes on in. One that is closed takes its
    // own along.
    QHash<const QObject *, std::shared_ptr<std::atomic<bool>>> m_replacing;
    QTimer m_later;
    qint64 m_from = 0; // where searching as you type starts from
};
