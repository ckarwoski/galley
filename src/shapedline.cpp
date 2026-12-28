#include "shapedline.h"

#include "fonts.h"

#include <QFontDatabase>
#include <QFontInfo>
#include <QFontMetricsF>
#include <algorithm>
#include <cmath>

namespace {

// One character, or the length 1 and a stand-in for a byte that isn't UTF-8.
// Control characters show as their pictures: what is in the file is visible.
char32_t decode(const QByteArray &bytes, int at, int *length) {
    const auto byte = [&](int i) { return i < bytes.size() ? uchar(bytes[i]) : 0; };
    const uchar c = byte(at);
    *length = 1;
    if (c < 0x80)
        return c == '\t' || (c >= 0x20 && c != 0x7f) ? c : c == 0x7f ? 0x2421 : 0x2400 + c;
    const int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
    if (c < 0xc2 || c > 0xf4)
        return 0xfffd;
    char32_t code = c & (0x3f >> more);
    for (int i = 1; i <= more; ++i) {
        if ((byte(at + i) & 0xc0) != 0x80)
            return 0xfffd;
        code = code << 6 | (byte(at + i) & 0x3f);
    }
    const char32_t least[] = {0, 0x80, 0x800, 0x10000};
    if (code < least[more] || code > 0x10ffff || (code >= 0xd800 && code < 0xe000))
        return 0xfffd;
    *length = more + 1;
    // Qt would break the line at these.
    return code == 0x2028 || code == 0x2029 || code == 0x85 ? 0x21b5 : code;
}

// Cells a character takes; none for what joins the one before it.
int cellsOf(char32_t code) {
    if (code < 0x300)
        return 1;
    if (code >= 0x1f3fb && code <= 0x1f3ff) // skin tones
        return 0;
    switch (QChar::category(code)) {
    case QChar::Mark_NonSpacing:
    case QChar::Mark_SpacingCombining:
    case QChar::Mark_Enclosing:
    case QChar::Other_Format:
        return 0;
    default:
        break;
    }
    static const char32_t wide[][2] = {{0x1100, 0x115f}, {0x231a, 0x231b}, {0x2329, 0x232a}, {0x23e9, 0x23ec},
                                       {0x23f0, 0x23f0}, {0x23f3, 0x23f3}, {0x25fd, 0x25fe}, {0x2614, 0x2615}, {0x2648, 0x2653},
                                       {0x267f, 0x267f}, {0x2693, 0x2693}, {0x26a1, 0x26a1}, {0x26aa, 0x26ab}, {0x26bd, 0x26be},
                                       {0x26c4, 0x26c5}, {0x26ce, 0x26ce}, {0x26d4, 0x26d4}, {0x26ea, 0x26ea}, {0x26f2, 0x26f3},
                                       {0x26f5, 0x26f5}, {0x26fa, 0x26fa}, {0x26fd, 0x26fd}, {0x2705, 0x2705}, {0x270a, 0x270b},
                                       {0x2728, 0x2728}, {0x274c, 0x274c}, {0x274e, 0x274e}, {0x2753, 0x2755}, {0x2757, 0x2757},
                                       {0x2795, 0x2797}, {0x27b0, 0x27b0}, {0x27bf, 0x27bf}, {0x2b1b, 0x2b1c}, {0x2b50, 0x2b50},
                                       {0x2b55, 0x2b55}, {0x2e80, 0x303e}, {0x3041, 0xa4cf}, {0xa960, 0xa97f},
                                       {0xac00, 0xd7a3}, {0xf900, 0xfaff}, {0xfe30, 0xfe6f}, {0xff01, 0xff60}, {0xffe0, 0xffe6},
                                       {0x1f004, 0x1f004}, {0x1f0cf, 0x1f0cf}, {0x1f18e, 0x1f18e}, {0x1f191, 0x1f19a}, {0x1f200, 0x1f265},
                                       {0x1f300, 0x1f64f}, {0x1f680, 0x1f6ff}, {0x1f7e0, 0x1f7f0}, {0x1f900, 0x1f9ff}, {0x1fa70, 0x1faff}, {0x20000, 0x3fffd}};
    for (const auto &[first, last] : wide)
        if (code >= first && code <= last)
            return 2;
    return 1;
}

// The regional indicators that flags are spelled with.
bool letter(char32_t code) { return code >= 0x1f1e6 && code <= 0x1f1ff; }

} // namespace

std::vector<int> wrapLine(const QByteArray &line, int columns, int tabSize) {
    std::vector<int> starts{0};
    int start = 0, cells = 0, space = -1; // where a row could begin
    bool joins = false, flag = false; // whether the next one belongs to this one
    for (int at = 0, length; at < line.size();) {
        const char32_t code = decode(line, at, &length);
        const bool blank = code == ' ' || code == '\t';
        int width = joins || flag ? 0 : code == '\t' ? tabSize - cells % tabSize : cellsOf(code);
        // Two letters make a flag, and U+FE0F an emoji of what is before it.
        int more = 0;
        const char32_t next = at + length < line.size() ? decode(line, at + length, &more) : 0;
        const bool opens = !flag && letter(code) && letter(next);
        if (width == 1 && (opens || next == 0xfe0f))
            width = 2;
        // The space after a word that just fits stays with it.
        if (width > 0 && at > start && cells + width > columns && !(blank && cells <= columns)) {
            start = space > start ? space : at;
            starts.push_back(start);
            at = start;
            cells = 0;
            space = -1;
            joins = flag = false;
            continue;
        }
        cells += width;
        at += length;
        joins = code == 0x200d;
        flag = opens;
        if (blank)
            space = at;
    }
    return starts;
}

TypeMetrics TypeMetrics::make(const QString &family, double size, double lineHeight, bool ligatures, double ratio,
                              int tabSize) {
    TypeMetrics metrics;
    metrics.pixel = 1 / ratio;
    metrics.tabSize = tabSize;
    QFont font = family.isEmpty() ? QFontDatabase::systemFont(QFontDatabase::FixedFont) : QFont(family);
    if (family.isEmpty())
        font.setFamily("monospace");
    font.setStyleHint(QFont::Monospace);
    font.setStyleStrategy(QFont::PreferAntialias);
    // A dense screen shows the outlines as drawn; a coarse one needs stems
    // and x-height on whole rows, but never glyphs pushed sideways.
    font.setHintingPreference(ratio >= 1.5 ? QFont::PreferNoHinting : QFont::PreferVerticalHinting);
    if (!ligatures) {
        font.setFeature("liga", 0);
        font.setFeature("calt", 0);
    }
    // Qt sizes fonts in whole pixels.
    font.setPixelSize(std::max(1, int(std::lround(size))));
    const double advance = QFontMetricsF(font).horizontalAdvance('0');
    metrics.cell = advance;
    if (QFontInfo(font).fixedPitch() || Fonts::isMonospace(font)) {
        // Nudge the spacing, by a fraction of a pixel, so that every character
        // starts on a whole device pixel: each letter then looks the same
        // wherever it is, and columns are exact. Ligatures are not affected.
        const double cell = std::max(1.0, std::round(advance * ratio)) / ratio;
        font.setLetterSpacing(QFont::AbsoluteSpacing, cell - advance);
        // What came of it, since a third of a pixel can't be had exactly.
        metrics.cell = QFontMetricsF(font).horizontalAdvance(QString(64, '0')) / 64;
    }
    metrics.font = font;
    const QFontMetricsF real(font);
    metrics.ascent = real.ascent();
    metrics.height = std::ceil(size * lineHeight * ratio) / ratio;
    metrics.height = std::max(metrics.height, std::ceil((real.ascent() + real.descent()) * ratio * 0.9) / ratio);
    metrics.baseline = metrics.snap((metrics.height - real.ascent() - real.descent()) / 2);
    return metrics;
}

void ShapedLine::add(double x, const QString &text, const TypeMetrics &metrics,
                     const QList<QTextLayout::FormatRange> &formats) {
    auto layout = std::make_unique<QTextLayout>(text, metrics.font);
    QTextOption option;
    option.setWrapMode(QTextOption::NoWrap);
    option.setTextDirection(Qt::LeftToRight);
    option.setTabStopDistance(metrics.cell * metrics.tabSize);
    option.setUseDesignMetrics(true);
    layout->setTextOption(option);
    layout->setCacheEnabled(true);
    if (!formats.isEmpty())
        layout->setFormats(formats);
    layout->beginLayout();
    QTextLine line = layout->createLine();
    if (line.isValid()) {
        line.setLineWidth(1e7);
        // Characters from another font can reach higher, and the others would
        // move down to make room.
        line.setPosition({0, metrics.ascent - line.ascent()});
    }
    layout->endLayout();
    m_runs.push_back({x, std::move(layout)});
}

ShapedLine::ShapedLine(const QByteArray &bytes, const TypeMetrics &metrics, const StyledLine *styles,
                       const StyleColors *colors) {
    QString text;
    text.reserve(bytes.size());
    m_bytes.reserve(size_t(bytes.size()) + 1);
    for (int at = 0, length; at < bytes.size(); at += length) {
        const char32_t code = decode(bytes, at, &length);
        if (code > 0xffff) {
            text += QChar(QChar::highSurrogate(code));
            m_bytes.push_back(at);
            text += QChar(QChar::lowSurrogate(code));
        } else {
            text += QChar(char16_t(code));
        }
        m_bytes.push_back(at);
    }
    m_bytes.push_back(int(bytes.size()));
    QList<QTextLayout::FormatRange> formats;
    if (styles)
        for (const StyledSpan &span : *styles) {
            const QColor color = (*colors)[span.style.role];
            if (!color.isValid() && !span.style.bold && !span.style.italic)
                continue;
            QTextLayout::FormatRange range;
            range.start = indexOf(span.from);
            range.length = indexOf(span.to) - range.start;
            if (color.isValid())
                range.format.setForeground(color);
            if (span.style.bold)
                range.format.setFontWeight(QFont::Bold);
            if (span.style.italic)
                range.format.setFontItalic(true);
            formats << range;
        }
    add(0, text, metrics, formats);
    m_width = xAt(int(bytes.size()));
}

std::shared_ptr<ShapedLine> ShapedLine::grid(const QByteArray &bytes, const TypeMetrics &metrics) {
    std::shared_ptr<ShapedLine> line(new ShapedLine);
    QString plain;
    int plainStart = 0;
    const auto flush = [&] {
        if (!plain.trimmed().isEmpty())
            line->add(plainStart * metrics.cell, plain, metrics);
        plain.clear();
    };
    for (int at = 0, length; at < bytes.size(); at += length) {
        const char32_t code = decode(bytes, at, &length);
        if (code < 0x80) {
            if (plain.isEmpty())
                plainStart = at;
            plain += code == '\t' ? QChar(' ') : QChar(char16_t(code));
        } else {
            flush();
            line->add(at * metrics.cell, QString::fromUcs4(&code, 1), metrics);
        }
    }
    flush();
    line->m_width = double(bytes.size()) * metrics.cell;
    return line;
}

std::shared_ptr<ShapedLine> ShapedLine::invisibles(const QByteArray &bytes, const QByteArray &ending,
                                                   const ShapedLine *line, const TypeMetrics &metrics,
                                                   const QColor &hidden) {
    std::shared_ptr<ShapedLine> marks(new ShapedLine);
    const auto xAt = [&](int byte) { return line ? line->xAt(byte) : byte * metrics.cell; };
    const QFontMetricsF font(metrics.font);
    // Measured as strings: a lone QChar comes without the letter spacing.
    const double dot = font.horizontalAdvance(QString(QChar(0xb7)));
    // Dots a cell apart are one run, however the words between them fall.
    const bool even = std::abs(dot - metrics.cell) < 0.1 && std::abs(font.horizontalAdvance(QStringLiteral(" ")) - metrics.cell) < 0.1;
    QString dots;
    double start = 0;
    const auto flush = [&] {
        if (!dots.isEmpty())
            marks->add(start, dots, metrics);
        dots.clear();
    };
    for (int at = 0, length; at < bytes.size(); at += length) {
        const char32_t code = decode(bytes, at, &length);
        if (code == ' ') {
            const double x = xAt(at) + (even ? 0 : (xAt(at + 1) - xAt(at) - dot) / 2);
            const double cells = (x - start) / metrics.cell;
            const qint64 gap = std::llround(cells) - dots.size();
            if (!even || dots.isEmpty() || gap < 0 || std::abs(cells - std::round(cells)) * metrics.cell > 0.5) {
                flush();
                start = x;
            } else {
                dots += QString(gap, ' ');
            }
            dots += QChar(0xb7);
        } else if (code == '\t') {
            marks->add(xAt(at), QString(QChar(0x2192)), metrics);
        } else if (code >= 0x80 && QChar::category(code) == QChar::Separator_Space) {
            // Looks like a space and isn't one.
            marks->add(xAt(at), QString(QChar(0xb0)), metrics);
        } else if (code >= 0x80 && QChar::category(code) == QChar::Other_Format) {
            // The joiners inside an emoji are part of how it is written.
            int more = 0;
            if (code == 0x200d && at + length < bytes.size() && decode(bytes, at + length, &more) >= 0x2600)
                continue;
            QList<QTextLayout::FormatRange> formats;
            if (hidden.isValid()) {
                QTextLayout::FormatRange range;
                range.start = 0;
                range.length = 1;
                range.format.setForeground(hidden);
                formats << range;
            }
            // It has no width: the mark stands on the seam.
            marks->add(xAt(at) - metrics.cell / 2, QString(QChar(0xa6)), metrics, formats);
        }
    }
    flush();
    if (!ending.isEmpty())
        marks->add(xAt(int(bytes.size())), ending == "\r\n" ? QString::fromUtf8("␍¬") : QString::fromUtf8("¬"), metrics);
    return marks;
}

int ShapedLine::indexOf(int byte) const {
    return int(std::lower_bound(m_bytes.begin(), m_bytes.end(), byte) - m_bytes.begin());
}

double ShapedLine::xAt(int byte) const {
    const QTextLine line = m_runs.front().layout->lineAt(0);
    return line.isValid() ? line.cursorToX(indexOf(byte)) : 0;
}

int ShapedLine::byteAt(double x) const {
    const QTextLine line = m_runs.front().layout->lineAt(0);
    return line.isValid() ? m_bytes[size_t(line.xToCursor(x))] : 0;
}

int ShapedLine::next(int byte) const {
    return m_bytes[size_t(m_runs.front().layout->nextCursorPosition(indexOf(byte)))];
}

int ShapedLine::previous(int byte) const {
    return m_bytes[size_t(m_runs.front().layout->previousCursorPosition(indexOf(byte)))];
}
