// SPDX-License-Identifier: GPL-3.0-or-later
// [net-2] The connection settings on every network, observed on the wire: a local SOCKS5 / HTTP
// proxy that records what it was asked for and redirects documentation-range addresses (that
// nothing reaches directly) to local servers, canaries that count connections and datagrams per
// source address, and a second loopback address (127.0.0.2) as the "chosen adapter".
//   proxy:   every TCP connection of eD2k, Gnutella, HTTP, the web indexes and the update check
//            arrives through the proxy; eD2k / Gnutella open no UDP socket and do not listen;
//            Kad, the OctoMX network and Rats do not start and say why
//   adapter: every connection and datagram comes from 127.0.0.2, none from 127.0.0.1; a missing
//            adapter: nothing is sent at all
//   manager: the networks stop when the adapter goes, say why, and start again when it is back
#include "net_test_servers.h"
#include "test_support.h"   // tests/ed2k: FileLibrary, SimpleDownloader

#include "ed2k_core.h"
#include "ed2k_plugin.h"
#include "ed2k_plugin_impl.h"
#include "ed2k_upload.h"
#include "gnut_plugin_impl.h"
#include "http_plugin.h"
#include "overlay_plugin.h"
#include "ovl_test_support.h"   // [addr-618] a bare node that listens (FakePeer)
#include "../i2p/fake_sam.h"     // [addr-618] round 3: a user "also over I2P"
#include "web_plugin.h"

#include "core/network_manager.h"
#include "fake_plugin.h"
#include "mx/i2p.h"
#include "mx/net_policy.h"
#include "mx/plugin.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "mx/update_check.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QTemporaryDir>
#include <atomic>
#include <QtNetwork/QHostInfo>
#include <QtNetwork/QNetworkInterface>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QUdpSocket>
#include <QtTest/QtTest>

using namespace mx;
using nettest::Canary;
using nettest::TestProxy;
namespace np = mx::netpolicy;

namespace {

const QString kAdapter = QStringLiteral("127.0.0.2");   // the "VPN" of these tests
const QString kMissing = QStringLiteral("192.0.2.77");  // an address this computer does not have

// the system can look up "localhost" in a few seconds (on some macOS test machines the resolver hangs for every
// name, this one too: the relay then cannot look it up either, which is not what is tested)
bool localhostResolves()
{
    QObject context;   // a late answer, after 5 s, goes nowhere
    bool done = false, ok = false;
    const int id = QHostInfo::lookupHost(QStringLiteral("localhost"), &context, [&](const QHostInfo &hi) {
        done = true;
        ok = hi.error() == QHostInfo::NoError && !hi.addresses().isEmpty();
    });
    if (!QTest::qWaitFor([&] { return done; }, 5000)) QHostInfo::abortHostLookup(id);
    return done && ok;
}

bool haveSecondLoopback()
{
    QUdpSocket u;
    return u.bind(QHostAddress(kAdapter), 0);
}

void useProxy(Settings &s, const TestProxy &p, const QString &type = QStringLiteral("socks5"))
{
    s.setValue(QString(keys::connection::ProxyType), type);
    s.setValue(QString(keys::connection::ProxyHost), QStringLiteral("127.0.0.1"));
    s.setValue(QString(keys::connection::ProxyPort), int(p.port()));
}

PluginContext contextFor(Settings *s, const QString &profile, const char *net)
{
    PluginContext ctx;
    ctx.settings = s;
    ctx.profileDir = profile;
    ctx.dataDir = profile + QLatin1Char('/') + QLatin1String(net);
    QDir().mkpath(ctx.dataDir);
    ctx.screenName = QStringLiteral("NetPolicy_12345");
    ctx.clientName = QStringLiteral("OctoMX");
    ctx.clientVersion = QStringLiteral(MX_VERSION_STRING);
    ctx.coreMapsPorts = true;
    return ctx;
}

// a small HTTP responder on a canary
void serveHello(Canary &c)
{
    c.onData = [](QTcpSocket *s) {
        s->write("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello");
        s->disconnectFromHost();
    };
}

void ed2kSettings(SimpleSettings &s)
{
    s.setValue(QStringLiteral("ed2k/tcpPort"), 0);
    s.setValue(QStringLiteral("ed2k/udpPort"), 0);
    s.setValue(QStringLiteral("ed2k/autoConnect"), true);
    s.setValue(QStringLiteral("ed2k/autoUpdateServerList"), false);
    s.setValue(QStringLiteral("ed2k/allowLan"), true);
    s.setValue(QStringLiteral("ed2k/parallelServerConnects"), 4);
}

void gnutSettings(SimpleSettings &s, const QStringList &hosts)
{
    s.setValue(QStringLiteral("gnutella/enabled"), true);
    s.setValue(QStringLiteral("gnutella/port"), 0);
    s.setValue(QStringLiteral("gnutella/bootstrapHosts"), hosts);
    s.setValue(QStringLiteral("gnutella/autoBootstrap"), false);
    s.setValue(QStringLiteral("gnutella/encryption"), QStringLiteral("disabled"));
}

} // namespace

class TstNetPolicy : public QObject {
    Q_OBJECT
private slots:
    void init() { np::setAdapterResolver({}); }
    void timedOutReplyReadsNothing();   // [pub-618] issue 78's "device not open"
    void cleanup() { np::setAdapterResolver({}); }

    void policyFromSettings();
    void verdictsPerNetwork();
    void relayBindsWebRequests();
    void ed2kThroughProxy();
    void ed2kOnAdapter();
    void gnutellaThroughProxy();
    void gnutellaOnAdapter();
    void kadOffWithProxyAndBoundToAdapter();
    void httpThroughProxyAndAdapter();
    void webAndUpdateCheckThroughProxy();
    void overlayAndRatsWithProxyOrAdapter();
    void managerStopsAndRestartsWithTheAdapter();
    void ed2kObfuscationChoices_data();
    void ed2kObfuscationChoices();
    void proxyNamesAndCredentials();
    void ed2kConnectionPacing();
    void ed2kCompressUploads();
    void announcedAddressesFollowTheChosenAdapter();
    void overlayBoundTellsOnlyItsAddress();
    void localAddressesToldToNoMesh();
    void overlayTellsLocalAddressesToLocalPeersOnly();
    void overlayTellsPublicPeerNoLocalAddress();
    void clearNetUserReachesAUserAlsoOverI2p();
};

// ------------------------------------------------------------------------------------------------
void TstNetPolicy::policyFromSettings()
{
    SimpleSettings s;
    np::Policy p = np::fromSettings(&s);
    QVERIFY(!p.proxy.active());
    QVERIFY(!p.bindWanted());
    QVERIFY(p.ipv6);
    // SOCKS4 is used as SOCKS5 (Qt has no SOCKS4 client; nothing goes direct instead)
    s.setValue(QString(keys::connection::ProxyType), QStringLiteral("socks4"));
    s.setValue(QString(keys::connection::ProxyHost), QStringLiteral("10.1.2.3"));
    s.setValue(QString(keys::connection::ProxyPort), 1081);
    p = np::fromSettings(&s);
    QCOMPARE(p.proxy.kind, np::Proxy::Socks5);
    QCOMPARE(p.proxy.port, quint16(1081));
    QCOMPARE(np::qtProxy(p.proxy).type(), QNetworkProxy::Socks5Proxy);
    // names to the proxy unless the user unticks it
    QVERIFY(np::qtProxy(p.proxy).capabilities() & QNetworkProxy::HostNameLookupCapability);
    s.setValue(QString(keys::connection::ProxyHostnames), false);
    QVERIFY(!(np::qtProxy(np::fromSettings(&s).proxy).capabilities() & QNetworkProxy::HostNameLookupCapability));
    QVERIFY(!np::proxyResolvesNames(&s));
    // credentials only with "requires authentication"
    s.setValue(QString(keys::connection::ProxyUser), QStringLiteral("u"));
    s.setValue(QString(keys::connection::ProxyPassword), QStringLiteral("p"));
    QVERIFY(np::fromSettings(&s).proxy.user.isEmpty());
    s.setValue(QString(keys::connection::ProxyAuth), true);
    QCOMPARE(np::qtProxy(np::fromSettings(&s).proxy).user(), QStringLiteral("u"));
    // a proxy without an address: every network stays off (never direct)
    s.setValue(QString(keys::connection::ProxyHost), QString());
    for (Net n : {Net::BitTorrent, Net::ED2K, Net::Gnutella, Net::Http, Net::Web, Net::Unknown}) {
        const np::Verdict v = np::verdict(n, &s);
        QVERIFY2(!v.allowed, qPrintable(netName(n)));
        QVERIFY(v.reason.contains(QLatin1String("address is empty")));
    }
    // no UDP and no listener while a proxy is set
    QVERIFY(!np::udpAllowed(&s));
    bool ok = true;
    np::listenAddress(&s, &ok);
    QVERIFY(!ok);
}

void TstNetPolicy::verdictsPerNetwork()
{
    np::Policy p;
    np::Adapter a;
    np::Routes r;
    // nothing chosen: everything runs
    for (Net n : {Net::BitTorrent, Net::ED2K, Net::Kad, Net::Gnutella, Net::Http, Net::Overlay, Net::Web, Net::Rats, Net::Ed3k})
        QVERIFY(np::verdictFor(n, p, a, r).allowed);
    // proxy: the UDP / librats networks are off, the others run through it
    p.proxy.kind = np::Proxy::Socks5;
    p.proxy.host = QStringLiteral("10.0.0.1");
    p.proxy.port = 1080;
    QVERIFY(np::verdictFor(Net::Kad, p, a, r).reason.contains(QLatin1String("Kad works over UDP only")));
    QVERIFY(np::verdictFor(Net::Overlay, p, a, r).reason.contains(QLatin1String("cannot run through a proxy")));
    QVERIFY(!np::verdictFor(Net::Rats, p, a, r).allowed);
    // [ed3k-12] ed3k (on by default from 6.02): UDP only, so off while a proxy is set, as Kad
    QVERIFY(!np::verdictFor(Net::Ed3k, p, a, r).allowed);
    QVERIFY(np::verdictFor(Net::Ed3k, p, a, r).reason.contains(QLatin1String("ed3k works over UDP only")));
    for (Net n : {Net::BitTorrent, Net::ED2K, Net::Gnutella, Net::Http, Net::Web, Net::Unknown})
        QVERIFY(np::verdictFor(n, p, a, r).allowed);
    // adapter missing: everything off, the reason names it
    p = np::Policy();
    p.bind = QStringLiteral("tun7");
    a.wanted = p.bind;
    a.present = false;
    for (Net n : {Net::BitTorrent, Net::ED2K, Net::Kad, Net::Gnutella, Net::Http, Net::Overlay, Net::Web, Net::Rats, Net::Ed3k, Net::Unknown}) {
        const np::Verdict v = np::verdictFor(n, p, a, r);
        QVERIFY(!v.allowed);
        QVERIFY(v.reason.contains(QLatin1String("Waiting for the network adapter \"tun7\"")));
    }
    // there with IPv6 only: the IPv4-only networks are off
    a.present = true;
    a.addresses = {QHostAddress(QStringLiteral("2001:db8::5"))};
    QVERIFY(!np::verdictFor(Net::ED2K, p, a, r).allowed);
    QVERIFY(!np::verdictFor(Net::Gnutella, p, a, r).allowed);
    QVERIFY(!np::verdictFor(Net::Ed3k, p, a, r).allowed);   // [ed3k-12] IPv4 only
    QVERIFY(np::verdictFor(Net::BitTorrent, p, a, r).allowed);
    // the librats networks: only while the internet route is the adapter's
    a.addresses = {QHostAddress(QStringLiteral("10.8.0.2"))};
    r.internetViaAdapter = false;
    QVERIFY(np::verdictFor(Net::Overlay, p, a, r).reason.contains(QLatin1String("internet route")));
    QVERIFY(!np::verdictFor(Net::Rats, p, a, r).allowed);
    QVERIFY(np::verdictFor(Net::ED2K, p, a, r).allowed);   // its sockets are bound themselves
    QVERIFY(np::verdictFor(Net::Ed3k, p, a, r).allowed);   // [ed3k-12] its UDP socket is bound to the adapter
    r.internetViaAdapter = true;
    QVERIFY(np::verdictFor(Net::Overlay, p, a, r).allowed);
    // proxy and adapter: the proxy must be reached through the adapter
    p.proxy.kind = np::Proxy::Http;
    p.proxy.host = QStringLiteral("203.0.113.9");
    p.proxy.port = 3128;
    r.proxyViaAdapter = false;
    r.proxyProblem = QStringLiteral("the route to it uses another adapter");
    for (Net n : {Net::BitTorrent, Net::ED2K, Net::Http, Net::Unknown})
        QVERIFY(np::verdictFor(n, p, a, r).reason.contains(QLatin1String("not reached through the adapter")));
    r.proxyViaAdapter = true;
    QVERIFY(np::verdictFor(Net::ED2K, p, a, r).allowed);

    // the real route check: a proxy on this computer is fine with any adapter; one behind the
    // default route is not reached through 127.0.0.2
    if (haveSecondLoopback()) {
        SimpleSettings s;
        s.setValue(QString(keys::connection::BindInterface), kAdapter);
        s.setValue(QString(keys::connection::ProxyType), QStringLiteral("socks5"));
        s.setValue(QString(keys::connection::ProxyHost), QStringLiteral("127.0.0.1"));
        QVERIFY(np::verdict(Net::ED2K, &s).allowed);
        s.setValue(QString(keys::connection::ProxyHost), QStringLiteral("198.51.100.7"));
        QVERIFY(!np::verdict(Net::ED2K, &s).allowed);
    }
}

// QNetworkAccessManager cannot bind: the relay does it, and refuses for a missing adapter
void TstNetPolicy::relayBindsWebRequests()
{
    if (!haveSecondLoopback()) QSKIP("no second loopback address on this system");
    Canary web;
    serveHello(web);
    QVERIFY(web.listen());
    SimpleSettings s;
    s.setValue(QString(keys::connection::BindInterface), kAdapter);
    QNetworkAccessManager nam;
    np::applyTo(&nam, &s);
    QCOMPARE(nam.proxy().hostName(), QStringLiteral("127.0.0.1"));
    auto get = [&nam](const QString &url) {
        QNetworkReply *r = nam.get(QNetworkRequest(QUrl(url)));
        QSignalSpy done(r, &QNetworkReply::finished);
        done.wait(8000);
        const QByteArray body = r->readAll();
        const bool ok = r->error() == QNetworkReply::NoError;
        r->deleteLater();
        return ok ? body : QByteArray();
    };
    QCOMPARE(get(QStringLiteral("http://127.0.0.1:%1/a").arg(web.port())), QByteArray("hello"));
    QCOMPARE(web.tcpCount(), 1);
    QCOMPARE(web.tcpCount(kAdapter), 1);   // from the adapter, not from 127.0.0.1
    // by name too (the relay looks it up): still from the adapter
    if (localhostResolves()) {
        QCOMPARE(get(QStringLiteral("http://localhost:%1/b").arg(web.port())), QByteArray("hello"));
        QCOMPARE(web.tcpCount(), web.tcpCount(kAdapter));
    } else {
        qWarning("by name: not checked, this system does not look up \"localhost\" within 5 s");
    }
    // adapter gone: the request fails, nothing arrives
    const int before = web.tcpCount();
    s.setValue(QString(keys::connection::BindInterface), kMissing);
    np::clearAdapterCache();
    np::applyTo(&nam, &s);
    QVERIFY(get(QStringLiteral("http://127.0.0.1:%1/c").arg(web.port())).isEmpty());
    QTest::qWait(200);
    QCOMPARE(web.tcpCount(), before);
    // and a raw socket the policy refused: pointed at the closed door, it never connects
    QTcpSocket raw;
    QString why;
    QVERIFY(!np::prepareTcp(&raw, &s, &why));
    QVERIFY(why.contains(kMissing));
    raw.connectToHost(QHostAddress::LocalHost, web.port());
    QVERIFY(!raw.waitForConnected(3000) || raw.state() != QAbstractSocket::ConnectedState);
    QTest::qWait(200);
    QCOMPARE(web.tcpCount(), before);
}

// ------------------------------------------------------------------------------------------------ eD2k
void TstNetPolicy::ed2kThroughProxy()
{
    QTemporaryDir dir;
    Canary server;   // the "eD2k server" (only the login matters)
    QVERIFY(server.listen());
    TestProxy proxy;
    QVERIFY(proxy.listen());
    // the server list holds addresses nothing reaches directly; the proxy knows where they are
    const QStringList fake = {QStringLiteral("192.0.2.10:4661"), QStringLiteral("192.0.2.11:4661"), QStringLiteral("192.0.2.12:4661")};
    for (const QString &f : fake) proxy.redirect(f, QHostAddress::LocalHost, server.port());
    SimpleSettings s;
    ed2kSettings(s);
    useProxy(s, proxy);
    auto *p = new ed2k::Ed2kPlugin;
    p->init(contextFor(&s, dir.path(), "ed2k"));
    for (const QString &f : fake) p->addServer(f, QStringLiteral("policy test"));
    p->start();
    QTRY_VERIFY_WITH_TIMEOUT(server.tcpCount() >= 1, 15000);
    QTRY_VERIFY_WITH_TIMEOUT(!server.received.isEmpty(), 10000);   // the login request came through
    QVERIFY(proxy.countTarget(QStringLiteral("192.0.2.1")) >= 1);
    QCOMPARE(server.tcpCount(), server.tcpCount(QStringLiteral("127.0.0.1")));   // only the proxy's own link
    QVERIFY(server.tcpCount() <= proxy.targets.size());
    // no UDP socket bound, no listener: nothing but the proxy connection
    QCOMPARE(p->core()->udpLocalPort(), quint16(0));
    QVERIFY(!p->core()->listening());
    for (QUdpSocket *u : p->findChildren<QUdpSocket *>()) QCOMPARE(u->state(), QAbstractSocket::UnconnectedState);
    for (QUdpSocket *u : p->core()->findChildren<QUdpSocket *>()) QCOMPARE(u->state(), QAbstractSocket::UnconnectedState);
    p->stop();
    delete p;
}

void TstNetPolicy::ed2kOnAdapter()
{
    if (!haveSecondLoopback()) QSKIP("no second loopback address on this system");
    QTemporaryDir dir;
    Canary server;
    QVERIFY(server.listen());
    SimpleSettings s;
    ed2kSettings(s);
    s.setValue(QString(keys::connection::BindInterface), kAdapter);
    auto *p = new ed2k::Ed2kPlugin;
    p->init(contextFor(&s, dir.path(), "ed2k"));
    p->addServer(QStringLiteral("127.0.0.1:%1").arg(server.port()), QStringLiteral("local"));
    p->addServer(QStringLiteral("127.0.0.1:%1").arg(server.port() == 65535 ? 1 : server.port() + 1), QStringLiteral("x"));
    p->addServer(QStringLiteral("127.0.0.1:1"), QStringLiteral("y"));
    p->start();
    QTRY_VERIFY_WITH_TIMEOUT(server.tcpCount() >= 1, 15000);
    QCOMPARE(server.tcpCount(QStringLiteral("127.0.0.1")), 0);   // nothing from the other address
    QCOMPARE(server.tcpCount(kAdapter), server.tcpCount());
    // the listener and the UDP socket are on the adapter only
    QVERIFY(p->core()->listening());
    QTcpServer *ls = p->core()->findChild<QTcpServer *>();
    QVERIFY(ls);
    QCOMPARE(ls->serverAddress().toString(), kAdapter);
    QVERIFY(p->core()->udpLocalPort() != 0);
    bool udpOnAdapter = false;
    for (QUdpSocket *u : p->core()->findChildren<QUdpSocket *>())
        if (u->state() == QAbstractSocket::BoundState) udpOnAdapter = u->localAddress().toString() == kAdapter;
    QVERIFY(udpOnAdapter);
    p->stop();
    delete p;

    // the adapter is missing: no listener, no UDP, no connection at all
    Canary server2;
    QVERIFY(server2.listen());
    SimpleSettings s2;
    ed2kSettings(s2);
    s2.setValue(QString(keys::connection::BindInterface), kMissing);
    QTemporaryDir dir2;
    auto *q = new ed2k::Ed2kPlugin;
    q->init(contextFor(&s2, dir2.path(), "ed2k"));
    q->addServer(QStringLiteral("127.0.0.1:%1").arg(server2.port()), QStringLiteral("local"));
    q->addServer(QStringLiteral("127.0.0.1:2"), QStringLiteral("x"));
    q->addServer(QStringLiteral("127.0.0.1:3"), QStringLiteral("y"));
    q->start();
    QTest::qWait(3000);
    QCOMPARE(server2.tcpCount(), 0);
    QVERIFY(!q->core()->listening());
    QCOMPARE(q->core()->udpLocalPort(), quint16(0));
    q->stop();
    delete q;
}

// ------------------------------------------------------------------------------------------------ Gnutella
void TstNetPolicy::gnutellaThroughProxy()
{
    QTemporaryDir dir;
    Canary up;   // the "ultrapeer": records the handshake
    QVERIFY(up.listen());
    TestProxy proxy;
    QVERIFY(proxy.listen());
    proxy.redirect(QStringLiteral("192.0.2.20:6346"), QHostAddress::LocalHost, up.port());
    SimpleSettings s;
    gnutSettings(s, {QStringLiteral("192.0.2.20:6346")});
    useProxy(s, proxy, QStringLiteral("http"));   // HTTP CONNECT this time
    auto *p = new gnut::GnutellaPlugin;
    p->init(contextFor(&s, dir.path(), "gnutella"));
    p->start();
    QTRY_VERIFY_WITH_TIMEOUT(up.received.contains("GNUTELLA CONNECT/0.6"), 15000);
    QCOMPARE(proxy.countTarget(QStringLiteral("192.0.2.20:6346")), up.tcpCount());
    QCOMPARE(p->listenPort(), quint16(0));             // no listener behind a proxy
    QVERIFY(p->findChildren<QUdpSocket *>().isEmpty());   // and no UDP socket at all
    p->stop();
    delete p;
}

void TstNetPolicy::gnutellaOnAdapter()
{
    if (!haveSecondLoopback()) QSKIP("no second loopback address on this system");
    QTemporaryDir dir;
    Canary up;
    QVERIFY(up.listen());
    SimpleSettings s;
    gnutSettings(s, {QStringLiteral("192.0.2.21:6346")});
    s.setValue(QString(keys::connection::BindInterface), kAdapter);
    // reach the "ultrapeer" through a SOCKS5 proxy on this computer, which is allowed with any adapter,
    // and also directly (a plain local ultrapeer): both must come from the adapter
    auto *p = new gnut::GnutellaPlugin;
    p->init(contextFor(&s, dir.path(), "gnutella"));
    p->start();
    QTRY_VERIFY_WITH_TIMEOUT(p->listenPort() != 0, 5000);
    QTcpServer *ls = p->findChild<QTcpServer *>();
    QVERIFY(ls);
    QCOMPARE(ls->serverAddress().toString(), kAdapter);
    QList<QUdpSocket *> udps = p->findChildren<QUdpSocket *>();
    QCOMPARE(udps.size(), 1);
    QCOMPARE(udps.first()->localAddress().toString(), kAdapter);
    // an outgoing connection (push-proxy request path: GnutellaPlugin::newSocket) to the canary
    QTcpSocket *sock = p->newSocket(false, p);
    sock->connectToHost(QHostAddress::LocalHost, up.port());
    QTRY_VERIFY_WITH_TIMEOUT(up.tcpCount() == 1, 5000);
    QCOMPARE(up.tcpCount(kAdapter), 1);
    sock->abort();
    p->stop();
    delete p;
}

// ------------------------------------------------------------------------------------------------ Kad
void TstNetPolicy::kadOffWithProxyAndBoundToAdapter()
{
    Canary node;   // a "Kad contact": counts datagrams per source address
    QVERIFY(node.listen());
    auto run = [&node](SimpleSettings &s, const QString &profile, QStringList *log) {
        ed2kSettings(s);
        s.setValue(QStringLiteral("kad/allowLan"), true);
        s.setValue(QStringLiteral("kad/autoBootstrap"), false);
        s.setValue(QStringLiteral("kad/bootstrapNodes"), QStringList{QStringLiteral("127.0.0.1:%1").arg(node.port())});
        const QList<NetworkPlugin *> pl = createEd2kPlugins();
        NetworkPlugin *kad = nullptr;
        for (NetworkPlugin *x : pl) if (x->net() == Net::Kad) kad = x;
        for (NetworkPlugin *x : pl) x->init(contextFor(&s, profile, x->net() == Net::Kad ? "kad" : "ed2k"));
        QObject::connect(kad, &NetworkPlugin::logMessage, kad, [log](const QString &t) { *log << t; });
        kad->start();
        QTest::qWait(2500);
        const NetworkStatus st = kad->status();
        kad->stop();
        qDeleteAll(pl);
        return st;
    };
    TestProxy proxy;
    QVERIFY(proxy.listen());
    {
        QTemporaryDir dir;
        SimpleSettings s;
        useProxy(s, proxy);
        QStringList log;
        run(s, dir.path(), &log);
        QCOMPARE(node.udpCount(), 0);   // not one datagram
        QVERIFY(log.join(QLatin1Char('\n')).contains(QLatin1String("Off while a proxy is set")));
        QCOMPARE(proxy.udpAssociates, 0);
    }
    if (!haveSecondLoopback()) QSKIP("no second loopback address on this system");
    {
        QTemporaryDir dir;
        SimpleSettings s;
        s.setValue(QString(keys::connection::BindInterface), kAdapter);
        QStringList log;
        run(s, dir.path(), &log);
        QVERIFY2(node.udpCount() >= 1, qPrintable(log.join(QLatin1Char('\n'))));
        QCOMPARE(node.udpCount(QStringLiteral("127.0.0.1")), 0);
        QCOMPARE(node.udpCount(kAdapter), node.udpCount());
    }
}

// ------------------------------------------------------------------------------------------------ HTTP
void TstNetPolicy::httpThroughProxyAndAdapter()
{
    Canary web;
    serveHello(web);
    QVERIFY(web.listen());
    TestProxy proxy;
    QVERIFY(proxy.listen());
    proxy.redirect(QStringLiteral("192.0.2.30:8080"), QHostAddress::LocalHost, web.port());
    auto fetch = [](Settings *s, const QString &url) {
        HttpProbe probe(s);
        QByteArray got;
        bool done = false;
        QObject::connect(&probe, &HttpProbe::fetched, &probe, [&](const HttpProbeResult &r, const QByteArray &d) {
            got = d;
            done = true;
            if (!r.ok) qInfo() << "fetch" << url << "failed:" << r.error;
        });
        probe.fetchSmall(url);
        (void)QTest::qWaitFor([&] { return done; }, 10000);
        return got;
    };
    for (const QString &type : {QStringLiteral("socks5"), QStringLiteral("http")}) {
        SimpleSettings s;
        useProxy(s, proxy, type);
        QCOMPARE(fetch(&s, QStringLiteral("http://192.0.2.30:8080/file.bin")), QByteArray("hello"));
    }
    QCOMPARE(proxy.countTarget(QStringLiteral("192.0.2.30:8080")), 2);
    QCOMPARE(web.tcpCount(), 2);
    if (!haveSecondLoopback()) QSKIP("no second loopback address on this system");
    SimpleSettings b;
    b.setValue(QString(keys::connection::BindInterface), kAdapter);
    QCOMPARE(fetch(&b, QStringLiteral("http://127.0.0.1:%1/file.bin").arg(web.port())), QByteArray("hello"));
    QCOMPARE(web.tcpCount(kAdapter), 1);
    b.setValue(QString(keys::connection::BindInterface), kMissing);
    np::clearAdapterCache();
    QVERIFY(fetch(&b, QStringLiteral("http://127.0.0.1:%1/file.bin").arg(web.port())).isEmpty());
    QCOMPARE(web.tcpCount(), 3);
    // IPv6 off: the relay keeps HTTP to IPv4 ("localhost" has ::1 too)
    SimpleSettings v4;
    v4.setValue(QString(keys::connection::Ipv6), false);
    QCOMPARE(fetch(&v4, QStringLiteral("http://localhost:%1/x").arg(web.port())), QByteArray("hello"));
    QCOMPARE(web.tcpCount(QStringLiteral("127.0.0.1")), 3);
}

// ------------------------------------------------------------------------------------------------ web indexes, update check
void TstNetPolicy::webAndUpdateCheckThroughProxy()
{
    Canary web;
    serveHello(web);
    QVERIFY(web.listen());
    TestProxy proxy;
    QVERIFY(proxy.listen());
    proxy.redirect(QStringLiteral("192.0.2.40:80"), QHostAddress::LocalHost, web.port());
    SimpleSettings s;
    s.setValue(QStringLiteral("web/probeOnStart"), false);
    useProxy(s, proxy);
    auto get = [](QNetworkAccessManager *nam, const QString &url) {
        QNetworkReply *r = nam->get(QNetworkRequest(QUrl(url)));
        QSignalSpy done(r, &QNetworkReply::finished);
        done.wait(8000);
        const QByteArray b = r->readAll();
        r->deleteLater();
        return b;
    };
    // the web plugin's own manager
    QTemporaryDir dir;
    auto *w = createWebSearchPlugin();
    w->init(contextFor(&s, dir.path(), "web"));
    auto *nam = w->findChild<QNetworkAccessManager *>();
    QVERIFY(nam);
    QCOMPARE(get(nam, QStringLiteral("http://192.0.2.40/index")), QByteArray("hello"));
    // the update check's
    QNetworkAccessManager un;
    applyUpdateProxy(&un, &s);
    QCOMPARE(get(&un, QStringLiteral("http://192.0.2.40/releases")), QByteArray("hello"));
    QCOMPARE(proxy.countTarget(QStringLiteral("192.0.2.40:80")), 2);
    // a proxy chosen without an address: both fail, nothing goes direct
    s.setValue(QString(keys::connection::ProxyHost), QString());
    applyUpdateProxy(&un, &s);
    QVERIFY(get(&un, QStringLiteral("http://127.0.0.1:%1/direct").arg(web.port())).isEmpty());
    QVERIFY(get(nam, QStringLiteral("http://127.0.0.1:%1/direct").arg(web.port())).isEmpty());
    QCOMPARE(web.tcpCount(), 2);
    delete w;
}

// ------------------------------------------------------------------------------------------------ overlay, Rats
void TstNetPolicy::overlayAndRatsWithProxyOrAdapter()
{
    qputenv("MX_OVERLAY_DISCOVERY", "0");
    TestProxy proxy;
    QVERIFY(proxy.listen());
    auto run = [](SimpleSettings &s, NetworkPlugin *p, const QString &profile, const char *net) {
        s.setValue(QString(keys::connection::TcpPort), 0);
        s.setValue(QStringLiteral("rats/listenPort"), 0);
        p->init(contextFor(&s, profile, net));
        p->start();
        QTest::qWait(300);
        const NetworkStatus st = p->status();
        p->stop();
        delete p;
        return st;
    };
    {
        QTemporaryDir dir;
        SimpleSettings s;
        useProxy(s, proxy);
        const NetworkStatus o = run(s, createOverlayPlugin(), dir.path(), "overlay");
        QCOMPARE(o.state, ConnState::Error);
        QVERIFY2(o.statusText.contains(QLatin1String("cannot run through a proxy")), qPrintable(o.statusText));
        const NetworkStatus r = run(s, createRatsSearchPlugin(), dir.path(), "rats");
        QCOMPARE(r.state, ConnState::Error);
        QVERIFY2(r.statusText.contains(QLatin1String("cannot run through a proxy")), qPrintable(r.statusText));
        QCOMPARE(proxy.clients, 0);
    }
    {   // an adapter that does not carry the internet route: librats cannot bind its outgoing links
        QTemporaryDir dir;
        SimpleSettings s;
        s.setValue(QString(keys::connection::BindInterface), haveSecondLoopback() ? kAdapter : QStringLiteral("127.0.0.1"));
        const NetworkStatus o = run(s, createOverlayPlugin(), dir.path(), "overlay");
        if (np::localAddressTowards(QHostAddress(QStringLiteral("198.51.100.1"))).isNull())
            QSKIP("no internet route on this system: the route rule cannot be shown");
        QCOMPARE(o.state, ConnState::Error);
        QVERIFY2(o.statusText.contains(QLatin1String("internet route")), qPrintable(o.statusText));
        s.setValue(QString(keys::connection::BindInterface), kMissing);
        np::clearAdapterCache();
        const NetworkStatus r = run(s, createRatsSearchPlugin(), dir.path(), "rats");
        QCOMPARE(r.state, ConnState::Error);
        QVERIFY2(r.statusText.contains(QLatin1String("Waiting for the network adapter")), qPrintable(r.statusText));
    }
}

// ------------------------------------------------------------------------------------------------ NetworkManager
void TstNetPolicy::managerStopsAndRestartsWithTheAdapter()
{
    bool there = true;
    np::setAdapterResolver([&there](const QString &w) {
        np::Adapter a;
        a.wanted = w;
        a.name = w;
        a.present = there;
        if (there) a.addresses << QHostAddress(QStringLiteral("10.77.0.2"));
        return a;
    });
    SimpleSettings s;
    s.setValue(QString(keys::connection::BindInterface), QStringLiteral("vpn0"));
    auto *ed2k = new test::FakePlugin(Net::ED2K, NetworkPlugin::CanSearch);
    auto *bt = new test::FakePlugin(Net::BitTorrent, NetworkPlugin::CanSearch);
    auto *kad = new test::FakePlugin(Net::Kad, NetworkPlugin::CanSearch);
    NetworkManager nm(&s, {ed2k, bt, kad});
    nm.policyMonitor()->setIntervalMs(100);
    QTemporaryDir dir;
    nm.initPlugins(dir.path(), nullptr, nullptr);
    nm.startNetworks(true);
    QCOMPARE(ed2k->startCount, 1);
    QCOMPARE(bt->startCount, 1);
    // the VPN goes down: every network stops, the status says why
    there = false;
    QTRY_COMPARE_WITH_TIMEOUT(ed2k->stopCount, 1, 3000);
    QCOMPARE(bt->stopCount, 1);
    QCOMPARE(kad->stopCount, 1);
    QVERIFY(!nm.isRunning(Net::ED2K));
    QCOMPARE(nm.status(Net::ED2K).state, ConnState::Error);
    QVERIFY(nm.status(Net::ED2K).statusText.contains(QLatin1String("Waiting for the network adapter \"vpn0\"")));
    QVERIFY(nm.overallDetail().contains(QLatin1String("vpn0")));
    // Connect does not start them either
    nm.connectNetwork(Net::ED2K);
    QCOMPARE(ed2k->startCount, 1);
    // it is back: they start by themselves
    there = true;
    QTRY_COMPARE_WITH_TIMEOUT(ed2k->startCount, 2, 3000);
    QCOMPARE(bt->startCount, 2);
    QVERIFY(nm.isRunning(Net::ED2K));
    QVERIFY(nm.blockedReason(Net::ED2K).isEmpty());
    // a proxy is set at run time: Kad stops, the others restart on the new policy
    s.setValue(QString(keys::connection::BindInterface), QString());
    s.setValue(QString(keys::connection::ProxyType), QStringLiteral("socks5"));
    s.setValue(QString(keys::connection::ProxyHost), QStringLiteral("127.0.0.1"));
    s.setValue(QString(keys::connection::ProxyPort), 1080);
    QTRY_VERIFY_WITH_TIMEOUT(!nm.isRunning(Net::Kad), 3000);
    QVERIFY(nm.status(Net::Kad).statusText.contains(QLatin1String("Off while a proxy is set")));
    QTRY_VERIFY_WITH_TIMEOUT(ed2k->startCount >= 3, 3000);
    QVERIFY(nm.isRunning(Net::ED2K));
    QVERIFY(nm.isRunning(Net::BitTorrent));
    // the proxy is removed: Kad starts again
    s.setValue(QString(keys::connection::ProxyType), QStringLiteral("none"));
    QTRY_VERIFY_WITH_TIMEOUT(nm.isRunning(Net::Kad), 3000);
    // nothing chosen (the default): no timer runs, nothing restarts
    const int starts = ed2k->startCount;
    QTest::qWait(500);
    QCOMPARE(ed2k->startCount, starts);
}

// ------------------------------------------------------------------------------------------------ eD2k obfuscation
// ed2k/obfuscation (supported and asked for) and ed2k/requireObfuscation against a peer that
// offers only the other kind: the download works, is obfuscated, or does not happen at all
void TstNetPolicy::ed2kObfuscationChoices_data()
{
    QTest::addColumn<bool>("seedObf");
    QTest::addColumn<bool>("seedRequire");
    QTest::addColumn<bool>("dlObf");
    QTest::addColumn<bool>("dlRequire");
    QTest::addColumn<int>("expect");   // 0 refused, 1 plain, 2 obfuscated
    QTest::newRow("prefer vs plain-only peer: plain") << false << false << true << false << 1;
    QTest::newRow("require vs plain-only peer: refused") << false << false << true << true << 0;
    QTest::newRow("plain vs peer that requires: refused") << true << true << false << false << 0;
    QTest::newRow("require vs prefer: obfuscated") << true << false << true << true << 2;
    QTest::newRow("off vs off: plain") << false << false << false << false << 1;
}

void TstNetPolicy::ed2kObfuscationChoices()
{
    QFETCH(bool, seedObf);
    QFETCH(bool, seedRequire);
    QFETCH(bool, dlObf);
    QFETCH(bool, dlRequire);
    QFETCH(int, expect);
    struct Peer {
        SimpleSettings settings;
        mxtest::FileLibrary lib;
        QTemporaryDir dir;
        ed2k::Ed2kPlugin *plugin = nullptr;
        Peer(bool obf, bool req)
        {
            ed2kSettings(settings);
            settings.setValue(QStringLiteral("ed2k/autoConnect"), false);
            settings.setValue(QStringLiteral("ed2k/udpPing"), false);
            settings.setValue(QStringLiteral("ed2k/udpSearch"), false);
            settings.setValue(QStringLiteral("ed2k/udpSources"), false);
            settings.setValue(QStringLiteral("ed2k/obfuscation"), obf);
            settings.setValue(QStringLiteral("ed2k/requireObfuscation"), req);
            plugin = new ed2k::Ed2kPlugin;
            plugin->init(mxtest::makeContext(&settings, &lib, nullptr, dir.path()));
            plugin->start();
        }
        ~Peer() { plugin->stop(); delete plugin; }
    };
    Peer seed(seedObf, seedRequire), dl(dlObf, dlRequire);
    QVERIFY(seed.plugin->core()->tcpPort() != 0);
    const QString src = seed.dir.path() + QStringLiteral("/obf.bin");
    {
        QFile f(src);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QRandomGenerator g(3);
        QByteArray b(1500 * 1000, Qt::Uninitialized);
        for (auto &c : b) c = char(g.bounded(256));
        f.write(b);
    }
    const SharedFile sf = seed.lib.addFile(src);
    seed.plugin->setSharedFiles(seed.lib.sharedFiles());
    SearchSource ss;
    ss.net = Net::ED2K;
    // the peer's own connect options, as a server or Kad would report them (1 supports, 2 asks, 4 requires)
    const int crypt = (seedObf ? 1 : 0) | (seedObf ? 2 : 0) | (seedRequire ? 4 : 0);
    ss.uri = QStringLiteral("ed2k-peer://127.0.0.1:%1?uid=%2&crypt=%3").arg(seed.plugin->core()->tcpPort())
                 .arg(QString::fromLatin1(seed.plugin->core()->userHash().toHex())).arg(crypt);
    RangeSource *rs = dl.plugin->openSource(QStringLiteral("dl"), sf.hashes, sf.size, ss);
    QVERIFY(rs);
    const QString out = dl.dir.path() + QStringLiteral("/out.bin");
    mxtest::SimpleDownloader d(out, sf.size, sf.hashes.ed2k);
    d.addSource(rs);
    if (expect == 0) {
        QTest::qWait(5000);
        QVERIFY(!d.done());
        QCOMPARE(d.receivedBytes(), qint64(0));
    } else {
        QTRY_VERIFY_WITH_TIMEOUT(d.done(), 30000);
        QCOMPARE(rs->descriptor().extra.value(QStringLiteral("obfuscated")).toBool(), expect == 2);
    }
    rs->close();
    delete rs;
}

// ------------------------------------------------------------------------------------------------ proxy names, login
// connection/proxyHostnames: the name goes to the proxy (no lookup here) or is looked up here;
// connection/proxyAuth / proxyUser / proxyPassword: the login the proxy asks for
void TstNetPolicy::proxyNamesAndCredentials()
{
    Canary web;
    serveHello(web);
    QVERIFY(web.listen());
    TestProxy proxy;
    proxy.user = QStringLiteral("alice");
    proxy.password = QStringLiteral("s3cret");
    QVERIFY(proxy.listen());
    proxy.redirect(QStringLiteral("files.policy.invalid:8080"), QHostAddress::LocalHost, web.port());
    auto fetch = [](Settings *s, const QString &url) {
        HttpProbe probe(s);
        QByteArray got;
        bool done = false;
        QObject::connect(&probe, &HttpProbe::fetched, &probe, [&](const HttpProbeResult &, const QByteArray &d) { got = d; done = true; });
        probe.fetchSmall(url);
        (void)QTest::qWaitFor([&] { return done; }, 10000);
        return got;
    };
    SimpleSettings s;
    useProxy(s, proxy);
    s.setValue(QString(keys::connection::ProxyAuth), true);
    s.setValue(QString(keys::connection::ProxyUser), QStringLiteral("alice"));
    s.setValue(QString(keys::connection::ProxyPassword), QStringLiteral("s3cret"));
    s.setValue(QString(keys::connection::ProxyHostnames), true);
    // a name only the proxy knows (.invalid never resolves here): it reaches the proxy as a name
    QCOMPARE(fetch(&s, QStringLiteral("http://files.policy.invalid:8080/a")), QByteArray("hello"));
    QCOMPARE(proxy.countTarget(QStringLiteral("files.policy.invalid:8080")), 1);
    // names looked up here: the lookup fails, the proxy is never asked for that name
    s.setValue(QString(keys::connection::ProxyHostnames), false);
    QVERIFY(fetch(&s, QStringLiteral("http://files.policy.invalid:8080/b")).isEmpty());
    QCOMPARE(proxy.countTarget(QStringLiteral("files.policy.invalid")), 1);
    // a wrong password: the proxy refuses, nothing is fetched (and nothing goes direct)
    s.setValue(QString(keys::connection::ProxyHostnames), true);
    s.setValue(QString(keys::connection::ProxyPassword), QStringLiteral("wrong"));
    QVERIFY(fetch(&s, QStringLiteral("http://files.policy.invalid:8080/c")).isEmpty());
    // no login at all against a proxy that wants one: refused too
    s.setValue(QString(keys::connection::ProxyAuth), false);
    QVERIFY(fetch(&s, QStringLiteral("http://files.policy.invalid:8080/d")).isEmpty());
    QCOMPARE(web.tcpCount(), 1);
}

// ------------------------------------------------------------------------------------------------ eD2k pacing
// ed2k/maxHalfOpen, ed2k/maxConnectsPer5s, ed2k/maxConnections and connection/connectTimeoutSec,
// seen at a proxy that takes every connection and never answers (peers that do not answer)
void TstNetPolicy::ed2kConnectionPacing()
{
    auto run = [](int halfOpen, int per5s, int maxConn, int timeoutSec, TestProxy &proxy, int waitMs) {
        QTemporaryDir dir;
        SimpleSettings s;
        ed2kSettings(s);
        s.setValue(QStringLiteral("ed2k/autoConnect"), false);
        s.setValue(QStringLiteral("ed2k/maxHalfOpen"), halfOpen);
        s.setValue(QStringLiteral("ed2k/maxConnectsPer5s"), per5s);
        s.setValue(QStringLiteral("ed2k/maxConnections"), maxConn);
        s.setValue(QString(keys::connection::ConnectTimeoutSec), timeoutSec);
        useProxy(s, proxy);
        auto *p = new ed2k::Ed2kPlugin;
        p->init(contextFor(&s, dir.path(), "ed2k"));
        p->start();
        int made = 0;
        for (int i = 0; i < 30; ++i) {
            ed2k::PeerDescriptor d;
            d.ip = quint32(0x0A000000u + quint32(i + 1));   // 1.0.0.10 + i in eD2k order: never reached
            d.port = 4662;
            if (p->core()->connectPeer(d, false)) ++made;
        }
        QTest::qWait(waitMs);
        p->stop();
        delete p;
        return made;
    };
    {   // at most 3 attempts at once
        TestProxy proxy;
        proxy.stall = true;
        QVERIFY(proxy.listen());
        QCOMPARE(run(3, 200, 2000, 300, proxy, 2500), 30);
        QCOMPARE(proxy.maxOpenClients, 3);
    }
    {   // at most 4 new connections in five seconds
        TestProxy proxy;
        proxy.stall = true;
        QVERIFY(proxy.listen());
        run(100, 4, 2000, 300, proxy, 3000);
        QCOMPARE(proxy.clients, 4);
    }
    {   // the connection limit (10 at least): no more peers are taken
        TestProxy proxy;
        proxy.stall = true;
        QVERIFY(proxy.listen());
        QCOMPARE(run(100, 200, 10, 300, proxy, 500), 10);
    }
    {   // a 5 s time out closes the attempts after about 5 s; 30 s keeps them
        TestProxy fast, slow;
        fast.stall = slow.stall = true;
        QVERIFY(fast.listen());
        QVERIFY(slow.listen());
        run(2, 200, 2000, 5, fast, 9000);
        QVERIFY(!fast.closedAfterMs.isEmpty());
        QVERIFY2(fast.closedAfterMs.first() < 8500, qPrintable(QString::number(fast.closedAfterMs.first())));
        QVERIFY(fast.clients >= 3);   // the slots were freed for the next ones
        run(2, 200, 2000, 30, slow, 9000);
        QCOMPARE(slow.clients, 2);   // still waiting for the first two when stopped
    }
}

// ed2k/compressUploads: compressible data is sent packed, or not
void TstNetPolicy::ed2kCompressUploads()
{
    for (const bool on : {true, false}) {
        SimpleSettings ss, ds;
        mxtest::FileLibrary lib, dlib;
        QTemporaryDir sdir, ddir;
        for (SimpleSettings *s : {&ss, &ds}) {
            ed2kSettings(*s);
            s->setValue(QStringLiteral("ed2k/autoConnect"), false);
            s->setValue(QStringLiteral("ed2k/compressUploads"), on);
        }
        ed2k::Ed2kPlugin seed, dl;
        seed.init(mxtest::makeContext(&ss, &lib, nullptr, sdir.path()));
        dl.init(mxtest::makeContext(&ds, &dlib, nullptr, ddir.path()));
        seed.start();
        dl.start();
        const QString src = sdir.path() + QStringLiteral("/text.txt");
        {
            QFile f(src);
            QVERIFY(f.open(QIODevice::WriteOnly));
            for (int i = 0; i < 40000; ++i) f.write("line of very compressible text for the eD2k packer\n");
        }
        const SharedFile sf = lib.addFile(src);
        seed.setSharedFiles(lib.sharedFiles());
        SearchSource src2;
        src2.net = Net::ED2K;
        src2.uri = QStringLiteral("ed2k-peer://127.0.0.1:%1?uid=%2&crypt=3").arg(seed.core()->tcpPort())
                       .arg(QString::fromLatin1(seed.core()->userHash().toHex()));
        RangeSource *rs = dl.openSource(QStringLiteral("dl"), sf.hashes, sf.size, src2);
        QVERIFY(rs);
        mxtest::SimpleDownloader d(ddir.path() + QStringLiteral("/out.txt"), sf.size, sf.hashes.ed2k);
        d.addSource(rs);
        QTRY_VERIFY_WITH_TIMEOUT(d.done(), 30000);
        if (on) QVERIFY(seed.core()->uploads()->packedBlocks() > 0);
        else QCOMPARE(seed.core()->uploads()->packedBlocks(), 0);
        rs->close();
        delete rs;
        seed.stop();
        dl.stop();
    }
}

// [addr-618] the own addresses a network tells others it listens at: bound to an adapter, that adapter's address alone (the
// home line beside a VPN was told as well before); otherwise every interface address but link-local ones, IPv6 only
// when asked, loopback last
void TstNetPolicy::announcedAddressesFollowTheChosenAdapter()
{
    const QList<QHostAddress> all{QHostAddress(QStringLiteral("127.0.0.1")),      QHostAddress(QStringLiteral("192.0.2.7")),
                                  QHostAddress(QStringLiteral("169.254.10.20")),  QHostAddress(QStringLiteral("198.51.100.7")),
                                  QHostAddress(QStringLiteral("2001:db8::7")),    QHostAddress(QStringLiteral("fe80::7")),
                                  QHostAddress(QStringLiteral("::1"))};
    auto texts = [](const QList<QHostAddress> &l) {
        QStringList t;
        for (const QHostAddress &a : l) t << a.toString();
        return t;
    };
    // bound to the VPN's address: nothing else
    QCOMPARE(texts(np::announceAddresses(QStringLiteral("198.51.100.7"), all, true)), QStringList{QStringLiteral("198.51.100.7")});
    QCOMPARE(texts(np::announceAddresses(QStringLiteral("2001:db8::7"), all, true)), QStringList{QStringLiteral("2001:db8::7")});
    // IPv6 off ("0.0.0.0"): IPv4 only, never link-local, loopback last
    QCOMPARE(texts(np::announceAddresses(QStringLiteral("0.0.0.0"), all, true)),
             (QStringList{QStringLiteral("192.0.2.7"), QStringLiteral("198.51.100.7"), QStringLiteral("127.0.0.1")}));
    // no adapter chosen: the same, IPv6 ones only when asked
    QCOMPARE(texts(np::announceAddresses(QString(), all, false)),
             (QStringList{QStringLiteral("192.0.2.7"), QStringLiteral("198.51.100.7"), QStringLiteral("127.0.0.1")}));
    QCOMPARE(texts(np::announceAddresses(QString(), all, true)),
             (QStringList{QStringLiteral("192.0.2.7"), QStringLiteral("198.51.100.7"), QStringLiteral("2001:db8::7"),
                          QStringLiteral("127.0.0.1"), QStringLiteral("::1")}));
}

// [addr-618] an OctoMX node bound to the chosen adapter (here the second loopback address as the "VPN") told every peer, in
// its hello, in its source lookups and (librats) in its identify frame, the addresses of every other interface as well
// (here 127.0.0.1 and ::1; on a computer with a VPN the home line). Only the chosen adapter's address may be told
void TstNetPolicy::overlayBoundTellsOnlyItsAddress()
{
    if (!haveSecondLoopback()) QSKIP("no second loopback address here");
    qputenv("MX_OVERLAY_DISCOVERY", "0");
    SimpleSettings s;
    s.setValue(QString(keys::connection::BindInterface), kAdapter);
    s.setValue(QString(keys::connection::TcpPort), 0);
    s.setValue(QString(keys::identity::ScreenName), QStringLiteral("SampleUser"));
    QTemporaryDir dir;
    NetworkPlugin *o = createOverlayPlugin();
    o->init(contextFor(&s, dir.path(), "overlay"));
    o->start();
    // [winrows-618] on a system with an internet route the program refuses the overlay on this adapter, which does not carry
    // it (the rule and its words: overlayAndRatsWithProxyOrAdapter). Only that refusal skips the row
    QTRY_VERIFY_WITH_TIMEOUT(o->status().state == ConnState::Error || o->status().listenPort > 0, 10000);
    if (o->status().state == ConnState::Error) {
        const QString said = o->status().statusText;
        o->stop();
        delete o;
        QVERIFY2(said.contains(QLatin1String("only while the internet route goes through it"))
                     && !np::localAddressTowards(QHostAddress(QStringLiteral("198.51.100.1"))).isNull(), qPrintable(said));
        QSKIP(qPrintable(QStringLiteral("this system has an internet route, which does not go through the second loopback address: ") + said));
    }
    auto *ov = static_cast<mx::ovl::OverlayPlugin *>(o);
    const quint16 port = o->status().listenPort;

    ovltest::FakePeer ear;   // shares nothing, asks nothing: it listens
    QVERIFY(ear.start(dir.path() + QStringLiteral("/ear")));
    QList<QJsonObject> heard;   // the source lookups it hears
    connect(&ear.node, &mx::ovl::RatsNode::topicMessage, this, [&heard](const QString &, const QString &, const QByteArray &d) {
        const QJsonObject b = QJsonDocument::fromJson(d.mid(98)).object();   // 'S', version, key (32), signature (64), body
        if (b.value(QStringLiteral("t")).toString() == QLatin1String("src_q")) heard << b;
    });
    ear.node.connectTo(QStringLiteral("%1:%2").arg(kAdapter, QString::number(port)));
    QVERIFY(ovltest::waitFor([&] { return ear.node.peerCount() == 1; }, 15000));
    ear.hello(ov->nodeId());
    ear.node.subscribe(QStringLiteral("mx/search"));
    QTest::qWait(2500);
    FileHashes h;
    h.sha1 = QByteArray(20, '\x5a');
    o->findSources(QStringLiteral("dl-1"), h, 1000000, QStringLiteral("Sample Show.mkv"));
    QVERIFY2(ovltest::waitFor([&] { return !heard.isEmpty(); }, 15000), "no source lookup heard");

    QStringList told;   // every address the node told about itself
    for (const QJsonObject &m : std::as_const(ear.received))
        if (m.value(QStringLiteral("t")).toString() == QLatin1String("hello"))
            for (const QJsonValue &v : m.value(QStringLiteral("addrs")).toArray()) told << QStringLiteral("hello ") + v.toString();
    for (const QJsonValue &v : heard.first().value(QStringLiteral("addrs")).toArray()) told << QStringLiteral("src_q ") + v.toString();
    for (const mx::ovl::RatsPeer &p : ear.node.peers())
        for (const QString &a : p.addresses) told << QStringLiteral("identify ") + a;
    qInfo().noquote() << "the bound node told:" << told.join(QStringLiteral(", "));
    QVERIFY2(!told.filter(QStringLiteral("hello ")).isEmpty() && !told.filter(QStringLiteral("identify ")).isEmpty(),
             qPrintable(told.join(QLatin1Char(' '))));
    for (const QString &t : std::as_const(told))
        QVERIFY2(t.section(QLatin1Char(' '), 1).startsWith(kAdapter + QLatin1Char(':')),
                 qPrintable(QStringLiteral("another interface's address was told: ") + t));
    ear.node.stop();
    o->stop();
    delete o;
}

// [addr-618] The addresses of this computer's own networks (private 10/8, 172.16/12, 192.168/16, link-local, shared carrier
// space 100.64/10, unique-local IPv6, loopback) and of virtual adapters reached every OctoMX user: a node's presence, its
// relay requests and its searches and lookups are flooded or relayed to the whole mesh, and they carried all of them.
// They may go to a peer that is itself on such an address only; over I2P only the I2P destination
void TstNetPolicy::localAddressesToldToNoMesh()
{
    for (const char *a : {"10.1.2.3", "172.16.0.9", "172.31.255.1", "192.168.1.20", "100.64.0.1", "100.127.255.254", "169.254.10.20",
                          "127.0.0.1", "127.8.9.1", "::1", "fe80::7", "fd00::7", "fc12::1", "::ffff:192.168.1.20", "::ffff:127.0.0.1"})
        QVERIFY2(np::localOnlyAddress(QHostAddress(QString::fromLatin1(a))), a);
    for (const char *a : {"192.0.2.7", "198.51.100.7", "203.0.113.9", "172.32.0.1", "172.15.255.1", "100.128.0.1", "100.63.255.1",
                          "11.1.2.3", "2001:db8::7", "::ffff:198.51.100.7"})
        QVERIFY2(!np::localOnlyAddress(QHostAddress(QString::fromLatin1(a))), a);

    QVERIFY(np::virtualAdapter(QStringLiteral("docker0"), QStringLiteral("docker0"), false));
    QVERIFY(np::virtualAdapter(QStringLiteral("vboxnet0"), QString(), false));
    QVERIFY(np::virtualAdapter(QStringLiteral("virbr0"), QString(), false));
    QVERIFY(np::virtualAdapter(QStringLiteral("veth1a2b"), QString(), false));
    QVERIFY(np::virtualAdapter(QStringLiteral("tun0"), QString(), false));
    QVERIFY(np::virtualAdapter(QStringLiteral("ethernet_32775"), QStringLiteral("VirtualBox Host-Only Ethernet Adapter"), false));
    QVERIFY(np::virtualAdapter(QStringLiteral("ethernet_32776"), QStringLiteral("vEthernet (WSL)"), false));
    QVERIFY(np::virtualAdapter(QStringLiteral("whatever"), QStringLiteral("whatever"), true));   // the system says so
    QVERIFY(!np::virtualAdapter(QStringLiteral("eth0"), QStringLiteral("eth0"), false));
    QVERIFY(!np::virtualAdapter(QStringLiteral("wlan0"), QStringLiteral("wlan0"), false));
    QVERIFY(!np::virtualAdapter(QStringLiteral("ethernet_7"), QStringLiteral("Ethernet"), false));
    QVERIFY(!np::virtualAdapter(QStringLiteral("enp3s0"), QStringLiteral("enp3s0"), false));

    QCOMPARE(np::endpointHost(QStringLiteral("192.0.2.7:4662")), QHostAddress(QStringLiteral("192.0.2.7")));
    QCOMPARE(np::endpointHost(QStringLiteral("[2001:db8::7]:4662")), QHostAddress(QStringLiteral("2001:db8::7")));
    QVERIFY(np::endpointHost(QStringLiteral("abcdefghijklmnopqrstuvwxyz234567abcdefghijklmnopqrst.b32.i2p")).isNull());

    const QString b32 = QStringLiteral("abcdefghijklmnopqrstuvwxyz234567abcdefghijklmnopqrst.b32.i2p");
    const QStringList own{b32,
                          QStringLiteral("198.51.100.7:4700"),    // observed by a peer on the Internet
                          QStringLiteral("192.168.1.20:4700"),    // the home network
                          QStringLiteral("10.8.0.2:4700"),        // a VPN's inner address
                          QStringLiteral("100.64.3.4:4700"),      // the carrier's shared space
                          QStringLiteral("169.254.10.20:4700"),
                          QStringLiteral("[fd00::7]:4700"),
                          QStringLiteral("[fe80::7]:4700"),
                          QStringLiteral("203.0.113.9:4700"),     // a virtual adapter's public address
                          QStringLiteral("[2001:db8::7]:4700"),
                          QStringLiteral("127.0.0.1:4700"),
                          QStringLiteral("[::1]:4700")};
    const QList<QHostAddress> virt{QHostAddress(QStringLiteral("203.0.113.9"))};
    // the whole mesh (presence, relay requests, searches, source and hash link lookups): the public ones and the I2P
    // destination, in their order
    QCOMPARE(np::addressesToTell(own, np::TellTo::Mesh, virt),
             (QStringList{b32, QStringLiteral("198.51.100.7:4700"), QStringLiteral("[2001:db8::7]:4700")}));
    // a hello to a peer that is itself on a local-only address: all
    QCOMPARE(np::addressesToTell(own, np::TellTo::LanPeer, virt), own);
    // a link over I2P: the I2P destination alone
    QCOMPARE(np::addressesToTell(own, np::TellTo::I2pLink, virt), QStringList{b32});
    // tests with every node on one computer: loopback for the mesh as well, nothing else of the local ones
    QCOMPARE(np::addressesToTell(own, np::TellTo::Mesh, virt, true),
             (QStringList{b32, QStringLiteral("198.51.100.7:4700"), QStringLiteral("[2001:db8::7]:4700"), QStringLiteral("127.0.0.1:4700"),
                          QStringLiteral("[::1]:4700")}));
}

namespace {
// [addr-618] an OctoMX node with default settings (no adapter chosen, no test options) and a bare peer that dials it at
// `at` and listens to everything the node tells: its hello, its presence, its relay requests, its searches and lookups
struct AddressEar {
    QTemporaryDir dir;
    SimpleSettings s;
    NetworkPlugin *o = nullptr;
    mx::ovl::OverlayPlugin *ov = nullptr;
    ovltest::FakePeer ear;
    QMultiMap<QString, QString> told;   // message kind → an address told
    QSet<QString> kinds;                // the kinds of the flooded messages heard (also those that told no address)
    QStringList identify;               // what the node's librats said in its identify frame
    QString dialled;                    // the address the bare peer dialled (librats lists it beside the identify's)
    quint16 port = 0;
    ~AddressEar()
    {
        ear.node.stop();
        if (o) o->stop();
        delete o;
    }
    // earFrom: the address the bare peer's sockets use (its own address as the node sees it; "" the system's choice)
    bool start(const QString &earFrom = QString())
    {
        qputenv("MX_OVERLAY_DISCOVERY", "0");
        s.setValue(QString(keys::connection::TcpPort), 0);
        s.setValue(QString(keys::identity::ScreenName), QStringLiteral("SampleUser"));
        o = createOverlayPlugin();
        o->init(contextFor(&s, dir.path(), "overlay"));
        o->start();
        if (!QTest::qWaitFor([&] { return o->status().state == ConnState::Error || o->status().listenPort > 0; }, 10000)) return false;
        ov = static_cast<mx::ovl::OverlayPlugin *>(o);
        port = o->status().listenPort;
        if (earFrom.isEmpty() ? !ear.start(dir.path() + QStringLiteral("/ear")) : !startEarFrom(earFrom)) return false;
        QObject::connect(&ear.node, &mx::ovl::RatsNode::topicMessage, &ear.node, [this](const QString &, const QString &, const QByteArray &d) {
            const QJsonObject b = QJsonDocument::fromJson(d.mid(98)).object();   // 'S', version, key (32), signature (64), body
            kinds.insert(b.value(QStringLiteral("t")).toString());
            for (const QJsonValue &v : b.value(QStringLiteral("addrs")).toArray()) told.insert(b.value(QStringLiteral("t")).toString(), v.toString());
        });
        return true;
    }
    // as FakePeer::start, its sockets bound to `from` (tests keep every node to the loopback: this one dials it from a
    // public test address of this computer, so the node sees a peer on the Internet)
    bool startEarFrom(const QString &from)
    {
        const QString d = dir.path() + QStringLiteral("/ear");
        if (!ear.id.loadOrCreate(d + QStringLiteral("/id"))) return false;
        mx::ovl::RatsNodeConfig c;
        c.protocol = QString::fromLatin1(mx::ovl::kOverlayProtocol);
        c.dht = c.mdns = c.reconnect = c.pex = false;
        c.json = false;
        c.pubsub = true;
        c.channels = {QStringLiteral("mx"), QStringLiteral("mxd")};
        c.dataDir = d;
        c.bindAddress = from;
        QObject::connect(&ear.node, &mx::ovl::RatsNode::bytesReceived, &ear.node, [this](const QString &, const QString &ch, const QByteArray &b) {
            QJsonObject o;
            if (ch == QLatin1String("mx") && mx::ovl::decodeControl(b, &o)) ear.received << o;
        });
        return ear.node.start(c);
    }
    bool dial(const QString &host)
    {
        dialled = QStringLiteral("%1:%2").arg(host, QString::number(port));
        ear.node.connectTo(dialled);
        if (!ovltest::waitFor([&] { return ear.node.peerCount() == 1; }, 15000)) return false;
        ear.hello(ov->nodeId());
        for (const char *t : {"mx/search", "mx/presence", "mx/relay"}) ear.node.subscribe(QString::fromLatin1(t));
        QTest::qWait(2500);
        return true;
    }
    // every message that tells the node's addresses, once
    void provoke()
    {
        SearchQuery q;
        q.text = QStringLiteral("sample show");
        q.id = 7;
        o->search(q);
        FileHashes h;
        h.sha1 = QByteArray(20, '\x5a');
        o->findSources(QStringLiteral("dl-1"), h, 1000000, QStringLiteral("Sample Show.mkv"));
        FileHashes k;
        k.sha1 = QByteArray(20, '\x5b');
        o->lookupHashLinks(k, 1000001);
        s.setValue(QString(keys::identity::ScreenName), QStringLiteral("SampleUser2"));   // a new presence
        // a user whose node is not linked: a browse of its files asks the mesh to reach it ("reach")
        mx::ovl::Identity other;
        other.loadOrCreate(dir.path() + QStringLiteral("/other"));
        QJsonObject b;
        b[QStringLiteral("t")] = QStringLiteral("presence");
        b[QStringLiteral("v")] = 1;
        b[QStringLiteral("id")] = QStringLiteral("0123456789abcdef");
        b[QStringLiteral("ts")] = double(QDateTime::currentMSecsSinceEpoch());
        b[QStringLiteral("name")] = QStringLiteral("SampleOther");
        b[QStringLiteral("node")] = QString(64, QLatin1Char('e'));
        b[QStringLiteral("x")] = QString::fromLatin1(other.boxPublicKey().toHex());
        b[QStringLiteral("addrs")] = QJsonArray();
        const QByteArray body = QJsonDocument(b).toJson(QJsonDocument::Compact);
        QByteArray env("S");
        env.append(char(1));
        env.append(other.publicKey());
        env.append(other.sign(QByteArray(mx::ovl::kOverlayProtocol) + QByteArrayLiteral("\nmx/presence\n") + body));
        env.append(body);
        ear.node.publish(QStringLiteral("mx/presence"), env);
        QTest::qWait(1500);
        UserRef u;
        u.net = Net::Overlay;
        u.id = other.userId();
        u.name = QStringLiteral("SampleOther");
        ov->browse(9, u);
    }
    void collect()
    {
        for (const QJsonObject &m : std::as_const(ear.received))
            if (m.value(QStringLiteral("t")).toString() == QLatin1String("hello"))
                for (const QJsonValue &v : m.value(QStringLiteral("addrs")).toArray()) told.insert(QStringLiteral("hello"), v.toString());
        for (const mx::ovl::RatsPeer &p : ear.node.peers())
            for (const QString &a : p.addresses)
                if (a != dialled) identify << a;
    }
    QString dump() const
    {
        QStringList l;
        for (auto it = told.cbegin(); it != told.cend(); ++it) l << it.key() + QLatin1Char(' ') + it.value();
        for (const QString &a : identify) l << QStringLiteral("identify ") + a;
        return l.join(QStringLiteral(", "));
    }
};
bool haveAddress(const char *a)
{
    return QNetworkInterface::allAddresses().contains(QHostAddress(QString::fromLatin1(a)));
}
bool localOnlyEndpoint(const QString &e)
{
    const QHostAddress h = np::endpointHost(e);
    return !h.isNull() && np::localOnlyAddress(h);
}
} // namespace

// [addr-618] a peer on this computer (loopback, a local-only address) hears the node's local addresses in its hello; the
// presence, the relay request and the searches and lookups (heard by every user of the mesh) carry none
void TstNetPolicy::overlayTellsLocalAddressesToLocalPeersOnly()
{
    AddressEar e;
    QVERIFY(e.start());
    if (e.o->status().state == ConnState::Error) QSKIP("the overlay does not start here");
    QVERIFY(e.dial(QStringLiteral("127.0.0.1")));
    e.provoke();
    const QStringList kinds{QStringLiteral("q"), QStringLiteral("src_q"), QStringLiteral("hl_q"), QStringLiteral("presence"), QStringLiteral("reach")};
    // every kind was sent (an empty list of addresses is a message too: it is seen through its kind)
    QVERIFY2(ovltest::waitFor([&] { for (const QString &k : kinds) if (!e.kinds.contains(k)) return false; return true; }, 15000),
             qPrintable(QStringLiteral("heard only: ") + QStringList(e.kinds.begin(), e.kinds.end()).join(QLatin1Char(' '))));
    e.collect();
    qInfo().noquote() << "the node told a peer on this computer:" << e.dump();
    const QString loop = QStringLiteral("127.0.0.1:%1").arg(e.port);
    QVERIFY2(e.told.values(QStringLiteral("hello")).contains(loop), qPrintable(e.dump()));
    for (const QString &k : kinds)
        for (const QString &a : e.told.values(k)) QVERIFY2(!localOnlyEndpoint(a), qPrintable(k + QStringLiteral(" told the mesh ") + a));
    if (haveAddress("192.0.2.1")) {   // [addr-618] a public address of this computer (the namespace's test address)
        const QString pub = QStringLiteral("192.0.2.1:%1").arg(e.port);
        for (const QString &k : kinds)
            QVERIFY2(e.told.values(k).contains(pub), qPrintable(k + QStringLiteral(" lacks the public address: ") + e.dump()));
    }
}

// [addr-618] a peer on the Internet (here: a public test address of this computer) hears no local address of the node,
// neither in its hello nor in the identify frame of the node's librats
void TstNetPolicy::overlayTellsPublicPeerNoLocalAddress()
{
    if (!haveAddress("192.0.2.1")) QSKIP("no public test address 192.0.2.1 here (ip addr add 192.0.2.1/32 dev lo in the test namespace)");
    AddressEar e;
    QVERIFY(e.start(QStringLiteral("192.0.2.1")));
    if (e.o->status().state == ConnState::Error) QSKIP("the overlay does not start here");
    QVERIFY(e.dial(QStringLiteral("127.0.0.1")));   // from 192.0.2.1 (the nodes of tests listen on the loopback only)
    e.provoke();
    QTest::qWait(3000);
    e.collect();
    qInfo().noquote() << "the node told a peer on the Internet:" << e.dump();
    const QString pub = QStringLiteral("192.0.2.1:%1").arg(e.port);
    QVERIFY2(e.told.values(QStringLiteral("hello")).contains(pub), qPrintable(e.dump()));
    QVERIFY2(!e.ear.node.peers().isEmpty(), "the identify frame was not heard");
    for (auto it = e.told.cbegin(); it != e.told.cend(); ++it)
        QVERIFY2(!localOnlyEndpoint(it.value()), qPrintable(it.key() + QStringLiteral(" told a peer on the Internet ") + it.value()));
    for (const QString &a : std::as_const(e.identify)) QVERIFY2(!localOnlyEndpoint(a), qPrintable(QStringLiteral("identify told ") + a));
}

// [addr-618] round 3: a user "also over I2P" is a clear-net user as well: its presence carries its clear-net addresses
// (only a link that runs over I2P hears its I2P destination alone). A clear-net user who knows it from a presence
// relayed by a third one browses its files, sends it a private message and downloads a file from it
void TstNetPolicy::clearNetUserReachesAUserAlsoOverI2p()
{
    mx::registerMetaTypes();
    i2ptest::FakeSam sam;
    std::unique_ptr<mx::I2p> i2p;
    ovltest::Instance also(QStringLiteral("SampleAlso"), QString(), 0, [&](mx::PluginContext &ctx, mx::SimpleSettings &s) {
        s.setValue(QString(keys::i2p::Enabled), true);
        s.setValue(QString(keys::i2p::OwnRouter), sam.address());
        s.setValue(QString(keys::i2p::Trackers), QStringList());
        s.setValue(QString(keys::i2p::OverlayMode), QStringLiteral("also"));
        s.setValue(QString(keys::i2p::OverlayTrackers), false);
        i2p = std::make_unique<mx::I2p>(&s, ctx.profileDir);
        i2p->setActive(true);
        ctx.i2p = i2p.get();
    });
    ovltest::Instance relay(QStringLiteral("SampleRelay")), open(QStringLiteral("SampleOpen"));
    const mx::SharedFile f = also.library.addGenerated(also.profile, QStringLiteral("Sample Show.bin"), 300 * 1024 + 7, 61);
    for (ovltest::Instance *i : {&also, &relay, &open}) i->start();
    also.setShared();
    QVERIFY(ovltest::waitFor([&] { return also.plugin->node() && !also.plugin->node()->i2pAddress().isEmpty(); }, 15000));
    QVERIFY(ovltest::link(relay, open));
    QVERIFY(ovltest::link(relay, also));
    QVERIFY2(ovltest::waitFor([&] { return open.plugin->isUserOnline(also.me()); }, 20000), "the presence of the user also over I2P did not come");
    // its presence names where to dial it on the clear net (it named the I2P destination alone, and the clear-net user
    // reached it only through the third one's relay)
    const auto *held = open.plugin->user(also.me().id);
    QVERIFY(held);
    QStringList clearNet = held->addrs;
    clearNet.removeIf([](const QString &a) { return a.endsWith(QLatin1String(".i2p")); });
    qInfo().noquote() << "the presence held by the clear-net user names" << held->addrs.join(QStringLiteral(", "));
    QVERIFY2(!clearNet.isEmpty(), qPrintable(QStringLiteral("no clear-net address in the presence: ") + held->addrs.join(QLatin1Char(' '))));
    // browse
    QSignalSpy browsed(open.plugin, &NetworkPlugin::browseResults);
    open.plugin->browse(5, also.me());
    const auto listed = [&] {
        for (const auto &a : browsed)
            for (const BrowseEntry &e : a.at(2).value<QList<BrowseEntry>>())
                if (e.path.endsWith(QLatin1String("Sample Show.bin"))) return true;
        return false;
    };
    QVERIFY2(ovltest::waitFor(listed, 20000), "no browse answer from the user also over I2P");
    // a private message
    QSignalSpy rx(also.events, &mx::ChatEvents::messageReceived);
    open.chat->sendPrivateMessage(also.me(), QStringLiteral("hello from the clear net"));
    const auto heard = [&] {
        for (const auto &a : rx)
            if (a.first().value<mx::ChatMessage>().text == QLatin1String("hello from the clear net")) return true;
        return false;
    };
    QVERIFY2(ovltest::waitFor(heard, 20000), "the private message did not arrive");
    // a download
    mx::SearchSource src;
    src.net = Net::Overlay;
    src.user = also.me();
    src.extra.insert(QStringLiteral("node"), also.plugin->nodeId());
    FileHashes h;
    h.sha1 = f.hashes.sha1;
    std::unique_ptr<RangeSource> rs(open.plugin->openSource(QStringLiteral("dl-also"), h, f.size, src));
    QVERIFY(rs);
    QByteArray got;
    bool failed = false;
    QObject::connect(rs.get(), &RangeSource::data, rs.get(), [&](qint64 off, const QByteArray &b) {
        if (off != got.size()) failed = true;
        got.append(b);
    });
    QObject::connect(rs.get(), &RangeSource::requestFinished, rs.get(), [&](qint64, qint64, bool ok, const QString &) { failed |= !ok; });
    rs->open();
    QVERIFY2(ovltest::waitFor([&] { return rs->state() == RangeSource::Ready || rs->state() == RangeSource::Failed; }, 20000), "the source did not open");
    QCOMPARE(rs->state(), RangeSource::Ready);
    rs->request(0, f.size);
    QVERIFY2(ovltest::waitFor([&] { return failed || got.size() == f.size; }, 30000), qPrintable(QString::number(got.size())));
    QVERIFY(!failed);
    QCOMPARE(QCryptographicHash::hash(got, QCryptographicHash::Sha1), f.hashes.sha1);
    QVERIFY2(open.plugin->node()->isConnected(also.plugin->nodeId()), "the clear-net user has no direct link to the user also over I2P");
    qInfo("the clear-net user browsed, messaged and downloaded %lld bytes from the user also over I2P (I2P address %s)",
          static_cast<long long>(got.size()), qPrintable(also.plugin->node()->i2pAddress().left(12)));
    rs->close();
    rs.release()->deleteLater();   // as the engine does
}

namespace {
std::atomic<int> g_notOpen{0};
QtMessageHandler g_before = nullptr;
void notOpenHandler(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    if (msg.contains(QLatin1String("device not open"))) ++g_notOpen;
    if (g_before) g_before(type, ctx, msg);
}
} // namespace

// [pub-618] A server that takes the connection and never answers: Qt's transfer timeout ends the reply, and closes it
// before it says finished. A handler that reads it then printed "QIODevice::read (...): device not open" (issue 78's
// report, from a list of caches, servers or the router asked in the background); replyBody() reads nothing then
void TstNetPolicy::timedOutReplyReadsNothing()
{
    QTcpServer silent;
    QVERIFY(silent.listen(QHostAddress::LocalHost));
    QList<QTcpSocket *> held;
    connect(&silent, &QTcpServer::newConnection, this, [&] { while (QTcpSocket *t = silent.nextPendingConnection()) held << t; });
    QNetworkAccessManager nam;
    nam.setProxy(QNetworkProxy::NoProxy);
    QNetworkRequest req(QUrl(QStringLiteral("http://127.0.0.1:%1/list").arg(silent.serverPort())));
    req.setTransferTimeout(400);
    QNetworkReply *r = nam.get(req);
    bool openAtFinish = true;
    QByteArray body("x"), plain;
    g_notOpen = 0;
    g_before = qInstallMessageHandler(notOpenHandler);
    connect(r, &QNetworkReply::finished, this, [&] {
        openAtFinish = r->isOpen();
        body = np::replyBody(r, 4096);
        const int before = g_notOpen.load();
        plain = r->readAll();   // what the handlers did
        qInfo("a timed-out reply read as before: %d warning(s)", g_notOpen.load() - before);
    });
    QTRY_VERIFY_WITH_TIMEOUT(r->isFinished(), 10000);
    const int warnings = g_notOpen.load();
    qInstallMessageHandler(g_before);
    QCOMPARE(r->error(), QNetworkReply::TimeoutError);
    QVERIFY(!openAtFinish);   // closed before finished: the cause
    QVERIFY(body.isEmpty());
    QCOMPARE(warnings, 1);    // only the plain read warned
    r->deleteLater();
    qDeleteAll(held);
}

QTEST_GUILESS_MAIN(TstNetPolicy)
#include "tst_netpolicy.moc"
