// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/pages/maps/network_view.h"

#include <QtCore/QEvent>
#include <QtGui/QAction>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtWidgets/QMenu>

#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/selection_menu.h"
#include "ui/kit/widgets.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/networks/network_tab.h"

namespace mx::ui {

NetworkView::NetworkView(NetworkTab *tab) : QObject(tab), m_tab(tab)
{
    // the one tick of the ages (M3): only while the tab is on the screen
    m_tick.setInterval(kAgeTickMs);
    connect(&m_tick, &QTimer::timeout, this, &NetworkView::ageTick);
    tab->installEventFilter(this);
    if (tab->isVisible()) m_tick.start();
}

mx::Core *NetworkView::core() const { return m_tab->core(); }

QList<RowColumn> NetworkView::columns() const
{
    return {columns::name(), columns::address(), columns::state()};
}

// ------------------------------------------------------------------------------------------ the map

void NetworkView::present(const QString &frame, const NetworkMap &map, const MapHistory &history)
{
    showFrame(frame);
    placeSplitters();
    const bool same = m_hasMap && !m_force && map == m_map && history.stepMs == m_history.stepMs &&
                      history.series == m_history.series;
    m_map.taken = map.taken;                 // map() is the newest read, also when it equals the one on the screen
    if (same) return;                        // M5: nothing changed, nothing is drawn
    m_hasMap = true;
    m_force = false;
    m_map = map;
    m_history = history;
    showMap(map, history);
    for (const QPointer<MapCanvas> &c : std::as_const(m_canvases))
        if (c) c->refresh();
}

void NetworkView::showSelection(const QString &id)
{
    for (const QPointer<MapCanvas> &c : std::as_const(m_rowCanvases))
        if (c) c->setSelected(id);
}

void NetworkView::showFrame(const QString &text)
{
    m_frame = text;
    for (const QPointer<MapCanvas> &c : std::as_const(m_canvases))
        if (c) c->setFrame(text);
}

void NetworkView::redraw()
{
    m_force = true;
    for (const QPointer<MapCanvas> &c : std::as_const(m_canvases))
        if (c) c->refresh();
}

// ---------------------------------------------------------------------------------------- the clock

qint64 NetworkView::now() const
{
    return m_pausedAt > 0 ? m_pausedAt : mapclock::wall();   // the rule: map_clock.h
}

void NetworkView::setPausedAt(qint64 ms)
{
    if (m_pausedAt == ms) return;
    m_pausedAt = ms;
    if (m_hasMap) clockMoved();              // the words outside the pictures show that instant too
    for (const QPointer<MapCanvas> &c : std::as_const(m_canvases))   // a picture with an age shows the frozen instant
        if (c) c->refresh();
}

void NetworkView::ageTick()
{
    // paused: every age stands still (now() is the moment of Pause), nothing to draw
    if (m_tab->isPaused()) return;
    if (m_tab->list()) m_tab->list()->viewport()->update();
    if (!m_hasMap) return;
    clockMoved();
    for (const QPointer<MapCanvas> &c : std::as_const(m_clockCanvases))   // drawn when it is next on the screen
        if (c) c->refresh();
}

void NetworkView::drawWithClock(MapCanvas *canvas)
{
    if (canvas && !m_clockCanvases.contains(canvas)) m_clockCanvases << canvas;
}

bool NetworkView::eventFilter(QObject *watched, QEvent *e)
{
    if (watched == m_tab) {
        if (e->type() == QEvent::Show) m_tick.start();
        else if (e->type() == QEvent::Hide) m_tick.stop();
    }
    return QObject::eventFilter(watched, e);
}

// --------------------------------------------------------------------------------- building the panes

QString NetworkView::partName(const QString &part) const
{
    return part.isEmpty() ? QString() : QStringLiteral("map%1%2_%3").arg(part.left(1).toUpper(), part.mid(1), m_tab->key());
}

MapCanvas *NetworkView::addCanvas(const QString &part, MapCanvas::Painter painter, Rows rows)
{
    auto *c = new MapCanvas;
    c->setObjectName(partName(part));
    c->setPainter(std::move(painter));
    m_canvases << c;
    c->setFrame(m_frame);
    if (rows == NoRows)
        return c;
    m_rowCanvases << c;
    connect(c, &MapCanvas::picked, m_tab, &NetworkTab::selectNode);
    connect(c, &MapCanvas::activated, m_tab, &NetworkTab::goToNode);
    connect(c, &MapCanvas::menuAt, m_tab, &NetworkTab::showNodeMenu);
    return c;
}

MapPane *NetworkView::addPane(QSplitter *into, QWidget *content, const QString &caption)
{
    auto *pane = new MapPane(caption, content);
    into->addWidget(pane);
    return pane;
}

MapPane *NetworkView::paneOf(QWidget *content)
{
    return content ? qobject_cast<MapPane *>(content->parentWidget()) : nullptr;
}

QSplitter *NetworkView::addSplitter(Qt::Orientation o, QWidget *parent, const QString &part, const QList<int> &designSizes)
{
    auto *s = new ProportionalSplitter(o, parent);
    s->setObjectName(partName(part));
    if (auto *outer = qobject_cast<QSplitter *>(parent)) outer->addWidget(s);
    keepSplitter(s, designSizes);
    return s;
}

void NetworkView::keepSplitter(QSplitter *s, const QList<int> &designSizes)
{
    Q_ASSERT_X(!s->objectName().isEmpty(), "NetworkView::keepSplitter", "a kept splitter needs its name");
    const QString key = keys::ui::splitterKey(s->objectName());
    connect(s, &QSplitter::splitterMoved, this, [this, s, key] { core()->settings()->setValue(key, s->saveState()); });
    m_kept << Kept{s, designSizes, false};
}

// the first present() while the panes are on the screen (the tab's own splitter has given them their height by then)
void NetworkView::placeSplitters()
{
    for (Kept &k : m_kept) {
        if (k.placed || !k.splitter || !k.splitter->isVisible()) continue;
        k.placed = true;
        QList<int> sizes;
        for (const int d : std::as_const(k.designSizes)) sizes << S(d);
        k.splitter->setSizes(sizes);
        const QByteArray kept = core()->settings()->value(keys::ui::splitterKey(k.splitter->objectName())).toByteArray();
        if (!kept.isEmpty()) k.splitter->restoreState(kept);
    }
}

// ----------------------------------------------------------------------------------- sentences, menu

void NetworkView::setHint(MapCanvas *canvas, const QString &text)
{
    if (canvas) canvas->setHint(text);
}

void NetworkView::setHints(const QString &text)
{
    for (const QPointer<MapCanvas> &c : std::as_const(m_canvases))
        if (c) c->setHint(text);
}

void NetworkView::addCopyId(QMenu *menu, const QList<NetRow> &rows, const std::function<QString(const NetRow &)> &idOf)
{
    QStringList keys, ids;
    for (const NetRow &r : rows) {
        const QString id = idOf(r);
        if (id.isEmpty()) continue;
        keys << r.id;
        ids << id;
    }
    QAction *copy = menu->addAction(words::copyId(), this, [ids] { QGuiApplication::clipboard()->setText(ids.join(QLatin1Char('\n'))); });
    copy->setEnabled(!ids.isEmpty() && !hideAddresses());
    selmenu::targets(copy, keys);
}

// --------------------------------------------------------------------------------------- the factory

NetworkView *createNetworkView(Net n, NetworkTab *tab)
{
    switch (n) {
    case Net::Overlay: return createOctomxView(tab);
    case Net::BitTorrent: return createBittorrentView(tab);
    case Net::ED2K: return createEd2kView(tab);
    case Net::Kad: return createKadView(tab);
    case Net::Gnutella: return createGnutellaView(tab);
    case Net::Soulseek: return createSoulseekView(tab);
    case Net::Ed3k: return createEd3kView(tab);
    case Net::Rats: return createRatsView(tab);
    case Net::Web: return createWebView(tab);
    case Net::Http: return createHttpView(tab);
    case Net::Unknown: return createI2pView(tab);
    }
    return new NetworkView(tab);
}

} // namespace mx::ui
