#include "fonts.h"

#include <QFontDatabase>
#include <QRawFont>
#include <algorithm>
#include <cmath>

bool Fonts::isMonospace(const QFont &font) {
    QFont large = font;
    large.setPixelSize(100);
    const QRawFont raw = QRawFont::fromFont(large);
    const QList<quint32> glyphs = raw.glyphIndexesForString("iMW0.");
    if (glyphs.isEmpty() || glyphs.contains(0u)) // 0 is a character it doesn't have
        return false;
    const QList<QPointF> advances = raw.advancesForGlyphIndexes(glyphs);
    return !advances.isEmpty() && advances[0].x() > 0
           && std::all_of(advances.begin(), advances.end(),
                          [&](const QPointF &advance) { return std::abs(advance.x() - advances[0].x()) < 0.01; });
}

QStringList Fonts::monospace() {
    QStringList found;
    for (const QString &family : QFontDatabase::families()) {
        // "Monospace" is no font, but the name of the desktop's choice of one.
        if (QFontDatabase::isPrivateFamily(family) || family.compare("monospace", Qt::CaseInsensitive) == 0)
            continue;
        auto known = m_known.constFind(family);
        if (known == m_known.cend())
            known = m_known.insert(family, isMonospace(QFont(family)));
        if (*known)
            found << family;
    }
    return found;
}
