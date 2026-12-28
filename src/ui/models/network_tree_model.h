// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: the tree of the tab "Protocol Networks" on the Networks page (UI_SPEC 8.2, docs/designs/network-maps/tabs.md):
// one top row per network ("[eD2k]  Ready (512341 users, ...)") and its servers, bootstrap nodes, peers or indexes below it
// ("[eMule Security No1]  45.82.80.155:5687  Ready (...)"), as the tab "Other Protocol Networks" of 6.16 showed them. Rows
// coloured by the state.
//
// The networks come from NetworkService::networks() and networkChanged; the rows below them from the page's ServerSource,
// the one reader of the servers, which the lists of Network Maps share. While the tab is not on the screen (setActive) a
// change of a network's servers is only noted, and its rows are read again when the tab is shown. Every address is hidden
// while Hide Addresses is on, in the rows and in the words of the networks.
#pragma once

#include <QtCore/QAbstractItemModel>
#include <QtCore/QHash>
#include <QtCore/QSet>

#include "mx/diagnostics.h"
#include "mx/types.h"
#include "ui/models/server_model.h"

namespace mx {
class NetworkService;
}

namespace mx::ui {

class ServerSource;

class NetworkTreeModel : public QAbstractItemModel {
    Q_OBJECT
public:
    NetworkTreeModel(mx::NetworkService *net, ServerSource *servers, QObject *parent = nullptr);

    QModelIndex index(int row, int column, const QModelIndex &parent = QModelIndex()) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    int columnCount(const QModelIndex &parent = QModelIndex()) const override { Q_UNUSED(parent); return 1; }
    QVariant data(const QModelIndex &index, int role) const override;

    // the tab is on the screen: the rows of a network whose servers changed meanwhile are read now
    void setActive(bool on);
    bool isActive() const { return m_active; }
    bool isNetworkRow(const QModelIndex &i) const { return i.isValid() && i.internalId() == 0; }
    mx::Net netAt(const QModelIndex &i) const;
    NetRow rowAt(const QModelIndex &i) const;       // a server's row; hasServer false for a network row
    QModelIndex indexOfNet(mx::Net n) const;
    // [fw-ui] what the Connection Test knows of the networks that others cannot reach: the words in their rows and the
    // rows' tool tips
    void setReachNotes(const QList<mx::ReachNote> &notes);

    static QString networkRowText(const mx::NetworkStatus &s, bool enabled, const mx::ShownText &reachWords);
    static QString serverRowText(const NetRow &r);

private:
    void reloadAll();
    void reloadServers(mx::Net n);
    void serversChanged(mx::Net n);
    void updateNetwork(const mx::NetworkStatus &st);
    void allChanged();                              // Hide Addresses, colours: every row says it again

    mx::NetworkService *m_net;
    ServerSource *m_source;
    QList<mx::NetworkStatus> m_nets;
    QList<QList<mx::ServerEntry>> m_servers;        // parallel to m_nets
    QHash<mx::Net, mx::ReachNote> m_reach;          // [fw-ui]
    QSet<mx::Net> m_old;                            // servers changed while the tab was not on the screen
    bool m_active = false;
};

} // namespace mx::ui
