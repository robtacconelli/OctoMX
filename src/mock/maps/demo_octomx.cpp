// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] Demo core: the tab "OctoMX" of the Networks page. All data is invented: addresses of the ranges for
// documentation (192.0.2.0/24, 198.51.100.0/24, 203.0.113.0/24), names of free works, times counted from `now`.
// [maps-2] Typed as the plugin's map (mx/maps/octomx_map.h); the numbers from demo::Dice (demo_util.h).
#include "mock/maps/demo_maps.h"

#include "mock/maps/demo_util.h"
#include "mock/mock_data.h"
#include "mx/maps/octomx_map.h"

#include <QtCore/QCryptographicHash>

#include <cmath>

namespace mx::mock {

namespace om = mx::octomxmap;

namespace {
struct Link { const char *name, *address; om::Link link; bool inbound; int files, minutes; };
constexpr om::Link kTcp = om::Link::Tcp, kUdp = om::Link::Udp, kRelay = om::Link::Relay;
// the two seeds are rows of mock_data.cpp too: their id is the one there
const Link kLinks[] = {
    {"seed1", "seed1.octomx.example:6699", kTcp, false, 0, 1210},       {"seed2", "seed2.octomx.example:6699", kTcp, false, 0, 822},
    {"mapleleaf_12018", "203.0.113.146:6699", kUdp, false, 1584, 822},  {"pixelcat_00030", "192.0.2.107:6699", kTcp, false, 153, 500},
    {"redfox_53221", "", kRelay, false, 39, 63},                        {"quietriver_32892", "192.0.2.139:51123", kTcp, true, 512, 311},
    {"fernhollow_63739", "192.0.2.211:40118", kUdp, true, 26, 211},     {"tinkerbox_26836", "192.0.2.232:49920", kTcp, true, 44, 79},
    {"moonwalker_40162", "192.0.2.236:50212", kTcp, true, 8, 361},      {"quietriver_14704", "198.51.100.45:61044", kTcp, true, 218, 131},
    {"marmotwanderer_20391", "198.51.100.102:6699", kTcp, true, 1226, 178}, {"radiohut_15470", "192.0.2.32:58810", kTcp, true, 3, 776},
    {"bluenote_13148", "203.0.113.77:49501", kUdp, true, 670, 45},      {"driftwood_59762", "", kRelay, true, 402, 12},
    {"copperkettle_71903", "198.51.100.19:52300", kTcp, true, 91, 240}, {"owlish_30081", "203.0.113.9:50077", kTcp, true, 0, 5},
    {"sundial_44120", "192.0.2.88:49188", kTcp, true, 2310, 940},
};
const char *const kStems[] = {"driftwood", "pixelcat", "radiohut", "mapleleaf", "lanternfish", "oddsocks", "papercrane", "tumbleweed", "greenkite", "saltmarsh"};
const char *const kLines[] = {"DSL", "Cable", "FTTH", "VDSL", "4G", "Unknown"};

QByteArray hashOf(const QString &name) { return QCryptographicHash::hash(name.toUtf8(), QCryptographicHash::Sha256); }
// [maps-3] a user id as the plugin has it: 64 hex (the hash of the user's key); invented from the name
QString userIdOf(const QString &name) { return QString::fromLatin1(hashOf(QStringLiteral("octomx user ") + name).toHex()); }
// a link's id is that of the other node; the two seeds have the id mock_data.cpp gives them
QString linkId(const Link &l)
{
    const QString name = QString::fromLatin1(l.name);
    return name.startsWith(QLatin1String("seed")) ? QString::fromLatin1(l.address) : QString::fromLatin1(hashOf(QStringLiteral("node ") + name).toHex());
}
const QString kNewPeer = QStringLiteral("3f9a11c2");

om::Node userNode(MapNode &n, const QString &name, int files, qint64 now, demo::Dice &dice)
{
    om::Node d;
    d.kind = om::Kind::User;
    n.name = name;
    d.files = files;
    d.userId = userIdOf(name);
    n.place = QByteArray::fromHex(d.userId.left(16).toLatin1());   // as the plugin: the start of the user id
    d.program = QStringLiteral("OctoMX 6.%1").arg(10 + dice.below(4));
    d.line = QString::fromLatin1(kLines[dice.below(int(std::size(kLines)))]);
    d.onlineSince = now - (5 + dice.below(1500)) * qint64(60000);
    return d;
}

NetworkMap octomxMap(qint64 now)
{
    NetworkMap m;
    demo::Dice dice(0x0C70);
    om::Figures f;
    f.you = QStringLiteral("moonwalk_40162");
    f.files = 1284;
    m.detail = f;
    const QString hotLink = QStringLiteral("marmotwanderer_20391");   // on the demo's Hotlist, like helping_holly_88120; Wobbly_77777 is ignored there
    for (const Link &l : kLinks) {
        MapNode n;
        om::Node d = userNode(n, QString::fromLatin1(l.name), l.files, now, dice);
        n.id = linkId(l);
        n.address = QString::fromLatin1(l.address);
        d.link = l.link;
        d.inbound = l.inbound;
        d.linkedSince = now - l.minutes * qint64(60000);
        d.lastHeard = now - dice.below(4) * 1000;
        d.onlineSince = d.linkedSince - dice.below(90) * qint64(60000);
        d.hotlist = n.name == hotLink;
        n.detail = d;
        m.nodes << n;
    }
    MapNode fresh;                                       // its hello has not come
    om::Node waiting;
    fresh.id = QString::fromLatin1(hashOf(kNewPeer).toHex());
    waiting.kind = om::Kind::Connecting;
    fresh.address = QStringLiteral("203.0.113.201:50931");
    waiting.link = om::Link::Tcp;
    waiting.inbound = true;
    waiting.linkedSince = waiting.lastHeard = now - 1000;
    fresh.place = QByteArray::fromHex(fresh.id.left(16).toLatin1());   // no user yet: the start of the link's own id
    fresh.detail = waiting;
    m.nodes << fresh;
    for (int i = 0; i < 34; ++i) {
        const QString name = i == 0 ? QStringLiteral("helping_holly_88120")
                           : i == 7 ? QStringLiteral("Wobbly_77777")
                                    : QStringLiteral("%1_%2").arg(QString::fromLatin1(kStems[i % int(std::size(kStems))]), QString::number(dice.below(100000)).rightJustified(5, QLatin1Char('0')));
        MapNode n;
        om::Node d = userNode(n, name, i == 0 ? 412 : int(std::pow(10.0, dice.below(3600) / 1000.0)) - 1, now, dice);
        n.id = QStringLiteral("user:") + d.userId;
        n.address = demo::docAddress(30 + i * 7 + dice.below(7), 6699);
        d.lastHeard = now - dice.below(60) * 1000;
        d.hotlist = i == 0;
        d.ignored = i == 7;
        n.detail = d;
        m.nodes << n;
    }
    for (const ChatRoomInfo &r : rooms()) {              // those of the Chat page; the name there ends with "_<number>"
        MapNode n;
        om::Node d;
        n.id = om::roomNodeId(r.id);   // [maps-618] the id exactly, as safe text (roomIdOf() gives it back)
        d.kind = om::Kind::Room;
        d.joined = r.id == helpRoomName() || r.id == bigRoomName();
        n.name = r.name.section(QLatin1Char('_'), 0, 0);
        d.users = r.users;
        d.topic = r.topic;
        n.detail = d;
        m.nodes << n;
    }
    return m;
}

MapHistory octomxHistory(qint64 now)
{
    MapHistory h;
    demo::Dice dice(0x0C71);
    // per 10 seconds, received and sent, in tenths
    const int mean[om::kMessages][2] = {{86, 2}, {38, 3}, {196, 14}, {103, 5}, {15, 2}, {28, 1}};
    for (int k = 0; k < om::kMessages; ++k)
        for (int sent = 0; sent < 2; ++sent) {
            QList<qint64> v;
            for (int i = 0; i < 360; ++i) {
                const double want = mean[k][sent] / 10.0 * (1.0 + 0.35 * std::sin(i / 37.0 + k));
                v << qint64(want + dice.below(1000) / 1000.0 * (want < 2 ? 1.0 : want * 0.4));
            }
            h.series.insert(int(om::counterOf(om::Message(k), sent == 1, false)), v);
        }
    return h;
}
} // namespace

DemoNetwork demoOctomx()
{
    DemoNetwork d;
    for (const Link &l : kLinks) {                       // the links are servers as well, so Disconnect works on them
        ServerEntry e;
        e.net = Net::Overlay;
        e.id = linkId(l);
        if (e.id == QLatin1String(l.address)) continue;
        e.name = QString::fromLatin1(l.name);
        e.address = QString::fromLatin1(l.address);
        e.files = l.files;
        e.state = ConnState::Connected;
        d.servers << e;
    }
    ServerEntry fresh;
    fresh.net = Net::Overlay;
    fresh.id = QString::fromLatin1(hashOf(kNewPeer).toHex());
    fresh.name = QStringLiteral("OctoMX peer %1").arg(kNewPeer);
    fresh.ownName = true;                                // as the plugin: a text of ours with the peer's ID (hidden whole)
    fresh.address = QStringLiteral("203.0.113.201:50931");
    fresh.state = ConnState::Connecting;
    ServerEntry boot;                                    // added by the user, not linked now
    boot.net = Net::Overlay;
    boot.id = boot.address = QStringLiteral("198.51.100.240:6699");
    boot.name = QStringLiteral("Bootstrap peer");
    boot.ownName = true;                                 // as the plugin: a text of ours, translated where it is shown
    boot.state = ConnState::Disconnected;
    boot.isStatic = true;
    d.servers << fresh << boot;
    d.map = octomxMap;
    d.history = octomxHistory;
    return d;
}

} // namespace mx::mock
