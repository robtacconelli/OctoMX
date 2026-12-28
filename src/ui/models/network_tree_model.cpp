// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/models/network_tree_model.h"

#include "mx/services.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/plain_text.h"
#include "ui/models/roles.h"
#include "ui/pages/networks/server_actions.h"
#include "ui/pages/networks/server_source.h"

namespace mx::ui {

// internalId: 0 = network row, n + 1 = a row below network row n

NetworkTreeModel::NetworkTreeModel(NetworkService *net, ServerSource *servers, QObject *parent)
    : QAbstractItemModel(parent), m_net(net), m_source(servers)
{
    connect(net, &NetworkService::networkChanged, this, &NetworkTreeModel::updateNetwork);
    connect(servers, &ServerSource::changed, this, &NetworkTreeModel::serversChanged);
    connect(AddressPrivacy::instance(), &AddressPrivacy::changed, this, &NetworkTreeModel::allChanged);
    connect(Colors::instance(), &Colors::changed, this, &NetworkTreeModel::allChanged);
    beginResetModel();
    m_nets = m_net->networks();
    m_servers.resize(m_nets.size());
    for (const NetworkStatus &s : std::as_const(m_nets)) m_old.insert(s.net);   // read when the tab is first shown
    endResetModel();
}

void NetworkTreeModel::setActive(bool on)
{
    if (m_active == on)
        return;
    m_active = on;
    if (!on)
        return;
    const QSet<Net> old = std::exchange(m_old, {});
    for (Net n : old) reloadServers(n);
}

void NetworkTreeModel::serversChanged(Net n)
{
    if (n == Net::Unknown) {
        for (const NetworkStatus &s : std::as_const(m_nets)) serversChanged(s.net);
        return;
    }
    if (m_active)
        reloadServers(n);
    else
        m_old.insert(n);
}

void NetworkTreeModel::reloadAll()
{
    beginResetModel();
    m_nets = m_net->networks();
    m_servers.clear();
    m_old.clear();
    for (const NetworkStatus &s : std::as_const(m_nets)) {
        m_servers << (m_active ? m_source->servers(s.net) : QList<ServerEntry>());
        if (!m_active) m_old.insert(s.net);
    }
    endResetModel();
}

void NetworkTreeModel::reloadServers(Net n)
{
    const QModelIndex pi = indexOfNet(n);
    if (!pi.isValid()) {   // a network the list did not have
        reloadAll();
        return;
    }
    const QList<ServerEntry> fresh = m_source->servers(n);
    QList<ServerEntry> &cur = m_servers[pi.row()];
    // the same rows in the same order: changed in place (the selection stays), else replaced
    bool sameIds = cur.size() == fresh.size();
    for (int i = 0; sameIds && i < cur.size(); ++i)
        sameIds = cur.at(i).id == fresh.at(i).id;
    if (sameIds) {
        cur = fresh;
        if (!cur.isEmpty())
            emit dataChanged(index(0, 0, pi), index(int(cur.size()) - 1, 0, pi));
        emit dataChanged(pi, pi);   // its words name the addresses that are hidden
        return;
    }
    if (!cur.isEmpty()) {
        beginRemoveRows(pi, 0, int(cur.size()) - 1);
        cur.clear();
        endRemoveRows();
    }
    if (!fresh.isEmpty()) {
        beginInsertRows(pi, 0, int(fresh.size()) - 1);
        cur = fresh;
        endInsertRows();
    }
    emit dataChanged(pi, pi);
}

void NetworkTreeModel::updateNetwork(const NetworkStatus &st)
{
    for (int i = 0; i < m_nets.size(); ++i)
        if (m_nets.at(i).net == st.net) {
            m_nets[i] = st;
            const QModelIndex idx = index(i, 0);
            emit dataChanged(idx, idx);
            return;
        }
    reloadAll();
}

void NetworkTreeModel::allChanged()
{
    if (m_nets.isEmpty())
        return;
    emit dataChanged(index(0, 0), index(int(m_nets.size()) - 1, 0));
    for (int i = 0; i < m_nets.size(); ++i) {
        const QModelIndex pi = index(i, 0);
        if (const int n = rowCount(pi); n > 0)
            emit dataChanged(index(0, 0, pi), index(n - 1, 0, pi));
    }
}

void NetworkTreeModel::setReachNotes(const QList<ReachNote> &notes)
{
    QHash<Net, ReachNote> fresh;
    for (const ReachNote &n : notes) fresh.insert(n.net, n);
    const QHash<Net, ReachNote> before = std::exchange(m_reach, fresh);   // before the signals: data() reads it
    for (int i = 0; i < m_nets.size(); ++i) {
        const ReachNote a = before.value(m_nets.at(i).net), b = fresh.value(m_nets.at(i).net);
        if (a.rowWords != b.rowWords || a.tip != b.tip)
            emit dataChanged(index(i, 0), index(i, 0));
    }
}

QModelIndex NetworkTreeModel::index(int row, int column, const QModelIndex &parent) const
{
    if (column != 0 || row < 0)
        return {};
    if (!parent.isValid())
        return row < m_nets.size() ? createIndex(row, 0, quintptr(0)) : QModelIndex();
    if (parent.internalId() != 0)
        return {};
    const int p = parent.row();
    if (p >= m_servers.size() || row >= m_servers.at(p).size())
        return {};
    return createIndex(row, 0, quintptr(p + 1));
}

QModelIndex NetworkTreeModel::parent(const QModelIndex &child) const
{
    if (!child.isValid() || child.internalId() == 0)
        return {};
    return createIndex(int(child.internalId()) - 1, 0, quintptr(0));
}

int NetworkTreeModel::rowCount(const QModelIndex &parent) const
{
    if (!parent.isValid())
        return int(m_nets.size());
    if (parent.internalId() != 0 || parent.row() >= m_servers.size())
        return 0;
    return int(m_servers.at(parent.row()).size());
}

Net NetworkTreeModel::netAt(const QModelIndex &i) const
{
    if (!i.isValid())
        return Net::Unknown;
    const int row = i.internalId() == 0 ? i.row() : int(i.internalId()) - 1;
    return row < m_nets.size() ? m_nets.at(row).net : Net::Unknown;
}

NetRow NetworkTreeModel::rowAt(const QModelIndex &i) const
{
    if (!i.isValid() || i.internalId() == 0)
        return {};
    const int p = int(i.internalId()) - 1;
    if (p >= m_servers.size() || i.row() >= m_servers.at(p).size())
        return {};
    return ServerActions::serverRow(m_servers.at(p).at(i.row()));
}

QModelIndex NetworkTreeModel::indexOfNet(Net n) const
{
    for (int i = 0; i < m_nets.size(); ++i)
        if (m_nets.at(i).net == n) return index(i, 0);
    return {};
}

QString NetworkTreeModel::networkRowText(const NetworkStatus &s, bool enabled, const ShownText &reachWords)
{
    // [ed3k-12] the row of ed3k says that it is a preview, as on Overview
    const QString name = s.net == Net::Ed3k ? QObject::tr("ed3k (preview)") : netName(s.net);
    return QStringLiteral("[%1]  %2").arg(name, ServerModel::networkStateText(s, enabled, reachWords));
}

QString NetworkTreeModel::serverRowText(const NetRow &r)
{
    // [6.17] the name as the network's view has it (ServerModel::rowName: the rule of the network, row_names.cpp; the
    // tree has no rule of its own), the address hidden while Hide Addresses is on, and so is any address in the server's
    // own words (serverStatusText)
    return QStringLiteral("[%1]  %2  %3").arg(ServerModel::rowName(r), ServerModel::rowAddress(r), ServerModel::serverStatusText(r.server));
}

QVariant NetworkTreeModel::data(const QModelIndex &i, int role) const
{
    if (!i.isValid())
        return {};
    if (i.internalId() == 0) {
        if (i.row() >= m_nets.size())
            return {};
        const NetworkStatus &s = m_nets.at(i.row());
        const bool enabled = m_net->isEnabled(s.net);
        const bool closed = enabled && s.state == ConnState::Connected && m_reach.contains(s.net);
        switch (role) {
        case Qt::DisplayRole: {   // [iss-13] one line; [rev2] without the addresses of its servers while they are hidden
            const QString text = networkRowText(s, enabled, m_reach.value(s.net).rowWords);
            if (!hideAddresses())
                return oneLine(text);
            // [6.17] the forms of its servers' addresses as ServerSource keeps them until the list changes (not made again
            // on every paint); a list the tree has not read (Protocol Networks not shown) has none to hide
            const QStringList forms = m_active ? m_source->forms(s.net) : QStringList();
            return oneLine(withoutAddressesInText(withoutAddressForms(text, forms)));
        }
        // [fw-ui] what a closed port means for others getting your files, and what to do
        case Qt::ToolTipRole: return closed ? QVariant(coreText(m_reach.value(s.net).tip)) : QVariant();
        case Qt::ForegroundRole: return ServerModel::stateColor(enabled ? s.state : ConnState::Disabled);
        case IdRole: return netName(s.net);
        case KindRole: return 0;
        default: return {};
        }
    }
    const NetRow r = rowAt(i);
    if (!r.hasServer)
        return {};
    switch (role) {
    case Qt::DisplayRole: return oneLine(serverRowText(r));   // [iss-13] a server's words: one line
    case Qt::ForegroundRole: return ServerModel::stateColor(r.server.state);
    case IdRole: return r.id;
    case KindRole: return 1;
    default: return {};
    }
}

} // namespace mx::ui
