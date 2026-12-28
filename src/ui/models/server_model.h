// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX UI: the list of one network's tab on the Networks page (docs/designs/network-maps/tabs.md): one row per
// server, bootstrap node, peer or index the network reports (NetworkService::servers) and, [maps-1], per node of its
// map. A server and a node with the same id are one row. Rows coloured by connection state.
//
// A row is its id, over every merge: the selection, the current row and the place of the list stay. Unsorted, the rows
// are in the order the network reports them: its servers in their order (eD2k: most users first, UI_SPEC 8.2), then the
// nodes of its map that are no server. A merge tells the views only what changed: rows gone and rows new, each run of
// them at once; one move of the others when the network put them in another order; and for the rows that stay, one
// dataChanged per run of rows, with the roles that changed, only where a cell's text, sort value or colour changed. A
// field no column shows (the time a node was last heard, mostly) changes nothing on the screen.
#pragma once

#include <QtCore/QAbstractTableModel>
#include <QtCore/QHash>

#include <functional>

#include <QtGui/QColor>

#include "mx/network_map.h"
#include "mx/types.h"
#include "ui/kit/address_privacy.h"   // the columns of the map views hide addresses with it

namespace mx::ui {

struct NetRow {
    QString id;
    bool hasServer = false;
    bool hasNode = false;
    mx::ServerEntry server;      // when hasServer
    mx::MapNode node;            // when hasNode
    mx::Net net = mx::Net::Unknown;   // the network of the list (row_names.h: how its name reads); Unknown: server.net
};

// a column of the list. text: what it shows; sort: what it is sorted by (empty = the text); color: empty = the row's
struct RowColumn {
    QString title;
    int width = 100;             // design pixels
    bool right = false;          // numbers
    bool fill = false;           // takes the room that is left
    std::function<QString(const NetRow &)> text;
    std::function<QVariant(const NetRow &)> sort;
    std::function<QColor(const NetRow &)> color;
};

class ServerModel : public QAbstractTableModel {
    Q_OBJECT
public:
    explicit ServerModel(QObject *parent = nullptr);

    void setNet(mx::Net n) { m_net = n; }   // the network of the rows (NetRow::net)
    void setColumns(const QList<RowColumn> &columns);
    // which nodes of the map get a row (default: all)
    void setNodeFilter(std::function<bool(const mx::MapNode &)> f) { m_nodeFilter = std::move(f); }
    void setServers(const QList<mx::ServerEntry> &servers);   // NetworkService::servers of the network
    void setNodes(const QList<mx::MapNode> &nodes);           // the nodes of its map

    int rowCount(const QModelIndex &parent = QModelIndex()) const override { return parent.isValid() ? 0 : int(m_rows.size()); }
    int columnCount(const QModelIndex &parent = QModelIndex()) const override { return parent.isValid() ? 0 : int(m_columns.size()); }
    QVariant data(const QModelIndex &index, int role) const override;
    QVariant headerData(int section, Qt::Orientation o, int role) const override;

    NetRow rowAt(const QModelIndex &i) const { return i.isValid() ? m_rows.value(i.row()) : NetRow(); }
    QModelIndex indexOf(const QString &id) const;
    const QList<NetRow> &rows() const { return m_rows; }

    static QString serverStatusText(const mx::ServerEntry &e);
    // [rev2] a server as the screen may show it: its name, its own words (description), the system's words of a failed
    // Remove and the name of its file come from outside (a server.met, the server's ident, a vendor string, the disk) and
    // follow the rule of mapText (one line, no direction marks or invisible characters, at most kMapTextMax); a text of
    // ours (ownName, ownDescription) is left as it is (translated where it is shown). Every list of the page takes its
    // servers through it (setServers), and so do the other readers of NetworkService::servers in the interface
    static mx::ServerEntry shownServer(const mx::ServerEntry &e);
    static QColor stateColor(mx::ConnState s);
    // [6.17] the server's or the node's name, in one line, by the rule of its network (row_names.h): what the tree, the
    // name column of a network's view and Server Messages show
    static QString rowName(const NetRow &r);
    static QString nodeName(mx::Net n, const mx::MapNode &node);   // the same of a node of the network's map
    static QString rowAddress(const NetRow &r);    // hidden while Hide Addresses is on
    // the state of a network in words ("Connected to 3 ultrapeers"): a network's tab, a row of Overview. [fw-ui]
    // reachWords: what a connected network whose port is closed adds ("firewalled")
    static QString networkStateText(const mx::NetworkStatus &s, bool enabled, const mx::ShownText &reachWords = {});

private:
    QString textOf(const NetRow &r, int column) const;
    QVariant sortOf(const NetRow &r, int column) const;
    QColor colorOf(const NetRow &r, int column) const;
    // the columns and roles in which `now` shows something else than `before`; first < 0: nothing
    struct Change {
        int first = -1, last = -1;
        QList<int> roles;
    };
    Change changeOf(const NetRow &before, const NetRow &now) const;
    void merge();

    mx::Net m_net = mx::Net::Unknown;
    QList<RowColumn> m_columns;
    QList<mx::ServerEntry> m_servers;
    QList<mx::MapNode> m_nodes;
    std::function<bool(const mx::MapNode &)> m_nodeFilter;
    QList<NetRow> m_rows;
    QHash<QString, int> m_rowOf;   // id -> row
};

} // namespace mx::ui
