// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] Demo core: the tab "BitTorrent" of the Networks page. All data is invented: addresses of the ranges for
// documentation (192.0.2.0/24, 198.51.100.0/24, 203.0.113.0/24, 2001:db8::/32), invented names, times counted from `now`.
#include "mock/maps/demo_maps.h"
#include "mock/maps/demo_util.h"

#include <algorithm>
#include <cmath>

#include "mx/maps/bittorrent_map.h"

namespace mx::mock {

namespace {
const QString kV4 = QStringLiteral("192.0.2.17:6881"), kV6 = QStringLiteral("[2001:db8:17::2]:6881");
const QString kAdded = QStringLiteral("198.51.100.24:6881");   // a node the user added that is in the table
constexpr int kStoredTorrents = 5;

QByteArray randomId(demo::Dice &g)
{
    QByteArray b(20, '\0');
    for (char &c : b) c = char(g.next());
    return b;
}

// an ID that shares exactly `bits` bits with `own`
QByteArray idNear(const QByteArray &own, int bits, demo::Dice &g)
{
    QByteArray id = randomId(g);
    for (int i = 0; i <= bits; ++i) {
        const char mask = char(0x80 >> (i % 8));
        const char want = i < bits ? char(own.at(i / 8) & mask) : char(~own.at(i / 8) & mask);
        id[i / 8] = char((id.at(i / 8) & ~mask) | want);
    }
    return id;
}

QByteArray distance8(const QByteArray &a, const QByteArray &b)
{
    QByteArray d(8, '\0');
    for (int i = 0; i < 8; ++i) d[i] = char(a.at(i) ^ b.at(i));
    return d;
}

btmap::Table addTable(NetworkMap &m, demo::Dice &g, qint64 now, const QString &key, bool ipv6, const QByteArray &own, const QList<int> &inUse)
{
    btmap::Table t;
    t.key = key;
    t.ipv6 = ipv6;
    t.ownId = own;
    int number = 0;
    for (int bucket = 0; bucket < inUse.size(); ++bucket) {
        t.inUse << inUse.at(bucket);
        t.spare << (bucket < 4 ? 8 : g.below(9) * (bucket < 16) + g.below(2));
        for (int i = 0; i < inUse.at(bucket); ++i, ++number) {
            MapNode n;
            const int port = number % 4 ? 1025 + g.below(60000) : 6881;
            n.address = ipv6 ? demo::docAddress6(16 + number, port) : demo::docAddress(number, port);
            if (!ipv6 && number == 40) n.address = kAdded;
            n.id = n.address;
            const QByteArray id = idNear(own, bucket, g);
            n.place = distance8(id, own);
            btmap::Node d;
            d.table = key;
            d.nodeId = id;
            d.seenSince = now - (g.chance(78) ? 1000 * qint64(900 + g.below(5400)) : 1000 * qint64(g.below(880)));
            n.detail = d;
            m.nodes << n;
        }
    }
    return t;
}

NetworkMap demoMap(qint64 now)
{
    NetworkMap m;
    demo::Dice g(20261224);
    const QByteArray own4 = randomId(g), own6 = randomId(g);
    // 412 nodes, as the state of the network says
    btmap::Table v4 = addTable(m, g, now, kV4, false, own4, {126, 63, 32, 15, 7, 6, 8, 6, 8, 6, 7, 6, 7, 6, 8, 8, 6, 6, 4, 1});
    btmap::Table v6 = addTable(m, g, now, kV6, true, own6, {38, 19, 9, 5, 3, 1, 1});
    std::stable_sort(m.nodes.begin(), m.nodes.end(), [](const MapNode &a, const MapNode &b) { return a.place < b.place; });
    struct Demo { const char *name; btmap::RunKind kind; int secs, waiting, answers, timeouts, left; bool ipv6; };
    static const Demo runs[] = {
        {"Harbour at Dawn (1080p)", btmap::RunKind::FindPeers, 2, 3, 41, 6, 12, false},
        {"garden-tour-2026.mkv", btmap::RunKind::FindPeers, 4, 2, 28, 3, 5, false},
        {"Night Market Walk", btmap::RunKind::FindPeers, 5, 5, 7, 1, 38, false},
        {"", btmap::RunKind::FindPeers, 7, 2, 19, 2, 6, false},   // [maps-618] a seed of the library: no Transfers row, no name

        {"", btmap::RunKind::Refresh, 9, 1, 15, 0, 2, false},
        {"Harbour at Dawn (1080p)", btmap::RunKind::FindPeers, 2, 4, 11, 2, 9, true},
    };
    for (const Demo &d : runs) {
        MapRun r;
        r.subject = QString::fromLatin1(d.name);
        const QByteArray own = d.ipv6 ? own6 : own4;
        r.target = d.kind == btmap::RunKind::Refresh ? idNear(own, 14, g) : randomId(g);
        r.started = now - d.secs * 1000;
        r.asked = d.waiting + d.answers + d.timeouts;
        r.answered = d.answers;
        r.results = -1;
        r.id = QStringLiteral("%1 %2").arg(d.ipv6 ? kV6 : kV4, QString::fromLatin1(r.target.toHex()));
        btmap::Run run;
        run.kind = d.kind;
        run.table = d.ipv6 ? kV6 : kV4;
        run.waiting = d.waiting;
        run.timeouts = d.timeouts;
        run.left = d.left;
        r.detail = run;
        ++(d.ipv6 ? v6 : v4).lookups;
        m.runs << r;
    }
    std::stable_sort(m.runs.begin(), m.runs.end(), [](const MapRun &a, const MapRun &b) { return a.started > b.started; });   // the newest first
    btmap::Figures f;
    f.tables = {v4, v6};
    f.storedTorrents = kStoredTorrents;
    m.detail = f;
    return m;
}

MapHistory demoHistory(qint64 now)
{
    using C = btmap::Counter;
    MapHistory h;
    constexpr int kSteps = 360;
    demo::Dice g(6881);
    // messages in 10 seconds: a height, how much it sways, how much it jumps
    auto line = [&](C c, double base, double sway, double jump) {
        QList<qint64> v;
        const double phase = g.below(628) / 100.0;
        for (int i = 0; i < kSteps; ++i)
            v << qMax<qint64>(0, qRound64(base + sway * std::sin(i / 41.0 + phase) + jump * (g.below(2001) / 1000.0 - 1.0)));
        h.series.insert(int(c), v);
    };
    line(C::FindPeersIn, 74, 14, 9);
    line(C::FindNodeIn, 46, 9, 7);
    line(C::AnnounceIn, 9, 3, 3);
    line(C::PingIn, 21, 5, 5);
    line(C::FindPeersOut, 48, 10, 9);
    line(C::AnnounceOut, 8, 2, 3);
    line(C::PingOut, 14, 3, 4);
    for (int i = 200; i < 212; ++i) h.series[int(C::FindPeersOut)][i] += (212 - i) * 9;   // torrents that were started
    h.series.insert(int(C::Nodes), QList<qint64>(kSteps, 412));
    h.series.insert(int(C::Stored), QList<qint64>(kSteps, kStoredTorrents));
    return h;
}

ServerEntry added(const QString &address, const QString &name)
{
    ServerEntry e;
    e.net = Net::BitTorrent;
    e.id = e.address = address;
    e.name = name;
    e.state = ConnState::Connected;
    e.isStatic = true;
    return e;
}
}

DemoNetwork demoBittorrent()
{
    DemoNetwork d;
    d.servers = {added(kAdded, kAdded.section(QLatin1Char(':'), 0, 0)),
                 added(QStringLiteral("udp://tracker.example.org:6969/announce"), QStringLiteral("tracker.example.org"))};
    d.map = demoMap;
    d.history = demoHistory;
    return d;
}

} // namespace mx::mock
