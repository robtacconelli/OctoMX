// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: the Networks page (UI_SPEC 8.2, docs/designs/network-maps/tabs.md), three tabs:
//   "Overview" (networks/overview_tab.h): the state of all networks, Connect / Disconnect, Connection Test, I2P, screen
//     name, connection type, the list of networks.
//   "Protocol Networks" (networks/protocol_tab.h): every network and its servers in one tree, as in 6.16.
//   "Network Maps" (networks/network_maps_tab.h): the chooser of a network and [maps-1] the view of the one chosen
//     (networks/network_tab.h): its state, its controls, its map, its servers or peers.
// The page has the strip of the tabs, what is asked once for all of them (state, reachability), the one reader of the
// servers (ServerSource) and the actions on them (ServerActions), what the core reads of the maps, and the calls of other
// files. openNetwork() is the one way to a network's view.
#pragma once

#include <QtCore/QHash>
#include <QtCore/QSet>

#include <functional>

#include "mx/diagnostics.h"
#include "mx/network_map.h"   // [maps-2] MapId
#include "mx/types.h"
#include "ui/pages/networks/network_actions.h"
#include "ui/pages/networks/server_actions.h"
#include "ui/pages/page.h"

class QStackedWidget;
class QTimer;

namespace mx::ui {

class MxListView;
class NetworkMapsTab;
class NetworkTab;
class OverviewTab;
class ProtocolTab;
class ServerMessagesWindow;
class ServerSource;
class TabStrip;

class StatusIndicator : public QWidget {
    Q_OBJECT
public:
    explicit StatusIndicator(QWidget *parent = nullptr);
    void setState(int s);   // 0 = red (not connected), 1 = yellow (connecting), 2 = green (ready)
    int state() const { return m_state; }

protected:
    void paintEvent(QPaintEvent *) override;

private:
    int m_state = 0;
};

class NetworksPage : public Page {
    Q_OBJECT
public:
    NetworksPage(mx::Core *core, MainWindow *mw, QWidget *parent = nullptr);
    QStringList statusFields() const override;
    enum Top { OverviewTop, ProtocolTop, MapsTop };   // the tabs, from the left
    // a tab by its name, as scripts and the setting ui/networksTab say it: "overview" (also "wpn" and its legacy name of
    // 6.13), "protocol" (also "other" and "opennap" of 6.16), "maps" (the network chosen last), a network's key
    // (octomx, bittorrent, ed2k, kad, gnutella, soulseek, ed3k, rats, web, http, i2p: Network Maps with that network), or
    // a place on the strip (0, 1, 2). The name currentTab() says when that tab is shown ("maps": any network); empty:
    // no such tab
    QString tabName(const QString &name) const;
    bool selectSubTab(const QString &name) override;   // tabName(); false: no such tab
    // "overview", "protocol", or the key of the network shown on Network Maps
    QString currentTab() const;
    Top currentTop() const;
    // THE way to a network's view, for every caller (Overview, scripts, other pages): Network Maps, that network chosen
    void openNetwork(mx::Net n);
    bool hasTab(mx::Net n) const;                   // the chooser has the network
    NetworkTab *tab(mx::Net n);                     // Unknown: I2P; built the first time it is asked for; nullptr: none
    ProtocolTab *protocolTab() const { return m_protocol; }
    NetworkMapsTab *mapsTab() const { return m_maps; }
    ServerSource *servers() const { return m_servers; }
    const ServerActions &actions() const { return m_actions; }
    OverviewTab *overview() const { return m_overview; }
    MxListView *networkList() const;                // of Overview
    MxListView *serverList(mx::Net n);              // of a network's view
    MxListView *protocolList() const;               // the tree of Protocol Networks
    void importList(mx::Net n);                     // "Import .MET" (eD2k), "Import Nodes" (ed3k)
    void exportList();
    void findList();
    // "View Server Messages": one floating window per network / server (serverId empty = whole network)
    void viewServerMessages(mx::Net n, const QString &serverId);
    void setAddressesHidden(bool on);               // ui/networkMapHideAddresses (kit/address_privacy.h)
    // the network whose map the core reads (NetworkService::watchMaps, of which the page is the one caller)
    void watchMap(mx::MapId m, bool on);
    void saveState() override;
    // tests: replaces the file dialog of Import .MET (the result text is kept instead of a message box)
    static std::function<QString(QWidget *)> s_importHook;
    static std::function<QString(QWidget *)> s_exportHook;   // the same of Export .MET
    QString lastImportMessage() const { return m_lastImportMessage; }
    // [iss-7] how often the status box was refreshed (tests: not while the page is hidden)
    int statusRefreshes() const { return m_statusRefreshes; }
    QStringList statusFieldTips() const override;   // [fw-ui]
    // [fw-ui] the networks others cannot reach, as the page shows them (tests)
    QList<mx::ReachNote> reachNotes() const { return m_reachNotes; }

protected:
    void resizeEvent(QResizeEvent *) override;
    void showEvent(QShowEvent *) override;
    void hideEvent(QHideEvent *) override;

private:
    struct TabSlot {
        NetworkTabInfo info;
        NetworkTab *tab = nullptr;        // built when it is first opened
    };
    void showTop(int index);              // the tab at this place of the strip is shown
    void showChosen(int index);           // the network at this place of the chooser is shown on Network Maps
    void showCurrent();                   // only the list on the screen reads its rows, only the map on it is read
    void refreshStatus();
    void refreshI2p();
    void refreshReach();                  // [fw-ui] DiagnosticsService::reportChanged and the timer
    bool readReach();                     // at most once a second: false when it was too early
    void applyReach();
    void showState(int slot);             // a network's view and its place on the chooser
    void addressesShownOrHidden();
    void connectRequests(NetworkTab *t);  // [maps-3] the requests of a tab's view to the window (view_octomx.h)
    mx::ReachNote reachNote(mx::Net n) const;

    bool m_statusStale = true;   // [iss-7] a refresh was skipped while hidden
    bool m_onScreen = false;
    int m_statusRefreshes = 0;
    ServerSource *m_servers;
    ServerActions m_actions;
    TabStrip *m_strip;
    QStackedWidget *m_stack;
    OverviewTab *m_overview;
    ProtocolTab *m_protocol;
    NetworkMapsTab *m_maps;
    QList<TabSlot> m_tabs;               // in the order of the chooser
    QSet<mx::MapId> m_watched;
    QHash<QString, ServerMessagesWindow *> m_msgWindows;
    QString m_lastImportMessage;
    QTimer *m_reachTimer = nullptr;      // [fw-ui]
    bool m_reachDirty = false;
    QList<mx::ReachNote> m_reachNotes;
};

} // namespace mx::ui
