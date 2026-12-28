// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] What one network adds to the common frame of its tab (ui/pages/networks/network_tab.h): the columns of the
// list, the panes of its map, entries of the menu. One file per network: view_<network>.cpp.
//
// The tab calls: columns() once; createPanes() once, when the core has a map for the network; then present() whenever
// the map or its history changed (only while the tab is on the screen and not paused) and showSelection() when a row
// was selected.
//
// [maps-3] NetworkView is also the common base of the views (docs/designs/network-maps/building-a-tab.md). What every view
// needs is here once:
// * present(): the one entry point. It gives the frame's sentence to every canvas, places the splitters the first time
//   the panes are on the screen, and calls the view's showMap() only when the map or its history changed (or redraw()
//   came between); after it, every registered canvas is drawn again. A map equal to the one on the screen draws nothing.
// * The sentence on a canvas, the one rule: the frame (NetworkTab) has one sentence about the network, "Kad is switched
//   off." while it is off, else none (showFrame). A view says its own with setHint(canvas, text) ("No lookup yet") and
//   takes it away with setHint(canvas, {}); a hint shows only while the frame has none (MapCanvas::message()). A view
//   never reads what a canvas shows, and never clears a canvas to set it again.
// * One clock: now() is the wall clock, or the moment Pause was pressed while the tab is paused (map_clock.h, the
//   rule), so Pause freezes every age on every tab; ageText()/durationText() say an age (map_clock.h). A map does not
//   change by the clock alone: what follows from now() (a Kad step silent 10 s after it was asked, an ed3k check due,
//   the Web day moving on) the view works out when it draws. The one tick of the base, every second while the tab is
//   on the screen and not paused, draws the list again (its ages grow), calls clockMoved() and draws again every
//   canvas a view gave to drawWithClock(): such a word changes within a second of its time, without a new map.
// * Panes by one naming scheme: partName("table") = "mapTable_<tab key>" for every canvas, list and splitter;
//   addSplitter()/keepSplitter() keep a splitter's sizes under keys::ui::splitterKey(name) as QSplitter::saveState().
// * addCopyId(): the "Copy ID" entry of the menu.
// Lifetime: the view is a child of its tab and is made first (NetworkTab's constructor), so it is deleted before the
// list and the panes: the functions of columns() and the painters may capture `this`.
#pragma once

#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtWidgets/QSplitter>   // addSplitter(): every view uses it

#include <functional>

#include "mx/network_map.h"
#include "ui/models/server_model.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_clock.h"
#include "ui/pages/maps/map_columns.h"

class QMenu;
class QWidget;

namespace mx {
class Core;
}

namespace mx::ui {

class MapPane;
class NetworkTab;

class NetworkView : public QObject {
    Q_OBJECT
public:
    explicit NetworkView(NetworkTab *tab);
    NetworkTab *tab() const { return m_tab; }
    mx::Core *core() const;

    // ----------------------------------------------------------------------------------- what the tab calls
    // default: Name, Address, State (what the list of servers always showed)
    virtual QList<RowColumn> columns() const;
    // the panes above the list, in splitters (kit ProportionalSplitter); nullptr: this network has no map here
    virtual QWidget *createPanes(QWidget *parent) { Q_UNUSED(parent) return nullptr; }
    // [maps-3] the frame's sentence and the map (NetworkTab::showMap; tests of a view go through the tab)
    void present(const QString &frame, const mx::NetworkMap &map, const mx::MapHistory &history);
    // the view's part of present(): only when map or history changed; the base draws the canvases after it. Tests of a
    // view go through the tab (NetworkTab::showMap), never here
    virtual void showMap(const mx::NetworkMap &map, const mx::MapHistory &history) { Q_UNUSED(map) Q_UNUSED(history) }
    // a row (or nothing: empty) was selected in the list. Default: a ring on every canvas whose nodes are rows
    virtual void showSelection(const QString &id);
    // the frame's sentence on every registered canvas (see the rule above); present() gives it
    void showFrame(const QString &text);
    QString frameSentence() const { return m_frame; }
    // every registered canvas again (addresses are hidden or shown now); the next present() shows its map even if equal
    void redraw();
    // [maps-3] the tab, when Pause is pressed (mapclock::wall()) and released (0): every age stands still at that moment
    // (map_clock.h, the rule); clockMoved() and every canvas once more, so the pictures and captions show the same instant
    // as the list
    void setPausedAt(qint64 ms);
    // whether a node of the map is a row of the tab's list (default: yes)
    virtual bool nodeHasRow(const mx::MapNode &node) const { Q_UNUSED(node) return true; }
    // words after the network's own state in the header ("about 418 000 users"); empty = none
    virtual QString headerWords(const mx::NetworkMap &map) const { Q_UNUSED(map) return {}; }
    // more entries for the menu of these rows, before "Hide Addresses". Every entry follows kit/selection_menu.h
    virtual void extendMenu(QMenu *menu, const QList<NetRow> &rows) { Q_UNUSED(menu) Q_UNUSED(rows) }

    // ---------------------------------------------------------------------------------------- the clock
    // the "now" of every age: the wall clock, or the moment Pause was pressed while the tab is paused (map_clock.h)
    qint64 now() const;
    QString ageText(qint64 when) const { return mapclock::ageText(now(), when); }               // "4 min ago"
    QString durationText(qint64 since) const { return mapclock::durationText(now(), since); }   // "4 min 12 s"
    bool ageTickRunning() const { return m_tick.isActive(); }   // tests
    void tickForTests() { ageTick(); }                          // tests: what the tick does, now
    static constexpr int kAgeTickMs = 1000;                     // ages in the list are shown to the second

    // the map and history on the screen (what present() gave last)
    const mx::NetworkMap &map() const { return m_map; }
    bool hasMap() const { return m_hasMap; }
    const mx::MapHistory &history() const { return m_history; }

    // whether the nodes of a canvas are rows of the list (clicks, double clicks and menus go to the list)
    enum Rows { WithRows, NoRows };

protected:
    // --------------------------------------------------------------------------------- building the panes
    // the object name of a part of this view: "map" + Part + "_" + the tab's key ("mapTable_kad")
    QString partName(const QString &part) const;
    // a canvas named partName(part), drawn by `painter`, registered: the frame's sentence covers it, and with WithRows
    // its nodes are the rows of the tab's list
    MapCanvas *addCanvas(const QString &part, MapCanvas::Painter painter, Rows rows = WithRows);
    // a pane with a caption over `content` (a canvas, a list), added at the end of `into`
    MapPane *addPane(QSplitter *into, QWidget *content, const QString &caption = {});
    static MapPane *paneOf(QWidget *content);
    // a ProportionalSplitter named partName(part) whose sizes are kept (keepSplitter)
    QSplitter *addSplitter(Qt::Orientation o, QWidget *parent, const QString &part, const QList<int> &designSizes);
    // keeps the sizes of a named splitter under keys::ui::splitterKey(name) as saveState(). The first time the panes
    // are on the screen it gets the kept sizes, else `designSizes` (design pixels, scaled with S()): sizes set before
    // the splitter has its own size are lost in the small ones it passes through
    void keepSplitter(QSplitter *s, const QList<int> &designSizes);

    // [maps-3] a canvas whose picture says something that follows from now() alone: the tick draws it again (see above)
    void drawWithClock(MapCanvas *canvas);
    // words outside the pictures that follow from now() alone (a caption): the tick calls this, once there is a map
    virtual void clockMoved() {}

    // --------------------------------------------------------------------------------------- sentences
    void setHint(MapCanvas *canvas, const QString &text);   // empty: the picture
    void setHints(const QString &text);                     // on every registered canvas

    // ------------------------------------------------------------------------------------------- menu
    // "Copy ID": the IDs `idOf` gives for these rows (rows without one are left out), one per line; off while
    // addresses are hidden or no row has one
    void addCopyId(QMenu *menu, const QList<NetRow> &rows, const std::function<QString(const NetRow &)> &idOf);

    bool eventFilter(QObject *watched, QEvent *e) override;

private:
    struct Kept {
        QPointer<QSplitter> splitter;
        QList<int> designSizes;
        bool placed = false;
    };
    void placeSplitters();
    void ageTick();

    NetworkTab *m_tab;
    QString m_frame;
    QList<QPointer<MapCanvas>> m_canvases, m_rowCanvases, m_clockCanvases;
    QList<Kept> m_kept;
    mx::NetworkMap m_map;
    mx::MapHistory m_history;
    bool m_hasMap = false, m_force = false;
    qint64 m_pausedAt = 0;                   // when Pause was pressed; 0 = live
    QTimer m_tick;
};

// one function per network, each in its view_<network>.cpp
NetworkView *createOctomxView(NetworkTab *tab);
NetworkView *createBittorrentView(NetworkTab *tab);
NetworkView *createEd2kView(NetworkTab *tab);
NetworkView *createKadView(NetworkTab *tab);
NetworkView *createGnutellaView(NetworkTab *tab);
NetworkView *createSoulseekView(NetworkTab *tab);
NetworkView *createEd3kView(NetworkTab *tab);
NetworkView *createRatsView(NetworkTab *tab);
NetworkView *createWebView(NetworkTab *tab);
NetworkView *createHttpView(NetworkTab *tab);
NetworkView *createI2pView(NetworkTab *tab);
NetworkView *createNetworkView(mx::Net n, NetworkTab *tab);

} // namespace mx::ui
