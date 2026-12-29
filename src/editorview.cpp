#include "editorview.h"

#include <QClipboard>
#include <QDataStream>
#include <QDateTime>
#include <QDrag>
#include <QGuiApplication>
#include <QMimeData>
#include <QQuickWindow>
#include <QSGRectangleNode>
#include <QSGTextNode>
#include <QStyleHints>
#include <cmath>
#include <numeric>

namespace {

// Longer lines are drawn on a grid, a cell per byte, without shaping: a file
// that is one line of a gigabyte is as quick as any other.
constexpr qint64 LongLine = 8192;
constexpr qint64 GridChunk = 512;
constexpr double Padding = 8;
// Larger texts aren't wrapped: every line has to be looked at for that.
constexpr qint64 MostWrapped = 32 * 1024 * 1024;
constexpr qint64 MostWrappedLines = 2000000;
constexpr double ScrollBarRoom = 14;
const QString ColumnMime = QStringLiteral("application/x-galley-column");
const QString PiecesMime = QStringLiteral("application/x-galley-pieces");
const QString BytesMime = QStringLiteral("application/x-galley-bytes");

// The clipboard's text is Unicode, so bytes that aren't UTF-8 go beside it.
QMimeData *toMime(const QByteArray &bytes) {
    auto *mime = new QMimeData;
    mime->setText(QString::fromUtf8(bytes));
    if (!QUtf8StringView(bytes).isValidUtf8())
        mime->setData(BytesMime, bytes);
    return mime;
}

// With every line ending as \n.
QByteArray fromMime(const QMimeData *mime) {
    QByteArray bytes = mime->hasFormat(BytesMime) ? mime->data(BytesMime) : mime->text().toUtf8();
    return bytes.replace("\r\n", "\n");
}

// What a character is to the moves by word: 0 for space, 1 for what words are
// made of, 2 for the rest, and Joins for what belongs to the one before it.
constexpr int Joins = -1;
int kindOf(const QByteArray &bytes, qsizetype at, qsizetype *length) {
    const uchar c = uchar(bytes[at]);
    *length = 1;
    if (c < 0x80)
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' ? 0 : isalnum(c) || c == '_' ? 1 : 2;
    const int size = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : 2;
    if (c < 0xc2 || c > 0xf4 || at + size > bytes.size())
        return 1;
    char32_t code = c & (0x7f >> size);
    for (int i = 1; i < size; ++i) {
        const uchar next = uchar(bytes[at + i]);
        if ((next & 0xc0) != 0x80)
            return 1;
        code = code << 6 | (next & 0x3f);
    }
    const char32_t least = size == 4 ? 0x10000 : size == 3 ? 0x800 : 0x80;
    if (code < least || code > 0x10ffff || (code >= 0xd800 && code < 0xe000))
        return 1;
    *length = size;
    switch (QChar::category(code)) {
    case QChar::Separator_Space:
    case QChar::Separator_Line:
    case QChar::Separator_Paragraph:
        return 0;
    case QChar::Mark_NonSpacing:
    case QChar::Mark_SpacingCombining:
    case QChar::Mark_Enclosing:
    case QChar::Other_Format:
        return Joins;
    case QChar::Punctuation_Dash:
    case QChar::Punctuation_Open:
    case QChar::Punctuation_Close:
    case QChar::Punctuation_InitialQuote:
    case QChar::Punctuation_FinalQuote:
    case QChar::Punctuation_Other:
    case QChar::Symbol_Math:
    case QChar::Symbol_Currency:
    case QChar::Symbol_Modifier:
    case QChar::Symbol_Other:
        return code >= 0x1f3fb && code <= 0x1f3ff ? Joins : 2; // skin tones
    default:
        return 1;
    }
}

// The end of what is of this kind from here on.
qsizetype skip(const QByteArray &bytes, qsizetype at, int kind) {
    for (qsizetype length; at < bytes.size(); at += length)
        if (const int here = kindOf(bytes, at, &length); here != kind && here != Joins)
            break;
    return at;
}

// Where the character that ends here starts, with what it is.
qsizetype before(const QByteArray &bytes, qsizetype end, int *kind) {
    qsizetype at = end;
    do {
        const qsizetype to = at--;
        while (at > 0 && to - at < 4 && (uchar(bytes[at]) & 0xc0) == 0x80)
            --at;
        qsizetype length;
        *kind = kindOf(bytes, at, &length);
        if (length != to - at) { // not UTF-8
            at = to - 1;
            *kind = 1;
        }
    } while (*kind == Joins && at > 0);
    if (*kind == Joins)
        *kind = 1;
    return at;
}

qsizetype skipBack(const QByteArray &bytes, qsizetype end, int kind) {
    while (end > 0) {
        int here;
        const qsizetype at = before(bytes, end, &here);
        if (here != kind)
            break;
        end = at;
    }
    return end;
}

qint64 cellsIn(const QByteArray &bytes, const std::shared_ptr<ShapedLine> &shaped, double cell) {
    return qint64(std::llround(shaped->xAt(int(bytes.size())) / cell));
}

// The groups are transforms, though they move nothing: Qt's software renderer,
// used where there is no GPU, loses the item's position for rectangles added
// later under a plain node.
struct EditorNode : QSGNode {
    QSGNode *under = new QSGTransformNode, *lines = new QSGTransformNode, *over = new QSGTransformNode,
            *numbers = new QSGTransformNode;
    QMultiHash<QByteArray, QSGTransformNode *> drawn;
    int epoch = -1;
    EditorNode() {
        for (QSGNode *node : {under, lines, over, numbers})
            appendChildNode(node);
    }
};

void clear(QSGNode *node) {
    while (auto *child = node->firstChild()) {
        node->removeChildNode(child);
        delete child;
    }
}

} // namespace

EditorView::EditorView(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    setFlag(ItemIsFocusScope, false);
    setFlag(ItemAcceptsInputMethod);
    setAcceptedMouseButtons(Qt::LeftButton | Qt::MiddleButton | Qt::RightButton);
    setAcceptHoverEvents(true);
    setFlag(ItemAcceptsDrops);
    setClip(true);
    setActiveFocusOnTab(false);
    m_dragScroll.setInterval(16);
    connect(&m_dragScroll, &QTimer::timeout, this, [this] {
        const double over = m_mouse.y() < 0 ? m_mouse.y() : m_mouse.y() > height() ? m_mouse.y() - height() : 0;
        // The mouse can't go past the right edge where that is the screen's.
        constexpr double Edge = 4;
        const double beside = m_mouse.x() < m_gutter ? m_mouse.x() - m_gutter
                              : m_mouse.x() >= width() - Edge && m_mouse.x() > m_pressedX
                                  ? std::max(m_mouse.x() - width(), 0.0) + 8 * Edge
                                  : 0;
        if (over != 0 || beside != 0) {
            scrollTo(scrollX() + beside / 4, scrollY() + over / 2);
            mouseSelect(m_mouse, QGuiApplication::queryKeyboardModifiers() & Qt::AltModifier);
        }
    });
    connect(&m_blink, &QTimer::timeout, this, [this] {
        m_caretShown = !m_caretShown;
        // Settle after a while, so an idle editor doesn't wake the machine.
        if (++m_blinks > 20) {
            m_caretShown = true;
            m_blink.stop();
        }
        update();
    });
}

void EditorView::setDocument(Document *document) {
    if (m_document == document)
        return;
    for (const auto &connection : std::as_const(m_connections))
        disconnect(connection);
    m_connections.clear();
    if (m_document)
        m_document->highlighter().setShown(false);
    if (document)
        document->highlighter().setShown(true);
    m_document = document;
    m_matches.reset();
    m_scope.clear();
    m_rows.clear();
    m_placed = false;
    m_dragOthers.clear();
    m_typing = false;
    m_dragging = m_mayDragText = false;
    m_dragScroll.stop();
    m_dropAt = -1;
    m_wantedX.clear();
    m_widest = 0;
    m_unmeasured = true;
    m_preedit.clear();
    if (document) {
        m_connections << connect(document, &Document::edited, this, &EditorView::edited)
                      << connect(document, &Document::textChanged, this, &EditorView::textChanged)
                      << connect(document, &Document::stateChanged, this, &EditorView::historyChanged)
                      << connect(document, &Document::indentChanged, this, [this] {
                             m_metricsStale = true;
                             updateMetrics();
                             update();
                         })
                      << connect(&document->highlighter(), &Highlighter::changed, this, [this] { update(); })
                      << connect(document, &Document::selectionRestored, this, [this] {
                             m_typing = false;
                             m_wantedX.clear();
                             // Rows and cells are what an edit records of a
                             // column; its positions follow from the text.
                             const Selection s = m_document->selection;
                             if (s.column)
                                 m_document->selection = columnSelection(s.anchorLine, s.anchorCell, s.caretLine, s.caretCell);
                             emit caretMoved();
                             reveal();
                         })
                      << connect(document, &Document::rereading, this, [this](const std::vector<Change> &changes) {
                             m_caretSeen = caretInSight();
                             const qint64 at = std::clamp<qint64>(qint64((scrollY() - Padding) / m_metrics.height), 0, rowCount() - 1);
                             const qint64 pos = posAt(Spot{at, 0});
                             const bool within = std::ranges::any_of(changes, [&](const Change &c) {
                                 return pos > c.pos && pos < c.pos + c.removed;
                             });
                             m_topPos = within ? -1 : Shifts(changes).moved(pos, false);
                             m_topPast = scrollY() - double(at) * m_metrics.height;
                         })
                      << connect(document, &Document::reread, this, [this] {
                             m_typing = false;
                             m_wantedX.clear();
                             // The reader stays at what was being read.
                             if (m_topPos >= 0)
                                 scrollTo(scrollX(), double(spotOf(m_topPos).row) * m_metrics.height + m_topPast);
                             emit caretMoved();
                             if (m_caretSeen)
                                 reveal();
                         })
                      << connect(document, &Document::loaded, this, [this] {
                             m_metricsStale = true; // the tab size may differ
                             textChanged();
                             emit caretMoved();
                         });
    }
    m_metricsStale = true;
    updateMetrics(false); // it stays where it was left
    emit documentChanged();
    emit scrolled();
    emit caretMoved();
    wakeCaret();
    update();
}

void EditorView::restyle() {
    m_metricsStale = true;
    updateMetrics();
    emit styleChanged();
}

void EditorView::recolor() {
    ++m_epoch;
    emit styleChanged();
    update();
}

void EditorView::setThemeColors(const QVariantMap &v) {
    m_themeColors = v;
    // The first of these the theme has.
    const auto pick = [&](std::initializer_list<const char *> names) {
        for (const char *name : names)
            if (const QColor color = v.value(name).value<QColor>(); color.isValid())
                return color;
        return QColor();
    };
    m_colors[TextStyle::Plain] = QColor();
    m_colors[TextStyle::Comment] = pick({"dark_foreground", "muted"});
    m_colors[TextStyle::String] = pick({"green"});
    m_colors[TextStyle::Constant] = pick({"orange", "yellow"});
    m_colors[TextStyle::Keyword] = pick({"magenta"});
    m_colors[TextStyle::Function] = pick({"blue"});
    m_colors[TextStyle::Type] = pick({"yellow"});
    m_colors[TextStyle::Tag] = pick({"blue"});
    m_colors[TextStyle::Variable] = pick({"cyan"});
    m_colors[TextStyle::Escape] = pick({"cyan"});
    m_colors[TextStyle::Heading] = pick({"blue"});
    m_colors[TextStyle::Link] = pick({"cyan"});
    m_colors[TextStyle::Quiet] = pick({"dark_foreground", "muted"});
    m_colors[TextStyle::Wrong] = pick({"red"});
    m_shaped.clear();
    recolor();
}

void EditorView::updateMetrics(bool follow) {
    if (!m_metricsStale)
        return;
    m_metricsStale = false;
    const bool seen = follow && caretInSight();
    const double topLine = m_metrics.height > 0 ? scrollY() / m_metrics.height : 0;
    const double cell = m_metrics.cell;
    const double ratio = window() ? window()->effectiveDevicePixelRatio() : 1;
    m_metrics = TypeMetrics::make(m_family, m_size, m_lineHeight, m_ligatures, ratio, m_document ? m_document->tabSize : 4);
    m_shaped.clear();
    m_widest = 0;
    m_unmeasured = true;
    ++m_epoch;
    if (m_document) {
        m_document->scrollY = m_metrics.snap(topLine * m_metrics.height);
        if (cell > 0)
            m_document->scrollX = m_metrics.snap(scrollX() / cell * m_metrics.cell);
    }
    textChanged();
    if (seen)
        reveal();
}

void EditorView::keepScroll() {
    if (m_document && !m_document->loading())
        scrollTo(scrollX(), scrollY());
}

void EditorView::textChanged() {
    if (!m_document)
        return;
    const int digits = std::max(3, int(QString::number(text().lineCount()).size()));
    m_gutter = m_metrics.snap((digits + 2.5) * m_metrics.cell);
    rewrap();
    keepScroll();
    emit scrolled();
    emit caretMoved();
    emit historyChanged();
    update();
}

double EditorView::contentWidth() const {
    if (wraps())
        return width();
    const double measured = m_gutter + Padding + m_widest + 4 * m_metrics.cell;
    // Until lines have been drawn, where it was scrolled to is all there is to
    // go by.
    return m_unmeasured && scrollX() > 0 ? std::max(measured, scrollX() + width()) : measured;
}

double EditorView::contentHeight() const {
    return m_document ? double(rowCount()) * m_metrics.height + 2 * Padding : 0;
}

void EditorView::setScrollX(double x) { scrollTo(x, scrollY()); }
void EditorView::setScrollY(double y) { scrollTo(scrollX(), y); }

void EditorView::scrollTo(double x, double y) {
    if (!m_document || height() <= 0)
        return;
    x = m_metrics.snap(std::clamp(x, 0.0, std::max(0.0, contentWidth() - width())));
    y = m_metrics.snap(std::clamp(y, 0.0, std::max(0.0, contentHeight() - height())));
    if (x == m_document->scrollX && y == m_document->scrollY)
        return;
    m_document->scrollX = x;
    m_document->scrollY = y;
    emit scrolled();
    update();
}

void EditorView::reveal(bool center) {
    if (!m_document || height() <= 0)
        return;
    const auto [row, x] = caretSpot();
    const double top = double(row) * m_metrics.height + Padding, bottom = top + m_metrics.height;
    double toX = scrollX(), toY = scrollY();
    const double room = width() - m_gutter - Padding - 4 * m_metrics.cell;
    m_widest = std::max(m_widest, x);
    if (x < toX)
        toX = x - 4 * m_metrics.cell;
    else if (x > toX + room)
        toX = x - room;
    if (top < toY || bottom > toY + height()) {
        if (center)
            toY = top - height() / 3;
        else
            toY = top < toY ? top - Padding : bottom - height() + Padding;
    }
    scrollTo(toX, toY);
}

// --- Wrapping ---

bool EditorView::caretInSight() const {
    return m_document && boundingRect().contains(inputMethodQuery(Qt::ImCursorRectangle).toRectF().center());
}

void EditorView::setWrap(bool v) {
    // The caret stays in sight if it was.
    const bool seen = caretInSight();
    m_wrap = v;
    m_wantedX.clear();
    if (m_document) {
        rewrap();
        keepScroll();
        if (seen)
            reveal();
        emit scrolled();
        update();
    }
    emit styleChanged();
}

// How many rows each of these lines takes.
std::vector<qint64> EditorView::countRows(qint64 first, qint64 last) const {
    std::vector<qint64> counts;
    counts.reserve(size_t(last - first + 1));
    const qint64 from = text().lineStart(first);
    const QByteArray bytes = text().read(from, text().lineEnd(last) - from);
    for (qsizetype at = 0; qint64(counts.size()) <= last - first;) {
        qsizetype next = bytes.indexOf('\n', at);
        if (next < 0)
            next = bytes.size();
        const qsizetype end = next > at && next < bytes.size() && bytes[next - 1] == '\r' ? next - 1 : next;
        const auto line = QByteArrayView(bytes).sliced(at, end - at);
        if (line.size() > LongLine)
            counts.push_back((line.size() + m_columns - 1) / m_columns);
        // Most lines fit: nothing but a tab is wider than its bytes are many.
        else if (line.size() <= m_columns
                 && (line.size() * m_wrappedTab <= m_columns
                     || line.size() + std::count(line.begin(), line.end(), '\t') * (m_wrappedTab - 1) <= m_columns))
            counts.push_back(1);
        else
            counts.push_back(qint64(wrapLine(line.toByteArray(), m_columns, m_wrappedTab).size()));
        at = next + 1;
        if (next == bytes.size())
            break;
    }
    return counts;
}

// Works out where every line is, when the text is another one or the width
// has changed, and keeps what was at the top of the window there.
void EditorView::rewrap() {
    if (width() <= 0)
        return;
    const int columns = std::max(10, int((width() - m_gutter - Padding - ScrollBarRoom) / m_metrics.cell));
    const bool wrap = m_wrap && text().size() <= MostWrapped && text().lineCount() <= MostWrappedLines;
    if (wrap ? wraps() && columns == m_columns && m_metrics.tabSize == m_wrappedTab && m_wrapped.sameVersion(text()) : !wraps()) {
        m_placed = true;
        return;
    }
    // Another text than the rows are for has no place of theirs to keep.
    const bool keep = m_placed && (!wraps() || m_wrapped.sameVersion(text()));
    const double rows = scrollY() / m_metrics.height;
    const qint64 top = keep ? posAt(Spot{qint64(rows), 0}) : 0;
    m_rows.clear();
    m_wrapped = Text();
    if (wrap) {
        m_columns = columns;
        m_wrappedTab = m_metrics.tabSize;
        m_wrapped = text();
        m_rows = {0};
        m_rows.reserve(size_t(text().lineCount()) + 1);
        for (const qint64 count : countRows(0, text().lineCount() - 1))
            m_rows.push_back(m_rows.back() + count);
    }
    if (keep)
        m_document->scrollY = m_metrics.snap((double(spotOf(top).row) + rows - std::floor(rows)) * m_metrics.height);
    m_placed = true;
}

// The same for the lines an edit touched.
void EditorView::edited(const std::vector<Change> &changes) {
    m_typing = false; // whoever made it; apply() knows when it was typing
    if (!wraps() || changes.empty() || text().size() > MostWrapped || text().lineCount() > MostWrappedLines)
        return;
    const qint64 oldEnd = changes.back().pos + changes.back().removed;
    const qint64 first = text().lineOf(changes.front().pos);
    const qint64 oldLast = m_wrapped.lineOf(oldEnd), last = text().lineOf(text().size() - (m_wrapped.size() - oldEnd));
    const std::vector<qint64> counts = countRows(first, last);
    std::vector<qint64> starts;
    starts.reserve(counts.size());
    qint64 row = m_rows[size_t(first)];
    for (const qint64 count : counts)
        starts.push_back(row += count);
    const qint64 shift = row - m_rows[size_t(oldLast) + 1];
    const auto from = m_rows.begin() + first + 1, to = m_rows.begin() + oldLast + 2;
    if (starts.size() == size_t(to - from)) {
        std::copy(starts.begin(), starts.end(), from);
    } else {
        m_rows.erase(from, to);
        m_rows.insert(m_rows.begin() + first + 1, starts.begin(), starts.end());
    }
    if (shift != 0)
        for (size_t i = size_t(last) + 2; i < m_rows.size(); ++i)
            m_rows[i] += shift;
    m_wrapped = text();
}

qint64 EditorView::lineAt(qint64 row) const {
    row = std::clamp<qint64>(row, 0, rowCount() - 1);
    return wraps() ? std::upper_bound(m_rows.begin(), m_rows.end(), row) - m_rows.begin() - 1 : row;
}

EditorView::Layout EditorView::layout(qint64 number) const {
    Layout result{number, text().lineStart(number), text().lineEnd(number), 1, {}};
    if (wraps())
        result.count = m_rows[size_t(number) + 1] - m_rows[size_t(number)];
    if (result.count > 1 && result.end - result.start <= LongLine)
        result.starts = wrapLine(text().read(result.start, result.end - result.start), m_columns, m_wrappedTab);
    return result;
}

qint64 EditorView::rowStart(const Layout &layout, qint64 sub) const {
    if (sub <= 0)
        return layout.start;
    if (sub >= layout.count)
        return layout.end;
    return layout.starts.empty() ? text().characterStart(layout.start + sub * m_columns) : layout.start + layout.starts[size_t(sub)];
}

// Which row of its line a position is on. Where a row ends the next begins,
// and that is where the position is.
qint64 EditorView::rowWith(const Layout &layout, qint64 pos) const {
    if (layout.count == 1)
        return 0;
    if (layout.starts.empty()) {
        qint64 sub = std::clamp<qint64>((pos - layout.start) / m_columns, 0, layout.count - 1);
        if (sub + 1 < layout.count && rowStart(layout, sub + 1) <= pos) // a character over the edge
            ++sub;
        return sub;
    }
    return std::upper_bound(layout.starts.begin(), layout.starts.end(), pos - layout.start) - layout.starts.begin() - 1;
}

// A row as if it were a line of its own.
EditorView::Line EditorView::row(const Layout &layout, qint64 sub) const {
    if (layout.count == 1)
        return line(layout.number);
    Line result{rowStart(layout, sub), rowStart(layout, sub + 1), layout.starts.empty(), nullptr, {}};
    if (result.grid)
        return result;
    const QByteArray bytes = text().read(result.start, result.end - result.start);
    StyledLine here;
    if (const auto styles = m_document->highlighter().line(layout.number)) {
        const int from = int(result.start - layout.start), to = int(result.end - layout.start);
        for (const StyledSpan &span : *styles)
            if (span.to > from && span.from < to)
                here.push_back({std::max(span.from, from) - from, std::min(span.to, to) - from, span.style});
    }
    style(&result, bytes, here.empty() ? nullptr : &here);
    return result;
}

EditorView::Spot EditorView::spotOf(qint64 pos) const {
    const Layout here = layout(text().lineOf(pos));
    const qint64 sub = rowWith(here, pos);
    return {firstRow(here.number) + sub, xOf(row(here, sub), pos)};
}

EditorView::Spot EditorView::caretSpot() const {
    const Selection &s = m_document->selection;
    if (!s.column)
        return spotOf(s.caret);
    const Edge edge = edgeAt(s.caretLine, s.caretCell);
    if (!wraps())
        return {s.caretLine, double(s.caretCell) * m_metrics.cell};
    const Spot spot = spotOf(edge.pos);
    return {spot.row, spot.x + double(edge.missing) * m_metrics.cell};
}

qint64 EditorView::posAt(const Spot &spot) const {
    const Layout here = layout(lineAt(spot.row));
    const qint64 sub = std::clamp<qint64>(spot.row - firstRow(here.number), 0, here.count - 1);
    const Line at = row(here, sub);
    const qint64 pos = posAt(at, spot.x);
    // The end of a row is the start of the next: stay on this one.
    return sub + 1 < here.count && pos >= at.end ? std::max(at.start, previousPos(at.end)) : pos;
}

EditorView::Spot EditorView::spotAt(const QPointF &point) const {
    return {std::clamp<qint64>(qint64(std::floor((point.y() - Padding + scrollY()) / m_metrics.height)), 0, rowCount() - 1),
            point.x() - m_gutter - Padding + scrollX()};
}

std::pair<qint64, double> EditorView::cellAt(const Spot &spot) const {
    const qint64 number = lineAt(spot.row), sub = spot.row - firstRow(number);
    const double cell = spot.x / m_metrics.cell;
    return {number, sub == 0 ? cell : std::max(0.0, cell) + double(cellOf(line(number), rowStart(layout(number), sub)))};
}

// --- Lines and positions ---

std::shared_ptr<ShapedLine> EditorView::shape(const QByteArray &bytes, bool grid) const {
    const QByteArray key = (grid ? 'g' : 's') + bytes;
    if (auto *known = m_shaped.object(key))
        return *known;
    auto shaped = grid ? ShapedLine::grid(bytes, m_metrics) : std::make_shared<ShapedLine>(bytes, m_metrics);
    m_shaped.insert(key, new std::shared_ptr<ShapedLine>(shaped));
    return shaped;
}

EditorView::Line EditorView::line(qint64 number) const {
    Line result{text().lineStart(number), text().lineEnd(number), false, nullptr, {}};
    result.grid = result.end - result.start > LongLine;
    if (result.grid)
        return result;
    const QByteArray bytes = text().read(result.start, result.end - result.start);
    style(&result, bytes, m_document->highlighter().line(number).get());
    return result;
}

void EditorView::style(Line *line, const QByteArray &bytes, const StyledLine *styles) const {
    if (!styles) {
        line->key = 's' + bytes;
        line->shaped = shape(bytes);
        return;
    }
    line->key = 'h' + QByteArray(reinterpret_cast<const char *>(styles->data()), qsizetype(styles->size() * sizeof(StyledSpan)))
                + '\n' + bytes;
    if (auto *known = m_shaped.object(line->key)) {
        line->shaped = *known;
    } else {
        line->shaped = std::make_shared<ShapedLine>(bytes, m_metrics, styles, &m_colors);
        m_shaped.insert(line->key, new std::shared_ptr<ShapedLine>(line->shaped));
    }
}

std::shared_ptr<ShapedLine> EditorView::marks(const QByteArray &key, const QByteArray &bytes, const QByteArray &ending,
                                              const ShapedLine *line) const {
    if (auto *known = m_shaped.object(key))
        return *known;
    auto shaped = ShapedLine::invisibles(bytes, ending, line, m_metrics, m_colors[TextStyle::Wrong]);
    m_shaped.insert(key, new std::shared_ptr<ShapedLine>(shaped));
    return shaped;
}

double EditorView::xOf(const Line &line, qint64 pos) const {
    const qint64 offset = std::clamp<qint64>(pos, line.start, line.end) - line.start;
    return line.grid ? double(offset) * m_metrics.cell : line.shaped->xAt(int(offset));
}

qint64 EditorView::posAt(const Line &line, double x) const {
    if (!line.grid)
        return line.start + line.shaped->byteAt(x);
    qint64 pos = std::clamp<qint64>(line.start + std::llround(x / m_metrics.cell), line.start, line.end);
    while (pos > line.start && pos < line.end && (text().at(pos) & 0xC0) == 0x80)
        --pos;
    return pos;
}

qint64 EditorView::cellOf(const Line &line, qint64 pos) const { return std::llround(xOf(line, pos) / m_metrics.cell); }

qint64 EditorView::cellsFrom(qint64 cell, const QByteArray &bytes) const {
    const qint64 before = bytes.contains('\t') ? cell % m_metrics.tabSize : 0;
    return cellsIn(QByteArray(before, ' ') + bytes, shape(QByteArray(before, ' ') + bytes), m_metrics.cell) - before;
}

EditorView::Edge EditorView::edgeAt(qint64 number, qint64 cell) const {
    const qint64 start = text().lineStart(number), end = text().lineEnd(number);
    if (end - start <= LongLine) {
        // Plain text needs no shaping, which matters in a column that is
        // thousands of lines tall.
        const QByteArray bytes = text().read(start, end - start);
        qint64 at = 0, cells = 0;
        bool plain = true;
        for (; at < bytes.size() && cells < cell; ++at) {
            const uchar c = uchar(bytes[at]);
            const qint64 next = c == '\t' ? (cells / m_metrics.tabSize + 1) * m_metrics.tabSize : cells + 1;
            if (c >= 0x80) {
                plain = false;
                break;
            }
            if (next > cell && next - cell > cell - cells)
                break; // the near side of a tab
            cells = next;
        }
        // A mark that combines with the last character belongs before the edge.
        if (plain && at < bytes.size() && uchar(bytes[at]) >= 0x80)
            plain = false;
        if (plain)
        {
            const qint64 missing = at == bytes.size() ? std::max<qint64>(0, cell - cells) : 0;
            return {start + at, missing, cells + missing};
        }
    }
    const Line shaped = line(number);
    const qint64 width = cellOf(shaped, shaped.end);
    if (cell >= width)
        return {shaped.end, cell - width, cell};
    const qint64 pos = posAt(shaped, double(cell) * m_metrics.cell);
    return {pos, 0, cellOf(shaped, pos)};
}

EditorView::Rows EditorView::rows() const {
    const Selection &s = m_document->selection;
    const qint64 last = text().lineCount() - 1;
    return {std::min({s.anchorLine, s.caretLine, last}), std::min(std::max(s.anchorLine, s.caretLine), last),
            std::min(s.anchorCell, s.caretCell), std::max(s.anchorCell, s.caretCell)};
}

qint64 EditorView::nextPos(qint64 pos) const {
    const Line here = line(text().lineOf(pos));
    if (pos >= here.end) {
        if (text().at(pos) == '\r' && text().at(pos + 1) == '\n')
            return pos + 2;
        return std::min(pos + 1, text().size());
    }
    if (!here.grid)
        return here.start + here.shaped->next(int(pos - here.start));
    ++pos;
    while (pos < here.end && (text().at(pos) & 0xC0) == 0x80)
        ++pos;
    return pos;
}

qint64 EditorView::previousPos(qint64 pos) const {
    if (pos <= 0)
        return 0;
    const qint64 number = text().lineOf(pos);
    const Line here = line(number);
    if (pos <= here.start)
        return text().lineEnd(number - 1);
    if (pos > here.end) // between the two characters of a line ending
        return here.end;
    if (!here.grid)
        return here.start + here.shaped->previous(int(pos - here.start));
    --pos;
    while (pos > here.start && (text().at(pos) & 0xC0) == 0x80)
        --pos;
    return pos;
}

qint64 EditorView::nextWord(qint64 pos) const {
    const QByteArray ahead = text().read(pos, 64 * 1024);
    const qsizetype i = skip(ahead, 0, 0);
    if (i == ahead.size())
        return pos + i;
    qsizetype length;
    const int kind = kindOf(ahead, i, &length);
    return pos + skip(ahead, i, kind == Joins ? 1 : kind);
}

qint64 EditorView::previousWord(qint64 pos) const {
    const qint64 from = std::max<qint64>(0, pos - 64 * 1024);
    const QByteArray behind = text().read(from, pos - from);
    const qsizetype i = skipBack(behind, behind.size(), 0);
    if (i == 0)
        return from;
    int kind;
    before(behind, i, &kind);
    return from + skipBack(behind, i, kind);
}

Range EditorView::wordAt(qint64 pos) const {
    const Line here = line(text().lineOf(pos));
    if (here.start == here.end)
        return {pos, pos};
    // The character after it, or the last one of the line.
    const qint64 probe = pos < here.end ? pos : std::max(here.start, previousPos(here.end));
    const qint64 first = std::max(here.start, probe - 65536);
    const QByteArray behind = text().read(first, probe - first), ahead = text().read(probe, std::min<qint64>(here.end - probe, 65536));
    qsizetype length;
    int kind = kindOf(ahead, 0, &length);
    if (kind == Joins && behind.isEmpty())
        kind = 1;
    else if (kind == Joins)
        before(behind, behind.size(), &kind);
    return {first + skipBack(behind, behind.size(), kind), probe + skip(ahead, 0, kind)};
}

// --- Selection ---

qint64 EditorView::caretLine() const {
    if (!m_document)
        return 1;
    const Selection &s = m_document->selection;
    return (s.column ? s.caretLine : text().lineOf(s.caret)) + 1;
}

qint64 EditorView::caretColumn() const {
    if (!m_document)
        return 1;
    const Selection &s = m_document->selection;
    return (s.column ? s.caretCell : cellOf(line(text().lineOf(s.caret)), s.caret)) + 1;
}

qint64 EditorView::selectedBytes() const {
    if (!m_document)
        return 0;
    qint64 bytes = 0;
    if (!m_document->selection.column)
        for (const Range &range : all())
            bytes += range.to() - range.from();
    return bytes;
}

qint64 EditorView::selectedCharacters() const {
    if (selectedBytes() > 1024 * 1024)
        return -1;
    qint64 characters = 0;
    if (m_document && !m_document->selection.column)
        for (const Range &range : all()) {
            const QByteArray bytes = text().read(range.from(), range.to() - range.from());
            characters += std::count_if(bytes.begin(), bytes.end(), [](char c) { return (c & 0xC0) != 0x80; }) - bytes.count("\r\n");
        }
    return characters;
}

qint64 EditorView::selectedLines() const {
    if (!m_document)
        return 0;
    const Selection &s = m_document->selection;
    if (s.column)
        return rows().bottom - rows().top + 1;
    if (multiple())
        return qint64(selectedLineNumbers().size());
    return s.from() == s.to() ? 0 : text().lineOf(s.to()) - text().lineOf(s.from()) + 1;
}

bool EditorView::hasSelection() const {
    if (!m_document)
        return false;
    const Selection &s = m_document->selection;
    return s.column ? s.anchorCell != s.caretCell
                    : s.anchor != s.caret || std::any_of(s.others.begin(), s.others.end(), [](const Range &r) { return !r.empty(); });
}

QByteArray EditorView::selectedText() const {
    if (!hasSelection())
        return {};
    const Selection &s = m_document->selection;
    if (!s.column && s.others.empty())
        return text().read(s.from(), s.to() - s.from());
    QByteArray out;
    // One that ends with the end of its line needs no other.
    bool ended = true;
    for (const Range &range : selectedRanges()) {
        if (!ended)
            out += m_document->newline();
        ended = !range.empty() && text().at(range.to() - 1) == '\n';
        out += text().read(range.from(), range.to() - range.from());
    }
    return out;
}

std::vector<Range> EditorView::selectedRanges() const {
    std::vector<Range> ranges;
    if (!m_document)
        return ranges;
    if (m_document->selection.column) {
        const Rows r = rows();
        for (qint64 number = r.top; number <= r.bottom; ++number)
            ranges.push_back({edgeAt(number, r.left).pos, edgeAt(number, r.right).pos});
        return ranges;
    }
    ranges = all();
    std::sort(ranges.begin(), ranges.end(), [](const Range &a, const Range &b) { return a.from() < b.from(); });
    return ranges;
}

std::vector<Range> EditorView::all() const {
    const Selection &s = m_document->selection;
    std::vector<Range> ranges = s.others;
    ranges.push_back({s.anchor, s.caret});
    return ranges;
}

std::vector<size_t> EditorView::inOrder(const std::vector<Range> &ranges) const {
    std::vector<size_t> order(ranges.size());
    std::iota(order.begin(), order.end(), size_t(0));
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return ranges[a].from() < ranges[b].from(); });
    return order;
}

Selection EditorView::together(std::vector<Range> ranges) {
    struct Placed {
        Range range;
        size_t age;
    };
    std::vector<Placed> sorted, kept;
    for (size_t i = 0; i < ranges.size(); ++i)
        sorted.push_back({ranges[i], i});
    std::sort(sorted.begin(), sorted.end(), [](const Placed &a, const Placed &b) {
        return std::pair(a.range.from(), a.range.to()) < std::pair(b.range.from(), b.range.to());
    });
    for (const Placed &next : sorted) {
        // A caret at the edge of a selection is part of it; two selections
        // side by side stay two.
        if (kept.empty() || next.range.from() > kept.back().range.to()
            || (next.range.from() == kept.back().range.to() && !next.range.empty() && !kept.back().range.empty())) {
            kept.push_back(next);
            continue;
        }
        Placed &last = kept.back();
        const qint64 from = last.range.from(), to = std::max(last.range.to(), next.range.to());
        const Range &newer = next.range.empty() || (next.age < last.age && !last.range.empty()) ? last.range : next.range;
        last.range = newer.caret < newer.anchor ? Range{to, from} : Range{from, to};
        last.age = std::max(last.age, next.age);
    }
    std::sort(kept.begin(), kept.end(), [](const Placed &a, const Placed &b) { return a.age < b.age; });
    Selection selection = Selection::range(kept.back().range.anchor, kept.back().range.caret);
    for (size_t i = 0; i + 1 < kept.size(); ++i)
        selection.others.push_back(kept[i].range);
    return selection;
}

void EditorView::selectAllOf(const std::vector<Range> &ranges) {
    if (m_document && !ranges.empty())
        select(together({ranges.begin(), ranges.begin() + std::min<qsizetype>(qsizetype(ranges.size()), MostCarets)}));
}

void EditorView::setScope(const std::vector<Range> &ranges) {
    m_scope = ranges;
    update();
}

void EditorView::setSelection(const Selection &selection) {
    if (!m_document)
        return;
    m_document->selection = selection;
    m_typing = false;
    m_wantedX.clear();
    emit caretMoved();
    wakeCaret();
    if (window())
        updateInputMethod(Qt::ImCursorRectangle);
    update();
}

void EditorView::select(const Selection &selection, bool center) {
    m_wantedX.clear();
    setSelection(selection);
    reveal(center);
}

Selection EditorView::columnSelection(qint64 anchorLine, qint64 anchorCell, qint64 caretLine, qint64 caretCell) const {
    Selection s;
    const qint64 last = text().lineCount() - 1;
    s.column = true;
    s.anchorLine = std::clamp<qint64>(anchorLine, 0, last);
    s.caretLine = std::clamp<qint64>(caretLine, 0, last);
    s.anchorCell = std::max<qint64>(0, anchorCell);
    s.caretCell = std::max<qint64>(0, caretCell);
    s.anchor = edgeAt(s.anchorLine, s.anchorCell).pos;
    s.caret = edgeAt(s.caretLine, s.caretCell).pos;
    return s;
}

void EditorView::startColumn() {
    const Selection &s = m_document->selection;
    if (s.column)
        return;
    const qint64 anchorLine = text().lineOf(s.anchor), caretLine = text().lineOf(s.caret);
    setSelection(columnSelection(anchorLine, cellOf(line(anchorLine), s.anchor), caretLine, cellOf(line(caretLine), s.caret)));
}

void EditorView::toggleColumn() {
    if (!m_document)
        return;
    const Selection s = m_document->selection;
    if (s.column)
        setSelection(Selection::range(s.anchor, s.caret));
    else if (s.anchor != s.caret && s.others.empty())
        startColumn();
}

// As in TextMate, a column that is moved sideways comes apart: into a
// selection for each row, or a caret where it has no width.
void EditorView::splitColumn() {
    if (m_document->selection.column && m_document->selection.anchorLine != m_document->selection.caretLine)
        setSelection(together(selectedRanges()));
    else if (m_document->selection.column)
        setSelection(Selection::range(m_document->selection.anchor, m_document->selection.caret));
}

void EditorView::selectNext() {
    if (!m_document)
        return;
    splitColumn();
    std::vector<Range> ranges = all();
    if (std::any_of(ranges.begin(), ranges.end(), [](const Range &r) { return r.empty(); })) {
        for (Range &range : ranges)
            if (range.empty())
                range = wordAt(range.caret);
        select(together(ranges));
        return;
    }
    const Range last = ranges.back();
    if (last.to() - last.from() > 64 * 1024 || qint64(ranges.size()) >= MostCarets)
        return;
    qint64 from = 0;
    for (const Range &range : ranges)
        from = std::max(from, range.to());
    SearchQuery query;
    query.pattern = QString::fromUtf8(text().read(last.from(), last.to() - last.from()));
    query.caseSensitive = true;
    const SearchResult found = searchText(text(), query, 1, nullptr, from);
    if (found.matches.empty())
        return;
    ranges.push_back({found.matches.front().pos, found.matches.front().pos + found.matches.front().length});
    select(together(ranges));
}

void EditorView::deselectLast() {
    if (!m_document || !multiple())
        return;
    std::vector<Range> ranges = all();
    if (hasSelection())
        ranges.pop_back();
    else
        ranges.resize(1);
    select(together(ranges));
}

void EditorView::moveColumn(qint64 lines, qint64 cells) {
    startColumn();
    const Selection &s = m_document->selection;
    setSelection(columnSelection(s.anchorLine, s.anchorCell, s.caretLine + lines, s.caretCell + cells));
    reveal();
}

void EditorView::moveEach(bool extend, const std::function<qint64(const Range &)> &to) {
    m_wantedX.clear();
    std::vector<Range> ranges = all();
    for (Range &range : ranges) {
        range.caret = to(range);
        if (!extend)
            range.anchor = range.caret;
    }
    setSelection(together(ranges));
    reveal();
}

void EditorView::moveLine(qint64 by, bool extend) {
    const std::vector<Range> ranges = all();
    std::vector<double> wanted = std::exchange(m_wantedX, {});
    const bool known = wanted.size() == ranges.size();
    size_t i = 0;
    if (!known)
        wanted.clear();
    moveEach(extend, [&](const Range &range) {
        const Spot spot = spotOf(range.caret);
        if (!known)
            wanted.push_back(spot.x);
        const qint64 to = spot.row + by;
        const double x = wanted[i++];
        return to < 0 ? 0 : to >= rowCount() ? text().size() : posAt(Spot{to, x});
    });
    if (all().size() == wanted.size())
        m_wantedX = wanted;
}

void EditorView::selectAll() {
    if (m_document)
        setSelection(Selection::range(0, text().size()));
}

void EditorView::goToLine(qint64 number) {
    if (!m_document)
        return;
    select(Selection::at(text().lineStart(std::clamp<qint64>(number, 1, text().lineCount()) - 1)), true);
}

// --- Editing ---

void EditorView::apply(const std::vector<Edit> &edits, const Selection &after, bool typed) {
    if (!m_document || !m_document->editable())
        return;
    const bool merge = typed && m_typing;
    m_wasColumn = m_wasColumn && m_typing;
    m_wantedX.clear();
    m_document->apply(edits, after, merge);
    m_typing = typed;
    emit caretMoved();
    wakeCaret();
    reveal();
}

void EditorView::insert(const QByteArray &bytes, bool typed) {
    if (!m_document || !m_document->editable())
        return;
    const Selection s = m_document->selection;
    if (s.column) {
        replaceColumn(bytes);
        return;
    }
    // Replacing a selection begins an undo step; the typing after joins it.
    if (hasSelection())
        m_typing = false;
    std::vector<Edit> edits;
    for (const Range &range : all())
        edits.push_back({range.from(), range.to() - range.from(), bytes});
    applyEach(std::move(edits), typed);
}

void EditorView::applyEach(std::vector<Edit> edits, bool typed, bool select) {
    std::vector<size_t> order(edits.size());
    std::iota(order.begin(), order.end(), size_t(0));
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return std::pair(edits[a].pos, edits[a].removed) < std::pair(edits[b].pos, edits[b].removed);
    });
    std::vector<Range> after(edits.size());
    std::vector<Edit> sorted;
    qint64 shift = 0, end = 0;
    for (const size_t i : order) {
        Edit &edit = edits[i];
        // Two carets can delete the same word.
        const qint64 to = std::max(end, edit.pos + edit.removed);
        edit.pos = std::max(end, edit.pos);
        edit.removed = to - edit.pos;
        end = to;
        const qint64 now = edit.pos + shift;
        after[i] = {select ? now : now + edit.inserted.size(), now + edit.inserted.size()};
        shift += edit.inserted.size() - edit.removed;
        if (edit.removed > 0 || !edit.inserted.isEmpty())
            sorted.push_back(std::move(edit));
    }
    if (!sorted.empty())
        apply(sorted, together(after), typed);
}

// A piece for each selection from the top, and round again when there are
// more selections than pieces.
void EditorView::insertEach(const QList<QByteArray> &pieces, bool select) {
    const std::vector<Range> ranges = all();
    std::vector<Edit> edits(ranges.size());
    qsizetype next = 0;
    for (const size_t i : inOrder(ranges))
        edits[i] = {ranges[i].from(), ranges[i].to() - ranges[i].from(), pieces[next++ % pieces.size()]};
    m_typing = false;
    applyEach(std::move(edits), false, select);
}

// Puts the same text in every row of the column, and leaves the caret as
// tall as the column was, after it.
void EditorView::replaceColumn(const QByteArray &with) {
    const Rows r = rows();
    std::vector<Edit> edits;
    edits.reserve(size_t(r.bottom - r.top + 1));
    bool even = true;
    for (qint64 number = r.top; number <= r.bottom; ++number) {
        const Edge from = edgeAt(number, r.left), to = edgeAt(number, r.right);
        even = even && from.cell == r.left;
        const QByteArray bytes = with.isEmpty() ? with : QByteArray(from.missing, ' ') + with;
        if (to.pos > from.pos || !bytes.isEmpty())
            edits.push_back({from.pos, to.pos - from.pos, bytes});
    }
    const qint64 cell = r.left + (with.isEmpty() ? 0 : cellsFrom(r.left, with));
    Selection after = m_document->selection;
    after.anchorCell = after.caretCell = cell;
    const bool typed = r.left == r.right;
    // In a row where the edge is in a tab or a wide character, the text goes
    // beside it. No one cell is after it in every row then, but carets are.
    if (!even && !with.isEmpty() && qint64(edits.size()) <= MostCarets) {
        applyEach(std::move(edits), typed);
        m_typing = m_wasColumn = true;
        return;
    }
    if (edits.empty()) {
        setSelection(columnSelection(after.anchorLine, cell, after.caretLine, cell));
        return;
    }
    apply(edits, after, typed);
    m_typing = true;
    // The stream positions follow from the new text.
    m_document->selection = columnSelection(after.anchorLine, cell, after.caretLine, cell);
}

// Puts one row of text in each row of the column. More rows than the column
// has go on below it, past the end of the text if need be; fewer leave the
// rest empty.
void EditorView::replaceRows(const QList<QByteArray> &with, bool select) {
    const Selection s = m_document->selection;
    Rows r = s.column ? rows() : Rows{0, 0, 0, 0};
    m_typing = false;
    if (!s.column) {
        r.top = r.bottom = text().lineOf(s.from());
        r.left = r.right = cellOf(line(r.top), s.from());
        if (s.from() != s.to()) {
            m_document->apply({{s.from(), s.to() - s.from(), {}}}, Selection::at(s.from()));
            m_typing = true; // one undo step with what follows
        }
    }
    std::vector<qint64> widths;
    qint64 widest = 0;
    for (const QByteArray &row : with) {
        widths.push_back(cellsFrom(r.left, row));
        widest = std::max(widest, widths.back());
    }
    const qint64 count = std::max<qint64>(with.size(), r.bottom - r.top + 1);
    const qint64 lineCount = text().lineCount();
    std::vector<Edit> edits;
    std::vector<Range> ends; // carets after each row
    qint64 shift = 0;
    bool even = true;
    QByteArray beyond;
    for (qint64 i = 0; i < count; ++i) {
        const qint64 number = r.top + i;
        const QByteArray row = i < with.size() ? with[i] : QByteArray();
        if (number >= lineCount) {
            beyond += m_document->newline() + QByteArray(r.left, ' ') + row;
            const qint64 end = text().size() + shift + beyond.size();
            ends.push_back({end, end});
            continue;
        }
        const Edge from = edgeAt(number, r.left);
        const qint64 to = number <= r.bottom ? edgeAt(number, r.right).pos : from.pos;
        QByteArray bytes = row.isEmpty() ? row : QByteArray(from.missing, ' ') + row;
        // Text to the right stays lined up.
        if (to < text().lineEnd(number))
            bytes += QByteArray(widest - (i < with.size() ? widths[size_t(i)] : 0), ' ');
        even = even && from.cell == r.left;
        const qint64 end = from.pos + shift + bytes.size();
        ends.push_back({end, end});
        shift += bytes.size() - (to - from.pos);
        if (to > from.pos || !bytes.isEmpty())
            edits.push_back({from.pos, to - from.pos, bytes});
    }
    if (!beyond.isEmpty())
        edits.push_back({text().size(), 0, beyond});
    if (edits.empty())
        return;
    // One row is ordinary text, and no one cell is after them all where the
    // edge is in a tab or a wide character.
    if (!select && (count == 1 || (!even && count <= MostCarets))) {
        apply(edits, together(ends), true);
        m_typing = false;
        return;
    }
    const qint64 left = select ? r.left : r.left + widest;
    Selection after;
    after.column = true;
    after.anchorLine = r.top;
    after.anchorCell = left;
    after.caretLine = r.top + count - 1;
    after.caretCell = r.left + widest;
    apply(edits, after, true);
    m_typing = false;
    m_document->selection = columnSelection(r.top, left, r.top + count - 1, r.left + widest);
    emit caretMoved();
    reveal();
}

void EditorView::replaceSelectionOrAll(const QByteArray &with) {
    if (!m_document)
        return;
    const Selection s = m_document->selection;
    if (multiple()) {
        // Each gets as many lines as it had, so a selection of several lines
        // stays one, and none where there are no more.
        const std::vector<Range> ranges = selectedRanges();
        std::vector<qsizetype> had;
        std::vector<bool> ended; // with the end of a line, which it keeps
        for (const Range &range : ranges) {
            ended.push_back(!range.empty() && text().at(range.to() - 1) == '\n');
            had.push_back(text().lineOf(range.to()) - text().lineOf(range.from()) + (ended.back() ? 0 : 1));
        }
        const qsizetype lines = std::accumulate(had.begin(), had.end(), qsizetype(0));
        QList<QByteArray> parts = with.split('\n');
        // The newline that tools end with, or nothing at all.
        if (parts.last().isEmpty())
            parts.removeLast();
        // More lines than there were: nothing of a text is dropped, but of a
        // list for pieces of lines what is left over is. So many for each line
        // go where that line was.
        const bool whole = std::find(ended.begin(), ended.end(), true) != ended.end();
        if (parts.size() > lines && (whole || lines > qsizetype(ranges.size()))) {
            if (parts.size() % lines == 0)
                for (qsizetype &count : had)
                    count *= parts.size() / lines;
            else
                had.back() += parts.size() - lines;
        }
        // Tools that know nothing of \r\n, or not in every line, end their
        // lines like this text.
        const QByteArray newline = m_document->newline();
        if (m_document->crlf())
            for (QByteArray &part : parts)
                if (part.endsWith('\r'))
                    part.chop(1);
        QList<QByteArray> pieces;
        qsizetype next = 0;
        for (size_t i = 0; i < had.size(); ++i) {
            const qsizetype count = had[i];
            QByteArray piece = parts.mid(next, count).join(newline);
            if (!m_document->crlf() && !ended[i] && piece.endsWith('\r')) // of the \r\n that the tool ended with
                piece.chop(1);
            if (ended[i] && next < parts.size())
                piece += newline;
            pieces << piece;
            next += count;
        }
        insertEach(pieces, true);
        return;
    }
    if (s.column && hasSelection()) {
        QList<QByteArray> parts = with.split('\n');
        if (parts.size() > 1 && parts.last().isEmpty())
            parts.removeLast();
        for (QByteArray &part : parts)
            if (part.endsWith('\r'))
                part.chop(1);
        replaceRows(parts);
        return;
    }
    if (hasSelection()) {
        QByteArray bytes = with;
        // Tools end their output with a newline whether or not the text they
        // were given had one; in the middle of a line that would split it.
        const bool ended = s.to() > 0 && text().at(s.to() - 1) == '\n';
        if (!ended && bytes.endsWith('\n'))
            bytes.chop(bytes.endsWith("\r\n") ? 2 : 1);
        apply({{s.from(), s.to() - s.from(), bytes}}, Selection::range(s.from(), s.from() + bytes.size()));
        return;
    }
    const double x = scrollX(), y = scrollY();
    const qint64 number = text().lineOf(s.caret);
    Text next;
    next.replace(0, 0, with);
    const qint64 caret = next.characterStart(std::min(next.lineStart(number) + s.caret - text().lineStart(number), next.lineEnd(number)));
    apply({{0, text().size(), with}}, Selection::at(caret));
    scrollTo(x, y);
}

void EditorView::erase(bool forward, bool word) {
    if (!m_document->editable())
        return;
    const Selection s = m_document->selection;
    if (s.column && s.anchorCell != s.caretCell) {
        replaceColumn({});
        return;
    }
    if (s.column) {
        const Rows r = rows();
        if (!forward && r.left == 0)
            return;
        std::vector<Edit> edits;
        // Going back the caret lands where the character was: a tab or a wide
        // one is more than a cell. Where the rows differ, the nearest wins.
        qint64 cell = forward ? r.left : -1;
        bool even = true;
        std::vector<Edit> each; // for carets, when text follows where the rows differ
        qint64 common = -1;
        for (qint64 number = r.top; number <= r.bottom; ++number) {
            const Edge here = edgeAt(number, r.left);
            const qint64 end = text().lineEnd(number), start = text().lineStart(number);
            if (here.missing > 0)
                continue;
            qint64 after = here.cell;
            if (forward ? here.pos >= end : here.pos <= start) {
                each.push_back({here.pos, 0, {}});
            } else {
                const qint64 other = forward ? nextPos(here.pos) : previousPos(here.pos);
                edits.push_back({std::min(here.pos, other), std::abs(other - here.pos), {}});
                each.push_back(edits.back());
                if (!forward) {
                    after = cellOf(line(number), other);
                    cell = std::max(cell, after);
                }
            }
            if (here.pos < end) {
                even = even && (common < 0 || after == common);
                common = after;
            }
        }
        if (!edits.empty() && (!even || (common >= 0 && common < cell)) && qint64(each.size()) <= MostCarets) {
            applyEach(std::move(each), true);
            m_wasColumn = true;
            return;
        }
        if (cell < 0) // past the end of every row
            cell = r.left - 1;
        if (!edits.empty()) {
            Selection after = s;
            after.anchorCell = after.caretCell = cell;
            apply(edits, after, true);
        }
        m_document->selection = columnSelection(s.anchorLine, cell, s.caretLine, cell);
        emit caretMoved();
        update();
        return;
    }
    std::vector<Edit> edits;
    bool typed = true;
    for (const Range &range : all()) {
        const qint64 caret = range.caret;
        if (!range.empty()) {
            edits.push_back({range.from(), range.to() - range.from(), {}});
            typed = false;
            continue;
        }
        qint64 other = forward ? (word ? nextWord(caret) : nextPos(caret)) : (word ? previousWord(caret) : previousPos(caret));
        if (!forward && !word && m_document->softTabs) {
            // In the indentation, a step back is a tab's worth of spaces.
            const qint64 start = text().lineStart(text().lineOf(caret));
            const qint64 before = caret - start;
            if (before > 0 && before < LongLine && text().read(start, before).count(' ') == before)
                other = caret - ((before - 1) % m_document->tabSize + 1);
        }
        if (m_typing && m_wasColumn) {
            const qint64 number = text().lineOf(caret);
            other = std::clamp(other, text().lineStart(number), text().lineEnd(number));
        }
        edits.push_back({std::min(other, caret), std::abs(other - caret), {}});
    }
    applyEach(std::move(edits), typed);
}

void EditorView::newLine() {
    if (!m_document->editable())
        return;
    splitColumn(); // a new line in every row leaves no column
    std::vector<Edit> edits;
    for (const Range &range : all()) {
        const qint64 start = text().lineStart(text().lineOf(range.from()));
        const QByteArray before = text().read(start, std::min<qint64>(range.from() - start, LongLine));
        qsizetype indent = 0;
        while (indent < before.size() && (before[indent] == ' ' || before[indent] == '\t'))
            ++indent;
        edits.push_back({range.from(), range.to() - range.from(), m_document->newline() + before.left(indent)});
    }
    m_typing = false;
    applyEach(std::move(edits), true);
}

void EditorView::lineRange(const Range &range, qint64 *first, qint64 *last) const {
    *first = text().lineOf(range.from());
    *last = text().lineOf(range.to());
    // A selection that ends where a line begins doesn't include that line.
    if (*last > *first && range.to() == text().lineStart(*last))
        --*last;
}

std::vector<qint64> EditorView::selectedLineNumbers() const {
    std::vector<qint64> numbers;
    for (const Range &range : selectedRanges()) {
        qint64 first, last;
        lineRange(range, &first, &last);
        for (qint64 number = numbers.empty() ? first : std::max(first, numbers.back() + 1); number <= last; ++number)
            numbers.push_back(number);
    }
    return numbers;
}

void EditorView::applyToLines(const std::vector<Edit> &edits) {
    if (edits.empty())
        return;
    const Shifts shifts(edits);
    const Selection s = m_document->selection;
    if (s.column) {
        // The same characters, wherever their cells are now.
        const Range corners = shifts.moved(Range{s.anchor, s.caret});
        apply(edits, Selection::range(corners.anchor, corners.caret));
        startColumn();
        return;
    }
    std::vector<Range> ranges = all();
    for (Range &range : ranges)
        range = shifts.moved(range);
    apply(edits, together(ranges));
}

// Takes the comment marks off when every line has them, and otherwise puts
// them on, lined up at the least indented line. Empty lines don't count.
void EditorView::toggleComment() {
    if (!m_document || !m_document->editable())
        return;
    const Language *language = Languages::instance().find(m_document->language());
    const CommentMarks marks = commentMarks(language ? language->scope : QString());
    // Between two marks, one that closes gets a backslash, so that it doesn't.
    static const auto escaped = [](const QByteArray &bytes, const QByteArray &close, bool put) {
        const QByteArray head = close.chopped(1);
        QByteArray out;
        qsizetype at = 0;
        for (qsizetype found; (found = bytes.indexOf(head, at)) >= 0;) {
            qsizetype end = found + head.size();
            while (end < bytes.size() && bytes[end] == '\\')
                ++end;
            const qsizetype slashes = end - found - head.size();
            if (end >= bytes.size() || bytes[end] != close.back() || (!put && slashes == 0)) {
                out += bytes.sliced(at, found + 1 - at);
                at = found + 1;
                continue;
            }
            out += bytes.sliced(at, found - at) + head + QByteArray(slashes + (put ? 1 : -1), '\\') + close.back();
            at = end + 1;
        }
        return out + bytes.sliced(at);
    };
    struct Found {
        qint64 start;
        QByteArray bytes; // from the indentation on, without spaces at the end
        qsizetype indent;
    };
    std::vector<Found> lines;
    qsizetype least = LongLine;
    bool commented = true;
    for (const qint64 number : selectedLineNumbers()) {
        const qint64 start = text().lineStart(number), end = text().lineEnd(number);
        if (end - start > MostWrapped)
            return;
        const QByteArray bytes = text().read(start, end - start);
        qsizetype indent = 0, last = bytes.size();
        while (indent < bytes.size() && (bytes[indent] == ' ' || bytes[indent] == '\t'))
            ++indent;
        while (last > indent && (bytes[last - 1] == ' ' || bytes[last - 1] == '\t'))
            --last;
        if (indent == last)
            continue;
        lines.push_back({start, bytes.sliced(indent, last - indent), indent});
        least = std::min(least, indent);
        const QByteArray &body = lines.back().bytes;
        // The first mark that closes has to be the last, or it is two comments.
        commented = commented && body.startsWith(marks.open)
                    && (marks.close.isEmpty() || body.indexOf(marks.close, marks.open.size()) == body.size() - marks.close.size());
    }
    std::vector<Edit> edits;
    for (const Found &line : lines) {
        const qint64 body = line.start + line.indent, size = line.bytes.size(), open = marks.open.size(), close = marks.close.size();
        if (commented) {
            const qint64 space = size > open && line.bytes[open] == ' ' ? 1 : 0;
            edits.push_back({body, open + space, {}});
            if (close > 0) {
                const qint64 before = size - close > open + space && line.bytes[size - close - 1] == ' ' ? 1 : 0;
                const QByteArray inside = line.bytes.sliced(open + space, size - close - before - open - space);
                if (const QByteArray plain = escaped(inside, marks.close, false); plain != inside)
                    edits.push_back({body + open + space, inside.size(), plain});
                edits.push_back({body + size - close - before, close + before, {}});
            }
        } else {
            edits.push_back({line.start + least, 0, marks.open + ' '});
            if (close > 0) {
                if (const QByteArray safe = escaped(line.bytes, marks.close, true); safe != line.bytes)
                    edits.push_back({body, size, safe});
                edits.push_back({body + size, 0, ' ' + marks.close});
            }
        }
    }
    m_typing = false;
    applyToLines(edits);
}

void EditorView::tab(bool back) {
    if (!m_document->editable())
        return;
    const Selection s = m_document->selection;
    const QByteArray unit = m_document->softTabs ? QByteArray(m_document->tabSize, ' ') : QByteArray("\t");
    const std::vector<Range> ranges = all();
    // One with the end of its line is of whole lines, and is indented. The last
    // line may have no end to select, unless it is one of several places.
    const bool within = std::all_of(ranges.begin(), ranges.end(), [&](const Range &range) {
        const qint64 number = text().lineOf(range.from());
        return number == text().lineOf(range.to())
               && (ranges.size() > 1 || range.empty() || range.from() != text().lineStart(number) || range.to() != text().size());
    });
    if (!back && s.column) {
        insert(m_document->softTabs ? QByteArray(m_document->tabSize - rows().left % m_document->tabSize, ' ') : unit, true);
        return;
    }
    if (!back && within) {
        if (hasSelection())
            m_typing = false;
        std::vector<Edit> edits(ranges.size());
        qint64 number = -1, moved = 0; // what the tabs before this one on the line have done
        for (const size_t i : inOrder(ranges)) {
            const qint64 from = ranges[i].from(), to = ranges[i].to();
            QByteArray bytes = unit;
            if (m_document->softTabs) {
                if (const qint64 here = text().lineOf(from); here != number) {
                    number = here;
                    moved = 0;
                }
                const Line at = line(number);
                const qint64 cell = cellOf(at, from) + moved;
                bytes = QByteArray(m_document->tabSize - cell % m_document->tabSize, ' ');
                moved += bytes.size() - (cellOf(at, to) - cellOf(at, from));
            }
            edits[i] = {from, to - from, bytes};
        }
        applyEach(std::move(edits), true);
        return;
    }
    std::vector<Edit> edits;
    for (const qint64 number : selectedLineNumbers()) {
        const qint64 start = text().lineStart(number), end = text().lineEnd(number);
        Edit edit{start, 0, {}};
        if (!back) {
            if (start == end)
                continue; // no trailing spaces on empty lines
            edit.inserted = unit;
        } else {
            const QByteArray head = text().read(start, std::min<qint64>(end - start, m_document->tabSize));
            if (head.startsWith('\t'))
                edit.removed = 1;
            else
                while (edit.removed < head.size() && head[edit.removed] == ' ')
                    ++edit.removed;
            if (edit.removed == 0)
                continue;
        }
        edits.push_back(edit);
    }
    applyToLines(edits);
}

void EditorView::duplicate() {
    if (!m_document || !m_document->editable())
        return;
    if (m_document->selection.column)
        return;
    const std::vector<Range> ranges = all();
    struct Copy {
        Edit edit;
        bool line;
        std::vector<size_t> of; // the selections it is made for
    };
    std::vector<Copy> copies;
    qint64 number = -1;
    size_t lineCopy = 0;
    for (const size_t i : inOrder(ranges)) {
        const Range &range = ranges[i];
        if (!range.empty()) {
            copies.push_back({{range.to(), 0, text().read(range.from(), range.to() - range.from())}, false, {i}});
            continue;
        }
        const qint64 here = text().lineOf(range.caret), start = text().lineStart(here), end = text().lineEnd(here);
        if (here != number) { // one copy of a line, however many carets are on it
            number = here;
            lineCopy = copies.size();
            copies.push_back({{end, 0, m_document->newline() + text().read(start, end - start)}, true, {}});
        }
        copies[lineCopy].of.push_back(i);
    }
    // A selection on the line of a caret is copied in front of the line's end.
    std::stable_sort(copies.begin(), copies.end(), [](const Copy &a, const Copy &b) {
        return std::pair(a.edit.pos, a.line) < std::pair(b.edit.pos, b.line);
    });
    std::vector<Range> after(ranges.size());
    std::vector<Edit> edits;
    qint64 shift = 0;
    for (Copy &copy : copies) {
        const qint64 size = copy.edit.inserted.size();
        for (const size_t i : copy.of)
            after[i] = copy.line ? Range{ranges[i].caret + shift + size, ranges[i].caret + shift + size}
                                 : Range{copy.edit.pos + shift, copy.edit.pos + shift + size};
        shift += size;
        edits.push_back(std::move(copy.edit));
    }
    apply(edits, together(after));
}

void EditorView::moveLines(int by) {
    if (!m_document || !m_document->editable() || m_document->selection.column || multiple())
        return;
    const Selection s = m_document->selection;
    qint64 first, last;
    lineRange({s.anchor, s.caret}, &first, &last);
    if (by < 0 ? first == 0 : last >= text().lineCount() - 1)
        return;
    // Swap the lines with the one beside them, keeping the line endings where
    // they are, since the last line may have none.
    const qint64 top = by < 0 ? first - 1 : first, bottom = by < 0 ? last : last + 1;
    const auto content = [&](qint64 a, qint64 b) { return text().read(text().lineStart(a), text().lineEnd(b) - text().lineStart(a)); };
    const QByteArray moved = content(first, last), other = by < 0 ? content(top, top) : content(bottom, bottom);
    const qint64 above = by < 0 ? top : last; // the last line before the seam
    const QByteArray newline = text().read(text().lineEnd(above), text().lineStart(above + 1) - text().lineEnd(above));
    const qint64 from = text().lineStart(top), length = text().lineEnd(bottom) - from;
    const qint64 now = by < 0 ? from : from + other.size() + newline.size(), shift = now - text().lineStart(first);
    // A selection with the end of its last line has it there too, if there is one.
    const qint64 ended = text().lineEnd(last);
    const qint64 ending = by < 0 ? newline.size() : bottom + 1 < text().lineCount() ? text().lineStart(bottom + 1) - text().lineEnd(bottom) : 0;
    const auto place = [&](qint64 pos) { return pos > ended ? now + moved.size() + ending : pos + shift; };
    apply({{from, length, by < 0 ? moved + newline + other : other + newline + moved}},
          Selection::range(place(s.anchor), place(s.caret)));
}

void EditorView::copy() {
    if (!hasSelection())
        return;
    auto *mime = toMime(selectedText());
    if (m_document->selection.column)
        mime->setData(ColumnMime, "1");
    if (multiple()) {
        QList<QByteArray> pieces;
        for (const Range &range : selectedRanges())
            pieces << text().read(range.from(), range.to() - range.from()).replace("\r\n", "\n");
        QByteArray data;
        QDataStream out(&data, QIODevice::WriteOnly);
        out << pieces;
        mime->setData(PiecesMime, data);
    }
    QGuiApplication::clipboard()->setMimeData(mime);
}

void EditorView::cut() {
    if (!hasSelection() || !m_document->editable())
        return;
    copy();
    if (columnMode())
        erase(false, false);
    else
        insert({});
}

void EditorView::paste() {
    const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
    if (!m_document || !m_document->editable() || !mime || !mime->hasText())
        return;
    QByteArray bytes = fromMime(mime);
    const bool rows = mime->hasFormat(ColumnMime);
    if ((rows && !multiple()) || (columnMode() && bytes.contains('\n'))) {
        if (bytes.endsWith('\n') && !rows)
            bytes.chop(1);
        replaceRows(bytes.split('\n'), false);
        return;
    }
    if (columnMode()) { // the same in every row
        m_typing = false;
        insert(bytes);
        m_typing = false;
        return;
    }
    // Several pieces go to as many selections. In one place they follow each
    // other, as in TextMate.
    QList<QByteArray> pieces;
    if (mime->hasFormat(PiecesMime)) {
        QDataStream in(mime->data(PiecesMime));
        in >> pieces;
    } else if (multiple() && bytes.contains('\n')) {
        pieces = bytes.split('\n');
        if (pieces.last().isEmpty() && !rows)
            pieces.removeLast();
    }
    if (pieces.isEmpty())
        pieces << bytes;
    if (!multiple())
        pieces = {pieces.join()};
    if (m_document->crlf())
        for (QByteArray &piece : pieces)
            piece.replace("\n", "\r\n");
    insertEach(pieces);
}

void EditorView::undo() {
    if (m_document)
        m_document->undo();
}

void EditorView::redo() {
    if (m_document)
        m_document->redo();
}

void EditorView::setMatches(std::shared_ptr<const std::vector<Match>> matches) {
    m_matches = std::move(matches);
    update();
}

// --- Keyboard ---

void EditorView::keyPressEvent(QKeyEvent *event) {
    if (!m_document)
        return event->ignore();
    m_shiftAlone = event->key() == Qt::Key_Shift && !event->isAutoRepeat() && !(event->modifiers() & ~Qt::ShiftModifier);
    if (!m_shiftAlone)
        m_shiftTapped = 0;
    if (event->key() == Qt::Key_Alt) {
        pointAs(true);
        return event->ignore();
    }
    const auto modifiers = event->modifiers() & ~(Qt::KeypadModifier | Qt::GroupSwitchModifier);
    const bool shift = modifiers & Qt::ShiftModifier, ctrl = modifiers & Qt::ControlModifier, alt = modifiers & Qt::AltModifier;
    const Selection s = m_document->selection;
    const qint64 page = std::max<qint64>(1, qint64(height() / m_metrics.height) - 1);
    event->accept();

    if (event->matches(QKeySequence::Undo))
        return undo();
    if (event->matches(QKeySequence::Redo) || (event->key() == Qt::Key_Y && modifiers == Qt::ControlModifier))
        return redo();
    if (event->matches(QKeySequence::Copy))
        return copy();
    if (event->matches(QKeySequence::Cut))
        return cut();
    if (event->matches(QKeySequence::Paste))
        return paste();
    if (event->matches(QKeySequence::SelectAll))
        return selectAll();

    // Alt+Shift grows a column from the keyboard; once there is one, Shift
    // alone keeps growing it.
    const bool column = shift && (alt || s.column) && !ctrl;
    if (!column && !alt && s.column
        && (event->key() == Qt::Key_Left || event->key() == Qt::Key_Right || event->key() == Qt::Key_Home || event->key() == Qt::Key_End))
        splitColumn();
    switch (event->key()) {
    case Qt::Key_Left:
        if (column)
            return moveColumn(0, -1);
        if (alt)
            break;
        return moveEach(shift, [&](const Range &r) {
            return ctrl ? previousWord(r.caret) : !shift && !r.empty() ? r.from() : previousPos(r.caret);
        });
    case Qt::Key_Right:
        if (column)
            return moveColumn(0, 1);
        if (alt)
            break;
        return moveEach(shift, [&](const Range &r) {
            return ctrl ? nextWord(r.caret) : !shift && !r.empty() ? r.to() : nextPos(r.caret);
        });
    case Qt::Key_Up:
    case Qt::Key_Down: {
        const int by = event->key() == Qt::Key_Up ? -1 : 1;
        if (column)
            return moveColumn(by, 0);
        if (alt)
            return moveLines(by);
        if (ctrl)
            return scrollTo(scrollX(), scrollY() + by * m_metrics.height);
        return moveLine(by, shift);
    }
    case Qt::Key_PageUp:
    case Qt::Key_PageDown: {
        if (ctrl)
            break;
        const qint64 by = event->key() == Qt::Key_PageUp ? -page : page;
        if (column)
            return moveColumn(by, 0);
        scrollTo(scrollX(), scrollY() + double(by) * m_metrics.height);
        return moveLine(by, shift);
    }
    case Qt::Key_Home:
        return moveEach(shift, [&](const Range &r) -> qint64 {
            if (ctrl)
                return 0;
            const Layout here = layout(text().lineOf(r.caret));
            if (const qint64 start = rowStart(here, rowWith(here, r.caret)); start > here.start && r.caret != start)
                return start;
            // First the start of the text, then the start of the line.
            const QByteArray head = text().read(here.start, std::min(here.end - here.start, LongLine));
            qsizetype indent = 0;
            while (indent < head.size() && (head[indent] == ' ' || head[indent] == '\t'))
                ++indent;
            return r.caret == here.start + indent ? here.start : here.start + indent;
        });
    case Qt::Key_End:
        return moveEach(shift, [&](const Range &r) {
            if (ctrl)
                return text().size();
            // First the end of the row, then the end of the line.
            const Layout here = layout(text().lineOf(r.caret));
            const qint64 sub = rowWith(here, r.caret);
            const qint64 end = sub + 1 < here.count ? previousPos(rowStart(here, sub + 1)) : here.end;
            return r.caret == end ? here.end : end;
        });
    case Qt::Key_Backspace:
        return erase(false, ctrl);
    case Qt::Key_Delete:
        return erase(true, ctrl);
    case Qt::Key_Return:
    case Qt::Key_Enter:
        if (ctrl)
            break;
        return newLine();
    case Qt::Key_Tab:
        if (ctrl || alt)
            break;
        return tab(false);
    case Qt::Key_Backtab:
        if (ctrl || alt)
            break;
        return tab(true);
    case Qt::Key_Menu: {
        const QRectF caret = inputMethodQuery(Qt::ImCursorRectangle).toRectF();
        emit menuRequested(std::clamp(caret.x(), 0.0, width()), std::clamp(caret.bottom(), 0.0, height()));
        return;
    }
    case Qt::Key_Escape:
        if (s.column || s.anchor != s.caret || multiple())
            return select(Selection::at(s.caret));
        break;
    default:
        break;
    }

    const QString typed = event->text();
    // Icons are private use, and an emoji's first half alone is nothing.
    const auto characters = typed.toUcs4();
    const auto category = characters.isEmpty() ? QChar::Other_Control : QChar::category(characters.first());
    if (!ctrl && !alt && category != QChar::Other_Control && category != QChar::Other_Surrogate)
        return insert(typed.toUtf8(), true);
    event->ignore();
}

bool EditorView::event(QEvent *event) {
    // A shortcut takes its key before it gets here; the Shift held for it is
    // not a tap.
    if (event->type() == QEvent::ShortcutOverride) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        m_shiftAlone = m_shiftAlone && key == Qt::Key_Shift;
        if (key != Qt::Key_Shift)
            m_shiftTapped = 0;
    }
    return QQuickItem::event(event);
}

void EditorView::keyReleaseEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_Shift && !event->isAutoRepeat() && m_shiftAlone) {
        m_shiftAlone = false;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - m_shiftTapped < QGuiApplication::styleHints()->mouseDoubleClickInterval()) {
            m_shiftTapped = 0;
            deselectLast();
        } else {
            m_shiftTapped = now;
        }
    }
    if (event->key() == Qt::Key_Alt && !event->isAutoRepeat())
        pointAs(false);
    event->ignore();
}

void EditorView::inputMethodEvent(QInputMethodEvent *event) {
    m_preedit = event->preeditString();
    if (!event->commitString().isEmpty())
        insert(event->commitString().toUtf8(), true);
    update();
    event->accept();
}

QVariant EditorView::inputMethodQuery(Qt::InputMethodQuery query) const {
    switch (query) {
    case Qt::ImEnabled:
        return m_document && m_document->editable();
    case Qt::ImHints:
        return int(Qt::ImhNoPredictiveText | Qt::ImhNoAutoUppercase | Qt::ImhMultiLine);
    case Qt::ImCursorRectangle: {
        if (!m_document)
            return QRectF();
        const auto [row, x] = caretSpot();
        return QRectF(m_gutter + Padding + x - scrollX(), Padding + double(row) * m_metrics.height - scrollY(), 1, m_metrics.height);
    }
    default:
        return QQuickItem::inputMethodQuery(query);
    }
}

// --- Mouse ---

void EditorView::mousePressEvent(QMouseEvent *event) {
    if (!m_document)
        return event->ignore();
    forceActiveFocus(Qt::MouseFocusReason);
    m_shiftAlone = false;
    m_shiftTapped = 0;
    m_mouse = event->position();
    m_pressedX = m_mouse.x();
    const Spot spot = spotAt(m_mouse);
    const auto [number, cellX] = cellAt(spot);
    const qint64 pos = posAt(spot);

    if (event->button() == Qt::RightButton) {
        // The menu acts on the selection when it was opened on it, and
        // otherwise on the place that was clicked.
        const Selection s = m_document->selection;
        const Rows r = s.column ? rows() : Rows{0, -1, 0, 0};
        const bool inside = s.column ? number >= r.top && number <= r.bottom && cellX >= double(r.left) && cellX <= double(r.right)
                                     : std::ranges::any_of(all(), [&](const Range &r) { return pos >= r.from() && pos <= r.to(); });
        if (!m_dragging && !(hasSelection() && inside) && m_mouse.x() >= m_gutter)
            select(Selection::at(pos));
        if (!m_dragging)
            emit menuRequested(m_mouse.x(), m_mouse.y());
        return;
    }
    if (event->button() == Qt::MiddleButton) {
        const QMimeData *mime = QGuiApplication::clipboard()->mimeData(QClipboard::Selection);
        QByteArray primary = mime && mime->hasText() ? fromMime(mime) : QByteArray();
        if (!primary.isEmpty() && m_document->editable()) {
            select(Selection::at(pos));
            if (m_document->crlf())
                primary.replace("\n", "\r\n");
            insert(primary);
        }
        return;
    }

    const bool triple = event->timestamp() - quint64(m_lastTriple) < quint64(QGuiApplication::styleHints()->mouseDoubleClickInterval())
                        && m_lastTriple > 0;
    m_lastTriple = 0;
    if (const Selection &s = m_document->selection;
        !triple && event->modifiers() == Qt::NoModifier && m_mouse.x() >= m_gutter && !s.column && s.others.empty()
        && pos >= s.from() && pos < s.to() && s.to() - s.from() <= 16 * 1024 * 1024) {
        m_mayDragText = true;
        m_dragOrigin = {pos, pos};
        m_dragFrom = m_mouse;
        return;
    }
    m_dragging = true;
    m_dragScroll.start();
    // Ctrl adds a selection to those there are, where TextMate has Command.
    const bool add = event->modifiers() & Qt::ControlModifier && !(event->modifiers() & Qt::AltModifier);
    m_dragOthers.clear();
    if (add) {
        splitColumn();
        m_dragOthers = all();
    }
    if (triple || m_mouse.x() < m_gutter) {
        m_dragUnit = Unit::Line;
        m_dragOrigin = {text().lineStart(number), text().lineStart(number + 1)};
        dragTo(m_dragOrigin);
        return;
    }
    m_dragUnit = Unit::Character;
    if (event->modifiers() & Qt::ShiftModifier) {
        const Selection s = m_document->selection;
        m_dragLine = s.column ? s.anchorLine : text().lineOf(s.anchor);
        m_dragCell = s.column ? s.anchorCell : cellOf(line(m_dragLine), s.anchor);
        m_dragOrigin = {s.anchor, s.anchor};
        m_dragOthers = s.others;
        mouseSelect(m_mouse, event->modifiers() & Qt::AltModifier);
        return;
    }
    m_dragLine = number;
    m_dragCell = std::max<qint64>(0, std::llround(cellX));
    m_dragOrigin = {pos, pos};
    m_wantedX.clear();
    if (add) {
        // On one that is there already, it takes that one away.
        const auto here = std::ranges::find_if(m_dragOthers, [&](const Range &r) { return pos >= r.from() && pos <= r.to(); });
        if (here != m_dragOthers.end()) {
            m_dragOthers.erase(here);
            m_dragging = false;
            m_dragScroll.stop();
            if (m_dragOthers.empty())
                m_dragOthers.push_back(m_dragOrigin);
            setSelection(together(m_dragOthers));
            return;
        }
        if (qint64(m_dragOthers.size()) >= MostCarets)
            m_dragOthers.clear();
    }
    if (event->modifiers() & Qt::AltModifier)
        setSelection(columnSelection(number, m_dragCell, number, m_dragCell));
    else
        dragTo(m_dragOrigin);
}

// The selection being made with the mouse, beside the ones it is added to. It
// takes the place of any it runs over, until it no longer does.
void EditorView::dragTo(const Range &range) {
    std::vector<Range> ranges;
    for (const Range &other : m_dragOthers)
        if (other.to() < range.from() || other.from() > range.to()
            || (!range.empty() && !other.empty() && (other.to() == range.from() || other.from() == range.to())))
            ranges.push_back(other);
    ranges.push_back(range);
    setSelection(together(ranges));
}

void EditorView::mouseSelect(const QPointF &at, bool column) {
    const Spot spot = spotAt(at);
    if (column && m_dragUnit == Unit::Character) {
        const auto [number, cell] = cellAt(spot);
        setSelection(columnSelection(m_dragLine, m_dragCell, number, std::llround(cell)));
        return;
    }
    const qint64 pos = posAt(spot);
    Range reach{pos, pos};
    if (m_dragUnit == Unit::Word)
        reach = wordAt(pos);
    else if (m_dragUnit == Unit::Line)
        reach = {text().lineStart(lineAt(spot.row)), text().lineStart(lineAt(spot.row) + 1)};
    // Whole words or lines stay whole on both ends.
    if (reach.from() < m_dragOrigin.from())
        dragTo({m_dragOrigin.to(), reach.from()});
    else
        dragTo({m_dragOrigin.from(), std::max(reach.to(), m_dragOrigin.to())});
}

void EditorView::mouseMoveEvent(QMouseEvent *event) {
    if (m_mayDragText && m_document
        && (event->position() - m_dragFrom).manhattanLength() >= QGuiApplication::styleHints()->startDragDistance())
        return dragText();
    if (!m_dragging || !m_document)
        return;
    m_mouse = event->position();
    pointAs(event->modifiers() & Qt::AltModifier);
    mouseSelect(m_mouse, event->modifiers() & Qt::AltModifier);
}

void EditorView::mouseReleaseEvent(QMouseEvent *event) {
    if (event->button() != Qt::LeftButton)
        return;
    m_dragging = false;
    m_dragScroll.stop();
    if (!m_document)
        return;
    if (std::exchange(m_mayDragText, false)) {
        m_wantedX.clear();
        return select(m_dragOrigin.caret <= text().size() ? Selection::at(m_dragOrigin.caret) : Selection::at(0));
    }
    const Selection s = m_document->selection;
    // Dragging a column no wider than a point over one row is just a click.
    if (s.column && s.anchorLine == s.caretLine && s.anchorCell == s.caretCell)
        setSelection(Selection::at(s.caret));
    auto *clipboard = QGuiApplication::clipboard();
    if (clipboard->supportsSelection() && hasSelection() && (s.column || selectedBytes() <= 1024 * 1024))
        clipboard->setMimeData(toMime(selectedText()), QClipboard::Selection);
}

void EditorView::mouseDoubleClickEvent(QMouseEvent *event) {
    if (!m_document || event->button() != Qt::LeftButton || event->position().x() < m_gutter)
        return;
    m_lastTriple = qint64(event->timestamp());
    m_dragUnit = Unit::Word;
    m_dragging = true;
    m_dragScroll.start(); // taking a caret away stopped it
    // The first click of the two has put a caret there, or taken one away.
    m_dragOthers.clear();
    if (event->modifiers() & Qt::ControlModifier && !columnMode())
        m_dragOthers = all();
    m_dragOrigin = wordAt(posAt(spotAt(event->position())));
    dragTo(m_dragOrigin);
}

void EditorView::mouseUngrabEvent() {
    m_dragging = m_mayDragText = false;
    m_dragScroll.stop();
}

// --- Drag and drop ---

void EditorView::dragText() {
    m_mayDragText = false;
    const Selection s = m_document->selection;
    m_draggedText = {s.from(), s.to()};
    m_droppedHere = false;
    const Text before = m_draggedFrom = text();
    const bool editable = m_document->editable();
    auto *drag = new QDrag(this);
    drag->setMimeData(toMime(selectedText()));
    ungrabMouse();
    QPointer<EditorView> self(this);
    QPointer<Document> document(m_document);
    const Qt::DropAction done = drag->exec(editable ? Qt::CopyAction | Qt::MoveAction : Qt::CopyAction,
                                           editable ? Qt::MoveAction : Qt::CopyAction);
    if (!self)
        return;
    m_draggedFrom = {};
    m_dropAt = -1;
    update();
    // Another window that took the text leaves it to this one to remove it.
    if (done == Qt::MoveAction && !m_droppedHere && document && document == m_document && document->editable()
        && text().sameVersion(before))
        apply({{m_draggedText.from(), m_draggedText.to() - m_draggedText.from(), {}}}, Selection::at(m_draggedText.from()));
}

void EditorView::carry(const Range &range, qint64 to, bool copy) {
    const qint64 from = range.from(), size = range.to() - from;
    if (!m_document || !m_document->editable() || (!copy && to >= from && to <= range.to()))
        return;
    const QByteArray bytes = text().read(from, size);
    if (copy)
        apply({{to, 0, bytes}}, Selection::range(to, to + size));
    else if (to < from)
        apply({{to, 0, bytes}, {from, size, {}}}, Selection::range(to, to + size));
    else
        apply({{from, size, {}}, {to, 0, bytes}}, Selection::range(to - size, to));
}

static QList<QUrl> filesIn(const QMimeData *mime) {
    QList<QUrl> files = mime->urls();
    files.removeIf([](const QUrl &url) { return !url.isLocalFile(); });
    return files;
}

void EditorView::dragEnterEvent(QDragEnterEvent *event) { dragMoveEvent(event); }

void EditorView::dragMoveEvent(QDragMoveEvent *event) {
    m_dropAt = -1;
    update();
    if (!filesIn(event->mimeData()).isEmpty())
        return event->acceptProposedAction();
    if (!m_document || !m_document->editable() || !event->mimeData()->hasText())
        return event->ignore();
    // Near an edge the text goes on.
    const double y = event->position().y(), line = m_metrics.height;
    if (y < line || y > height() - line)
        scrollTo(scrollX(), scrollY() + (y < line ? -line : line));
    m_dropAt = posAt(spotAt(event->position()));
    if (event->source() == this) {
        event->setDropAction(event->modifiers() & Qt::ControlModifier ? Qt::CopyAction : Qt::MoveAction);
        event->accept();
    } else {
        event->acceptProposedAction();
    }
}

void EditorView::dragLeaveEvent(QDragLeaveEvent *) {
    m_dropAt = -1;
    update();
}

void EditorView::dropEvent(QDropEvent *event) {
    m_dropAt = -1;
    update();
    if (const QList<QUrl> files = filesIn(event->mimeData()); !files.isEmpty()) {
        event->acceptProposedAction();
        emit urlsDropped(files);
        return;
    }
    if (!m_document || !m_document->editable() || !event->mimeData()->hasText())
        return event->ignore();
    const qint64 pos = posAt(spotAt(event->position()));
    forceActiveFocus(Qt::MouseFocusReason);
    // The text can have changed under the drag, or another tab be shown: then
    // it is put in as from anywhere else, and stays where it was.
    const bool here = event->source() == this;
    if (here && text().sameVersion(m_draggedFrom)) {
        const bool copy = event->modifiers() & Qt::ControlModifier;
        m_droppedHere = true;
        event->setDropAction(copy ? Qt::CopyAction : Qt::MoveAction);
        event->accept();
        return carry(m_draggedText, pos, copy);
    }
    QByteArray bytes = fromMime(event->mimeData());
    if (m_document->crlf())
        bytes.replace("\n", "\r\n");
    if (here) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
    } else {
        event->acceptProposedAction();
    }
    apply({{pos, 0, bytes}}, Selection::range(pos, pos + bytes.size()));
}

// Touchpads say how far to go, and that a scroll begins and ends. So do
// TrackPoints, but without the beginning and end. For a wheel some compositors
// send pixels too, but fewer than anyone wants. Nothing tells it from the
// TrackPoint but that Qt makes 12 of each pixel where a notch of 120 is about
// 15; rounding hides that in one small step, but not in several.
bool EditorView::byNotches(const QWheelEvent *event) {
    const QPoint pixels = event->pixelDelta(), angle = event->angleDelta();
    if (event->phase() != Qt::NoScrollPhase)
        return pixels.isNull();
    if (event->timestamp() - m_turnedAt > 1000)
        m_turnedAngle = m_turnedPixels = 0;
    m_turnedAt = event->timestamp();
    if (pixels.isNull())
        return m_turnedPixels == 0 || angle.manhattanLength() >= 120;
    m_turnedAngle += angle.manhattanLength();
    m_turnedPixels += pixels.manhattanLength();
    return m_turnedAngle > 0 && m_turnedAngle < 10 * m_turnedPixels;
}

void EditorView::wheelEvent(QWheelEvent *event) {
    m_shiftAlone = false;
    m_shiftTapped = 0;
    if (event->modifiers() & Qt::ControlModifier) {
        m_wheel += event->angleDelta().y();
        while (std::abs(m_wheel) >= 120) {
            emit zoomed(m_wheel > 0 ? 1 : -1);
            m_wheel -= m_wheel > 0 ? 120 : -120;
        }
        return event->accept();
    }
    QPointF by = event->pixelDelta();
    if (byNotches(event))
        by = QPointF(event->angleDelta()) / 120 * 3 * m_metrics.height;
    if (event->modifiers() & Qt::ShiftModifier && by.x() == 0)
        by = {by.y(), 0};
    scrollTo(scrollX() - by.x(), scrollY() - by.y());
    event->accept();
}

void EditorView::hoverMoveEvent(QHoverEvent *event) {
    m_overGutter = event->position().x() < m_gutter;
    pointAs(event->modifiers() & Qt::AltModifier);
}

// As in TextMate, a crosshair says that dragging now selects a column, for as
// long as Alt is held.
void EditorView::pointAs(bool column) {
    setCursor(m_overGutter ? Qt::ArrowCursor : column ? Qt::CrossCursor : Qt::IBeamCursor);
}

void EditorView::focusInEvent(QFocusEvent *event) {
    wakeCaret();
    QQuickItem::focusInEvent(event);
}

void EditorView::focusOutEvent(QFocusEvent *event) {
    m_shiftAlone = false;
    pointAs(false); // the release of an Alt+Tab goes to another window
    m_blink.stop();
    update();
    QQuickItem::focusOutEvent(event);
}

void EditorView::wakeCaret() {
    m_caretShown = true;
    m_blinks = 0;
    const int time = QGuiApplication::styleHints()->cursorFlashTime();
    if (hasActiveFocus() && time > 0)
        m_blink.start(time / 2);
}

// --- Drawing ---

void EditorView::geometryChange(const QRectF &now, const QRectF &before) {
    QQuickItem::geometryChange(now, before);
    if (m_document) {
        rewrap();
        keepScroll();
        emit scrolled();
        update();
    }
}

void EditorView::itemChange(ItemChange change, const ItemChangeData &data) {
    QQuickItem::itemChange(change, data);
    if (change == ItemDevicePixelRatioHasChanged || change == ItemSceneChange) {
        m_metricsStale = true;
        updateMetrics();
    }
}

double EditorView::originSnap(double origin) const { return m_metrics.snap(origin) - origin; }

QSGNode *EditorView::updatePaintNode(QSGNode *old, UpdatePaintNodeData *) {
    auto *root = static_cast<EditorNode *>(old);
    if (!m_document || width() <= 0 || height() <= 0) {
        delete root;
        return nullptr;
    }
    if (!root)
        root = new EditorNode;
    if (root->epoch != m_epoch) {
        clear(root->lines);
        clear(root->numbers);
        root->drawn.clear();
        root->epoch = m_epoch;
    }
    clear(root->under);
    clear(root->over);

    const double cell = m_metrics.cell, height = m_metrics.height;
    // Everything lands on whole device pixels, wherever the item is.
    const QPointF origin = mapToScene({0, 0});
    const double left = m_gutter + Padding - scrollX() + originSnap(origin.x());
    const double top = Padding - scrollY() + originSnap(origin.y());
    const auto fill = [&](QSGNode *parent, double x, double y, double w, double h, const QColor &color) {
        const double end = std::min(x + w, width() + 10);
        x = std::max(x, -10.0);
        w = end - x;
        if (w <= 0 || h <= 0 || color.alpha() == 0 || !color.isValid())
            return;
        auto *node = window()->createRectangleNode();
        node->setRect(m_metrics.snap(x), y, std::max(m_metrics.snap(w), m_metrics.pixel), h);
        node->setColor(color);
        parent->appendChildNode(node);
    };

    QMultiHash<QByteArray, QSGTransformNode *> kept;
    const auto place = [&](QSGNode *parent, const QByteArray &key, const std::shared_ptr<ShapedLine> &shaped,
                           const QColor &color, double x, double y) {
        QSGTransformNode *node = root->drawn.take(key);
        if (!node) {
            node = new QSGTransformNode;
            for (const auto &run : shaped->runs()) {
                auto *drawn = window()->createTextNode();
                // Glyphs drawn by the font engine for this exact size and
                // screen, not scaled from an outline texture.
                drawn->setRenderType(QSGTextNode::NativeRendering);
                drawn->setColor(color);
                drawn->addTextLayout({run.x, 0}, run.layout.get());
                node->appendChildNode(drawn);
            }
            parent->appendChildNode(node);
        }
        QMatrix4x4 matrix;
        matrix.translate(float(m_metrics.snap(x)), float(m_metrics.snap(y)));
        if (node->matrix() != matrix)
            node->setMatrix(matrix);
        kept.insert(key, node);
    };

    const Selection &s = m_document->selection;
    const qint64 count = text().lineCount();
    const qint64 firstRow = std::clamp<qint64>(qint64((scrollY() - Padding) / height), 0, rowCount() - 1);
    const qint64 lastRow = std::clamp<qint64>(qint64((scrollY() + this->height()) / height) + 1, 0, rowCount() - 1);
    const qint64 first = lineAt(firstRow), last = lineAt(lastRow);
    const qint64 caretAt = s.column ? s.caretLine : text().lineOf(s.caret);
    const Rows r = s.column ? rows() : Rows{0, -1, 0, 0};
    const double seen = width() - m_gutter;
    const double widest = m_widest;

    // Only what can be seen of the selections and the scope.
    const qint64 seenFrom = text().lineStart(first), seenTo = text().lineEnd(last);
    std::vector<Range> selections, scope;
    if (!s.column)
        for (const Range &range : all())
            if (range.to() >= seenFrom && range.from() <= seenTo)
                selections.push_back(range);
    for (const Range &range : m_scope)
        if (range.to() >= seenFrom && range.from() <= seenTo)
            scope.push_back(range);

    // The first match that ends after the start of what is visible.
    size_t match = 0;
    if (m_matches)
        match = size_t(std::partition_point(m_matches->begin(), m_matches->end(),
                                            [&](const Match &m) { return m.pos + m.length < seenFrom; })
                       - m_matches->begin());

    Layout lay = layout(first);
    for (qint64 at = firstRow; at <= lastRow; ++at) {
        if (at - this->firstRow(lay.number) >= lay.count)
            lay = layout(lay.number + 1);
        const qint64 number = lay.number, sub = at - this->firstRow(number);
        const bool ends = sub + 1 == lay.count; // the last row of its line
        const Line here = row(lay, sub);
        const double y = top + double(at) * height;
        if (!s.column && number == caretAt && s.anchor == s.caret)
            fill(root->under, 0, y, width(), height, m_lineColor);
        // The last line has no ending, which is worth seeing too.
        const QByteArray ending = m_invisibles && ends && number + 1 < count
                                      ? text().read(here.end, text().lineStart(number + 1) - here.end)
                                      : QByteArray();
        if (here.grid) {
            if (!wraps())
                m_widest = std::max(m_widest, double(here.end - here.start) * cell);
            const qint64 from = std::max<qint64>(0, qint64(scrollX() / cell)) / GridChunk * GridChunk;
            for (qint64 at = from; at < here.end - here.start && double(at) * cell < scrollX() + seen; at += GridChunk) {
                qint64 a = here.start + at, b = std::min(a + GridChunk, here.end);
                // A character belongs to the chunk it starts in.
                while (a < b && a > here.start && (text().at(a) & 0xC0) == 0x80)
                    ++a;
                while (b < here.end && (text().at(b) & 0xC0) == 0x80)
                    ++b;
                const QByteArray bytes = text().read(a, b - a);
                place(root->lines, 'g' + bytes, shape(bytes, true), m_foreground, left + double(a - here.start) * cell, y + m_metrics.baseline);
                if (m_invisibles) {
                    const QByteArray tail = b == here.end ? ending : QByteArray();
                    const QByteArray key = 'i' + tail + 'g' + bytes;
                    place(root->lines, key, marks(key, bytes, tail, nullptr), m_markColor,
                          left + double(a - here.start) * cell, y + m_metrics.baseline);
                }
            }
        } else {
            if (!wraps())
                m_widest = std::max(m_widest, here.shaped->width());
            if (here.end > here.start)
                place(root->lines, here.key, here.shaped, m_foreground, left,
                      y + m_metrics.baseline);
            if (m_invisibles) {
                const QByteArray key = 'i' + ending + here.key;
                place(root->lines, key, marks(key, text().read(here.start, here.end - here.start), ending, here.shaped.get()),
                      m_markColor, left, y + m_metrics.baseline);
            }
        }
        const auto tint = [&](const Range &range, const QColor &color) {
            if (range.from() > here.end || range.to() <= here.start)
                return;
            const double x = range.from() <= here.start ? 0 : xOf(here, range.from());
            // Past the end of the row it goes on to the edge.
            const bool on = range.to() > here.end || (!ends && range.to() == here.end);
            fill(root->under, left + x, y, on ? width() - left - x : xOf(here, range.to()) - x, height, color);
        };
        for (const Range &range : scope)
            tint(range, m_lineColor);
        if (m_dropAt >= here.start && (m_dropAt < here.end || (m_dropAt == here.end && ends)))
            fill(root->over, left + xOf(here, m_dropAt) - 1, y, 2, height, m_caretColor);
        if (m_matches) {
            size_t at = match;
            for (; at < m_matches->size() && (*m_matches)[at].pos <= here.end; ++at) {
                const Match &m = (*m_matches)[at];
                if (m.pos + m.length > here.start) {
                    const double x = xOf(here, m.pos);
                    fill(root->under, left + x, y, xOf(here, m.pos + m.length) - x, height, m_matchColor);
                }
                if (m.pos + m.length <= here.end)
                    match = at + 1;
            }
        }
        for (const Range &range : selections)
            if (!range.empty())
                tint(range, m_selectionColor);
        const bool blinkedOn = hasActiveFocus() && m_caretShown;
        if (number >= r.top && number <= r.bottom) {
            // Its cells count from the start of the line, wherever that wraps.
            const double before = sub == 0 ? 0 : double(cellOf(line(number), here.start)) * cell;
            const double end = ends ? 1e9 : xOf(here, here.end);
            const double from = std::clamp(double(r.left) * cell - before, 0.0, end), to = std::clamp(double(r.right) * cell - before, 0.0, end);
            fill(root->under, left + from, y, to - from, height, m_selectionColor);
            const double x = double(s.caretCell) * cell - before;
            if (blinkedOn && x >= 0 && (x < end || ends))
                fill(root->over, left + x - 1, y, 2, height, m_caretColor);
        }
        for (const Range &range : selections) {
            const qint64 caret = range.caret;
            if (caret < here.start || caret > here.end || (caret == here.end && !ends))
                continue;
            const double x = left + xOf(here, caret);
            double after = x;
            if (!m_preedit.isEmpty() && caret == s.caret) {
                // Text still being composed sits over the line until it's done.
                const auto shaped = shape(m_preedit.toUtf8());
                fill(root->over, x, y, shaped->width(), height, m_background);
                fill(root->over, x, y + height - 2, shaped->width(), 1, m_caretColor);
                place(root->over, 'p' + m_preedit.toUtf8(), shaped, m_foreground, x, y + m_metrics.baseline);
                kept.remove('p' + m_preedit.toUtf8()); // cleared with the overlay
                after = x + shaped->width();
            }
            if (blinkedOn)
                fill(root->over, after - 1, y, 2, height, m_caretColor);
        }
    }

    // The gutter covers text scrolled sideways beneath it.
    fill(root->over, 0, 0, m_gutter, this->height(), m_background);
    for (qint64 number = first; number <= last; ++number) {
        if (this->firstRow(number) < firstRow)
            continue; // its first row is above the window
        const bool current = number == caretAt;
        const QByteArray label = QByteArray::number(number + 1);
        place(root->numbers, (current ? 'c' : 'n') + label, shape(label), current ? m_foreground : m_gutterColor,
              originSnap(origin.x()) + m_gutter - (double(label.size()) + 1) * cell, top + double(this->firstRow(number)) * height + m_metrics.baseline);
    }

    for (QSGTransformNode *node : std::as_const(root->drawn)) {
        node->parent()->removeChildNode(node);
        delete node;
    }
    root->drawn = kept;
    if (m_unmeasured && !m_document->loading()) {
        m_unmeasured = false;
        // It is as wide as it was scrolled to, unless the lines are shorter
        // now, and nothing of them would be seen.
        if (scrollX() > 0 && m_widest > scrollX())
            m_widest = std::max(m_widest, scrollX() + width() - m_gutter - Padding - 4 * m_metrics.cell);
        else if (scrollX() > 0)
            QMetaObject::invokeMethod(this, &EditorView::keepScroll, Qt::QueuedConnection);
    }
    if (widest != m_widest)
        QMetaObject::invokeMethod(this, &EditorView::scrolled, Qt::QueuedConnection);
    return root;
}
