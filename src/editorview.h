#pragma once

#include <QCache>
#include <QColor>
#include <QPointer>
#include <QQuickItem>
#include <QTimer>
#include <functional>

#include "document.h"
#include "search.h"
#include "shapedline.h"

// Draws a document and edits it. Only the lines on screen are ever laid out,
// so the size of the document doesn't matter to scrolling or typing.
class EditorView : public QQuickItem {
    Q_OBJECT
    Q_PROPERTY(Document *document READ document WRITE setDocument NOTIFY documentChanged)
    Q_PROPERTY(QString fontFamily MEMBER m_family WRITE setFontFamily NOTIFY styleChanged)
    Q_PROPERTY(double fontSize MEMBER m_size WRITE setFontSize NOTIFY styleChanged)
    Q_PROPERTY(double lineHeight MEMBER m_lineHeight WRITE setLineHeight NOTIFY styleChanged)
    Q_PROPERTY(bool ligatures MEMBER m_ligatures WRITE setLigatures NOTIFY styleChanged)
    // Lines too long for the window go on below, instead of past its edge.
    Q_PROPERTY(bool wrap MEMBER m_wrap WRITE setWrap NOTIFY styleChanged)
    // Marks for spaces, tabs, line endings and characters without width.
    Q_PROPERTY(bool invisibles MEMBER m_invisibles WRITE setInvisibles NOTIFY styleChanged)
    Q_PROPERTY(QColor background MEMBER m_background WRITE setBackground NOTIFY styleChanged)
    Q_PROPERTY(QColor foreground MEMBER m_foreground WRITE setForeground NOTIFY styleChanged)
    Q_PROPERTY(QColor selectionColor MEMBER m_selectionColor WRITE setSelectionColor NOTIFY styleChanged)
    Q_PROPERTY(QColor lineColor MEMBER m_lineColor WRITE setLineColor NOTIFY styleChanged)
    Q_PROPERTY(QColor gutterColor MEMBER m_gutterColor WRITE setGutterColor NOTIFY styleChanged)
    // The marks for invisible characters.
    Q_PROPERTY(QColor markColor MEMBER m_markColor WRITE setMarkColor NOTIFY styleChanged)
    Q_PROPERTY(QColor matchColor MEMBER m_matchColor WRITE setMatchColor NOTIFY styleChanged)
    // The theme's palette, by name.
    Q_PROPERTY(QVariantMap themeColors MEMBER m_themeColors WRITE setThemeColors NOTIFY styleChanged)
    Q_PROPERTY(QColor caretColor MEMBER m_caretColor WRITE setCaretColor NOTIFY styleChanged)
    Q_PROPERTY(double scrollX READ scrollX WRITE setScrollX NOTIFY scrolled)
    Q_PROPERTY(double scrollY READ scrollY WRITE setScrollY NOTIFY scrolled)
    Q_PROPERTY(double contentWidth READ contentWidth NOTIFY scrolled)
    Q_PROPERTY(double contentHeight READ contentHeight NOTIFY scrolled)
    Q_PROPERTY(double gutterWidth READ gutterWidth NOTIFY scrolled)
    Q_PROPERTY(qint64 caretLine READ caretLine NOTIFY caretMoved)
    Q_PROPERTY(qint64 caretColumn READ caretColumn NOTIFY caretMoved)
    Q_PROPERTY(qint64 selectedBytes READ selectedBytes NOTIFY caretMoved)
    // -1 when there are too many to count at every move.
    Q_PROPERTY(qint64 selectedCharacters READ selectedCharacters NOTIFY caretMoved)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY historyChanged)
    Q_PROPERTY(bool canRedo READ canRedo NOTIFY historyChanged)
    Q_PROPERTY(qint64 selectedLines READ selectedLines NOTIFY caretMoved)
    // How many carets and selections there are; a column is one.
    Q_PROPERTY(qint64 carets READ carets NOTIFY caretMoved)
    Q_PROPERTY(bool selected READ hasSelection NOTIFY caretMoved)
    Q_PROPERTY(bool columnMode READ columnMode NOTIFY caretMoved)

public:
    explicit EditorView(QQuickItem *parent = nullptr);

    Document *document() const { return m_document; }
    void setDocument(Document *document);

    void setFontFamily(const QString &v) { m_family = v; restyle(); }
    void setFontSize(double v) { m_size = v; restyle(); }
    void setLineHeight(double v) { m_lineHeight = v; restyle(); }
    void setLigatures(bool v) { m_ligatures = v; restyle(); }
    void setWrap(bool v);
    void setInvisibles(bool v) { m_invisibles = v; emit styleChanged(); update(); }
    void setBackground(const QColor &v) { m_background = v; recolor(); }
    void setForeground(const QColor &v) { m_foreground = v; recolor(); }
    void setSelectionColor(const QColor &v) { m_selectionColor = v; recolor(); }
    void setLineColor(const QColor &v) { m_lineColor = v; recolor(); }
    void setGutterColor(const QColor &v) { m_gutterColor = v; recolor(); }
    void setMarkColor(const QColor &v) { m_markColor = v; recolor(); }
    void setMatchColor(const QColor &v) { m_matchColor = v; recolor(); }
    void setCaretColor(const QColor &v) { m_caretColor = v; recolor(); }

    void setThemeColors(const QVariantMap &v);

    double scrollX() const { return m_document ? m_document->scrollX : 0; }
    double scrollY() const { return m_document ? m_document->scrollY : 0; }
    void setScrollX(double x);
    void setScrollY(double y);
    double contentWidth() const;
    double contentHeight() const;
    double gutterWidth() const { return m_gutter; }

    qint64 caretLine() const;   // from 1
    qint64 caretColumn() const; // from 1, in cells
    qint64 selectedBytes() const;
    qint64 selectedCharacters() const;
    qint64 selectedLines() const;
    bool canUndo() const { return m_document && m_document->canUndo(); }
    bool canRedo() const { return m_document && m_document->canRedo(); }
    qint64 carets() const { return m_document ? qint64(m_document->selection.others.size()) + 1 : 0; }
    // Whether there is more than one, outside a column.
    bool multiple() const { return carets() > 1; }
    bool columnMode() const { return m_document && m_document->selection.column; }

    // What a command reads: the selection, its rows when it is a column, a
    // line for each when there are several, or the whole text when nothing is
    // selected.
    bool hasSelection() const;
    QByteArray selectedText() const;
    // Replaces what selectedText() or the whole text gave, as one undo step.
    void replaceSelectionOrAll(const QByteArray &with);

    void select(const Selection &selection, bool center = false);
    // The last of them is the one that is kept in view.
    static constexpr qint64 MostCarets = 10000;
    void selectAllOf(const std::vector<Range> &ranges);
    // The selection as stretches of text, from top to bottom: a column gives
    // one for each of its rows.
    std::vector<Range> selectedRanges() const;
    // Tints the text a search is limited to.
    void setScope(const std::vector<Range> &ranges);
    void setMatches(std::shared_ptr<const std::vector<Match>> matches);

    void insert(const QByteArray &bytes, bool typed = false);
    // Puts what a range holds in another place, and leaves it selected there.
    void carry(const Range &range, qint64 to, bool copy);
    Q_INVOKABLE void copy();
    Q_INVOKABLE void cut();
    Q_INVOKABLE void paste();
    Q_INVOKABLE void undo();
    Q_INVOKABLE void redo();
    Q_INVOKABLE void selectAll();
    Q_INVOKABLE void goToLine(qint64 line);
    Q_INVOKABLE void toggleColumn();
    // Selects the word at every caret; after that, adds the next place with
    // the text that was selected last.
    Q_INVOKABLE void selectNext();
    // Drops the selection that was added last, or all carets but the first.
    Q_INVOKABLE void deselectLast();
    Q_INVOKABLE void toggleComment();
    Q_INVOKABLE void duplicate();
    Q_INVOKABLE void moveLines(int by);

    QVariant inputMethodQuery(Qt::InputMethodQuery query) const override;

signals:
    void documentChanged();
    void styleChanged();
    void scrolled();
    void caretMoved();
    void zoomed(double by);
    void menuRequested(double x, double y);
    void historyChanged();
    void urlsDropped(const QList<QUrl> &urls);

protected:
    bool event(QEvent *event) override;
    QSGNode *updatePaintNode(QSGNode *node, UpdatePaintNodeData *) override;
    void geometryChange(const QRectF &now, const QRectF &before) override;
    void itemChange(ItemChange change, const ItemChangeData &data) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;
    void inputMethodEvent(QInputMethodEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void mouseUngrabEvent() override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dragMoveEvent(QDragMoveEvent *event) override;
    void dragLeaveEvent(QDragLeaveEvent *event) override;
    void dropEvent(QDropEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void hoverMoveEvent(QHoverEvent *event) override;
    void focusInEvent(QFocusEvent *event) override;
    void focusOutEvent(QFocusEvent *event) override;

private:
    struct Line {
        qint64 start, end;
        bool grid;
        std::shared_ptr<ShapedLine> shaped; // null on a grid
        QByteArray key;                     // tells one look of a line from another
    };
    // Where a column edge falls on a line: the position, and how many cells
    // past the line's end.
    struct Edge {
        qint64 pos, missing;
        qint64 cell; // where pos is, which isn't the edge in a tab or a wide character
    };
    // How a line is cut up on the screen: into as many rows as it takes when
    // it is wrapped, and otherwise one.
    struct Layout {
        qint64 number, start, end, count;
        std::vector<int> starts; // empty when there is one, or by counting
    };
    // A place on the screen: a row of the whole text, and across.
    struct Spot {
        qint64 row;
        double x;
    };
    struct Rows {
        qint64 top, bottom, left, right; // lines and cells
    };
    enum class Unit { Character, Word, Line };

    const Text &text() const { return m_document->text(); }
    Line line(qint64 number) const;
    void style(Line *line, const QByteArray &bytes, const StyledLine *styles) const;
    std::shared_ptr<ShapedLine> shape(const QByteArray &bytes, bool grid = false) const;
    std::shared_ptr<ShapedLine> marks(const QByteArray &key, const QByteArray &bytes, const QByteArray &ending,
                                      const ShapedLine *line) const;
    Layout layout(qint64 number) const;
    qint64 rowStart(const Layout &layout, qint64 sub) const;
    Line row(const Layout &layout, qint64 sub) const;
    qint64 rowWith(const Layout &layout, qint64 pos) const;
    bool wraps() const { return !m_rows.empty(); }
    qint64 firstRow(qint64 number) const { return wraps() ? m_rows[size_t(number)] : number; }
    qint64 rowCount() const { return wraps() ? m_rows.back() : text().lineCount(); }
    qint64 lineAt(qint64 row) const;
    Spot spotOf(qint64 pos) const;
    Spot caretSpot() const;
    qint64 posAt(const Spot &spot) const;
    Spot spotAt(const QPointF &point) const;
    // The line a place is on, and its cell counted from where the line starts.
    std::pair<qint64, double> cellAt(const Spot &spot) const;
    void rewrap();
    std::vector<qint64> countRows(qint64 first, qint64 last) const;
    double xOf(const Line &line, qint64 pos) const;
    qint64 posAt(const Line &line, double x) const;
    qint64 cellOf(const Line &line, qint64 pos) const;
    // How many cells this takes when it starts at one: a tab ends at a stop.
    qint64 cellsFrom(qint64 cell, const QByteArray &bytes) const;
    Edge edgeAt(qint64 lineNumber, qint64 cell) const;
    Rows rows() const;

    qint64 nextPos(qint64 pos) const;
    qint64 previousPos(qint64 pos) const;
    qint64 nextWord(qint64 pos) const;
    qint64 previousWord(qint64 pos) const;
    Range wordAt(qint64 pos) const;

    // Every selection, the current one last.
    std::vector<Range> all() const;
    // Their places in that list, from top to bottom.
    std::vector<size_t> inOrder(const std::vector<Range> &ranges) const;
    // One selection of them all, those that meet made one.
    static Selection together(std::vector<Range> ranges);
    void splitColumn();
    void moveEach(bool extend, const std::function<qint64(const Range &)> &to);
    void moveLine(qint64 by, bool extend);
    // The edits belong to the selections, by their place in all().
    void applyEach(std::vector<Edit> edits, bool typed, bool select = false);
    void insertEach(const QList<QByteArray> &pieces, bool select = false);
    std::vector<qint64> selectedLineNumbers() const;
    // Edits to whole lines, which leave selected what was.
    void applyToLines(const std::vector<Edit> &edits);
    void moveColumn(qint64 lines, qint64 cells);
    void startColumn();
    Selection columnSelection(qint64 anchorLine, qint64 anchorCell, qint64 caretLine, qint64 caretCell) const;
    void setSelection(const Selection &selection);
    void apply(const std::vector<Edit> &edits, const Selection &after, bool typed = false);
    void erase(bool forward, bool word);
    void newLine();
    void tab(bool back);
    void replaceColumn(const QByteArray &with);
    void replaceRows(const QList<QByteArray> &with, bool select = true);
    void lineRange(const Range &range, qint64 *first, qint64 *last) const;
    void edited(const std::vector<Change> &changes);

    void restyle();
    void recolor();
    bool caretInSight() const;
    // Back to where there is something, once all of the text is there.
    void keepScroll();
    // follow keeps the caret in sight if it was.
    void updateMetrics(bool follow = true);
    void textChanged();
    void scrollTo(double x, double y);
    void reveal(bool center = false);
    void mouseSelect(const QPointF &at, bool column);
    void dragTo(const Range &range);
    void dragText();
    void wakeCaret();
    void pointAs(bool column);
    double originSnap(double origin) const;

    QPointer<Document> m_document;
    QList<QMetaObject::Connection> m_connections;
    QString m_family;
    double m_size = 14, m_lineHeight = 1.35;
    bool m_ligatures = true;
    bool m_invisibles = false;
    bool m_wrap = false;
    QColor m_background = Qt::black, m_foreground = Qt::white, m_selectionColor = Qt::darkBlue, m_lineColor,
           m_gutterColor = Qt::gray, m_markColor = Qt::gray, m_matchColor = Qt::darkYellow, m_caretColor = Qt::white;

    QVariantMap m_themeColors;
    StyleColors m_colors;
    TypeMetrics m_metrics;
    bool m_metricsStale = true;
    double m_gutter = 0;
    mutable double m_widest = 0;
    // Where the file being read again was: the text at the top, or -1 when that
    // is what changes, how far it is scrolled past it, and if the caret shows.
    qint64 m_topPos = -1;
    double m_topPast = 0;
    bool m_caretSeen = false;
    bool m_unmeasured = true; // no line has been drawn yet that says how wide it gets
    mutable QCache<QByteArray, std::shared_ptr<ShapedLine>> m_shaped{1000};
    int m_epoch = 0; // changes when no drawn text can be kept
    std::shared_ptr<const std::vector<Match>> m_matches;
    std::vector<Range> m_scope;

    // The row each line starts on, and one more for the end. Empty when
    // nothing is wrapped.
    std::vector<qint64> m_rows;
    Text m_wrapped;    // the text they are for
    int m_columns = 0; // and the width
    int m_wrappedTab = 4; // and how wide a tab was
    bool m_placed = false; // the scroll position is of this document in this view

    std::vector<double> m_wantedX; // where vertical movement would like to be
    bool m_typing = false; // the next typed character joins the last
    bool m_wasColumn = false; // while typing: the carets are a column's, and keep to their lines
    bool m_shiftAlone = false;
    qint64 m_shiftTapped = 0;
    bool m_overGutter = false;
    bool m_dragging = false;
    // Pressed on the selection: moving takes the text along, letting go
    // without that puts the caret there.
    bool m_mayDragText = false;
    bool m_droppedHere = false;
    Range m_draggedText;
    Text m_draggedFrom; // the text it was in then
    QPointF m_dragFrom;
    qint64 m_dropAt = -1; // where text being dragged would go
    Unit m_dragUnit = Unit::Character;
    Range m_dragOrigin;
    std::vector<Range> m_dragOthers; // what the mouse adds a selection to
    qint64 m_dragLine = 0, m_dragCell = 0;
    QPointF m_mouse;
    double m_pressedX = 0;
    QTimer m_dragScroll;
    qint64 m_lastTriple = 0;
    QTimer m_blink;
    int m_blinks = 0;
    bool m_caretShown = true;
    double m_wheel = 0;
    // What the scrolling under way came to, both ways of counting it.
    double m_turnedAngle = 0, m_turnedPixels = 0;
    quint64 m_turnedAt = 0;
    bool byNotches(const QWheelEvent *event);
    QString m_preedit;
};
