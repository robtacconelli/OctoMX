// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-618] mx::netpolicy::hostClass(): LOCAL (this computer or its network) or OUTSIDE (the internet), for the host
// as QUrl gives it, the odd spellings QUrl accepts included (each row also pins what QUrl::host() gives).
#include <QtCore/QScopeGuard>
#include <QtCore/QUrl>
#include <QtCore/QUrlQuery>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QtTest>

#include "core/diag/active_checks.h"
#include "mx/net_policy.h"

using mx::netpolicy::HostClass;
namespace np = mx::netpolicy;

class TstHostClass : public QObject {
    Q_OBJECT
private slots:
    void spellings_data();
    void spellings();
    void hostTexts();
    void addresses();
    void testHookOnlyWhereAsked();
    void aLinkIsNotSentHomeByTheInternet();
    void theConnectionTestStaysOutOfHomeToo();
};

namespace {
// [maps-618] a web server of the test: /to?u=<url> answers 302 to <url>, anything else 200 "ok"; it counts what it was asked
class HopSite : public QTcpServer {
public:
    int asked = 0;
    HopSite()
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = nextPendingConnection()) {
                connect(s, &QTcpSocket::readyRead, s, [this, s] {
                    const QByteArray req = s->readAll();
                    if (!req.contains("\r\n\r\n")) return;
                    ++asked;
                    const QUrl target(QString::fromLatin1("http://x" + req.split(' ').value(1)));
                    if (target.path() == QLatin1String("/to")) {
                        const QByteArray to = QUrlQuery(target).queryItemValue(QStringLiteral("u"), QUrl::FullyDecoded).toLatin1();
                        s->write("HTTP/1.1 302 Found\r\nLocation: " + to + "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
                    } else {
                        s->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 2\r\n\r\nok");
                    }
                    s->disconnectFromHost();
                });
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });
        listen(QHostAddress::LocalHost);
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(serverPort()); }
    QString via(const QString &to) const { return base() + QStringLiteral("/to?u=") + QString::fromLatin1(QUrl::toPercentEncoding(to)); }
};

struct Done {
    bool home = false;
    QNetworkReply::NetworkError error = QNetworkReply::NoError;
    QByteArray body;
};

Done fetch(QNetworkAccessManager *nam, const QString &url, np::LinkVerb verb = np::LinkVerb::Get)
{
    QNetworkReply *r = np::sendLink(nam, QNetworkRequest(QUrl(url)), nullptr, verb);
    Done d;
    if (!QTest::qWaitFor([r] { return r->isFinished(); }, 15000)) qWarning("no end: %s", qPrintable(url));
    d.home = np::redirectedHome(r);
    d.error = r->error();
    d.body = r->readAll();
    delete r;
    return d;
}
} // namespace

void TstHostClass::spellings_data()
{
    QTest::addColumn<QString>("url");
    QTest::addColumn<QString>("host");   // what QUrl::host() gives
    QTest::addColumn<bool>("local");
    auto row = [](const char *name, const QString &url, const QString &host, bool local) {
        QTest::newRow(name) << url << host << local;
    };
    // the odd IPv4 spellings: QUrl reads them as inet_aton does and gives a dotted quad
    row("decimal", "http://2130706433/x", "127.0.0.1", true);
    row("hex", "http://0x7f.0.0.1/x", "127.0.0.1", true);
    row("hex whole", "http://0x7f000001/x", "127.0.0.1", true);
    row("octal", "http://0177.0.0.1/x", "127.0.0.1", true);
    row("short", "http://127.1/x", "127.0.0.1", true);
    row("hex short", "http://0x7f.1/x", "127.0.0.1", true);
    row("leading zeros", "http://127.000.000.001/x", "127.0.0.1", true);
    row("zero", "http://0/x", "0.0.0.0", true);
    row("percent", "http://%31%32%37.0.0.1/x", "127.0.0.1", true);
    row("full width digits", QString::fromUtf8("http://\xef\xbc\x91\xef\xbc\x92\xef\xbc\x97.0.0.1/x"), "127.0.0.1", true);
    row("backslash before at", "http://evil.example\\@127.0.0.1/x", "127.0.0.1", true);
    row("user info", "http://someone@192.168.1.1/x", "192.168.1.1", true);
    // QUrl keeps a trailing dot: dropped here
    row("localhost dot", "http://localhost./x", "localhost.", true);
    row("address dot", "http://127.0.0.1./x", "127.0.0.1.", true);
    row("hex short dot", "http://0x7f.1./x", "0x7f.1.", true);              // read again once the dot is gone
    row("decimal dot", "http://2130706433./x", "2130706433.", true);
    row("octal dot", "http://0177.0.0.1./x", "0177.0.0.1.", true);
    row("upper case", "http://LOCALHOST/x", "localhost", true);
    row("lan upper", "http://Router.LAN/x", "router.lan", true);
    row("local dot", "http://nas.local./x", "nas.local.", true);
    row("home.arpa", "http://printer.home.arpa/x", "printer.home.arpa", true);
    row("internal", "http://svc.internal/x", "svc.internal", true);
    row("sub localhost", "http://app.localhost/x", "app.localhost", true);
    row("one label", "http://router/x", "router", true);
    // IPv6
    row("zone id", "http://[fe80::1%25eth0]/x", "fe80::1%eth0", true);
    row("mapped", "http://[::ffff:127.0.0.1]/x", "::ffff:127.0.0.1", true);
    row("mapped hex", "http://[::ffff:7f00:1]/x", "::ffff:127.0.0.1", true);
    row("mapped long", "http://[0:0:0:0:0:ffff:7f00:1]/x", "::ffff:127.0.0.1", true);
    row("mapped private", "http://[::ffff:192.168.1.1]/x", "::ffff:192.168.1.1", true);
    row("compatible", "http://[::127.0.0.1]/x", "::127.0.0.1", true);
    row("compatible private", "http://[::10.0.0.1]/x", "::10.0.0.1", true);
    row("unspecified", "http://[::]/x", "::", true);
    row("loopback port", "http://[::1]:8080/x", "::1", true);
    row("unique local fd", "http://[fd00::1]/x", "fd00::1", true);
    row("unique local fc", "http://[fc00::1]/x", "fc00::1", true);
    // the ranges
    row("ten", "http://10.1.2.3/", "10.1.2.3", true);
    row("172.16", "http://172.16.0.1/", "172.16.0.1", true);
    row("172.31", "http://172.31.255.255/", "172.31.255.255", true);
    row("192.168", "http://192.168.1.1/", "192.168.1.1", true);
    row("link local", "http://169.254.1.1/", "169.254.1.1", true);
    row("carrier nat", "http://100.64.0.1/", "100.64.0.1", true);
    row("carrier nat top", "http://100.127.255.254/", "100.127.255.254", true);
    row("zero net", "http://0.1.2.3/", "0.1.2.3", true);
    // OUTSIDE
    row("172.32", "http://172.32.0.1/", "172.32.0.1", false);
    row("100.128", "http://100.128.0.1/", "100.128.0.1", false);
    row("public", "http://8.8.8.8/", "8.8.8.8", false);
    row("public v6", "http://[2001:db8::1]/", "2001:db8::1", false);
    row("mapped public", "http://[::ffff:8.8.8.8]/", "::ffff:8.8.8.8", false);
    row("siit translated", "http://[::ffff:0:127.0.0.1]/", "::ffff:0:7f00:1", false);
    row("nat64", "http://[64:ff9b::7f00:1]/", "64:ff9b::7f00:1", false);
    row("6to4", "http://[2002:7f00:1::]/", "2002:7f00:1::", false);
    row("name", "https://archive.org/x", "archive.org", false);
    row("name resolving locally", "http://127.0.0.1.nip.io/x", "127.0.0.1.nip.io", false);   // checked when sent
    row("not an address", "http://08.0.0.1/x", "08.0.0.1", false);   // neither QUrl nor inet_aton reads it: a name
    row("over 255", "http://256.0.0.1/x", "256.0.0.1", false);
    row("localhost prefix", "http://localhost.example.com/x", "localhost.example.com", false);
    row("local inside", "http://shop.local.example.com/x", "shop.local.example.com", false);
}

void TstHostClass::spellings()
{
    QFETCH(QString, url);
    QFETCH(QString, host);
    QFETCH(bool, local);
    const QUrl u(url);
    QVERIFY(u.isValid());
    QCOMPARE(u.host(), host);
    QCOMPARE(np::hostClassOf(u), local ? HostClass::Local : HostClass::Outside);
    QCOMPARE(np::hostClass(u.host()), local ? HostClass::Local : HostClass::Outside);
    QCOMPARE(np::hostClassOf(QUrl(url, QUrl::TolerantMode)), local ? HostClass::Local : HostClass::Outside);
}

void TstHostClass::hostTexts()
{
    QCOMPARE(np::hostClass(QStringLiteral("[::1]")), HostClass::Local);
    QCOMPARE(np::hostClass(QStringLiteral("FE80::1%eth0")), HostClass::Local);
    QCOMPARE(np::hostClass(QStringLiteral(" localhost.. ")), HostClass::Local);
    QCOMPARE(np::hostClass(QStringLiteral("0x7f.1.")), HostClass::Local);   // read again once the dot is gone
    QCOMPARE(np::hostClass(QStringLiteral("example.com.")), HostClass::Outside);
    // a host text not from QUrl is read as QUrl reads one: full width letters and dot are "a.example" (QHostAddress
    // reads the odd IPv4 spellings by itself)
    QCOMPARE(np::hostClass(QString::fromUtf8("\xef\xbd\x81\xef\xbc\x8e\xef\xbd\x85\xef\xbd\x98\xef\xbd\x81\xef\xbd\x8d\xef\xbd\x90\xef\xbd\x8c\xef\xbd\x85")),
             HostClass::Outside);
    QCOMPARE(np::hostClass(QString::fromUtf8("\xef\xbc\xac\xef\xbc\xaf\xef\xbc\xa3\xef\xbc\xa1\xef\xbc\xac\xef\xbc\xa8\xef\xbc\xaf\xef\xbc\xb3\xef\xbc\xb4")),
             HostClass::Local);   // LOCALHOST in full width
    QCOMPARE(np::hostClass(QString()), HostClass::Local);                   // no dot
}

void TstHostClass::addresses()
{
    QCOMPARE(np::addressClass(QHostAddress(QStringLiteral("127.0.0.1"))), HostClass::Local);
    QCOMPARE(np::addressClass(QHostAddress(QStringLiteral("::1"))), HostClass::Local);
    QCOMPARE(np::addressClass(QHostAddress(QStringLiteral("::ffff:10.0.0.7"))), HostClass::Local);
    QCOMPARE(np::addressClass(QHostAddress(QStringLiteral("::192.168.0.1"))), HostClass::Local);
    QCOMPARE(np::addressClass(QHostAddress(QStringLiteral("fe80::1%2"))), HostClass::Local);
    QCOMPARE(np::addressClass(QHostAddress(QStringLiteral("203.0.113.9"))), HostClass::Outside);
    QCOMPARE(np::addressClass(QHostAddress(QStringLiteral("2606:4700::1"))), HostClass::Outside);
}

void TstHostClass::testHookOnlyWhereAsked()
{
#ifdef MX_HOST_CLASS_TEST_HOOKS
    np::setOutsideForTest({QStringLiteral("127.0.0.1:5000"), QStringLiteral("[::1]:5000"), QStringLiteral("router")});
    QCOMPARE(np::hostClassOf(QUrl(QStringLiteral("http://127.0.0.1:5000/x"))), HostClass::Outside);
    QCOMPARE(np::hostClassOf(QUrl(QStringLiteral("http://127.0.0.1:5001/x"))), HostClass::Local);
    QCOMPARE(np::hostClassOf(QUrl(QStringLiteral("http://[::1]:5000/x"))), HostClass::Outside);
    QCOMPARE(np::hostClassOf(QUrl(QStringLiteral("http://2130706433:5000/x"))), HostClass::Outside);
    QCOMPARE(np::hostClass(QStringLiteral("127.0.0.1")), HostClass::Local);   // no port: not that endpoint
    QCOMPARE(np::hostClass(QStringLiteral("router")), HostClass::Outside);
    QCOMPARE(np::addressClass(QHostAddress(QStringLiteral("127.0.0.1")), 5000), HostClass::Outside);
    QCOMPARE(np::addressClass(QHostAddress(QStringLiteral("::1")), 5000), HostClass::Outside);
    QCOMPARE(np::addressClass(QHostAddress(QStringLiteral("127.0.0.1")), 80), HostClass::Local);
    np::setOutsideForTest({});
    QCOMPARE(np::hostClassOf(QUrl(QStringLiteral("http://127.0.0.1:5000/x"))), HostClass::Local);
#else
    QSKIP("a build without test hooks");
#endif
}

// [maps-618] mx::netpolicy::sendLink(): the one gate of the links fetched outside src/net/http and src/net/web (the .torrent of
// a link, the lists of servers, nodes and caches, the update check, the Connection Test). A server of the test stands
// for the internet (the test hook), another one is this computer
void TstHostClass::aLinkIsNotSentHomeByTheInternet()
{
#ifdef MX_HOST_CLASS_TEST_HOOKS
    HopSite net, home;
    const QString netPort = QString::number(net.serverPort());
    np::setOutsideForTest({QStringLiteral("127.0.0.1:") + netPort, QStringLiteral("[::1]:") + netPort, QStringLiteral("localhost")});
    const auto unmark = qScopeGuard([] { np::setOutsideForTest({}); });
    QNetworkAccessManager nam;
    // from the internet home: refused, home never asked; the reply says why
    Done d = fetch(&nam, net.via(home.base() + QStringLiteral("/x")));
    QVERIFY(d.home);
    QCOMPARE(d.error, QNetworkReply::OperationCanceledError);
    QCOMPARE(home.asked, 0);
    QCOMPARE(np::redirectedHomeText(), QStringLiteral("Redirected from the internet to this computer or its network: refused"));
    // out, out, home: refused at the last hop
    d = fetch(&nam, net.via(net.via(home.base() + QStringLiteral("/x"))));
    QVERIFY(d.home);
    QCOMPARE(net.asked, 3);
    QCOMPARE(home.asked, 0);
    // the same for a HEAD (the Connection Test's) and for a name that resolves home ("localhost" stands for a name of
    // the internet here; on the port of `home` its addresses are this computer)
    d = fetch(&nam, net.via(home.base() + QStringLiteral("/x")), np::LinkVerb::Head);
    QVERIFY(d.home);
    d = fetch(&nam, net.via(QStringLiteral("http://localhost:%1/x").arg(home.serverPort())));
    QVERIFY(d.home);
    QCOMPARE(home.asked, 0);
    // home to the internet, out to out, home to home: followed
    d = fetch(&nam, home.via(net.base() + QStringLiteral("/x")));
    QVERIFY(!d.home);
    QCOMPARE(d.body, QByteArray("ok"));
    d = fetch(&nam, net.via(net.base() + QStringLiteral("/y")));
    QCOMPARE(d.body, QByteArray("ok"));
    d = fetch(&nam, home.via(home.via(home.base() + QStringLiteral("/z"))));
    QCOMPARE(d.body, QByteArray("ok"));
    // another scheme is not followed (as Qt's NoLessSafeRedirectPolicy), and it is not "home"
    d = fetch(&nam, home.via(QStringLiteral("file:///etc/hostname")));
    QVERIFY(!d.home);
    QVERIFY(d.error != QNetworkReply::NoError);
    QVERIFY(d.body.isEmpty());
#else
    QSKIP("a build without test hooks");
#endif
}

// [maps-618] the Connection Test's HTTP check (diag::httpReach(), a host of a web index or of an HTTP download)
void TstHostClass::theConnectionTestStaysOutOfHomeToo()
{
#ifdef MX_HOST_CLASS_TEST_HOOKS
    HopSite net, home;
    np::setOutsideForTest({QStringLiteral("127.0.0.1:%1").arg(net.serverPort())});
    const auto unmark = qScopeGuard([] { np::setOutsideForTest({}); });
    QNetworkAccessManager nam;
    bool done = false;
    mx::diag::CheckResult got;
    QObject ctx;
    mx::diag::httpReach(&ctx, &nam, net.via(home.base() + QStringLiteral("/x")), 10000, [&](const mx::diag::CheckResult &r) {
        got = r;
        done = true;
    });
    QVERIFY(QTest::qWaitFor([&] { return done; }, 15000));
    QVERIFY(!got.ok);
    QCOMPARE(got.error, QStringLiteral("Redirected from the internet to this computer or its network: refused"));
    QCOMPARE(home.asked, 0);
#else
    QSKIP("a build without test hooks");
#endif
}

QTEST_GUILESS_MAIN(TstHostClass)
#include "tst_host_class.moc"
