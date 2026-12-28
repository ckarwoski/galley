#pragma once

#include <QColor>
#include <QFont>
#include <QTextLayout>
#include <array>
#include <memory>
#include <vector>

#include "highlighter.h"

// How text is drawn: the font, sized so that one character is a whole number
// of device pixels wide, and what follows from it.
struct TypeMetrics {
    QFont font;
    double cell = 8;      // width of one character
    double height = 18;   // line height
    double baseline = 0;  // top of the text inside the line
    double ascent = 0;    // from there to where the letters stand
    double pixel = 1;     // one device pixel
    int tabSize = 4;

    static TypeMetrics make(const QString &family, double size, double lineHeight, bool ligatures, double ratio, int tabSize);
    double snap(double value) const { return std::round(value / pixel) * pixel; }
};

// Where the rows of a line begin when it is wrapped at this many cells: after
// spaces, or anywhere between characters when a word is longer than a row. It
// goes by what characters ought to be as wide as, which is far quicker than
// shaping them and tells the same every time.
std::vector<int> wrapLine(const QByteArray &line, int columns, int tabSize);

// A line's bytes laid out by the shaper, with the way from byte to x and back.
using StyleColors = std::array<QColor, TextStyle::Wrong + 1>;

class ShapedLine {
public:
    ShapedLine(const QByteArray &bytes, const TypeMetrics &metrics, const StyledLine *styles = nullptr,
               const StyleColors *colors = nullptr);
    // Lays text out on a grid of one cell per byte, for lines too long to
    // shape: any part of one can be placed without looking at the rest.
    static std::shared_ptr<ShapedLine> grid(const QByteArray &bytes, const TypeMetrics &metrics);

    // Marks to draw over a line for what can't be seen in it: spaces, tabs,
    // characters without width, and the line ending when there is one. They
    // go where the line has them, so showing them moves nothing. Without a
    // line, the bytes are on a grid.
    static std::shared_ptr<ShapedLine> invisibles(const QByteArray &bytes, const QByteArray &ending, const ShapedLine *line,
                                                  const TypeMetrics &metrics, const QColor &hidden);

    double xAt(int byte) const;
    int byteAt(double x) const;
    int next(int byte) const;
    int previous(int byte) const;
    double width() const { return m_width; }

    struct Run {
        double x;
        std::unique_ptr<QTextLayout> layout;
    };
    const std::vector<Run> &runs() const { return m_runs; }

private:
    ShapedLine() = default;
    void add(double x, const QString &text, const TypeMetrics &metrics, const QList<QTextLayout::FormatRange> &formats = {});
    int indexOf(int byte) const;

    std::vector<Run> m_runs;
    std::vector<int> m_bytes; // the byte each UTF-16 unit starts at, and the end
    double m_width = 0;
};
