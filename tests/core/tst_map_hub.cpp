// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The reader of the networks' maps (src/core/map_hub.h): read only while watched and running, told only when
// something changed, a slow network less often, and the counters of the last hour.
// [maps-2] Nothing kept after the last watch or after the search history was cleared, a slow network read every second
// again once it is fast, every map cut to the limits, a map in which only one figure changed is a change, I2P has a map
// of its own, and the core's wiring: every network that has a map, the links inside I2P, mapReady, forgetMapRuns.
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>

#include "core/map_hub.h"
#include "core/network_manager.h"
#include "core/search_manager.h"
#include "fake_plugin.h"
#include "mx/maps/kad_map.h"
#include "mx/simple_settings.h"

using namespace mx;

namespace {
const MapId kKad = mapIdOf(Net::Kad), kEd2k = mapIdOf(Net::ED2K), kWeb = mapIdOf(Net::Web);

// a read takes as long as the test says: the hub's stopwatch is this clock, which only a read moves (by sleepMs), so a
// busy machine makes no read slow
qint64 g_clockMs = 0;
struct Net1 {
    bool running = true;
    int reads = 0, sleepMs = 0;
    QList<bool> watched;
    NetworkMap map;
    QList<MapCounter> counters;
    MapHub::Source source()
    {
        return {[this] { return running; }, [this](bool on) { watched << on; },
                [this] { ++reads; g_clockMs += sleepMs; return map; }, [this] { return counters; }};
    }
};
// a hub timed by that clock
struct Hub : MapHub {
    Hub() { setStopwatch([] { return g_clockMs; }); }
};
MapNode node(const char *id)
{
    MapNode n;
    n.id = QLatin1String(id);
    return n;
}
MapRun run(const char *subject)
{
    MapRun r;
    r.id = QStringLiteral("1");
    r.subject = QLatin1String(subject);
    r.started = 1000;
    return r;
}
NetworkMap emptyOf(MapId m)
{
    NetworkMap e;
    e.id = m;
    return e;
}
enum class Count { None, Contacts, Asked, Late };

// a network with a map, as the core sees it
class MapPlugin : public test::FakePlugin {
public:
    explicit MapPlugin(Net n) : FakePlugin(n, NetworkPlugin::CanSearch) {}
    NetworkMap map;
    QList<MapNode> i2pContacts;
    mutable int reads = 0;
    int forgot = 0;
    QList<bool> watched;
    bool hasMap() const override { return true; }
    void setMapWatched(bool on) override { watched << on; }
    NetworkMap networkMap() const override
    {
        ++reads;
        return map;
    }
    void forgetMapRuns() override
    {
        ++forgot;
        map.runs.clear();
    }
    QList<MapNode> mapI2pContacts() const override { return i2pContacts; }
    QList<MapCounter> counters;
    QList<MapCounter> mapCounters() const override { return counters; }
    void tellMapReady() { emit mapReady(); }
};
} // namespace

class TstMapHub : public QObject {
    Q_OBJECT
private slots:
    void readsOnlyWhatIsWatched()
    {
        Net1 a, b;
        a.map.nodes << node("x");
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.addSource(kEd2k, b.source());
        QCOMPARE(hub.maps(), (QList<MapId>{kKad, kEd2k}));
        hub.tick();
        QCOMPARE(a.reads + b.reads, 0);
        QSignalSpy spy(&hub, &MapHub::changed);
        hub.watch({kKad, kWeb});                         // Web has no map
        QCOMPARE(a.reads, 1);                            // at once, not after a second
        QCOMPARE(b.reads, 0);
        QCOMPARE(spy.count(), 1);
        QCOMPARE(hub.map(kKad).nodes.size(), 1);
        QCOMPARE(hub.map(kKad).id, kKad);
        hub.tick();
        QCOMPARE(a.reads, 2);
        QCOMPARE(spy.count(), 1);                        // nothing changed: nobody is told
        a.map.nodes[0].name = QStringLiteral("Sample Node");
        hub.tick();
        QCOMPARE(spy.count(), 2);
        hub.watch({kEd2k});
        QCOMPARE(a.watched, (QList<bool>{true, false}));
        QCOMPARE(b.watched, QList<bool>{true});
        const int before = a.reads;
        hub.tick();
        hub.readNow(kKad);                               // its answer comes after the tab was left
        QCOMPARE(a.reads, before);
        hub.readNow(kEd2k);
        QCOMPARE(b.reads, 3);
    }

    void aNetworkThatIsOffHasAnEmptyMap()
    {
        Net1 a;
        a.map.nodes << node("x");
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.watch({kKad});
        a.running = false;
        const int before = a.reads;
        QSignalSpy spy(&hub, &MapHub::changed);
        hub.tick();
        QCOMPARE(a.reads, before);
        QCOMPARE(spy.count(), 1);
        QVERIFY(hub.map(kKad).nodes.isEmpty());
    }

    // [maps-2] the words of a search stay in no map nobody looks at
    void nothingIsKeptAfterTheLastWatch()
    {
        Net1 a;
        a.map.nodes << node("x");
        a.map.runs << run("Sample Show");
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.watch({kKad});
        QCOMPARE(hub.map(kKad).runs.size(), 1);
        QSignalSpy spy(&hub, &MapHub::changed);
        hub.watch({});
        QCOMPARE(hub.map(kKad), emptyOf(kKad));
        QCOMPARE(hub.map(kKad).id, kKad);
        QCOMPARE(spy.count(), 0);                        // nobody shows it now
        // watched again: the first map comes at once, as a change (a tab that opens gets it without waiting)
        hub.watch({kKad});
        QCOMPARE(spy.count(), 1);
        QCOMPARE(hub.map(kKad).runs.size(), 1);
    }

    void nothingIsKeptAfterTheHistoryWasCleared()
    {
        Net1 a, b;
        a.map.runs << run("Sample Show");
        b.map.runs << run("Example Song");
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.addSource(kEd2k, b.source());
        hub.watch({kKad, kEd2k});
        QSignalSpy spy(&hub, &MapHub::changed);
        hub.forget();
        QVERIFY(hub.map(kKad).runs.isEmpty());
        QVERIFY(hub.map(kEd2k).runs.isEmpty());
        QCOMPARE(spy.count(), 2);                        // the tabs show it at once
        hub.forget();
        QCOMPARE(spy.count(), 2);                        // nothing more to forget
    }

    // [maps-2] a slot of changed() that watches other maps while a watch reads (a tab that closes when its first map
    // comes): the last watch wins, and no plugin is left watched that nobody watches
    void aWatchFromASlotOfChangedIsTheLastOne()
    {
        Net1 a, b;
        a.map.nodes << node("x");
        b.map.nodes << node("y");
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.addSource(kEd2k, b.source());
        bool once = false;
        connect(&hub, &MapHub::changed, this, [&] {
            if (std::exchange(once, true)) return;
            hub.watch({});                               // the first map read: nothing is watched any more
        });
        hub.watch({kKad, kEd2k});
        QVERIFY(once);
        QVERIFY(!hub.ticking());
        QCOMPARE(a.watched.value(a.watched.size() - 1, false), false);   // last told: not watched (or never told)
        QCOMPARE(b.watched.value(b.watched.size() - 1, false), false);
        QCOMPARE(hub.map(kKad), emptyOf(kKad));
        QCOMPARE(hub.map(kEd2k), emptyOf(kEd2k));
    }

    // [maps-2] no cost while nobody looks
    void theClockRunsOnlyWhileSomethingIsWatched()
    {
        Net1 a;
        Hub hub;
        hub.addSource(kKad, a.source());
        QVERIFY(!hub.ticking());
        hub.watch({kKad});
        QVERIFY(hub.ticking());
        hub.watch({kWeb});                               // no map: nothing watched
        QVERIFY(!hub.ticking());
    }

    void aSlowNetworkIsReadLessOften()
    {
        Net1 a;
        a.sleepMs = MapHub::kSlowMs + 15;
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.watch({kKad});
        QCOMPARE(a.reads, 1);
        for (int i = 0; i < 2 * MapHub::kSlowEvery; ++i) hub.tick();
        QCOMPARE(a.reads, 3);
    }

    // [maps-2] one slow read is no slowness for the rest of the session
    void aSlowNetworkIsReadEverySecondAgainOnceFast()
    {
        Net1 a;
        a.sleepMs = MapHub::kSlowMs + 15;
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.watch({kKad});                               // slow from the first read
        a.sleepMs = 0;
        for (int i = 0; i < MapHub::kSlowEvery; ++i) hub.tick();
        QCOMPARE(a.reads, 2);                            // the fifth tick read it, fast
        for (int i = 0; i < 4; ++i) hub.tick();
        QCOMPARE(a.reads, 6);                            // every tick again
        // and a watch starts at every second, whatever the last read was
        a.sleepMs = MapHub::kSlowMs + 15;
        hub.tick();
        hub.watch({});
        a.sleepMs = 0;
        hub.watch({kKad});
        const int before = a.reads;
        hub.tick();
        QCOMPARE(a.reads, before + 1);
    }

    // [maps-2] the comparison sees every member, the figures of a network too
    void aMapInWhichOnlyOneFigureChangedIsAChange()
    {
        Net1 a;
        kadmap::Figures f;
        f.users = 418000;
        a.map.detail = f;
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.watch({kKad});
        QSignalSpy spy(&hub, &MapHub::changed);
        hub.tick();
        QCOMPARE(spy.count(), 0);
        a.map.detail.edit<kadmap::Figures>().users = 418001;
        hub.tick();
        QCOMPARE(spy.count(), 1);
        const NetworkMap now = hub.map(kKad);            // a part is read from a map that has a name (get() &&)
        QCOMPARE(now.detail.get<kadmap::Figures>()->users, 418001);
    }

    // [maps-2] whatever a plugin builds, the map is cut to the limits
    void everyMapIsCutToTheLimits()
    {
        Net1 a;
        for (int i = 0; i < kMapMaxNodes + 5; ++i) a.map.nodes << node("x");
        MapRun r = run("Sample Show");
        for (int i = 0; i < kMapMaxSteps + 2; ++i) r.steps << MapStep();
        for (int i = 0; i < kMapMaxRuns + 1; ++i) a.map.runs << r;
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.watch({kKad});
        const NetworkMap m = hub.map(kKad);
        QCOMPARE(m.nodes.size(), kMapMaxNodes);
        QCOMPARE(m.nodesLeftOut, 5);
        QCOMPARE(m.runs.size(), kMapMaxRuns);
        QCOMPARE(m.runs.first().steps.size(), kMapMaxSteps);
        QCOMPARE(m.runs.first().stepsLeftOut, 2);
    }

    void history()
    {
        Net1 a;
        Hub hub;
        hub.addSource(kKad, a.source());
        const auto count = [&](qint64 level, qint64 sum) {
            a.counters = {mapCounter(Count::Contacts, level, true), mapCounter(Count::Asked, sum, false)};
        };
        count(5, 100);
        hub.noteCounters(1000);
        count(7, 130);
        hub.noteCounters(11000);
        a.running = false;
        hub.noteCounters(21000);
        a.running = true;
        count(6, 140);                                   // the network started again: its sums begin at 0, not at 140 - 130
        hub.noteCounters(31000);
        count(6, 145);
        hub.noteCounters(41000);
        MapHistory h = hub.history(kKad);
        QCOMPARE(h.of(Count::Contacts), (QList<qint64>{5, 7, -1, 6, 6}));
        QCOMPARE(h.of(Count::Asked), (QList<qint64>{0, 30, -1, 0, 5}));
        a.counters << mapCounter(Count::Late, 1, true);
        for (int i = 0; i < MapHub::kHistory; ++i) hub.noteCounters(51000 + i * 10000);
        h = hub.history(kKad);
        for (const QList<qint64> &v : std::as_const(h.series)) QCOMPARE(v.size(), MapHub::kHistory);
        QCOMPARE(h.of(Count::Contacts), QList<qint64>(MapHub::kHistory, 6));   // the last hour only: the first five went
        QCOMPARE(hub.history(kWeb).series.size(), 0);
    }

    // [maps-2] a step the program missed (the machine slept) is a gap, and the sum after it starts again
    void missedStepsAreGaps()
    {
        Net1 a;
        Hub hub;
        hub.addSource(kKad, a.source());
        a.counters = {mapCounter(Count::Contacts, 5, true), mapCounter(Count::Asked, 100, false)};
        hub.noteCounters(1000);
        a.counters = {mapCounter(Count::Contacts, 6, true), mapCounter(Count::Asked, 900, false)};
        hub.noteCounters(31000);                         // two steps were missed
        MapHistory h = hub.history(kKad);
        QCOMPARE(h.of(Count::Contacts), (QList<qint64>{5, -1, -1, 6}));
        QCOMPARE(h.of(Count::Asked), (QList<qint64>{0, -1, -1, 0}));
        const qint64 later = 31000 + 2 * qint64(MapHub::kHistory) * h.stepMs;   // asleep for two hours
        hub.noteCounters(later);
        h = hub.history(kKad);
        QCOMPARE(h.of(Count::Contacts).size(), MapHub::kHistory);
        QCOMPARE(h.of(Count::Contacts).last(), 6);
        QCOMPARE(h.of(Count::Contacts).first(), -1);
        QCOMPARE(h.of(Count::Contacts).count(6), 1);     // the last hour only: the value before the sleep is gone
    }

    void atMostTwelveCounters()
    {
        Net1 a;
        for (int i = 1; i <= kMapMaxCounters + 3; ++i) a.counters << mapCounter(Count(i), i, true);
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.noteCounters(1000);
        QCOMPARE(hub.history(kKad).series.size(), kMapMaxCounters);
    }

    // a network that names other counters at another time (OctoMX open, then hidden) keeps at most twelve series: those
    // it names now, then the others that were silent the shortest time; one silent for the whole hour goes
    void atMostTwelveSeriesOverTime()
    {
        Net1 a;
        for (int i = 1; i <= 8; ++i) a.counters << mapCounter(Count(i), i, true);
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.noteCounters(0);
        a.counters.clear();
        for (int i = 9; i <= 12; ++i) a.counters << mapCounter(Count(i), i, true);
        hub.noteCounters(10000);
        a.counters.clear();
        for (int i = 13; i <= 18; ++i) a.counters << mapCounter(Count(i), i, true);
        hub.noteCounters(20000);
        // 1 to 8 were silent the longest; of these the lowest keys go first
        QList<int> keys = hub.history(kKad).series.keys();
        QCOMPARE(keys, (QList<int>{7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18}));
        // an hour later only those named now are left
        for (int i = 1; i <= MapHub::kHistory; ++i) hub.noteCounters(20000 + qint64(i) * 10000);
        keys = hub.history(kKad).series.keys();
        QCOMPARE(keys, (QList<int>{13, 14, 15, 16, 17, 18}));
    }

    // a counter is shown by the Counter of its network: one without (key 0) has no series
    void aCounterWithoutKeyIsNotKept()
    {
        Net1 a;
        MapCounter none;
        none.value = 7;
        a.counters << none << mapCounter(Count(2), 5, true);
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.noteCounters(1000);
        QCOMPARE(hub.history(kKad).series.keys(), QList<int>{2});
    }

    // [maps-review] the history changes every 10 s, but changed() comes only when the map does: a tab re-reads the
    // history only with a changed map (network_tab.cpp, networkMapChanged), so on a quiet map its chart stands still.
    // [maps-2] historyChanged() tells it, of a watched map only
    void mapsReviewCountersAloneTellTheTab()
    {
        Net1 a, b;
        a.map.nodes << node("x");
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.addSource(kEd2k, b.source());
        hub.watch({kKad});
        QSignalSpy spy(&hub, &MapHub::historyChanged);
        QSignalSpy changed(&hub, &MapHub::changed);
        for (int i = 0; i < 6; ++i) {
            a.counters = {mapCounter(Count::Asked, 100 * i, false)};
            b.counters = a.counters;
            hub.noteCounters(1000 + i * 10000);
            hub.tick();
        }
        QCOMPARE(hub.history(kKad).of(Count::Asked).size(), 6);
        QCOMPARE(hub.history(kEd2k).of(Count::Asked).size(), 6);   // kept for when its tab opens
        QVERIFY2(spy.count() > 0, "a minute of new counter values and nobody was told");
        QCOMPARE(spy.count(), 6);                        // one per value, of Kad only: nobody watches eD2k
        for (const QList<QVariant> &args : std::as_const(spy)) QCOMPARE(args.first().value<MapId>(), kKad);
        QCOMPARE(changed.count(), 0);                    // the map itself did not change
        hub.watch({});
        hub.noteCounters(61000);
        QCOMPARE(spy.count(), 6);
    }

    // [maps-2] after the clock was set back, a step the program misses is a gap again at once (not an hour later)
    void aClockSetBackStillSeesMissedSteps()
    {
        Net1 a;
        Hub hub;
        hub.addSource(kKad, a.source());
        a.counters = {mapCounter(Count::Contacts, 5, true)};
        const qint64 t0 = 1700000000000;
        hub.noteCounters(t0);
        hub.noteCounters(t0 + 10000);
        const qint64 back = t0 + 20000 - 3600000;          // set back by an hour
        hub.noteCounters(back);
        a.counters = {mapCounter(Count::Contacts, 6, true)};
        hub.noteCounters(back + 30000);                     // two steps missed
        QCOMPARE(hub.history(kKad).of(Count::Contacts), (QList<qint64>{5, 5, 5, -1, -1, 6}));
    }

    void i2pHasAMapOfItsOwn()
    {
        Net1 a, b;
        a.map.nodes << node("x");
        Hub hub;
        hub.addSource(kKad, a.source());
        hub.addSource(MapId::I2p, b.source());
        hub.watch({MapId::I2p});
        QCOMPARE(hub.map(MapId::I2p).id, MapId::I2p);
        QVERIFY(hub.map(MapId::I2p).nodes.isEmpty());
        QCOMPARE(hub.map(MapId::None), NetworkMap());
        QCOMPARE(netOf(MapId::I2p), Net::Unknown);
    }

    void textsFromOutside()
    {
        QCOMPARE(mapText(QStringLiteral(" a\nb\u202Ec ")), QStringLiteral("abc"));
        QCOMPARE(mapText(QString(5000, QLatin1Char('x'))).size(), kMapTextMax);
        // [maps-2] the joiners of emoji and of Persian or Indic names stay
        const QString joined = QStringLiteral("\u0645\u06CC\u200C\u062E\u0648\u0627\u0647\u0645 \U0001F469\u200D\U0001F4BB");
        QCOMPARE(mapText(joined), joined);
        // a pair cut at the limit is cut whole
        const QString longOne = QString(kMapTextMax - 1, QLatin1Char('x')) + QStringLiteral("\U0001F469");
        QCOMPARE(mapText(longOne), QString(kMapTextMax - 1, QLatin1Char('x')));
    }

    // [maps-2] what the core wires: a source per network with a map, I2P's own, the links inside I2P of
    // every network, mapReady, forgetMapRuns
    void theCoreWiresEveryMap()
    {
        SimpleSettings settings;
        auto *rats = new MapPlugin(Net::Rats);
        auto *ed = new test::FakePlugin(Net::ED2K, NetworkPlugin::CanSearch);   // has no map
        rats->map.nodes << node("peer");
        rats->map.runs << run("Sample Show");
        MapNode inside = node("contact");
        inside.address = QStringLiteral("sample0peer0node.b32.i2p");
        MapNode outside = node("open");
        outside.address = QStringLiteral("192.0.2.7:4000");
        // [maps-2] the texts of a contact are of others (a peer named it): the rule of a map's texts holds for them too
        MapNode named;
        named.id = QStringLiteral("named\u202E\ncontact");
        named.name = QStringLiteral("\u200BSample\u2066 Peer\n");
        named.address = QStringLiteral("sample1peer\u200B1node.b32.i2p");
        rats->i2pContacts = {inside, outside, named};
        NetworkManager net(&settings, {rats, ed});
        QTemporaryDir dir;
        net.initPlugins(dir.path(), nullptr, nullptr);
        net.startNetworks();
        QVERIFY(net.maps().contains(mapIdOf(Net::Rats)));
        QVERIFY(net.maps().contains(MapId::I2p));
        QVERIFY(!net.maps().contains(mapIdOf(Net::ED2K)));
        // the links inside I2P: only addresses inside I2P
        QStringList ids;
        for (const MapNode &n : net.i2pMap().nodes) ids << n.id;   // the trackers of the settings, and the links
        QCOMPARE(ids.count(QStringLiteral("contact")), 1);
        QVERIFY(!ids.contains(QStringLiteral("open")));
        QCOMPARE(ids.count(QStringLiteral("namedcontact")), 1);
        for (const MapNode &n : net.i2pMap().nodes)
            if (n.id == QStringLiteral("namedcontact")) {
                QCOMPARE(n.name, QStringLiteral("Sample Peer"));
                QCOMPARE(n.address, QStringLiteral("sample1peer1node.b32.i2p"));
            }
        // watched: read at once; a later map comes with mapReady
        QSignalSpy spy(&net, &NetworkService::networkMapChanged);
        net.watchMaps({mapIdOf(Net::Rats)});
        QCOMPARE(rats->watched, QList<bool>{true});
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.first().first().value<MapId>(), mapIdOf(Net::Rats));
        const int before = rats->reads;
        rats->tellMapReady();
        QCOMPARE(rats->reads, before + 1);
        // the history cleared through the search history (SearchManager::clearHistory, as the Search page does): the
        // plugin forgets, and so does the map the core keeps; then every tab is told, once, also one nobody watches
        SearchManager search(&settings, &net, nullptr);
        QSignalSpy forgotten(&net, &NetworkService::mapRunsForgotten);
        QList<int> whenSaid;                             // the plugin's forgets and the runs the core keeps, when it is said
        connect(&net, &NetworkService::mapRunsForgotten, this,
                [&] { whenSaid << rats->forgot << int(net.networkMap(mapIdOf(Net::Rats)).runs.size()); });
        search.clearHistory();
        QCOMPARE(rats->forgot, 1);
        QVERIFY(net.networkMap(mapIdOf(Net::Rats)).runs.isEmpty());
        QCOMPARE(net.networkMap(mapIdOf(Net::Rats)).nodes.size(), 1);
        QCOMPARE(forgotten.count(), 1);
        QCOMPARE(whenSaid, (QList<int>{1, 0}));
        // a value of the counters of a watched map: networkMapHistoryChanged reaches the tabs as networkMapChanged does
        MapHub *hub = net.findChild<MapHub *>();
        QVERIFY(hub);
        QSignalSpy history(&net, &NetworkService::networkMapHistoryChanged);
        rats->counters = {mapCounter(Count::Contacts, 3, true)};
        hub->noteCounters(1000);
        QCOMPARE(history.count(), 1);
        QCOMPARE(history.first().first().value<MapId>(), mapIdOf(Net::Rats));
        net.watchMaps({});
        QCOMPARE(rats->watched, (QList<bool>{true, false}));
        QCOMPARE(net.networkMap(mapIdOf(Net::Rats)).nodes.size(), 0);
        // [maps-618] said every time, also when no map is watched: a paused or hidden tab holds a map of its own
        search.clearHistory();
        QCOMPARE(forgotten.count(), 2);
        QCOMPARE(whenSaid, (QList<int>{1, 0, 2, 0}));
        // a tab that opens again (the page's tabs ask once): its first map comes at once, while watchMaps() returns
        const int told = spy.count();
        net.watchMaps({mapIdOf(Net::Rats)});
        QCOMPARE(spy.count(), told + 1);
        QCOMPARE(net.networkMap(mapIdOf(Net::Rats)).nodes.size(), 1);
    }
};

QTEST_GUILESS_MAIN(TstMapHub)
#include "tst_map_hub.moc"
