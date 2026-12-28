// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/maps/map_draw.h"

#include <QtCore/QHash>
#include <QtCore/QObject>
#include <QtCore/QSet>
#include <QtGui/QPainter>

#include <algorithm>

#include <cmath>

#include "mx/settings_keys.h"
#include "ui/kit/colors.h"
#include "ui/kit/draw.h"
#include "ui/kit/format.h"
#include "ui/pages/maps/map_words.h"
#include "ui/kit/scale.h"
#include "ui/pages/maps/map_clock.h"
#include "ui/pages/maps/map_words.h"

namespace mx::ui::mapdraw {

QColor Look::color() const { return mx::ui::color(colorKey); }

QRectF dot(QPainter *p, const QPointF &c, double size, const QColor &color, Shape shape)
{
    const double s = qMax(size, double(S(3)));
    const QRectF a(c.x() - s / 2, c.y() - s / 2, s, s);
    const double w = uiLine();
    p->save();
    const bool round = shape == Shape::Full || shape == Shape::Ring;
    p->setRenderHint(QPainter::Antialiasing, round);
    if (shape == Shape::Full || shape == Shape::Square || shape == Shape::Line) {
        p->setPen(Qt::NoPen);
        p->setBrush(color);
        round ? p->drawEllipse(a) : p->drawRect(a);
    } else {
        p->setPen(QPen(color, w));
        p->setBrush(Qt::NoBrush);
        const QRectF in = a.adjusted(w / 2, w / 2, -w / 2, -w / 2);
        round ? p->drawEllipse(in) : p->drawRect(in);
    }
    p->restore();
    return a;
}

QRectF node(QPainter *p, QList<MapHit> &hits, const QString &id, const QPointF &c, double size, const Look &look, TipFn tip)
{
    const QRectF a = dot(p, c, size, look.color(), look.shape);
    hits << MapHit{id, a, QString(), std::move(tip), look};
    return a;
}

QRectF mark(QPainter *p, QList<MapHit> &hits, const QPointF &c, double size, const Look &look)
{
    return node(p, hits, QString(), c, size, look);
}

void cell(QPainter *p, QList<MapHit> &hits, const QRectF &area, const Look &look, const QString &id, TipFn tip)
{
    const double side = qMin(area.width(), area.height());
    const bool ring = look.shape == Shape::Ring || look.shape == Shape::SquareRing;
    if (side < S(5) && ring) {
        // [maps-3] too small for a round or square ring: an outline all the same, so that it stays apart from a filled
        // cell as the legend says (a small window, 800 x 600)
        p->save();
        p->setBrush(Qt::NoBrush);
        p->setPen(QPen(look.color(), 1));
        p->drawRect(area.adjusted(0.5, 0.5, -0.5, -0.5));
        p->restore();
    } else if (look.shape == Shape::Square || look.shape == Shape::Line || side < S(5))
        p->fillRect(area, look.color());
    else
        dot(p, area.center(), side, look.color(), look.shape);
    hits << MapHit{id, area, QString(), std::move(tip), look};
}

void line(QPainter *p, QList<MapHit> &hits, const QPointF &from, const QPointF &to, const Look &look, Qt::PenStyle style, double alpha,
          double width)
{
    QColor c = look.color();
    if (alpha < 1.0) c.setAlphaF(float(qBound(0.0, alpha, 1.0)));
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    p->setPen(QPen(c, width > 0 ? width : double(uiLine()), style));
    p->drawLine(from, to);
    p->restore();
    MapHit h{QString(), QRectF(from, to).normalized(), QString(), {}, Look{look.colorKey, Shape::Line}};
    h.line = QLineF(from, to);
    hits << h;
}

QColor gridColor()
{
    // 45 % of mapIdle over the background: about as faint as the Graph window's grid in every theme, and a map key
    return draw::mix(mx::ui::color(keys::colors::MapIdle), mx::ui::color(keys::colors::GraphBackground), 0.55);
}

double sizeOf(qint64 value, qint64 most, double minPx, double maxPx)
{
    if (value <= 0 || most <= 0)
        return minPx;
    const double share = std::log1p(double(qMin(value, most))) / std::log1p(double(most));
    return minPx + (maxPx - minPx) * share;
}

double angleOf(const QByteArray &place, const QString &id, int skipBits)
{
    quint64 v = 0;
    if (place.size() >= 4) {
        for (int i = 0; i < 8; ++i)
            v = (v << 8) | (i < place.size() ? quint8(place.at(i)) : 0);
        v = skipBits >= 64 ? 0 : v << skipBits;
    } else {
        v = 1469598103934665603ull;           // FNV-1a: the same in every run, unlike qHash
        for (const char c : id.toUtf8())
            v = (v ^ quint8(c)) * 1099511628211ull;
        v ^= v >> 29;
        v *= 0xbf58476d1ce4e5b9ull;
    }
    return double(v >> 32) / 4294967296.0 * 2.0 * M_PI;
}

int sharedBits(const QByteArray &place)
{
    int n = 0;
    for (const char c : place) {
        const quint8 b = quint8(c);
        if (b == 0) {
            n += 8;
            continue;
        }
        for (int i = 7; i >= 0 && !(b >> i & 1); --i)
            ++n;
        break;
    }
    return n;
}

template<class F>
void Labels::forCells(const QRectF &a, F f)
{
    const int x0 = int(std::floor(a.left() / kCell)), x1 = int(std::floor(a.right() / kCell));
    const int y0 = int(std::floor(a.top() / kCell)), y1 = int(std::floor(a.bottom() / kCell));
    for (int x = x0; x <= x1; ++x)
        for (int y = y0; y <= y1; ++y) f((qint64(x) << 32) ^ quint32(y));
}

void Labels::note(const QRectF &area)
{
    const qsizetype i = m_used.size();
    m_used << area;
    forCells(area, [this, i](qint64 cell) { m_cells[cell] << i; });
}

bool Labels::isFree(const QRectF &a, const QRectF &own) const
{
    bool free = true;
    forCells(a, [&](qint64 cell) {
        if (!free) return;
        const auto it = m_cells.constFind(cell);
        if (it == m_cells.cend()) return;
        for (const qsizetype i : it.value())
            if (const QRectF &u = m_used.at(i); u.intersects(a) && u != own) {
                free = false;
                return;
            }
    });
    return free;
}

void Labels::line(const QLineF &l)
{
    const qsizetype i = m_lines.size();
    m_lines << l;
    // the cells along the line (a long line is in many cells, a label looks only at its own)
    const double len = l.length();
    const int steps = qMax(1, int(len / (kCell / 2)));
    QSet<qint64> cells;
    for (int k = 0; k <= steps; ++k) {
        const QPointF p = l.pointAt(double(k) / steps);
        forCells(QRectF(p, QSizeF(0, 0)).adjusted(-kCell / 2.0, -kCell / 2.0, kCell / 2.0, kCell / 2.0), [&](qint64 c) { cells << c; });
    }
    for (const qint64 c : std::as_const(cells)) m_lineCells[c] << i;
}

bool Labels::crossesLine(const QRectF &a) const
{
    bool crosses = false;
    forCells(a, [&](qint64 cell) {
        if (crosses) return;
        const auto it = m_lineCells.constFind(cell);
        if (it == m_lineCells.cend()) return;
        for (const qsizetype i : it.value()) {
            const QLineF &l = m_lines.at(i);
            if (a.contains(l.p1()) || a.contains(l.p2())) { crosses = true; return; }
            const QLineF sides[] = {{a.topLeft(), a.topRight()}, {a.topRight(), a.bottomRight()}, {a.bottomRight(), a.bottomLeft()}, {a.bottomLeft(), a.topLeft()}};
            for (const QLineF &s : sides)
                if (l.intersects(s) == QLineF::BoundedIntersection) { crosses = true; return; }
        }
    });
    return crosses;
}

bool Labels::put(const QRectF &d, const QString &text, const QColor &color)
{
    if (text.isEmpty())
        return false;
    const QFontMetrics fm(m_p->font());
    const double w = fm.horizontalAdvance(text) + S(2), h = fm.height();
    const QPointF spots[] = {
        {d.center().x() - w / 2, d.bottom() + S(1)}, {d.center().x() - w / 2, d.top() - S(1) - h},
        {d.right() + S(3), d.center().y() - h / 2},  {d.left() - S(3) - w, d.center().y() - h / 2},
    };
    // the first place no line crosses, else the first place at all
    const QPointF *at = nullptr;
    for (const bool lines : {true, false}) {
        for (const QPointF &s : spots) {
            const QRectF a(s, QSizeF(w, h));
            if (QRectF(m_bounds).contains(a) && isFree(a, d) && (!lines || !crossesLine(a))) {
                at = &s;
                break;
            }
        }
        if (at || m_lines.isEmpty()) break;
    }
    for (const QPointF &s : spots) {
        const QRectF a(s, QSizeF(w, h));
        if (&s != at)
            continue;
        if (m_opaque) m_p->fillRect(a, mx::ui::color(keys::colors::GraphBackground));
        m_p->setPen(color);
        draw::text(m_p, a.toAlignedRect(), Qt::AlignHCenter, text);
        note(a);
        return true;
    }
    return false;
}

Sum sumOf(const QList<qint64> &values, int lastSteps)
{
    Sum s;
    const qsizetype from = lastSteps < 0 ? 0 : qMax<qsizetype>(0, values.size() - lastSteps);
    for (qsizetype i = from; i < values.size(); ++i) {
        if (values.at(i) < 0) continue;      // the network was off
        s.sum += values.at(i);
        ++s.steps;
    }
    return s;
}

int labelStep(double most, double spanPx, double labelPx)
{
    int step = 1;
    if (most <= 0 || spanPx <= 0) return step;
    while (step < (1 << 20) && spanPx * step / most < labelPx) step *= 2;
    return step;
}

qint64 timeStepMs(qint64 lastMs, int widthPx, int pitchPx, qint64 leastMs)
{
    return qMax<qint64>(leastMs, niceMax(qMax<qint64>(1, lastMs * pitchPx / qMax(1, widthPx))));
}

QString secondsLabel(qint64 ms, qint64 stepMs)
{
    return mapclock::secondsText(ms, stepMs % 1000 ? 1 : 0);
}

QList<qint64> decades(qint64 most)
{
    QList<qint64> l;
    for (qint64 d = 1; d <= most && d > 0; d *= 10) {
        l << d;
        if (d > Q_INT64_C(100000000000000000)) break;
    }
    return l;
}

bool Spacer::fits(double at, double size)
{
    const double start = m_down ? at + size : at, end = m_down ? at : at + size;
    if (m_any && (m_down ? start > m_end - m_gap : start < m_end + m_gap)) return false;
    m_any = true;
    m_end = end;
    return true;
}

qint64 niceMax(qint64 v)
{
    for (qint64 mag = 1; mag < Q_INT64_C(1000000000000000000); mag *= 10)
        for (int m : {1, 2, 5})
            if (mag * m >= v)
                return mag * m;
    return v;
}

void bars(QPainter *p, const QRect &r, const QList<Bar> &rows, bool sideBySide, QList<MapHit> *hits)
{
    if (rows.isEmpty())
        return;
    const QFontMetrics fm(p->font());
    int labelW = 0, numberW = 0;
    qint64 most = 1;
    for (const Bar &b : rows) {
        labelW = qMax(labelW, fm.horizontalAdvance(b.label));
        qint64 sum = 0;
        for (const qint64 v : b.values) {
            sum += v;
            if (sideBySide) {
                most = qMax(most, v);
                numberW = qMax(numberW, fm.horizontalAdvance(fmt::number(v)));
            }
        }
        if (!sideBySide) {
            most = qMax(most, sum);
            numberW = qMax(numberW, fm.horizontalAdvance(fmt::number(sum)));
        }
    }
    labelW = qMin(labelW, r.width() * 2 / 5);
    int lines = 1;
    if (sideBySide)
        for (const Bar &b : rows)
            lines = qMax(lines, int(b.values.size()));
    // below this height the rows at the end are left out: a bar that cannot be read says nothing. [maps-618] F-4: what
    // is left out is said in the last row: "and 12 more"
    const int least = qMax(fm.height(), lines * (S(5) + uiLine()));
    const int room = qMax(1, (r.height() - S(4)) / least);
    const int shown = int(rows.size()) <= room ? int(rows.size()) : room - 1;
    const int pitch = qBound(least, (r.height() - S(4)) / qMax(1, shown + (shown < rows.size() ? 1 : 0)), qMax(least, lines * S(14)));
    // [maps-618] B7 bars side by side too thin for a number each (a small window): the numbers of a row on one line,
    // one after the other in the colours of their bars, as long as the row has the height of a line. Else (no room at
    // all) the tip and the description for a screen reader carry them
    const int thin = (pitch - uiLine() * (lines + 1)) / lines;
    const bool stacked = lines == 1 || thin + uiLine() >= fm.height();   // a number beside each bar: they do not overlap
    const bool oneLine = sideBySide && !stacked && pitch >= fm.height();
    const int gap = S(6);
    const int numbersW = oneLine ? lines * numberW + (lines - 1) * gap : numberW;
    // [maps-3] the three strokes after an open bar have their room before the numbers: the longest bar keeps them apart
    const bool open = !sideBySide && std::any_of(rows.cbegin(), rows.cend(), [](const Bar &b) { return b.openEnd; });
    const int numbers = r.right() - S(6) - numbersW - S(4);   // the numbers begin S(4) after it
    const int left = r.left() + S(4) + labelW + S(6), right = numbers - (open ? S(10) : 0);
    if (shown < rows.size()) {
        p->setPen(color(keys::colors::MapIdle));
        //: a picture with too little room for every row. %n: how many are left out
        const QString more = MapWords::tr("and %n more", nullptr, int(rows.size()) - shown);
        const QRect line(r.left() + S(4), r.top() + S(2) + shown * pitch, r.width() - S(8), pitch);
        draw::text(p, line, Qt::AlignLeft, more);
        if (hits) *hits << MapHit{QString(), QRectF(line), more, {}, {}};   // also for the mouse and a screen reader
    }
    for (int i = 0; i < shown; ++i) {
        const Bar &b = rows.at(i);
        const QRect row(r.left(), r.top() + S(2) + i * pitch, r.width(), pitch);
        p->setPen(color(keys::colors::GraphText));
        draw::text(p, QRect(r.left() + S(4), row.top(), labelW, row.height()), Qt::AlignRight, fmt::elide(b.label, fm, labelW));
        const int span = qMax(1, right - left);
        if (sideBySide) {
            const int h = (pitch - uiLine() * (lines + 1)) / lines;
            for (int k = 0; k < b.values.size(); ++k) {
                const QColor c = color(b.colorKeys.value(k));
                const QRect bar(left, row.top() + uiLine() + k * (h + uiLine()), int(double(b.values.at(k)) / most * span), h);
                p->fillRect(bar, c);
                p->setPen(c);
                if (oneLine)   // the k-th number of the line, each in a column of the widest
                    draw::text(p, QRect(numbers + S(4) + k * (numberW + gap), row.top(), numberW + S(4), row.height()), Qt::AlignRight, fmt::number(b.values.at(k)));
                else if (stacked || b.values.size() == 1)
                    draw::text(p, QRect(numbers + S(4), bar.top() - S(2), numberW + S(4), h + S(4)), Qt::AlignRight, fmt::number(b.values.at(k)));
            }
        } else {
            int x = left;
            qint64 sum = 0;
            const int h = qMax(S(5), pitch - S(4));
            for (int k = 0; k < b.values.size(); ++k) {
                sum += b.values.at(k);
                const int end = left + int(double(sum) / most * span);
                p->fillRect(QRect(x, row.top() + (pitch - h) / 2, end - x, h), color(b.colorKeys.value(k)));
                x = end;
            }
            if (b.openEnd)
                for (int k = 1; k <= 3; ++k)
                    p->fillRect(QRect(x + k * S(3), row.top() + (pitch - h) / 2, S(1), h), color(b.colorKeys.value(b.values.size() - 1)));
            p->setPen(color(keys::colors::GraphText));
            draw::text(p, QRect(numbers + S(4), row.top(), numberW + S(4), row.height()), Qt::AlignRight, fmt::number(sum));
        }
        if (hits)
            *hits << MapHit{b.id, QRectF(row), b.tip.isEmpty() && !b.makeTip ? b.label : b.tip, b.makeTip, {}};
    }
}

void history(QPainter *p, const QRect &r, const MapHistory &h, const QList<Series> &series)
{
    const QFontMetrics fm(p->font());
    qint64 most = 1;
    int length = 0;
    for (const Series &s : series) {
        const QList<qint64> v = h.series.value(s.key);
        length = qMax(length, int(v.size()));
        for (const qint64 x : v)
            most = qMax(most, s.scale > 0 ? qint64(x * s.scale) : x);
    }
    most = niceMax(most);
    const int axisW = fm.horizontalAdvance(fmt::number(most)) + S(6);
    const QRect plot(r.left() + axisW, r.top() + S(6), r.width() - axisW - S(6), r.height() - S(8) - fm.height());
    if (plot.width() < S(20) || plot.height() < S(10))
        return;
    for (int i = 0; i <= 2; ++i) {
        const int y = plot.bottom() - i * (plot.height() - 1) / 2;
        p->setPen(QPen(gridColor(), uiLine()));
        p->drawLine(plot.left(), y, plot.right(), y);
        p->setPen(color(keys::colors::GraphText));
        draw::text(p, QRect(r.left(), y - fm.height() / 2, axisW - S(4), fm.height()), Qt::AlignRight, fmt::number(most * i / 2));
    }
    const QRect under(plot.left(), plot.bottom() + S(1), plot.width(), fm.height());
    draw::text(p, under, Qt::AlignLeft, words::hourAgo());
    draw::text(p, under, Qt::AlignRight, words::chartNow());
    // [maps-3] L1: one hour in the steps of this history (360 of 10 s), not a copy of the hub's number
    const int full = qMax(2, int(3600000 / qMax(1, h.stepMs)));
    p->save();
    p->setRenderHint(QPainter::Antialiasing, true);
    p->setClipRect(plot.adjusted(0, -S(1), 0, S(1)));
    for (const Series &s : series) {
        const QList<qint64> all = h.series.value(s.key);
        const QList<qint64> v = all.size() > full ? all.mid(all.size() - full) : all;
        p->setPen(QPen(color(s.colorKey), qMax(1, S(1))));
        QPointF last;
        bool have = false;
        for (int i = 0; i < v.size(); ++i) {
            if (v.at(i) < 0) {
                have = false;
                continue;
            }
            const double value = s.scale > 0 ? v.at(i) * s.scale : double(v.at(i));
            const QPointF at(plot.right() - double(v.size() - 1 - i) / (full - 1) * (plot.width() - 1),
                             plot.bottom() - value / most * (plot.height() - 1));
            if (have)
                p->drawLine(last, at);
            last = at;
            have = true;
        }
    }
    p->restore();
}

} // namespace mx::ui::mapdraw
