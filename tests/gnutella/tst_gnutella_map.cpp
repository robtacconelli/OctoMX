// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the tab "Gnutella" (docs/designs/network-maps/gnutella.md) from the real plugin: one leaf on two
// ultrapeer stubs (up_stub.h). Who answered, by hops and ultrapeer; messages by kind; whether a link has the search table as
// it is now; that reading the map sends nothing and that no word of others' searches is in it.
// [maps-3] Every slot makes what it checks itself (no slot needs another to have run, M1 of the tests review); the push
// proxy, the messages of each link and the states before a link is up are checked exactly; the cells of a table of any size.
// [maps-3] Phase B: the typed parts (mx/maps/gnutella_map.h), the counters by key, the searches on MapRunLog (a user once).
// Fix round: asked = the ultrapeers a search went to, each once (they are nodes, the users behind them are not asked by
// us); a search running when the history is cleared is not listed again; the map does not change with time alone.
#include "gnut_plugin_impl.h"
#include "test_support.h"
#include "up_stub.h"

#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>

using namespace mx::gnut;
using namespace gnuttest;
namespace gm = mx::gnutmap;

namespace {
QByteArray guidOf(char c) { return QByteArray(16, c); }

Message hitMessage(const QByteArray &query, int hops, const QByteArray &user, const HostPort &at, const QStringList &names, bool firewalled = false, bool busy = false)
{
    QList<HitResult> results;
    for (const QString &n : names) {
        HitResult r;
        r.index = quint32(results.size() + 1);
        r.size = 5000;
        r.name = n;
        results << r;
    }
    HitTrailer t;
    t.serventGuid = user;
    t.firewalled = firewalled;
    t.busy = busy;
    Message m = Message::make(MsgQueryHit, buildQueryHitPayload(at, 100, results, t), 3, query);
    m.hops = quint8(hops);
    return m;
}

// the typed parts, read as the view reads them; none: the defaults
gm::Node gnutOf(const mx::MapNode &n) { const gm::Node *d = n.detail.get<gm::Node>(); return d ? *d : gm::Node(); }
gm::Step gnutOf(const mx::MapStep &s) { const gm::Step *d = s.detail.get<gm::Step>(); return d ? *d : gm::Step(); }
gm::Figures figuresOf(const mx::NetworkMap &m) { const gm::Figures *d = m.detail.get<gm::Figures>(); return d ? *d : gm::Figures(); }

// every text of a map, to look for what must not be in it
QString allTexts(const mx::NetworkMap &m)
{
    QStringList l;
    for (const mx::MapNode &n : m.nodes) l << n.id << n.name << n.address;
    for (const mx::MapRun &r : m.runs) {
        l << r.subject;
        for (const mx::MapStep &s : r.steps) l << s.node << s.from << gnutOf(s).program << gnutOf(s).address;
    }
    return l.join(QLatin1Char('\n'));
}
} // namespace

class TstGnutellaMap : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    UpStub m_one, m_two;
    MemSettings m_settings;
    FileLibrary m_lib;
    CountingLimiter m_limiter;
    std::unique_ptr<GnutellaPlugin> m_plugin;

    QString idOf(const UpStub &u) const { return QStringLiteral("127.0.0.1:%1").arg(u.port()); }
    qint64 counter(gm::Counter key) const
    {
        for (const mx::MapCounter &c : m_plugin->mapCounters())
            if (c.key == int(key)) return c.value;
        return -1;
    }
    mx::MapNode node(const UpStub &u) const
    {
        for (const mx::MapNode &n : m_plugin->networkMap().nodes)
            if (n.id == idOf(u)) return n;
        return {};
    }
    // starts a search and returns the ID its answers must carry
    QByteArray search(quint32 id, const QString &words, bool background = false)
    {
        mx::SearchQuery q;
        q.id = id;
        q.text = words;
        q.background = background;
        const auto queries = [](const UpStub &u) {
            QList<QByteArray> l;
            for (const Message &m : u.peers.first()->received) if (m.type == MsgQuery) l << m.guid;
            return l;
        };
        const int before = int(queries(m_one).size());
        m_plugin->search(q);
        if (!QTest::qWaitFor([&] { return queries(m_one).size() > before; }, 5000)) return {};
        return queries(m_one).last();
    }
    int received() const { return int(m_one.peers.first()->received.size() + m_two.peers.first()->received.size()); }
    // the counters of one direction
    qint64 sumOf(const gm::Counter (&keys)[gm::kMessageKinds]) const
    {
        qint64 n = 0;
        for (const gm::Counter k : keys) n += counter(k);
        return n;
    }
    // a number of every link
    qint64 sumOf(qint64 gm::Node::*field) const
    {
        qint64 n = 0;
        for (const mx::MapNode &x : m_plugin->networkMap().nodes) n += gnutOf(x).*field;
        return n;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        m_settings.setValue(QStringLiteral("gnutella/enabled"), true);
        m_settings.setValue(QStringLiteral("gnutella/port"), 0);
        m_settings.setValue(QStringLiteral("gnutella/maxUltrapeers"), 2);
        m_settings.setValue(QStringLiteral("gnutella/bootstrapHosts"), QStringList{idOf(m_one), idOf(m_two)});
        m_settings.setValue(QStringLiteral("gnutella/autoBootstrap"), false);
        m_settings.setValue(QStringLiteral("connection/firewalled"), QStringLiteral("open"));
        m_plugin = std::make_unique<GnutellaPlugin>();
        m_plugin->init(makeContext(&m_settings, &m_lib, &m_limiter, m_dir.filePath(QStringLiteral("a"))));
        const QString p = m_dir.filePath(QStringLiteral("share/a commons song.bin"));
        QVERIFY(writeFile(p, makeTestData(4000, 3)));
        m_plugin->setSharedFiles({m_lib.addFile(p)});
        QVERIFY(m_plugin->hasMap());
        QVERIFY(m_plugin->networkMap().nodes.isEmpty());
        m_plugin->start();
        QTRY_COMPARE_WITH_TIMEOUT(m_plugin->connectedCount(), 2, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(m_one.peers.size() == 1 && m_one.peers.first()->qrp.complete(), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(m_two.peers.size() == 1 && m_two.peers.first()->qrp.complete(), 10000);
    }

    void theLinks()
    {
        const mx::NetworkMap m = m_plugin->networkMap();
        QCOMPARE(m.nodes.size(), 2);
        QStringList servers;
        for (const mx::ServerEntry &e : m_plugin->servers()) servers << e.id;
        for (const mx::MapNode &n : m.nodes) {
            QVERIFY(servers.contains(n.id));             // one row of the list with the server
            QVERIFY(n.detail.get<gm::Node>());
            const gm::Node d = gnutOf(n);
            QCOMPARE(d.link, gm::Link::Linked);
            QCOMPARE(n.name, QStringLiteral("StubUP/1.0"));
            QVERIFY(qAbs(QDateTime::currentMSecsSinceEpoch() - d.linkedSince) < 60000);
            QCOMPARE(d.table, gm::Table::Current);
            QVERIFY(d.deflate);
            QVERIFY(!d.tls);
            QVERIFY(d.bytesIn > 0);
            QVERIFY(d.pingMs >= -1);
        }
        QVERIFY(m.detail.get<gm::Figures>());
        const gm::Figures f = figuresOf(m);
        const int used = f.tableSlotsUsed;
        QVERIFY(used > 0);
        QCOMPARE(f.tableSlots, 65536);
        QCOMPARE(f.files, 1);
        QCOMPARE(f.wanted, 2);
        QCOMPARE(f.firewalled, false);
        QVERIFY(f.known >= 2);
        const QByteArray cells = f.cells;
        QCOMPARE(cells.size(), gm::kCells);
        int sum = 0;
        for (const char c : cells) sum += quint8(c);
        QCOMPARE(sum, used);
        QVERIFY(m.runs.isEmpty());
    }

    void whoAnswered()
    {
        const QByteArray guid = search(1, QStringLiteral("commons song"));
        QCOMPARE(guid.size(), 16);
        const QString a = QStringLiteral("commons song a.mp3"), b = QStringLiteral("commons song b.mp3");
        UpStub::Peer *one = m_one.peers.first(), *two = m_two.peers.first();
        m_one.sendTo(one, hitMessage(guid, 3, guidOf('a'), HostPort{0xCB007105, 6346}, {a, b}));             // 203.0.113.5
        m_one.sendTo(one, hitMessage(guid, 1, guidOf('b'), HostPort{0xCB007106, 6346}, {a}, true));
        m_one.sendTo(one, hitMessage(guid, 200, guidOf('c'), HostPort{0xCB007107, 6346}, {a}, true, true));  // a wild claim
        m_one.sendTo(one, hitMessage(guid, 2, guidOf('d'), HostPort{0, 0}, {a}));                            // no address
        m_one.sendTo(one, hitMessage(guid, 2, guidOf('e'), HostPort{0xCB007109, 6346}, {QStringLiteral("unasked.exe")}));
        m_one.sendTo(one, hitMessage(guid, 1, m_plugin->serventGuid(), HostPort{0xCB007110, 6346}, {a}));    // ourselves
        QTRY_COMPARE_WITH_TIMEOUT(m_plugin->networkMap().runs.value(0).steps.size(), 5, 5000);
        // the first user again, through the other ultrapeer: a shorter way, one new file and one that is known
        m_two.sendTo(two, hitMessage(guid, 2, guidOf('a'), HostPort{0xCB007105, 6346}, {a, b, QStringLiteral("commons song c.mp3")}));
        QTRY_COMPARE_WITH_TIMEOUT(m_plugin->networkMap().runs.value(0).steps.value(0).results, 3, 5000);

        const mx::NetworkMap m = m_plugin->networkMap();
        QCOMPARE(m.runs.size(), 1);
        const mx::MapRun r = m.runs.first();
        QCOMPARE(r.subject, QStringLiteral("commons song"));
        QCOMPARE(r.asked, 2);                                            // the ultrapeers it went to; not the users
        QVERIFY(r.detail.isEmpty());
        QCOMPARE(r.answered, 5);                                         // users, 'a' once though it answered twice
        QCOMPARE(r.stepsLeftOut, 0);
        QCOMPARE(r.results, 6);
        QCOMPARE(r.ended, qint64(0));
        const auto step = [&r](char c) {
            for (const mx::MapStep &s : r.steps) if (s.node == guidHex(guidOf(c))) return s;
            return mx::MapStep();
        };
        QCOMPARE(step('a').from, idOf(m_two));
        QCOMPARE(gnutOf(step('a')).hops, 2);
        QCOMPARE(gnutOf(step('a')).answer, gm::Answer::Direct);
        QCOMPARE(gnutOf(step('a')).address, QStringLiteral("203.0.113.5:6346"));
        QCOMPARE(gnutOf(step('a')).program, QStringLiteral("OctoMX"));
        QVERIFY(!gnutOf(step('a')).firewalled);
        QVERIFY(step('a').answered >= r.started);
        QCOMPARE(step('a').heardOf, step('a').answered);                 // one clock: the time of its first answer
        QCOMPARE(step('a').asked, qint64(0));
        QCOMPARE(step('b').from, idOf(m_one));
        QCOMPARE(gnutOf(step('b')).answer, gm::Answer::Firewalled);
        QCOMPARE(gnutOf(step('b')).hops, 1);
        QCOMPARE(gnutOf(step('c')).answer, gm::Answer::Busy);
        QVERIFY(gnutOf(step('c')).firewalled);
        QCOMPARE(gnutOf(step('c')).hops, gm::kFarthest);
        QCOMPARE(gnutOf(step('d')).answer, gm::Answer::Firewalled);      // nobody can connect to it
        QVERIFY(gnutOf(step('d')).address.isEmpty());
        QCOMPARE(step('e').results, 0);                                  // answered, with nothing that matches
        QCOMPARE(gnutOf(node(m_one)).found, 4);
        QCOMPARE(gnutOf(node(m_two)).found, 1);

        m_plugin->cancelSearch(1);
        QVERIFY(m_plugin->networkMap().runs.first().ended >= r.started);
        m_one.sendTo(one, hitMessage(guid, 1, guidOf('f'), HostPort{0xCB007120, 6346}, {a}));
        QTest::qWait(300);
        QCOMPARE(m_plugin->networkMap().runs.first().steps.size(), 5);   // over: as in the list of results
    }

    void searchesOfTheProgramAreNotKept()
    {
        QCOMPARE(search(2, QStringLiteral("looking for sources"), true).size(), 16);
        QCOMPARE(m_plugin->networkMap().runs.size(), 1);
        m_plugin->cancelSearch(2);
    }

    // [maps-3] makes its own search and hits: it no longer needs whoAnswered to have run (passes alone)
    void messagesByKind()
    {
        using C = gm::Counter;
        const qint64 queries = counter(C::QueryIn), pushes = counter(C::PushIn), other = counter(C::OtherIn), pings = counter(C::PingIn),
                     hits = counter(C::HitIn), sentQueries = counter(C::QueryOut);
        QVERIFY(counter(C::TableOut) >= 4);          // at the start: a reset and at least one part to each
        QCOMPARE(counter(C::TableIn), qint64(0));
        QCOMPARE(m_plugin->mapCounters().size(), 12);
        QSet<int> keys;                              // twelve keys, each once, none of them None
        for (const mx::MapCounter &c : m_plugin->mapCounters()) {
            QVERIFY(c.key != int(C::None) && !c.level);
            keys << c.key;
        }
        QCOMPARE(keys.size(), 12);
        UpStub::Peer *one = m_one.peers.first();
        const QByteArray guid = search(4, QStringLiteral("melody counted"));
        QCOMPARE(guid.size(), 16);
        QTRY_COMPARE_WITH_TIMEOUT(counter(C::QueryOut), sentQueries + 2, 5000);   // one search to two ultrapeers
        m_one.sendTo(one, hitMessage(guid, 1, guidOf('m'), HostPort{0xCB007130, 6346}, {QStringLiteral("melody counted.mp3")}));
        m_one.sendTo(one, hitMessage(guid, 1, guidOf('n'), HostPort{0xCB007131, 6346}, {QStringLiteral("melody counted 2.mp3")}));
        QTRY_COMPARE_WITH_TIMEOUT(counter(C::HitIn), hits + 2, 5000);
        QueryMsg q;
        q.flags = QfMark;
        q.text = QStringLiteral("zebra secretword");
        for (int i = 0; i < 3; ++i) m_one.sendTo(one, Message::make(MsgQuery, buildQueryPayload(q), 3));
        PushMsg push;
        push.serventGuid = guidOf('x');
        push.ip = 0x7f000001;
        push.port = 9;
        m_one.sendTo(one, Message::make(MsgPush, buildPushPayload(push), 3));
        m_one.sendTo(one, Message::make(MsgPing, QByteArray(), 1));
        m_one.sendTo(one, Message::make(MsgVendor, buildVendorPayload("BEAR", 4, 1, QByteArray(1, '\0')), 1));   // hops flow 0
        QTRY_COMPARE_WITH_TIMEOUT(counter(C::OtherIn), other + 1, 5000);
        QCOMPARE(counter(C::QueryIn), queries + 3);
        QCOMPARE(counter(C::PushIn), pushes + 1);
        QCOMPARE(counter(C::PingIn), pings + 1);
        QCOMPARE(counter(C::HitIn), hits + 2);
        QVERIFY(gnutOf(node(m_one)).noQueries);
        QVERIFY(!gnutOf(node(m_two)).noQueries);
        // what others search for is counted and nowhere in the map
        const QString texts = allTexts(m_plugin->networkMap());
        QVERIFY(texts.contains(QStringLiteral("melody counted")));
        QVERIFY(!texts.contains(QStringLiteral("zebra")) && !texts.contains(QStringLiteral("secretword")));
        m_plugin->cancelSearch(4);
    }

    // [maps-3] the messages of each link: in sum those of the counters by kind (no link closed), and an ultrapeer got
    // as many as its link says it sent
    void messagesOfEachLink()
    {
        QTRY_COMPARE_WITH_TIMEOUT(sumOf(&gm::Node::messagesOut), sumOf(gm::kCounterOut), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(sumOf(&gm::Node::messagesIn), sumOf(gm::kCounterIn), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(gnutOf(node(m_one)).messagesOut, qint64(m_one.peers.first()->received.size()), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(gnutOf(node(m_two)).messagesOut, qint64(m_two.peers.first()->received.size()), 5000);
        QVERIFY(gnutOf(node(m_one)).messagesIn > 0);
    }

    // [maps-3] an ultrapeer that acknowledged being our push proxy says so, the other one not
    void thePushProxy()
    {
        QVERIFY(!gnutOf(node(m_one)).pushProxy && !gnutOf(node(m_two)).pushProxy);
        QByteArray body;
        putIp(body, 0x7f000001);
        putU16(body, m_one.port());
        m_one.sendTo(m_one.peers.first(), Message::make(MsgVendor, buildVendorPayload("LIME", 22, 2, body), 1));
        QTRY_VERIFY_WITH_TIMEOUT(gnutOf(node(m_one)).pushProxy, 5000);
        QVERIFY(!gnutOf(node(m_two)).pushProxy);
    }

    // [maps-3] a link being connected, then greeting (connected, the handshake not answered): each its state, then gone
    void beforeALinkIsUp()
    {
        QTcpServer silent;                           // accepts and says nothing
        QVERIFY(silent.listen(QHostAddress::LocalHost, 0));
        const QString id = QStringLiteral("127.0.0.1:%1").arg(silent.serverPort());
        const auto stateOf = [&] {
            for (const mx::MapNode &n : m_plugin->networkMap().nodes)
                if (n.id == id) return int(gnutOf(n).link);
            return -1;
        };
        m_plugin->connectServer(id);
        QCOMPARE(stateOf(), int(gm::Link::Connecting));   // before the event loop: the TCP connection is not up yet
        QTRY_COMPARE_WITH_TIMEOUT(stateOf(), int(gm::Link::Greeting), 5000);
        for (const mx::MapNode &n : m_plugin->networkMap().nodes)
            if (n.id == id) QCOMPARE(gnutOf(n).linkedSince, qint64(0));   // not linked: no "connected for"
        m_plugin->disconnectServer(id);
        QTRY_COMPARE_WITH_TIMEOUT(stateOf(), -1, 5000);
        QCOMPARE(m_plugin->networkMap().nodes.size(), 2);
    }

    void readingSendsNothing()
    {
        QTest::qWait(300);                           // what is on its way arrives
        const int before = received();
        const auto sent = [this] { return sumOf(gm::kCounterOut); };
        const qint64 messages = sent();
        const qint64 bytes = sumOf(&gm::Node::bytesOut);
        m_plugin->setMapWatched(true);
        QElapsedTimer t;
        t.start();
        mx::NetworkMap first = m_plugin->networkMap();
        for (int i = 0; i < 99; ++i) QCOMPARE(m_plugin->networkMap(), first);     // nothing in it grows by itself
        QVERIFY2(t.elapsed() < 2000, qPrintable(QStringLiteral("100 reads took %1 ms").arg(t.elapsed())));
        QCOMPARE(sent(), messages);
        QTest::qWait(500);
        QCOMPARE(received(), before);
        QCOMPARE(sent(), messages);
        QCOMPARE(sumOf(&gm::Node::bytesOut), bytes);
        m_plugin->setMapWatched(false);
    }

    void aChangedShareMakesTheTableOld()
    {
        const QByteArray cells = figuresOf(m_plugin->networkMap()).cells;
        const QString p = m_dir.filePath(QStringLiteral("share/another melody.bin"));
        QVERIFY(writeFile(p, makeTestData(4100, 4)));
        m_lib.addFile(p);
        m_plugin->setSharedFiles(m_lib.sharedFiles());
        QCOMPARE(gnutOf(node(m_one)).table, gm::Table::Old);
        QVERIFY(figuresOf(m_plugin->networkMap()).cells != cells);
        QTRY_COMPARE_WITH_TIMEOUT(gnutOf(node(m_one)).table, gm::Table::Current, 10000);
        QCOMPARE(gnutOf(node(m_two)).table, gm::Table::Current);
    }

    // [maps-3] L7: the cells of a table of any size; a small one has used cells (was: all 0), a large full one does not
    // wrap around (was: a char that overflowed)
    void cellsOfAnyTable()
    {
        QBitArray small(4096);
        for (int i = 0; i < 10; ++i) small.setBit(i);
        small.setBit(4095);
        QByteArray cells = mapCells(small, small.size());
        QCOMPARE(cells.size(), gm::kCells);
        QCOMPARE(int(quint8(cells.at(0))), 4);       // 4 slots a cell: 0 to 3
        QCOMPARE(int(quint8(cells.at(1))), 4);
        QCOMPARE(int(quint8(cells.at(2))), 2);
        QCOMPARE(int(quint8(cells.at(gm::kCells - 1))), 1);
        int sum = 0;
        for (const char c : cells) sum += quint8(c);
        QCOMPARE(sum, 11);
        const QBitArray large(1 << 20, true);       // 1,024 slots a cell, all used
        cells = mapCells(large, large.size());
        for (const char c : cells) QCOMPARE(int(quint8(c)), 255);
        QBitArray usual(65536);                     // the table of the plugin: 64 slots a cell, the count itself
        for (int i = 64; i < 64 + 37; ++i) usual.setBit(i);
        cells = mapCells(usual, usual.size());
        QCOMPARE(int(quint8(cells.at(0))), 0);
        QCOMPARE(int(quint8(cells.at(1))), 37);
        QCOMPARE(mapCells(QBitArray(), 0), QByteArray(gm::kCells, '\0'));
    }

    void limits()
    {
        MapSearches s;
        for (quint32 id = 1; id <= 7; ++id) s.started(id, QStringLiteral("  words\n%1 ").arg(id), id);
        QCOMPARE(s.runs().size(), mx::kMapUserRuns);
        QCOMPARE(s.runs().first().subject, QStringLiteral("words 7"));
        s.answered(1, {QStringLiteral("u"), QStringLiteral("up"), 1, false, false, {}, {}}, 9);      // no longer kept
        for (int i = 0; i < 6000; ++i) {
            const QString user = QString::number(i);
            s.answered(7, {user, QStringLiteral("up"), 1, false, false, QString(500, QLatin1Char('p')), {}}, 9);
            s.addResults(7, user, 2);
        }
        // [maps-3] L6: past MapSteps::kMaxNodes users nobody more is told apart, and the two counts of users stop there
        // together ("at least"); the files of the answers are counted all the same (they are in the list of results)
        const mx::MapRun r = s.runs().first();
        QCOMPARE(r.steps.size(), mx::kMapMaxSteps);
        QCOMPARE(r.answered, mx::MapSteps::kMaxNodes);
        QCOMPARE(r.stepsLeftOut, mx::MapSteps::kMaxNodes - mx::kMapMaxSteps);
        QCOMPARE(r.answered, int(r.steps.size()) + r.stepsLeftOut);     // one meaning: every user who answered is a step or left out
        QCOMPARE(r.results, 12000);
        QVERIFY(gnutOf(r.steps.first()).program.size() <= mx::kMapTextMax);
        QVERIFY(s.runs().last().steps.isEmpty());
        // [maps-3] asked: the ultrapeers, each once, as SearchState::sentTo says; not for a run that went
        s.asked(7, 2);
        s.asked(7, 3);                                                   // a third one came and was sent the search
        s.asked(1, 4);                                                   // no longer kept
        QCOMPARE(s.runs().first().asked, 3);
        QCOMPARE(s.runs().last().asked, 0);
        for (const mx::MapRun &x : s.runs()) QVERIFY(x.id != QLatin1String("1"));
        s.started(7, QStringLiteral("again"), 20);                       // the same id again: a new run, nobody asked yet
        QCOMPARE(s.runs().first().asked, 0);
        // a program's name from outside: no line breaks, no marks that turn the text, no control characters
        const QString hostile = QStringLiteral("Prog") + QChar(0x202E) + QChar(0x1B) + QStringLiteral("[31m\nx") + QString(300, QLatin1Char('z'));
        s.answered(7, {QStringLiteral("h"), QStringLiteral("up"), 1, false, false, hostile, {}}, 21);
        QCOMPARE(gnutOf(s.runs().first().steps.first()).program, mx::mapText(hostile));
        QVERIFY(gnutOf(s.runs().first().steps.first()).program.startsWith(QLatin1String("Prog[31mxzz")));
        // L11 here too: the same user again is no new user, and its files count once each answer
        MapSearches again;
        again.started(1, QStringLiteral("again"), 100);
        for (int i = 0; i < 3; ++i) {
            again.answered(1, {QStringLiteral("same"), QStringLiteral("up-%1").arg(i), 3 - i, false, false, {}, {}}, 200 + i);
            again.addResults(1, QStringLiteral("same"), 1);
        }
        const mx::MapRun one = again.runs().first();
        QCOMPARE(one.answered, 1);
        QCOMPARE(one.steps.size(), 1);
        QCOMPARE(one.steps.first().results, 3);
        QCOMPARE(one.steps.first().answered, qint64(200));               // the first answer
        QCOMPARE(one.steps.first().from, QStringLiteral("up-2"));         // the shortest way
        QCOMPARE(gnutOf(one.steps.first()).hops, 1);
    }

    // [maps-3] the map has states, counters and times, nothing worked out from the clock: two reads with no message in
    // between are the same map (a message on its way is an event: then once more)
    void theMapDoesNotChangeByItself()
    {
        const auto messages = [this] { return sumOf(gm::kCounterIn) + sumOf(gm::kCounterOut); };
        bool compared = false;
        for (int i = 0; i < 3 && !compared; ++i) {
            const qint64 before = messages();
            const mx::NetworkMap first = m_plugin->networkMap();
            QTest::qWait(1100);                                          // past a second: an age in seconds would differ
            const mx::NetworkMap second = m_plugin->networkMap();
            if (messages() != before) continue;
            QCOMPARE(second, first);
            compared = true;
        }
        QVERIFY2(compared, "a message in each of three seconds");
    }

    // [maps-3] the privacy of clearing the history: a search running then is not listed again, not even after its next
    // answer, and it keeps running; a new search after the clearing is listed alone
    void clearedWhileASearchRuns()
    {
        // (both ultrapeers take searches: messagesByKind told the plugin that the first one takes none)
        m_one.sendTo(m_one.peers.first(), Message::make(MsgVendor, buildVendorPayload("BEAR", 4, 1, QByteArray(1, char(5))), 1));
        QTRY_VERIFY_WITH_TIMEOUT(!gnutOf(node(m_one)).noQueries, 5000);
        const QByteArray guid = search(30, QStringLiteral("running words"));
        QCOMPARE(guid.size(), 16);
        UpStub::Peer *one = m_one.peers.first();
        m_one.sendTo(one, hitMessage(guid, 1, guidOf('r'), HostPort{0xCB007130, 6346}, {QStringLiteral("running words a.mp3")}));
        QTRY_COMPARE_WITH_TIMEOUT(m_plugin->networkMap().runs.value(0).steps.size(), 1, 5000);
        m_plugin->forgetMapRuns();
        QVERIFY(m_plugin->networkMap().runs.isEmpty());
        QSignalSpy hits(m_plugin.get(), &mx::NetworkPlugin::searchHits);
        m_one.sendTo(one, hitMessage(guid, 1, guidOf('s'), HostPort{0xCB007131, 6346}, {QStringLiteral("running words b.mp3")}));
        QTRY_VERIFY_WITH_TIMEOUT(!hits.isEmpty(), 5000);                // the search goes on
        QVERIFY(m_plugin->networkMap().runs.isEmpty());
        const QByteArray next = search(31, QStringLiteral("new words"));
        QCOMPARE(next.size(), 16);
        m_one.sendTo(one, hitMessage(guid, 1, guidOf('t'), HostPort{0xCB007132, 6346}, {QStringLiteral("running words c.mp3")}));
        QTRY_VERIFY_WITH_TIMEOUT(hits.size() >= 2, 5000);
        const mx::NetworkMap m = m_plugin->networkMap();
        QCOMPARE(m.runs.size(), 1);
        QCOMPARE(m.runs.first().subject, QStringLiteral("new words"));
        QCOMPARE(m.runs.first().asked, 2);
        QVERIFY(m.runs.first().steps.isEmpty());
        QVERIFY(!allTexts(m).contains(QLatin1String("running")));
        m_plugin->cancelSearch(30);
        m_plugin->cancelSearch(31);
    }

    // [maps-618] review C: a running search is sent again to an ultrapeer that links up in its first minute (gnut_net.cpp,
    // sendSearch to the new one: MapSearches::asked). After the clearing nothing of it comes back: not its count of
    // ultrapeers, not an answer, not its end. Gnutella sends a search at once (no turn to wait for), so the one asked
    // before the clearing never starts a run afterwards.
    void clearedThenSentAgain()
    {
        MapSearches s;
        s.started(40, QStringLiteral("cleared words"), 10);
        s.asked(40, 2);
        s.clear();
        QVERIFY(s.runs().isEmpty());
        s.asked(40, 3);                                                  // sent to a third ultrapeer after the clearing
        s.answered(40, {QStringLiteral("u"), QStringLiteral("up"), 1, false, false, {}, {}}, 11);
        s.addResults(40, QStringLiteral("u"), 2);
        s.ended(40, 12);
        QVERIFY(s.runs().isEmpty());
        s.started(41, QStringLiteral("new words"), 13);                  // a new search: listed alone, with its own count
        s.asked(40, 4);
        s.asked(41, 1);
        QCOMPARE(s.runs().size(), 1);
        QCOMPARE(s.runs().first().subject, QStringLiteral("new words"));
        QCOMPARE(s.runs().first().asked, 1);
        QCOMPARE(s.runs().first().ended, qint64(0));
    }

    void clearedAndStopped()
    {
        m_plugin->forgetMapRuns();
        QVERIFY(m_plugin->networkMap().runs.isEmpty());
        QCOMPARE(gnutOf(node(m_one)).found, 0);
        const qint64 queries = counter(gm::Counter::QueryIn);
        m_plugin->stop();
        QVERIFY(m_plugin->networkMap().nodes.isEmpty());
        QCOMPARE(counter(gm::Counter::QueryIn), queries);      // sums since the start: a closed link takes nothing away
    }

    void cleanupTestCase() { m_plugin.reset(); }
};

QTEST_GUILESS_MAIN(TstGnutellaMap)
#include "tst_gnutella_map.moc"
