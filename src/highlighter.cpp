#include "highlighter.h"

#include <QElapsedTimer>
#include <algorithm>

namespace {

struct Look {
    const char *scope;
    TextStyle::Role role;
    bool bold = false, italic = false;
};

// The longest scope that fits decides, from the innermost scope out.
const Look looks[] = {
    {"comment", TextStyle::Comment, false, true},
    {"punctuation.definition.comment", TextStyle::Comment, false, true},
    {"string", TextStyle::String},
    {"string.unquoted.plain", TextStyle::Plain},
    {"string.regexp", TextStyle::Escape},
    {"punctuation.definition.string", TextStyle::String},
    {"constant", TextStyle::Constant},
    {"constant.character.escape", TextStyle::Escape},
    {"constant.character.format", TextStyle::Escape},
    {"constant.other.placeholder", TextStyle::Escape},
    {"keyword", TextStyle::Keyword},
    {"keyword.operator", TextStyle::Quiet},
    {"keyword.operator.logical", TextStyle::Keyword},
    {"keyword.operator.expression", TextStyle::Keyword},
    {"keyword.other.unit", TextStyle::Constant},
    {"storage", TextStyle::Keyword},
    {"storage.type.string", TextStyle::Keyword},
    {"entity.name", TextStyle::Type},
    {"entity.name.function", TextStyle::Function},
    {"entity.name.command", TextStyle::Function},
    {"entity.name.tag", TextStyle::Tag},
    {"entity.other.attribute-name", TextStyle::Variable},
    {"entity.other.inherited-class", TextStyle::Type},
    {"entity.other.document", TextStyle::Quiet},
    {"support", TextStyle::Type},
    {"support.function", TextStyle::Function},
    {"support.type.property-name", TextStyle::Tag},
    {"support.type.property-name.table", TextStyle::Heading},
    {"support.type.property-name.array", TextStyle::Heading},
    {"keyword.other.definition.ini", TextStyle::Tag},
    {"meta.function-call.generic", TextStyle::Function},
    {"variable.parameter", TextStyle::Variable},
    {"variable.language", TextStyle::Constant, false, true},
    {"variable.other.normal", TextStyle::Variable},
    {"variable.other.alias", TextStyle::Variable},
    {"punctuation.definition.variable", TextStyle::Variable},
    {"punctuation.section.embedded", TextStyle::Escape},
    {"punctuation.definition.block.sequence.item", TextStyle::Quiet},
    {"punctuation.separator.key-value", TextStyle::Quiet},
    {"punctuation.definition.decorator", TextStyle::Function},
    {"meta.embedded", TextStyle::Plain},
    {"meta.template.expression", TextStyle::Plain},
    {"invalid", TextStyle::Wrong},
    // Diffs and commit messages
    {"markup.inserted", TextStyle::String},
    {"markup.deleted", TextStyle::Wrong},
    {"markup.changed", TextStyle::Constant},
    {"meta.diff.header", TextStyle::Heading, true},
    {"meta.diff.range", TextStyle::Escape},
    {"meta.diff.index", TextStyle::Quiet},
    {"invalid.deprecated.line-too-long", TextStyle::Constant},
    // Markdown
    {"markup.heading", TextStyle::Heading, true},
    {"entity.name.section", TextStyle::Heading},
    {"markup.bold", TextStyle::Plain, true},
    {"markup.italic", TextStyle::Plain, false, true},
    {"markup.quote", TextStyle::Comment, false, true},
    {"markup.inline.raw", TextStyle::String},
    {"markup.fenced_code", TextStyle::Plain},
    {"markup.raw.block", TextStyle::String},
    {"markup.underline.link", TextStyle::Link},
    {"string.other.link", TextStyle::Function},
    {"meta.separator", TextStyle::Quiet},
    {"punctuation.definition.markdown", TextStyle::Quiet},
    {"punctuation.definition.bold", TextStyle::Quiet},
    {"punctuation.definition.italic", TextStyle::Quiet},
    {"punctuation.definition.raw", TextStyle::Quiet},
    {"punctuation.definition.metadata", TextStyle::Quiet},
    {"punctuation.definition.list", TextStyle::Keyword},
    {"punctuation.definition.quote", TextStyle::Quiet},
    {"fenced_code.block.language", TextStyle::Type},
};

const Look *lookOf(const QByteArray &scope) {
    const Look *best = nullptr;
    for (const Look &look : looks) {
        const QByteArrayView name(look.scope);
        if (scope.startsWith(name) && (scope.size() == name.size() || scope[name.size()] == '.')
            && (!best || name.size() > QByteArrayView(best->scope).size()))
            best = &look;
    }
    return best;
}

} // namespace

Highlighter::Highlighter(QObject *parent) : QObject(parent) {
    m_timer.setInterval(0);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        work(3);
        emit changed();
    });
}

void Highlighter::setShown(bool shown) {
    if (shown == m_shown)
        return;
    m_shown = shown;
    if (!shown)
        m_timer.stop();
    else if (!m_states.empty() && !finished())
        start(8);
}

void Highlighter::start(int milliseconds) {
    if (!m_shown)
        return;
    work(milliseconds);
    if (!finished())
        m_timer.start();
}

void Highlighter::setLanguage(const QString &id) {
    m_tokenizer = Languages::instance().tokenizer(id);
    m_styles.clear();
    m_styleValues.clear();
    reset(m_text);
}

void Highlighter::reset(const Text &text) {
    m_text = text;
    m_lines.clear();
    m_states.clear();
    m_frontier = m_settled = m_known = 0;
    m_timer.stop();
    if (m_tokenizer && text.size() <= LargestText) {
        // One for the state after the last line, which nobody asks for.
        m_states.assign(size_t(text.lineCount()) + 1, -1);
        m_states[0] = Tokenizer::Start;
        start(8); // what is on screen first, in most cases
    }
    emit changed();
}

void Highlighter::edited(const Text &text, qint64 from, qint64 tail) {
    if (m_states.empty() || text.size() > LargestText)
        return reset(text);
    const qint64 before = m_text.lineCount(), after = text.lineCount();
    const qint64 first = text.lineOf(from);
    // Lines that begin inside the untouched tail begin as they did.
    const qint64 last = text.lineOf(text.size() - tail);
    const qint64 oldLast = last - (after - before);
    m_text = text;
    // States of lines first + 1 to oldLast give way to as many as there are now.
    const auto at = m_states.begin() + qsizetype(first) + 1;
    if (last > oldLast)
        m_states.insert(at, size_t(last - oldLast), -1);
    else if (last < oldLast)
        m_states.erase(at, at + qsizetype(oldLast - last));

    const qint64 shift = after - before;
    // Everything up to the frontier was right, so also what lay beyond the edit.
    if (m_frontier > oldLast) {
        m_known = m_frontier + shift;
        m_settled = last + 1;
    } else if (m_known > oldLast) {
        m_known += shift;
        m_settled = std::max(m_settled + shift, last + 1);
    } else {
        m_known = m_settled = 0;
    }
    m_frontier = std::min(m_frontier, first);
    start(4);
    emit changed();
}

void Highlighter::work(int milliseconds) {
    QElapsedTimer timer;
    timer.start();
    const qint64 count = m_text.lineCount();
    qint64 start = m_text.lineStart(m_frontier);
    for (int done = 0; m_frontier < count; ++done) {
        if (done % 8 == 7 && timer.elapsed() >= milliseconds)
            return;
        const qint64 next = m_text.lineStart(m_frontier + 1), end = m_text.lineEnd(m_frontier);
        const int state = m_states[size_t(m_frontier)];
        int after = state;
        if (end - start <= LongestLine)
            after = m_tokenizer->tokenize(state, m_text.read(start, end - start), m_frontier == 0, nullptr);
        ++m_frontier;
        start = next;
        int &stored = m_states[size_t(m_frontier)];
        if (stored == after && m_frontier >= m_settled && m_frontier < m_known) {
            // From here on it all follows as it did before.
            m_frontier = m_known;
            m_settled = m_known = 0;
            start = m_text.lineStart(m_frontier);
            continue;
        }
        stored = after;
    }
    m_timer.stop();
}

TextStyle Highlighter::style(int scopes) {
    if (size_t(scopes) >= m_styles.size())
        m_styles.resize(m_tokenizer->scopeCount(), -1);
    if (m_styles[size_t(scopes)] >= 0)
        return m_styleValues[size_t(m_styles[size_t(scopes)])];
    TextStyle style;
    if (scopes > 0) {
        style = this->style(m_tokenizer->parentScopes(scopes));
        if (const Look *look = lookOf(m_tokenizer->scopeName(scopes))) {
            // Bold inside a heading or a quote keeps the color around it.
            const bool onlyWeight = look->role == TextStyle::Plain && (look->bold || look->italic);
            const bool embedded = look->role == TextStyle::Plain && !onlyWeight;
            if (embedded)
                style = {};
            else if (!onlyWeight)
                style.role = look->role;
            style.bold = style.bold || look->bold;
            style.italic = style.italic || look->italic;
        }
    }
    auto known = std::find(m_styleValues.begin(), m_styleValues.end(), style);
    if (known == m_styleValues.end())
        known = m_styleValues.insert(known, style);
    m_styles[size_t(scopes)] = qint16(known - m_styleValues.begin());
    return style;
}

std::shared_ptr<const StyledLine> Highlighter::line(qint64 number) {
    // Below an edit still being worked through, the old state is the best
    // guess, and nearly always right.
    if (m_states.empty() || number >= m_text.lineCount() || m_states[size_t(number)] < 0)
        return nullptr;
    const qint64 start = m_text.lineStart(number), end = m_text.lineEnd(number);
    if (end - start > LongestLine || end == start)
        return nullptr;
    const int state = m_states[size_t(number)];
    const QByteArray bytes = m_text.read(start, end - start);
    const QByteArray key = QByteArray::number(state) + (number == 0 ? '^' : ':') + bytes;
    if (auto *known = m_lines.object(key))
        return *known;
    std::vector<ScopedSpan> spans;
    m_tokenizer->tokenize(state, bytes, number == 0, &spans);
    auto line = std::make_shared<StyledLine>();
    for (const ScopedSpan &span : spans) {
        const TextStyle look = style(span.scopes);
        if (!line->empty() && line->back().style == look && line->back().to == span.from)
            line->back().to = span.to;
        else
            line->push_back({span.from, span.to, look});
    }
    m_lines.insert(key, new std::shared_ptr<const StyledLine>(line));
    return line;
}
