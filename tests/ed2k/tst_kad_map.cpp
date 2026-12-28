// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the Kad tab (kad_map.cpp, docs/designs/network-maps/kad.md): the path of a lookup is exactly who
// named whom, only what is wanted is recorded, the zones after a split and a merge, the limits, the figures, and that
// reading the map sends no packet. Mostly one node with a virtual clock, the other nodes being answers this test writes
// itself; thePlugin runs the real plugin.
// [maps-3] "Asked" counts the nodes a request really went to (a store request held back at a node's limit is none), a
// node left out beyond the limit of steps counts once, and the end of a lookup is on the clock of its steps.
// The nodes of this suite have addresses in 198.18.0.0/15 (RFC 2544, the range for benchmarks, never routed): Kad needs
// more distinct /24 networks than the three ranges for documentation have. Accepted for this suite only.
#include "ed2k_core.h"
#include "ed2k_opcodes.h"
#include "ed2k_plugin_impl.h"
#include "ed2k_util.h"
#include "kad/kad_node.h"
#include "kad/kad_plugin.h"
#include "kad/kad_trace.h"
#include "mx/maps/kad_map.h"
#include "test_support.h"

#include <QtCore/QDir>
#include <QtCore/QTemporaryDir>
#include <QtCore/QtEndian>
#include <QtTest/QtTest>

using namespace mx::ed2k;
using namespace mx::ed2k::kad;
namespace km = mx::kadmap;

static km::RunKind kindOf(const mx::MapRun &r) { const km::Run *k = r.detail.get<km::Run>(); return k ? k->kind : km::RunKind::None; }
static km::StepState stateOf(const mx::MapStep &s) { const km::Step *k = s.detail.get<km::Step>(); return k ? k->state : km::StepState::None; }
static qint64 reachedOf(const mx::MapStep &s) { const km::Step *k = s.detail.get<km::Step>(); return k ? k->reached : 0; }

namespace {
constexpr quint8 kPlainVersion = 5;            // Kad packets to nodes before version 6 are not obfuscated: this test reads them
constexpr quint16 kPort = 4672;

struct Sent { quint32 ip; quint8 op; QByteArray payload; };

struct Host : KadHost {
    qint64 ms = 5000;
    QByteArray uh = md4("the user");
    QList<Sent> sent;
    int datagrams = 0;
    qint64 kadNowMs() const override { return ms; }
    qint64 kadNowSecs() const override { return 1700000000 + ms / 1000; }
    void kadSendDatagram(quint32 ed2kIp, quint16, const QByteArray &bytes) override
    {
        ++datagrams;
        Sent s{kadIpFromEd2k(ed2kIp), 0, {}};
        if (kadUnframe(bytes, &s.op, &s.payload)) sent << s;
    }
    QByteArray kadUserHash() const override { return uh; }
    quint16 kadTcpPort() const override { return 4662; }
    quint16 kadUdpPort() const override { return kPort; }
    quint8 kadCryptOptions() const override { return 0; }
};

// [maps-3] in 198.18.0.0/15 (RFC 2544, never a host on the Internet): Kad keeps at most 2 contacts of one /24 in a zone
// and 10 in all, so the first 512 peers have a /24 each (the documentation ranges have three); then the next host of each
KadPeer peer(int n, const KadId &id)
{
    KadPeer p;
    p.id = id;
    p.ip = 0xC6120000u + (quint32(n % 512) << 8) + 1 + quint32(n / 512);   // 198.18.0.1, 198.18.1.1 ... 198.19.255.1, 198.18.0.2
    p.udpPort = kPort;
    p.tcpPort = 4662;
    p.version = kPlainVersion;
    return p;
}
QString idOf(const KadPeer &p) { return QStringLiteral("%1:%2").arg(kadIpToString(p.ip)).arg(p.udpPort); }

struct Node {
    Host host;
    KadConfig cfg;
    std::unique_ptr<KadNode> node;
    explicit Node(quint32 tolerance = 0xFFFFFFFFu, bool lan = false, int packetsPerSec = 1000)
    {
        cfg.allowLan = cfg.allowSameIp = lan;                           // LAN mode: the users are the contacts
        cfg.firewallChecks = false;
        cfg.warmStartHellos = 0;
        cfg.maxPacketsPerSec = packetsPerSec;
        cfg.searchTolerance = tolerance;
        node = std::make_unique<KadNode>(&host, cfg);
        node->start();
    }
    bool know(const KadPeer &p)
    {
        bool verified = true;
        return node->routing()->add(p, 0, 0, verified, false, false, host.kadNowSecs());
    }
    void from(const KadPeer &p, quint8 op, const QByteArray &payload)
    {
        node->handleDatagram(kadIpToEd2k(p.ip), p.udpPort, kadFrame(op, payload), false, false, 0);
    }
    void names(const KadPeer &by, const KadId &target, const QList<KadPeer> &contacts) { from(by, KADEMLIA2_RES, encodeKadRes({target, contacts})); }
    void seconds(int n) { for (int i = 0; i < n; ++i) { host.ms += 1000; node->tick(); } }
    const mx::MapRun run(km::RunKind kind) const
    {
        for (const mx::MapRun &r : node->networkMap().runs) if (kindOf(r) == kind) return r;
        return {};
    }
    // whoever is asked answers at once: no other nodes, and yes to everything that is to be stored
    void answerAll(const QList<KadPeer> &peers)
    {
        while (!host.sent.isEmpty()) {
            const Sent s = host.sent.takeFirst();
            const auto p = std::find_if(peers.begin(), peers.end(), [&](const KadPeer &x) { return x.ip == s.ip; });
            if (p == peers.end()) continue;
            KadReq q;
            if (s.op == KADEMLIA2_REQ && decodeKadReq(s.payload, &q)) names(*p, q.target, {});
            else if (s.op == KADEMLIA2_PUBLISH_SOURCE_REQ || s.op == KADEMLIA2_PUBLISH_KEY_REQ)
                from(*p, KADEMLIA2_PUBLISH_RES, encodePublishRes({KadId::fromWire(s.payload.left(16)), 10}));
        }
    }
};

SearchResEntry fileCalled(const char *name)
{
    return {KadId::fromHash(md4(name)), {Tag::makeStr(TAG_FILENAME, QString::fromLatin1(name)), Tag::makeInt(TAG_FILESIZE, 1000)}};
}
mx::SearchQuery query(const char *words)
{
    mx::SearchQuery q;
    q.id = 7;
    q.text = QString::fromLatin1(words);
    return q;
}
} // namespace

class TstKadMap : public QObject {
    Q_OBJECT
private slots:
    void whoNamedWhom()
    {
        Node n;
        const KadId target = kadKeywordHash(QStringLiteral("sintel"));
        const auto at = [&](int i, quint32 distance) { return peer(i, target ^ KadId(distance, 1, 2, quint32(i))); };
        const KadPeer a = at(1, 0x08000000), b = at(2, 0x10000000), c = at(3, 0x20000000), d = at(4, 0x40000000);
        const KadPeer n1 = at(11, 0x00100000), n2 = at(12, 0x00200000), n3 = at(13, 0x00010000), stranger = at(14, 0x00000100);
        for (const KadPeer &p : {a, b, c, d}) QVERIFY(n.know(p));
        const qint64 started = n.host.kadNowSecs() * 1000;
        QVERIFY(n.node->search(query("sintel")));
        n.host.ms += 120;
        n.names(a, target, {n1, n2});
        n.host.ms += 80;
        n.names(b, target, {n1, n3});                                   // n1 is known already: a named it first
        n.names(stranger, target, {at(15, 0x00000200)});                // nobody asked it
        n.host.ms += 200;
        n.names(n1, target, {});

        const mx::MapRun early = n.run(km::RunKind::Search);
        QCOMPARE(early.subject, QStringLiteral("sintel"));
        QCOMPARE(early.target, target.toHash());
        QCOMPARE(early.started, started);
        QCOMPARE(early.ended, 0);
        QCOMPARE(early.steps.size(), 6);
        const auto step = [&](const mx::MapRun &r, const KadPeer &p) {
            for (const mx::MapStep &s : r.steps) if (s.node == idOf(p)) return s;
            return mx::MapStep();
        };
        QCOMPARE(stateOf(step(early, a)), km::StepState::Answered);
        QCOMPARE(step(early, a).answered - step(early, a).asked, 120);
        QCOMPARE(step(early, a).from, QString());
        QCOMPARE(stateOf(step(early, c)), km::StepState::Asked);
        QCOMPARE(step(early, n1).from, idOf(a));
        QCOMPARE(step(early, n2).from, idOf(a));
        QCOMPARE(step(early, n3).from, idOf(b));
        QCOMPARE(step(early, n1).heardOf, started + 120);
        QCOMPARE(step(early, n1).answered, started + 400);
        QCOMPARE(qFromBigEndian<quint32>(step(early, n1).place.constData()), 0x00100000u);
        QVERIFY(step(early, stranger).node.isEmpty());
        QVERIFY(step(early, d).node.isEmpty());                         // in our own table, not asked: no step

        // the search goes on: n1 is asked for results and has two files of that name, and one that does not match
        for (int i = 0; i < 20 && !n.node->networkMap().runs.isEmpty() && !reachedOf(step(n.run(km::RunKind::Search), n1)); ++i) n.seconds(1);
        QVERIFY(reachedOf(step(n.run(km::RunKind::Search), n1)) > 0);
        n.from(n1, KADEMLIA2_SEARCH_RES, encodeSearchRes({n1.id, target, {fileCalled("Sintel 1.mkv"), fileCalled("Sintel 2.mkv"), fileCalled("other.mkv")}}));
        n.seconds(60);
        const mx::MapRun over = n.run(km::RunKind::Search);                      // the user's search stays, the map was never opened
        QVERIFY(over.ended > over.started);
        // [maps-3] it ended on the clock of its steps, which stands 400 ms past a second now: not on whole seconds
        QCOMPARE((over.ended - over.started) % 1000, 400);
        for (const mx::MapStep &s : over.steps) QVERIFY(qMax(s.asked, s.answered) <= over.ended);
        QCOMPARE(over.results, 2);
        QCOMPARE(stateOf(step(over, n1)), km::StepState::GaveResults);
        QCOMPARE(step(over, n1).results, 2);
        QCOMPARE(stateOf(step(over, a)), km::StepState::Answered);
        QCOMPARE(step(over, a).results, 0);
        for (const KadPeer &p : {c, d, n2, n3}) QCOMPARE(stateOf(step(over, p)), km::StepState::Silent);
        QCOMPARE(step(over, d).from, QString());                        // asked when nobody closer was left
        QCOMPARE(over.steps.size(), 7);
        n.node->forgetMapRuns();
        QVERIFY(n.run(km::RunKind::Search).id.isEmpty());
    }

    void onlyWhatIsWantedIsRecorded()
    {
        Node n;
        for (int i = 0; i < 6; ++i) QVERIFY(n.know(peer(i, KadId::random())));
        // the program's own lookups while nobody looks: a line of the list, no path, gone when they end
        n.seconds(12);
        QVERIFY(n.node->runningLookups() > 0);
        const mx::NetworkMap before = n.node->networkMap();
        QCOMPARE(before.runs.size(), n.node->runningLookups());
        QCOMPARE(before.detail.get<km::Figures>()->lookups, n.node->runningLookups());
        for (const mx::MapRun &r : before.runs) {
            QVERIFY(r.steps.isEmpty());
            QVERIFY(r.started > 0 && !r.ended);
        }
        // watched: with their path, and they stay when they end; no more than the limit
        n.node->setMapWatched(true);
        n.seconds(1200);
        const mx::NetworkMap watched = n.node->networkMap();
        QVERIFY(std::any_of(watched.runs.begin(), watched.runs.end(), [](const mx::MapRun &r) { return r.ended && !r.steps.isEmpty(); }));
        QVERIFY(watched.runs.size() <= mx::kMapOwnRuns);
        for (int i = 1; i < watched.runs.size(); ++i) QVERIFY(watched.runs.at(i - 1).id.toInt() > watched.runs.at(i).id.toInt());
        n.node->setMapWatched(false);
        const mx::NetworkMap closed = n.node->networkMap();
        QCOMPARE(closed.runs.size(), n.node->runningLookups());
        for (const mx::MapRun &r : closed.runs) QVERIFY(r.steps.isEmpty());
        // the user's searches: the last five. The contacts never answered and are gone by now
        for (int i = 20; i < 26; ++i) QVERIFY(n.know(peer(i, KadId::random())));
        for (const char *w : {"alpha", "bravo", "charlie", "delta", "echo", "foxtrot", "golf"}) QVERIFY(n.node->search(query(w)));
        const auto searches = [&n] {
            QStringList words;
            const mx::NetworkMap m = n.node->networkMap();
            for (const mx::MapRun &r : m.runs) if (kindOf(r) == km::RunKind::Search) words << r.subject;
            return words;
        };
        const QStringList lastFive{QStringLiteral("golf"), QStringLiteral("foxtrot"), QStringLiteral("echo"), QStringLiteral("delta"), QStringLiteral("charlie")};
        QCOMPARE(searches(), lastFive);                                 // [maps-3] all seven run: the newest five
        n.seconds(70);
        QCOMPARE(searches(), lastFive);                                 // they ended
        n.node->stop();
        QCOMPARE(n.node->networkMap(), mx::NetworkMap());
    }

    // [maps-3] a lookup without a path (nobody looked when it started) counts as asked only the nodes a request left
    // for: those the packet limit held back asked nobody
    void aRequestThatDidNotLeaveAskedNobody()
    {
        Node n(0xFFFFFFFFu, false, 1);                                  // one packet a second
        for (int i = 0; i < 6; ++i) QVERIFY(n.know(peer(70 + i, KadId::random())));
        n.seconds(12);
        QVERIFY(n.node->counters().droppedRate > 0);
        const mx::NetworkMap m = n.node->networkMap();
        QHash<QByteArray, int> runsOf;
        for (const mx::MapRun &r : std::as_const(m.runs)) ++runsOf[r.target];
        int checked = 0;
        for (const mx::MapRun &r : std::as_const(m.runs)) {
            QVERIFY(r.steps.isEmpty());
            if (runsOf.value(r.target) != 1) continue;                  // two lookups of one target: their requests mix
            QSet<quint32> to;
            for (const Sent &s : std::as_const(n.host.sent)) {
                KadReq q;
                if (s.op == KADEMLIA2_REQ && decodeKadReq(s.payload, &q) && q.target.toHash() == r.target) to.insert(s.ip);
            }
            QCOMPARE(r.asked, int(to.size()));
            ++checked;
        }
        QVERIFY(checked > 0);
    }

    // [maps-3] "forget" in the tab: a search of the user that runs goes on, but its words are no longer shown, also not
    // after its next answer. A search the user starts afterwards is shown
    void forgetHidesASearchThatRuns()
    {
        Node n;
        const KadId target = kadKeywordHash(QStringLiteral("sintel"));
        const KadPeer a = peer(1, target ^ KadId(0x08000000, 1, 2, 1)), b = peer(2, target ^ KadId(0x10000000, 1, 2, 2));
        for (const KadPeer &p : {a, b}) QVERIFY(n.know(p));
        QVERIFY(n.node->search(query("sintel")));
        const auto shown = [&n](const char *words) {
            const mx::NetworkMap m = n.node->networkMap();
            return std::any_of(m.runs.cbegin(), m.runs.cend(), [&](const mx::MapRun &r) { return r.subject == QLatin1String(words); });
        };
        QVERIFY(shown("sintel"));
        const int running = n.node->runningLookups();
        n.node->forgetMapRuns();
        QVERIFY(!shown("sintel"));
        QCOMPARE(n.node->runningLookups(), running);                    // it goes on
        n.host.ms += 100;
        n.names(a, target, {peer(3, target ^ KadId(0x00100000, 1, 2, 3))});
        n.seconds(1);
        QVERIFY(!shown("sintel"));
        QVERIFY(n.node->search(query("elephants")));
        QVERIFY(shown("elephants"));
        QVERIFY(!shown("sintel"));
        n.seconds(120);                                                 // both end: only the new one is kept
        QVERIFY(shown("elephants"));
        QVERIFY(!shown("sintel"));
    }

    // [maps-3] a lookup without a path: asked and answered count nodes on every kind (a look around counted 1 for any
    // answers, a firewall test its answers), and the nodes it asked are the steps left out
    void aRunWithoutAPathCountsNodes()
    {
        Node n;
        QList<KadPeer> peers;
        for (int i = 0; i < 6; ++i) peers << peer(80 + i, KadId::random());
        for (const KadPeer &p : std::as_const(peers)) QVERIFY(n.know(p));
        n.seconds(12);                                                  // the program's own lookups, nobody looks
        QHash<QByteArray, QSet<quint32>> asked, answered;
        while (!n.host.sent.isEmpty()) {
            const Sent s = n.host.sent.takeFirst();
            KadReq q;
            if (s.op != KADEMLIA2_REQ || !decodeKadReq(s.payload, &q)) continue;
            asked[q.target.toHash()].insert(s.ip);
            const auto p = std::find_if(peers.begin(), peers.end(), [&](const KadPeer &k) { return k.ip == s.ip; });
            if (p == peers.end() || (s.ip >> 8) % 2) continue;          // half of them answer (a second answer is unasked)
            n.names(*p, q.target, {});
            answered[q.target.toHash()].insert(s.ip);
        }
        const mx::NetworkMap m = n.node->networkMap();
        QVERIFY(!m.runs.isEmpty());
        int some = 0;
        for (const mx::MapRun &r : m.runs) {
            QVERIFY(r.steps.isEmpty());
            QCOMPARE(r.asked, int(asked.value(r.target).size()));
            QCOMPARE(r.answered, int(answered.value(r.target).size()));
            QCOMPARE(r.stepsLeftOut, r.asked);
            some += r.answered > 0;
        }
        QVERIFY(some > 0);
    }

    void aNodeThatStoredIsSeen()
    {
        Node n;
        QList<KadPeer> peers;
        for (int i = 0; i < 12; ++i) {
            peers << peer(i, KadId::random());
            QVERIFY(n.know(peers.last()));
        }
        n.node->setMapWatched(true);
        mx::SharedFile f;
        f.name = QStringLiteral("Big Buck Bunny.mkv");
        f.size = 5000;
        f.hashes.ed2k = md4("bunny");
        n.node->setSharedFiles({f});
        n.from(peers.first(), KADEMLIA2_PING, {});                      // connected
        for (int i = 0; i < 200; ++i) {
            n.seconds(1);
            n.answerAll(peers);
        }
        const mx::MapRun r = n.run(km::RunKind::PublishFile);
        QCOMPARE(r.subject, f.name);
        int stored = 0;
        for (const mx::MapStep &s : r.steps) stored += stateOf(s) == km::StepState::GaveResults;
        QVERIFY(stored > 0);
        QCOMPARE(r.results, stored);
        QVERIFY(!n.run(km::RunKind::PublishWord).id.isEmpty());
        QCOMPARE(n.run(km::RunKind::LookAroundSelf).results, -1);
    }

    // [maps-3] review H1: a store request held back because the node is near its limit (kad-616 r5) asked nobody. The
    // run's "Asked" and its steps say the same: here X, named by the first nodes, had 7 requests of the user's searches
    // in this minute and takes no store request now
    void aHeldStoreRequestAsksNobody()
    {
        Node n;
        n.node->setMapWatched(true);
        mx::SharedFile f;
        f.name = QStringLiteral("Elephants Dream.mkv");
        f.size = 5000;
        f.hashes.ed2k = md4("elephants");
        const KadId target = KadId::fromHash(f.hashes.ed2k);
        QList<KadPeer> first;
        for (int i = 0; i < 6; ++i) first << peer(60 + i, target ^ KadId(0x10000000u << (i % 3), 1, 2, quint32(i)));
        const auto knowFirst = [&] { for (const KadPeer &p : std::as_const(first)) QVERIFY(n.know(p)); };
        knowFirst();
        n.from(first.first(), KADEMLIA2_PING, {});                      // connected
        for (int i = 0; i < 120; ++i) {                                 // the lookup of its own ID ends: it may publish
            n.seconds(1);
            n.answerAll(first);
        }
        // X is the only contact for a moment: each of the user's searches asks it
        const KadPeer x = peer(50, target ^ KadId(0x00100000, 1, 2, 3));
        for (const KadPeer &p : std::as_const(first)) n.node->routing()->remove(p.id);
        QVERIFY(n.know(x));
        for (const char *w : {"alpha", "bravo", "charlie", "delta", "echo", "foxtrot", "golf"}) QVERIFY(n.node->search(query(w)));
        QCOMPARE(std::count_if(n.host.sent.begin(), n.host.sent.end(), [&](const Sent &s) { return s.ip == x.ip && s.op == KADEMLIA2_REQ; }), 7);
        n.host.sent.clear();
        n.node->routing()->remove(x.id);                                // the store lookup does not start with it
        knowFirst();
        n.node->setSharedFiles({f});
        const quint64 held = n.node->counters().storeRequestsHeld;
        for (int i = 0; i < 20 && n.node->counters().storeRequestsHeld == held; ++i) {
            n.seconds(1);
            while (!n.host.sent.isEmpty()) {                            // the first nodes name X
                const Sent s = n.host.sent.takeFirst();
                const auto p = std::find_if(first.begin(), first.end(), [&](const KadPeer &k) { return k.ip == s.ip; });
                KadReq q;
                if (p != first.end() && s.op == KADEMLIA2_REQ && decodeKadReq(s.payload, &q))
                    n.names(*p, q.target, q.target == target ? QList<KadPeer>{x} : QList<KadPeer>{});
            }
        }
        QVERIFY(n.node->counters().storeRequestsHeld > held);
        const mx::MapRun r = n.run(km::RunKind::PublishFile);
        QVERIFY(!r.id.isEmpty());
        int asked = 0;
        bool heardOfX = false;
        for (const mx::MapStep &s : r.steps) {
            asked += s.asked > 0;
            if (s.node == idOf(x)) heardOfX = s.asked == 0 && stateOf(s) == km::StepState::HeardOf;
        }
        QVERIFY(heardOfX);
        QVERIFY(asked > 0);
        QCOMPARE(r.asked, asked);
    }

    // [maps-3] the figures of the header and the path: users, entries kept for others, the bits from where on a node is
    // close enough (the tolerance 2^24 of eMule: 8 bits)
    void theFigures()
    {
        Node n(1u << 24);
        quint8 load = 0;
        const TagList file{Tag::makeStr(TAG_FILENAME, QStringLiteral("Sintel.mkv")), Tag::makeInt(TAG_FILESIZE, 1000)};
        QVERIFY(n.node->index().addKeyword(kadKeywordHash(QStringLiteral("sintel")), KadId::fromHash(md4("sintel")), 0xC6120101u, file,
                                           n.host.kadNowSecs(), &load));
        QVERIFY(n.node->index().addKeyword(kadKeywordHash(QStringLiteral("open")), KadId::fromHash(md4("sintel")), 0xC6120101u, file,
                                           n.host.kadNowSecs(), &load));
        const TagList source{Tag::makeInt(TAG_SOURCETYPE, 1), Tag::makeInt(TAG_SOURCEPORT, 4662), Tag::makeInt(TAG_FILESIZE, 1000)};
        QVERIFY(n.node->index().addSource(KadId::fromHash(md4("sintel")), KadId::random(), 0xC6120201u, 4672, source, n.host.kadNowSecs(), &load));
        const mx::NetworkMap read = n.node->networkMap();               // [maps-3] review M4: the part lives in the map
        const km::Figures *f = read.detail.get<km::Figures>();
        QVERIFY(f);
        QCOMPARE(f->stored, 3);
        QCOMPARE(f->reachBits, 8);
        QCOMPARE(f->users, 0);                                          // not connected: no estimate
        const auto reachBits = [](quint32 tolerance) {
            const mx::NetworkMap m = Node(tolerance).node->networkMap();
            return m.detail.get<km::Figures>()->reachBits;
        };
        QCOMPARE(reachBits(0xFFFFFFFFu), 0);
        QCOMPARE(reachBits(1u << 20), 12);
        Node lan(1u << 24, true);
        for (int i = 0; i < 3; ++i) QVERIFY(lan.know(peer(i, KadId::random())));
        lan.from(peer(0, KadId::random()), KADEMLIA2_PING, {});         // connected
        const mx::NetworkMap connected = lan.node->networkMap();
        QCOMPARE(connected.detail.get<km::Figures>()->users, 3);
    }

    void theLimitOfSteps()
    {
        qint64 now = 1000;
        LookupTrace t(KadId(), [&now] { return now; });
        const KadPeer first = peer(0, KadId(1, 0, 0, 0));
        t.asked(first);
        for (int i = 1; i < 700; ++i) t.heard(peer(i, KadId(1, 0, 0, quint32(i))), first.id);
        t.heard(peer(5, KadId(1, 0, 0, 5)), KadId(1, 0, 0, 3));         // known already
        QCOMPARE(t.steps(false).size(), mx::kMapMaxSteps);
        QCOMPARE(t.leftOut(), 700 - mx::kMapMaxSteps);
        // [maps-3] one that was left out and is named again, and asked: still one node left out
        t.heard(peer(650, KadId(1, 0, 0, 650)), KadId(1, 0, 0, 7));
        t.asked(peer(650, KadId(1, 0, 0, 650)));
        QCOMPARE(t.leftOut(), 700 - mx::kMapMaxSteps);
        QCOMPARE(t.steps(false).at(5).from, idOf(first));
        QCOMPARE(stateOf(t.steps(false).first()), km::StepState::Asked);
        now += km::kSilentMs + 1;                                       // [maps-3] nothing by the clock: the view says Silent
        QCOMPARE(stateOf(t.steps(false).first()), km::StepState::Asked);
        QCOMPARE(stateOf(t.steps(true).first()), km::StepState::Silent); // the lookup ended without its answer
        t.answered(first.id);
        QCOMPARE(stateOf(t.steps(true).first()), km::StepState::Answered);
        QCOMPARE(stateOf(t.steps(true).at(1)), km::StepState::HeardOf);
    }

    void theZonesHoldEveryContact()
    {
        const KadId me = KadId::random();
        RoutingTable t(me);
        const auto check = [&] {
            const QList<RoutingTable::ZoneInfo> zones = t.zones();
            QCOMPARE(zones.size(), t.zoneCount());
            int all = 0;
            quint64 next = 0;                                           // the zones follow each other without a gap
            for (const RoutingTable::ZoneInfo &z : zones) {
                QCOMPARE(quint64(z.prefix), next);
                next += Q_UINT64_C(1) << (32 - z.level);
                all += int(z.contacts.size());
                for (const Contact *c : z.contacts) QCOMPARE(quint64(c->distance.chunk(0)) >> (32 - z.level), quint64(z.prefix) >> (32 - z.level));
            }
            QCOMPARE(next, Q_UINT64_C(1) << 32);
            QCOMPARE(all, t.count());
        };
        check();                                                        // one empty zone
        QList<KadId> ids;
        for (int i = 0; i < 3000; ++i) {
            const KadPeer p = peer(i, KadId::random());
            bool v = true;
            if (t.add(p, 0, 0, v, false, false, 1700000000)) ids << p.id;
        }
        check();
        const int split = t.zoneCount();
        QVERIFY(split > 16);
        for (int i = 0; i < ids.size(); ++i) if (i % 10) t.remove(ids.at(i));
        QVERIFY(t.consolidate() > 0);
        QVERIFY(t.zoneCount() < split);
        check();
    }

    void readingItSendsNothing()
    {
        Node n;
        n.node->setMapWatched(true);
        // contacts at every distance: more than a map shows
        for (int i = 0; i < 40000; ++i) n.know(peer(i, KadId::randomWithPrefix(n.node->id(), 1 + i % 60)));
        QVERIFY2(n.node->contacts() > mx::kMapMaxNodes, qPrintable(QString::number(n.node->contacts())));
        QVERIFY(n.node->search(query("sintel")));
        n.seconds(3);
        const int datagrams = n.host.datagrams;
        const KadCounters before = n.node->counters();
        QVERIFY(datagrams > 0);
        QElapsedTimer clock;
        clock.start();
        mx::NetworkMap map;
        for (int i = 0; i < 20; ++i) map = n.node->networkMap();
        qInfo("%d contacts, %d zones: %.1f ms a read", n.node->contacts(), n.node->routing()->zoneCount(), double(clock.elapsed()) / 20);
        QCOMPARE(n.host.datagrams, datagrams);
        QCOMPARE(n.node->counters().packetsOut, before.packetsOut);
        QCOMPARE(n.node->counters().droppedRate, before.droppedRate);
        QCOMPARE(n.node->counters().lookups, before.lookups);
        QCOMPARE(map, n.node->networkMap());                            // nothing happened: the same map
        // [maps-3] a minute later, and still nothing happened (no tick, no packet): the same map, its asked nodes too
        QVERIFY(std::any_of(map.runs.cbegin(), map.runs.cend(), [](const mx::MapRun &r) {
            return std::any_of(r.steps.cbegin(), r.steps.cend(), [](const mx::MapStep &s) { return s.asked && !s.answered; });
        }));
        n.host.ms += 60000;
        QCOMPARE(n.node->networkMap(), map);
        // [maps-3] IDs that share up to 60 bits with ours make the table deeper than 32 levels: a zone holds those of one
        // prefix of 32 bits, and the zones still follow each other without a gap
        QVERIFY2(n.node->routing()->maxDepth() > km::kZoneLevels, qPrintable(QString::number(n.node->routing()->maxDepth())));
        quint64 next = 0;
        bool full = false;
        for (const km::Zone &z : map.detail.get<km::Figures>()->zones) {
            QVERIFY(z.level >= 1 && z.level <= km::kZoneLevels);
            QCOMPARE(quint64(z.prefix), next);
            next += Q_UINT64_C(1) << (32 - z.level);
            full = full || z.count() > 10;                              // leaves of more than 32 bits in one zone
        }
        QCOMPARE(next, Q_UINT64_C(1) << 32);
        QVERIFY(full);

        QCOMPARE(map.nodes.size(), mx::kMapMaxNodes);
        QCOMPARE(map.nodesLeftOut, n.node->contacts() - mx::kMapMaxNodes);
        for (int i = 1; i < map.nodes.size(); ++i) QVERIFY(map.nodes.at(i - 1).place <= map.nodes.at(i).place);
        int counted = 0;
        for (const km::Zone &z : map.detail.get<km::Figures>()->zones) counted += z.count();
        QCOMPARE(counted, n.node->contacts());                          // the zones are complete
        const mx::MapNode &c = map.nodes.first();
        const Contact *real = n.node->routing()->closestContacts(n.node->id(), 4, 1, false).first();
        const km::Node &k = *c.detail.get<km::Node>();
        QCOMPARE(k.idHex, real->id.toHex());
        QCOMPARE(k.age, km::Age::NotChecked);
        QCOMPARE(k.inTableSince, real->created * 1000);
        QCOMPARE(k.lastHello, 0);                                           // others named it, it said nothing itself
    }

    // [maps-review] rule 5: a keyword lookup of a search made BEFORE "forget" that waits for its target (a lookup of
    // the same target runs, or 64 run) starts after the forget, is traced as every keyword lookup, and so shows the
    // forgotten words again. Expected: never shown again
    void reviewAWaitingLookupOfBeforeForgetStaysHidden()
    {
        Node n;
        const KadId target = kadKeywordHash(QStringLiteral("sintel"));
        const KadPeer a = peer(1, target ^ KadId(0x08000000, 1, 2, 1)), b = peer(2, target ^ KadId(0x10000000, 1, 2, 2));
        for (const KadPeer &p : {a, b}) QVERIFY(n.know(p));
        mx::SearchQuery q1 = query("sintel"), q2 = query("sintel");
        q2.id = 8;
        QVERIFY(n.node->search(q1));
        QVERIFY(n.node->search(q2));                                    // the same target: it waits
        const auto shown = [&n](const char *words) {
            const mx::NetworkMap m = n.node->networkMap();
            return std::any_of(m.runs.cbegin(), m.runs.cend(), [&](const mx::MapRun &r) { return r.subject == QLatin1String(words); });
        };
        QVERIFY(shown("sintel"));
        n.node->forgetMapRuns();
        QVERIFY(!shown("sintel"));
        bool again = false;
        for (int i = 0; i < 200 && !again; ++i) {
            n.seconds(1);
            again = shown("sintel");
        }
        QVERIFY2(!again, "the words of a search made before forget are shown again");
    }

    // [maps-review] the user searches "sintel", forgets, and searches "sintel" again at once: the new search is a
    // lookup of the same target, which waits for the old (hidden) one to end. Expected by the comment of
    // KadNode::forgetMapRuns ("A search the user starts again is a new lookup and is shown"): shown at once
    void reviewTheSameWordsAgainAfterForget()
    {
        Node n;
        const KadId target = kadKeywordHash(QStringLiteral("sintel"));
        const KadPeer a = peer(1, target ^ KadId(0x08000000, 1, 2, 1)), b = peer(2, target ^ KadId(0x10000000, 1, 2, 2));
        for (const KadPeer &p : {a, b}) QVERIFY(n.know(p));
        mx::SearchQuery q1 = query("sintel"), q2 = query("sintel");
        q2.id = 8;
        QVERIFY(n.node->search(q1));
        n.node->forgetMapRuns();
        QVERIFY(n.node->search(q2));
        const auto shown = [&n](const char *words) {
            const mx::NetworkMap m = n.node->networkMap();
            return std::any_of(m.runs.cbegin(), m.runs.cend(), [&](const mx::MapRun &r) { return r.subject == QLatin1String(words); });
        };
        int at = -1;
        for (int i = 0; i < 200 && at < 0; ++i) {
            if (shown("sintel")) at = i;
            else n.seconds(1);
        }
        qInfo("the new search for the same words is shown after %d s", at);
        QCOMPARE(at, 0);
    }

    // [maps-3] review H1: a search of the user that waits for its lookup (one of the same word runs) is a run from the
    // moment it is made: waiting, no steps, nobody asked. When its lookup starts it is a run of its own id with steps
    void aWaitingSearchIsShownWaiting()
    {
        Node n;
        const KadId target = kadKeywordHash(QStringLiteral("sintel"));
        const KadPeer a = peer(1, target ^ KadId(0x08000000, 1, 2, 1)), b = peer(2, target ^ KadId(0x10000000, 1, 2, 2));
        for (const KadPeer &p : {a, b}) QVERIFY(n.know(p));
        mx::SearchQuery q1 = query("sintel"), q2 = query("sintel");
        q2.id = 8;
        QVERIFY(n.node->search(q1));
        n.seconds(2);
        QVERIFY(n.node->search(q2));
        const auto waitingOnes = [&n] {
            QList<mx::MapRun> l;
            const mx::NetworkMap m = n.node->networkMap();
            for (const mx::MapRun &r : m.runs)
                if (const km::Run *k = r.detail.get<km::Run>(); k && k->waiting) l << r;
            return l;
        };
        mx::NetworkMap first = n.node->networkMap();
        first.runs.removeIf([](const mx::MapRun &r) { return r.subject != QLatin1String("sintel"); });   // and the node's own lookups
        QCOMPARE(first.runs.size(), 2);
        QCOMPARE(waitingOnes().size(), 1);
        const mx::MapRun w = waitingOnes().first();
        QCOMPARE(w.subject, QStringLiteral("sintel"));
        QCOMPARE(kindOf(w), km::RunKind::Search);
        QCOMPARE(w.ended, 0);
        QVERIFY(w.steps.isEmpty());
        QCOMPARE(w.asked, 0);
        QCOMPARE(w.answered, 0);
        QCOMPARE(w.target, first.runs.last().target);                    // the target of the running one
        QCOMPARE(first.runs.first().id, w.id);                            // the newest first: made after the running one
        int at = -1;
        for (int i = 0; i < 200 && at < 0; ++i) {
            n.seconds(1);
            if (waitingOnes().isEmpty()) at = i;
        }
        QVERIFY(at >= 0);
        const mx::NetworkMap later = n.node->networkMap();
        QVERIFY(std::none_of(later.runs.cbegin(), later.runs.cend(), [&w](const mx::MapRun &r) { return r.id == w.id; }));
        QCOMPARE(std::count_if(later.runs.cbegin(), later.runs.cend(), [](const mx::MapRun &r) { return r.subject == QLatin1String("sintel"); }), 2);
    }

    // [maps-review] the cost of a trace on the hot path of a lookup (a user's keyword lookup is traced whether or not
    // anybody watches): heard + asked + answered + reached for 5,000 nodes, 1,000 of one node again (a node that
    // answers again and again), and a whole lookup's response with and without a trace
    void reviewTheCostOfATrace()
    {
        const KadId target = KadId::random();
        qint64 clock = 1700000000000;
        LookupTrace t(target, [&clock] { return ++clock; });
        QList<KadPeer> peers;
        for (int i = 0; i < 5000; ++i) peers << peer(i, KadId::random());
        QElapsedTimer e;
        e.start();
        for (int i = 0; i < peers.size(); ++i) {
            t.heard(peers[i], peers[qMax(0, i - 1)].id);
            t.asked(peers[i]);
            t.answered(peers[i].id);
            t.reached(peers[i].id);
        }
        const qint64 ns = e.nsecsElapsed();
        e.restart();
        for (int i = 0; i < 10000; ++i) t.answered(peers[1].id);
        const qint64 again = e.nsecsElapsed();
        qInfo("traced: %.0f ns per node (4 events), %.0f ns per answer of a node already known; steps %d, left out %d",
              double(ns) / peers.size(), double(again) / 10000, int(t.steps(false).size()), t.leftOut());
        QVERIFY(t.steps(false).size() <= mx::kMapMaxSteps);
        QCOMPARE(t.leftOut(), 5000 - mx::kMapMaxSteps);
        // [maps-3] review: the IDs a lookup met are kept as far as the steps tell nodes apart, and a known one still counts
        for (int i = 5000; i < 12000; ++i) t.heard(peer(i, KadId::random()), peers[0].id);
        QCOMPARE(t.idsForTests(), mx::MapSteps::kMaxNodes);
        const int before = t.answered();
        t.asked(peers[2]);
        t.answered(peers[2].id);
        QCOMPARE(t.answered(), before);                                 // answered before: one node is counted once
    }

    void thePlugin()
    {
        QTemporaryDir dir;
        mxtest::MemSettings settings;
        mxtest::FileLibrary lib;
        mxtest::NullLimiter limiter;
        for (const char *k : {"ed2k/autoConnect", "ed2k/autoUpdateServerList", "ed2k/udpPing", "kad/firewallChecks", "kad/autoBootstrap"})
            settings.setValue(QLatin1String(k), false);
        for (const char *k : {"ed2k/allowLan", "kad/allowLan", "kad/allowSameIp"}) settings.setValue(QLatin1String(k), true);
        settings.setValue(QStringLiteral("ed2k/tcpPort"), 0);
        settings.setValue(QStringLiteral("ed2k/udpPort"), 0);
        KadPlugin kad(makeSharedCore());
        mx::PluginContext ctx = mxtest::makeContext(&settings, &lib, &limiter, dir.path());
        ctx.dataDir = QDir(dir.path()).filePath(QStringLiteral("kad"));
        kad.init(ctx);
        QVERIFY(kad.hasMap());
        kad.setMapWatched(true);                                        // before there is a node
        QVERIFY(kad.networkMap().nodes.isEmpty());
        kad.start();
        QVERIFY(kad.node());
        KadPeer p = peer(1, KadId::random());
        p.ip = 0x7F000001;
        p.udpPort = 9;
        bool verified = true;
        QVERIFY(kad.node()->routing()->add(p, 0, 0, verified, false, false, kad.kadNowSecs()));
        const quint64 out = kad.node()->counters().packetsOut;
        const mx::NetworkMap map = kad.networkMap();
        QCOMPARE(kad.node()->counters().packetsOut, out);
        QCOMPARE(map.nodes.size(), 1);
        QStringList ids;
        for (const mx::ServerEntry &e : kad.servers()) ids << e.id;
        QVERIFY(ids.contains(map.nodes.first().id));                    // a contact of servers() and of the map: one row
        kad.stop();
        QVERIFY(kad.networkMap().nodes.isEmpty());
    }
};

QTEST_GUILESS_MAIN(TstKadMap)
#include "tst_kad_map.moc"
