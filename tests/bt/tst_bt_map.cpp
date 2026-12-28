// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the BitTorrent DHT (bt_map.cpp, mx/maps/bittorrent_map.h): what a made state becomes; and with the
// program's session in a DHT of this test (fake_dht.h, on the loopback of Linux; [maps-618] no namespace of its own)
// that nothing is asked while nobody watches, that nodes and buckets agree, that a lookup for an own torrent has its
// name, and that reading the map puts nothing on the network.
// [maps-618] The plugin keeps a map only while the tab is watched and forgets the lookups with the search history; the
// counters stop with the network; the names of the counters are ones libtorrent has; only the kept lookups are named.
#include <QtCore/QScopeGuard>
#include <QtTest/QtTest>

#include <climits>

#include <libtorrent/session_stats.hpp>

#include "bt_map.h"
#include "bt_plugin_impl.h"
#include "bt_test_util.h"
#include "fake_dht.h"
#include "mx/maps/bittorrent_map.h"
#include "mx/net_policy.h"

using namespace bttest;
using namespace dhttest;
using namespace mx;

namespace {
QByteArray id20(const char *firstHex)
{
    QByteArray b = QByteArray::fromHex(firstHex);
    return b + QByteArray(20 - b.size(), '\0');
}
QString noName(const QByteArray &) { return {}; }

// [maps-618] a helper that hands out a pointer or a reference into its argument takes a map that lives on: never a
// temporary one (the deleted overloads say so at compile time)
const MapNode *nodeAt(const NetworkMap &m, const QString &id)
{
    for (const MapNode &n : m.nodes)
        if (n.id == id) return &n;
    return nullptr;
}
const MapNode *nodeAt(NetworkMap &&, const QString &) = delete;
int sum(const QList<int> &l)
{
    int s = 0;
    for (const int v : l) s += v;
    return s;
}
qint64 counter(const NetworkPlugin &p, btmap::Counter key)
{
    for (const MapCounter &c : p.mapCounters())
        if (c.key == int(key)) return c.value;
    return -1;
}
// [maps-618] the typed parts; a map of a DHT that does not run has none (null)
const btmap::Figures *figuresOf(const NetworkMap &m) { return m.detail.get<btmap::Figures>(); }
const btmap::Figures *figuresOf(NetworkMap &&) = delete;
bool hasFigures(const NetworkMap &m) { return m.detail.get<btmap::Figures>() != nullptr; }   // also of a temporary map
const btmap::Node &btOf(const MapNode &n)
{
    static const btmap::Node none;
    const btmap::Node *d = n.detail.get<btmap::Node>();
    return d ? *d : none;
}
const btmap::Node &btOf(MapNode &&) = delete;
const btmap::Run &runOf(const MapRun &r)
{
    static const btmap::Run none;
    const btmap::Run *d = r.detail.get<btmap::Run>();
    return d ? *d : none;
}
const btmap::Run &runOf(MapRun &&) = delete;
}

class TstBtMap : public QObject {
    Q_OBJECT
private slots:
    void aMadeState();
    void limits();
    void countersLibtorrentHas();
    void aMapCrossesAsOneCopy();
    void keptOnlyWhileWatched();
    void inADhtOfItsOwn();
    void closingWhileAnAnswerIsOnItsWay();
};

void TstBtMap::aMadeState()
{
    bt::DhtTable v6;
    v6.ipv6 = true;
    v6.local = QStringLiteral("[2001:db8::1]:6881");
    v6.ownId = id20("ff");
    v6.inUse = {1};
    v6.spare = {0};
    v6.live = {{id20("00"), QStringLiteral("[2001:db8::7]:6881")}};
    v6.lookups = {{id20("ab"), "get_peers", 1, 2, 3, 4}};
    bt::DhtTable v4;
    v4.local = QStringLiteral("192.0.2.1:6881");
    v4.ownId = id20("f0");
    v4.inUse = {1, 0, 0, 0, 1};
    v4.spare = {2, 0, 0, 0, 0};
    v4.live = {{id20("70"), QStringLiteral("198.51.100.4:6881")}, {id20("f8"), QStringLiteral("198.51.100.5:1024")}};
    v4.lookups = {{id20("ab"), "get_peers", 3, 41, 6, 12}, {id20("ab"), "get_peers", 1, 0, 0, 9}, {id20("f1"), "bootstrap", 1, 0, 0, 0},
                  {id20("01"), "sample_infohashes", 0, 0, 0, 0}};
    bt::DhtTable second = v4;                  // another connection that knows one of the same nodes
    second.local = QStringLiteral("192.0.2.9:6881");
    second.live = {v4.live.first()};
    second.lookups.clear();

    bt::MapMemory memory;
    const auto name = [](const QByteArray &h) { return h == id20("ab") ? QStringLiteral("Harbour\n at Dawn") : QString(); };
    const NetworkMap m = bt::dhtMap({v6, second, v4}, memory, name, 5, 1000);
    QCOMPARE(m.id, MapId::None);               // [maps-618] the hub writes which map it is
    QCOMPARE(m.taken, 0);                      // [maps-618] L17: the hub writes when it took the map
    QVERIFY(figuresOf(m));
    const QList<btmap::Table> tables = figuresOf(m)->tables;
    QCOMPARE(tables.size(), 3);                // IPv4 first
    QCOMPARE(tables.at(0).key, v4.local);
    QCOMPARE(tables.at(0).ownId, v4.ownId);
    QCOMPARE(tables.at(0).inUse, (QList<int>{1, 0, 0, 0, 1}));
    QCOMPARE(tables.at(0).spare, (QList<int>{2, 0, 0, 0, 0}));
    QCOMPARE(tables.at(0).lookups, 4);
    QVERIFY(!tables.at(0).ipv6 && !tables.at(1).ipv6 && tables.at(2).ipv6);
    QCOMPARE(figuresOf(m)->storedTorrents, 5);

    QCOMPARE(m.nodes.size(), 4);               // the node of both IPv4 tables once in each
    const MapNode *farNode = nodeAt(m, QStringLiteral("198.51.100.4:6881")), *nearNode = nodeAt(m, QStringLiteral("198.51.100.5:1024"));
    QVERIFY(farNode && nearNode);
    QCOMPARE(farNode->place, QByteArray::fromHex("8000000000000000"));   // XOR with the own ID of its table
    QCOMPARE(nearNode->place, QByteArray::fromHex("0800000000000000"));
    QCOMPARE(btOf(*farNode).table, v4.local);
    QCOMPARE(btOf(*nearNode).nodeId, id20("f8"));
    QCOMPARE(m.nodes.first().id, nearNode->id);    // the closest first
    QCOMPARE(btOf(*farNode).seenSince, 1000);
    QVERIFY(farNode->name.isEmpty() && farNode->detail.get<btmap::Node>());

    QCOMPARE(m.runs.size(), 5);
    int named = 0, refresh = 0, other = 0;
    QSet<QString> runIds;
    for (const MapRun &r : m.runs) {
        runIds << r.id;
        QCOMPARE(r.started, 1000);
        QVERIFY(r.steps.isEmpty());
        QVERIFY(r.detail.get<btmap::Run>());
        const btmap::Run &l = runOf(r);
        named += l.kind == btmap::RunKind::FindPeers && r.subject == QStringLiteral("Harbour at Dawn");
        refresh += l.kind == btmap::RunKind::Refresh && r.subject.isEmpty();
        other += l.kind == btmap::RunKind::OtherLookup;
        QCOMPARE(r.asked, r.answered + l.waiting + l.timeouts);
        QCOMPARE(r.stepsLeftOut, r.asked);     // [maps-618] review 1: no node is a step, every asked one is left out
        QCOMPARE(r.results, -1);               // libtorrent does not say what a lookup found
        if (r.answered == 41) QCOMPARE(l.left, 12);
        if (r.answered == 41) QCOMPARE(l.table, v4.local);
    }
    QCOMPARE(runIds.size(), 5);
    QCOMPARE(named, 3);
    QCOMPARE(refresh, 1);
    QCOMPARE(other, 1);

    // later: what stayed keeps the time it was seen first, what left and came back is new, the same state is no change
    QVERIFY(bt::dhtMap({v4, second, v6}, memory, name, 5, 2000) == m);
    // [maps-618] review 4: a minute later with nothing changed, still the same map (times are points, no ages)
    QVERIFY(bt::dhtMap({v4, second, v6}, memory, name, 5, 61000) == m);
    v4.live.removeFirst();
    bt::dhtMap({v4}, memory, name, 5, 3000);
    v4.live.prepend({id20("70"), QStringLiteral("198.51.100.4:6881")});
    const NetworkMap back = bt::dhtMap({v4}, memory, name, 5, 4000);
    QCOMPARE(btOf(*nodeAt(back, QStringLiteral("198.51.100.4:6881"))).seenSince, 4000);
    QCOMPARE(btOf(*nodeAt(back, QStringLiteral("198.51.100.5:1024"))).seenSince, 1000);
    QVERIFY(!hasFigures(bt::dhtMap({}, memory, noName, 0, 5000)));
}

void TstBtMap::limits()
{
    bt::DhtTable t;
    t.ownId = QByteArray(20, '\0');
    t.local = QStringLiteral("192.0.2.1:6881");
    for (int i = 0; i < kMapMaxNodes + 50; ++i) {
        QByteArray id(20, '\0');
        id[0] = char(i >> 8);
        id[1] = char(i);
        id[2] = 1;
        t.live.prepend({id, QStringLiteral("198.51.100.%1:%2").arg(i % 254 + 1).arg(1024 + i)});
    }
    for (int i = 0; i < kMapOwnRuns + 7; ++i) t.lookups << bt::DhtTable::Lookup{QByteArray(20, char(i)), "get_peers", 1, 0, 0, 0};
    bt::MapMemory memory;
    int named = 0;                             // [maps-618] L4: only the lookups that stay are named
    const NetworkMap m = bt::dhtMap({t}, memory, [&named](const QByteArray &) { ++named; return QString(); }, 0, 1);
    QCOMPARE(named, kMapOwnRuns);
    QCOMPARE(m.nodes.size(), kMapMaxNodes);
    QCOMPARE(m.nodesLeftOut, 50);
    QVERIFY(nodeAt(m, QStringLiteral("198.51.100.1:1024")));        // the closest ones stay
    QCOMPARE(m.runs.size(), kMapOwnRuns);
    for (const MapRun &r : m.runs) QVERIFY(r.detail.get<btmap::Run>());
    QCOMPARE(figuresOf(m)->tables.first().lookups, kMapOwnRuns + 7);
}

// [maps-618] the counters of the map are ones this libtorrent has, under the keys of mx/maps/bittorrent_map.h, each once
void TstBtMap::countersLibtorrentHas()
{
    using C = btmap::Counter;
    const QList<QPair<int, QByteArray>> want{{int(C::Nodes), "dht.dht_nodes"},
                                             {int(C::Stored), "dht.dht_torrents"},
                                             {int(C::FindNodeIn), "dht.dht_find_node_in"},
                                             {int(C::FindPeersIn), "dht.dht_get_peers_in"},
                                             {int(C::AnnounceIn), "dht.dht_announce_peer_in"},
                                             {int(C::PingIn), "dht.dht_ping_in"},
                                             {int(C::FindPeersOut), "dht.dht_get_peers_out"},
                                             {int(C::AnnounceOut), "dht.dht_announce_peer_out"},
                                             {int(C::PingOut), "dht.dht_ping_out"}};
    QList<QPair<int, QByteArray>> got;
    for (const bt::DhtMetric &m : bt::dhtMetrics()) {
        got << qMakePair(int(m.counter), QByteArray(m.lt));
        QVERIFY2(lt::find_metric_idx(m.lt) >= 0, m.lt);
        QCOMPARE(m.level, m.counter == C::Nodes || m.counter == C::Stored);
    }
    QCOMPARE(got, want);
}

// [maps-618] The worker posts its map to the plugin's thread (Worker::tellMap): what arrives shares every list and
// every part with what the worker made, so the crossing costs reference counts only, and it was made of plain values
// (DhtTable, read from libtorrent on the worker): the plugin's thread gets nothing of libtorrent to touch
void TstBtMap::aMapCrossesAsOneCopy()
{
    struct Made {
        const void *nodes = nullptr, *runs = nullptr, *figures = nullptr, *node = nullptr, *run = nullptr;
    } made;
    NetworkMap arrived;
    QObject plugin;                            // lives on this thread, as the plugin does
    QThread *worker = QThread::create([&made, &plugin, &arrived] {
        bt::DhtTable t;
        t.local = QStringLiteral("192.0.2.1:6881");
        t.ownId = id20("f0");
        t.inUse = {1, 0, 0, 0, 1};
        t.spare = {0, 0, 0, 0, 0};
        t.live = {{id20("70"), QStringLiteral("198.51.100.4:6881")}, {id20("f8"), QStringLiteral("198.51.100.5:1024")}};
        t.lookups = {{id20("ab"), "get_peers", 3, 41, 6, 12}};
        bt::MapMemory memory;
        const NetworkMap m = bt::dhtMap({t}, memory, noName, 3, 1000);
        made = {m.nodes.constData(), m.runs.constData(), m.detail.get<btmap::Figures>(), m.nodes.first().detail.get<btmap::Node>(),
                m.runs.first().detail.get<btmap::Run>()};
        QMetaObject::invokeMethod(&plugin, [m, &arrived] { arrived = m; }, Qt::QueuedConnection);   // as Worker::post
    });
    worker->start();
    QVERIFY(worker->wait(60000));
    delete worker;                             // the worker's own copy is gone
    QTRY_VERIFY(!arrived.nodes.isEmpty());     // the queued call
    QVERIFY(made.figures && made.node && made.run);
    QCOMPARE(static_cast<const void *>(arrived.nodes.constData()), made.nodes);
    QCOMPARE(static_cast<const void *>(arrived.runs.constData()), made.runs);
    QCOMPARE(static_cast<const void *>(arrived.detail.get<btmap::Figures>()), made.figures);
    QCOMPARE(static_cast<const void *>(arrived.nodes.first().detail.get<btmap::Node>()), made.node);
    QCOMPARE(static_cast<const void *>(arrived.runs.first().detail.get<btmap::Run>()), made.run);
    QCOMPARE(arrived.detail.get<btmap::Figures>()->storedTorrents, 3);
}

// [maps-618] L2, L3: the plugin keeps the worker's map only while the tab is watched, a map on its way after that is
// dropped, the user's clearing of the search history takes the lookups (with the names of the user's torrents) away at
// once, and the counters end with the network. Without a DHT to reach: the session's own table is enough
void TstBtMap::keptOnlyWhileWatched()
{
    const QString root = freshDir(QStringLiteral("map-kept"));
    Node a(root + QStringLiteral("/a"));
    a.create();
    a.settings.setValue(QString(keys::bt::Dht), true);
    a.settings.setValue(QString(keys::bt::DhtBootstrapNodes), QStringList());
    QVERIFY(a.start());
    auto *p = static_cast<bt::BtPlugin *>(a.plugin.get());
    QSignalSpy ready(p, &NetworkPlugin::mapReady);
    p->setMapWatched(true);
    QTRY_VERIFY_WITH_TIMEOUT(hasFigures(p->networkMap()), 20000);           // the session's table, read by the worker
    QTRY_VERIFY_WITH_TIMEOUT(!p->mapCounters().isEmpty(), 20000);          // from the statistics, once a second
    // a map with a lookup for a torrent of the user, as the worker sends it
    NetworkMap made = p->networkMap();
    MapRun r;
    r.id = QStringLiteral("192.0.2.1:6881 get_peers ab");
    r.subject = QStringLiteral("Harbour at Dawn");
    btmap::Run run;
    run.kind = btmap::RunKind::FindPeers;
    run.waiting = 1;
    r.detail = run;
    made.runs << r;
    p->wMap(made);
    QCOMPARE(p->networkMap().runs.size(), 1);
    QCOMPARE(p->networkMap().runs.constData(), made.runs.constData());   // kept as it came: no copy of its own
    // the search history is cleared: the lookups go now, and the tab is told
    ready.clear();
    p->forgetMapRuns();
    QVERIFY(p->networkMap().runs.isEmpty());                         // with their parts
    QVERIFY(hasFigures(p->networkMap()));                              // the table is no history
    QCOMPARE(ready.count(), 1);
    // nobody watches: nothing kept, and a map that was on its way is not taken
    p->setMapWatched(false);
    QVERIFY(!hasFigures(p->networkMap()) && p->networkMap().nodes.isEmpty());
    p->wMap(made);
    QVERIFY(p->networkMap().runs.isEmpty() && !hasFigures(p->networkMap()));
    QCOMPARE(ready.count(), 1);
    // stopped: no counters, and none taken that were on their way
    const QList<MapCounter> counters = p->mapCounters();
    p->stop();
    QVERIFY(p->mapCounters().isEmpty());
    p->wMapCounters(counters);
    QVERIFY(p->mapCounters().isEmpty());
    a.destroy();
}

// The map read from a real libtorrent session in a DHT of this test (fake_dht.h): the tables agree with the nodes, the
// nodes are the DHT's own, reading sends nothing, a lookup for an own torrent has its name, no map while nobody
// watches and nothing remembered from before, an empty map when the DHT is switched off. No other row reads libtorrent.
// [maps-618] review 7: on the loopback as it is (127.100.0.0/15 and 127.99.0.1, routed there by Linux without any
// address added), so it runs in the gate's unshare -rn too, where no namespace of its own can be made
void TstBtMap::inADhtOfItsOwn()
{
#ifndef Q_OS_LINUX
    QSKIP("the DHT of this test sits on 127.100.0.0/15, which only Linux routes to the loopback without aliases");
#endif
    constexpr int kEnough = 32;               // nodes in the table: several buckets; the table of this DHT holds 55 to 95
    FakeDht dht;
    QVERIFY2(dht.start(512, 127), "the DHT nodes could not bind their addresses");
    const QString own = QStringLiteral("127.99.0.1");
    netpolicy::setAdapterResolver([](const QString &wanted) {   // the program's address, as if an adapter had it
        netpolicy::Adapter x;
        x.wanted = x.name = wanted;
        x.addresses = {QHostAddress(wanted)};
        return x;
    });
    const auto realAdapters = qScopeGuard([] { netpolicy::setAdapterResolver({}); });
    const QString root = freshDir(QStringLiteral("map"));
    makeFile(root + QStringLiteral("/dl/Harbour at Dawn.bin"), 300000, 11);
    Node a(root + QStringLiteral("/a"));
    a.create();
    a.settings.setValue(QString(keys::connection::BindInterface), own);
    a.settings.setValue(QString(keys::bt::Dht), true);
    a.settings.setValue(QString(keys::bt::DhtBootstrapNodes), dht.bootstrap(8));
    NetworkPlugin *p = a.plugin.get();
    QVERIFY(p->hasMap());
    QSignalSpy ready(p, &NetworkPlugin::mapReady);
    QVERIFY(a.start());
    // the table fills as libtorrent's own lookups bring answers: a generous deadline, the condition is the table
    QVERIFY2(QTest::qWaitFor([&] { return p->status().peers >= kEnough; }, 180000), qPrintable(QString::number(p->status().peers)));

    // nobody watches: no map; the counters count all the same
    QTest::qWait(2500);
    QCOMPARE(ready.count(), 0);
    QVERIFY(p->networkMap().nodes.isEmpty());
    QVERIFY(counter(*p, btmap::Counter::Nodes) >= kEnough);
    QVERIFY(counter(*p, btmap::Counter::FindPeersOut) > 0);
    QCOMPARE(p->mapCounters().size(), 9);      // every name is one libtorrent has

    p->setMapWatched(true);
    QVERIFY(ready.wait(5000));
    const auto agrees = [&](const NetworkMap &m) {
        if (!figuresOf(m) || figuresOf(m)->tables.size() != 1) return false;
        const btmap::Table &t = figuresOf(m)->tables.first();
        QList<int> per(t.inUse.size());
        for (const MapNode &n : m.nodes) {
            // the last bucket holds everything that is closer
            ++per[qMin(int(per.size()) - 1, prefixLen(btOf(n).nodeId, t.ownId))];
        }
        for (int i = 0; i < per.size(); ++i)
            if (per.at(i) != t.inUse.at(i)) return false;
        return m.nodes.size() >= kEnough && sum(t.inUse) == m.nodes.size();
    };
    // the two answers are a moment apart: a node may come or go between them, so not every reading agrees
    QVERIFY(QTest::qWaitFor([&] { return agrees(p->networkMap()); }, 15000));
    const NetworkMap m = p->networkMap();
    for (const MapNode &n : m.nodes) {
        bool known = false;                    // a node of the DHT, with its own ID and address
        for (const FakeDht::N &x : dht.nodes)
            known = known || (n.address == x.addr.toString() + QStringLiteral(":6881") && btOf(n).nodeId == x.id);
        QVERIFY2(known, qPrintable(n.address));
    }
    const QList<int> inUse = figuresOf(m)->tables.first().inUse;
    for (int i = 0; i < inUse.size(); ++i) QVERIFY2(inUse.at(i) <= btmap::bucketRoom(i), qPrintable(QString::number(i)));

    // reading sends nothing: 300 readings in a row, against what the DHT sends by itself in a quiet window of the same
    // length right after, with no reading (libtorrent's own refresh and pings come in bursts: twice that and a few more
    // allowed). [maps-618] review C: was a fixed bound of 60 packets, which said nothing of what the DHT does alone
    QTest::qWait(3000);
    const qint64 before = dht.raw;
    QElapsedTimer w;
    w.start();
    for (int i = 0; i < 300; ++i) {
        const int had = int(ready.count());
        static_cast<bt::BtPlugin *>(p)->askMapForTests();
        QVERIFY(QTest::qWaitFor([&] { return ready.count() > had; }, 5000));
        p->networkMap();
    }
    QTest::qWait(200);                         // a packet on its way
    const qint64 packets = dht.raw - before;
    const qint64 span = w.elapsed() + 200;
    const qint64 quietStart = dht.raw;
    QTest::qWait(int(span));
    const qint64 quietAfter = dht.raw - quietStart;
    qInfo("300 readings of %d nodes in %lld ms: %lld packets of the DHT itself; alone in the same time after: %lld",
          int(p->networkMap().nodes.size()), static_cast<long long>(span), static_cast<long long>(packets),
          static_cast<long long>(quietAfter));
    QVERIFY2(packets <= 2 * quietAfter + 30, qPrintable(QStringLiteral("%1 %2").arg(QString::number(packets), QString::number(quietAfter))));

    // a lookup for an own torrent has its name
    QString err;
    const QString id = a.be->addTorrent(QString(), makeTorrent(root + QStringLiteral("/dl/Harbour at Dawn.bin"), 0), root + QStringLiteral("/dl"), false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    // its lookups wait for their timeouts (seconds): one is in the map for a while, not only in a lucky reading
    dht.silentFor.insert(QByteArray::fromHex(id.toLatin1()));
    bool found = false;
    QElapsedTimer t;
    t.start();
    while (!found && t.elapsed() < 30000) {
        static_cast<bt::BtPlugin *>(p)->askMapForTests();
        QTest::qWait(2);
        for (const MapRun &r : p->networkMap().runs)
            if (r.target == QByteArray::fromHex(id.toLatin1())) {
                QCOMPARE(runOf(r).kind, btmap::RunKind::FindPeers);
                QCOMPARE(r.subject, QStringLiteral("Harbour at Dawn.bin"));
                found = true;
            }
    }
    QVERIFY2(found, "the lookup for the torrent was never seen");

    // [maps-618] review C: renamed (Rename... of Transfers, bt_rename.cpp): the lookup has the new name, the one of its
    // metadata is nowhere in the map
    const QString renamed = root + QStringLiteral("/dl/Quiet Bay.bin");
    QVERIFY2(a.be->renameTorrentFiles(id, {{0, QStringLiteral("Quiet Bay.bin")}}, &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).name == QStringLiteral("Quiet Bay.bin") && !a.snap(id).renaming; }, 30000));
    QVERIFY(QFileInfo::exists(renamed));
    // the map the plugin holds may be older than the rename: what is on its way is taken first, then a map is asked for,
    // so every map read after this one was made after the rename
    const auto freshMap = [&] {
        QCoreApplication::sendPostedEvents();
        const int had = int(ready.count());
        static_cast<bt::BtPlugin *>(p)->askMapForTests();
        return QTest::qWaitFor([&] { return ready.count() > had; }, 5000);
    };
    QVERIFY(freshMap());
    const auto texts = [](const NetworkMap &map) {
        QStringList l;
        for (const MapNode &n : map.nodes) l << n.id << n.name << n.address << btOf(n).table;
        for (const MapRun &r : map.runs) l << r.id << r.subject << runOf(r).table;
        return l.join(QLatin1Char('\n'));
    };
    found = false;
    t.restart();
    while (!found && t.elapsed() < 30000) {
        static_cast<bt::BtPlugin *>(p)->askMapForTests();
        QTest::qWait(2);
        const NetworkMap now = p->networkMap();
        QVERIFY2(!texts(now).contains(QLatin1String("Harbour")), qPrintable(texts(now)));
        for (const MapRun &r : now.runs)
            if (r.target == QByteArray::fromHex(id.toLatin1())) {
                QCOMPARE(r.subject, QStringLiteral("Quiet Bay.bin"));
                found = true;
            }
    }
    QVERIFY2(found, "the lookup for the renamed torrent was never seen");

    // [maps-618] review C: without its row in Transfers (the user removed the finished row, its file stays shared) it is
    // not named: its lookups show as their target, as anybody's
    a.plugin->setSharedFiles({[&renamed] {
        SharedFile f;
        f.path = renamed;
        f.name = QFileInfo(renamed).fileName();
        f.size = QFileInfo(renamed).size();
        return f;
    }()});
    QVERIFY(a.be->keepWithoutRow(id));
    // the worker takes the row away once its note is on the disk (its snapshot says so before): from the first map that
    // shows a lookup for it unnamed, no map names it again (its lookups wait for their timeouts, so they stay a while)
    found = false;
    int after = 0;
    t.restart();
    while (after < 50 && t.elapsed() < 60000) {
        QVERIFY(freshMap());
        const NetworkMap now = p->networkMap();
        QVERIFY2(!texts(now).contains(QLatin1String("Harbour")), qPrintable(texts(now)));
        if (found) QVERIFY2(!texts(now).contains(QLatin1String("Quiet")), qPrintable(texts(now)));
        for (const MapRun &r : now.runs)
            found = found || (r.target == QByteArray::fromHex(id.toLatin1()) && r.subject.isEmpty());
        after += found;
    }
    QVERIFY2(found && after == 50, "no lookup for the torrent without a row was seen");

    // no longer watched: no more maps
    qint64 firstSeen = LLONG_MAX;
    for (const MapNode &n : p->networkMap().nodes) firstSeen = qMin(firstSeen, btOf(n).seenSince);
    p->setMapWatched(false);
    QTest::qWait(300);
    ready.clear();
    QTest::qWait(2500);
    QCOMPARE(ready.count(), 0);
    // [maps-618] review 2: watched again, the map remembers nothing of before: every node and lookup is new to it
    const qint64 back = QDateTime::currentMSecsSinceEpoch();
    QVERIFY(firstSeen < back);
    p->setMapWatched(true);
    QVERIFY(ready.wait(5000));
    QVERIFY(QTest::qWaitFor([&] { return !p->networkMap().nodes.isEmpty(); }, 10000));
    for (const MapNode &n : p->networkMap().nodes) QVERIFY2(btOf(n).seenSince >= back, qPrintable(n.address));
    for (const MapRun &r : p->networkMap().runs) QVERIFY2(r.started >= back, qPrintable(r.id));
    // switched off for BitTorrent while watched: the map is empty
    a.settings.setValue(QString(keys::bt::Dht), false);
    QVERIFY(QTest::qWaitFor([&] { return !hasFigures(p->networkMap()) && p->networkMap().nodes.isEmpty(); }, 10000));
    p->stop();
    QVERIFY(p->networkMap().nodes.isEmpty());
}

void TstBtMap::closingWhileAnAnswerIsOnItsWay()
{
    const QString root = freshDir(QStringLiteral("map-close"));
    for (int i = 0; i < 6; ++i) {
        Node a(root + QStringLiteral("/n%1").arg(i));
        a.create();
        a.settings.setValue(QString(keys::bt::Dht), true);
        a.settings.setValue(QString(keys::bt::DhtBootstrapNodes), QStringList());
        QVERIFY(a.start());
        a.plugin->setMapWatched(true);
        for (int k = 0; k < 20; ++k) static_cast<bt::BtPlugin *>(a.plugin.get())->askMapForTests();
        if (i % 2) QTest::qWait(i);
        if (i > 3) {
            a.plugin->stop();                  // [maps-618] nothing kept after the stop, whatever was on its way
            QVERIFY(a.plugin->networkMap().nodes.isEmpty() && !hasFigures(a.plugin->networkMap()));
            QVERIFY(a.plugin->mapCounters().isEmpty());
        } else {
            a.plugin->setMapWatched(false);
            QVERIFY(!hasFigures(a.plugin->networkMap()));
        }
        a.destroy();
    }
}

QTEST_GUILESS_MAIN(TstBtMap)
#include "tst_bt_map.moc"
