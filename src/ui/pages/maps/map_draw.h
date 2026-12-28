// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] What the maps draw with: dots, labels that keep out of each other's way, bars and lines over the last hour.
// All sizes are device pixels made with S(); all colours are colour settings, so every theme works.
//
// [maps-3] A view draws the things of its map with the helpers that take a Look (node, mark, cell, line): they paint and
// note the hit with its mark in one call, so a test sees what was drawn (MapHit::look) and a tool tip is made only when
// the mouse rests on it. The axes (labelStep, timeStepMs, Spacer) and the sums over the history (sumOf) are here once.
// Colours: the states of a map are colors/map* keys (settings_keys.h), the grid is gridColor() (mapIdle, faint), the
// words GraphText on GraphBackground.
#pragma once

#include <QtCore/QHash>
#include <QtCore/QLine>
#include <QtCore/QList>
#include <QtCore/QPointF>
#include <QtCore/QRect>
#include <QtCore/QStringList>
#include <QtGui/QColor>

#include <functional>
#include <type_traits>

#include "mx/network_map.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_look.h"

class QPainter;

namespace mx::ui::mapdraw {

// one dot of `size` px around c; returns its area (a view that has moved onto the base draws with node() or mark())
QRectF dot(QPainter *p, const QPointF &c, double size, const QColor &color, Shape shape = Shape::Full);

// [maps-3] what a view draws, painted and noted together
using TipFn = std::function<QString()>;   // the tool tip, made on hover: capture copies (a MapNode is cheap to copy)
// a node of the map: its dot, and a hit with its id, its look and its tip. Returns the dot's area
QRectF node(QPainter *p, QList<MapHit> &hits, const QString &id, const QPointF &c, double size, const Look &look, TipFn tip = {});
// a dot that is no row and has no tip of its own (a contact over the limit of the map): only noted as a mark
QRectF mark(QPainter *p, QList<MapHit> &hits, const QPointF &c, double size, const Look &look);
// a cell of a table: filled for Square (and when too small for a shape), else a dot of the cell's size in it
void cell(QPainter *p, QList<MapHit> &hits, const QRectF &area, const Look &look, const QString &id = {}, TipFn tip = {});
// a line between two places (a link); `alpha` < 1 lets the dots show through; `width` in pixels, 0 = uiLine()
void line(QPainter *p, QList<MapHit> &hits, const QPointF &from, const QPointF &to, const Look &look,
          Qt::PenStyle style = Qt::SolidLine, double alpha = 1.0, double width = 0);
// [maps-3] the colour of a grid or an axis line: mapIdle, faint on the picture's background (no key of the Graph window)
QColor gridColor();

// the size of a dot for a number others claim: between minPx and maxPx, logarithmic, never larger however wild the claim
double sizeOf(qint64 value, qint64 most, double minPx, double maxPx);
// an angle (radians) that stays the same while the node is there: from its place (bits `skipBits` on), else from its id
double angleOf(const QByteArray &place, const QString &id, int skipBits = 0);
// how many leading bits of `place` (a distance) are 0: the bits shared with the target
int sharedBits(const QByteArray &place);

// Labels in the order they are given: the most important first. One that would cover another or leave the picture is
// left out (the tool tip has every name). [maps-3] Labels are drawn last and over the lines: a label is opaque (the
// picture's background behind its words, so no line crosses them), and every dot it must not hide is block()ed first.
// `opaque` = false: the words alone, for a picture with more dots than can be kept free (the DHT ring)
class Labels {
public:
    Labels(QPainter *p, const QRect &bounds, bool opaque = true) : m_p(p), m_bounds(bounds), m_opaque(opaque) {}
    void block(const QRectF &area) { note(area); }              // a dot no label may cover
    // [maps-618] B7 a line of a node that gets a label (its links): a label takes a place no such line crosses, and only
    // when there is none, one that a line crosses (a label is never lost to a line)
    void line(const QLineF &l);
    bool put(const QRectF &dotArea, const QString &text, const QColor &color);

private:
    // [maps-3] what is used, by cells of kCell pixels: a label is checked against its neighbours only (2,000 dots with
    // their labels: 4 ms instead of 100)
    static constexpr int kCell = 48;
    void note(const QRectF &area);
    bool isFree(const QRectF &area, const QRectF &own) const;
    bool crossesLine(const QRectF &area) const;
    template<class F>
    static void forCells(const QRectF &area, F f);
    QPainter *m_p;
    QRect m_bounds;
    bool m_opaque;
    QList<QRectF> m_used;
    QHash<qint64, QList<qsizetype>> m_cells;
    QList<QLineF> m_lines;
    QHash<qint64, QList<qsizetype>> m_lineCells;
};

// horizontal bars, one row per entry: the label at the left, the numbers at the right
struct Bar {
    QString label, id, tip;
    QList<qint64> values;         // stacked, or one below the other (sideBySide)
    QStringList colorKeys;        // one per value
    bool openEnd = false;         // there may be more (a limit was reached)
    TipFn makeTip = {};           // [maps-3] instead of tip: made when the mouse rests on the row
};
void bars(QPainter *p, const QRect &r, const QList<Bar> &rows, bool sideBySide, QList<MapHit> *hits);

// counters over the last hour (MapHistory), the newest at the right; -1 (the network was off) is a gap
struct Series {
    QString colorKey;
    double scale = 0;             // each value is shown times this (6 with a step of 10 s: per minute); 0 = as it is
    int key = 0;                  // [maps-3] MapCounter::key: int(<network>map::Counter)
};
// a series of a typed counter: series(kadmap::Counter::Lookups, colors::MapGood)
template<class E>
Series series(E key, const QString &colorKey, double scale = 0)
{
    static_assert(std::is_enum_v<E>, "a counter is named by the Counter of its network");
    Series s;
    s.key = int(key);
    s.colorKey = colorKey;
    s.scale = scale;
    return s;
}
// the last hour: as many steps as an hour has at h.stepMs; older values are left out
void history(QPainter *p, const QRect &r, const MapHistory &h, const QList<Series> &series);

// [maps-3] a sum over the history, the ONE handling of gaps: a -1 (the network was off) adds nothing and is no time
struct Sum {
    qint64 sum = 0;
    int steps = 0;                // the steps that had a value
    // per minute over the steps that had a value; 0 without any
    double perMinute(int stepMs) const { return steps > 0 && stepMs > 0 ? double(sum) * 60000.0 / (double(steps) * stepMs) : 0; }
};
// the last `lastSteps` values (all: -1)
Sum sumOf(const QList<qint64> &values, int lastSteps = -1);

// a rounded-up end of an axis (1, 2, 5, 10, 20 ...)
qint64 niceMax(qint64 v);

// [maps-3] axes
// every how many units a label goes on an axis from 0 to `most` units over `spanPx` px, so that labels `labelPx` apart
// fit: 1, 2, 4, 8 ... (bits, levels)
int labelStep(double most, double spanPx, double labelPx);
// the step of a time axis of `lastMs` over `widthPx` px: a label about every `pitchPx` px, a niceMax() of ms, at least
// `leastMs`
qint64 timeStepMs(qint64 lastMs, int widthPx, int pitchPx, qint64 leastMs = 200);
// a label of that axis: "2 s", or "1.5 s" when the step is not whole seconds (the locale's decimal point)
QString secondsLabel(qint64 ms, qint64 stepMs);
// the powers of ten from 1 up to `most` (the decades of a log axis)
QList<qint64> decades(qint64 most);
// labels along one axis that do not touch: fits(at, size) is true, and keeps the place, when this label leaves `gap`
// px to the one kept before (the positions must grow, or all shrink: give `down` = true)
class Spacer {
public:
    explicit Spacer(double gap, bool down = false) : m_gap(gap), m_down(down) {}
    bool fits(double at, double size);

private:
    double m_gap;
    bool m_down;
    bool m_any = false;
    double m_end = 0;
};

} // namespace mx::ui::mapdraw
