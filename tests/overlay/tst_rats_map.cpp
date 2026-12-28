// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the Rats network from the real plugin (src/net/overlay/rats_map.cpp): real librats links over
// 127.0.0.1 to small fake rats-search peers. Who is linked, who brought what for a search and when, what a claim may do,
// and that reading the map sends nothing.
#include <QtCore/QElapsedTimer>
#include <QtTest/QtTest>

#include <memory>

#include "mx/maps/rats_map.h"
#include "mx/profile_clock.h"
#include "ovl_test_support.h"
#include "rats_search_plugin.h"

using namespace mx::ovl;
using namespace ovltest;
namespace rm = mx::ratsmap;

// the parts of Rats; a node, step or map without them reads as the defaults ("not told")
static rm::Node rats(const mx::MapNode &n) { const rm::Node *d = n.detail.get<rm::Node>(); return d ? *d : rm::Node(); }
static rm::Step rats(const mx::MapStep &s) { const rm::Step *d = s.detail.get<rm::Step>(); return d ? *d : rm::Step(); }
static rm::Figures rats(const mx::NetworkMap &m) { const rm::Figures *d = m.detail.get<rm::Figures>(); return d ? *d : rm::Figures(); }

namespace {

QJsonObject torrent(int i, const QString &name)
{
    return {{QStringLiteral("hash"), QStringLiteral("%1").arg(i, 40, 16, QLatin1Char('0'))}, {QStringLiteral("name"), name},
            {QStringLiteral("size"), 1000000.0 + i}, {QStringLiteral("files"), 1}, {QStringLiteral("contentType"), QStringLiteral("video")}};
}

struct FakeRats {
    RatsNode node;
    QString dir = freshDir(QStringLiteral("fake-rats"));
    QList<QJsonObject> answers;        // sent for every searchTorrent
    QList<QJsonObject> fileAnswers;    // sent for every searchFiles
    int delayMs = 0;
    int received = 0;                  // messages of any kind
    int searches = 0;
    bool start()
    {
        RatsNodeConfig c;
        c.protocol = QString::fromLatin1(kDefaultRatsProtocol);
        c.dht = c.mdns = c.pex = c.reconnect = c.holePunch = false;
        c.jsonTypes = {QStringLiteral("searchTorrent"), QStringLiteral("searchFiles"), QStringLiteral("client_info"), QStringLiteral("torrent"),
                       QStringLiteral("feed"), QStringLiteral("randomTorrents"), QStringLiteral("topTorrents")};
        c.dataDir = dir;
        QObject::connect(&node, &RatsNode::jsonReceived, &node, [this](const QString &from, const QString &type, const QJsonObject &) {
            ++received;
            if (type == QLatin1String("searchTorrent")) ++searches;
            const bool files = type == QLatin1String("searchFiles");
            if (!files && type != QLatin1String("searchTorrent")) return;
            QTimer::singleShot(delayMs, &node, [this, from, files] {
                for (const QJsonObject &a : files ? fileAnswers : answers)
                    node.sendJson(from, files ? QStringLiteral("searchFiles_response") : QStringLiteral("searchTorrent_response"), a);
            });
        });
        return node.start(c);
    }
    void tell(const QString &to, const QJsonObject &info) { node.sendJson(to, QStringLiteral("client_info"), info); }
    ~FakeRats()
    {
        node.stop();
        node.waitStopped(3000);
        QDir(dir).removeRecursively();
    }
    QString id() const { return node.nodeId(); }
};

struct Client {
    QString dir = freshDir(QStringLiteral("rats-map"));
    mx::SimpleSettings settings;
    std::unique_ptr<RatsSearchPlugin> plugin{static_cast<RatsSearchPlugin *>(mx::createRatsSearchPlugin())};
    Client()
    {
        settings.setValue(QStringLiteral("rats/listenPort"), 0);
        mx::PluginContext ctx;
        ctx.settings = &settings;
        ctx.profileDir = dir;
        ctx.dataDir = dir + QStringLiteral("/rats");
        ctx.clientVersion = QStringLiteral("6.13-test");
        plugin->init(ctx);
        plugin->start();
    }
    ~Client()
    {
        plugin->stop();
        plugin.reset();
        RatsNode::waitAllStopped(5000);
        QDir(dir).removeRecursively();
    }
    mx::NetworkMap map() const { return plugin->networkMap(); }
    mx::MapNode nodeOf(const FakeRats &f) const
    {
        for (const mx::MapNode &n : map().nodes)
            if (n.id == f.id()) return n;
        return {};
    }
    mx::MapStep stepOf(const FakeRats &f, int run = 0) const
    {
        for (const mx::MapStep &s : map().runs.value(run).steps)
            if (s.node == f.id()) return s;
        return {};
    }
    // links to it and waits until the plugin has greeted it
    bool link(FakeRats &f)
    {
        const int before = f.received;
        plugin->addServer(QStringLiteral("127.0.0.1:%1").arg(f.node.listenPort()), QString());
        return waitFor([&] { return f.received > before && rats(nodeOf(f)).linkedSince > 0; });
    }
    void search(quint32 id, const QString &text, int most = 2000)
    {
        mx::SearchQuery q;
        q.id = id;
        q.text = text;
        q.maxResults = most;
        plugin->search(q);
    }
};

const QString kBunny = QStringLiteral("big buck bunny");

} // namespace

class TstRatsMap : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { qputenv("MX_OVERLAY_DISCOVERY", "0"); }

    // two peers with torrents in common, one that never answers
    void whoBroughtWhat()
    {
        FakeRats first, second, silent;
        for (int i = 0; i < 3; ++i) first.answers << torrent(i, QStringLiteral("Big Buck Bunny %1").arg(i));
        first.fileAnswers = {first.answers.first()};    // the same torrent for the names and for the files: one result
        for (int i = 1; i < 5; ++i) second.answers << torrent(i, QStringLiteral("Big Buck Bunny %1").arg(i));
        second.answers << torrent(90, QStringLiteral("Something else"));   // no match: not counted
        second.delayMs = 700;
        QVERIFY(first.start() && second.start() && silent.start());
        Client c;
        QVERIFY(c.plugin->hasMap());
        QVERIFY(c.map().nodes.isEmpty() && c.map().runs.isEmpty());
        QVERIFY(c.link(first) && c.link(second) && c.link(silent));
        QCOMPARE(rats(c.nodeOf(first)).newest, rm::Answer::NotAsked);
        QCOMPARE(rats(c.nodeOf(first)).firstResultMs, -1);
        QVERIFY(!rats(c.nodeOf(first)).inbound && !c.nodeOf(first).address.isEmpty());

        c.search(1, kBunny);
        QCOMPARE(rats(c.nodeOf(first)).newest, rm::Answer::Waiting);
        QCOMPARE(c.map().runs.size(), 1);
        QCOMPARE(c.map().runs.first().subject, kBunny);
        QCOMPARE(c.map().runs.first().asked, 3);
        QVERIFY(waitFor([&] { return c.stepOf(second).results == 2; }));
        QTest::qWait(300);
        QCOMPARE(c.stepOf(first).results, 3);
        QVERIFY(rats(c.stepOf(first)).repeated == 0);
        QCOMPARE(c.stepOf(second).results, 2);
        QCOMPARE(rats(c.stepOf(second)).repeated, 2);
        QCOMPARE(rats(c.nodeOf(first)).newest, rm::Answer::GaveResults);
        QCOMPARE(rats(c.nodeOf(second)).fresh, 2);
        QCOMPARE(rats(c.nodeOf(silent)).newest, rm::Answer::Waiting);
        const mx::MapStep s = c.stepOf(second);
        QVERIFY2(s.answered - s.asked >= 650, qPrintable(QString::number(s.answered - s.asked)));
        QCOMPARE(rats(c.nodeOf(second)).firstResultMs, int(s.answered - s.asked));
        QVERIFY(rats(c.nodeOf(first)).firstResultMs < rats(c.nodeOf(second)).firstResultMs);
        QCOMPARE(c.map().runs.first().answered, 2);
        QCOMPARE(c.map().runs.first().results, 5);
        QCOMPARE(c.map().runs.first().ended, 0);

        c.plugin->cancelSearch(1);
        QVERIFY(c.map().runs.first().ended >= c.map().runs.first().started);
        QCOMPARE(rats(c.nodeOf(silent)).newest, rm::Answer::GaveNothing);    // never "failed"
        QCOMPARE(rats(c.nodeOf(silent)).firstResultMs, -1);

        // only torrents another peer had: a second search, the slow one first in nothing
        second.answers = first.answers;
        second.delayMs = 300;                        // [maps-3] another time than in the first search: the average shows
        c.search(2, kBunny);
        QVERIFY(waitFor([&] { return rats(c.nodeOf(second)).newest == rm::Answer::NothingNew; }));
        QCOMPARE(c.map().runs.size(), 2);
        QCOMPARE(c.map().runs.first().results, 3);
        // the time of a peer is the average of its searches
        QCOMPARE(rats(c.nodeOf(second)).firstResultMs, int((c.stepOf(second, 0).answered - c.stepOf(second, 0).asked + c.stepOf(second, 1).answered - c.stepOf(second, 1).asked) / 2));
        // a peer that goes keeps its line in the search
        const QString gone = first.id();
        c.plugin->disconnectServer(gone);
        QVERIFY(waitFor([&] { return c.nodeOf(first).id.isEmpty(); }));
        QCOMPARE(c.stepOf(first).results, 3);

        // five searches are kept; clearing the history drops them, also the one that runs
        for (quint32 id = 3; id < 9; ++id) c.search(id, kBunny);
        QCOMPARE(c.map().runs.size(), int(mx::kMapUserRuns));
        c.plugin->forgetMapRuns();
        QVERIFY(c.map().runs.isEmpty());
        QTest::qWait(1000);
        QVERIFY(c.map().runs.isEmpty());
        QCOMPARE(rats(c.nodeOf(second)).newest, rm::Answer::NotAsked);
        QVERIFY(rats(c.nodeOf(second)).firstResultMs > 0);
    }

    void onePeerComesDuringTheSearch()
    {
        FakeRats there, later;
        there.answers << torrent(1, QStringLiteral("Big Buck Bunny"));
        later.answers << torrent(2, QStringLiteral("Big Buck Bunny 2"));
        QVERIFY(there.start() && later.start());
        Client c;
        QVERIFY(c.link(there));
        c.search(1, kBunny);
        QTest::qWait(1200);
        QVERIFY(c.link(later));
        QVERIFY(waitFor([&] { return rats(c.nodeOf(later)).newest == rm::Answer::GaveResults; }));
        const mx::MapRun run = c.map().runs.first();
        QVERIFY(c.stepOf(later).asked - run.started >= 1100);
        // counted from its own question, not from the start of the search (no bound on how fast the answer is)
        QCOMPARE(rats(c.nodeOf(later)).firstResultMs, int(c.stepOf(later).answered - c.stepOf(later).asked));
        QVERIFY(c.stepOf(later).asked > run.started);
        c.plugin->cancelSearch(1);
        FakeRats after;
        QVERIFY(after.start() && c.link(after));
        QCOMPARE(rats(c.nodeOf(after)).newest, rm::Answer::NotAsked);
    }

    // an answer does not say which search it belongs to: it counts for each one whose words it has
    void twoSearchesWithAWordInCommon()
    {
        FakeRats f;
        f.answers = {torrent(1, QStringLiteral("Big Buck Bunny")), torrent(2, QStringLiteral("Bunny hop"))};
        QVERIFY(f.start());
        Client c;
        QVERIFY(c.link(f));
        c.search(1, kBunny);
        c.search(2, QStringLiteral("bunny"));
        QVERIFY(waitFor([&] { return c.stepOf(f, 0).results == 2 && c.stepOf(f, 1).results == 1; }));
        QTest::qWait(300);
        QCOMPARE(c.map().runs.at(0).subject, QStringLiteral("bunny"));
        QCOMPARE(c.stepOf(f, 0).results, 2);
        QCOMPARE(c.stepOf(f, 1).results, 1);
        QVERIFY(rats(c.stepOf(f, 0)).repeated == 0);   // the same peer again is no other peer
    }

    // what the search leaves out because it has its maximum is not called new
    void aboveTheMaximum()
    {
        FakeRats f;
        for (int i = 0; i < 8; ++i) f.answers << torrent(i, QStringLiteral("Big Buck Bunny %1").arg(i));
        f.fileAnswers = f.answers;                   // [maps-3] each torrent twice, for the names and for the files: counted once
        QVERIFY(f.start());
        Client c;
        QVERIFY(c.link(f));
        c.search(1, kBunny, 5);
        QVERIFY(waitFor([&] { return c.map().runs.first().ended > 0; }));
        QCOMPARE(c.stepOf(f).results, 5);
        QCOMPARE(rats(c.stepOf(f)).overLimit, 3);    // [maps-3] the three the search did not take: over the limit, not repeated
        QCOMPARE(rats(c.stepOf(f)).repeated, 0);
        QCOMPARE(rats(c.nodeOf(f)).overLimit, 3);
        QCOMPARE(rats(c.nodeOf(f)).repeated, 0);
        QCOMPARE(rats(c.nodeOf(f)).newest, rm::Answer::GaveResults);
    }

    // [maps-3] one clock for a run: its start on the wall clock, the rest counted on from there. A wall clock that jumps
    // back an hour during the run moves no step out of the run's bar, nor its end before its start
    void aWallClockThatJumps()
    {
        FakeRats f;
        f.answers << torrent(1, QStringLiteral("Big Buck Bunny"));
        f.delayMs = 300;
        QVERIFY(f.start());
        Client c;
        QVERIFY(c.link(f));
        c.search(1, kBunny);
        mx::ProfileClock::setWallShiftForTest(-3600 * 1000);
        QVERIFY(waitFor([&] { return c.stepOf(f).results == 1; }));
        c.plugin->cancelSearch(1);
        mx::ProfileClock::setWallShiftForTest(0);
        const mx::MapRun run = c.map().runs.value(0);
        const mx::MapStep s = c.stepOf(f);
        QVERIFY2(run.started <= s.asked && s.asked <= s.answered && s.answered <= run.ended,
                 qPrintable(QStringLiteral("%1 %2 %3").arg(QString::number(s.asked - run.started), QString::number(s.answered - run.started), QString::number(run.ended - run.started))));
        QVERIFY(run.ended - run.started < 60000);
    }

    // [maps-618] asked again over a new link: its time starts again, decided on one clock (the run's). The wall clock an
    // hour ahead when the search starts (the run's start is read from it once): the new link still counts as new
    void askedAgainOverANewLinkWithAWallClockAhead()
    {
        FakeRats f;
        QVERIFY(f.start());
        Client c;
        QVERIFY(c.link(f));
        mx::ProfileClock::setWallShiftForTest(3600 * 1000);
        c.search(1, kBunny);
        mx::ProfileClock::setWallShiftForTest(0);
        QVERIFY(waitFor([&] { return f.searches >= 1 && c.stepOf(f).asked > 0; }));
        const qint64 firstAsked = c.stepOf(f).asked;
        QElapsedTimer gap;
        gap.start();
        QTRY_VERIFY(gap.elapsed() >= 5);               // the run's clock has moved on
        c.plugin->disconnectServer(f.id());
        QVERIFY(waitFor([&] { return c.nodeOf(f).id.isEmpty() || rats(c.nodeOf(f)).linkedSince == 0; }));
        f.answers << torrent(1, QStringLiteral("Big Buck Bunny"));
        const int before = f.searches;
        QVERIFY(c.link(f));
        QVERIFY(waitFor([&] { return f.searches > before && c.stepOf(f).results == 1; }));
        const mx::MapStep s = c.stepOf(f);
        QVERIFY2(s.asked >= firstAsked + 5, qPrintable(QStringLiteral("%1 %2").arg(QString::number(s.asked - firstAsked), QString::number(s.answered - s.asked))));
        QVERIFY(s.answered >= s.asked);
    }

    // [maps-3] the words of a search are the user's own: in the map they are bounded and have no control characters
    void theWordsOfASearch()
    {
        FakeRats f;
        QVERIFY(f.start());
        Client c;
        QVERIFY(c.link(f));
        c.search(1, QStringLiteral("bunny\n\x07") + QString(500, QLatin1Char('y')));
        const QString subject = c.map().runs.value(0).subject;
        QVERIFY(subject.startsWith(QLatin1String("bunny")) && subject.size() <= mx::kMapTextMax);
        for (const QChar ch : subject) QVERIFY2(ch.isPrint(), qPrintable(subject.left(20)));
    }

    // [maps-3] reachable: only a link somebody opened to us without a relay says so (a relayed one says nothing)
    void reachableOnlyThroughAnOpenLink()
    {
        auto peer = [](bool inbound, const char *transport) {
            RatsPeer p;
            p.id = QString(64, QLatin1Char('a'));
            p.inbound = inbound;
            p.transport = QString::fromLatin1(transport);
            return p;
        };
        QCOMPARE(RatsSearchPlugin::reachOf({}, false), rm::Reach::NotKnown);
        QCOMPARE(RatsSearchPlugin::reachOf({}, true), rm::Reach::NotReachable);
        QCOMPARE(RatsSearchPlugin::reachOf({peer(true, "relay")}, false), rm::Reach::NotKnown);
        QCOMPARE(RatsSearchPlugin::reachOf({peer(true, "relay"), peer(false, "tcp")}, true), rm::Reach::NotReachable);
        QCOMPARE(RatsSearchPlugin::reachOf({peer(false, "tcp"), peer(true, "udp")}, true), rm::Reach::Reachable);
        QCOMPARE(RatsSearchPlugin::reachOf({peer(true, "tcp")}, false), rm::Reach::Reachable);
    }

    void whatAPeerClaims()
    {
        FakeRats f, other;
        QVERIFY(f.start() && other.start());
        Client c;
        QVERIFY(c.link(f) && c.link(other));
        QCOMPARE(rats(c.nodeOf(f)).torrents, -1);
        QCOMPARE(rats(c.nodeOf(f)).files, -1);
        const QString me = c.plugin->node()->nodeId();
        f.tell(me, {{QStringLiteral("clientVersion"), QStringLiteral("2.0.31")}, {QStringLiteral("torrents"), 1e9}, {QStringLiteral("files"), 5e9}});
        other.tell(me, {{QStringLiteral("clientVersion"), QStringLiteral("Other\n\x07") + QString(500, QLatin1Char('x'))}, {QStringLiteral("torrents"), -7}});
        QVERIFY(waitFor([&] { return rats(c.nodeOf(f)).torrents >= 0 && c.nodeOf(other).name.startsWith(QLatin1String("Other")); }));
        QCOMPARE(c.nodeOf(f).name, QStringLiteral("Rats Search 2.0.31"));
        QCOMPARE(rats(c.nodeOf(f)).torrents, Q_INT64_C(1000000000));   // a claim: the view keeps its dot small
        QCOMPARE(rats(c.nodeOf(f)).files, Q_INT64_C(5000000000));
        const mx::MapNode n = c.nodeOf(other);
        QVERIFY(n.name.startsWith(QStringLiteral("Other")) && n.name.size() <= mx::kMapTextMax);
        for (const QChar ch : n.name) QVERIFY(ch.isPrint());
        QCOMPARE(rats(n).torrents, -1);
        // the rows of the list and the dots are the same peers
        QSet<QString> rows, dots;
        for (const mx::ServerEntry &e : c.plugin->servers()) rows << e.id;
        for (const mx::MapNode &d : c.map().nodes) dots << d.id;
        QCOMPARE(rows, dots);
        QCOMPARE(rats(c.map()).maxLinks, 30);
        QCOMPARE(rats(c.map()).dhtNodes, -1);                 // no DHT here
        QCOMPARE(rats(c.map()).reach, rm::Reach::NotKnown);   // nobody called yet, and it is too early to say so
        FakeRats caller;
        QVERIFY(caller.start());
        caller.node.connectTo(QStringLiteral("127.0.0.1:%1").arg(c.plugin->node()->listenPort()));
        QVERIFY(waitFor([&] { return rats(c.nodeOf(caller)).inbound; }));
        QCOMPARE(rats(c.map()).reach, rm::Reach::Reachable);
    }

    // reading the map: no message reaches a peer, no byte is counted, nothing changes, and it is quick
    void readingSendsNothing()
    {
        FakeRats a, b;
        a.answers << torrent(1, QStringLiteral("Big Buck Bunny"));
        QVERIFY(a.start() && b.start());
        Client c;
        QVERIFY(c.link(a) && c.link(b));
        c.search(1, kBunny);
        QVERIFY(waitFor([&] { return a.searches == 1 && b.searches == 1 && c.stepOf(a).results == 1; }));
        QTest::qWait(500);
        const int gotA = a.received, gotB = b.received;
        const mx::NetworkMap before = c.map();
        QElapsedTimer t;
        t.start();
        c.plugin->setMapWatched(true);
        for (int i = 0; i < 200; ++i) {
            QVERIFY(c.plugin->networkMap() == before);
            c.plugin->mapCounters();
        }
        // [maps-3] and a minute later all the same: nothing of the map is counted on the clock
        mx::ProfileClock::setWallShiftForTest(60000);
        QVERIFY(c.plugin->networkMap() == before);
        mx::ProfileClock::setWallShiftForTest(0);
        c.plugin->setMapWatched(false);
        qInfo("200 reads: %lld ms", t.elapsed());
        QVERIFY(t.elapsed() < 200 * 20);
        QTest::qWait(1000);
        QCOMPARE(a.received, gotA);
        QCOMPARE(b.received, gotB);
        c.plugin->stop();
        QVERIFY(c.map().nodes.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TstRatsMap)
#include "tst_rats_map.moc"
