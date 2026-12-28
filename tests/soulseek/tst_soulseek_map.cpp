// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of Soulseek (mx/maps/soulseek_map.h): made from users and a server on 127.0.0.1. Who answered and when,
// the place in the search tree, the counter for all three ways a search of somebody comes in, what the connections are
// for, and that reading the map sends nothing.
// [maps-3] The queue boundary exactly (19 short, 20 long); the time between two answers bound by what the test measured,
// not by a guess; the second address in a slot of its own that says when it cannot run; the words of others looked for in
// every key and value; the file connections with the ids of their links.
// [maps-3] Phase B: the typed parts (mx/maps/soulseek_map.h), the counters by key, the searches on MapRunLog: a user is
// one step however often and from wherever it answers (L11), an answer not read is its own number (Run::notRead), every
// time of a run on the wall clock.
// [maps-3] Fix round: a user left out who had files is not one with nothing that fits (MapFits); the map does not change
// with time alone (the server's last search is a time, the view says whether it is recent); the server address of the
// settings is a text from outside; a search running when the history is cleared is not listed again.
#include "soulseek_node.h"
#include "slsk_source.h"
#include "slsk_upload.h"

#include "mx/maps/soulseek_map.h"

#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

using namespace slsktest;
namespace k = mx::keys;
namespace sm = mx::slskmap;

namespace {
void ask(Node &n, const QString &text, quint32 id = 1, bool background = false, int maxResults = 2000)
{
    mx::SearchQuery q;
    q.id = id;
    q.text = text;
    q.background = background;
    q.maxResults = maxResults;
    n.plugin.search(q);
}

struct Says {                                        // what a user answers
    QStringList paths;
    bool slot = false;
    quint32 speed = 0, queue = 0;
};
// a user of another program: connects to our port and brings an answer. `from`: another address of this computer
struct Stranger {
    QTcpSocket sock;
    bool ok = false;
    Stranger(Node &to, const QString &name, quint32 token, const Says &a, const QString &from = QString())
    {
        if (!from.isEmpty() && !sock.bind(QHostAddress(from))) return;
        sock.connectToHost(QHostAddress::LocalHost, to.plugin.port());
        if (!sock.waitForConnected(3000)) return;
        Writer w;
        w.str(name).u32(token).u32(quint32(a.paths.size()));
        for (const QString &p : a.paths) {
            mx::SharedFile f;
            f.path = p;
            f.size = 5000;
            writeFile(w, p.toUtf8(), f);
        }
        w.u8(a.slot ? 1 : 0).u32(a.speed).u32(a.queue).u32(0).u32(0);
        sock.write(frame8(1, Writer().str(name).str(QStringLiteral("P")).u32(0).d) + frame32(peer::SearchResponse, deflateZ(w.d)));
        sock.flush();
        ok = true;
    }
};
const QString kFits = QStringLiteral("Music\\field recordings %1.flac");

// [maps-618] the helpers that hand out a pointer into their argument take a map that lives on, never a temporary one
// (the deleted overloads say so at compile time); hasNode and hasKind answer for a temporary map too
const mx::MapNode *nodeOf(const mx::NetworkMap &m, const QString &user)
{
    for (const mx::MapNode &n : m.nodes) if (n.name == user) return &n;
    return nullptr;
}
const mx::MapNode *nodeOf(mx::NetworkMap &&, const QString &) = delete;
bool hasNode(const mx::NetworkMap &m, const QString &user) { return nodeOf(m, user) != nullptr; }
// the typed parts, read as the view reads them; none: the defaults
sm::Node slskOf(const mx::MapNode &n) { const sm::Node *d = n.detail.get<sm::Node>(); return d ? *d : sm::Node(); }
sm::Step slskOf(const mx::MapStep &s) { const sm::Step *d = s.detail.get<sm::Step>(); return d ? *d : sm::Step(); }
sm::Run slskOf(const mx::MapRun &r) { const sm::Run *d = r.detail.get<sm::Run>(); return d ? *d : sm::Run(); }
sm::Figures figuresOf(const mx::NetworkMap &m) { const sm::Figures *d = m.detail.get<sm::Figures>(); return d ? *d : sm::Figures(); }

const mx::MapNode *ofKind(const mx::NetworkMap &m, sm::Kind kind)
{
    for (const mx::MapNode &n : m.nodes) if (slskOf(n).kind == kind) return &n;
    return nullptr;
}
const mx::MapNode *ofKind(mx::NetworkMap &&, sm::Kind) = delete;
bool hasKind(const mx::NetworkMap &m, sm::Kind kind) { return ofKind(m, kind) != nullptr; }
const mx::MapStep *stepOf(const mx::MapRun &r, const QString &user)
{
    for (const mx::MapStep &s : r.steps) if (s.node == user) return &s;
    return nullptr;
}
const mx::MapStep *stepOf(mx::MapRun &&, const QString &) = delete;
sm::SearchSource source(const mx::NetworkMap &m) { return figuresOf(m).searchSource; }
qint64 counterOf(const Node &n, sm::Counter key)
{
    for (const mx::MapCounter &c : n.plugin.mapCounters()) if (c.key == int(key)) return c.value;
    return -1;
}
QByteArray searchBody(const QString &user, quint32 token, const QString &terms) { return Writer().str(user).u32(token).str(terms).d; }

// every text of a map, the typed parts too, to look for what must not be in it
QString allTexts(const mx::NetworkMap &m)
{
    QStringList l{figuresOf(m).userName};
    for (const mx::MapNode &n : m.nodes) l << n.id << n.name << n.address << slskOf(n).file;
    for (const mx::MapRun &r : m.runs) {
        l << r.id << r.subject;
        for (const mx::MapStep &s : r.steps) l << s.node << s.from;
    }
    return l.join(QLatin1Char('\n'));
}
}

class TestSoulseekMap : public QObject {
    Q_OBJECT
private slots:
    void theServer()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        QVERIFY(a.plugin.hasMap());
        // no account: nothing to show, nothing listens
        a.settings.setValue(k::soulseek::UserName, QString());
        a.plugin.start();
        mx::NetworkMap m = a.plugin.networkMap();
        QVERIFY(m.nodes.isEmpty() && m.runs.isEmpty());
        QVERIFY(figuresOf(m).userName.isEmpty());
        a.plugin.stop();

        a.settings.setValue(k::soulseek::UserName, QStringLiteral("alice"));
        a.addFile(QStringLiteral("Films/one.mkv"), gnuttest::makeTestData(5000, 1));
        a.addFile(QStringLiteral("Films/two.mkv"), gnuttest::makeTestData(5000, 2));
        a.share();
        const qint64 before = QDateTime::currentMSecsSinceEpoch();
        QVERIFY(a.up());
        QTRY_COMPARE(srv.users[QStringLiteral("alice")].files, 2u);
        m = a.plugin.networkMap();
        QCOMPARE(m.nodes.size(), 1);
        QCOMPARE(m.nodes.first().id, a.plugin.servers().first().id);      // one row with the server of the list
        QVERIFY(m.nodes.first().detail.get<sm::Node>());
        QCOMPARE(slskOf(m.nodes.first()).kind, sm::Kind::Server);
        QVERIFY(slskOf(m.nodes.first()).since >= before && slskOf(m.nodes.first()).since <= QDateTime::currentMSecsSinceEpoch());
        QVERIFY(m.detail.get<sm::Figures>());
        QCOMPARE(figuresOf(m).userName, QStringLiteral("alice"));
        QCOMPARE(figuresOf(m).files, 2);
        QCOMPARE(figuresOf(m).folders, 1);
        QCOMPARE(figuresOf(m).level, -1);                                  // no parent
        QVERIFY(!figuresOf(m).reached);                                    // nobody came yet: not known
        QVERIFY(m == a.plugin.networkMap());                              // no ages in it: the same a moment later
        a.plugin.disconnectServer(QString());
        m = a.plugin.networkMap();
        QCOMPARE(m.nodes.size(), 1);
        QCOMPARE(slskOf(m.nodes.first()).since, qint64(0));
        QCOMPARE(source(m), sm::SearchSource::NotAsked);
        QCOMPARE(figuresOf(m).files, -1);
        QCOMPARE(figuresOf(m).folders, -1);
    }

    void whoAnswered()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        QVERIFY(a.up());
        ask(a, QStringLiteral("  Field   recordings"));
        QTRY_COMPARE(srv.searches.size(), 1);
        const quint32 token = srv.lastToken;
        QCOMPARE(a.plugin.networkMap().runs.size(), 1);
        QVERIFY(a.plugin.networkMap().runs.first().steps.isEmpty());

        // [maps-3] the time between bob's answer and carol's is bound by what the test measured: at least the time
        // between seeing bob's and sending carol's, at most the time between sending bob's and seeing carol's
        QElapsedTimer sinceBobSent;
        sinceBobSent.start();
        const Stranger bob(a, QStringLiteral("bob"), token, {{kFits.arg(1), kFits.arg(2), QStringLiteral("Music\\other.flac")}, true, 1 << 20, 0});
        QVERIFY(bob.ok);
        QTRY_COMPARE(a.plugin.networkMap().runs.first().steps.size(), 1);
        QElapsedTimer sinceBobSeen;
        sinceBobSeen.start();
        QTest::qWait(700);
        const qint64 atLeast = sinceBobSeen.elapsed();
        const Stranger carol(a, QStringLiteral("carol"), token, {{kFits.arg(1)}, false, 0, 19});
        const quint16 carolPort = carol.sock.localPort();                 // (its connection is made to go below)
        QTRY_VERIFY([&] { const mx::NetworkMap now = a.plugin.networkMap(); return stepOf(now.runs.first(), QStringLiteral("carol")) != nullptr; }());
        const qint64 atMost = sinceBobSent.elapsed();
        // (read now: five connections from one address are kept, the next ones make the oldest idle ones go)
        const mx::NetworkMap withCarol = a.plugin.networkMap();
        const Stranger dave(a, QStringLiteral("dave"), token, {{kFits.arg(1)}, false, 5000, 4000000000u});
        const Stranger gwen(a, QStringLiteral("gwen"), token, {{kFits.arg(1)}, false, 5000, quint32(sm::kLongQueue)});   // the boundary
        const Stranger erin(a, QStringLiteral("erin"), token, {{QStringLiteral("Music\\nothing like it.flac")}, true, 5000, 0});
        QTRY_COMPARE(a.plugin.networkMap().runs.first().answered, 5);
        // the same user again: the engine takes one answer from a user and address
        const Stranger again(a, QStringLiteral("bob"), token, {{kFits.arg(3)}, true, 9, 9});
        // an answer to no search of ours
        const Stranger wrong(a, QStringLiteral("frank"), token + 1, {{kFits.arg(1)}, true, 9, 9});
        QTest::qWait(400);

        mx::NetworkMap m = a.plugin.networkMap();
        mx::MapRun r = m.runs.first();
        QCOMPARE(r.subject, QStringLiteral("Field recordings"));
        QCOMPARE(r.answered, 5);
        QCOMPARE(r.asked, 0);                                              // the users are not asked
        QCOMPARE(r.results, 5);
        QCOMPARE(r.steps.size(), 5);                                       // erin too, a step without results
        QCOMPARE(r.stepsLeftOut, 0);
        QVERIFY(r.detail.get<sm::Run>());
        QCOMPARE(slskOf(r).nothingFits, 1);
        QCOMPARE(slskOf(r).notRead, 0);
        QCOMPARE(stepOf(r, QStringLiteral("erin"))->results, 0);
        const mx::MapStep *b = stepOf(r, QStringLiteral("bob")), *c = stepOf(r, QStringLiteral("carol")), *d = stepOf(r, QStringLiteral("dave"));
        QVERIFY(b && c && d);
        QCOMPARE(b->results, 2);
        QCOMPARE(slskOf(*b).queue, sm::Queue::FreeSlot);
        QCOMPARE(slskOf(*b).bytesPerSecond, qint64(1 << 20));
        QCOMPARE(slskOf(*c).queue, sm::Queue::Short);
        QCOMPARE(slskOf(*c).bytesPerSecond, qint64(0));
        QCOMPARE(slskOf(*c).waiting, 19);                                   // 19 waiting: a short queue
        QCOMPARE(slskOf(*stepOf(r, QStringLiteral("gwen"))).queue, sm::Queue::Long);   // 20: a long one
        QCOMPARE(slskOf(*d).queue, sm::Queue::Long);
        QCOMPARE(slskOf(*d).waiting, 1000000);                              // a wild claim has an end
        QVERIFY(b->answered >= r.started);
        QCOMPARE(b->heardOf, b->answered);
        QVERIFY(qAbs(b->answered - QDateTime::currentMSecsSinceEpoch()) < 60000);   // one clock: the wall clock
        // (the plugin's times are whole ms of the wall clock, the test's of its own: two ms either way)
        QVERIFY2(c->answered - b->answered >= atLeast - 2 && c->answered - b->answered <= atMost + 2,
                 qPrintable(QStringLiteral("%1 ms, measured %2 to %3").arg(QString::number(c->answered - b->answered), QString::number(atLeast), QString::number(atMost))));
        // the connections: what they brought last, under a name nobody checked
        const mx::MapNode *n = nodeOf(withCarol, QStringLiteral("carol"));
        QVERIFY(n);
        QCOMPARE(slskOf(*n).kind, sm::Kind::Connection);
        QCOMPARE(slskOf(*n).purpose, sm::Purpose::AnsweredYou);
        QVERIFY(slskOf(*n).inbound && slskOf(*n).since > 0);
        QVERIFY(slskOf(*n).claimed);
        QVERIFY(!slskOf(*n).throughServer);
        QCOMPARE(slskOf(*n).level, -1);
        QCOMPARE(n->address, QStringLiteral("127.0.0.1:%1").arg(carolPort));
        QVERIFY(figuresOf(m).reached);
        QTRY_VERIFY_WITH_TIMEOUT(a.plugin.networkMap().runs.first().ended > 0, 8000);
        QVERIFY(a.plugin.networkMap().runs.first().ended - r.started >= a.plugin.timing.searchMs);
    }

    // [maps-3] the same name from another address: one dot. Needs two more addresses of this computer (127.0.0.2 does not
    // bind on a stock macOS): skipped, and said, where there are none
    void theSameNameFromAnotherAddress()
    {
        {
            QTcpSocket probe;
            if (!probe.bind(QHostAddress(QStringLiteral("127.0.0.2")))) QSKIP("127.0.0.2 is not an address of this computer");
            QTcpSocket third;
            if (!third.bind(QHostAddress(QStringLiteral("127.0.0.3")))) QSKIP("127.0.0.3 is not an address of this computer");
        }
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        QVERIFY(a.up());
        ask(a, QStringLiteral("field recordings"));
        QTRY_COMPARE(srv.searches.size(), 1);
        const quint32 token = srv.lastToken;
        const Stranger bob(a, QStringLiteral("bob"), token, {{kFits.arg(1), kFits.arg(2)}, true, 1 << 20, 0});
        QVERIFY(bob.ok);
        QTRY_COMPARE(a.plugin.networkMap().runs.first().results, 2);
        const Stranger moved(a, QStringLiteral("bob"), token, {{kFits.arg(4), kFits.arg(5)}, false, 7, 30}, QStringLiteral("127.0.0.2"));
        QVERIFY(moved.ok);
        QTRY_COMPARE(a.plugin.networkMap().runs.first().results, 4);
        mx::MapRun r = a.plugin.networkMap().runs.first();
        QCOMPARE(r.steps.size(), 1);
        QCOMPARE(r.answered, 1);
        QCOMPARE(stepOf(r, QStringLiteral("bob"))->results, 4);
        QCOMPARE(slskOf(*stepOf(r, QStringLiteral("bob"))).queue, sm::Queue::FreeSlot);   // the first answer's
        // [maps-3] L11: erin twice with nothing that fits, then with a file: one user, and no longer one with nothing
        // (was: answered 3, nothing fits 2)
        const Stranger erin(a, QStringLiteral("erin"), token, {{QStringLiteral("Music\\nothing like it.flac")}, true, 5000, 0});
        QTRY_COMPARE(a.plugin.networkMap().runs.first().answered, 2);
        const Stranger erinMoved(a, QStringLiteral("erin"), token, {{QStringLiteral("Music\\nothing either.flac")}, true, 5000, 0}, QStringLiteral("127.0.0.2"));
        QVERIFY(erinMoved.ok);
        QTest::qWait(400);
        r = a.plugin.networkMap().runs.first();
        QCOMPARE(r.answered, 2);
        QCOMPARE(slskOf(r).nothingFits, 1);
        const Stranger erinFits(a, QStringLiteral("erin"), token, {{kFits.arg(6)}, true, 5000, 0}, QStringLiteral("127.0.0.3"));
        QVERIFY(erinFits.ok);
        QTRY_COMPARE(a.plugin.networkMap().runs.first().results, 5);
        r = a.plugin.networkMap().runs.first();
        QCOMPARE(r.answered, 2);
        QCOMPARE(r.steps.size(), 2);
        QCOMPARE(slskOf(r).nothingFits, 0);
        QCOMPARE(stepOf(r, QStringLiteral("erin"))->results, 1);
    }

    void aFullListIsSaid()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        QVERIFY(a.up());
        ask(a, QStringLiteral("field recordings"), 1, false, 1);           // the engine takes twice as many
        QTRY_COMPARE(srv.searches.size(), 1);
        const Stranger bob(a, QStringLiteral("bob"), srv.lastToken, {{kFits.arg(1), kFits.arg(2)}, true, 1, 0});
        QTRY_COMPARE(a.plugin.networkMap().runs.first().steps.size(), 1);
        const Stranger carol(a, QStringLiteral("carol"), srv.lastToken, {{kFits.arg(1)}, true, 1, 0});
        // [maps-3] an answer not read at all is its own number, no user left out (was: in stepsLeftOut)
        QTRY_COMPARE(slskOf(a.plugin.networkMap().runs.first()).notRead, 1);
        QCOMPARE(a.plugin.networkMap().runs.first().stepsLeftOut, 0);
        QCOMPARE(a.plugin.networkMap().runs.first().answered, 1);
        QCOMPARE(a.plugin.networkMap().runs.first().steps.size(), 1);
    }

    void theLastSearches()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        QVERIFY(a.up());
        for (quint32 i = 1; i <= 7; ++i) ask(a, QStringLiteral("ubuntu %1").arg(i), i);
        QTRY_COMPARE(srv.searches.size(), 7);
        const quint32 seventh = srv.lastToken;
        ask(a, QStringLiteral("debian netinst"), 20, true);                // the program's own: not the user's
        QTRY_COMPARE(srv.wishes.size(), 1);
        mx::NetworkMap m = a.plugin.networkMap();
        QCOMPARE(m.runs.size(), mx::kMapUserRuns);
        QCOMPARE(m.runs.first().subject, QStringLiteral("ubuntu 7"));
        QCOMPARE(m.runs.last().subject, QStringLiteral("ubuntu 3"));
        a.plugin.cancelSearch(6);                                          // the tab was closed: what came stays
        m = a.plugin.networkMap();
        QCOMPARE(m.runs.size(), mx::kMapUserRuns);
        QVERIFY(m.runs.first().ended == 0 && m.runs.at(1).ended > 0);
        a.plugin.forgetMapRuns();                                          // the search history was cleared
        QVERIFY(a.plugin.networkMap().runs.isEmpty());
        QSignalSpy hits(&a.plugin, &mx::NetworkPlugin::searchHits);        // the search itself goes on
        const Stranger late(a, QStringLiteral("bob"), seventh, {{QStringLiteral("x\\ubuntu 7.iso")}, true, 1, 0});
        QTRY_COMPARE(hits.size(), 1);
        QVERIFY(a.plugin.networkMap().runs.isEmpty());
        // [maps-3] a search after the clearing is the only one: nothing of the forgotten ones comes back (was: the
        // forgotten runs were still written through a shared pointer)
        ask(a, QStringLiteral("debian live"), 30);
        QTRY_COMPARE(srv.searches.size(), 8);
        const Stranger later(a, QStringLiteral("carol"), seventh, {{QStringLiteral("x\\ubuntu 7 server.iso")}, true, 1, 0});
        QTRY_COMPARE(hits.size(), 2);
        m = a.plugin.networkMap();
        QCOMPARE(m.runs.size(), 1);
        QCOMPARE(m.runs.first().subject, QStringLiteral("debian live"));
        QVERIFY(m.runs.first().steps.isEmpty());
    }

    // the three ways a search of somebody comes in: from the parent, wrapped by the server, from the server directly
    void theSearchTree()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node b(QStringLiteral("bob"), srv);
        b.addFile(QStringLiteral("iso/ubuntu desktop.iso"), gnuttest::makeTestData(5000, 1));
        QVERIFY(b.up());
        QCOMPARE(source(b.plugin.networkMap()), sm::SearchSource::NotAsked);   // nothing shared
        b.share();
        QTRY_COMPARE(srv.users[QStringLiteral("bob")].noParent, 1);
        QCOMPARE(source(b.plugin.networkMap()), sm::SearchSource::Nobody);
        QCOMPARE(figuresOf(b.plugin.networkMap()).level, -1);
        QCOMPARE(counterOf(b, sm::Counter::Passed), 0);
        QCOMPARE(b.plugin.mapCounters().size(), 2);
        for (const mx::MapCounter &c : b.plugin.mapCounters()) QVERIFY(c.key != 0 && !c.level);

        const QString words = QStringLiteral("very private words");
        srv.send(QStringLiteral("bob"), srv::FileSearch, searchBody(QStringLiteral("erin"), 5, words));
        const qint64 sent = QDateTime::currentMSecsSinceEpoch();
        QTRY_COMPARE(counterOf(b, sm::Counter::Passed), 1);
        // [maps-3] the map has the time of the server's search, the view says whether it is recent (no state by the clock)
        QCOMPARE(source(b.plugin.networkMap()), sm::SearchSource::Nobody);
        const sm::Figures fromServer = figuresOf(b.plugin.networkMap());
        QVERIFY(fromServer.serverSearchAt >= sent && fromServer.serverSearchAt <= QDateTime::currentMSecsSinceEpoch());
        QVERIFY(sm::fromServer(fromServer, fromServer.serverSearchAt + sm::kFromServerMs - 1));
        QVERIFY(!sm::fromServer(fromServer, fromServer.serverSearchAt + sm::kFromServerMs));
        srv.send(QStringLiteral("bob"), srv::EmbeddedMessage, Writer().u8(dist::Search).u32(49).d + searchBody(QStringLiteral("erin"), 6, words));
        QTRY_COMPARE(counterOf(b, sm::Counter::Passed), 2);
        srv.send(QStringLiteral("bob"), srv::FileSearch, searchBody(QStringLiteral("bob"), 7, words));   // our own one, back
        srv.send(QStringLiteral("bob"), srv::FileSearch, searchBody(QStringLiteral("erin"), 8, QStringLiteral("ubuntu desktop")));
        QTRY_COMPARE(counterOf(b, sm::Counter::Matched), 1);
        QCOMPARE(counterOf(b, sm::Counter::Passed), 3);

        QTcpServer port;
        QVERIFY(port.listen(QHostAddress::LocalHost, 0));
        srv.send(QStringLiteral("bob"), srv::PossibleParents, Writer().u32(1).str(QStringLiteral("carol")).u32(0x7f000001).u32(port.serverPort()).d);
        QVERIFY(QTest::qWaitFor([&] { return port.hasPendingConnections(); }, 5000));
        const std::unique_ptr<QTcpSocket> s(port.nextPendingConnection());
        s->write(frame8(dist::BranchLevel, Writer().u32(4).d) + frame8(dist::BranchRoot, Writer().str(QStringLiteral("quietriver")).d));
        QTRY_VERIFY(hasNode(b.plugin.networkMap(), QStringLiteral("carol")));
        QTRY_COMPARE([&] {
            const mx::NetworkMap now = b.plugin.networkMap();
            const mx::MapNode *carol = nodeOf(now, QStringLiteral("carol"));
            return carol ? slskOf(*carol).level : -2;
        }(), 4);
        mx::NetworkMap m = b.plugin.networkMap();
        const mx::MapNode *c = nodeOf(m, QStringLiteral("carol"));
        const QString id = c->id;
        QCOMPARE(slskOf(*c).purpose, sm::Purpose::Candidate);
        QVERIFY(!ofKind(m, sm::Kind::Parent) && !ofKind(m, sm::Kind::BranchTop));

        // [maps-618] review C: the searches the parent passes on are not the server's: its time stays (the clock is past
        // it first, so a time set by them would differ)
        const qint64 serverAt = figuresOf(b.plugin.networkMap()).serverSearchAt;
        QVERIFY(serverAt > 0);
        QTRY_VERIFY(QDateTime::currentMSecsSinceEpoch() > serverAt);
        const QByteArray one = frame8(dist::Search, Writer().u32(49).d + searchBody(QStringLiteral("erin"), 9, words));
        s->write(one + one);
        QTRY_COMPARE(counterOf(b, sm::Counter::Passed), 5);
        m = b.plugin.networkMap();
        QCOMPARE(source(m), sm::SearchSource::FromParent);
        QCOMPARE(figuresOf(m).serverSearchAt, serverAt);
        c = ofKind(m, sm::Kind::Parent);
        QVERIFY(c);
        QCOMPARE(c->id, id);                                               // the same connection, the same row
        QCOMPARE(c->name, QStringLiteral("carol"));
        QCOMPARE(slskOf(*c).purpose, sm::Purpose::Searches);
        QCOMPARE(slskOf(*c).level, 4);
        QCOMPARE(figuresOf(m).level, 5);
        QVERIFY(ofKind(m, sm::Kind::BranchTop));
        QCOMPARE(ofKind(m, sm::Kind::BranchTop)->name, QStringLiteral("quietriver"));
        QVERIFY(ofKind(m, sm::Kind::BranchTop)->address.isEmpty());

        // the parent moves; at the top of its branch it is the top itself
        s->write(frame8(dist::BranchLevel, Writer().u32(0).d) + frame8(dist::BranchRoot, Writer().str(QStringLiteral("carol")).d));
        QTRY_COMPARE(figuresOf(b.plugin.networkMap()).level, 1);
        QTRY_VERIFY(!hasKind(b.plugin.networkMap(), sm::Kind::BranchTop));
        // the words of others are nowhere: no key, no value [maps-3]
        const QString all = allTexts(m);
        QVERIFY(all.contains(QLatin1String("quietriver")));                 // (the scan sees the values)
        QVERIFY(!all.contains(QLatin1String("private")) && !all.contains(QLatin1String("erin")));
        QVERIFY(m.runs.isEmpty());

        s->disconnectFromHost();
        QTRY_VERIFY(!hasKind(b.plugin.networkMap(), sm::Kind::Parent));
        QCOMPARE(figuresOf(b.plugin.networkMap()).level, -1);
        QVERIFY(source(b.plugin.networkMap()) != sm::SearchSource::FromParent);
    }

    // [maps-3] two reads with nothing in between are the same map, also while the server sends the searches of others
    // (was: FromServer turned into Nobody a minute later by the clock of the writer)
    void theMapDoesNotChangeByItself()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node b(QStringLiteral("bob"), srv);
        b.addFile(QStringLiteral("iso/ubuntu desktop.iso"), gnuttest::makeTestData(5000, 1));
        b.share();
        QVERIFY(b.up());
        QTRY_COMPARE(srv.users[QStringLiteral("bob")].noParent, 1);
        srv.send(QStringLiteral("bob"), srv::FileSearch, searchBody(QStringLiteral("erin"), 5, QStringLiteral("anything")));
        QTRY_COMPARE(counterOf(b, sm::Counter::Passed), 1);
        QTest::qWait(300);                                                 // (what the login still has to say)
        const mx::NetworkMap first = b.plugin.networkMap();
        QVERIFY(figuresOf(first).serverSearchAt > 0);
        QTest::qWait(1100);                                                // past a second: an age in seconds would differ
        QCOMPARE(b.plugin.networkMap(), first);
    }

    // [maps-3] the server address of the settings is only trimmed there: in the map it is a text from outside like any other
    void aHostileServerAddress()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        // not a port: the login is refused before any connection, the address is still the server's row
        const QString hostile = QStringLiteral("server") + QChar(0x202E) + QStringLiteral(".example.invalid") + QChar(0x1B) + QStringLiteral("[31m\nline two")
                              + QChar(QChar::LineSeparator) + QString(300, QLatin1Char('a')) + QStringLiteral(":port");
        a.settings.setValue(k::soulseek::Server, hostile);
        a.confirm();                                                       // (the account was confirmed with this server)
        a.plugin.start();
        QTRY_VERIFY(!a.plugin.networkMap().nodes.isEmpty());
        const mx::MapNode n = a.plugin.networkMap().nodes.first();
        QCOMPARE(slskOf(n).kind, sm::Kind::Server);
        for (const QString &t : {n.id, n.address}) {
            QVERIFY2(t.size() <= mx::kMapTextMax, qPrintable(QString::number(t.size())));
            QVERIFY(t.startsWith(QLatin1String("server.example.invalid[31m")));
            for (const QChar c : t) QVERIFY2(c.unicode() >= 0x20 && c.unicode() != 0x202E && c != QChar(QChar::LineSeparator), qPrintable(QString::number(c.unicode(), 16)));
        }
        QCOMPARE(n.id, mx::mapText(hostile));
        a.plugin.stop();
    }

    // [maps-3] nothingFits is of users and not of steps: past kMapMaxSteps users have no step, and one of them who had a
    // file before is no user with nothing that fits when its next answer has none (was: counted)
    void nothingFitsPastTheSteps()
    {
        mx::MapSteps steps;
        mx::slsk::MapFits fits;
        const auto answer = [&](const QString &user, int files) {
            steps.answer(user, 1);
            fits.answered(steps, user, files);
        };
        for (int i = 0; i < mx::kMapMaxSteps; ++i) answer(QStringLiteral("u%1").arg(i), 1);
        const QString late = QStringLiteral("u%1").arg(mx::kMapMaxSteps);   // the 501st
        answer(late, 2);
        QVERIFY(!steps.step(late) && steps.knows(late));                       // left out, still told apart
        answer(late, 0);                                                       // its second answer: nothing that fits
        QCOMPARE(fits.nothingFits(), 0);
        answer(QStringLiteral("nothing"), 0);                                  // the 502nd: nothing, then a file
        QCOMPARE(fits.nothingFits(), 1);
        answer(QStringLiteral("nothing"), 0);
        QCOMPARE(fits.nothingFits(), 1);
        answer(QStringLiteral("nothing"), 3);
        QCOMPARE(fits.nothingFits(), 0);
        answer(QStringLiteral("u0"), 0);                                       // a step with files: the same rule
        QCOMPARE(fits.nothingFits(), 0);
        // past MapSteps::kMaxNodes nobody is told apart: not counted at all
        for (int i = int(steps.answered()); i < mx::MapSteps::kMaxNodes; ++i) answer(QStringLiteral("v%1").arg(i), 1);
        answer(QStringLiteral("unknown"), 0);
        QVERIFY(!steps.knows(QStringLiteral("unknown")));
        QCOMPARE(fits.nothingFits(), 0);
        fits.clear();
        answer(late, 0);                                                       // forgotten: a new start
        QCOMPARE(fits.nothingFits(), 1);
    }

    // bob cannot reach alice's port: she connects to him because he asked through the server
    void aConnectionTheServerArranged()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        srv.unreachable << QStringLiteral("alice");
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        b.addFile(QStringLiteral("Music/field recordings.flac"), gnuttest::makeTestData(5000, 1));
        b.share();
        QVERIFY(a.up() && b.up());
        QTRY_COMPARE(srv.users[QStringLiteral("bob")].files, 1u);
        ask(a, QStringLiteral("field recordings"));
        QTRY_VERIFY_WITH_TIMEOUT(!a.plugin.networkMap().runs.isEmpty() && a.plugin.networkMap().runs.first().steps.size() == 1, 8000);
        const mx::NetworkMap ma = a.plugin.networkMap(), mb = b.plugin.networkMap();
        const mx::MapNode *atAlice = nodeOf(ma, QStringLiteral("bob")), *atBob = nodeOf(mb, QStringLiteral("alice"));
        QVERIFY(atAlice && atBob);
        QVERIFY(!slskOf(*atAlice).inbound && slskOf(*atAlice).throughServer);
        QCOMPARE(slskOf(*atAlice).purpose, sm::Purpose::AnsweredYou);
        QVERIFY(slskOf(*atBob).inbound && slskOf(*atBob).throughServer);
        QCOMPARE(slskOf(*atBob).purpose, sm::Purpose::YourAnswer);
    }

    void obfuscatedAndFiles()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        srv.onlyObfuscatedPorts = false;
        Node a(QStringLiteral("alice"), srv), b(QStringLiteral("bob"), srv);
        for (Node *n : {&a, &b}) n->settings.setValue(k::soulseek::Obfuscation, true);
        const QByteArray data = gnuttest::makeTestData(3000000, 7);
        b.addFile(QStringLiteral("Music/field recordings.flac"), data);
        b.limiter.upBps = 1000000;                                         // some seconds
        b.share();
        QVERIFY(a.up() && b.up());
        QTRY_COMPARE(srv.users[QStringLiteral("bob")].files, 1u);
        mx::SearchSource src;
        src.net = src.user.net = mx::Net::Soulseek;
        src.user.id = src.user.name = QStringLiteral("bob");
        src.extra.insert(QStringLiteral("path"), QStringLiteral("OctoMX\\Music\\field recordings.flac"));
        gnuttest::MemDownloader d(data.size());
        const std::unique_ptr<mx::RangeSource> from(a.plugin.openSource(QStringLiteral("d1"), {}, data.size(), src));
        d.addSource(from.get());
        const auto fileOf = [](const mx::NetworkMap &m, sm::Purpose purpose) -> const mx::MapNode * {
            for (const mx::MapNode &n : m.nodes) if (slskOf(n).purpose == purpose && slskOf(n).kind == sm::Kind::Connection) return &n;
            return nullptr;
        };
        QTRY_VERIFY_WITH_TIMEOUT(d.received() > 100000, 15000);
        const mx::NetworkMap ma = a.plugin.networkMap(), mb = b.plugin.networkMap();
        const mx::MapNode *in = fileOf(ma, sm::Purpose::FileIn), *out = fileOf(mb, sm::Purpose::FileOut);
        QVERIFY(in && out);
        QCOMPARE(in->name, QStringLiteral("bob"));
        QCOMPARE(out->name, QStringLiteral("alice"));
        for (const mx::MapNode *n : {in, out}) {
            QCOMPARE(slskOf(*n).file, QStringLiteral("field recordings.flac"));
            // [maps-3] M2: the id of the link it came from (PeerLink::LinkNote), not an empty one
            QVERIFY2(n->id.startsWith(QLatin1String("link-")), qPrintable(n->id));
            QVERIFY(!n->address.isEmpty());
            QVERIFY(slskOf(*n).since > 0);
            QVERIFY(!slskOf(*n).obfuscated);                               // files go plain
        }
        QCOMPARE(slskOf(*in).inbound, !slskOf(*out).inbound);
        for (const mx::NetworkMap *m : {&ma, &mb}) {                       // an id once in a map
            QSet<QString> ids;
            for (const mx::MapNode &n : m->nodes) ids.insert(n.id);
            QCOMPARE(int(ids.size()), int(m->nodes.size()));
        }
        const mx::MapNode *talk = fileOf(ma, sm::Purpose::AboutFiles);
        QVERIFY(talk);
        QVERIFY(slskOf(*talk).obfuscated);
        QVERIFY(talk->id != in->id);
        QVERIFY(QTest::qWaitFor([&] { return d.done(); }, 20000));
        from->close();
        QVERIFY(!fileOf(a.plugin.networkMap(), sm::Purpose::FileIn));
    }

    // with a server, a parent, a user with an answer and a search running: many reads, and no byte leaves
    void readingSendsNothing()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        a.addFile(QStringLiteral("iso/ubuntu desktop.iso"), gnuttest::makeTestData(5000, 1));
        a.share();
        QVERIFY(a.up());
        QTRY_COMPARE(srv.users[QStringLiteral("alice")].noParent, 1);
        QTcpServer port;
        QVERIFY(port.listen(QHostAddress::LocalHost, 0));
        srv.send(QStringLiteral("alice"), srv::PossibleParents, Writer().u32(1).str(QStringLiteral("carol")).u32(0x7f000001).u32(port.serverPort()).d);
        QVERIFY(QTest::qWaitFor([&] { return port.hasPendingConnections(); }, 5000));
        const std::unique_ptr<QTcpSocket> s(port.nextPendingConnection());
        s->write(frame8(dist::BranchLevel, Writer().u32(0).d) + frame8(dist::Search, Writer().u32(49).d + searchBody(QStringLiteral("erin"), 9, QStringLiteral("nothing"))));
        QTRY_VERIFY(hasKind(a.plugin.networkMap(), sm::Kind::Parent));
        ask(a, QStringLiteral("field recordings"));
        QTRY_COMPARE(srv.searches.size(), 1);
        const Stranger bob(a, QStringLiteral("bob"), srv.lastToken, {{kFits.arg(1)}, true, 1 << 20, 0});
        QTRY_VERIFY(hasNode(a.plugin.networkMap(), QStringLiteral("bob")));
        QTest::qWait(1500);                                                // (what the login and the parent still have to say)
        QTRY_VERIFY(s->bytesAvailable() > 0);
        s->readAll();
        const int seen = int(srv.seen.size()), links = a.plugin.linkCount();
        const qint64 up = a.limiter.total(mx::RateLimiter::Up);
        QElapsedTimer t;
        t.start();
        a.plugin.setMapWatched(true);
        for (int i = 0; i < 1000; ++i) {
            QVERIFY(!a.plugin.networkMap().nodes.isEmpty());
            QVERIFY(!a.plugin.mapCounters().isEmpty());
        }
        const qint64 ms = t.elapsed();
        qInfo("1000 reads in %lld ms", ms);
        QTest::qWait(600);
        a.plugin.setMapWatched(false);
        QCOMPARE(int(srv.seen.size()), seen);
        QCOMPARE(a.plugin.linkCount(), links);
        QCOMPARE(a.limiter.total(mx::RateLimiter::Up), up);
        QCOMPARE(s->bytesAvailable(), 0);
        QVERIFY(!port.hasPendingConnections());
        QVERIFY2(ms < 5000, qPrintable(QStringLiteral("1000 reads took %1 ms").arg(ms)));   // only a hang: the line above has the time
    }

    // [maps-review] C: rule 3. The name of a user who answers is a text from outside: in the step and in its connection
    // it is bounded and has no control or direction character
    void aHostileNameAnswers()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        QVERIFY(a.up());
        ask(a, QStringLiteral("field recordings"));
        QTRY_COMPARE(srv.searches.size(), 1);
        const QString hostile = QStringLiteral("ev") + QChar(0x202E) + QChar(0x1B) + QStringLiteral("[31m\nil") + QChar(0x2066)
                              + QString(230, QLatin1Char('x'));
        const Stranger evil(a, hostile, srv.lastToken, {{kFits.arg(1)}, true, 1, 0});
        QVERIFY(evil.ok);
        QTRY_VERIFY_WITH_TIMEOUT(!a.plugin.networkMap().runs.isEmpty() && a.plugin.networkMap().runs.first().steps.size() == 1, 8000);
        const mx::NetworkMap m = a.plugin.networkMap();
        QStringList texts{m.runs.first().steps.first().node};
        for (const mx::MapNode &n : m.nodes) texts << n.name;
        for (const QString &t : std::as_const(texts)) {
            QVERIFY2(t.size() <= mx::kMapTextMax, qPrintable(QString::number(t.size())));
            QCOMPARE(t, mx::mapText(t));
        }
        QCOMPARE(m.runs.first().steps.first().node, mx::mapText(hostile));
    }

    // [maps-review] C: rule 5. A search of the user that waits for its turn (SearchPace) when the history is cleared
    // must not appear in the map with its words when it is sent afterwards
    void forgetWhileASearchWaitsForItsTurn()
    {
        FakeServer srv;
        QVERIFY(srv.start());
        Node a(QStringLiteral("alice"), srv);
        QVERIFY(a.up());
        a.plugin.pace.burst = 1;
        a.plugin.pace.everyMs = 1500;
        ask(a, QStringLiteral("first words"), 1);
        ask(a, QStringLiteral("secret waiting words"), 2);              // waits for its turn
        QTRY_COMPARE(srv.searches.size(), 1);
        a.plugin.forgetMapRuns();                                          // the search history was cleared
        QVERIFY(a.plugin.networkMap().runs.isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(srv.searches.size(), 2, 10000);         // its turn came
        for (const mx::MapRun &r : a.plugin.networkMap().runs)
            QVERIFY2(!r.subject.contains(QLatin1String("secret")), qPrintable(r.subject));
        // [maps-618] it runs: its answer reaches the Search page and not the map
        QSignalSpy hits(&a.plugin, &mx::NetworkPlugin::searchHits);
        const Stranger bob(a, QStringLiteral("bob"), srv.lastToken, {{QStringLiteral("x\\secret waiting words.flac")}, true, 1, 0});
        QVERIFY(bob.ok);
        QTRY_COMPARE(hits.size(), 1);
        QVERIFY(a.plugin.networkMap().runs.isEmpty());
        // a wish of a download after the clearing is not the user's either (sent at once, without a turn)
        ask(a, QStringLiteral("secret wish words"), 3, true);
        QTRY_COMPARE(srv.wishes.size(), 1);
        QVERIFY(a.plugin.networkMap().runs.isEmpty());
        // the same words asked again after the clearing: a new search of the user, shown when its turn comes
        ask(a, QStringLiteral("secret waiting words"), 4);
        QTRY_COMPARE_WITH_TIMEOUT(srv.searches.size(), 3, 10000);
        const mx::NetworkMap m = a.plugin.networkMap();
        QCOMPARE(m.runs.size(), 1);
        QCOMPARE(m.runs.first().subject, QStringLiteral("secret waiting words"));
        QVERIFY(m.runs.first().steps.isEmpty());                        // bob answered the forgotten one
        QVERIFY(!allTexts(m).contains(QLatin1String("wish")));
    }

    // [maps-618] review C: a time of the server's search in the future (the wall clock was set back) is not "now"; a
    // little ahead still is (the writer and the view read the clock at different moments)
    void aClockSetBack()
    {
        sm::Figures f;
        f.searchSource = sm::SearchSource::Nobody;
        f.serverSearchAt = 1000000;
        QVERIFY(sm::fromServer(f, f.serverSearchAt));
        QVERIFY(sm::fromServer(f, f.serverSearchAt - sm::kFromServerSlackMs + 1));
        QVERIFY(!sm::fromServer(f, f.serverSearchAt - sm::kFromServerSlackMs));
        QVERIFY(!sm::fromServer(f, f.serverSearchAt - 3600000));        // an hour back
        QVERIFY(sm::fromServer(f, f.serverSearchAt + sm::kFromServerMs - 1));
        QVERIFY(!sm::fromServer(f, f.serverSearchAt + sm::kFromServerMs));
        f.searchSource = sm::SearchSource::FromParent;
        QVERIFY(!sm::fromServer(f, f.serverSearchAt));
        f.searchSource = sm::SearchSource::Nobody;
        f.serverSearchAt = 0;                                              // none since the start
        QVERIFY(!sm::fromServer(f, 0));
    }
};

QTEST_GUILESS_MAIN(TestSoulseekMap)
#include "tst_soulseek_map.moc"
