// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the OctoMX network from the real plugin (docs/designs/network-maps/octomx.md): links and users known
// through others, who called whom, relayed links, users who leave, messages by kind, the limit, what a hidden node shows,
// and that reading the map sends nothing.
#include "ovl_test_support.h"
#include "fake_sam.h"
#include "net_record.h"

#include "i2p_node.h"
#include "mx/i2p.h"
#include "mx/maps/octomx_map.h"
#include "mx/profile_clock.h"

using namespace mx::ovl;
using namespace ovltest;
namespace om = mx::octomxmap;
using i2ptest::FakeSam;

namespace {
// [maps-2] the parts of the map: a node without one reads as a Node of nothing
const om::Node &oct(const mx::MapNode &n)
{
    static const om::Node none;
    const om::Node *d = n.detail.get<om::Node>();
    return d ? *d : none;
}
const om::Figures *figures(const mx::NetworkMap &m) { return m.detail.get<om::Figures>(); }
bool linked(const mx::MapNode &n) { return oct(n).kind == om::Kind::User && oct(n).link != om::Link::None; }
bool known(const mx::MapNode &n) { return oct(n).kind == om::Kind::User && oct(n).link == om::Link::None; }

// the node of a user, or one without an id
mx::MapNode userIn(const mx::NetworkMap &m, const QString &userId)
{
    for (const mx::MapNode &n : m.nodes)
        if (oct(n).kind == om::Kind::User && oct(n).userId == userId) return n;
    return {};
}
QList<mx::MapNode> ofKind(const mx::NetworkMap &m, om::Kind kind)
{
    QList<mx::MapNode> l;
    for (const mx::MapNode &n : m.nodes)
        if (oct(n).kind == kind) l << n;
    return l;
}
qint64 counted(const OverlayPlugin *p, om::Message kind, bool sent, bool hidden = false)
{
    for (const mx::MapCounter &c : p->mapCounters())
        if (c.key == int(om::counterOf(kind, sent, hidden))) return c.value;
    return -1;
}

// counts what the node is told to send
struct CountingLimiter : mx::RateLimiter {
    std::atomic<qint64> up{0};
    qint64 acquire(Dir, qint64 bytes) override { return bytes; }
    void account(Dir d, mx::Net, qint64 bytes) override { if (d == Up) up += bytes; }
    int limitBps(Dir) const override { return 0; }
};

// a user who is only a signature: what others bring of them through the mesh
struct Stranger {
    Identity id;
    qint64 ts = nowMs();
    bool make(const QString &dir)   // random keys, written without waiting for the disk
    {
        QDir().mkpath(dir);
        for (const char *f : {"/user_ed25519.key", "/user_x25519.key"}) {
            QByteArray key(32, Qt::Uninitialized);
            for (char &c : key) c = char(QRandomGenerator::global()->generate());
            QFile file(dir + QLatin1String(f));
            if (!file.open(QIODevice::WriteOnly) || file.write(key) != 32) return false;
        }
        return id.loadOrCreate(dir);
    }
    QByteArray envelope(const char *topic, QJsonObject b)
    {
        b.insert(QStringLiteral("v"), 1);
        b.insert(QStringLiteral("id"), randomId());
        b.insert(QStringLiteral("ts"), double(++ts));
        const QByteArray body = QJsonDocument(b).toJson(QJsonDocument::Compact);
        return QByteArray("S\x01", 2) + id.publicKey() + id.sign(QByteArray(kOverlayProtocol) + '\n' + topic + '\n' + body) + body;
    }
    // files < 0: the presence does not say "files" (an older or another program)
    QByteArray presence(const QString &name, int files, const QStringList &addrs, QJsonObject more = {})
    {
        more.insert(QStringLiteral("t"), QStringLiteral("presence"));
        more.insert(QStringLiteral("name"), name);
        more.insert(QStringLiteral("node"), QString::fromLatin1(QCryptographicHash::hash(id.publicKey(), QCryptographicHash::Sha256).toHex()));
        if (files >= 0) more.insert(QStringLiteral("files"), files);
        more.insert(QStringLiteral("conn"), QStringLiteral("DSL"));
        more.insert(QStringLiteral("client"), QStringLiteral("OctoMX"));
        more.insert(QStringLiteral("ver"), QStringLiteral("6.13"));
        more.insert(QStringLiteral("addrs"), QJsonArray::fromStringList(addrs));
        return envelope(kTopicPresence, more);
    }
};

std::unique_ptr<Instance> node(const QString &name, bool firewalled = false, const Instance::Prepare &prepare = {})
{
    auto i = std::make_unique<Instance>(name, QString(), 0, prepare);
    OverlayPlugin::TestOptions o;
    o.dht = o.mdns = o.reconnect = o.pex = false;
    o.listenPort = 0;
    o.firewalled = firewalled;
    o.advertise = !firewalled;
    i->plugin->setTestOptions(o);
    OverlayTimings t;                                // as tst_overlay_net
    t.presenceMs = 3000;
    t.presenceTimeoutMs = 8000;
    t.presenceGraceMs = 2000;
    t.pingWaitMs = 2000;
    t.heartbeatMs = 1000;
    t.memberTimeoutMs = 3500;
    t.directoryMs = 1000;
    t.historyDelayMs = 1200;
    t.dialWaitMs = 9000;
    i->plugin->setTimings(t);
    i->settings.setValue(QString(mx::keys::overlay::Relay), true);
    return i;
}
// a node that may run over I2P through the fake SAM bridge; `mode` the setting i2p/overlayMode, empty: as it is (open)
Instance::Prepare overI2p(FakeSam &sam, std::unique_ptr<mx::I2p> &i2p, const QString &mode = QString())
{
    return [&sam, &i2p, mode](mx::PluginContext &ctx, mx::SimpleSettings &s) {
        s.setValue(QString(mx::keys::i2p::Enabled), true);
        s.setValue(QString(mx::keys::i2p::OwnRouter), sam.address());
        if (!mode.isEmpty()) s.setValue(QString(mx::keys::i2p::OverlayMode), mode);
        i2p = std::make_unique<mx::I2p>(&s, ctx.profileDir);
        i2p->setActive(true);
        ctx.i2p = i2p.get();
    };
}
} // namespace

class TstOctomxMap : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { mx::registerMetaTypes(); }

    void nothingWhileItDoesNotRun()
    {
        auto A = node(QStringLiteral("Alice"));
        QVERIFY(A->plugin->hasMap());
        const mx::NetworkMap m = A->plugin->networkMap();
        QVERIFY(m.nodes.isEmpty() && m.detail.isEmpty());
        A->start();
        QVERIFY(figures(A->plugin->networkMap()));
        A->plugin->stop();
        QVERIFY(A->plugin->networkMap().nodes.isEmpty() && A->plugin->networkMap().detail.isEmpty());
    }

    // [webtext2-618] a bootstrap peer the user added is a row named by a text of ours (translated where it is shown, and
    // readable under Hide Addresses: it holds no ID), a static row; while it does not run too
    void bootstrapRowIsATextOfOurs()
    {
        auto A = node(QStringLiteral("Alice"));
        A->settings.setValue(QString(mx::keys::overlay::BootstrapPeers), QStringList{QStringLiteral("198.51.100.240:6699")});
        const QList<mx::ServerEntry> rows = A->plugin->servers();
        QCOMPARE(rows.size(), 1);
        const mx::ServerEntry &e = rows.first();
        QCOMPARE(e.id, QStringLiteral("198.51.100.240:6699"));
        QCOMPARE(e.address, e.id);
        QCOMPARE(e.name, QStringLiteral("Bootstrap peer"));
        QVERIFY(e.ownName);
        QVERIFY(e.isStatic);
        QCOMPARE(e.state, mx::ConnState::Disconnected);
    }

    // A - B - C: A is linked to B and knows C through B. B called A, C called B
    void threeInARow()
    {
        CountingLimiter sent;
        auto A = node(QStringLiteral("Alice"), false, [&](mx::PluginContext &c, mx::SimpleSettings &) { c.limiter = &sent; });
        auto B = node(QStringLiteral("Bob")), C = node(QStringLiteral("Carol"), true);
        for (int i = 0; i < 3; ++i) B->library.addGenerated(B->profile, QStringLiteral("song %1.mp3").arg(i), 1000, quint32(i + 1));
        A->start();
        B->start();
        C->start();
        B->setShared();
        A->plugin->setHotlist({C->me()});
        A->plugin->setIgnored({B->me()});
        const qint64 before = nowMs();
        QVERIFY(link(*A, *B));
        QVERIFY(link(*B, *C));
        QVERIFY2(waitFor([&] { return A->plugin->isUserOnline(C->me()); }, 15000), "presence did not come through");

        const mx::NetworkMap a = A->plugin->networkMap();
        QVERIFY(figures(a));
        QCOMPARE(figures(a)->you, A->me().name);
        QCOMPARE(figures(a)->hidden, false);
        QCOMPARE(ofKind(a, om::Kind::User).size(), 2);
        QVERIFY(userIn(a, A->me().id).id.isEmpty());   // you are no node
        const mx::MapNode b = userIn(a, B->me().id);
        QCOMPARE(b.id, B->plugin->nodeId());
        QCOMPARE(b.id, A->plugin->servers().value(0).id);   // one row of the list
        QVERIFY(linked(b));
        QCOMPARE(b.name, B->me().name);
        QCOMPARE(oct(b).inbound, true);              // B called
        QVERIFY2(oct(b).link == om::Link::Tcp || oct(b).link == om::Link::Udp, qPrintable(QString::number(int(oct(b).link))));
        QVERIFY(b.address.startsWith(QLatin1String("127.0.0.1:")));
        QVERIFY(oct(b).linkedSince >= before && oct(b).linkedSince <= nowMs() && oct(b).lastHeard >= oct(b).linkedSince / 1000 * 1000);
        QVERIFY(oct(b).program.startsWith(QLatin1String("OctoMX ")));
        QCOMPARE(oct(b).ignored, true);
        QCOMPARE(oct(b).hotlist, false);
        const mx::MapNode c = userIn(a, C->me().id);
        QCOMPARE(c.id, QStringLiteral("user:") + C->me().id);
        QVERIFY(known(c));
        QCOMPARE(oct(c).linkedSince, 0);
        QVERIFY(oct(c).lastHeard >= before && c.address.isEmpty());   // C announces none
        QCOMPARE(oct(c).hotlist, true);
        QVERIFY(waitFor([&] { return oct(userIn(A->plugin->networkMap(), B->me().id)).files == 3; }));
        const mx::NetworkMap bMap = B->plugin->networkMap();   // [maps-618] a part is read from a map kept in a variable
        QCOMPARE(figures(bMap)->files, 3);   // what B offers here
        QCOMPARE(figures(a)->files, 0);

        const mx::NetworkMap inTheMiddle = B->plugin->networkMap();
        QCOMPARE(oct(userIn(inTheMiddle, A->me().id)).inbound, false);
        QCOMPARE(oct(userIn(inTheMiddle, C->me().id)).inbound, true);

        // a dot keeps its angle whether the user is linked or not
        QCOMPARE(c.place.size(), 8);
        QCOMPARE(userIn(inTheMiddle, C->me().id).place, c.place);

        // reading sends nothing: no message, no connection, no lookup. Nothing else runs meanwhile on this thread, which is
        // the one that sends
        // First the counting has to have counted: A's own presence goes out every presenceMs and is counted only once A
        // has a link, so C's presence can come through before A sent one (seen once in 30 runs on one busy CPU)
        QVERIFY2(waitFor([&] { return sent.up > 0 && counted(A->plugin, om::Message::Presence, true) > 0; }, 15000), "A sent no presence");
        netrecord::clear();
        const qint64 up = sent.up;
        const qint64 announced = counted(A->plugin, om::Message::Presence, true);
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < 200; ++i) {
            A->plugin->networkMap();
            A->plugin->mapCounters();
        }
        qInfo("200 reads: %lld ms", t.elapsed());
        QCOMPARE(sent.up.load(), up);
        QCOMPARE(counted(A->plugin, om::Message::Presence, true), announced);
#ifdef MX_NET_RECORD
        // librats keeps its links with datagrams of its own to the peers it has: nothing else may be in the record
        for (const QString &s : netrecord::all()) QVERIFY2(s.startsWith(QLatin1String("127.0.0.1:")), qPrintable(s));
#endif

        // C quits and says so; B just goes
        C->plugin->stop();
        QVERIFY2(waitFor([&] { return userIn(A->plugin->networkMap(), C->me().id).id.isEmpty(); }, 10000), "a user who quit is still in the map");
        B->plugin->stop();
        QVERIFY(waitFor([&] { return ofKind(A->plugin->networkMap(), om::Kind::User).isEmpty(); }, 15000));
    }

    // a user known through others who goes without a word stays until their presence is overdue
    void goneWithoutAWord()
    {
        auto A = node(QStringLiteral("Alice"));
        OverlayTimings t;
        t.presenceTimeoutMs = 60000;
        t.presenceGraceMs = 1000;
        A->plugin->setTimings(t);
        A->start();
        Stranger s;
        QVERIFY(s.make(A->profile + QStringLiteral("/stranger")));
        A->plugin->topicForTest(QString::fromLatin1(kTopicPresence), s.presence(QStringLiteral("Dora_00001"), 7, {QStringLiteral("192.0.2.5:6699")}, {{QStringLiteral("pi"), 1}}));
        const mx::MapNode n = userIn(A->plugin->networkMap(), s.id.userId());
        QCOMPARE(n.name, QStringLiteral("Dora_00001"));
        QCOMPARE(n.address, QStringLiteral("192.0.2.5:6699"));
        QCOMPARE(oct(n).files, 7);
        QVERIFY(waitFor([&] { return userIn(A->plugin->networkMap(), s.id.userId()).id.isEmpty(); }, 10000));   // 2 x 1 s + 1 s
        // and with a word: at once
        A->plugin->topicForTest(QString::fromLatin1(kTopicPresence), s.presence(QStringLiteral("Do\nra") + QChar(1) + QStringLiteral("_00001"), 7, {}, {{QStringLiteral("pi"), 60}}));
        const QString odd = userIn(A->plugin->networkMap(), s.id.userId()).name;
        QVERIFY(odd.startsWith(QLatin1String("Do")) && !odd.contains(QChar(1)) && !odd.contains(QLatin1Char('\n')));   // from outside
        A->plugin->topicForTest(QString::fromLatin1(kTopicPresence), s.envelope(kTopicPresence, {{QStringLiteral("t"), QStringLiteral("bye")}}));
        QVERIFY(userIn(A->plugin->networkMap(), s.id.userId()).id.isEmpty());
    }

    // [maps-2] a user who says 0 files has 0 on the map; one who says nothing has no number (-1), and the user lists get
    // 0 for both, as in 6.16
    void filesNotSaid()
    {
        auto A = node(QStringLiteral("Alice"));
        A->start();
        QSignalSpy pres(A->events, &mx::ChatEvents::userPresence);
        Stranger zero, silent;
        QVERIFY(zero.make(A->profile + QStringLiteral("/zero")) && silent.make(A->profile + QStringLiteral("/silent")));
        A->plugin->topicForTest(QString::fromLatin1(kTopicPresence), zero.presence(QStringLiteral("Zero_00001"), 0, {}, {{QStringLiteral("pi"), 3600}}));
        A->plugin->topicForTest(QString::fromLatin1(kTopicPresence), silent.presence(QStringLiteral("Silent_00001"), -1, {}, {{QStringLiteral("pi"), 3600}}));
        const mx::NetworkMap m = A->plugin->networkMap();
        QCOMPARE(oct(userIn(m, zero.id.userId())).files, 0);
        QCOMPARE(oct(userIn(m, silent.id.userId())).files, -1);
        QHash<QString, int> listed;                  // what the user lists are told: userPresence(user, online, files, line)
        for (const QList<QVariant> &e : std::as_const(pres))
            if (e.at(1).toBool()) listed.insert(e.at(0).value<mx::UserRef>().id, e.at(2).toInt());
        QCOMPARE(listed.value(zero.id.userId(), -2), 0);
        QCOMPARE(listed.value(silent.id.userId(), -2), 0);
        // the same user says a number later: it is on the map
        A->plugin->topicForTest(QString::fromLatin1(kTopicPresence), silent.presence(QStringLiteral("Silent_00001"), 12, {}, {{QStringLiteral("pi"), 3600}}));
        QCOMPARE(oct(userIn(A->plugin->networkMap(), silent.id.userId())).files, 12);
    }

    void messagesByKind()
    {
        auto A = node(QStringLiteral("Alice")), B = node(QStringLiteral("Bob")), C = node(QStringLiteral("Carol"));
        A->start();
        QCOMPARE(A->plugin->mapCounters().size(), 12);
        // each kind once, and the same message from a second neighbour is not counted again
        Stranger s;
        QVERIFY(s.make(A->profile + QStringLiteral("/stranger")));
        using M = om::Message;
        const struct { M kind; const char *topic; } kinds[] = {{M::Presence, kTopicPresence}, {M::RoomList, kTopicRooms}, {M::Rooms, "mx/room/0011223344"},
                                                              {M::Searches, kTopicSearch}, {M::Relayed, kTopicRelay}, {M::HashLinks, kTopicHashLinks}};
        for (const auto &k : kinds) {
            const qint64 was = counted(A->plugin, k.kind, false);
            const QByteArray env = s.envelope(k.topic, {{QStringLiteral("t"), QStringLiteral("test")}});
            A->plugin->topicForTest(QString::fromLatin1(k.topic), env);
            A->plugin->topicForTest(QString::fromLatin1(k.topic), env);
            QCOMPARE(counted(A->plugin, k.kind, false), was + 1);
            QByteArray broken = s.envelope(k.topic, {{QStringLiteral("t"), QStringLiteral("test")}});
            broken[60] = char(broken[60] ^ 1);       // a wrong signature
            A->plugin->topicForTest(QString::fromLatin1(k.topic), broken);
            QCOMPARE(counted(A->plugin, k.kind, false), was + 1);
        }
        // alone: nothing is sent to anybody
        A->chat->joinRoom(QStringLiteral("Quiet Room"));
        QTest::qWait(2500);
        for (int k = 0; k < om::kMessages; ++k) QCOMPARE(counted(A->plugin, M(k), true), 0);

        // a triangle: what C says reaches A from C and from B and counts once for A
        B->start();
        C->start();
        QVERIFY(link(*A, *B));
        QVERIFY(link(*A, *C));
        QVERIFY(link(*B, *C));
        for (Instance *i : {A.get(), B.get(), C.get()}) i->chat->joinRoom(QStringLiteral("Lobby"));
        QVERIFY(waitFor([&] { return A->chat->roomUsers(QStringLiteral("lobby")).size() == 3; }, 15000));
        QVERIFY(waitFor([&] { return counted(A->plugin, M::Rooms, true) > 0; }));   // the join is said a little later
        // what A heard is at most what the two others said: a second copy counted would make it more
        QVERIFY(waitFor([&] { return counted(A->plugin, M::Presence, false) >= 5; }, 20000));
        const qint64 said = counted(B->plugin, M::Presence, true) + counted(C->plugin, M::Presence, true);
        QVERIFY2(counted(A->plugin, M::Presence, false) <= said + 1, qPrintable(QStringLiteral("%1 of %2").arg(counted(A->plugin, M::Presence, false)).arg(said)));
        const qint64 rooms = counted(A->plugin, M::Rooms, true);
        A->chat->sendRoomMessage(QStringLiteral("lobby"), QStringLiteral("hello"), mx::ChatKind::Message);
        QVERIFY(counted(A->plugin, M::Rooms, true) == rooms + 1);
        const qint64 searches = counted(A->plugin, M::Searches, true);
        mx::SearchQuery q;
        q.id = 5;
        q.text = QStringLiteral("big buck bunny");
        A->plugin->search(q);
        QCOMPARE(counted(A->plugin, M::Searches, true), searches + 1);

        // the room is in the map, joined, and no word of a search is
        const mx::NetworkMap m = B->plugin->networkMap();
        bool lobby = false;
        for (const mx::MapNode &n : ofKind(m, om::Kind::Room)) {
            lobby = lobby || (n.id == QLatin1String("room:lobby") && oct(n).joined && oct(n).users == 3 && n.name == QLatin1String("Lobby"));
            if (n.id == QLatin1String("room:octomx lobby")) QCOMPARE(oct(n).joined, false);
        }
        QVERIFY(lobby);
        QVERIFY(m.runs.isEmpty() && A->plugin->networkMap().runs.isEmpty());
    }

    // two nodes nobody can call, linked through a third one
    void relayedLink()
    {
        auto A = node(QStringLiteral("Alice"), true), B = node(QStringLiteral("Bob"), true), C = node(QStringLiteral("Carol"));
        for (Instance *i : {A.get(), B.get(), C.get()}) i->start();
        QVERIFY(link(*C, *A));
        QVERIFY(link(*C, *B));
        QVERIFY(waitFor([&] { return A->plugin->isUserOnline(B->me()); }, 15000));
        QVERIFY(known(userIn(A->plugin->networkMap(), B->me().id)));
        const QByteArray place = userIn(A->plugin->networkMap(), B->me().id).place;
        A->plugin->browse(1, B->me());
        QVERIFY2(waitFor([&] { return linked(userIn(A->plugin->networkMap(), B->me().id)); }, 20000), "no link");
        const mx::MapNode b = userIn(A->plugin->networkMap(), B->me().id);
        QCOMPARE(oct(b).link, om::Link::Relay);
        QCOMPARE(b.place, place);
        QCOMPARE(ofKind(A->plugin->networkMap(), om::Kind::User).size(), 2);   // Bob is there once
    }

    // a link whose hello has not come: nobody knows who it is
    void linkWithoutAHello()
    {
        auto A = node(QStringLiteral("Alice"));
        A->start();
        FakePeer f;
        QVERIFY(f.start(A->profile + QStringLiteral("/fake")));
        f.node.connectTo(A->addr());
        QVERIFY(waitFor([&] { return ofKind(A->plugin->networkMap(), om::Kind::Connecting).size() == 1; }));
        const mx::MapNode n = ofKind(A->plugin->networkMap(), om::Kind::Connecting).first();
        QCOMPARE(n.id, f.node.nodeId());
        QVERIFY(n.name.isEmpty() && oct(n).files < 0 && oct(n).inbound && oct(n).link != om::Link::None);
        // [maps-3] no user yet, but the id of the link is known (the encrypted handshake): its place is the start of it
        QCOMPARE(n.place, QByteArray::fromHex(n.id.left(16).toLatin1()));
        QCOMPARE(n.place.size(), 8);
        f.hello(A->plugin->nodeId());
        QVERIFY(waitFor([&] { return !userIn(A->plugin->networkMap(), f.userId()).id.isEmpty(); }));
        QVERIFY(ofKind(A->plugin->networkMap(), om::Kind::Connecting).isEmpty());
        QCOMPARE(userIn(A->plugin->networkMap(), f.userId()).name, f.name);
        f.node.stop();
    }

    // [maps-3] the "last heard" of a link is its last message: keepalives go on (the link is alive) and change nothing of
    // the map. A ping comes from the other side every second here, nothing else
    void aKeepaliveIsNotHeard()
    {
        auto quiet = [](Instance &i) {
            OverlayTimings t;
            t.linkIdlePingMs = 300;
            t.historyDelayMs = 1200;
            t.dialWaitMs = 9000;
            i.plugin->setTimings(t);   // presence, rooms and the rest: their long times of the program
        };
        auto A = node(QStringLiteral("Alice")), B = node(QStringLiteral("Bob"));
        quiet(*A);
        quiet(*B);
        A->start();
        B->start();
        QVERIFY(link(*A, *B));
        const QString b = B->plugin->nodeId();
        QVERIFY(waitFor([&] { return A->plugin->helloVerified(b) && B->plugin->helloVerified(A->plugin->nodeId()); }));
        // what follows a hello is over once two keepalives came after it
        for (int i = 0; i < 2; ++i) {
            const qint64 last = A->plugin->lastByteForTest(b);
            QVERIFY(waitFor([&] { return A->plugin->lastByteForTest(b) > last; }));
        }
        const mx::NetworkMap first = A->plugin->networkMap();
        const qint64 heard = oct(userIn(first, B->me().id)).lastHeard, byte = A->plugin->lastByteForTest(b);
        QVERIFY(heard > 0 && heard % 1000 == 0);
        QVERIFY(waitFor([&] { return A->plugin->lastByteForTest(b) >= byte + 1000; }));   // a keepalive a second later at least
        const mx::NetworkMap later = A->plugin->networkMap();
        QCOMPARE(oct(userIn(later, B->me().id)).lastHeard, heard);
        QVERIFY(later == first);
        // a message is heard
        B->plugin->sendPrivateMessage(A->me(), QStringLiteral("hello"));
        QVERIFY(waitFor([&] { return oct(userIn(A->plugin->networkMap(), B->me().id)).lastHeard > heard; }));
    }

    // [maps-3] nothing of the map is counted on the clock: a minute later it is the same. An online-since that is too far
    // ahead is judged against the time it was told, not against now
    void nothingByTheClock()
    {
        auto A = node(QStringLiteral("Alice"));
        A->start();
        Stranger s;
        QVERIFY(s.make(A->profile + QStringLiteral("/stranger")));
        const double ahead = double(nowMs() + 11 * 60 * 1000);   // 10 minutes are allowed
        A->plugin->topicForTest(QString::fromLatin1(kTopicPresence), s.presence(QStringLiteral("Dora_00001"), 7, {}, {{QStringLiteral("pi"), 3600}, {QStringLiteral("since"), ahead}}));
        const mx::NetworkMap first = A->plugin->networkMap();
        QCOMPARE(oct(userIn(first, s.id.userId())).onlineSince, 0);
        mx::ProfileClock::setWallShiftForTest(2 * 60 * 1000);
        const mx::NetworkMap later = A->plugin->networkMap();
        mx::ProfileClock::setWallShiftForTest(0);
        QVERIFY(later == first);
    }

    // [maps-3] more links than a map holds (a limit of links of 0 is none): the plugin builds no more than the limit, links
    // first, and counts the rest, rooms and users known through others too
    void moreLinksThanTheLimit()
    {
        auto A = node(QStringLiteral("Alice"));
        A->start();
        Stranger s;
        QVERIFY(s.make(A->profile + QStringLiteral("/stranger")));
        A->plugin->topicForTest(QString::fromLatin1(kTopicPresence), s.presence(QStringLiteral("Dora_00001"), 7, {}, {{QStringLiteral("pi"), 3600}}));
        const mx::NetworkMap before = A->plugin->networkMap();
        const int rooms = int(ofKind(before, om::Kind::Room).size()), users = int(ofKind(before, om::Kind::User).size());
        QCOMPARE(users, 1);
        QList<RatsPeer> links;
        for (int i = 0; i < mx::kMapMaxNodes + 100; ++i) {
            RatsPeer p;
            p.id = QString::fromLatin1(QCryptographicHash::hash(QByteArray::number(i), QCryptographicHash::Sha256).toHex());
            p.address = QStringLiteral("192.0.2.%1:6699").arg(1 + i % 250);
            p.transport = QStringLiteral("tcp");
            links << p;
        }
        A->plugin->setMapLinksForTest(links);
        const mx::NetworkMap m = A->plugin->networkMap();
        A->plugin->setMapLinksForTest({});
        QCOMPARE(m.nodes.size(), mx::kMapMaxNodes);
        QCOMPARE(ofKind(m, om::Kind::Connecting).size(), mx::kMapMaxNodes);
        QCOMPARE(m.nodesLeftOut, 100 + rooms + users);
        mx::NetworkMap cut = m;
        QVERIFY(!mx::clampToLimits(cut));            // nothing left for the model's cut
    }

    void moreThanTheLimit()
    {
        auto A = node(QStringLiteral("Alice"));
        A->start();
        const int extraUsers = 40;
        QStringList ids;
        for (int i = 0; i < mx::kMapMaxNodes + extraUsers; ++i) {
            Stranger s;
            QVERIFY(s.make(A->profile + QStringLiteral("/stranger")));
            A->plugin->topicForTest(QString::fromLatin1(kTopicPresence), s.presence(QStringLiteral("u%1_00000").arg(i), i + 1, {}, {{QStringLiteral("pi"), 3600}}));
            ids << s.id.userId();
        }
        mx::UserRef least;
        least.net = mx::Net::Overlay;
        least.id = ids.first();
        A->plugin->setHotlist({least});
        QElapsedTimer t;
        t.start();
        const mx::NetworkMap m = A->plugin->networkMap();
        const qint64 ms = t.elapsed();
        qInfo("a map of %lld nodes: %lld ms", qlonglong(m.nodes.size()), ms);
        QVERIFY(ms < 5000);                          // only a hang: the time is printed above (measured, not judged here)
        QCOMPARE(m.nodes.size(), mx::kMapMaxNodes);
        QCOMPARE(m.nodesLeftOut, extraUsers + int(ofKind(m, om::Kind::Room).size()));
        QVERIFY(!userIn(m, ids.first()).id.isEmpty());        // the fewest files, but on the Hotlist
        QVERIFY(userIn(m, ids.at(1)).id.isEmpty());
        QVERIFY(!userIn(m, ids.last()).id.isEmpty());
        QCOMPARE(A->plugin->networkMap(), m);        // nothing changed: the same map
    }

    // [maps-3] the rooms: the 40 largest, and those joined beside them however small
    void theLargestRooms()
    {
        auto A = node(QStringLiteral("Alice"));
        A->start();
        A->chat->joinRoom(QStringLiteral("Tiny Room"));
        Stranger s;
        QVERIFY(s.make(A->profile + QStringLiteral("/stranger")));
        for (int i = 0; i < 45; ++i) {
            const QString title = QStringLiteral("room %1").arg(QString::number(i).rightJustified(2, QLatin1Char('0')));
            A->plugin->topicForTest(QString::fromLatin1(kTopicRooms), s.envelope(kTopicRooms, {{QStringLiteral("t"), QStringLiteral("room")}, {QStringLiteral("room"), title},
                                                                                              {QStringLiteral("title"), title}, {QStringLiteral("users"), 100 + i}}));
        }
        // what the map must have: from the list of rooms (the largest first, with the rooms OctoMX knows by itself), the 40
        // largest that are not joined and every joined one
        const QList<mx::ChatRoomInfo> all = A->plugin->roomList();
        QVERIFY(all.size() >= 46);
        QStringList wanted;
        for (const mx::ChatRoomInfo &r : all)
            if (r.id == QLatin1String("tiny room") || wanted.size() < 40) wanted << QStringLiteral("room:") + r.id;
        QStringList got;
        for (const mx::MapNode &n : ofKind(A->plugin->networkMap(), om::Kind::Room)) got << n.id;
        QCOMPARE(got, wanted);
        QCOMPARE(got.size(), 41);
        QCOMPARE(got.at(39), QStringLiteral("room:room 05"));   // the 40th largest; room 04 and smaller are left out
        QCOMPARE(got.last(), QStringLiteral("room:tiny room"));
    }

    // hidden over I2P: the hidden identity, its links and what it hears; no open address and nothing of the open identity
    void hiddenShowsNothingOpen()
    {
        FakeSam sam;
        std::unique_ptr<mx::I2p> i2p;
        auto H = node(QStringLiteral("Alice"), false, overI2p(sam, i2p));
        OverlayTimings t;
        t.identityGapMaxMs = 0;
        H->plugin->setTimings(t);
        H->start();                                  // openly first
        const mx::UserRef open = H->me();
        auto B = node(QStringLiteral("Bob"));
        B->start();
        QVERIFY(link(*H, *B));
        QVERIFY(waitFor([&] { return counted(H->plugin, om::Message::Presence, true) > 0; }, 10000));
        H->settings.setValue(QString(mx::keys::i2p::OverlayMode), QStringLiteral("only"));
        QVERIFY(waitFor([&] { return H->me().id != open.id && H->plugin->node() && !H->plugin->node()->i2pAddress().isEmpty(); }, 20000));

        mx::NetworkMap m = H->plugin->networkMap();
        QVERIFY(figures(m));
        QCOMPARE(figures(m)->hidden, true);
        QCOMPARE(figures(m)->you, H->me().name);
        QVERIFY(!figures(m)->you.contains(QLatin1String("Alice")));
        QVERIFY(ofKind(m, om::Kind::User).isEmpty() && ofKind(m, om::Kind::Connecting).isEmpty());   // Bob was a link of the open one
        // its messages are counted apart, and there are no searches and no hash links
        QSet<int> hiddenKeys, keys;
        for (const om::Message k : {om::Message::Presence, om::Message::RoomList, om::Message::Rooms, om::Message::Relayed})
            for (const bool out : {false, true}) hiddenKeys << int(om::counterOf(k, out, true));
        for (const mx::MapCounter &c : H->plugin->mapCounters()) {
            keys << c.key;
            QCOMPARE(c.value, 0);
        }
        QCOMPARE(keys, hiddenKeys);
        // somebody who uses both tells an open address beside the I2P one; another one only an open one
        const QString inside = QString(52, QLatin1Char('a')) + QStringLiteral(".b32.i2p");
        Stranger both, only;
        QVERIFY(both.make(H->profile + QStringLiteral("/s1")) && only.make(H->profile + QStringLiteral("/s2")));
        H->plugin->topicForTest(QString::fromLatin1(kTopicPresence), both.presence(QStringLiteral("Both_00001"), 5, {QStringLiteral("192.0.2.5:6699"), inside}));
        H->plugin->topicForTest(QString::fromLatin1(kTopicPresence), only.presence(QStringLiteral("Open_00002"), 5, {QStringLiteral("192.0.2.6:6699")}));
        m = H->plugin->networkMap();
        QCOMPARE(userIn(m, both.id.userId()).address, inside);
        QCOMPARE(userIn(m, only.id.userId()).address, QString());
        QCOMPARE(counted(H->plugin, om::Message::Presence, false, true), 2);
        for (const mx::MapNode &n : m.nodes) {
            QVERIFY2(n.address.isEmpty() || I2pNode::isI2pAddress(n.address), qPrintable(n.address));
            const om::Node &d = oct(n);
            for (const QString &v : {n.name, d.userId, d.program, d.line, d.topic})
                QVERIFY2(!v.contains(QLatin1String("192.0.2.")) && !v.contains(open.id), qPrintable(v));
        }
        // a link inside I2P
        std::unique_ptr<mx::I2p> i2p2;
        auto G = node(QStringLiteral("Gina"), false, overI2p(sam, i2p2, QStringLiteral("only")));
        G->plugin->setTimings(t);
        G->plugin->start();
        QVERIFY(waitFor([&] { return !G->plugin->node()->i2pAddress().isEmpty(); }, 15000));
        G->plugin->connectPeer(H->plugin->node()->i2pAddress());
        QVERIFY(waitFor([&] { return linked(userIn(H->plugin->networkMap(), G->me().id)); }, 20000));
        const mx::MapNode g = userIn(H->plugin->networkMap(), G->me().id);
        QCOMPARE(oct(g).link, om::Link::I2p);
        QCOMPARE(oct(g).inbound, true);
        QVERIFY2(I2pNode::isI2pAddress(g.address), qPrintable(g.address));
        QCOMPARE(oct(g).onlineSince, 0);             // a hidden user does not tell it
        // and back: the open identity's map has nothing of the hidden one's
        H->settings.setValue(QString(mx::keys::i2p::OverlayMode), QStringLiteral("off"));
        QVERIFY(waitFor([&] { return H->me().id == open.id && figures(H->plugin->networkMap()); }, 20000));
        QVERIFY(userIn(H->plugin->networkMap(), G->me().id).id.isEmpty());
        QCOMPARE(H->plugin->mapCounters().size(), 12);
        G.reset();
        H.reset();
    }

    // [maps-review] a double click on a room of the map enters it by the map's NAME (view_octomx.cpp openRoom():
    // enterRoom(n.name) -> ChatPage::join(name) -> joinRoom(name)). The name went through mapText(), which drops the
    // marks U+200E, U+200F and U+061C that the overlay's own cleanText() keeps in a room's title and id; so the name joins
    // another room (a new one, or one somebody made under that name). What should hold: the room joined from the map is
    // the room clicked (the id says it). FAILS at 5bec33fc
    // [maps-618] the node carries the room's id exactly (om::roomNodeId()); the view joins by om::roomIdOf(node), not by
    // the name. What the view hands to ChatPage::join() is byte for byte the room's id, and joining it joins that room
    void reviewTheRoomClickedIsTheRoomJoined()
    {
        auto A = node(QStringLiteral("Alice"));
        A->start();
        Stranger s;
        QVERIFY(s.make(A->profile + QStringLiteral("/stranger")));
        const QString title = QStringLiteral("Mu\u200Esic"), id = normaliseRoomName(title);
        A->plugin->topicForTest(QString::fromLatin1(kTopicRooms), s.envelope(kTopicRooms, {{QStringLiteral("t"), QStringLiteral("room")}, {QStringLiteral("room"), id},
                                                                                          {QStringLiteral("title"), title}, {QStringLiteral("users"), 500}}));
        mx::MapNode clicked;
        const mx::NetworkMap map = A->plugin->networkMap();
        for (const mx::MapNode &n : ofKind(map, om::Kind::Room))
            if (om::roomIdOf(n) == id) clicked = n;
        QVERIFY(!clicked.id.isEmpty());
        QCOMPARE(mx::mapText(clicked.id), clicked.id);   // safe text
        qInfo("map name %s, node %s, joined as %s, the room's id %s", qPrintable(clicked.name), qPrintable(clicked.id),
              qPrintable(om::roomIdOf(clicked).toUtf8().toHex()), qPrintable(id.toUtf8().toHex()));
        QCOMPARE(om::roomIdOf(clicked).toUtf8(), id.toUtf8());
        QCOMPARE(normaliseRoomName(om::roomIdOf(clicked).trimmed()), id);   // what ChatPage::join() and joinRoom() make of it
        A->plugin->joinRoom(om::roomIdOf(clicked));
        QVERIFY(waitFor([&] {
            const mx::NetworkMap m = A->plugin->networkMap();
            for (const mx::MapNode &n : ofKind(m, om::Kind::Room))
                if (n.id == clicked.id) return oct(n).joined;
            return false;
        }));
        int rooms = 0;
        const mx::NetworkMap after = A->plugin->networkMap();
        for (const mx::MapNode &n : ofKind(after, om::Kind::Room)) rooms += oct(n).joined ? 1 : 0;
        QCOMPARE(rooms, 1);   // that room, no new one
    }

    // [maps-618] the encoding of a room's id in its node: exact for every id (direction marks, a line separator, a C1
    // control, "/", a half of a pair, 64 units of 4-byte emoji), safe text within kMapTextMax, readable for plain ids;
    // and end to end for the ids the overlay can have
    void aRoomsNodeCarriesItsIdExactly()
    {
        QString emoji;
        for (int i = 0; i < 32; ++i) emoji += QStringLiteral("\U0001F3B5");
        const QStringList ids{QStringLiteral("music"), QStringLiteral("tiny room"), QStringLiteral("a/b"), QStringLiteral("~tilde"),
                              QStringLiteral("mu\u200Esic"), QStringLiteral("a\u2028b"), QStringLiteral("c\u0085d\u0080"), QStringLiteral("\u202Eevil"),
                              emoji, emoji.left(63) + QStringLiteral("x"), QString(QChar(0xD83C)), QString(64, QChar(0xFFFF)), QString()};
        for (const QString &id : ids) {
            mx::MapNode n;
            n.id = om::roomNodeId(id);
            QVERIFY2(n.id.size() <= mx::kMapTextMax, qPrintable(QString::number(n.id.size())));
            QCOMPARE(mx::mapText(n.id), n.id);
            for (const QChar c : n.id) QVERIFY(c.unicode() >= 0x20 && c.unicode() <= 0x7E);
            QCOMPARE(om::roomIdOf(n), id);
            QCOMPARE(om::roomIdOf(n).size(), id.size());
            mx::NetworkMap m;
            m.nodes << n;
            QVERIFY(!mx::clampToLimits(m));   // nothing to cut
        }
        QCOMPARE(om::roomNodeId(QStringLiteral("tiny room")), QStringLiteral("room:tiny room"));
        QCOMPARE(om::roomNodeId(emoji).size(), 177);   // the longest: 64 units
        mx::MapNode user;
        user.id = QStringLiteral("user:") + QString(64, QLatin1Char('a'));
        QCOMPARE(om::roomIdOf(user), QString());
        // end to end: rooms other users announce, with ids the overlay keeps (cleanText(): C1 and U+200E stay)
        auto A = node(QStringLiteral("Alice"));
        A->start();
        Stranger s;
        QVERIFY(s.make(A->profile + QStringLiteral("/stranger")));
        const QStringList titles{QStringLiteral("Mu\u200Esic"), QStringLiteral("a/b"), QStringLiteral("c\u0080d"), emoji, QStringLiteral("x") + emoji};
        for (const QString &title : titles) {
            const QString id = normaliseRoomName(title);
            A->plugin->topicForTest(QString::fromLatin1(kTopicRooms), s.envelope(kTopicRooms, {{QStringLiteral("t"), QStringLiteral("room")}, {QStringLiteral("room"), id},
                                                                                              {QStringLiteral("title"), title}, {QStringLiteral("users"), 400}}));
        }
        const mx::NetworkMap map = A->plugin->networkMap();
        QStringList got;
        for (const mx::MapNode &n : ofKind(map, om::Kind::Room)) got << om::roomIdOf(n);
        for (const mx::ChatRoomInfo &r : A->plugin->roomList()) QVERIFY2(got.contains(r.id), qPrintable(r.id.toUtf8().toHex()));
        for (const QString &title : titles) QVERIFY2(got.contains(normaliseRoomName(title)), qPrintable(title.toUtf8().toHex()));
    }
};

QTEST_GUILESS_MAIN(TstOctomxMap)
#include "tst_octomx_map.moc"
