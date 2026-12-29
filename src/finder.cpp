#include "finder.h"

#include <QCoreApplication>
#include <QThreadPool>

Finder::Finder(QObject *parent) : QObject(parent) {
    m_later.setSingleShot(true);
    connect(&m_later, &QTimer::timeout, this, &Finder::run);
}

Finder::~Finder() {
    if (m_cancel)
        *m_cancel = true;
    for (const auto &cancel : std::as_const(m_replacing))
        *cancel = true;
}

bool Finder::replacing() const { return m_view && m_replacing.contains(m_view->document()); }

void Finder::cancelReplacing() {
    if (replacing())
        *m_replacing.value(m_view->document()) = true;
}

void Finder::setView(EditorView *view) {
    if (m_view == view)
        return;
    m_view = view;
    if (view) {
        const auto follow = [this] {
            for (const auto &connection : std::as_const(m_connections))
                disconnect(connection);
            m_connections.clear();
            setScope({});
            if (Document *document = m_view->document())
                m_connections << connect(document, &Document::edited, this, [this](const std::vector<Change> &changes) {
                                     if (m_scope.empty())
                                         return;
                                     const Shifts shifts(changes);
                                     std::vector<Range> scope = m_scope;
                                     for (Range &range : scope)
                                         range = shifts.moved(range);
                                     std::erase_if(scope, [](const Range &r) { return r.empty(); });
                                     setScope(scope);
                                 })
                              << connect(document, &Document::loaded, this, [this] { setScope({}); })
                              << connect(document, &Document::textChanged, this, [this] { restart(false); });
            restart(false);
        };
        connect(view, &EditorView::documentChanged, this, follow);
        connect(view, &EditorView::caretMoved, this, &Finder::resultChanged);
        follow();
    }
    emit changed();
}

void Finder::setActive(bool active) {
    if (m_active == active)
        return;
    m_active = active;
    if (active && m_view && m_view->document())
        m_from = m_view->document()->selection.from();
    if (!active)
        setScope({});
    restart(false);
    emit changed();
}

std::shared_ptr<const std::vector<Range>> Finder::scope() const {
    return m_scope.empty() ? nullptr : std::make_shared<const std::vector<Range>>(m_scope);
}

void Finder::setScope(std::vector<Range> scope) {
    if (scope == m_scope)
        return;
    const bool limited = inSelection();
    m_scope = std::move(scope);
    if (m_view)
        m_view->setScope(m_scope);
    if (limited != inSelection())
        emit changed();
}

void Finder::setInSelection(bool v) {
    std::vector<Range> scope;
    if (v && m_view && m_view->hasSelection())
        scope = m_view->selectedRanges();
    std::erase_if(scope, [](const Range &r) { return r.empty(); });
    if (!scope.empty())
        m_from = scope.front().from();
    setScope(scope);
    restart(v);
    emit changed();
}

void Finder::setPattern(const QString &v) {
    if (m_query.pattern == v)
        return;
    m_query.pattern = v;
    restart(true);
    emit changed();
}

void Finder::setRegex(bool v) {
    m_query.regex = v;
    restart(true);
    emit changed();
}

void Finder::setCaseSensitive(bool v) {
    m_query.caseSensitive = v;
    restart(true);
    emit changed();
}

void Finder::setWholeWord(bool v) {
    m_query.wholeWord = v;
    restart(true);
    emit changed();
}

void Finder::useSelection() {
    if (!m_view || !m_view->document() || m_view->columnMode())
        return;
    const Selection s = m_view->document()->selection;
    if (s.from() == s.to() || s.to() - s.from() > 1000)
        return;
    const QByteArray bytes = m_view->selectedText();
    if (!bytes.contains('\n')) {
        m_from = s.from();
        m_query.regex = false;
        setPattern(QString::fromUtf8(bytes));
        emit changed();
    }
}

void Finder::restart(bool jump) {
    if (m_cancel)
        *m_cancel = true;
    m_jump = m_jump || jump;
    m_matches.reset(); // their positions are of the text as it was
    m_more = false;
    if (m_view)
        m_view->setMatches(nullptr);
    m_error.clear();
    m_replaceError.clear();
    if (!m_active || m_query.pattern.isEmpty()) { // nothing is left waiting for a search that won't come
        m_jump = m_selectAll = false;
        m_step = 0;
    }
    m_busy = m_active && m_view && m_view->document() && !m_query.pattern.isEmpty();
    if (m_busy)
        m_later.start(jump ? 0 : 60);
    else
        m_later.stop();
    emit resultChanged();
}

void Finder::run() {
    if (!m_view || !m_view->document())
        return;
    m_cancel = std::make_shared<std::atomic<bool>>(false);
    QPointer<Finder> self(this);
    QThreadPool::globalInstance()->start([self, cancel = m_cancel, text = m_view->document()->text(), query = m_query,
                                          scope = scope()] {
        auto result = std::make_shared<SearchResult>(searchText(text, query, Limit, cancel.get(), 0, scope.get()));
        if (*cancel)
            return;
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, cancel, result] {
                if (!self || *cancel || !self->m_view)
                    return;
                self->m_busy = false;
                self->m_error = result->error;
                self->m_more = result->truncated;
                self->m_matches = std::make_shared<const std::vector<Match>>(std::move(result->matches));
                self->m_view->setMatches(self->m_matches);
                if (self->m_jump && !self->m_matches->empty()) {
                    const auto found = std::partition_point(self->m_matches->begin(), self->m_matches->end(),
                                                            [&](const Match &m) { return m.pos < self->m_from; });
                    const Match m = found == self->m_matches->end() ? self->m_matches->front() : *found;
                    self->m_view->select(Selection::range(m.pos, m.pos + m.length), true);
                }
                self->m_jump = false;
                if (const int step = std::exchange(self->m_step, 0))
                    self->next(step);
                emit self->resultChanged();
                if (std::exchange(self->m_selectAll, false))
                    self->selectAll();
            },
            Qt::QueuedConnection);
    });
}

void Finder::selectAll() {
    if (!m_view || !m_view->document() || m_query.pattern.isEmpty())
        return;
    if (!m_active || m_busy) { // the bar was closed, or it is still looking
        setActive(true);
        m_selectAll = true;
        return;
    }
    if (count() == 0)
        return;
    std::vector<Range> ranges;
    for (const Match &match : *m_matches)
        ranges.push_back({match.pos, match.pos + match.length});
    m_view->selectAllOf(ranges);
    emit allSelected();
}

int Finder::position() const {
    if (!m_matches || !m_view || !m_view->document())
        return 0;
    const Selection s = m_view->document()->selection;
    const auto found = std::partition_point(m_matches->begin(), m_matches->end(), [&](const Match &m) { return m.pos < s.from(); });
    return found != m_matches->end() && found->pos == s.from() && found->pos + found->length == s.to()
               ? int(found - m_matches->begin()) + 1
               : 0;
}

void Finder::next(int by) {
    if (!m_view || !m_view->document() || m_query.pattern.isEmpty())
        return;
    if (!m_active) { // finding again after the bar was closed
        m_step = by;
        setActive(true);
        return;
    }
    if (m_busy) {
        m_step = by;
        return;
    }
    if (count() == 0)
        return;
    if (!m_replaceError.isEmpty()) {
        m_replaceError.clear();
        emit resultChanged();
    }
    const Selection s = m_view->document()->selection;
    qint64 index;
    if (by > 0) {
        index = std::partition_point(m_matches->begin(), m_matches->end(),
                                     [&](const Match &m) { return m.pos < s.to() || (m.pos == s.from() && m.pos + m.length == s.to()); })
                - m_matches->begin();
        if (index >= count())
            index = 0;
    } else {
        index = std::partition_point(m_matches->begin(), m_matches->end(), [&](const Match &m) { return m.pos < s.from(); })
                - m_matches->begin() - 1;
        if (index < 0)
            index = count() - 1;
    }
    const Match m = (*m_matches)[size_t(index)];
    m_from = m.pos;
    m_view->select(Selection::range(m.pos, m.pos + m.length), true);
}

void Finder::replace() {
    if (!m_view || !m_view->document() || !m_view->document()->editable() || m_busy)
        return;
    const int at = position();
    if (at == 0)
        return next();
    const Match m = (*m_matches)[size_t(at - 1)];
    Document *document = m_view->document();
    // Going on from the match before, as the search did, finds the same one.
    const qint64 from = at > 1 ? (*m_matches)[size_t(at - 2)].pos + (*m_matches)[size_t(at - 2)].length : 0;
    QString error;
    const auto edits = replaceEdits(document->text(), m_query, m_replacement, document->newline(), from, m.pos + m.length, &error, nullptr,
                                    scope().get());
    const auto edit = std::find_if(edits.begin(), edits.end(), [&](const Edit &e) { return e.pos == m.pos && e.removed == m.length; });
    if (edit == edits.end())
        return next();
    m_step = 1;
    document->apply({*edit}, Selection::at(edit->pos + edit->inserted.size()));
}

void Finder::replaceAll() {
    if (!m_view || !m_view->document() || !m_view->document()->editable() || m_query.pattern.isEmpty() || replacing())
        return;
    const auto cancel = std::make_shared<std::atomic<bool>>(false);
    if (m_cancel)
        *m_cancel = true;
    m_later.stop();
    m_busy = true;
    m_error.clear();
    m_replaceError.clear();
    QPointer<Document> document(m_view->document());
    const QObject *key = document;
    m_replacing[key] = cancel;
    const auto destroyed = connect(document, &QObject::destroyed, this, [this, key, cancel] {
        *cancel = true;
        if (m_replacing.value(key) == cancel)
            m_replacing.remove(key);
    });
    document->setLocked(true); // the edits only fit the text they were found in
    emit resultChanged();
    QPointer<Finder> self(this);
    QThreadPool::globalInstance()->start([self, document, key, cancel, destroyed, text = document->text(), query = m_query,
                                          with = m_replacement, newline = document->newline(), scope = scope()] {
        QString error;
        auto edits = std::make_shared<std::vector<Edit>>(replaceEdits(text, query, with, newline, 0, text.size(), &error, cancel.get(), scope.get()));
        // Very many small edits are quicker as one large one.
        const size_t found = edits->size();
        std::vector<Change> changes;
        if (found > 10000 && !*cancel) {
            const qint64 from = edits->front().pos, to = edits->back().pos + edits->back().removed;
            if (to - from < 256 * 1024 * 1024) {
                QByteArray bytes;
                qint64 at = from;
                for (const Edit &edit : *edits) {
                    changes.push_back({edit.pos, edit.removed, edit.inserted.size()});
                    bytes += text.read(at, edit.pos - at) + edit.inserted;
                    at = edit.pos + edit.removed;
                }
                *edits = {{from, to - from, bytes}};
            }
        }
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, document, key, cancel, destroyed, edits, changes = std::move(changes), found, error] {
                disconnect(destroyed);
                if (self && self->m_replacing.value(key) == cancel)
                    self->m_replacing.remove(key);
                if (!document)
                    return;
                document->setLocked(false);
                if (!edits->empty() && !*cancel)
                    document->apply(*edits, Selection::at(edits->front().pos), false, changes);
                // Another one may be shown by now.
                if (!self || !self->m_view || self->m_view->document() != document)
                    return;
                self->restart(false);
                self->m_replaceError = *cancel ? tr("Cancelled.") : error;
                emit self->resultChanged();
                if (!*cancel)
                    emit self->replaced(int(found));
            },
            Qt::QueuedConnection);
    });
}
