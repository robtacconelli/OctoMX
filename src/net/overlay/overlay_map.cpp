// SPDX-License-Identifier: GPL-3.0-or-later
// Net::Overlay: [maps-1] the network's map (mx/maps/octomx_map.h, docs/designs/network-maps/octomx.md).
// Everything comes from what the running node holds in memory. While it runs hidden over I2P that is the hidden
// identity's: its links, users and rooms; an open address somebody announced is left out.
#include "overlay_plugin_impl.h"

#include "i2p_node.h"
#include "mx/maps/octomx_map.h"

#include <algorithm>

namespace mx::ovl {

namespace om = mx::octomxmap;   // (OverlayPlugin has a Room of its own)

namespace {
constexpr int kMapRooms = 40;                      // the largest ones and those joined
constexpr qint64 kClockSlackMs = 10 * 60 * 1000;   // a user's clock may be ahead by this much

// the kind of a signed message by its topic; false: none the map counts
bool messageOf(const QString &topic, om::Message *m)
{
    if (topic == QLatin1String(kTopicPresence)) *m = om::Message::Presence;
    else if (topic == QLatin1String(kTopicRooms)) *m = om::Message::RoomList;
    else if (topic == QLatin1String(kTopicSearch)) *m = om::Message::Searches;
    else if (topic == QLatin1String(kTopicRelay)) *m = om::Message::Relayed;
    else if (topic == QLatin1String(kTopicHashLinks)) *m = om::Message::HashLinks;
    else if (topic.startsWith(QLatin1String("mx/room/"))) *m = om::Message::Rooms;
    else return false;
    return true;
}
QByteArray placeOf(const QString &hexId) { return QByteArray::fromHex(hexId.left(16).toLatin1()); }
om::Link linkOf(const QString &transport)
{
    return transport == QLatin1String("tcp")   ? om::Link::Tcp
         : transport == QLatin1String("udp")   ? om::Link::Udp
         : transport == QLatin1String("relay") ? om::Link::Relay
         : transport == QLatin1String("i2p")   ? om::Link::I2p
                                               : om::Link::Other;
}
} // namespace

void OverlayPlugin::countMessage(const QString &topic, bool sent)
{
    if (sent && m_peers.isEmpty()) return;   // nobody to send it to
    if (om::Message m; messageOf(topic, &m)) ++m_mapMessages[hiddenMode() ? 1 : 0][int(m)][sent ? 1 : 0];
}

QList<MapCounter> OverlayPlugin::mapCounters() const
{
    const bool hidden = hiddenMode();
    QList<MapCounter> out;
    for (int k = 0; k < om::kMessages; ++k)
        for (int sent = 0; om::speaksOf(om::Message(k), hidden) && sent < 2; ++sent)
            out << mapCounter(om::counterOf(om::Message(k), sent == 1, hidden), m_mapMessages[hidden ? 1 : 0][k][sent], false);
    return out;
}

NetworkMap OverlayPlugin::networkMap() const
{
    NetworkMap map;
    if (!m_running || !m_node) return map;
    const bool hidden = hiddenMode();
    om::Figures f;
    f.you = mapText(m_displayName);
    f.files = int(m_shared.size());
    f.hidden = hidden;
    map.detail = f;

    auto shown = [hidden](const QString &address) {   // hidden: I2P addresses only
        return hidden && !I2pNode::isI2pAddress(address) ? QString() : mapText(address);
    };
    auto fillUser = [&](MapNode &n, om::Node &d, const QString &uid, const UserInfo &u) {
        d.kind = om::Kind::User;
        n.name = mapText(u.name.isEmpty() ? userRefFor(uid).name : u.name);
        d.files = u.filesTold ? u.files : -1;   // [maps-2] not said: no number, where the user lists show 0
        d.userId = uid;
        d.program = mapText(u.client).trimmed();
        d.line = mapText(u.conn);
        // [maps-3] judged against when it was told, not against now: a map in which nothing happened is the one before
        if (u.sinceMs > 0 && u.lastSeenMs > 0 && u.sinceMs < u.lastSeenMs + kClockSlackMs) d.onlineSince = u.sinceMs;
        d.hotlist = onHotlist(uid);
        d.ignored = isIgnoredUser(uid);
    };
    auto byId = [](const MapNode &a, const MapNode &b) { return a.id < b.id; };

    // the links, as servers() has them; [maps-3] more than a map holds: the rest is counted
    QSet<QString> linked;
    const QList<RatsPeer> links = m_mapLinksForTest.isEmpty() ? m_node->peers() : m_mapLinksForTest;
    for (const RatsPeer &p : links) {
        const QString uid = m_nodeUser.value(p.id);
        const UserInfo *u = uid.isEmpty() ? nullptr : user(uid);
        if (u) linked.insert(uid);   // not listed as known through others, also when the link is left out
        if (map.nodes.size() >= kMapMaxNodes) {
            ++map.nodesLeftOut;
            continue;
        }
        MapNode n;
        om::Node d;
        n.id = mapText(p.id);   // 64 hex (rats_node.h): as every text of a map all the same
        n.address = shown(p.address);
        d.link = linkOf(p.transport);
        d.inbound = p.inbound;
        const auto st = m_peers.constFind(p.id);
        if (st != m_peers.constEnd()) {
            d.linkedSince = st->connectedMs;
            // [maps-3] whole seconds, as the view says an age: the map changes no more often than its words can
            d.lastHeard = st->lastHeardMs / 1000 * 1000;
        }
        if (u) {
            fillUser(n, d, uid, *u);
            // a second link to the same user (one open, one over I2P) gets a place of its own
            n.place = placeOf(u->nodeId == p.id ? uid : p.id);
        } else {
            d.kind = om::Kind::Connecting;
            n.place = placeOf(p.id);
        }
        n.detail = d;
        map.nodes << n;
    }
    std::sort(map.nodes.begin(), map.nodes.end(), byId);

    // rooms: roomList() has the largest first
    QList<MapNode> rooms;
    for (const ChatRoomInfo &r : roomList()) {
        const auto own = m_rooms.constFind(r.id);
        const bool joined = own != m_rooms.constEnd() && own->joined;
        if (!joined && rooms.size() >= kMapRooms) continue;
        MapNode n;
        om::Node d;
        n.id = om::roomNodeId(r.id);   // [maps-618] the id exactly, as safe text (roomIdOf() gives it back)
        d.kind = om::Kind::Room;
        d.joined = joined;
        n.name = mapText(r.name);
        d.users = r.users;
        d.topic = mapText(r.topic);
        n.detail = d;
        rooms << n;
    }
    if (const qsizetype room = qMax<qsizetype>(0, kMapMaxNodes - map.nodes.size()); rooms.size() > room) {   // [maps-3]
        map.nodesLeftOut += int(rooms.size() - room);
        rooms.resize(room);
    }
    map.nodes << rooms;

    // everybody else who is online. Too many: those of the Hotlist stay, then those with the most files. The choice is made
    // on light tuples, the nodes are built only for those kept
    struct Candidate {
        bool hot;
        qint64 files;
        QHash<QString, UserInfo>::const_iterator user;
    };
    QList<Candidate> candidates;
    for (auto it = m_users.cbegin(); it != m_users.cend(); ++it)
        if (it->online && !linked.contains(it.key())) candidates.append({onHotlist(it.key()), it->files, it});
    const int left = qMax(0, kMapMaxNodes - int(map.nodes.size()));
    if (candidates.size() > left) {
        const auto first = [](const Candidate &a, const Candidate &b) {
            if (a.hot != b.hot) return a.hot;
            return a.files != b.files ? a.files > b.files : a.user.key() < b.user.key();
        };
        std::nth_element(candidates.begin(), candidates.begin() + left, candidates.end(), first);
        map.nodesLeftOut += int(candidates.size()) - left;
        candidates.resize(left);
    }
    QList<MapNode> known;
    known.reserve(candidates.size());
    for (const Candidate &c : std::as_const(candidates)) {
        MapNode n;
        om::Node d;
        n.id = QStringLiteral("user:") + c.user.key();
        fillUser(n, d, c.user.key(), *c.user);
        d.lastHeard = c.user->lastSeenMs;
        n.detail = d;
        n.place = placeOf(c.user.key());
        for (const QString &a : c.user->addrs)   // the first one others can dial; an I2P one only when there is no other
            if (const QString s = shown(a); !s.isEmpty() && (n.address.isEmpty() || (I2pNode::isI2pAddress(n.address) && !I2pNode::isI2pAddress(a))))
                n.address = s;
        known << n;
    }
    std::sort(known.begin(), known.end(), byId);
    map.nodes << known;
    return map;
}

} // namespace mx::ovl
