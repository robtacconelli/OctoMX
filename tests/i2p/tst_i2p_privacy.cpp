// SPDX-License-Identifier: GPL-3.0-or-later
// [i2p-1] What the open side may learn about the hidden one: nothing. The engine and the real plugins
// (BitTorrent, HTTP, the OctoMX network) on a fake SAM bridge; every case is one a review found open.
#include <QtCore/QElapsedTimer>
#include <QtCore/QProcess>

#include "engine_env.h"
#include "fake_sam.h"
#include "net_record.h"

#include "bt_plugin.h"
#include "bt_plugin_impl.h"
#include "core/diag/diagnostics_manager.h"
#include "core/network_manager.h"
#include "core/real_core.h"
#include "http_plugin.h"
#include "i2p_node.h"
#include "mx/i2p.h"
#include "overlay_plugin.h"
#include "overlay_plugin_impl.h"

#include <libtorrent/bencode.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/load_torrent.hpp>

using namespace mx;
using namespace mx::etest;
using i2ptest::FakeSam;
using mx::ovl::OverlayPlugin;

namespace {
// a web server: answers by path, records what it was asked
struct Web {
    QTcpServer server;
    QHash<QString, QByteArray> pages;       // path -> body
    QHash<QString, QString> redirects;      // path with query -> location
    QStringList asked;
    Web()
    {
        server.listen(QHostAddress::LocalHost);
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                QObject::connect(s, &QTcpSocket::readyRead, s, [this, s] {
                    const QByteArray q = s->property("q").toByteArray() + s->readAll();
                    s->setProperty("q", q);
                    if (!q.contains("\r\n\r\n")) return;
                    const bool head = q.startsWith("HEAD");
                    const QString path = QString::fromLatin1(q.split(' ').value(1));
                    asked << path;
                    QByteArray a;
                    if (redirects.contains(path)) a = "HTTP/1.1 302 Found\r\nLocation: " + redirects.value(path).toLatin1() + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                    else if (pages.contains(path.section(QLatin1Char('?'), 0, 0))) {
                        const QByteArray b = pages.value(path.section(QLatin1Char('?'), 0, 0));
                        a = "HTTP/1.1 200 OK\r\nContent-Type: application/x-bittorrent\r\nContent-Length: " + QByteArray::number(b.size()) + "\r\nConnection: close\r\n\r\n" + (head ? QByteArray() : b);
                    } else a = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                    s->write(a);
                    s->disconnectFromHost();
                });
                QObject::connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });
    }
    QString url(const QString &path) const { return QStringLiteral("http://127.0.0.1:%1%2").arg(server.serverPort()).arg(path); }
};

QByteArray torrentOf(const QString &file, const QString &tracker, QString *id)
{
    lt::create_torrent ct(lt::list_files(QDir::toNativeSeparators(file).toStdString()), 32768, lt::create_torrent::v1_only);
    lt::set_piece_hashes(ct, QDir::toNativeSeparators(QFileInfo(file).absolutePath()).toStdString());
    if (!tracker.isEmpty()) ct.add_tracker(tracker.toStdString());
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), ct.generate());
    lt::error_code ec;
    const auto atp = lt::load_torrent_buffer(out, ec, lt::load_torrent_limits{});
    *id = QString::fromLatin1(QByteArray(atp.ti->info_hashes().v1.data(), 20).toHex());
    return QByteArray(out.data(), int(out.size()));
}
void writeFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
}

// the engine with the real BitTorrent and HTTP plugins; eD2k is a recorder
struct World {
    Env env;
    std::unique_ptr<I2p> i2p;
    std::unique_ptr<NetworkPlugin> bt, http;
    TestPlugin *ed2k;
    TorrentBackend *be = nullptr;
    QString sam;
    explicit World(const QString &name, const QString &samAddress) : env(name, true), sam(samAddress)
    {
        for (const auto &k : {QString(keys::bt::Dht), QString(keys::bt::Lsd), QString(keys::connection::Upnp), QString(keys::connection::NatPmp), QString(keys::connection::Ipv6)})
            env.settings.setValue(k, false);
        env.settings.setValue(QString(keys::connection::BindInterface), QStringLiteral("127.0.0.1"));
        env.settings.setValue(QString(keys::bt::ListenPort), 0);
        env.settings.setValue(QString(keys::bt::ExtraTrackers), QStringList());
        env.settings.setValue(QString(keys::bt::SeedRatioLimit), 0.0);
        env.settings.setValue(QString(keys::i2p::Trackers), QStringList());
        env.settings.setValue(QString(keys::i2p::Enabled), true);
        env.settings.setValue(QString(keys::i2p::OwnRouter), sam);
        ed2k = env.addPlugin(Net::ED2K, NetworkPlugin::CanFindSources | NetworkPlugin::CanFetchRanges | NetworkPlugin::CanSearch | NetworkPlugin::CanHashLinks);
    }
    ~World() { down(); }
    int switchMinMs = 0, switchMaxMs = 0;
    QStringList notices;   // what the engine told the user, from its start on
    void up(bool engine = true)
    {
        i2p = std::make_unique<I2p>(&env.settings, env.root);
        i2p->setActive(true);
        bt.reset(createBitTorrentPlugin());
        http.reset(createHttpPlugin());
        for (NetworkPlugin *p : {bt.get(), http.get()}) {
            PluginContext c;
            c.settings = &env.settings;
            c.profileDir = env.root;
            c.dataDir = env.root + (p == bt.get() ? QStringLiteral("/bt") : QStringLiteral("/http"));
            c.i2p = i2p.get();
            c.library = env.library.get();
            p->init(c);
            p->start();
        }
        be = dynamic_cast<TorrentBackend *>(bt.get());
        static_cast<bt::BtPlugin *>(bt.get())->setI2pSwitchDelay(switchMinMs, switchMaxMs);
        if (!engine) return;
        EngineContext ctx;
        ctx.settings = &env.settings;
        ctx.db = env.db.get();
        ctx.library = env.library.get();
        ctx.uploads = env.uploads.get();
        ctx.plugins = {ed2k, bt.get(), http.get()};
        ctx.torrents = be;
        ctx.torrentPlugin = bt.get();
        ctx.profileDir = env.root;
        env.engine = std::make_unique<DownloadEngine>(ctx);
        env.engine->setTuning(env.tuning);
        if (!env.libraryStarted) { env.library->start(); env.libraryStarted = true; }
        QObject::connect(env.engine.get(), &TransferService::downloadNotice, env.engine.get(), [this](const QString &, const QString &text) { notices << text; });
        env.engine->start();
    }
    void down()
    {
        env.engineDown(true);
        if (bt) bt->stop();
        bt.reset();
        http.reset();
        i2p.reset();
        be = nullptr;
    }
    QString only(const QString &uri, int mode = int(I2pMode::Only))
    {
        DownloadRequest r;
        r.uri = uri;
        r.i2pMode = mode;
        return env.engine->download(r);
    }
};

// somebody inside I2P, driven by hand
struct WirePeer {
    SimpleSettings s;
    std::unique_ptr<I2p> i2p;
    std::unique_ptr<ovl::I2pNode> node;
    ovl::Identity id;
    QList<QJsonObject> got;
    QStringList topics;                     // "<topic> <type>" of every topic message
    QList<QJsonObject> bodies;              // and their bodies
    QString linked;                         // the node id of the other side
    explicit WirePeer(FakeSam &sam, const QString &dir)
    {
        s.setValue(QString(keys::i2p::Enabled), true);
        s.setValue(QString(keys::i2p::OwnRouter), sam.address());
        i2p = std::make_unique<I2p>(&s, dir);
        i2p->setActive(true);
        id.loadOrCreate(dir + QStringLiteral("/id"));
        node = std::make_unique<ovl::I2pNode>(i2p.get());
        QObject::connect(node.get(), &ovl::RatsNode::bytesReceived, node.get(), [this](const QString &from, const QString &, const QByteArray &b) {
            QJsonObject o;
            if (!ovl::decodeControl(b, &o)) return;
            if (o.value(QStringLiteral("t")).toString() == QLatin1String("ping"))
                return send(from, {{QStringLiteral("t"), QStringLiteral("pong")}, {QStringLiteral("v"), 1}});
            got << o;
        });
        QObject::connect(node.get(), &ovl::RatsNode::topicMessage, node.get(), [this](const QString &topic, const QString &, const QByteArray &d) {
            // 'S', version, the user's key (32 bytes), the signature (64): the body follows (a '{' in the key or the
            // signature must not be taken for its start)
            const QJsonObject o = QJsonDocument::fromJson(d.mid(98)).object();
            topics << topic + QLatin1Char(' ') + o.value(QStringLiteral("t")).toString();
            bodies << o;
        });
        ovl::RatsNodeConfig c;
        c.protocol = QString::fromLatin1(ovl::kOverlayProtocol);
        c.dht = c.mdns = c.reconnect = c.pex = false;
        c.channels = {QStringLiteral("mx"), QStringLiteral("mxd")};
        c.dataDir = dir;
        node->start(c);
        for (const char *t : {"mx/presence", "mx/rooms", "mx/search", "mx/relay", "mx/hashlinks"}) node->subscribe(QString::fromLatin1(t));
    }
    void send(const QString &to, const QJsonObject &o) { node->sendBytes(to, QStringLiteral("mx"), ovl::encodeControl(o)); }
    void hello(const QString &to)
    {
        const qint64 ts = QDateTime::currentMSecsSinceEpoch();
        const QString x = QString::fromLatin1(id.boxPublicKey().toHex()), name = QStringLiteral("Wire_00000");
        const QByteArray sign = QStringLiteral("hello\n%1\n%2\n%3\n%4").arg(node->nodeId(), x, name).arg(ts).toUtf8();
        send(to, {{QStringLiteral("t"), QStringLiteral("hello")}, {QStringLiteral("v"), 1}, {QStringLiteral("user"), id.userId()}, {QStringLiteral("node"), node->nodeId()},
                  {QStringLiteral("x"), x}, {QStringLiteral("name"), name}, {QStringLiteral("ts"), double(ts)}, {QStringLiteral("sig"), QString::fromLatin1(id.sign(sign).toHex())},
                  {QStringLiteral("caps"), QJsonArray{QStringLiteral("pm_ack")}}});
    }
    bool linkTo(OverlayPlugin *p, int ms = 15000)
    {
        if (!QTest::qWaitFor([&] { return p->node() && !p->node()->i2pAddress().isEmpty() && !node->i2pAddress().isEmpty(); }, ms)) return false;
        node->connectTo(p->node()->i2pAddress());   // its node id there is that of its I2P side ("also": not nodeId())
        if (!QTest::qWaitFor([&] { return !node->peers().isEmpty(); }, ms)) return false;
        linked = node->peers().first().id;
        const QString to = linked;
        hello(to);
        return QTest::qWaitFor([&] { return p->connectedUsers() == 1; }, ms);
    }
    // the answers to every question somebody can ask, without what must differ (ids, times, names)
    QStringList ask(OverlayPlugin *)
    {
        const QString to = linked;
        got.clear();
        auto q = [&](QJsonObject o) { o.insert(QStringLiteral("v"), 1); o.insert(QStringLiteral("rid"), QStringLiteral("00000000000000aa")); send(to, o); };
        q({{QStringLiteral("t"), QStringLiteral("whois_req")}});
        q({{QStringLiteral("t"), QStringLiteral("browse_req")}});
        q({{QStringLiteral("t"), QStringLiteral("probe")}, {QStringLiteral("nonce"), QStringLiteral("aa")}});
        q({{QStringLiteral("t"), QStringLiteral("get_open")}, {QStringLiteral("sid"), 1}, {QStringLiteral("size"), 100}, {QStringLiteral("h"), QJsonObject{{QStringLiteral("sha1"), QString(40, QLatin1Char('a'))}}}});
        static int n = 0;
        q({{QStringLiteral("t"), QStringLiteral("pm")}, {QStringLiteral("id"), QStringLiteral("%1").arg(++n, 16, 16, QLatin1Char('b'))},
           {QStringLiteral("ts"), double(QDateTime::currentMSecsSinceEpoch())}, {QStringLiteral("name"), QStringLiteral("Wire_00000")}, {QStringLiteral("text"), QStringLiteral("hi")}});
        QTest::qWait(3000);
        QStringList out;
        for (QJsonObject o : std::as_const(got)) {
            if (o.value(QStringLiteral("t")).toString() == QLatin1String("hello")) continue;
            for (const char *k : {"id", "ts", "rid", "name", "online"}) o.remove(QString::fromLatin1(k));
            out << QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
        }
        out.sort();
        return out;
    }
    // round 2, R3: times the hidden user sent that are not rounded to 30 s
    QStringList unrounded() const
    {
        QStringList out;
        for (const QList<QJsonObject> *l : {&got, &bodies})
            for (const QJsonObject &o : *l) {
                const qint64 ts = qint64(o.value(QStringLiteral("ts")).toDouble());
                const QString t = o.value(QStringLiteral("t")).toString();
                if (ts > 0 && ts % 30000 != 0 && t != QLatin1String("pong")) out << QStringLiteral("%1 %2").arg(t).arg(ts);
            }
        return out;
    }
    // what the hello and the presence tell of the user: all of it, but for keys, addresses, names and times
    QStringList told() const
    {
        QStringList out;
        auto keep = [&out](const QString &what, QJsonObject o) {
            for (const char *k : {"user", "node", "x", "name", "ts", "sig", "addrs", "id", "pub"}) o.remove(QString::fromLatin1(k));
            out << what + QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
        };
        for (const QJsonObject &o : got)
            if (o.value(QStringLiteral("t")).toString() == QLatin1String("hello")) keep(QStringLiteral("hello "), o);
        for (const QJsonObject &o : bodies)
            if (o.value(QStringLiteral("t")).toString() == QLatin1String("presence")) { keep(QStringLiteral("presence "), o); break; }
        return out;
    }
};

struct HiddenCore {
    QString dir;
    std::unique_ptr<RealCore> core;
    OverlayPlugin *ovl = nullptr;
    explicit HiddenCore(const QString &d, FakeSam *sam, const QVariantMap &more = {}, const QString &mode = QStringLiteral("only"), bool gap = false,
                        qint64 clockSkewMs = 0) : dir(d)
    {
        QDir().mkpath(dir);
        QVariantMap s{{QStringLiteral("i2p/enabled"), sam != nullptr}, {QStringLiteral("i2p/ownRouter"), sam ? sam->address() : QString()}, {QStringLiteral("i2p/trackers"), QStringList()},
                      {QStringLiteral("i2p/overlayMode"), mode}, {QStringLiteral("identity/screenName"), QStringLiteral("Alice_00000")},
                      {QStringLiteral("updates/mode"), QStringLiteral("off")}, {QStringLiteral("connection/randomizePorts"), true}};
        for (auto it = more.cbegin(); it != more.cend(); ++it) s.insert(it.key(), it.value());
        writeFile(dir + QStringLiteral("/settings.json"), QJsonDocument(QJsonObject::fromVariantMap(s)).toJson());
        ovl = static_cast<OverlayPlugin *>(createOverlayPlugin());
        OverlayPlugin::TestOptions o;
        o.dht = o.mdns = o.pex = o.reconnect = false;
        o.clockSkewMs = clockSkewMs;
        ovl->setTestOptions(o);
        ovl::OverlayTimings t;
        if (!gap) t.identityGapMaxMs = 0;
        t.presenceMs = 3000;   // the first one may go before the other's subscription has arrived
        ovl->setTimings(t);
        core = std::make_unique<RealCore>(dir, QList<NetworkPlugin *>{ovl});
        core->start();
    }
    ~HiddenCore() { core->shutdown(); core.reset(); ovl::RatsNode::waitAllStopped(5000); }
};
} // namespace

#ifdef Q_OS_LINUX
// a UDP socket of this process bound to the port (on any address)
bool udpBoundHere(quint16 port)
{
    QFile f(QStringLiteral("/proc/net/udp"));
    if (!f.open(QIODevice::ReadOnly)) return false;
    QSet<QString> inodes;
    for (const QByteArray &line : f.readAll().split('\n')) {
        const QList<QByteArray> w = line.simplified().split(' ');
        if (w.size() > 9 && w.at(1).endsWith(':' + QByteArray::number(port, 16).toUpper().rightJustified(4, '0'))) inodes << QString::fromLatin1(w.at(9));
    }
    for (const QFileInfo &fd : QDir(QStringLiteral("/proc/self/fd")).entryInfoList(QDir::System | QDir::Files | QDir::NoDotAndDotDot))
        for (const QString &i : std::as_const(inodes))
            if (fd.symLinkTarget().endsWith(QStringLiteral("socket:[%1]").arg(i))) return true;
    return false;
}
#endif

class TstI2pPrivacy : public QObject {
    Q_OBJECT
    QString fresh(const QString &n) { const QString d = testRoot() + QStringLiteral("/i2p-privacy-") + n; QDir(d).removeRecursively(); QDir().mkpath(d); return d; }
private slots:
    void initTestCase()
    {
        registerMetaTypes();
        netrecord::hold() = true;
    }

    // 1: a web link that turns out to be a torrent
    void webLinkThatIsATorrent()
    {
        FakeSam sam;
        Web site, tracker;
        World w(QStringLiteral("p1"), sam.address());
        writeFile(w.env.root + QStringLiteral("/seed/bbb.bin"), randomBytes(200000, 1));
        QString id;
        site.pages.insert(QStringLiteral("/x.torrent"), torrentOf(w.env.root + QStringLiteral("/seed/bbb.bin"), tracker.url(QStringLiteral("/announce")), &id));
        site.redirects.insert(QStringLiteral("/dl?id=5"), site.url(QStringLiteral("/x.torrent")));
        w.up();
        for (const char *link : {"/dl?id=5", "/x.torrent?passkey=abc", "/x.torrent"})
            QVERIFY2(w.only(site.url(QString::fromLatin1(link))).isEmpty(), link);
        // the same as the default of new torrents
        w.env.settings.setValue(QString(keys::i2p::TorrentMode), QStringLiteral("only"));
        QVERIFY(w.only(site.url(QStringLiteral("/dl?id=5")), -1).isEmpty());
        QTest::qWait(2500);
        QCOMPARE(site.asked, QStringList());
        // a file of a search result (its hash is known, so it is no torrent) that is one all the same: it stops there
        DownloadRequest r;
        r.uri = site.url(QStringLiteral("/dl?id=5"));
        r.hashes.sha1 = QByteArray(20, 'a');
        w.env.engine->download(r);
        QTest::qWait(6000);
        QCOMPARE(tracker.asked, QStringList());
        QVERIFY2(w.be->torrents().isEmpty(), "a torrent was started");
        const QList<TransferInfo> l = w.env.engine->downloads();
        QCOMPARE(l.size(), 1);
        QVERIFY2(l.first().state == TransferState::Error, qPrintable(l.first().statusText + site.asked.join(QLatin1Char(' '))));
    }

    // 2, 3, 6: the hidden identity neither searches nor downloads, and continues nothing of the open one
    void hiddenIdentityAsksForNoFiles()
    {
        FakeSam sam;
        WirePeer peer(sam, fresh(QStringLiteral("p2-peer")));
        HiddenCore c(fresh(QStringLiteral("p2")), &sam);
        QVERIFY(peer.linkTo(c.ovl));
        // a download with a source the open identity found (the peer's user)
        DownloadRequest r;
        r.name = QStringLiteral("bait.bin");
        r.size = 100000;
        r.hashes.sha1 = QByteArray(20, 'b');
        SearchSource src;
        src.net = Net::Overlay;
        src.user.net = Net::Overlay;
        src.user.id = peer.id.userId();
        src.extra.insert(QStringLiteral("node"), peer.node->nodeId());
        r.sources = {src};
        c.core->transfers()->download(r);
        SearchQuery q;
        q.text = QStringLiteral("big buck bunny");
        c.core->search()->startSearch(q);
        FileHashes h;
        h.sha1 = r.hashes.sha1;
        QVERIFY(!c.ovl->openSource(QStringLiteral("x"), h, 100000, src));
        UserRef u;
        u.net = Net::Overlay;
        u.id = peer.id.userId();
        c.core->users()->browse(u);
        c.core->users()->addToHotlist(u);
        QTest::qWait(5000);
        QStringList types;
        for (const QJsonObject &o : std::as_const(peer.got)) types << o.value(QStringLiteral("t")).toString();
        types.removeAll(QStringLiteral("hello"));
        QCOMPARE(types, QStringList());
        QVERIFY2(peer.topics.filter(QStringLiteral("mx/search")).isEmpty() && peer.topics.filter(QStringLiteral("mx/hashlinks")).isEmpty(), qPrintable(peer.topics.join(QLatin1Char(','))));
    }

    // 4, 5: what can be asked has one answer, whatever the user's settings, lists and uploads are
    void hiddenIdentityAnswersAlike()
    {
        FakeSam sam;
        WirePeer a(sam, fresh(QStringLiteral("p4-a"))), b(sam, fresh(QStringLiteral("p4-b")));
        const QString shared = fresh(QStringLiteral("p4-shared"));
        writeFile(shared + QStringLiteral("/bbb.bin"), randomBytes(50000, 4));
        QStringList plain, special, plainTold, specialTold;
        a.got.clear();
        b.got.clear();
        {
            HiddenCore c(fresh(QStringLiteral("p4")), &sam);
            QVERIFY(a.linkTo(c.ovl));
            QTRY_VERIFY_WITH_TIMEOUT(!a.told().filter(QStringLiteral("presence ")).isEmpty(), 15000);
            plainTold = a.told();
            QVERIFY2(a.unrounded().isEmpty(), qPrintable(a.unrounded().join(QLatin1Char(' '))));
            plain = a.ask(c.ovl);
        }
        QVERIFY2(plain.join(QString()).contains(QStringLiteral("pm_ack")), qPrintable(plain.join(QLatin1Char('\n'))));
        {
            HiddenCore c(fresh(QStringLiteral("p4x")), &sam,
                         {{QStringLiteral("messages/allowPrivateMessages"), QStringLiteral("hotlist")}, {QStringLiteral("messages/allowBrowse"), QStringLiteral("nobody")},
                          {QStringLiteral("messages/allowWhois"), false}, {QStringLiteral("transfers/maxUploads"), 17}, {QStringLiteral("identity/connection"), QStringLiteral("FTTH")},
                          {QStringLiteral("messages/autoReply"), true}, {QStringLiteral("messages/autoReplyText"), QStringLiteral("Alice is away")},
                          {QStringLiteral("queue/changeSpeedWhenBusy"), true}});
            c.core->library()->addFolder(shared);
            UserRef u;
            u.net = Net::Overlay;
            u.id = b.id.userId();
            c.core->users()->ignore(u, true);
            QVERIFY(b.linkTo(c.ovl));
            QTRY_VERIFY_WITH_TIMEOUT(!b.told().filter(QStringLiteral("presence ")).isEmpty(), 15000);
            specialTold = b.told();
            special = b.ask(c.ovl);
        }
        QCOMPARE(special, plain);
        QVERIFY2(plainTold.size() == 2, qPrintable(plainTold.join(QLatin1Char('\n'))));
        QCOMPARE(specialTold, plainTold);
        {   // the automatic reply goes to nobody
            HiddenCore c(fresh(QStringLiteral("p4y")), &sam, {{QStringLiteral("messages/autoReply"), true}, {QStringLiteral("messages/autoReplyText"), QStringLiteral("Alice is away")}});
            WirePeer d(sam, fresh(QStringLiteral("p4-d")));
            QVERIFY(d.linkTo(c.ovl));
            QCOMPARE(d.ask(c.ovl), plain);
        }
    }

    // third round, T2: the hidden identity does not tell how far its computer's clock is off: what it sends follows the
    // time of the others, not its own clock
    void hiddenClockNotTold()
    {
        for (const qint64 skew : {qint64(240000), qint64(-240000)}) {
            FakeSam sam;
            WirePeer a(sam, fresh(QStringLiteral("p4c-a")));
            HiddenCore c(fresh(QStringLiteral("p4c")), &sam, {}, QStringLiteral("only"), false, skew);
            QVERIFY(a.linkTo(c.ovl));
            QTRY_VERIFY_WITH_TIMEOUT(!a.told().filter(QStringLiteral("presence ")).isEmpty(), 15000);
            const qint64 real = QDateTime::currentMSecsSinceEpoch();
            QStringList off;
            for (const QList<QJsonObject> *l : {&a.got, &a.bodies})
                for (const QJsonObject &o : *l) {
                    const QString t = o.value(QStringLiteral("t")).toString();
                    const qint64 ts = qint64(o.value(QStringLiteral("ts")).toDouble());
                    if ((t == QLatin1String("hello") || t == QLatin1String("presence")) && (ts < real - 70000 || ts > real + 5000))
                        off << QStringLiteral("%1 %2 s").arg(t).arg((ts - real) / 1000);
                }
            QVERIFY2(off.isEmpty(), qPrintable(QStringLiteral("clock off by %1 s: ").arg(skew / 1000) + off.join(QStringLiteral(", "))));
        }
    }

    // owner's decision: OctoMX over I2P is chat only, also for the usual identity that is "also" there: over its I2P
    // links nothing is searched, browsed, asked about or sent of the files
    void alsoIsChatOnlyOverI2p()
    {
        FakeSam sam;
        WirePeer peer(sam, fresh(QStringLiteral("p4z-peer")));
        const QString shared = fresh(QStringLiteral("p4z-shared"));
        writeFile(shared + QStringLiteral("/bbb.bin"), randomBytes(50000, 6));
        HiddenCore c(fresh(QStringLiteral("p4z")), &sam, {}, QStringLiteral("also"));
        c.core->library()->addFolder(shared);
        QVERIFY(peer.linkTo(c.ovl));
        QStringList types;
        for (const QString &a : peer.ask(c.ovl)) types << QJsonDocument::fromJson(a.toUtf8()).object().value(QStringLiteral("t")).toString();
        QCOMPARE(types, QStringList{QStringLiteral("pm_ack")});
        SearchQuery q;
        q.text = QStringLiteral("big buck bunny");
        c.core->search()->startSearch(q);
        UserRef u;
        u.net = Net::Overlay;
        u.id = peer.id.userId();
        c.core->users()->browse(u);
        QTest::qWait(4000);
        for (const QJsonObject &o : std::as_const(peer.got)) types << o.value(QStringLiteral("t")).toString();
        types.removeAll(QStringLiteral("hello"));
        types.removeAll(QStringLiteral("pm_ack"));
        QCOMPARE(types, QStringList());
        QVERIFY2(peer.topics.filter(QStringLiteral("mx/search")).isEmpty() && peer.topics.filter(QStringLiteral("mx/hashlinks")).isEmpty(), qPrintable(peer.topics.join(QLatin1Char(','))));
    }

    // 7: one identity does not follow the other at once, in both directions
    void identitiesDoNotFollowEachOther()
    {
        FakeSam sam;
        const QString dir = fresh(QStringLiteral("p7"));
        const auto online = [](const HiddenCore &c) { return c.ovl->node() && c.ovl->node()->isRunning(); };
        {
            HiddenCore open(dir, &sam, {}, QStringLiteral("off"), true);
            QTRY_VERIFY(online(open));
            const QString before = open.ovl->localUser().id;
            open.core->settings()->setValue(QString(keys::i2p::OverlayMode), QStringLiteral("only"));
            QTRY_VERIFY(open.ovl->localUser().id != before);
            QTest::qWait(3000);
            QVERIFY2(!online(open), "the hidden identity came online at once");
            QVERIFY2(open.ovl->status().statusText.contains(QStringLiteral("two identities")), qPrintable(open.ovl->status().statusText));
            open.core->settings()->setValue(QString(keys::i2p::OverlayMode), QStringLiteral("off"));   // a change of mind: the open one was the last
            QTRY_VERIFY(online(open));
        }
        {   // the same over a restart, and back
            HiddenCore c(dir, &sam, {}, QStringLiteral("only"), true);
            QTest::qWait(3000);
            QVERIFY(!online(c));
        }
        { HiddenCore c(dir, &sam); QTRY_VERIFY(online(c)); }
        {
            HiddenCore c(dir, &sam, {}, QStringLiteral("off"), true);
            QTest::qWait(3000);
            QVERIFY(!online(c));
        }
    }

    // 8, 10: the change to "only" is quiet, and a record of the open session that survives is not used
    void openRecordThatSurvives()
    {
        FakeSam sam;
        Web tracker;
        World w(QStringLiteral("p8"), sam.address());
        const QString file = w.env.root + QStringLiteral("/seed/a.bin");
        writeFile(file, randomBytes(200000, 2));
        QString id, err;
        const QByteArray t = torrentOf(file, tracker.url(QStringLiteral("/announce")), &id);
        w.up(false);
        // added paused: it never ran openly, so it may become "only" (third round, T1)
        QCOMPARE(w.be->addTorrent(QString(), t, w.env.root + QStringLiteral("/seed"), true, {}, &err), id);
        QTest::qWait(1500);
        const QString from = w.env.root + QStringLiteral("/bt/torrents/"), kept = w.env.root + QStringLiteral("/kept/");
        QDir().mkpath(kept);
        for (const QString &f : QDir(from).entryList({id + QStringLiteral("*")}, QDir::Files)) QFile::copy(from + f, kept + f);
        tracker.asked.clear();
        QVERIFY(w.be->setTorrentI2pMode(id, I2pMode::Only));
        QTest::qWait(2500);
        QCOMPARE(tracker.asked, QStringList());
        w.down();
        for (const QString &f : QDir(kept).entryList(QDir::Files)) QFile::copy(kept + f, from + f);   // as a crash or a locked file leaves it
        w.up(false);
        QTest::qWait(3000);
        QCOMPARE(tracker.asked, QStringList());
        QCOMPARE(w.be->torrentI2pMode(id), I2pMode::Only);
        QCOMPARE(w.be->torrents().count(id), 1);
        QVERIFY(!QFile::exists(from + id + QStringLiteral(".json")));
    }

    // round 2, R2: back from "only" to normal: nobody inside I2P is told that it stopped, the open session starts it
    // only a while later, and the torrents that stay over I2P take a new I2P address
    void onlyBackToNormal()
    {
        FakeSam sam;
        Web tracker;
        World w(QStringLiteral("p8b"), sam.address());
        w.env.settings.setValue(QString(keys::i2p::Trackers), QStringList{sam.tracker()});
        const QString file = w.env.root + QStringLiteral("/seed/c.bin");
        writeFile(file, randomBytes(200000, 5));
        QString id, err;
        const QByteArray t = torrentOf(file, tracker.url(QStringLiteral("/announce")), &id);
        w.switchMinMs = 4000;
        w.switchMaxMs = 4500;
        w.up(false);
        QCOMPARE(w.be->addTorrentI2p(QString(), t, w.env.root + QStringLiteral("/seed"), false, {}, I2pMode::Only, &err), id);
        QTRY_VERIFY_WITH_TIMEOUT(!sam.announces.isEmpty(), 40000);
        QTRY_VERIFY_WITH_TIMEOUT(w.be->snapshot(id).finished, 10000);
        QTest::qWait(1500);
        QSet<QByteArray> before;
        for (const QByteArray &s : sam.sessions()) before << sam.destinationOf(s);
        QVERIFY(!before.isEmpty());
        QCOMPARE(tracker.asked, QStringList());
        sam.announces.clear();
        QElapsedTimer since;
        since.start();
        QVERIFY(w.be->setTorrentI2pMode(id, I2pMode::Off));
        QCOMPARE(w.be->torrentI2pMode(id), I2pMode::Off);
        QTest::qWait(1500);
        QStringList told;
        for (const QUrl &u : std::as_const(sam.announces)) told << u.query();
        QVERIFY2(told.filter(QStringLiteral("event=stopped")).isEmpty(), qPrintable(told.join(QLatin1Char(' '))));
        QVERIFY2(w.be->snapshot(id).statusText.startsWith(QStringLiteral("Starts at")), qPrintable(w.be->snapshot(id).statusText));
        QTRY_VERIFY_WITH_TIMEOUT(!tracker.asked.isEmpty(), 20000);
        QVERIFY2(since.elapsed() >= 3900, qPrintable(QString::number(since.elapsed())));
        for (const QUrl &u : std::as_const(sam.announces)) told << u.query();
        QVERIFY2(told.filter(QStringLiteral("event=stopped")).isEmpty(), qPrintable(told.join(QLatin1Char(' '))));
        // third round, T1 (c): the torrents that stay keep their address (a new one at this moment would only be the old
        // one's successor)
        QTest::qWait(2000);
        for (const QByteArray &s : sam.sessions())
            QVERIFY2(before.contains(sam.destinationOf(s)), "a new I2P address came at the moment of the change");
    }

    // third round, T1 (a, b): only a torrent that never ran openly can become "only": the pieces and the amount left that
    // it showed there could tie it to the I2P address, and through that address to the other "only" torrents
    void onlyIfItNeverRanOpenly()
    {
        FakeSam sam;
        Web tracker;
        World w(QStringLiteral("p8d"), sam.address());
        const QString ran = w.env.root + QStringLiteral("/seed/ran.bin"), never = w.env.root + QStringLiteral("/seed/never.bin");
        writeFile(ran, randomBytes(100000, 9));
        writeFile(never, randomBytes(100000, 10));
        QString ranId, neverId, err;
        const QByteArray tr = torrentOf(ran, tracker.url(QStringLiteral("/announce")), &ranId);
        const QByteArray tn = torrentOf(never, tracker.url(QStringLiteral("/announce")), &neverId);
        w.up(false);
        QCOMPARE(w.be->addTorrent(QString(), tr, w.env.root + QStringLiteral("/seed"), false, {}, &err), ranId);
        QCOMPARE(w.be->addTorrent(QString(), tn, w.env.root + QStringLiteral("/seed"), true, {}, &err), neverId);
        QTRY_VERIFY_WITH_TIMEOUT(!tracker.asked.isEmpty(), 15000);
        QTest::qWait(1500);
        QVERIFY2(!w.be->setTorrentI2pMode(ranId, I2pMode::Only), "a torrent that ran openly became \"only\"");
        QCOMPARE(w.be->torrentI2pMode(ranId), I2pMode::Off);
        QVERIFY(w.be->setTorrentI2pMode(neverId, I2pMode::Only));
        QCOMPARE(w.be->torrentI2pMode(neverId), I2pMode::Only);
        // back to normal and run there: closed from then on, also after a restart
        QVERIFY(w.be->setTorrentI2pMode(neverId, I2pMode::Off));
        QTRY_VERIFY(w.be->torrents().contains(neverId));
        tracker.asked.clear();
        w.be->resumeTorrent(neverId);
        QTRY_VERIFY_WITH_TIMEOUT(!tracker.asked.isEmpty(), 15000);
        QTest::qWait(1500);
        QVERIFY(!w.be->setTorrentI2pMode(neverId, I2pMode::Only));
        w.down();
        w.up(false);
        QTest::qWait(1500);
        QVERIFY(!w.be->setTorrentI2pMode(ranId, I2pMode::Only));
        QCOMPARE(w.be->torrentI2pMode(ranId), I2pMode::Off);
    }

    // fourth round, F1: a torrent counts as run on the normal network from the moment it is resumed there (libtorrent
    // announces at once), and the disk says so before it runs: not only after the next look at its state
    void runsFromTheResume()
    {
        FakeSam sam;
        World w(QStringLiteral("p8e"), sam.address());
        const QString file = w.env.root + QStringLiteral("/seed/r.bin");
        writeFile(file, randomBytes(100000, 11));
        QString id, err;
        const QByteArray t = torrentOf(file, QString(), &id);
        w.up(false);
        QCOMPARE(w.be->addTorrent(QString(), t, w.env.root + QStringLiteral("/seed"), true, {}, &err), id);
        const QString rec = w.env.root + QStringLiteral("/bt/torrents/") + id + QStringLiteral(".json");
        QTRY_VERIFY(QJsonDocument::fromJson(readFile(rec)).object().value(QStringLiteral("notRun")).toBool());
        QTest::qWait(1500);
        w.be->resumeTorrent(id);
        QVERIFY2(!w.be->setTorrentI2pMode(id, I2pMode::Only), "a resumed torrent became \"only\"");
        w.down();   // as a crash right after the resume: the record on the disk is what counts
        QVERIFY2(!QJsonDocument::fromJson(readFile(rec)).object().value(QStringLiteral("notRun")).toBool(), "a resumed torrent still counts as never run");
        w.up(false);
        QTest::qWait(1500);
        QVERIFY(!w.be->setTorrentI2pMode(id, I2pMode::Only));
    }

    // fourth round, F2: a new "only" torrent whose file is in its folder already (removed earlier keeping it, or left by a
    // download on the normal network) does not take it up: nothing of it is counted as there, and the download stops
    // with a word why
    void onlyTakesNothingFromTheDisk()
    {
        FakeSam sam;
        World w(QStringLiteral("p8f"), sam.address());
        const QString file = w.env.root + QStringLiteral("/incoming/k.bin");
        writeFile(file, randomBytes(150000, 12));
        QString tid;
        writeFile(w.env.root + QStringLiteral("/k.torrent"), torrentOf(file, QString(), &tid));
        w.up();
        const QString id = w.only(w.env.root + QStringLiteral("/k.torrent"));
        QVERIFY(!id.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(w.env.info(id).state == TransferState::Paused, 15000);
        QVERIFY2(w.env.info(id).statusText.contains(QStringLiteral("did not come over I2P")), qPrintable(w.env.info(id).statusText));
        QTest::qWait(2000);
        const TorrentSnapshot sn = w.be->snapshot(tid);
        QVERIFY2(sn.totalDone == 0 && !sn.finished, qPrintable(QStringLiteral("%1 bytes there, %2").arg(sn.totalDone).arg(sn.statusText)));
        QCOMPARE(w.be->torrentI2pMode(tid), I2pMode::Only);
        QVERIFY(QFileInfo(file).size() == 150000);   // nothing of it was deleted
    }

    // fourth round, F3: the engine's database says "only", but the session has the torrent open and ran it there: the
    // download follows the session (normal, with a word), it does not show "only" nor end in an error
    void engineFollowsWhenTheSessionRefuses()
    {
        FakeSam sam;
        World w(QStringLiteral("p9b"), sam.address());
        const QString hash = QString(40, QLatin1Char('d'));
        w.up();
        const QString id = w.only(QStringLiteral("magnet:?xt=urn:btih:") + hash);
        QVERIFY(!id.isEmpty());
        QTRY_COMPARE(w.be->torrentI2pMode(hash), I2pMode::Only);
        QTest::qWait(1500);
        w.down();
        // the session alone: back to the normal network, and run there
        w.up(false);
        QTRY_VERIFY(w.be->torrents().contains(hash));
        QVERIFY(w.be->setTorrentI2pMode(hash, I2pMode::Off));
        QTRY_VERIFY(w.be->torrents().contains(hash) && w.be->torrentI2pMode(hash) == I2pMode::Off);
        w.be->resumeTorrent(hash);
        const QString rec = w.env.root + QStringLiteral("/bt/torrents/") + hash + QStringLiteral(".json");
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(rec) && !QJsonDocument::fromJson(readFile(rec)).object().value(QStringLiteral("notRun")).toBool(), 15000);
        QTRY_VERIFY(w.be->snapshot(hash).statusText.contains(QStringLiteral("metadata")));   // it runs there
        w.down();
        w.notices.clear();
        w.up();
        QTest::qWait(2500);
        QCOMPARE(w.be->torrentI2pMode(hash), I2pMode::Off);
        QCOMPARE(w.env.info(id).i2pMode, int(I2pMode::Off));
        QVERIFY2(w.env.info(id).state != TransferState::Error, qPrintable(w.env.info(id).statusText));
        QVERIFY2(w.env.info(id).errorText.isEmpty(), qPrintable(w.env.info(id).errorText));
        QVERIFY2(w.notices.filter(QStringLiteral("normal network")).size() == 1, qPrintable(w.notices.join(QLatin1Char('|'))));
        w.down();
        w.up();   // and the database says so now
        QTest::qWait(2500);
        QCOMPARE(w.env.info(id).i2pMode, int(I2pMode::Off));
    }

    // merge with trk-1: the trackers of a torrent that is only over I2P can be edited, but none outside I2P gets in, not
    // when it runs, not from an edit made before it was added, not from one made before it moved there, not after a restart
    void editedTrackersStayInsideI2p()
    {
        FakeSam sam;
        World w(QStringLiteral("p8g"), sam.address());
        w.env.settings.setValue(QString(keys::i2p::Trackers), QStringList{sam.tracker()});
        QString err;
        const auto torrent = [&](const QString &name, int seed, QString *id) {
            const QString f = w.env.root + QStringLiteral("/seed/") + name;
            writeFile(f, randomBytes(100000, seed));
            return torrentOf(f, QStringLiteral("http://open.example.org/announce"), id);
        };
        QString runId, earlyId, movedId;
        const QByteArray tRun = torrent(QStringLiteral("run.bin"), 21, &runId), tEarly = torrent(QStringLiteral("early.bin"), 22, &earlyId),
                         tMoved = torrent(QStringLiteral("moved.bin"), 23, &movedId);
        const QList<Tracker> mixed{Tracker(QStringLiteral("http://edited.example.com/announce")), Tracker(QStringLiteral("udp://edited.example.net:6969/announce"), 1),
                                   Tracker(QStringLiteral("http://edited.i2p/a"), 2)};
        w.up(false);
        std::unique_ptr<QSignalSpy> told;
        const auto listen = [&] { told = std::make_unique<QSignalSpy>(qobject_cast<TorrentEvents *>(w.be->torrentEvents()), &TorrentEvents::torrentTrackers); };
        listen();
        const auto check = [&](const QString &id, const char *what) {
            told->clear();
            if (!w.be->requestTrackers(id)) return QStringLiteral("%1: not known").arg(QLatin1String(what));
            if (!told->wait(5000)) return QStringLiteral("%1: no answer").arg(QLatin1String(what));
            QStringList urls, outside;
            for (const Tracker &t : told->last().at(1).value<TorrentTrackers>().list) urls << t.url;
            for (const TrackerDiag &t : w.be->torrentDiagnostics(id).trackers) urls << t.url;
            for (const QString &u : std::as_const(urls))
                if (!QUrl(u).host().endsWith(QLatin1String(".i2p"))) outside << u;
            if (!outside.isEmpty()) return QStringLiteral("%1: %2").arg(QLatin1String(what), outside.join(QLatin1Char(' ')));
            return urls.contains(QStringLiteral("http://edited.i2p/a")) ? QString() : QStringLiteral("%1: the edit is lost").arg(QLatin1String(what));
        };
        // edited while it runs there
        QCOMPARE(w.be->addTorrentI2p(QString(), tRun, w.env.root + QStringLiteral("/seed"), false, {}, I2pMode::Only, &err), runId);
        QTRY_VERIFY(w.be->torrents().contains(runId));
        QTest::qWait(1000);
        TorrentTrackers now;
        now.list = {Tracker(sam.tracker())};
        QVERIFY(w.be->editTrackers(runId, trackerEdit(now, now.list + mixed)));
        QTest::qWait(1000);
        QString why = check(runId, "edited while running");
        QVERIFY2(why.isEmpty(), qPrintable(why));
        // edited before it was added, then added only over I2P
        QVERIFY(w.be->editTrackers(earlyId, trackerEdit(TorrentTrackers(), mixed)));
        QCOMPARE(w.be->addTorrentI2p(QString(), tEarly, w.env.root + QStringLiteral("/seed"), false, {}, I2pMode::Only, &err), earlyId);
        QTRY_VERIFY(w.be->torrents().contains(earlyId));
        QTest::qWait(1000);
        why = check(earlyId, "edited before it was added");
        QVERIFY2(why.isEmpty(), qPrintable(why));
        // edited on the normal network (never run there), then moved
        QCOMPARE(w.be->addTorrent(QString(), tMoved, w.env.root + QStringLiteral("/seed"), true, {}, &err), movedId);
        QTRY_VERIFY(w.be->torrents().contains(movedId));
        QTest::qWait(1000);
        QVERIFY(w.be->editTrackers(movedId, trackerEdit(TorrentTrackers(), mixed)));
        QTest::qWait(500);
        QVERIFY(w.be->setTorrentI2pMode(movedId, I2pMode::Only));
        QTRY_VERIFY(w.be->torrents().contains(movedId) && w.be->torrentI2pMode(movedId) == I2pMode::Only);
        QTest::qWait(1500);
        why = check(movedId, "edited, then moved there");
        QVERIFY2(why.isEmpty(), qPrintable(why));
        // and after a restart
        w.down();
        w.up(false);
        listen();
        QTRY_VERIFY(w.be->torrents().contains(runId) && w.be->torrents().contains(earlyId) && w.be->torrents().contains(movedId));
        QTest::qWait(1500);
        for (const QString &id : {runId, earlyId, movedId}) {
            why = check(id, "after a restart");
            QVERIFY2(why.isEmpty(), qPrintable(why));
        }
    }

    // round 2, R6: no tracker name of a torrent that is only over I2P is asked of the system's DNS, and the hidden session
    // takes no tracker outside I2P, also not one that comes later with the same torrent
    void noLookupForHiddenTrackers()
    {
        FakeSam sam;
        World w(QStringLiteral("p8c"), sam.address());
        w.env.settings.setValue(QString(keys::i2p::Trackers), QStringList{sam.tracker()});
        w.env.settings.setValue(QString(keys::bt::DhtBootstrapNodes), QStringList());
        const QString open = w.env.root + QStringLiteral("/seed/open.bin"), hidden = w.env.root + QStringLiteral("/seed/hidden.bin");
        writeFile(open, randomBytes(100000, 7));
        writeFile(hidden, randomBytes(100000, 8));
        QString openId, hiddenId, err;
        const QByteArray to = torrentOf(open, QStringLiteral("http://open.example.org/announce"), &openId);
        const QByteArray th = torrentOf(hidden, QStringLiteral("http://hidden.example.net/announce"), &hiddenId);
        w.up(false);
        QCOMPARE(w.be->addTorrent(QString(), to, w.env.root + QStringLiteral("/seed"), true, {}, &err), openId);
        QCOMPARE(w.be->addTorrentI2p(QString(), th, w.env.root + QStringLiteral("/seed"), true, {}, I2pMode::Only, &err), hiddenId);
        QTRY_VERIFY(w.be->torrents().contains(hiddenId));
        QCOMPARE(w.be->addTorrentI2p(QStringLiteral("magnet:?xt=urn:btih:%1&tr=http://merged.example.com/announce").arg(hiddenId), QByteArray(),
                                     w.env.root + QStringLiteral("/seed"), true, {}, I2pMode::Only, &err), hiddenId);
        QTest::qWait(3000);
        QStringList urls;
        for (const TrackerDiag &t : w.be->torrentDiagnostics(hiddenId).trackers) urls << t.url;
        QVERIFY2(urls.filter(QStringLiteral("example")).isEmpty(), qPrintable(urls.join(QLatin1Char(' '))));
        DiagnosticsManager diag(&w.env.settings, nullptr, nullptr, nullptr, w.env.root);
        diag.setTorrentBackend(w.be);
        const QStringList hosts = diag.hostsToLookUp(w.bt.get());
        QVERIFY2(hosts.contains(QStringLiteral("open.example.org")), qPrintable(hosts.join(QLatin1Char(' '))));
        QVERIFY2(hosts.filter(QStringLiteral(".net")).isEmpty() && hosts.filter(QStringLiteral(".com")).isEmpty(), qPrintable(hosts.join(QLatin1Char(' '))));
    }

    // 9, 11, 12: the engine takes over "only" from the session; a finished torrent can be changed later
    void engineFollowsTheSession()
    {
        FakeSam sam;
        World w(QStringLiteral("p9"), sam.address());
        const QString file = w.env.root + QStringLiteral("/incoming/b.bin");
        writeFile(file, randomBytes(150000, 3));
        QString id, err;
        const QByteArray t = torrentOf(file, QString(), &id);
        writeFile(w.env.root + QStringLiteral("/b.torrent"), t);
        w.up();
        const QString unfinished = w.env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:") + QString(40, QLatin1Char('c')));
        const QString done = w.env.engine->downloadUri(w.env.root + QStringLiteral("/b.torrent"));
        QTRY_VERIFY_WITH_TIMEOUT(w.env.info(done).state == TransferState::Completed || w.env.info(done).state == TransferState::Seeding, 15000);
        // 12: asked for again, now only over I2P
        QSignalSpy note(w.env.engine.get(), &TransferService::downloadNotice);
        w.only(QStringLiteral("magnet:?xt=urn:btih:") + id);
        QTRY_VERIFY(!note.isEmpty());
        QVERIFY2(note.last().at(1).toString().contains(QStringLiteral("not limited to I2P")), qPrintable(note.last().at(1).toString()));
        w.down();
        {   // it never ran openly (as one added paused): only such a torrent can become "only"
            const QString rec = w.env.root + QStringLiteral("/bt/torrents/") + QString(40, QLatin1Char('c')) + QStringLiteral(".json");
            QJsonObject o = QJsonDocument::fromJson(readFile(rec)).object();
            o.insert(QStringLiteral("notRun"), true);
            writeFile(rec, QJsonDocument(o).toJson());
        }
        // the session was changed, the engine's database does not know
        w.up(false);
        QVERIFY(w.be->setTorrentI2pMode(QString(40, QLatin1Char('c')), I2pMode::Only));
        QTest::qWait(1500);
        w.down();
        w.ed2k->findCalls.clear();
        w.up();
        QTest::qWait(2500);
        QCOMPARE(w.env.info(unfinished).i2pMode, int(I2pMode::Only));
        QCOMPARE(w.ed2k->findCalls.size(), 0);
        // 11: finished in an earlier session: it ran openly, so it does not become "only" (third round, T1)
        QCOMPARE(w.env.info(done).i2pMode, int(I2pMode::Off));
        QVERIFY(!w.env.engine->setI2pMode(done, int(I2pMode::Only)));
        QCOMPARE(w.be->torrentI2pMode(id), I2pMode::Off);
        QVERIFY(w.env.info(done).i2pOnlyClosed);
    }

    // 13: with nothing but the hidden identity running nobody on the local network is asked for anything
    void nothingOnTheLocalNetwork()
    {
#ifdef MX_NET_RECORD
        FakeSam sam;
        qputenv("MX_PORT_MAPPING", "1");
        netrecord::clear();
        {
            HiddenCore c(fresh(QStringLiteral("p13")), &sam);
            QTest::qWait(5000);
        }
        qputenv("MX_PORT_MAPPING", "0");
        QStringList other = netrecord::except({sam.port()});
        other.removeAll(QStringLiteral("8.8.8.8:53"));   // a UDP socket "connected" to learn which address is the local one: it sends nothing
        QVERIFY2(other.isEmpty(), qPrintable(other.join(QStringLiteral(", "))));
#else
        QSKIP("no record here");
#endif
    }

    // round 2, R5: started with the open identity (its port forwarded on the router), then changed to the
    // hidden one while running: afterwards nothing is sent on the local network, and nothing listens there
    void nothingOnTheLocalNetworkAfterTheSwitch()
    {
#if defined(MX_NET_RECORD) && defined(Q_OS_LINUX)
        FakeSam sam;
        qputenv("MX_PORT_MAPPING", "1");
        {
            HiddenCore c(fresh(QStringLiteral("p13b")), &sam, {{QStringLiteral("connection/upnp"), true}, {QStringLiteral("connection/natPmp"), true}}, QStringLiteral("off"));
            QTRY_VERIFY_WITH_TIMEOUT(c.ovl->node() && c.ovl->node()->isRunning(), 15000);
            QTest::qWait(3000);
            c.core->settings()->setValue(QString(keys::i2p::OverlayMode), QStringLiteral("only"));
            QTest::qWait(2000);
            netrecord::clear();
            QTest::qWait(8000);
            QStringList other = netrecord::except({sam.port()});
            other.removeAll(QStringLiteral("8.8.8.8:53"));
            QVERIFY2(other.isEmpty(), qPrintable(other.join(QStringLiteral(", "))));
            QVERIFY2(!udpBoundHere(1900), "a socket still hears router announcements on port 1900");
        }
        qputenv("MX_PORT_MAPPING", "0");
#else
        QSKIP("no record here");
#endif
    }

    // 14: the bridge of the router is for the program that started it
    void bridgeIsForItsOwner()
    {
        const QString real = I2p::programPath();
        if (!QFileInfo(real).exists()) QSKIP("no octomx-i2p beside the test");
        // round 2, R1: the kernel lists a connection from 127.0.0.2 and one from 127.0.0.1 with the same ports in an
        // order that changes with the port of the bridge: several routers, so that both orders are met
        for (int round = 0; round < 4; ++round) {
            const QString dir = fresh(QStringLiteral("p14"));
            QProcess r;
            r.setWorkingDirectory(dir);
            r.start(real, {});
            QVERIFY(r.waitForStarted(20000));
            r.write("datadir=.\nreseed.file=none\nnotransit\nntcp2.enabled=true\n\n");
            QByteArray out;
            for (int i = 0; i < 200 && !out.contains("sam "); ++i) { r.waitForReadyRead(100); out += r.readAllStandardOutput(); }
            const quint16 port = out.mid(out.indexOf("sam ") + 4).split('\n').first().trimmed().toUShort();
            QVERIFY(port);
            QTcpSocket s;
            s.connectToHost(QHostAddress::LocalHost, port);
            QVERIFY(s.waitForConnected(5000));
            s.write("HELLO VERSION MIN=3.1 MAX=3.1\n");
            QVERIFY(s.waitForReadyRead(5000));
            QVERIFY(s.readAll().contains("RESULT=OK"));
            auto stranger = [&](const QStringList &more) {
                QProcess other;
                other.start(QCoreApplication::applicationFilePath(), QStringList{QStringLiteral("--sam"), QString::number(port)} + more);
                other.waitForFinished(20000);
                return other.readAllStandardOutput().trimmed();
            };
            QCOMPARE(stranger({}), QByteArray("refused"));
#ifdef Q_OS_LINUX
            // from another loopback address, with the port of this program's own connection
            QCOMPARE(stranger({QStringLiteral("127.0.0.2"), QString::number(s.localPort())}), QByteArray("refused"));
#endif
            r.closeWriteChannel();
            QVERIFY(r.waitForFinished(15000));
        }
    }
};

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (app.arguments().value(1) == QLatin1String("--sam")) {   // another program on this computer
        QTcpSocket s;
        if (app.arguments().size() > 4 && !s.bind(QHostAddress(app.arguments().value(3)), app.arguments().value(4).toUShort())) {
            std::puts("cannot bind");
            return 0;
        }
        s.connectToHost(QHostAddress::LocalHost, app.arguments().value(2).toUShort());
        s.waitForConnected(5000);
        if (app.arguments().size() > 4 && (s.localAddress() != QHostAddress(app.arguments().value(3)) || s.localPort() != app.arguments().value(4).toUShort())) {
            std::printf("not from %s:%s but %s:%u\n", qPrintable(app.arguments().value(3)), qPrintable(app.arguments().value(4)), qPrintable(s.localAddress().toString()), s.localPort());
            return 0;
        }
        s.write("HELLO VERSION MIN=3.1 MAX=3.1\n");
        s.waitForReadyRead(5000);
        std::puts(s.readAll().contains("RESULT=OK") ? "let in" : "refused");
        return 0;
    }
    TstI2pPrivacy t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_i2p_privacy.moc"
