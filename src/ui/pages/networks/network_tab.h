// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] One network's tab on the Networks page (docs/designs/network-maps/tabs.md): its state and switch, the
// buttons for what it can do, the panes of its map (a NetworkView, ui/pages/maps) and the list of its servers or peers.
// The controls never depend on the map: without one the list takes the whole height.
//
// The page builds a tab the first time it is opened. Only the tab on the screen fills its list and has its map read;
// Pause keeps the list and the picture as they are (the header goes on saying the network's state). The words the map
// adds to the header are those of the map on the screen: a hidden tab shows none.
#pragma once

#include <QtWidgets/QWidget>

#include "mx/diagnostics.h"
#include "ui/models/server_model.h"
#include "ui/pages/networks/network_actions.h"

class QCheckBox;
class QSortFilterProxyModel;

namespace mx {
class Core;
class NetworkService;
}

namespace mx::ui {

class MxListView;
class NetworksPage;
class NetworkView;
class ProportionalSplitter;
class PushButton;
class ServerActions;
class StateSquare;
class StaticText;

class NetworkTab : public QWidget {
    Q_OBJECT
public:
    NetworkTab(NetworksPage *page, const NetworkTabInfo &info, QWidget *parent = nullptr);
    mx::Core *core() const;
    mx::Net net() const { return m_info.net; }
    // [maps-2] the map of this tab: the network's, or I2P's (whose tab has no Net)
    mx::MapId mapId() const { return net() == mx::Net::Unknown ? mx::MapId::I2p : mx::mapIdOf(net()); }
    QString key() const { return QString::fromLatin1(m_info.key); }
    MxListView *list() const { return m_list; }
    ServerModel *model() const { return m_model; }
    NetworkView *view() const { return m_view; }
    QWidget *panes() const { return m_panes; }     // nullptr: no map
    QString stateText() const;                     // the words of the header
    QColor stateColor() const { return m_color; }
    void redraw();                                 // addresses are hidden or shown now
    void forgetRuns();                             // [maps-618] the search history was cleared: the map held drops its runs
    bool isPaused() const { return m_paused; }

    // the state of a network as its tab and the strip of tabs say it, without the words of a map
    struct State {
        QString text, tip;
        mx::ConnState state = mx::ConnState::Disabled;
    };
    static State stateOf(mx::NetworkService *s, mx::Net n, const mx::ReachNote &reach);

    // the tab is on the screen (or no longer): only then its list is filled and its map is read
    void setShown(bool on);
    void setReachNote(const mx::ReachNote &note);  // [fw-ui] an empty one: nothing to say
    void refreshState();
    void saveState();
    // shows this map: the list, the panes and the header (applyMap() of the map the core has; tests: a map of their own)
    void showMap(const mx::NetworkMap &map, const mx::MapHistory &history);
    int buttonRefreshes() const { return m_buttonRefreshes; }   // tests: once per change of the rows or the selection

public slots:
    void selectNode(const QString &id);            // from the map; empty: nothing
    void goToNode(const QString &id);              // a double click on the map: its row, with the keyboard on the list
    void showNodeMenu(const QString &id, const QPoint &globalPos);
    void showMenu(const QModelIndex &viewIndex, const QPoint &globalPos);
    void addServer();
    void editServer();
    void removeServer();                           // the selected rows

protected:
    void resizeEvent(QResizeEvent *) override;

private:
    PushButton *button(const char *name, const QString &text, const QString &tip);
    QList<NetRow> selectedRows() const;
    void selectionChanged();
    void enableButtons();
    void ensurePanes();
    void reloadServers();
    void watchMap(bool on);
    void applyMap();
    void applyHistory();
    QString frameSentence() const;
    void setPaused(bool on);
    void layoutAll();
    void popup(const QList<NetRow> &rows, const QPoint &globalPos);
    const ServerActions &actions() const;

    NetworksPage *m_page;
    NetworkTabInfo m_info;
    NetworkActions m_can;
    NetworkView *m_view;
    StateSquare *m_square;
    StaticText *m_state;
    QCheckBox *m_enabled = nullptr;
    PushButton *m_connect = nullptr, *m_disconnect = nullptr, *m_settings, *m_pause = nullptr, *m_connTest;
    PushButton *m_rowConnect = nullptr, *m_rowDisconnect = nullptr, *m_edit = nullptr, *m_remove = nullptr;
    QList<PushButton *> m_actions;                 // the second row, from the left
    ProportionalSplitter *m_split;
    QWidget *m_panes = nullptr;
    bool m_mapped = false;                         // the network has a map: with panes, or only rows (HTTP)
    MxListView *m_list;
    ServerModel *m_model;
    QSortFilterProxyModel *m_proxy;
    mx::ReachNote m_reach;
    QString m_mapWords;                            // what the map on the screen adds to the header
    QColor m_color;
    bool m_shown = false, m_paused = false;
    int m_mapsShown = 0, m_buttonRefreshes = 0;
};

} // namespace mx::ui
