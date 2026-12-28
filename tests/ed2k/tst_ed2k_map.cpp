// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of eD2k (docs/designs/network-maps/ed2k.md) from fake servers on loopback: which server brought what
// for a search, a silent server, a search that is full, the user's files on the server, wild claims, and that reading
// the map sends nothing.
// [maps-3] Every figure of the files exactly (per packet, the pace, callbacks, too large for eD2k counted once), and the
// server we are logged in to keeps its place when the list is longer than a map holds.
#include "ed2k_core.h"
#include "ed2k_io.h"
#include "ed2k_map.h"
#include "ed2k_opcodes.h"
#include "ed2k_plugin_impl.h"
#include "ed2k_server.h"
#include "ed2k_servermet.h"
#include "ed2k_tags.h"
#include "mx/maps/ed2k_map.h"
#include "test_support.h"

#include <QtCore/QDir>
#include <QtCore/QTemporaryDir>
#include <QtNetwork/QNetworkDatagram>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtNetwork/QUdpSocket>
#include <QtTest/QtTest>

#include <memory>

using namespace mx::ed2k;
using namespace mx::ed2kmap;

namespace {

QByteArray packet(quint8 opcode, const QByteArray &payload)
{
    Writer w;
    w.u8(PROT_EDONKEY).u32(quint32(payload.size() + 1)).u8(opcode);
    return w.data() + payload;
}

// the file number i as a search result
void entry(Writer *w, int i)
{
    QByteArray h(16, '\x11');
    h[0] = char(i);
    w->hash16(h).u32(0xC0000204).u16(4662);   // 192.0.2.4
    writeTagList(*w, {Tag::makeStr(FT_FILENAME, QStringLiteral("open movie %1.avi").arg(i)), Tag::makeInt(FT_FILESIZE, 1000 + quint64(i))}, false);
}

// A server: TCP (login, search, one page more) when listenTcp() was called, UDP (status, search) on its port + 4
class FakeServer : public QObject {
public:
    quint32 clientId = 5;           // LowID
    quint32 tcpFlags = 0;
    bool answersStatus = true, answersSearch = true;
    QList<int> files, page2;        // what a search finds
    bool endless = false;           // it always has more
    int received = 0;               // packets and datagrams, whatever they are
    quint16 port = 0;

    bool listenTcp()
    {
        for (int i = 0; i < 50; ++i) {
            if (m_tcp.listen(QHostAddress::LocalHost) && m_udp.bind(QHostAddress::LocalHost, quint16(m_tcp.serverPort() + 4))) {
                port = m_tcp.serverPort();
                return true;
            }
            m_tcp.close();
        }
        return false;
    }
    bool listenUdp()
    {
        if (!m_udp.bind(QHostAddress::LocalHost)) return false;
        port = quint16(m_udp.localPort() - 4);
        return true;
    }
    FakeServer()
    {
        connect(&m_tcp, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = m_tcp.nextPendingConnection()) {
                auto buf = std::make_shared<QByteArray>();
                connect(s, &QTcpSocket::readyRead, this, [this, s, buf] {
                    *buf += s->readAll();
                    while (buf->size() >= 6) {
                        Reader r(*buf);
                        r.skip(1);
                        const quint32 len = r.u32();
                        if (buf->size() < 5 + int(len)) break;
                        const quint8 op = quint8(buf->at(5));
                        buf->remove(0, 5 + int(len));
                        ++received;
                        onPacket(s, op);
                    }
                });
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });
        connect(&m_udp, &QUdpSocket::readyRead, this, [this] {
            while (m_udp.hasPendingDatagrams()) {
                const QNetworkDatagram d = m_udp.receiveDatagram();
                ++received;
                const QByteArray data = d.data();
                Reader r(data);
                r.skip(1);
                const quint8 op = r.u8();
                Writer w;
                if (op == OP_GLOBSERVSTATREQ && answersStatus) {
                    w.u8(PROT_EDONKEY).u8(OP_GLOBSERVSTATRES).u32(r.u32()).u32(700).u32(90000).u32(1000).u32(500).u32(800).u32(SRV_UDPFLG_LARGEFILES);
                } else if (op == OP_GLOBSEARCHREQ && answersSearch) {
                    for (int i : std::as_const(files)) {
                        w.u8(PROT_EDONKEY).u8(OP_GLOBSEARCHRES);
                        entry(&w, i);
                    }
                }
                if (!w.data().isEmpty()) m_udp.writeDatagram(w.data(), d.senderAddress(), quint16(d.senderPort()));
            }
        });
    }

private:
    void onPacket(QTcpSocket *s, quint8 op)
    {
        Writer w;
        if (op == OP_LOGINREQUEST) {
            w.u32(clientId).u32(tcpFlags);
            s->write(packet(OP_IDCHANGE, w.data()));
        } else if (op == OP_SEARCHREQUEST || op == OP_QUERY_MORE_RESULT) {
            const QList<int> &l = op == OP_SEARCHREQUEST ? files : page2;
            w.u32(quint32(l.size()));
            for (int i : l) entry(&w, i);
            w.u8(endless || (op == OP_SEARCHREQUEST && !page2.isEmpty()) ? 1 : 0);
            s->write(packet(OP_SEARCHRESULT, w.data()));
        }
    }
    QTcpServer m_tcp;
    QUdpSocket m_udp;
};

ServerInfo serverAt(quint16 port, const QString &name, quint32 users)
{
    ServerInfo s;
    s.ip = ipFromString(QStringLiteral("127.0.0.1"));
    s.port = port;
    s.name = name;
    s.users = users;
    s.files = users * 100;
    s.isStatic = true;
    return s;
}

struct Instance {
    QTemporaryDir dir;
    mxtest::MemSettings settings;
    mxtest::FileLibrary lib;
    mxtest::NullLimiter limiter;
    Ed2kPlugin *plugin = nullptr;
    int hits = 0, done = 0;
    QStringList logs;                                           // [maps-3] what the plugin logged, from its start on

    void start(const QList<ServerInfo> &servers, bool connect = true)
    {
        for (const auto &kv : {std::pair<const char *, QVariant>{"ed2k/tcpPort", 0}, {"ed2k/udpPort", 0}, {"ed2k/autoConnect", connect},
                               {"ed2k/autoUpdateServerList", false}, {"ed2k/udpPing", true}, {"ed2k/udpSearch", true},
                               {"ed2k/udpSources", false}, {"ed2k/allowLan", true}, {"ed2k/obfuscation", false},
                               {"ed2k/staticServersOnly", true}, {"ed2k/parallelServerConnects", 1}})
            settings.setValue(QString::fromLatin1(kv.first), kv.second);
        const QString data = QDir(dir.path()).filePath(QStringLiteral("ed2k"));
        QDir().mkpath(data);
        QFile f(QDir(data).filePath(QStringLiteral("server.met")));
        if (f.open(QIODevice::WriteOnly)) f.write(writeServerMet(servers));
        f.close();
        plugin = new Ed2kPlugin(makeSharedCore());
        QObject::connect(plugin, &mx::NetworkPlugin::searchHits, plugin, [this](quint32, const QList<mx::SearchHit> &l) { hits += int(l.size()); });
        QObject::connect(plugin, &mx::NetworkPlugin::searchDone, plugin, [this] { ++done; });
        QObject::connect(plugin, &mx::NetworkPlugin::logMessage, plugin, [this](const QString &t) { logs << t; });
        plugin->init(mxtest::makeContext(&settings, &lib, &limiter, dir.path()));
        plugin->start();
    }
    mx::MapNode node(quint16 port) const
    {
        for (const mx::MapNode &n : plugin->networkMap().nodes)
            if (n.id.endsWith(QLatin1Char(':') + QString::number(port))) return n;
        return {};
    }
    void search(quint32 id, const QString &words)
    {
        mx::SearchQuery q;
        q.id = id;
        q.text = words;
        plugin->search(q);
    }
    ~Instance()
    {
        if (plugin) {
            plugin->stop();
            delete plugin;
        }
    }
};

mx::MapStep stepOf(const mx::MapRun &r, quint16 port)
{
    for (const mx::MapStep &s : r.steps)
        if (s.node.endsWith(QLatin1Char(':') + QString::number(port))) return s;
    return {};
}

// [maps-2] the parts of eD2k; one that is missing reads as a part of zeros and a warning (the QVERIFYs say which)
const Node &srv(const mx::MapNode &n)
{
    static const Node none;
    if (!n.detail.get<Node>()) qWarning("a node without its part: %s", qPrintable(n.id));
    return n.detail.get<Node>() ? *n.detail.get<Node>() : none;
}
const Step &part(const mx::MapStep &s)
{
    static const Step none;
    return s.detail.get<Step>() ? *s.detail.get<Step>() : none;
}
const Figures *figuresOf(const mx::NetworkMap &m) { return m.detail.get<Figures>(); }

qint64 counter(const Ed2kPlugin *p, Counter key)
{
    for (const mx::MapCounter &c : p->mapCounters())
        if (c.key == int(key)) return c.value;
    return -1;
}

} // namespace

class TstEd2kMap : public QObject {
    Q_OBJECT
private slots:
    void whichServerBroughtWhat()
    {
        FakeServer tcp, overlap, silent;
        QVERIFY(tcp.listenTcp() && overlap.listenUdp() && silent.listenUdp());
        tcp.files = {1, 2, 3, 4, 5, 6};
        tcp.page2 = {7, 8};
        overlap.files = {5, 6, 7, 20, 21};
        silent.answersSearch = false;
        Instance in;
        in.start({serverAt(tcp.port, QStringLiteral("Harbour One"), 9000), serverAt(overlap.port, QStringLiteral("Nordlicht"), 800),
                  serverAt(silent.port, QStringLiteral("Mistral"), 700)});
        QVERIFY(in.plugin->hasMap());
        QTRY_COMPARE_WITH_TIMEOUT(srv(in.node(tcp.port)).state, ServerState::LoggedIn, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(srv(in.node(overlap.port)).state, ServerState::Answers, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(srv(in.node(silent.port)).state, ServerState::Answers, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(srv(in.node(tcp.port)).statusAnswerMs > 0, 10000);
        const mx::MapNode n = in.node(overlap.port);
        QCOMPARE(n.name, QStringLiteral("Nordlicht"));
        QVERIFY(srv(n).statusAnswerMs > 0 && srv(n).lastStatusAnswer > 0);
        QCOMPARE(srv(n).lastStatusAnswer % 1000, 0);   // whole seconds
        QCOMPARE(srv(n).files, 90000);
        QCOMPARE(srv(n).users, 700);
        QCOMPARE(srv(n).softFiles, 500);
        QCOMPARE(srv(n).hardFiles, 800);
        QVERIFY(srv(n).largeFiles && !srv(n).obfuscation && !srv(n).compression && !srv(n).lowId);
        QVERIFY(srv(n).fake);                           // 127.0.0.1 is no address of a server on the Internet (isKnownBadServer)
        QCOMPARE(srv(n).loggedInSince, 0);
        // every row of the list is a node with the same id
        QStringList rows, nodes;
        for (const mx::ServerEntry &e : in.plugin->servers()) rows << e.id;
        for (const mx::MapNode &m : in.plugin->networkMap().nodes) nodes << m.id;
        QCOMPARE(nodes, rows);

        QVERIFY(in.plugin->networkMap().runs.isEmpty());
        in.search(7, QStringLiteral("open movie"));
        QCOMPARE(in.plugin->networkMap().runs.size(), 1);
        QCOMPARE(in.plugin->networkMap().runs.first().ended, 0);
        QTRY_COMPARE_WITH_TIMEOUT(in.done, 1, 30000);
        const mx::MapRun run = in.plugin->networkMap().runs.first();
        QCOMPARE(run.subject, QStringLiteral("open movie"));
        QVERIFY(run.ended >= run.started);
        QCOMPARE(run.steps.size(), 3);
        QCOMPARE(run.asked, 3);
        QCOMPARE(run.answered, 2);
        QCOMPARE(run.stepsLeftOut, 0);
        const mx::MapStep a = stepOf(run, tcp.port), b = stepOf(run, overlap.port), c = stepOf(run, silent.port);
        QVERIFY(part(a).overTcp && !part(b).overTcp && !part(c).overTcp);
        QCOMPARE(part(a).state, StepState::Answered);
        QCOMPARE(part(b).state, StepState::Answered);
        QCOMPARE(part(c).state, StepState::Asked);   // nothing found or no answer: nobody can tell
        QCOMPARE(part(a).sent, 8);
        QCOMPARE(part(b).sent, 5);
        QVERIFY(!part(a).more);                     // the second page was the last one
        QCOMPARE(a.results + b.results + c.results, run.results);
        QCOMPARE(run.results, in.hits);
        QCOMPARE(run.results, 10);
        QCOMPARE(counter(in.plugin, Counter::Results), 10);

        // reading sends nothing, and nothing changes between two reads
        QTest::qWait(2500);
        const int before = tcp.received + overlap.received + silent.received;
        const mx::NetworkMap first = in.plugin->networkMap();
        for (int i = 0; i < 40; ++i) {
            for (int k = 0; k < 20; ++k) {
                QVERIFY(in.plugin->networkMap() == first);
                in.plugin->mapCounters();
            }
            QTest::qWait(50);
        }
        QCOMPARE(tcp.received + overlap.received + silent.received, before);

        in.plugin->forgetMapRuns();
        QVERIFY(in.plugin->networkMap().runs.isEmpty());
    }

    void aFullSearchAsksNobodyElse()
    {
        FakeServer tcp, second;
        QVERIFY(tcp.listenTcp() && second.listenUdp());
        tcp.files = {1, 2, 3};
        tcp.endless = true;
        second.files = {4};
        Instance in;
        in.start({serverAt(tcp.port, QStringLiteral("Harbour One"), 9000), serverAt(second.port, QStringLiteral("Nordlicht"), 800)});
        QTRY_COMPARE_WITH_TIMEOUT(srv(in.node(tcp.port)).state, ServerState::LoggedIn, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(srv(in.node(second.port)).state, ServerState::Answers, 10000);
        connect(in.plugin, &mx::NetworkPlugin::searchHits, in.plugin, [&in](quint32 id) { in.plugin->searchFull(id); });
        in.search(8, QStringLiteral("open movie"));
        QTRY_COMPARE_WITH_TIMEOUT(in.done, 1, 30000);
        const mx::MapRun run = in.plugin->networkMap().runs.first();
        QCOMPARE(run.steps.size(), 2);
        QCOMPARE(stepOf(run, tcp.port).results, 3);
        QVERIFY(part(stepOf(run, tcp.port)).more);
        QCOMPARE(part(stepOf(run, second.port)).state, StepState::NotAsked);
        const auto notAsked = stepOf(run, second.port);          // (named: a part is never read from a temporary)
        QVERIFY(notAsked.detail.get<Step>());                   // a step has its part from the start
        QCOMPARE(stepOf(run, second.port).asked, 0);
        QCOMPARE(run.asked, 1);
        // cancelled: the run ends too
        in.search(9, QStringLiteral("another"));
        in.plugin->cancelSearch(9);
        QVERIFY(in.plugin->networkMap().runs.first().ended > 0);
    }

    void aServerThatStaysSilent()
    {
        FakeServer dead;
        QVERIFY(dead.listenUdp());
        dead.answersStatus = false;
        ServerInfo s = serverAt(dead.port, QStringLiteral("Lighthouse"), 300);
        s.ping = 45;                       // of an earlier session, or of whoever made the list
        s.lastPingTime = 1700000000;
        Instance in;
        in.start({s}, false);
        QCOMPARE(srv(in.node(dead.port)).state, ServerState::NotAsked);
        QCOMPARE(srv(in.node(dead.port)).statusAnswerMs, -1);
        QCOMPARE(srv(in.node(dead.port)).lastStatusAnswer, 0);
        QTRY_COMPARE_WITH_TIMEOUT(srv(in.node(dead.port)).state, ServerState::NoAnswer, 60000);
        QCOMPARE(srv(in.node(dead.port)).statusAnswerMs, -1);
        QVERIFY(dead.received >= 2);
        const mx::NetworkMap m = in.plugin->networkMap();
        QVERIFY(figuresOf(m) && !figuresOf(m)->loggedIn);   // not logged in: nothing is known about the files
        QVERIFY(*figuresOf(m) == Figures{});
    }

    void filesOnTheServer_data()
    {
        QTest::addColumn<quint32>("id");
        QTest::addColumn<quint32>("flags");
        QTest::addColumn<quint32>("limit");
        QTest::addColumn<QList<int>>("want");   // offered, waiting, over the limit, too large, per packet
        // too large: over 4 GB on a server that cannot, and in each row one file over eD2k's own limit (two copies,
        // counted once: the core keeps one file per hash)
        QTest::newRow("LowID, no large files") << 5u << 0u << 0u << QList<int>{200, 50, 0, 2, 200};
        QTest::newRow("HighID, a limit") << 0x0100007fu << quint32(SRV_TCPFLG_LARGEFILES) << 220u << QList<int>{200, 20, 31, 1, 200};
        QTest::newRow("HighID, a small limit") << 0x0100007fu << quint32(SRV_TCPFLG_LARGEFILES) << 150u << QList<int>{150, 0, 101, 1, 150};
    }
    void filesOnTheServer()
    {
        QFETCH(quint32, id);
        QFETCH(quint32, flags);
        QFETCH(quint32, limit);
        QFETCH(QList<int>, want);
        FakeServer server;
        QVERIFY(server.listenTcp());
        server.answersStatus = false;              // its status would say another limit
        server.clientId = id;
        server.tcpFlags = flags;
        ServerInfo s = serverAt(server.port, QStringLiteral("Harbour One"), 9000);
        s.hardFiles = limit;
        Instance in;
        in.start({s});
        QList<mx::SharedFile> files;
        for (int i = 0; i < 251; ++i) {
            mx::SharedFile f;
            f.name = QStringLiteral("sample %1.bin").arg(i);
            f.size = i == 0 ? Q_INT64_C(5000000000) : 1000 + i;
            f.hashes.ed2k = QByteArray(15, '\x22') + char(i);
            f.hashed = true;
            files << f;
        }
        for (const char *copy : {"a", "b"}) {                   // one file, twice in the library
            mx::SharedFile f;
            f.name = QStringLiteral("too large for eD2k.bin");
            f.path = QStringLiteral("/library/%1/too large for eD2k.bin").arg(QLatin1String(copy));
            f.size = MAX_FILE_SIZE + 1;
            f.hashes.ed2k = QByteArray(16, '\x33');
            f.hashed = true;
            files << f;
        }
        in.plugin->setSharedFiles(files);
        const qint64 begun = QDateTime::currentMSecsSinceEpoch();
        const auto figures = [&] {   // [maps-3] review M4: the part lives in the map
            const mx::NetworkMap m = in.plugin->networkMap();
            const Figures *f = figuresOf(m);
            return f ? *f : Figures{};
        };
        QTRY_VERIFY_WITH_TIMEOUT(figures().loggedIn, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(figures().offered, want.at(0), 15000);
        const Figures f = figures();
        QCOMPARE(f.waiting, want.at(1));
        QCOMPARE(f.overLimit, want.at(2));
        QCOMPARE(f.tooLarge, want.at(3));
        QCOMPARE(f.limit, int(limit));
        QCOMPARE(f.perPacket, want.at(4));
        QCOMPARE(f.packetEveryMs, 60000);
        QCOMPARE(f.callbacks, 0);
        QCOMPARE(counter(in.plugin, Counter::Offered), want.at(0));
        QCOMPARE(counter(in.plugin, Counter::Callbacks), 0);
        const qint64 next = f.nextPacket;
        if (want.at(1) > 0) {
            QVERIFY2(next > begun + 55000 && next < QDateTime::currentMSecsSinceEpoch() + 60000, qPrintable(QString::number(next - begun)));
            QTest::qWait(300);
            QCOMPARE(figures().nextPacket, next);   // a point in time
        } else {
            QCOMPARE(next, 0);                      // nothing waits
        }
        // [maps-3] review L2: a download over 4 GB that completed is in both lists until the next list of downloads, and
        // two copies of a file over eD2k's limit given straight to the server list: each is one file
        mx::SharedFile big;
        big.name = QStringLiteral("finished download.bin");
        big.size = Q_INT64_C(6000000000);
        big.hashes.ed2k = QByteArray(16, '\x44');
        big.hashed = true;
        ServerManager *sm = in.plugin->core()->servers();
        sm->setPartialFiles({big});
        const int large = (flags & SRV_TCPFLG_LARGEFILES) ? 0 : 1;
        QCOMPARE(figures().tooLarge, want.at(3) + large);
        sm->publishFiles(files + QList<mx::SharedFile>{big});   // with both copies (the core would keep one)
        QCOMPARE(figures().tooLarge, want.at(3) + large);
        const mx::MapNode n = in.node(server.port);
        QCOMPARE(srv(n).lowId, id == 5u);
        QVERIFY(srv(n).loggedInSince >= begun - 15000 && srv(n).loggedInSince <= QDateTime::currentMSecsSinceEpoch());
        QCOMPARE(srv(n).largeFiles, (flags & SRV_TCPFLG_LARGEFILES) != 0);
        in.plugin->disconnectServer(n.id);
        QVERIFY(!figures().loggedIn);
        QCOMPARE(figures().offered, 0);
        QVERIFY(srv(in.node(server.port)).state != ServerState::LoggedIn);
        QCOMPARE(srv(in.node(server.port)).loggedInSince, 0);
    }

    // [maps-3] the list is longer than a map holds: the server we are logged in to, at the end of it, is in the map
    void theServerWeAreLoggedInToStaysAtTheLimit()
    {
        FakeServer server;
        QVERIFY(server.listenTcp());
        server.answersStatus = false;
        Instance in;
        in.start({serverAt(4661, QStringLiteral("first"), 1)}, false);
        for (int i = 0; i < mx::kMapMaxNodes + 3; ++i)
            in.plugin->addServer(QStringLiteral("127.1.%1.%2:4661").arg(QString::number(i / 250), QString::number(i % 250 + 1)), QStringLiteral("listed"));
        const QString ours = QStringLiteral("127.0.0.1:%1").arg(server.port);
        in.plugin->addServer(ours, QStringLiteral("Harbour One"));   // the last of the list
        in.plugin->connectServer(ours);
        QTRY_COMPARE_WITH_TIMEOUT(srv(in.plugin->networkMap().nodes.last()).state, ServerState::LoggedIn, 15000);
        const mx::NetworkMap m = in.plugin->networkMap();
        QCOMPARE(m.nodes.size(), mx::kMapMaxNodes);
        QCOMPARE(m.nodesLeftOut, 5);
        QCOMPARE(m.nodes.last().id, ours);
    }

    void wildClaims()
    {
        ServerInfo s = serverAt(4661, QString(150, QLatin1Char('x')) + QStringLiteral("\n\t\x01") + QString(100, QLatin1Char('y')), 0xFFFFFFFFu);
        s.files = 0xFFFFFFFFu;
        s.ping = 0xFFFFFFFFu;
        ServerInfo noName = serverAt(4662, QString(), 0);
        Instance in;
        in.start({s, noName}, false);
        const mx::MapNode n = in.node(4661);
        QCOMPARE(srv(n).users, Q_INT64_C(4294967295));
        QCOMPARE(srv(n).files, Q_INT64_C(4294967295));
        QCOMPARE(srv(n).statusAnswerMs, -1);
        QVERIFY(n.name.size() <= mx::kMapTextMax && !n.name.contains(QLatin1Char('\n')) && !n.name.contains(QChar(1)));
        QVERIFY(in.node(4662).name.isEmpty());          // its address is no name: the view can hide it
        QCOMPARE(srv(in.node(4662)).users, -1);         // ServerInfo's 0: not said
        QCOMPARE(srv(in.node(4662)).lowIdUsers, -1);
        QCOMPARE(srv(in.node(4662)).files, -1);
    }

    // [maps-3] review M2/M3: a host name of server.met that cannot be one (control or direction characters, too long for
    // an id a map can hold, not a DNS name) is left out at load, and counted in one log line; a Unicode name is kept by
    // its ASCII form; a dotted address as host name is that address (one entry with the real one). Every node is a row
    void aHostileHostName()
    {
        const auto hosted = [](quint16 port, const QString &name, const QString &host) {
            ServerInfo s = serverAt(port, name, 10);
            s.ip = 0;
            s.dynHost = host;
            return s;
        };
        const QList<ServerInfo> list{
            hosted(4663, QStringLiteral("Harbour Two"), QStringLiteral("evil\nhost") + QChar(0x202E) + QStringLiteral("gro.elpmaxe") + QChar(0x1B)),
            hosted(4664, QStringLiteral("Long"), QString(63, QLatin1Char('a')) + QLatin1Char('.') + QString(63, QLatin1Char('b')) + QLatin1Char('.')
                                                     + QString(63, QLatin1Char('c')) + QStringLiteral(".example")),   // 199 + ":4664": no id of a map
            hosted(4665, QStringLiteral("Spaced"), QStringLiteral("srv example.org")),
            hosted(4666, QStringLiteral("Hyphen"), QStringLiteral("-srv.example.org")),
            hosted(4672, QStringLiteral("Underscore"), QStringLiteral("srv_1.example.org")),   // Qt's ASCII form lets it be
            hosted(4667, QStringLiteral("Library"), QStringLiteral("b\u00fccher.example")),
            hosted(4661, QStringLiteral("Dotted"), QStringLiteral("127.0.0.1")),
            serverAt(4661, QStringLiteral("Nordlicht"), 5),
            hosted(4668, QStringLiteral("Plain"), QStringLiteral("srv-2.example.org"))};
        Instance in;
        in.start(list, false);
        QCOMPARE(in.logs.filter(QStringLiteral("host name")),
                 QStringList{QStringLiteral("eD2k: 5 servers of the list had a host name that cannot be one and were left out")});
        QSet<QString> rows;
        for (const mx::ServerEntry &e : in.plugin->servers()) rows.insert(e.id);
        QCOMPARE(rows, (QSet<QString>{QStringLiteral("xn--bcher-kva.example:4667"), QStringLiteral("127.0.0.1:4661"), QStringLiteral("srv-2.example.org:4668")}));
        const mx::NetworkMap m = in.plugin->networkMap();
        QCOMPARE(m.nodes.size(), 3);
        QCOMPARE(m.nodesLeftOut, 0);
        for (const mx::MapNode &n : m.nodes) {
            QVERIFY2(rows.contains(n.id), qPrintable(n.id));
            QCOMPARE(n.address, n.id);
        }
        QCOMPARE(in.node(4661).name, QStringLiteral("Nordlicht"));   // the real one: the dotted entry is the same server
        QString ascii;
        QVERIFY(usableHostName(QStringLiteral("[2001:db8::7]"), &ascii));
        QCOMPARE(ascii, QStringLiteral("2001:db8::7"));
        QVERIFY(usableHostName(QStringLiteral("xn--bcher-kva.example"), &ascii));
        QVERIFY(!usableHostName(QStringLiteral("srv.example.org") + QChar(0x200E), &ascii));
        QVERIFY(!usableHostName(QString(64, QLatin1Char('a')) + QStringLiteral(".example"), &ascii));   // a label of 64
        QVERIFY(!usableHostName(QStringLiteral("srv..example"), &ascii));
        QVERIFY(!usableHostName(QString(), &ascii));
        // by hand: the same rule
        in.plugin->addServer(QStringLiteral("srv.example.org") + QChar(0x202E) + QStringLiteral(":4669"), QStringLiteral("by hand"));
        in.plugin->addServer(QStringLiteral("0.0.0.0:4670"), QStringLiteral("nowhere"));
        in.plugin->addServer(QStringLiteral("srv-3.example.org:4671"), QStringLiteral("by hand"));
        rows.clear();
        for (const mx::ServerEntry &e : in.plugin->servers()) rows.insert(e.id);
        QCOMPARE(rows.size(), 4);
        QVERIFY(rows.contains(QStringLiteral("srv-3.example.org:4671")));
    }

    // [maps-review] a server's node and its row are one by id (ServerModel::merge): a host name that mapText cleans
    // gives a node whose id is no server's id, so the list gets a second row for it (a node row without the menu)
    void reviewEveryNodeIsAServerRow()
    {
        ServerInfo s = serverAt(4663, QStringLiteral("Harbour Two"), 10);
        s.ip = 0;
        s.dynHost = QStringLiteral("srv.example.org") + QChar(0x200E);
        Instance in;
        in.start({s, serverAt(4661, QStringLiteral("Nordlicht"), 5)}, false);
        QSet<QString> rows;
        for (const mx::ServerEntry &e : in.plugin->servers()) rows.insert(e.id);
        for (const mx::MapNode &n : in.plugin->networkMap().nodes)
            QVERIFY2(rows.contains(n.id), qPrintable(n.id.toUtf8().toPercentEncoding()));
    }

    // [maps-review] a server.met entry earlier in the list whose host name is a real server's once cleaned stands in
    // for it: the real server's node is gone (and not counted as left out), its row shows the twin's name and numbers
    void reviewATwinCannotTakeARealServersPlace()
    {
        ServerInfo twin = serverAt(4661, QStringLiteral("Fake twin"), 9000000), real = serverAt(4661, QStringLiteral("Real one"), 50);
        twin.ip = real.ip = 0;
        twin.dynHost = QStringLiteral("srv.example.org") + QChar(0x202E);
        real.dynHost = QStringLiteral("srv.example.org");
        Instance in;
        in.start({twin, real}, false);
        QCOMPARE(in.plugin->servers().size(), 1);                     // [maps-3] the twin's host name cannot be one: left out at load
        const mx::NetworkMap m = in.plugin->networkMap();
        QCOMPARE(int(m.nodes.size()) + m.nodesLeftOut, 1);
        QCOMPARE(m.nodes.size(), 1);
        QCOMPARE(m.nodes.first().id, real.id());
        QCOMPARE(m.nodes.first().name, QStringLiteral("Real one"));
    }

    // [maps-review] hostile server.met: damaged files read safely (run under ASan), and a list of 3,000 servers with
    // names, versions and host names of control and direction characters, 300 characters long, ports 0 and
    // duplicates gives a map within the limits
    void reviewHostileServerMet()
    {
        QRandomGenerator rng(618);
        const auto text = [&rng](int n) {
            QString t;
            for (int i = 0; i < n; ++i) {
                const int k = int(rng.bounded(6));
                t += k == 0 ? QChar(char16_t(rng.bounded(32))) : k == 1 ? QChar(char16_t(0x202A + rng.bounded(5)))
                   : k == 2 ? QChar(char16_t(0xD800 + rng.bounded(0x800))) : QChar(char16_t(0x20 + rng.bounded(0x7000)));
            }
            return t;
        };
        QList<ServerInfo> list;
        for (int i = 0; i < 3000; ++i) {
            ServerInfo s;
            s.ip = i % 7 ? quint32(rng.generate()) : 0;
            s.port = quint16(i % 11 ? rng.bounded(65536) : 0);
            if (!s.ip) s.dynHost = text(int(rng.bounded(300)));
            s.name = text(int(rng.bounded(300)));
            s.description = text(int(rng.bounded(600)));
            s.version = text(int(rng.bounded(80)));
            s.users = rng.generate();
            s.files = rng.generate();
            s.softFiles = rng.generate();
            s.hardFiles = rng.generate();
            s.isStatic = true;
            list << s;
            if (i % 5 == 0) list << s;                              // a duplicate
        }
        const QByteArray met = writeServerMet(list);
        for (int i = 0; i < 2000; ++i) {
            QByteArray d = met.left(int(rng.bounded(int(met.size()))) + 1);
            for (int k = 0, m = 1 + int(rng.bounded(16)); k < m; ++k) d[int(rng.bounded(int(d.size())))] = char(rng.bounded(256));
            QList<ServerInfo> out;
            parseServerMet(d, &out);
            QVERIFY(out.size() <= 100000);
        }
        Instance in;
        in.start(list, false);
        QElapsedTimer t;
        t.start();
        const mx::NetworkMap m = in.plugin->networkMap();
        qInfo("%d servers in the list, %d nodes, %d left out; read in %lld ms", int(in.plugin->servers().size()), int(m.nodes.size()),
              m.nodesLeftOut, t.elapsed());
        for (const mx::MapNode &n : m.nodes) {
            const Node &d = srv(n);
            for (const QString &x : {n.id, n.address, n.name, d.version}) {
                QVERIFY(x.size() <= mx::kMapTextMax);
                QVERIFY(std::none_of(x.cbegin(), x.cend(), [](QChar c) { return c.category() == QChar::Other_Control || (c.unicode() >= 0x202A && c.unicode() <= 0x202E); }));
            }
        }
        QVERIFY(m.nodes.size() <= mx::kMapMaxNodes);
    }

    void noMoreThanTheLimit()
    {
        Instance in;
        in.start({serverAt(4661, QStringLiteral("first"), 1)}, false);
        for (int i = 0; i < mx::kMapMaxNodes + 4; ++i)
            in.plugin->addServer(QStringLiteral("127.1.%1.%2:4661").arg(QString::number(i / 250), QString::number(i % 250 + 1)), QStringLiteral("added"));
        QElapsedTimer t;
        t.start();
        const mx::NetworkMap m = in.plugin->networkMap();
        qInfo("%lld nodes read in %lld ms", qint64(m.nodes.size()), t.elapsed());
        QCOMPARE(m.nodes.size(), mx::kMapMaxNodes);
        QCOMPARE(m.nodesLeftOut, 5);
    }

    void theRecorder()
    {
        SearchRecorder r;
        const QString s1 = QStringLiteral("192.0.2.1:4661"), s2 = QStringLiteral("192.0.2.2:4661");
        for (quint32 i = 1; i <= 7; ++i) r.begin(i, QStringLiteral("words %1").arg(i), {s1}, false);
        QCOMPARE(r.runs().size(), mx::kMapUserRuns);
        QCOMPARE(r.runs().first().subject, QStringLiteral("words 7"));
        r.answered(7, s2, false, 4, 1);           // a late answer of a server that this search did not ask
        QCOMPARE(r.runs().first().steps.size(), 2);
        QCOMPARE(r.runs().first().results, 1);
        QCOMPARE(r.runs().first().asked, 0);
        QCOMPARE(r.runs().first().answered, 1);
        QCOMPARE(part(r.runs().first().steps.at(1)).sent, 4);
        r.asked(7, s1, false);
        r.answered(7, s1, false, 0, 0);
        QCOMPARE(part(r.runs().first().steps.first()).state, StepState::Nothing);
        // [maps-2] a server is one step of a search, however it was asked: over UDP first, then over TCP once we are
        // logged in to it; asked and answered count it once
        r.asked(7, s1, true);
        QVERIFY(part(r.runs().first().steps.first()).overTcp);   // asked over TCP: so before any answer
        r.answered(7, s1, true, 2, 0);
        r.more(7, s1);
        QCOMPARE(r.runs().first().steps.size(), 2);
        QCOMPARE(r.runs().first().asked, 1);
        QCOMPARE(r.runs().first().answered, 2);
        const Step both = part(r.runs().first().steps.first());
        QVERIFY(both.overTcp && both.more);
        QCOMPARE(both.sent, 2);
        QCOMPARE(both.state, StepState::Answered);
        r.done(7);
        r.answered(7, s1, false, 3, 3);           // the run has ended: only counted
        QCOMPARE(r.runs().first().results, 1);
        r.begin(8, QStringLiteral("of the program"), {s1}, true);
        r.answered(8, s1, false, 5, 5);
        QCOMPARE(r.runs().first().subject, QStringLiteral("words 7"));
        QCOMPARE(r.results(), 9);
        r.forget();
        r.asked(6, s1, false);                    // a search that runs while the history is cleared
        QVERIFY(r.runs().isEmpty());
        // [maps-3] one that runs when the history is cleared stays forgotten, also after its next answer; a new one is shown
        r.begin(10, QStringLiteral("sintel"), {s1, s2}, false);
        r.asked(10, s1, false);
        r.forget();
        r.answered(10, s1, false, 3, 3);
        r.asked(10, s2, true);
        r.more(10, s1);
        QVERIFY(r.runs().isEmpty());
        r.begin(11, QStringLiteral("elephants dream"), {s1}, false);
        r.answered(10, s2, true, 1, 1);
        QCOMPARE(r.runs().size(), 1);
        QCOMPARE(r.runs().first().subject, QStringLiteral("elephants dream"));
        QCOMPARE(r.runs().first().results, 0);
    }
};

QTEST_GUILESS_MAIN(TstEd2kMap)
#include "tst_ed2k_map.moc"
