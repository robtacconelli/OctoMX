// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] A pane of a network's map that is drawn by a function and knows what is where.
//
// The painter draws the whole picture and names the areas of what it drew (MapHit). The canvas keeps the picture: it is
// drawn again after refresh(), a new size, theme or font, never because the mouse moves. The selected node gets a ring on
// top. Nothing moves by itself: a node's place comes from its id or place, never from its row number.
//
// [maps-3] The sentence instead of the picture, the one rule (network_view.h): the frame's sentence ("Kad is switched
// off.", setFrame) covers the view's own hint ("No contacts yet.", setHint); the hint shows only while the frame has none.
// message() is what is shown. A sentence that stays the same draws nothing again.
//
// A hit is also a mark: what was drawn there (its Look), for the tests of the picture (tests/ui/map_test_util.h). The
// drawing helpers of map_draw.h paint and note in one call, so the marks cannot drift from the pixels.
#pragma once

#include <QtCore/QLineF>
#include <QtCore/QList>
#include <QtCore/QString>
#include <QtGui/QPixmap>
#include <QtWidgets/QFrame>

#include <functional>

#include "ui/pages/maps/map_look.h"

class QPainter;

namespace mx::ui {

struct MapHit {
    QString id;                          // the node (empty: only a tool tip, or only a mark)
    QRectF  area;
    QString tip;                         // the tool tip, or empty and:
    std::function<QString()> makeTip;    // [maps-3] made when the mouse rests on it, not for every node at every draw
    mapdraw::Look look;                  // [maps-3] what was drawn there; an empty colour key: not a mark
    QLineF  line;                        // [maps-3] a line's two ends (Shape::Line; area is the box around them)

    MapHit() = default;
    MapHit(QString id_, QRectF area_, QString tip_ = {}, std::function<QString()> makeTip_ = {}, mapdraw::Look look_ = {})
        : id(std::move(id_)), area(area_), tip(std::move(tip_)), makeTip(std::move(makeTip_)), look(look_) {}

    QString tipText() const { return makeTip ? makeTip() : tip; }
    // a click or the mouse can find it (a mark without id and tip is only a picture)
    bool isTarget() const { return !id.isEmpty() || !tip.isEmpty() || makeTip; }
};

class MapCanvas : public QFrame {
    Q_OBJECT
public:
    using Painter = std::function<void(QPainter &p, const QRect &r, QList<MapHit> &hits)>;
    explicit MapCanvas(QWidget *parent = nullptr);
    void setPainter(Painter p);
    const Painter &painter() const { return m_painter; }   // tests: the words a picture writes (map_tab_checks.h)
    // [maps-3] the two sentences (see the rule above); empty = none
    void setFrame(const QString &text);
    void setHint(const QString &text);
    QString hint() const { return m_hint; }
    QString message() const { return m_frame.isEmpty() ? m_hint : m_frame; }   // what is shown instead of the picture
    void setSelected(const QString &id);
    QString selected() const { return m_selected; }
    void refresh();                          // the data changed
    // [maps-618] F-14 a chart whose numbers are in the tips of its parts: each time it is drawn its accessible description
    // is those tips (the sentence instead, while there is one), so a screen reader has the numbers without the mouse
    void setDescribedByTips(bool on) { m_describedByTips = on; }
    const QList<MapHit> &hits();             // draws first when needed (tests: also the marks)
    int draws() const { return m_draws; }    // how often the picture was drawn (tests)
    const QPixmap &picture();                // the picture without the ring of the selection, drawn first when needed (tests)
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

signals:
    void picked(const QString &id);          // a click on a node; empty: beside all of them
    void activated(const QString &id);       // a double click
    void menuAt(const QString &id, const QPoint &globalPos);

protected:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseDoubleClickEvent(QMouseEvent *e) override;
    void contextMenuEvent(QContextMenuEvent *e) override;
    bool event(QEvent *e) override;

private:
    void showSentence(const QString &before);
    void draw();
    int hitAt(const QPointF &pos);           // the smallest target under the mouse, -1 = none
    Painter m_painter;
    QString m_frame, m_hint, m_selected;
    QPixmap m_picture;                       // in device pixels (M7: sharp on a screen with a pixel ratio of 2)
    QList<MapHit> m_hits;
    bool m_stale = true;
    bool m_describedByTips = false;
    int m_draws = 0;
};

} // namespace mx::ui
