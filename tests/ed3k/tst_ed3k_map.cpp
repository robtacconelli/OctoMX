// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of ed3k (mx/maps/ed3k_map.h) as the real plugin gives it: what every connection is for, the routing
// table, how far the own files are published, and that reading it sends nothing. All on this computer in a named test
// network that cannot reach the public one. Only generated data.
// [maps-3] "Check due" is the table's own schedule (its spread, and refreshSoon() after an address change), and the reach
// of a closed computer is told exactly: closed after a reach test without a PROBE, else not confirmed.
#include <QtNetwork/QUdpSocket>
#include <numeric>
#include <QtTest/QtTest>

#include "ed3k_test_util.h"
#include "mx/maps/ed3k_map.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"

namespace m = mx::ed3kmap;

namespace {

struct Router {
    std::unique_ptr<Node> n;
    Contact contact;
    Router()
    {
        Node::Options o;
        o.network = kNet;
        o.agent = "router";
        o.router = true;                               // in the test network a local address is open
        o.storeNeedsContacts = 1;
        n = std::make_unique<Node>(Identity::generate(), o);
        auto *s = new QUdpSocket;
        if (!s->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
        n->start(s);
        contact = {n->id(), n->adopted()};
    }
};

QString hex(const QByteArray &id) { return QString::fromLatin1(id.toHex()); }

const MapNode *nodeOf(const NetworkMap &map, const QByteArray &id)
{
    for (const MapNode &n : map.nodes)
        if (n.id == hex(id)) return &n;
    return nullptr;
}

// [maps-2] the parts of ed3k; a node or a map without one is a fault of the plugin: the test stops at the QVERIFY
const m::Node &ed(const MapNode *n)
{
    static const m::Node none;
    const m::Node *d = n ? n->detail.get<m::Node>() : nullptr;
    if (!d) qWarning("a node without its part");
    return d ? *d : none;
}
const m::Figures &fig(const NetworkMap &map)
{
    static const m::Figures none;
    const m::Figures *f = map.detail.get<m::Figures>();
    return f ? *f : none;
}
qint64 wallNow() { return QDateTime::currentMSecsSinceEpoch(); }
// [maps-3] the state of a contact of the table as a view shows it now: a checked one is due from checkDueAt on
m::TableState shown(const MapNode *n)
{
    const m::Node &d = ed(n);
    return d.table == m::TableState::Checked && d.checkDueAt > 0 && wallNow() >= d.checkDueAt ? m::TableState::CheckDue : d.table;
}
// [maps-3] as the table's rule says (dueIn: Kad::dueInForTests). The plugin keeps its offset to the wall clock while it
// holds to 2 s (ed3k_map.cpp), so within 2 s of the moment only the time is compared
bool dueAsTheTable(const MapNode *n, qint64 dueIn)
{
    if (qAbs(ed(n).checkDueAt - (wallNow() + dueIn)) > 2000) return false;
    return qAbs(dueIn) <= 2000 || (shown(n) == m::TableState::CheckDue) == (dueIn <= 0);
}
// [maps-3] the requests of others answered, as the sum since the start; -1: no such counter
qint64 answers(const Ed3kPlugin *p)
{
    for (const mx::MapCounter &c : p->mapCounters())
        if (c.key == int(m::Counter::Answers)) return c.level ? -2 : c.value;
    return -1;
}

int openNodes(const NetworkMap &map, m::Kind kind)
{
    return int(std::count_if(map.nodes.cbegin(), map.nodes.cend(), [kind](const MapNode &n) { return ed(&n).kind == kind && ed(&n).open; }));
}

// the user's own node is behind a router that lets nobody in: it needs relays
void closedUser(User &u, const QList<Contact> &nodes)
{
    u.p->start();
    u.p->node()->setClosedForTests(true);
    for (const Contact &c : nodes) u.p->addServer(nodeLink(c), {});
}

SearchSource sourceThroughRelays(const User &u)
{
    PeerAddr a;
    a.id = u.p->node()->id();
    a.relays = u.p->node()->relays();
    SearchSource s;
    s.net = Net::Ed3k;
    s.uri = peerUri(a);
    return s;
}

} // namespace

class TstEd3kMap : public QObject {
    Q_OBJECT
private slots:
    void anOffNetworkHasNoMap()
    {
        User u;
        QVERIFY(u.p->hasMap());
        const NetworkMap map = u.p->networkMap();
        QVERIFY(map.nodes.isEmpty());
        QVERIFY(map.detail.isEmpty());
    }

    // two relays, the index node, and a file that goes through a hole the relay helped to make
    void aLeafBehindAClosedRouter()
    {
        Router r1, r2;
        User a, b;
        const QByteArray content = randomBytes(3 * int(kBlock));
        const SharedFile f = a.lib.add("Big.Buck.Bunny.test.mkv", content);
        const QByteArray root = knownTree(a.dir.filePath("ed3k"), a.lib, f);
        a.p->setSharedFiles({f});
        closedUser(a, {r1.contact, r2.contact});
        QTRY_COMPARE_WITH_TIMEOUT(a.p->node()->relays().size(), 2, 20000);
        NetworkMap map = a.p->networkMap();
        QCOMPARE(openNodes(map, m::Kind::Relay), 2);
        for (const Router *r : {&r1, &r2}) {
            const MapNode *n = nodeOf(map, r->n->id());
            QVERIFY(n && n->detail.get<m::Node>());
            const m::Node &d = ed(n);
            QCOMPARE(d.kind, m::Kind::Relay);
            QVERIFY(d.relay && d.router && !d.indexNode && !d.user && !d.leaf);
            QCOMPARE(n->name, QStringLiteral("router"));
            QCOMPARE(n->address, r->contact.ep.toString());
            QVERIFY(d.open && !d.inbound);
            QVERIFY(d.introducedBy.isEmpty());
            QVERIFY(d.rttMs >= 0);                      // a Relay or a KadRequest was answered
            const qint64 age = wallNow() - d.openSince;
            QVERIFY2(age >= -2000 && age < 60000, qPrintable(QString::number(age)));
        }
        QCOMPARE(fig(map).reach, a.p->node()->testsWithoutProbe() > 0 ? m::Reach::Closed : m::Reach::NotConfirmed);
        QVERIFY(fig(map).reachable);
        QCOMPARE(fig(map).ownId, hex(a.p->node()->id()));
        QVERIFY(!fig(map).serves);
        QCOMPARE(fig(map).records, 0);
        QCOMPARE(fig(map).relaySlots, 0);

        // b takes the file: both sides know who introduced them
        b.p->start();
        FileHashes h;
        h.blake3 = root;
        b.p->findSources("d1", h, content.size(), "Bunny as b calls it.mkv");
        Fetch get(b.p->openSource("d1", h, content.size(), sourceThroughRelays(a)), content.size(), kBlock);
        QTRY_VERIFY2_WITH_TIMEOUT(get.done > 0 || !get.error.isEmpty(), qPrintable(get.s->stateText()), 30000);
        QCOMPARE(get.error, QString());
        const QStringList relays{hex(r1.n->id()), hex(r2.n->id())};
        const NetworkMap at = b.p->networkMap(), from = a.p->networkMap();
        const MapNode *up = nodeOf(at, a.p->node()->id()), *down = nodeOf(from, b.p->node()->id());
        QVERIFY(up && down);
        QCOMPARE(ed(up).kind, m::Kind::User);
        QVERIFY(ed(up).user);
        QVERIFY2(relays.contains(ed(up).introducedBy), qPrintable(ed(up).introducedBy));
        QCOMPARE(ed(up).downloads + ed(up).waitsFor, QStringList{"Bunny as b calls it.mkv"});
        QCOMPARE(ed(down).kind, m::Kind::User);
        QCOMPARE(ed(down).introducedBy, ed(up).introducedBy);
        QVERIFY(ed(up).inbound != ed(down).inbound);
        QCOMPARE(ed(down).upload + ed(down).uploadWaits, f.name);
        // the relays are still relays, and the connection of the file does not count as one
        QCOMPARE(openNodes(from, m::Kind::Relay), 2);
        QTRY_VERIFY_WITH_TIMEOUT(get.done == content.size(), 20000);
        QVERIFY(get.got == content);
    }

    void reachableAndBack()
    {
        Router r;
        User u;
        closedUser(u, {r.contact});
        QTRY_COMPARE_WITH_TIMEOUT(u.p->node()->relays().size(), 1, 20000);
        QCOMPARE(openNodes(u.p->networkMap(), m::Kind::Relay), 1);
        u.p->node()->setClosedForTests(false);
        NetworkMap map = u.p->networkMap();
        QCOMPARE(fig(map).reach, m::Reach::Open);
        QVERIFY(fig(map).reachable);
        u.p->node()->setClosedForTests(true);
        map = u.p->networkMap();
        QVERIFY(fig(map).reach != m::Reach::Open);
        // [maps-3] behind a router (not one that changes the port for every site): "not confirmed" until a reach test
        // that no PROBE came for, then closed. The count is set here; real reach tests without a PROBE make it in
        // tst_ed3k_router (lostReachabilityDespiteOldUnasked, failedReachTestComesBackSoon)
        QCOMPARE(u.p->node()->nat(), Node::NatCone);
        u.p->node()->setTestsWithoutProbeForTests(0);
        QCOMPARE(fig(u.p->networkMap()).reach, m::Reach::NotConfirmed);
        u.p->node()->setTestsWithoutProbeForTests(1);
        QCOMPARE(fig(u.p->networkMap()).reach, m::Reach::Closed);
    }

    void anIndexNodeIsOneAndTheFilesAreCounted()
    {
        User u;
        const SharedFile f1 = u.lib.add("Lighthouse keeper.txt", "one"), f2 = u.lib.add("Lighthouse garden.txt", "two");
        for (const SharedFile &f : {f1, f2}) knownTree(u.dir.filePath("ed3k"), u.lib, f);
        u.p->setSharedFiles({f1, f2});
        u.p->start();
        NetworkMap map = u.p->networkMap();
        QVERIFY(!fig(map).canStore);        // no node is known
        QCOMPARE(fig(map).placesDone, 0);
        IndexNode index;
        u.p->addServer(nodeLink(index.contact), {});
        QTRY_COMPARE_WITH_TIMEOUT(fig(u.p->networkMap()).placesDone, 2, 30000);
        // lighthouse, keeper, garden (and what else the program makes of the names), all stored at the end
        QTRY_VERIFY_WITH_TIMEOUT(fig(u.p->networkMap()).wordsDone >= 3
                                     && fig(u.p->networkMap()).wordsWaiting == 0, 60000);
        map = u.p->networkMap();
        QCOMPARE(fig(map).filesRead, 2);
        QCOMPARE(fig(map).filesWaiting, 0);
        QCOMPARE(fig(map).placesWaiting, 0);
        QCOMPARE(fig(map).placesFailed, 0);
        QCOMPARE(fig(map).wordsFull, 0);
        QCOMPARE(fig(map).wordsFailed, 0);
        const MapNode *n = nodeOf(map, index.contact.id);
        QVERIFY(n);
        QCOMPARE(ed(n).kind, m::Kind::IndexNode);
        QVERIFY(ed(n).indexNode);
        // the same answer as the Shared Files page (sourceRecord): a clock set forward ends no record, a sleep does
        const auto back = qScopeGuard([] { Publisher::s_clockShift = 0; Kad::s_sleepForTests = 0; });
        Publisher::s_clockShift = 6 * 3600;
        QCOMPARE(fig(u.p->networkMap()).placesDone, 2);
        Kad::s_sleepForTests = 6 * 3600 * 1000;
        QCOMPARE(fig(u.p->networkMap()).placesDone, 0);
    }

    // a word nobody had room for counts as published for the protocol: the map says what became of it
    void aStoreAnsweredFull()
    {
        User u;
        const SharedFile f = u.lib.add("Lighthouse keeper.txt", "one");
        knownTree(u.dir.filePath("ed3k"), u.lib, f);
        IndexNode index;
        index.n->kad()->answerHookForTests = [](const KadRequestMsg &q, KadAnswerMsg *a) {
            if (!q.store) return;
            if (q.kind == int(Kind::Source)) a->results = {quint64(BusyResult)};
            else for (quint64 &x : a->results) x = quint64(Full);
        };
        u.p->setSharedFiles({f});
        u.p->start();
        u.p->addServer(nodeLink(index.contact), {});
        QTRY_VERIFY_WITH_TIMEOUT(fig(u.p->networkMap()).wordsFull >= 2, 60000);
        QTRY_COMPARE_WITH_TIMEOUT(fig(u.p->networkMap()).placesFailed, 1, 60000);
        QCOMPARE(fig(u.p->networkMap()).wordsDone, 0);
        QCOMPARE(fig(u.p->networkMap()).placesDone, 0);
    }

    // this computer works for others
    void aRouterThatKeepsRecords()
    {
        SimpleSettings s;
        s.setValue(keys::ed3k::Port, 0);
        s.setValue(keys::ed3k::Router, true);
        s.setValue(keys::ed3k::IndexNode, false);
        s.setValue(keys::ed3k::SeedFromEd2k, false);
        User r;
        r.settings = &s;
        r.make();
        r.p->start();
        QTRY_VERIFY_WITH_TIMEOUT(r.p->node()->actsAsRouter(), 5000);
        const Contact me{r.p->node()->id(), r.p->node()->adopted()};
        User leaf;
        const SharedFile f = leaf.lib.add("Lighthouse keeper.txt", "one");
        knownTree(leaf.dir.filePath("ed3k"), leaf.lib, f);
        leaf.p->setSharedFiles({f});
        closedUser(leaf, {me});
        QTRY_COMPARE_WITH_TIMEOUT(r.p->node()->relayedLeaves(), 1, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(fig(r.p->networkMap()).relayed == 1, 5000);
        const NetworkMap map = r.p->networkMap();
        QVERIFY(fig(map).serves);
        QCOMPARE(fig(map).relaySlots, r.p->node()->relayCapacity());   // the router's own setting (16)
        QCOMPARE(fig(map).relaySlots, 16);
        QVERIFY(answers(r.p.get()) >= 1);                                    // [maps-3] the hub has it by minute
        QCOMPARE(answers(r.p.get()), qint64(r.p->node()->kad()->requestsAnswered()));
        // [maps-3] review L3: a router of years answers more than an int counts; the next answer adds to that number
        const quint64 years = quint64(INT_MAX) + 7;
        r.p->node()->kad()->answeredForTests(years);
        QTRY_VERIFY_WITH_TIMEOUT(r.p->node()->kad()->requestsAnswered() > years, 60000);
        QVERIFY(r.p->node()->kad()->requestsAnswered() - years < 1000);
        QCOMPARE(answers(r.p.get()), qint64(r.p->node()->kad()->requestsAnswered()));
        const MapNode *n = nodeOf(map, leaf.p->node()->id());
        QVERIFY(n);
        QCOMPARE(ed(n).kind, m::Kind::Leaf);
        QVERIFY(ed(n).leaf && ed(n).open && ed(n).inbound);
        // the leaf's file is published here
        QTRY_VERIFY_WITH_TIMEOUT(fig(r.p->networkMap()).records >= 1, 30000);
    }

    void theRoutingTable()
    {
        Node::setSecondForTests(1000);
        User u;
        u.p->start();
        Kad *kad = u.p->node()->kad();
        kad->setPassiveForTests();
        QTRY_VERIFY(u.p->node()->adopted().isValid());
        for (int i = 0; i < 60; ++i) {
            const Contact c{randomBytes(16), Endpoint::parse(QStringLiteral("127.0.%1.9:4680").arg(i + 1))};
            kad->insertForTests(c);
        }
        const QList<Contact> put = kad->tableForTests();
        QVERIFY2(put.size() >= 10, qPrintable(QString::number(put.size())));
        NetworkMap map = u.p->networkMap();
        QCOMPARE(map.nodes.size(), put.size());
        for (const Contact &c : put) {
            const MapNode *n = nodeOf(map, c.id);
            QVERIFY(n);
            QCOMPARE(ed(n).kind, m::Kind::Router);
            QVERIFY(ed(n).router);
            QCOMPARE(ed(n).table, m::TableState::Checked);
            QVERIFY(!ed(n).open);
            QCOMPARE(n->place.size(), 8);
            QVERIFY(qAbs(wallNow() - ed(n).lastCheck) < 60000);
        }
        // one check failed; the others are due by the table's schedule: an hour and a spread of up to an hour
        kad->failed(put.first());
        QCOMPARE(ed(nodeOf(u.p->networkMap(), put.first().id)).table, m::TableState::CheckFailed);
        QCOMPARE(ed(nodeOf(u.p->networkMap(), put.last().id)).table, m::TableState::Checked);
        kad->ageForTests(61 * 60000);
        map = u.p->networkMap();
        QCOMPARE(ed(nodeOf(map, put.first().id)).table, m::TableState::CheckFailed);
        for (const Contact &c : put.mid(1))                        // [maps-3] due: as the table will ask it, not by its age
            QVERIFY(dueAsTheTable(nodeOf(map, c.id), kad->dueInForTests(c.id)));
        QVERIFY(wallNow() - ed(nodeOf(map, put.last().id)).lastCheck >= 61 * 60000 - 2000);
        kad->ageForTests(60 * 60000);                              // past every spread
        map = u.p->networkMap();
        for (const Contact &c : put.mid(1)) {
            QCOMPARE(ed(nodeOf(map, c.id)).table, m::TableState::Checked);   // [maps-3] the plugin says when, the view says due
            QCOMPARE(shown(nodeOf(map, c.id)), m::TableState::CheckDue);
        }
        QCOMPARE(ed(nodeOf(map, put.first().id)).checkDueAt, 0);
        // a new address of our own: every node is placed again
        QHash<QString, QByteArray> before;
        for (const MapNode &n : std::as_const(map.nodes)) before.insert(n.id, n.place);
        const QByteArray routing = kad->ownRoutingForTests();
        // (one of a local network does not count for the routing ID)
        u.p->node()->adoptForTests(Endpoint::parse("198.18.77.1:4999"));
        QTRY_VERIFY(kad->ownRoutingForTests() != routing);
        const auto moved = [&] {
            const NetworkMap now = u.p->networkMap();
            return !now.nodes.isEmpty()
                && std::all_of(now.nodes.cbegin(), now.nodes.cend(), [&](const MapNode &n) { return n.place != before.value(n.id); });
        };
        QTRY_VERIFY_WITH_TIMEOUT(moved(), 5000);
    }

    // [maps-3] review M4: after an address change every contact is asked again within 5 minutes (refreshSoon), however
    // recently it was checked. The map says "check due" when the table will ask, not an hour after the last answer
    void dueAfterAnAddressChange()
    {
        Node::setSecondForTests(1000);
        User u;
        u.p->start();
        Kad *kad = u.p->node()->kad();
        kad->setPassiveForTests();
        QTRY_VERIFY(u.p->node()->adopted().isValid());
        u.p->node()->adoptForTests(Endpoint::parse("198.18.77.1:4999"));   // the first routing ID: no change
        QTRY_VERIFY(kad->ownRoutingForTests() != u.p->node()->id());
        for (int i = 0; i < 20; ++i) kad->insertForTests({randomBytes(16), Endpoint::parse(QStringLiteral("127.0.%1.9:4680").arg(i + 1))});
        const QList<Contact> put = kad->tableForTests();
        QVERIFY(put.size() >= 10);
        for (const Contact &c : put) QCOMPARE(ed(nodeOf(u.p->networkMap(), c.id)).table, m::TableState::Checked);
        const int rounds = kad->maintenanceRoundsForTests();
        u.p->node()->adoptForTests(Endpoint::parse("198.18.78.1:4999"));
        QTRY_VERIFY(kad->maintenanceRoundsForTests() > rounds);
        NetworkMap map = u.p->networkMap();
        int due = 0;
        for (const Contact &c : put) {
            const qint64 dueIn = kad->dueInForTests(c.id);
            QVERIFY(dueAsTheTable(nodeOf(map, c.id), dueIn));
            due += dueIn <= 0;
        }
        QVERIFY(due > 0);                                          // the first one at once
        kad->ageForTests(5 * 60000 + 1000);                        // checked 5 minutes ago, and all due
        map = u.p->networkMap();
        for (const Contact &c : put) QCOMPARE(shown(nodeOf(map, c.id)), m::TableState::CheckDue);
    }

    // [maps-3] nothing in the map changes by the clock alone: a check that comes due while nothing happens leaves the map
    // as it was (the view says "check due" from checkDueAt on). An hour of the table is 3.6 s here
    void aCheckThatComesDueChangesNoMap()
    {
        Node::setSecondForTests(1);
        User u;
        u.p->start();
        Kad *kad = u.p->node()->kad();
        kad->setPassiveForTests();
        QTRY_VERIFY(u.p->node()->adopted().isValid());
        for (int i = 0; i < 20; ++i) kad->insertForTests({randomBytes(16), Endpoint::parse(QStringLiteral("127.0.%1.9:4680").arg(i + 1))});
        const QList<Contact> put = kad->tableForTests();
        QVERIFY(put.size() >= 10);
        const NetworkMap before = u.p->networkMap();
        qint64 last = 0;
        for (const Contact &c : put) {
            QCOMPARE(ed(nodeOf(before, c.id)).table, m::TableState::Checked);
            QVERIFY(dueAsTheTable(nodeOf(before, c.id), kad->dueInForTests(c.id)));
            last = qMax(last, ed(nodeOf(before, c.id)).checkDueAt);
        }
        QVERIFY(last > wallNow());
        QTRY_VERIFY_WITH_TIMEOUT(wallNow() > last + 100, 9000);
        for (const Contact &c : put) QVERIFY(kad->dueInForTests(c.id) <= 0);   // all due now
        QCOMPARE(u.p->networkMap(), before);
        for (const Contact &c : put) QCOMPARE(shown(nodeOf(before, c.id)), m::TableState::CheckDue);
        Node::setSecondForTests(1000);
    }

    // the core reads the map every second while the tab is shown
    void readingItSendsNothing()
    {
        Router r1, r2;
        User u;
        const SharedFile f = u.lib.add("Lighthouse keeper.txt", "one");
        knownTree(u.dir.filePath("ed3k"), u.lib, f);
        closedUser(u, {r1.contact, r2.contact});
        QTRY_COMPARE_WITH_TIMEOUT(u.p->node()->relays().size(), 2, 20000);
        u.p->setSharedFiles({f});                                  // now: a record made before the relays may wait 10 min
        QTRY_VERIFY_WITH_TIMEOUT(fig(u.p->networkMap()).placesDone == 1, 30000);
        u.p->node()->kad()->setPassiveForTests();
        int sent = 0;
        const auto back = qScopeGuard([] { QuicEndpoint::s_sentForTests = nullptr; });
        const QuicEndpoint *own = u.p->node()->quic();
        QuicEndpoint::s_sentForTests = [&](const QuicEndpoint *e, const Endpoint &, qint64) { sent += e == own; };
        QVERIFY(QTest::qWaitFor([&] {                              // no packet of its own business for a while
            sent = 0;
            QTest::qWait(400);
            return sent == 0;
        }, 40000));
        const int lookups = u.p->publisher()->lookupsForTests(), handshakes = u.p->node()->handshakesForTests();
        const NetworkMap first = u.p->networkMap();
        QVERIFY(!first.nodes.isEmpty());
        for (int i = 0; i < 300; ++i) QVERIFY(u.p->networkMap() == first);   // nothing changed: the same map, no jitter
        QCoreApplication::processEvents();                         // what a reading would have put off until now
        QCOMPARE(sent, 0);
        QCOMPARE(u.p->publisher()->lookupsForTests(), lookups);
        QCOMPARE(u.p->node()->handshakesForTests(), handshakes);
        // [mac-617] no map compared again 150 ms later (was here): the live network itself changes it in that time (a
        // macOS runner), which is not a reading's doing; the 300 reads and the counts after them prove the row
    }

    // a node added by its link: its row is there at once, whether the network is on or off, and after a restart
    void anAddedNodeHasItsRowAtOnce()
    {
        SimpleSettings s;
        s.setValue(keys::ed3k::Port, 0);
        s.setValue(keys::ed3k::SeedFromEd2k, false);
        s.setValue(keys::ed3k::Nodes, QStringList());
        User u;
        u.settings = &s;
        u.make();
        const auto rows = [&u] {
            QStringList l;
            const QList<ServerEntry> have = u.p->servers();
            for (const ServerEntry &e : have) l << e.id;
            return l;
        };
        const Contact one{randomBytes(16), Endpoint::parse("127.0.0.1:9")}, two{randomBytes(16), Endpoint::parse("127.0.0.1:10")};
        QSignalSpy told(u.p.get(), &NetworkPlugin::serversChanged), log(u.p.get(), &NetworkPlugin::logMessage);
        u.p->addServer(nodeLink(one), {});                         // off
        QVERIFY(told.count() > 0);
        QCOMPARE(rows(), QStringList{hex(one.id)});
        u.p->start();
        QCOMPARE(rows(), QStringList{hex(one.id)});
        told.clear();
        u.p->addServer(nodeLink(two), {});
        QVERIFY(told.count() > 0);
        QCOMPARE(rows(), (QStringList{hex(one.id), hex(two.id)}));
        QVERIFY(u.p->servers().last().isStatic);
        QCOMPARE(s.sl(keys::ed3k::Nodes).size(), 2);
        // the same node at another address: its row, not a second one
        u.p->addServer(nodeLink({two.id, Endpoint::parse("127.0.0.1:11")}), {});
        QCOMPARE(rows().size(), 2);
        QCOMPARE(u.p->servers().last().address, QStringLiteral("127.0.0.1:11"));
        // no link: nothing but a line in the log
        told.clear();
        log.clear();
        u.p->addServer("192.0.2.1:4662", {});
        QCOMPARE(told.count(), 0);
        QTRY_COMPARE(log.count(), 1);                              // [maps-3] review L1: said once the turn is over
        QCOMPARE(rows().size(), 2);
        // [maps-3] review L1: a text list of 50 lines that are no node links (Import .MET falls back to it and adds
        // each): one line in the log, with the number
        log.clear();
        for (int i = 0; i < 50; ++i) u.p->addServer(QStringLiteral("192.0.2.%1:4662").arg(QString::number(i + 1)), {});
        QCOMPARE(log.count(), 0);
        QTest::qWait(50);
        QCOMPARE(log.count(), 1);
        QCOMPARE(log.first().first().toString(), QStringLiteral("ed3k: 50 entries were not node links"));
        QCOMPARE(told.count(), 0);
        told.clear();
        u.p->removeServer(hex(one.id));
        QCOMPARE(told.count(), 1);                                 // [maps-3] one removal, one signal
        QCOMPARE(rows(), QStringList{hex(two.id)});
        u.p.reset();                                               // the next start of the program
        u.make();
        QCOMPARE(rows(), QStringList{hex(two.id)});
        u.p->start();
        QCOMPARE(rows(), QStringList{hex(two.id)});
        // without settings (tests of other parts): in memory, and told as well
        User v;
        v.p->start();
        QSignalSpy again(v.p.get(), &NetworkPlugin::serversChanged);
        v.p->addServer(nodeLink(one), {});
        QCOMPARE(again.count(), 1);
        QCOMPARE(v.p->servers().size(), 1);
        v.p->removeServer(hex(one.id));
        QCOMPARE(again.count(), 2);
        QVERIFY(v.p->servers().isEmpty());
    }

    // [maps-review] removing a node (a change of ed3k/nodes) re-adds every other kept node through addSeed(), which
    // sets m_nextSeeds = 0: the next tick of the table dials the seeds again, before their time (before the change
    // removeServer only took the node out). Expected: a removal dials nobody
    void reviewRemovingANodeDialsNoSeeds()
    {
        SimpleSettings s;
        s.setValue(keys::ed3k::Port, 0);
        s.setValue(keys::ed3k::SeedFromEd2k, false);
        const Contact one{randomBytes(16), Endpoint::parse("127.0.0.1:9")}, two{randomBytes(16), Endpoint::parse("127.0.0.1:10")};
        s.setValue(keys::ed3k::Nodes, QStringList{nodeLink(one), nodeLink(two)});
        User u;
        u.settings = &s;
        u.make();
        u.p->start();
        int dials = 0;
        u.p->node()->kad()->dialHookForTests = [&dials](const QByteArray &) { ++dials; };
        QTRY_VERIFY_WITH_TIMEOUT(dials > 0, 10000);                // the first round
        QTest::qWait(5000);                                         // the next round is a minute away
        dials = 0;
        u.p->removeServer(hex(one.id));
        QTest::qWait(5000);
        QCOMPARE(dials, 0);
    }

    // [maps-review] the public network: a node whose address the node refuses (here: this computer) has a row while
    // ed3k is off, none once it runs, and stays in the setting where no row can remove it. Expected: one answer
    void reviewARefusedNodeIsOneRowOnAndOff()
    {
        SimpleSettings s;
        s.setValue(keys::ed3k::Port, 0);
        s.setValue(keys::ed3k::SeedFromEd2k, false);
        s.setValue(keys::ed3k::Nodes, QStringList());
        QTemporaryDir dir;
        FakeLibrary lib;
        auto p = std::make_unique<Ed3kPlugin>(nullptr, QString());   // the public network
        PluginContext c;
        c.library = &lib;
        c.settings = &s;
        c.profileDir = dir.path();
        c.dataDir = dir.filePath("ed3k");
        c.clientName = "OctoMX";
        c.clientVersion = "test";
        p->init(c);
        const Contact local{randomBytes(16), Endpoint::parse("127.0.0.1:9")};
        p->addServer(nodeLink(local), {});
        const int off = int(p->servers().size());
        p->start();
        QVERIFY(p->node());
        const int on = int(p->servers().size());
        qInfo("rows off: %d, on: %d; in the setting: %d", off, on, int(s.sl(keys::ed3k::Nodes).size()));
        p->stop();
        QCOMPARE(on, off);
    }

    // [maps-3] review M1: one rule, on and off: a node of an address the public network cannot use, or of this computer's
    // own ID, is refused when added (one line in the log says why) and left out of the setting at load (a profile of
    // before); a node of a usable address is kept, and on a named network a local address is usable
    void aRefusedNodeIsRefusedOnAndOff()
    {
        SimpleSettings s;
        s.setValue(keys::ed3k::Port, 0);
        s.setValue(keys::ed3k::SeedFromEd2k, false);
        const Contact local{randomBytes(16), Endpoint::parse("127.0.0.1:9")}, global{randomBytes(16), Endpoint::parse("8.8.4.4:9")};
        s.setValue(keys::ed3k::Nodes, QStringList{nodeLink(local), nodeLink(global), QStringLiteral("not a link")});
        QTemporaryDir dir;
        FakeLibrary lib;
        PluginContext c;
        c.library = &lib;
        c.settings = &s;
        c.profileDir = dir.path();
        c.dataDir = dir.filePath("ed3k");
        c.clientName = "OctoMX";
        c.clientVersion = "test";
        const auto make = [&c] {
            auto p = std::make_unique<Ed3kPlugin>(nullptr, QString());   // the public network
            p->init(c);
            return p;
        };
        const auto rows = [](const Ed3kPlugin *p) {
            QStringList l;
            for (const ServerEntry &e : p->servers()) l << e.id;
            return l;
        };
        auto p = make();
        QCOMPARE(s.sl(keys::ed3k::Nodes), (QStringList{nodeLink(global), QStringLiteral("not a link")}));   // at load
        QCOMPARE(rows(p.get()), QStringList{hex(global.id)});
        QTest::qWait(10);                                               // the line of the load is said
        QSignalSpy log(p.get(), &NetworkPlugin::logMessage);
        p->start();
        QVERIFY(p->node());
        QCOMPARE(rows(p.get()), QStringList{hex(global.id)});
        QCOMPARE(p->node()->kad()->keptSeeds(), QList<Contact>{global});
        const Contact own{p->node()->id(), Endpoint::parse("8.8.4.5:9")};
        for (const Contact &x : {local, own}) {
            p->addServer(nodeLink(x), {});
            QCOMPARE(rows(p.get()), QStringList{hex(global.id)});
        }
        QTRY_VERIFY(log.count() >= 3);
        QStringList said;
        for (const QList<QVariant> &l : std::as_const(log))
            if (l.first().toString().contains(QLatin1String("left out")) || l.first().toString().contains(QLatin1String("node links"))) said << l.first().toString();
        QCOMPARE(said, (QStringList{QStringLiteral("ed3k: 1 entries were not node links"), QStringLiteral("ed3k: 1 nodes were left out: this address cannot be used on the public ed3k network"),
                                    QStringLiteral("ed3k: 1 nodes were left out: the node is this computer")}));
        p->stop();
        QCOMPARE(rows(p.get()), QStringList{hex(global.id)});
        for (const Contact &x : {local, own}) {                         // off: the same
            p->addServer(nodeLink(x), {});
            QCOMPARE(rows(p.get()), QStringList{hex(global.id)});
        }
        QCOMPARE(s.sl(keys::ed3k::Nodes).size(), 2);
        // off, the Settings dialog writes the list: the same rule
        s.setValue(keys::ed3k::Nodes, QStringList{nodeLink(global), nodeLink(local)});
        QCOMPARE(s.sl(keys::ed3k::Nodes), QStringList{nodeLink(global)});
        QCOMPARE(rows(p.get()), QStringList{hex(global.id)});
        // a profile of before that has its own ID in the list: left out at load, also while off
        s.setValue(keys::ed3k::Nodes, QStringList{nodeLink(own), nodeLink(global)});
        p = make();
        QCOMPARE(s.sl(keys::ed3k::Nodes), QStringList{nodeLink(global)});
        QCOMPARE(rows(p.get()), QStringList{hex(global.id)});
        // a named network: a local address is a node
        auto named = std::make_unique<Ed3kPlugin>(nullptr, kNet);
        SimpleSettings t;                                               // its own profile
        t.setValue(keys::ed3k::Port, 0);
        t.setValue(keys::ed3k::SeedFromEd2k, false);
        t.setValue(keys::ed3k::Nodes, QStringList{nodeLink(local)});
        PluginContext d = c;
        d.settings = &t;
        QTemporaryDir other;
        d.profileDir = other.path();
        d.dataDir = other.filePath("ed3k");
        named->init(d);
        QCOMPARE(rows(named.get()), QStringList{hex(local.id)});
        named->start();
        QCOMPARE(rows(named.get()), QStringList{hex(local.id)});
        QCOMPARE(named->node()->kad()->keptSeeds(), QList<Contact>{local});
        // [maps-3] review H2: the list changed by hand: a node that moved is kept at its new address, one gone is out
        const Contact moved{local.id, Endpoint::parse("127.0.0.1:10")};
        t.setValue(keys::ed3k::Nodes, QStringList{nodeLink(moved)});
        QCOMPARE(named->node()->kad()->keptSeeds(), QList<Contact>{moved});
        t.setValue(keys::ed3k::Nodes, QStringList{nodeLink(local), nodeLink(moved)});   // one ID twice (by hand), then once
        t.setValue(keys::ed3k::Nodes, QStringList{nodeLink(moved)});
        QCOMPARE(named->node()->kad()->keptSeeds(), QList<Contact>{moved});
        t.setValue(keys::ed3k::Nodes, QStringList());
        QVERIFY(named->node()->kad()->keptSeeds().isEmpty());
        QVERIFY(rows(named.get()).isEmpty());
        named->stop();
    }

    // [maps-review] a node list from the internet (Import Nodes): any key signs it. Damaged lists (the signature
    // fails) and signed lists of random bodies must read safely (run under ASan); a list naming one host at 200 ports
    // gives one seed on the public network
    void reviewHostileNodeLists()
    {
        const auto id = Identity::generate();
        const auto list = [&id](const QByteArray &n4, const QByteArray &n6, quint64 created, const QString &network) {
            PbWriter b, f, g;
            b.num(1, created);
            b.bytes(2, n4);
            b.bytes(3, n6);
            if (!netIdOf(network).isEmpty()) b.bytes(5, H("ed3k v1 nodes net", netIdOf(network), 16));
            g.num(1, 1);
            g.bytes(2, id->sign("ed3k v1 nodes" + b.out));
            f.bytes(1, b.out);
            f.bytes(2, id->publicKey());
            f.alwaysBytes(3, g.out);
            return QByteArray("ed3knod\1") + f.out;
        };
        QRandomGenerator rng(618);
        const auto bytes = [&rng](int n) {
            QByteArray b(n, Qt::Uninitialized);
            for (char &c : b) c = char(rng.bounded(256));
            return b;
        };
        QList<Contact> many;
        for (int i = 0; i < 1400; ++i) many << Contact{bytes(16), Endpoint::parse(QStringLiteral("127.0.0.1:%1").arg(1000 + i))};
        const QByteArray good = list(packContacts(many, false), {}, 1, kNet);
        int read = 0;
        for (int i = 0; i < 3000; ++i) {
            QByteArray d = good;
            for (int k = 0, m = 1 + int(rng.bounded(8)); k < m; ++k) d[8 + int(rng.bounded(int(d.size()) - 8))] = char(rng.bounded(256));
            if (i % 3 == 0) d.truncate(8 + int(rng.bounded(int(d.size()) - 8)));
            QList<Contact> l;
            if (Kad::readNodeList(d, kNet, &l)) {
                ++read;
                if (d != good) qInfo("a damaged list was read: %lld bytes of %lld, %d bytes differ", qint64(d.size()), qint64(good.size()),
                                     int(std::inner_product(d.cbegin(), d.cend(), good.cbegin(), 0, std::plus<>(), std::not_equal_to<>())));
            }
            QVERIFY(l.size() <= 200);
            QList<Contact> r;                                       // signed, with a random body
            const QByteArray s = list(bytes(int(rng.bounded(4000))), bytes(int(rng.bounded(400))), rng.generate64() % 4000000000u, kNet);
            if (Kad::readNodeList(s, kNet, &r)) QVERIFY(r.size() <= 200);
        }
        QList<Contact> l;
        QVERIFY(Kad::readNodeList(good, kNet, &l));
        QCOMPARE(l.size(), 200);
        qInfo("damaged lists read: %d of 3000", read);
        // one host, 200 ports, on the public network: one seed
        QList<Contact> victim;
        for (int i = 0; i < 200; ++i) victim << Contact{bytes(16), Endpoint::parse(QStringLiteral("8.8.4.4:%1").arg(2000 + i))};
        Node::Options o;                                            // not started: no socket, nothing sent
        Node pub(Identity::generate(), o);
        QCOMPARE(pub.kad()->importNodeList(list(packContacts(victim, false), {}, 1, QString())), 1);
    }

    // [maps-review] ed3k switched off: adding, listing, reading the map and removing open no socket (run under strace
    // -f -e trace=socket,connect,sendto,sendmsg: no AF_INET/AF_INET6 socket from this row)
    void reviewOffSendsNothing()
    {
        SimpleSettings s;
        s.setValue(keys::ed3k::Port, 0);
        s.setValue(keys::ed3k::Nodes, QStringList());
        User u;
        u.settings = &s;
        u.make();
        const Contact one{randomBytes(16), Endpoint::parse("127.0.0.1:9")};
        u.p->addServer(nodeLink(one), {});
        QCOMPARE(u.p->servers().size(), 1);
        QVERIFY(u.p->networkMap().detail.isEmpty());
        QTest::qWait(3000);
        u.p->removeServer(hex(one.id));
        QVERIFY(u.p->servers().isEmpty());
        QVERIFY(!u.p->node());
    }
};

QTEST_MAIN(TstEd3kMap)
#include "tst_ed3k_map.moc"
