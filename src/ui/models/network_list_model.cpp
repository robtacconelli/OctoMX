// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/models/network_list_model.h"

#include "mx/services.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/plain_text.h"
#include "ui/models/roles.h"
#include "ui/models/server_model.h"
#include "ui/pages/networks/network_actions.h"
#include "ui/pages/networks/server_source.h"

namespace mx::ui {

NetworkListModel::NetworkListModel(NetworkService *net, QObject *parent) : QAbstractTableModel(parent), m_net(net)
{
    connect(net, &NetworkService::networkChanged, this, &NetworkListModel::update);
    connect(Colors::instance(), &Colors::changed, this, [this] {
        if (rowCount())
            emit dataChanged(index(0, 0), index(rowCount() - 1, ColumnCount - 1));
    });
    reload();
}

void NetworkListModel::reload()
{
    beginResetModel();
    m_nets.clear();
    const QList<NetworkStatus> all = m_net->networks();
    for (const NetworkTabInfo &t : networkTabs())   // in the order of the tabs
        for (const NetworkStatus &s : all)
            if (s.net == t.net && s.net != Net::Unknown)
                m_nets << s;
    endResetModel();
}

void NetworkListModel::update(const NetworkStatus &st)
{
    for (int i = 0; i < m_nets.size(); ++i)
        if (m_nets.at(i).net == st.net) {
            m_nets[i] = st;
            emit dataChanged(index(i, 0), index(i, ColumnCount - 1));
            return;
        }
    reload();
}

QModelIndex NetworkListModel::indexOf(Net n) const
{
    for (int i = 0; i < m_nets.size(); ++i)
        if (m_nets.at(i).net == n)
            return index(i, 0);
    return {};
}

void NetworkListModel::setReachNotes(const QList<ReachNote> &notes)
{
    QHash<Net, ReachNote> fresh;
    for (const ReachNote &n : notes)
        fresh.insert(n.net, n);
    const QHash<Net, ReachNote> before = m_reach;
    m_reach = fresh;
    for (int i = 0; i < m_nets.size(); ++i) {
        const ReachNote a = before.value(m_nets.at(i).net), b = fresh.value(m_nets.at(i).net);
        if (a.rowWords != b.rowWords || a.tip != b.tip)
            emit dataChanged(index(i, 0), index(i, ColumnCount - 1));
    }
}

QVariant NetworkListModel::headerData(int section, Qt::Orientation o, int role) const
{
    if (o != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    switch (section) {
    case Network: return tr("Network");
    case State: return tr("State");
    //: Networks page, Overview: a column that says "firewalled" for a network whose port others cannot reach
    case Closed: return tr("Closed to others");
    default: return {};
    }
}

QVariant NetworkListModel::data(const QModelIndex &i, int role) const
{
    if (!i.isValid() || i.row() >= m_nets.size())
        return {};
    const NetworkStatus &s = m_nets.at(i.row());
    const bool enabled = m_net->isEnabled(s.net);
    const bool closed = enabled && s.state == ConnState::Connected && m_reach.contains(s.net);
    switch (role) {
    case Qt::DisplayRole:
        switch (i.column()) {
        // [ed3k-12] the row of ed3k says that it is a preview, in the words of its page in Settings
        case Network: return s.net == Net::Ed3k ? QObject::tr("ed3k (preview)") : networkTabTitle(s.net);
        case State: return oneLine(ServerSource::of(m_net)->withoutNetworkAddresses(s.net, ServerModel::networkStateText(s, enabled)));
        case Closed: return closed ? oneLine(coreText(m_reach.value(s.net).rowWords)) : QString();
        default: return {};
        }
    case Qt::ToolTipRole: return closed ? QVariant(coreText(m_reach.value(s.net).tip)) : QVariant();
    case Qt::CheckStateRole: return i.column() == Network ? QVariant(enabled ? Qt::Checked : Qt::Unchecked) : QVariant();
    case Qt::ForegroundRole: return ServerModel::stateColor(enabled ? s.state : ConnState::Disabled);
    case IdRole: return netName(s.net);
    case KindRole: return 0;
    default: return {};
    }
}

Qt::ItemFlags NetworkListModel::flags(const QModelIndex &i) const
{
    const Qt::ItemFlags f = QAbstractTableModel::flags(i);
    return i.isValid() && i.column() == Network ? f | Qt::ItemIsUserCheckable : f;
}

// the box of the row: the network is switched on or off, as with its tab's "Enabled" and in Settings (no question)
bool NetworkListModel::setData(const QModelIndex &i, const QVariant &value, int role)
{
    if (role != Qt::CheckStateRole || !i.isValid() || i.column() != Network || i.row() >= m_nets.size())
        return false;
    const Net n = m_nets.at(i.row()).net;
    const bool on = value.toInt() == Qt::Checked;
    if (m_net->isEnabled(n) != on)
        m_net->setEnabled(n, on);
    emit dataChanged(index(i.row(), 0), index(i.row(), ColumnCount - 1));
    return true;
}

} // namespace mx::ui
