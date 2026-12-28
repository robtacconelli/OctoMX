// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/kit/core_text.h"
#include "mx/map_limits.h"
#include "ui/models/server_model.h"
#include "ui/models/row_names.h"

#include <algorithm>
#include <numeric>

#include "ui/kit/colors.h"
#include "ui/kit/format.h"
#include "ui/kit/plain_text.h"
#include "ui/models/roles.h"

namespace mx::ui {

ServerModel::ServerModel(QObject *parent) : QAbstractTableModel(parent)
{
    connect(Colors::instance(), &Colors::changed, this, [this] {
        if (!m_rows.isEmpty() && !m_columns.isEmpty())
            emit dataChanged(index(0, 0), index(int(m_rows.size()) - 1, columnCount() - 1), {Qt::ForegroundRole});
    });
}

void ServerModel::setColumns(const QList<RowColumn> &columns)
{
    beginResetModel();
    m_columns = columns;
    endResetModel();
}

void ServerModel::setServers(const QList<ServerEntry> &servers)
{
    m_servers.clear();
    m_servers.reserve(servers.size());
    for (const ServerEntry &e : servers) m_servers << shownServer(e);   // [rev2]
    merge();
}

ServerEntry ServerModel::shownServer(const ServerEntry &e)
{
    ServerEntry out = e;
    if (!e.ownName) out.name = mapText(e.name);
    if (!e.ownDescription && !e.description.isEmpty()) out.description = TypedText::outside(mapText(e.description));
    out.removeFile = mapText(e.removeFile);
    out.removeError = mapText(e.removeError);
    return out;
}

void ServerModel::setNodes(const QList<MapNode> &nodes)
{
    m_nodes = nodes;
    merge();
}

QString ServerModel::textOf(const NetRow &r, int column) const
{
    const RowColumn &c = m_columns.at(column);
    return c.text ? oneLine(c.text(r)) : QString();
}

QVariant ServerModel::sortOf(const NetRow &r, int column) const
{
    const RowColumn &c = m_columns.at(column);
    return c.sort ? c.sort(r) : QVariant(textOf(r, column).toCaseFolded());
}

QColor ServerModel::colorOf(const NetRow &r, int column) const
{
    const RowColumn &c = m_columns.at(column);
    if (c.color) {
        const QColor own = c.color(r);
        if (own.isValid())
            return own;
    }
    return r.hasServer ? stateColor(r.server.state) : QColor();
}

ServerModel::Change ServerModel::changeOf(const NetRow &before, const NetRow &now) const
{
    Change c;
    const bool sameKind = before.hasServer == now.hasServer && before.hasNode == now.hasNode;
    // a node alone that is the same node: nothing a column could read is new (the servers are few: always compared)
    if (sameKind && !now.hasServer && before.node == now.node)
        return c;
    bool text = false, sort = false, color = false;
    for (int col = 0; col < m_columns.size(); ++col) {
        const QString a = textOf(before, col), b = textOf(now, col);
        const bool t = a != b;
        // a sort value of its own can change under the same text ("5 min ago"); else it is the text
        const bool s = m_columns.at(col).sort ? sortOf(before, col) != sortOf(now, col) : t;
        const bool f = colorOf(before, col) != colorOf(now, col);
        if (!t && !s && !f)
            continue;
        if (c.first < 0)
            c.first = col;
        c.last = col;
        text |= t;
        sort |= s;
        color |= f;
    }
    if (!sameKind) {   // a server and a node joined or parted: the kind of the row
        c.first = 0;
        c.last = int(m_columns.size()) - 1;
        c.roles << KindRole;
    }
    if (text) c.roles << Qt::DisplayRole;
    if (sort) c.roles << SortRole;
    if (color) c.roles << Qt::ForegroundRole;
    if (c.roles.isEmpty() || c.last < 0)
        c = Change();
    return c;
}

// The rows of now: the servers in their order, then the nodes that are no server; one row per id
void ServerModel::merge()
{
    QList<NetRow> fresh;
    fresh.reserve(m_servers.size() + m_nodes.size());
    QHash<QString, int> at;
    for (const ServerEntry &e : std::as_const(m_servers)) {
        if (at.contains(e.id))
            continue;
        NetRow r;
        r.net = m_net;
        r.id = e.id;
        r.hasServer = true;
        r.server = e;
        at.insert(e.id, int(fresh.size()));
        fresh << r;
    }
    for (const MapNode &n : std::as_const(m_nodes)) {
        const auto it = at.constFind(n.id);
        if (it != at.constEnd()) {
            NetRow &r = fresh[it.value()];
            if (!r.hasNode) {   // a server's node; a second node of the same id is no second row
                r.hasNode = true;
                r.node = n;
            }
            continue;
        }
        if (m_nodeFilter && !m_nodeFilter(n))
            continue;
        NetRow r;
        r.net = m_net;
        r.id = n.id;
        r.hasNode = true;
        r.node = n;
        at.insert(n.id, int(fresh.size()));
        fresh << r;
    }

    // 1. the rows that are gone, a run at a time from the end
    for (int i = int(m_rows.size()) - 1; i >= 0; --i) {
        if (at.contains(m_rows.at(i).id))
            continue;
        int first = i;
        while (first > 0 && !at.contains(m_rows.at(first - 1).id))
            --first;
        beginRemoveRows(QModelIndex(), first, i);
        m_rows.erase(m_rows.begin() + first, m_rows.begin() + i + 1);
        endRemoveRows();
        i = first;
    }

    // 2. the rows that stay, in the network's order: one move when the network changed it
    QList<int> place;   // the place in `fresh` of each row that stays, in the order of the list
    place.reserve(m_rows.size());
    for (const NetRow &r : std::as_const(m_rows))
        place << at.value(r.id);
    if (!std::is_sorted(place.cbegin(), place.cend())) {
        emit layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);
        QList<int> byPlace(place.size());
        std::iota(byPlace.begin(), byPlace.end(), 0);
        std::sort(byPlace.begin(), byPlace.end(), [&place](int a, int b) { return place.at(a) < place.at(b); });
        QList<int> rowNow(place.size());
        QList<NetRow> moved;
        moved.reserve(m_rows.size());
        for (int i = 0; i < byPlace.size(); ++i) {
            rowNow[byPlace.at(i)] = i;
            moved << m_rows.at(byPlace.at(i));
        }
        m_rows = moved;
        const QModelIndexList from = persistentIndexList();
        QModelIndexList to;
        to.reserve(from.size());
        for (const QModelIndex &p : from)
            to << index(rowNow.value(p.row()), p.column());
        changePersistentIndexList(from, to);
        emit layoutChanged({}, QAbstractItemModel::VerticalSortHint);
    }

    // 3. what the rows that stay show now: one dataChanged per run of rows whose cells changed
    int runFirst = -1, runLast = -1, colFirst = 0, colLast = 0;
    QList<int> roles;
    const auto flush = [&] {
        if (runFirst < 0)
            return;
        emit dataChanged(index(runFirst, colFirst), index(runLast, colLast), roles);
        runFirst = -1;
        roles.clear();
    };
    for (int i = 0; i < m_rows.size(); ++i) {
        const NetRow &now = fresh.at(at.value(m_rows.at(i).id));
        const Change c = changeOf(m_rows.at(i), now);
        m_rows[i] = now;
        if (c.first < 0) {
            flush();
            continue;
        }
        if (runFirst < 0) {
            runFirst = i;
            colFirst = c.first;
            colLast = c.last;
        } else {
            colFirst = qMin(colFirst, c.first);
            colLast = qMax(colLast, c.last);
        }
        runLast = i;
        for (int r : c.roles)
            if (!roles.contains(r)) roles << r;
    }
    flush();

    // 4. the new rows at their places, a run at a time (the rows before a place are those of `fresh` already)
    QList<bool> stays(fresh.size(), false);
    for (const NetRow &r : std::as_const(m_rows))
        stays[at.value(r.id)] = true;
    for (int i = 0; i < fresh.size();) {
        if (stays.at(i)) {
            ++i;
            continue;
        }
        int end = i;
        while (end < fresh.size() && !stays.at(end))
            ++end;
        beginInsertRows(QModelIndex(), i, end - 1);
        for (int k = i; k < end; ++k)
            m_rows.insert(k, fresh.at(k));
        endInsertRows();
        i = end;
    }

    m_rowOf.clear();
    m_rowOf.reserve(m_rows.size());
    for (int i = 0; i < m_rows.size(); ++i)
        m_rowOf.insert(m_rows.at(i).id, i);
}

QModelIndex ServerModel::indexOf(const QString &id) const
{
    const auto it = m_rowOf.constFind(id);
    return it == m_rowOf.constEnd() ? QModelIndex() : index(it.value(), 0);
}

namespace {
// [rev2] a server's description as the State column says it: a text of ours translated (the values of others in it
// hidden while Hide Addresses is on), the server's own words by the rule of mapText and, while Hide Addresses is on,
// without the server's address or any other address in the free text
QString descriptionOf(const ServerEntry &e)
{
    if (e.ownDescription) {
        const TypedText typed = e.description.typed();
        return mapText(typed.isNull() ? coreText(e.description) : coreText(withoutOthersValues(typed)));
    }
    return withoutAddressesInText(withoutAddresses(mapText(e.description), {e.address}));
}
} // namespace

QString ServerModel::serverStatusText(const ServerEntry &e)
{
    switch (e.state) {
    case ConnState::Connected: {
        QStringList parts;
        // [ui-e] DHT bootstrap rows (BitTorrent, Kad, rats) count nodes, not users (qa-1 finding)
        const bool dht = e.net == Net::BitTorrent || e.net == Net::Kad || e.net == Net::Rats;
        // The core reports DHT rows in ServerEntry::nodes; an older plugin may still put the count in users.
        const qint64 nodes = e.nodes >= 0 ? e.nodes : (dht ? e.users : -1);
        const qint64 users = dht ? -1 : e.users;
        if (nodes >= 0)
            parts << (QObject::tr("%1 node(s)", nullptr, int(nodes)).arg(fmt::number(nodes)));
        if (users >= 0)
            parts << (QObject::tr("%1 user(s)", nullptr, int(users)).arg(fmt::number(users)));   // [qa-2] not "1 users"
        if (e.files >= 0)
            parts << (QObject::tr("%1 file(s)", nullptr, int(e.files)).arg(fmt::number(e.files)));
        return parts.isEmpty() ? QObject::tr("Ready") : QObject::tr("Ready (%1)").arg(parts.join(QStringLiteral(", ")));
    }
    case ConnState::Connecting:
        return QObject::tr("Connecting...");
    case ConnState::Error:
        return e.description.isEmpty() ? QObject::tr("Connection refused") : descriptionOf(e);
    case ConnState::Disabled:
        return QObject::tr("Disabled");
    default:
        return descriptionOf(e);   // [lang-1] typed per row
    }
}

QString ServerModel::networkStateText(const NetworkStatus &s, bool enabled, const ShownText &reachWords)
{
    // [ui-e] the original WinMX wording uses commas; [lang-1] each part in the language shown
    QString status;
    if (!s.statusText.typed().isNull()) {   // [lang-1] review 3: typed from the plugin
        status = coreText(s.statusText).replace(QStringLiteral(" \u00B7 "), QStringLiteral(", "));
    } else {
        QStringList parts = s.statusText.split(QStringLiteral(" \u00B7 "));
        for (QString &p : parts)
            p = coreText(p);
        status = parts.join(QStringLiteral(", "));
    }
    if (!enabled && (s.net != Net::Soulseek || status.isEmpty()))   // [slsk-1] it says what it needs (an account)
        status = QObject::tr("Disabled");
    else if (status.isEmpty())
        status = s.state == ConnState::Connected ? QObject::tr("Ready")
               : s.state == ConnState::Connecting ? QObject::tr("Connecting...")
                                                  : QObject::tr("Not connected");
    // [fw-ui] connected, but others cannot reach it: said in the row's own terse words, after its state
    if (enabled && s.state == ConnState::Connected && !reachWords.isEmpty())
        status += QStringLiteral(", ") + coreText(reachWords);
    return status;
}

QColor ServerModel::stateColor(ConnState s)
{
    switch (s) {
    case ConnState::Connected: return color(keys::colors::ServerConnected);
    case ConnState::Connecting: return color(keys::colors::ServerConnecting);
    case ConnState::Disabled: return color(ckeys::ListInactive);
    default: return color(keys::colors::ServerDisconnected);
    }
}

QString ServerModel::rowName(const NetRow &r)
{
    return oneLine(rownames::of(r));   // [iss-13] one line
}

QString ServerModel::nodeName(Net n, const MapNode &node)
{
    return oneLine(rownames::ofNode(n, node));
}

QString ServerModel::rowAddress(const NetRow &r)
{
    return oneLine(shownAddress(r.hasServer ? r.server.address : r.node.address));
}

QVariant ServerModel::headerData(int section, Qt::Orientation o, int role) const
{
    if (o != Qt::Horizontal || section < 0 || section >= m_columns.size())
        return {};
    if (role == Qt::DisplayRole)
        return m_columns.at(section).title;
    if (role == Qt::TextAlignmentRole)
        return int((m_columns.at(section).right ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
    return {};
}

QVariant ServerModel::data(const QModelIndex &i, int role) const
{
    if (!i.isValid() || i.row() >= m_rows.size() || i.column() >= m_columns.size())
        return {};
    const NetRow &r = m_rows.at(i.row());
    switch (role) {
    case Qt::DisplayRole: return textOf(r, i.column());
    case SortRole: return sortOf(r, i.column());
    case Qt::TextAlignmentRole: return int((m_columns.at(i.column()).right ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
    case Qt::ForegroundRole: {
        const QColor c = colorOf(r, i.column());
        return c.isValid() ? QVariant(c) : QVariant();
    }
    case IdRole: return r.id;
    case KindRole: return r.hasServer ? 1 : 2;
    default: return {};
    }
}

} // namespace mx::ui
