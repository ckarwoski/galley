#pragma once

#include <QCache>
#include <QObject>
#include <QTimer>

#include "languages.h"
#include "text.h"

// What a stretch of text looks like. The colors are the theme's, by role.
struct TextStyle {
    enum Role : quint8 { Plain, Comment, String, Constant, Keyword, Function, Type, Tag, Variable, Escape, Heading, Link, Quiet, Wrong };
    Role role = Plain;
    bool bold = false, italic = false;
    bool operator==(const TextStyle &) const = default;
};

struct StyledSpan {
    int from, to; // bytes of the line
    TextStyle style;
    quint8 unused = 0; // compared byte for byte, so nothing is left over
    bool operator==(const StyledSpan &) const = default;
};
static_assert(sizeof(StyledSpan) == 12);
using StyledLine = std::vector<StyledSpan>;

// Keeps the grammar's state at the start of every line, so any line can be
// colored by itself. It works through the text a few milliseconds at a time,
// and after an edit stops as soon as a line begins as it did before.
class Highlighter : public QObject {
    Q_OBJECT

public:
    explicit Highlighter(QObject *parent = nullptr);

    void setLanguage(const QString &id);
    void reset(const Text &text);
    // The text now differs from the last one only between the first `from`
    // bytes and the last `tail`.
    void edited(const Text &text, qint64 from, qint64 tail);
    std::shared_ptr<const StyledLine> line(qint64 number);
    // One that isn't shown waits: many tabs would together hold up the typing.
    void setShown(bool shown);
    bool finished() const { return !m_tokenizer || m_frontier >= m_text.lineCount(); }

    // Larger texts, and longer lines, stay plain.
    static constexpr qint64 LargestText = 32 * 1024 * 1024;
    static constexpr qint64 LongestLine = 4096;

signals:
    void changed();

private:
    void work(int milliseconds);
    void start(int milliseconds); // and goes on when there is time
    TextStyle style(int scopes);

    std::shared_ptr<Tokenizer> m_tokenizer;
    Text m_text;
    // The state each line starts in. Up to the frontier they are right; from
    // m_settled to m_known they follow from each other as the text is now.
    std::vector<int> m_states;
    qint64 m_frontier = 0, m_settled = 0, m_known = 0;
    std::vector<qint16> m_styles; // by scopes; -1 when not looked up yet
    std::vector<TextStyle> m_styleValues;
    QCache<QByteArray, std::shared_ptr<const StyledLine>> m_lines{2000};
    QTimer m_timer;
    bool m_shown = true;
};
