// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-3] Tests of a map's picture (tst_map_*): what the painter drew, read back from the canvas.
//
// Every mark a view draws through mapdraw::node(), mark(), cell() or line() is noted in the canvas's hits with its Look
// (colour key and shape), in the order it was drawn. With these a test asks, without counting pixels by hand:
// * marks()/nodes()/markOf(): what was drawn, which node has which look;
// * legendLies(): every look of the picture is in the legend and every entry of the legend is in the picture;
// * pixelsLie(): the middle pixel of each filled mark (Full, Square) that nothing drawn later covers (a mark, or a line
//   through it) has the colour of its key, so a look that is noted right but drawn wrong is found too;
// * orderLies(): the order of every picture, lines first, then the dots: no line is drawn over a filled dot;
// * probeColors(): one colour per map key that no theme has, so that two keys with the same default (mapYou and
//   mapWaiting) are told apart;
// * the fixed clock: mx::ui::mapclock::setWallForTests().
// Each check returns what is wrong as text (empty: all right), for QVERIFY2(x.isEmpty(), qPrintable(x)).
#pragma once

#include <QtCore/QLineF>
#include <QtCore/QSet>
#include <QtCore/QStringList>

#include <algorithm>
#include <QtGui/QGuiApplication>
#include <QtGui/QImage>
#include <QtGui/QScreen>

#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_clock.h"
#include "ui/kit/scale.h"
#include "ui/pages/maps/map_pane.h"

namespace maptest {

// [mac-617] why the program never shows this interface scale on this screen (applyUiScale takes the largest that fits the
// work area, maxScaleFor: the arm64 Mac runners' 1024x677 gets at most 125 %), empty where it does. Only with a real
// screen: the offscreen platform has none, and the rows are run at every scale there
inline QString scaleNotUsedHere(double scale)
{
    if (QGuiApplication::platformName() == QLatin1String("offscreen") || !QGuiApplication::primaryScreen()) return {};
    const double fit = mx::ui::maxScaleFor(nullptr);
    if (scale <= fit + 1e-6) return {};
    const QRect a = QGuiApplication::primaryScreen()->availableGeometry();
    return QStringLiteral("the program does not use %1 %% on this %2x%3 work area (at most %4 %%, applyUiScale)")
        .arg(qRound(scale * 100)).arg(a.width()).arg(a.height()).arg(qRound(fit * 100));
}

using mx::ui::MapCanvas;
using mx::ui::MapHit;
using mx::ui::mapdraw::Look;
using mx::ui::mapdraw::Shape;

inline QString shapeName(Shape s)
{
    switch (s) {
    case Shape::Full: return QStringLiteral("Full");
    case Shape::Ring: return QStringLiteral("Ring");
    case Shape::Square: return QStringLiteral("Square");
    case Shape::SquareRing: return QStringLiteral("SquareRing");
    case Shape::Line: return QStringLiteral("Line");
    }
    return QString();
}
inline QString lookName(const Look &l) { return QStringLiteral("%1 %2").arg(QString(l.colorKey), shapeName(l.shape)); }

// what was drawn with a look, in drawing order (zones, bars and areas only for the mouse are left out)
inline QList<MapHit> marks(MapCanvas *c)
{
    QList<MapHit> l;
    for (const MapHit &h : c->hits())
        if (h.look.isMark()) l << h;
    return l;
}
// the marks that are nodes (they have an id: a row of the list, a click selects it)
inline QList<MapHit> nodes(MapCanvas *c)
{
    QList<MapHit> l;
    for (const MapHit &h : marks(c))
        if (!h.id.isEmpty()) l << h;
    return l;
}
// inside the canvas: the area of a mark (a line: both of its ends; a straight line has no area)
inline bool inside(const QRectF &all, const MapHit &h)
{
    if (h.look.shape == Shape::Line) return all.adjusted(-0.5, -0.5, 0.5, 0.5).contains(h.area.topLeft()) && all.adjusted(-0.5, -0.5, 0.5, 0.5).contains(h.area.bottomRight());
    return all.contains(h.area);
}
// the last mark of a node (null: not drawn)
inline const MapHit *markOf(MapCanvas *c, const QString &id)
{
    const QList<MapHit> &h = c->hits();
    for (qsizetype i = h.size() - 1; i >= 0; --i)
        if (h.at(i).id == id && h.at(i).look.isMark()) return &h.at(i);
    return nullptr;
}
inline QSet<QString> looksOf(MapCanvas *c, bool withLines = true)
{
    QSet<QString> s;
    for (const MapHit &h : marks(c))
        if (withLines || h.look.shape != Shape::Line) s << lookName(h.look);
    return s;
}
inline QSet<QString> looksOf(const mx::ui::MapPane *pane)
{
    QSet<QString> s;
    for (const mx::ui::LegendEntry &e : pane->legend()) s << lookName(Look{QLatin1StringView(e.colorKey.toLatin1()), e.shape});
    return s;
}
inline QString legendEntryName(const mx::ui::LegendEntry &e)
{
    return QStringLiteral("%1 %2").arg(e.colorKey, shapeName(e.shape));
}

// the legend and the picture say the same: a look drawn but not explained, or explained but not drawn, is a lie.
// `notDrawn`: legend entries that may be missing from this picture (a state the data has not now); `quiet`: looks drawn
// that need no entry (the centre "You", grey labels)
inline QString legendLies(MapCanvas *c, const mx::ui::MapPane *pane, const QSet<QString> &notDrawn = {}, const QSet<QString> &quiet = {})
{
    QSet<QString> legend;
    for (const mx::ui::LegendEntry &e : pane->legend()) legend << legendEntryName(e);
    QSet<QString> drawn = looksOf(c);
    QStringList wrong;
    for (const QString &d : std::as_const(drawn))
        if (!legend.contains(d) && !quiet.contains(d)) wrong << QStringLiteral("drawn, not in the legend: ") + d;
    for (const QString &e : std::as_const(legend))
        if (!drawn.contains(e) && !notDrawn.contains(e)) wrong << QStringLiteral("in the legend, not drawn: ") + e;
    wrong.sort();
    return wrong.join(QStringLiteral("; "));
}

// [maps-3] whether a line passes within `within` px of a point (a pen of 2 px and its antialiasing)
inline bool passes(const MapHit &line, const QPointF &p, double within = 2.5)
{
    const QLineF &l = line.line;
    const QPointF d = l.p2() - l.p1();
    const double len2 = d.x() * d.x() + d.y() * d.y();
    const double t = len2 > 0 ? qBound(0.0, ((p.x() - l.x1()) * d.x() + (p.y() - l.y1()) * d.y()) / len2, 1.0) : 0.0;
    return QLineF(p, l.p1() + t * d).length() <= within;
}
// a mark drawn after mark i covers the middle of it: another dot over it, or a line through it
inline bool coveredLater(const QList<MapHit> &m, int i)
{
    const QPointF mid = m.at(i).area.center();
    for (int k = i + 1; k < m.size(); ++k)
        if (m.at(k).look.shape == Shape::Line ? passes(m.at(k), mid) : m.at(k).area.adjusted(-1, -1, 1, 1).contains(mid)) return true;
    return false;
}

// lines first, then the dots (every picture: links, dots, labels): a line drawn after a filled dot and through its
// middle is listed (at most `most`)
inline QString orderLies(MapCanvas *c, int most = 5)
{
    const QList<MapHit> m = marks(c);
    QStringList wrong;
    for (int i = 0; i < m.size() && wrong.size() < most; ++i) {
        const MapHit &h = m.at(i);
        // a dot, or a square that is a node (the cells of a chart lie beside its lines, not under them)
        if (!(h.look.shape == Shape::Full || (h.look.shape == Shape::Square && !h.id.isEmpty())) || h.area.width() < 3 || h.area.height() < 3) continue;
        for (int k = i + 1; k < m.size(); ++k)
            if (m.at(k).look.shape == Shape::Line && passes(m.at(k), h.area.center())) {
                wrong << QStringLiteral("%1 at %2,%3 is crossed by a line drawn after it (%4)")
                             .arg(h.id.isEmpty() ? QStringLiteral("a mark") : h.id, QString::number(h.area.center().x()), QString::number(h.area.center().y()),
                                  lookName(m.at(k).look));
                break;
            }
    }
    return wrong.join(QStringLiteral("; "));
}

// the middle pixel of every filled mark that nothing drawn later covers has the colour of its key, and no line is drawn
// over a dot (orderLies; at most `most` errors listed). `checked` is set to how many marks were compared, so that a test
// sees the check did something
inline QString pixelsLie(MapCanvas *c, int *checked = nullptr, int most = 5)
{
    const QList<MapHit> m = marks(c);
    const QImage img = c->picture().toImage();
    const qreal ratio = c->picture().devicePixelRatio();
    QStringList wrong;
    int n = 0;
    for (int i = 0; i < m.size(); ++i) {
        const MapHit &h = m.at(i);
        if (h.look.shape != Shape::Full && h.look.shape != Shape::Square) continue;
        if (h.area.width() < 3 || h.area.height() < 3) continue;
        const QPointF mid = h.area.center();
        if (coveredLater(m, i)) continue;
        const QPoint px = (mid * ratio).toPoint();
        if (!img.rect().contains(px)) continue;
        ++n;
        const QColor got = img.pixelColor(px), want = h.look.color();
        if (qAbs(got.red() - want.red()) + qAbs(got.green() - want.green()) + qAbs(got.blue() - want.blue()) > 12 && wrong.size() < most)
            wrong << QStringLiteral("%1 at %2,%3: %4 instead of %5 (%6)")
                         .arg(h.id.isEmpty() ? QStringLiteral("a mark") : h.id, QString::number(px.x()), QString::number(px.y()), got.name(), want.name(),
                              lookName(h.look));
    }
    if (checked) *checked = n;
    if (const QString order = orderLies(c, most); !order.isEmpty()) wrong << order;
    return wrong.join(QStringLiteral("; "));
}

// one colour per map key that no theme uses (the keys with equal defaults become different)
inline QHash<QString, QString> probeColors()
{
    namespace k = mx::keys::colors;
    return {{QString(k::MapGood), QStringLiteral("#11ee22")},   {QString(k::MapKnown), QStringLiteral("#2244ee")},
            {QString(k::MapWaiting), QStringLiteral("#eedd11")}, {QString(k::MapBad), QStringLiteral("#ee1133")},
            {QString(k::MapIdle), QStringLiteral("#777779")},    {QString(k::MapYou), QStringLiteral("#ffaa01")},
            {QString(k::MapThey), QStringLiteral("#11eeee")},    {QString(k::MapTarget), QStringLiteral("#01ccaa")},
            {QString(k::MapRelayed), QStringLiteral("#ee7711")}, {QString(k::MapFound), QStringLiteral("#dd11dd")},
            {QString(k::MapBusy), QStringLiteral("#991199")}};
}
inline void setProbeColors(mx::Settings *s)
{
    const QHash<QString, QString> p = probeColors();
    for (auto i = p.cbegin(); i != p.cend(); ++i) s->setValue(i.key(), i.value());
}
inline void clearProbeColors(mx::Settings *s)
{
    const QHash<QString, QString> p = probeColors();
    for (auto i = p.cbegin(); i != p.cend(); ++i) s->resetToDefaults(i.key());
    // and not the user's own any more: the next theme brings its colours (the theme manager noted them as own)
    QStringList own = s->value(QString(mx::keys::ui::ThemeOwn)).toStringList();
    own.erase(std::remove_if(own.begin(), own.end(), [&p](const QString &k) { return p.contains(k); }), own.end());
    s->setValue(QString(mx::keys::ui::ThemeOwn), own);
}

// [maps-3] what ageText() must say `s` seconds after (the rule of map_clock.h, written again here on purpose: the test
// is the second statement of it): "just now" below 5 s, seconds in steps of 5, then one unit only
inline QString agoWords(qint64 s)
{
    if (s < 5) return QStringLiteral("just now");
    if (s < 60) return QStringLiteral("%1 s ago").arg(s / 5 * 5);
    if (s < 3600) return QStringLiteral("%1 min ago").arg(s / 60);
    if (s < 86400) return QStringLiteral("%1 h ago").arg(s / 3600);
    return QStringLiteral("%1 d ago").arg(s / 86400);
}

// a fixed wall clock for the life of a scope; at its end the clock of before again (the real one, or the fixed clock of
// a scope around it: a suite can fix its clock for every row)
struct FixedClock {
    explicit FixedClock(qint64 ms) : m_before(current()) { set(ms); }
    ~FixedClock() { set(m_before); }
    FixedClock(const FixedClock &) = delete;
    FixedClock &operator=(const FixedClock &) = delete;
    void set(qint64 ms) const
    {
        current() = ms;
        mx::ui::mapclock::setWallForTests(ms);
    }
    static qint64 &current()
    {
        static qint64 c = 0;
        return c;
    }
    qint64 m_before;
};

} // namespace maptest
