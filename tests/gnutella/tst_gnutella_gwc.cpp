// SPDX-License-Identifier: GPL-3.0-or-later
// Lists of the real plugin that grow while network input is read. A GWebCache reply (from a web cache on the loopback)
// that names many new caches makes the list of caches grow (and move in memory) while the reply is read: the answering
// cache's own record (successes, failures, time of the last success) must still be written into the list as it is
// after the reply, not into the list's old storage. A query hit for a download whose sources are looked for: a slot of
// sourcesFound that asks for the sources of many other downloads makes the plugin's table of looked-for downloads grow
// while the hit is read. The list of caches holds 100: what the network names enters a few at a time and only while
// there is room, the built-in caches and the user's always enter, a named cache that keeps failing leaves.
#include "gnut_plugin_impl.h"
#include "test_support.h"
#include "up_stub.h"
#include "mx/net_policy.h"

#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QScopeGuard>
#include <QtCore/QTemporaryDir>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QtTest>

using namespace mx::gnut;
using namespace gnuttest;

namespace {

// the built-in caches (internet addresses) marked as failed three times just now: only the test's cache is asked
void retireBuiltinCaches(const QString &dataDir)
{
    QDir().mkpath(dataDir);
    const qint64 now = nowSecs();
    auto entries = [now](const QStringList &urls) {
        QJsonArray a;
        for (const QString &u : urls) {
            QJsonObject o;
            o[QStringLiteral("url")] = u;
            o[QStringLiteral("attempt")] = double(now);
            o[QStringLiteral("success")] = 0;
            o[QStringLiteral("ok")] = 0;
            o[QStringLiteral("fail")] = 3;
            a << o;
        }
        return a;
    };
    QJsonObject root;
    root[QStringLiteral("hosts")] = QJsonArray();
    root[QStringLiteral("gwcs")] = entries(defaultGwcs());
    root[QStringLiteral("uhcs")] = entries(defaultUhcs());
    QFile f(dataDir + QStringLiteral("/hosts.json"));
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(QJsonDocument(root).toJson());
}

// a web cache on the loopback: every request is answered with the same body
struct WebCache {
    QTcpServer server;
    QByteArray body;
    int requests = 0;
    bool listen(const QHostAddress &at = QHostAddress(QHostAddress::LocalHost))
    {
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                QObject::connect(s, &QTcpSocket::readyRead, s, [this, s] {
                    if (!s->readAll().contains("GET ")) return;
                    ++requests;
                    s->write("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nConnection: close\r\nContent-Length: " +
                             QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    s->disconnectFromHost();
                });
                QObject::connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            }
        });
        return server.listen(at, 0);
    }
};

QJsonObject cacheRecord(const QString &hostsJson, const QString &url, int *count)
{
    QFile f(hostsJson);
    if (!f.open(QIODevice::ReadOnly)) return {};
    const QJsonArray gwcs = QJsonDocument::fromJson(f.readAll()).object().value(QStringLiteral("gwcs")).toArray();
    *count = int(gwcs.size());
    for (const QJsonValue &v : gwcs)
        if (v.toObject().value(QStringLiteral("url")).toString() == url) return v.toObject();
    return {};
}

} // namespace

class TstGnutellaGwc : public QObject {
    Q_OBJECT
private slots:
    void answeringCacheRecordedWhenTheListGrows();
    void queryHitWhileTheSourcesSlotAddsDownloads();
    void cacheTheUserNamesIsAskedWhenTheListIsFull();
    void cacheListRules();
    void namedCacheThatLeadsHereIsNotAsked();
};

void TstGnutellaGwc::answeringCacheRecordedWhenTheListGrows()
{
    WebCache cache;
    for (int i = 0; i < 80; ++i) cache.body += "U|http://cache" + QByteArray::number(i) + ".example/gwc.php\n";
    QVERIFY(cache.listen());
    const QString url = QStringLiteral("http://127.0.0.1:%1/gwc.php").arg(cache.server.serverPort());

    QTemporaryDir dir(QDir::currentPath() + QStringLiteral("/gnut-gwc-XXXXXX"));
    QVERIFY(dir.isValid());
    const QString profile = dir.filePath(QStringLiteral("profile"));
    retireBuiltinCaches(profile + QStringLiteral("/gnutella"));
    MemSettings s;
    FileLibrary lib;
    CountingLimiter lim;
    s.setValue(QStringLiteral("gnutella/enabled"), true);
    s.setValue(QStringLiteral("gnutella/port"), 0);
    s.setValue(QStringLiteral("gnutella/autoBootstrap"), true);
    s.setValue(QStringLiteral("gnutella/bootstrapHosts"), QStringList());
    s.setValue(QStringLiteral("gnutella/udpHostCaches"), QStringList());
    s.setValue(QStringLiteral("gnutella/gwebcaches"), QStringList{url});
    auto *p = new GnutellaPlugin;
    p->init(makeContext(&s, &lib, &lim, profile));
    QString logged;
    connect(p, &mx::NetworkPlugin::logMessage, this, [&logged](const QString &l) { if (l.startsWith(QLatin1String("GWebCache"))) logged = l; });
    p->start();
    QTRY_VERIFY_WITH_TIMEOUT(!logged.isEmpty(), 25000);
    QVERIFY2(logged.contains(QLatin1String(": ok (0 new hosts, 8 caches)")), qPrintable(logged));   // 8 of 80 taken
    const qint64 asked = nowSecs();
    p->stop();   // writes the host cache
    delete p;
    QCOMPARE(cache.requests, 1);

    int count = 0;
    const QJsonObject rec = cacheRecord(profile + QStringLiteral("/gnutella/hosts.json"), url, &count);
    QVERIFY2(!rec.isEmpty(), "the test's cache is in the list");
    QCOMPARE(count, defaultGwcs().size() + 1 + 8);                       // the list grew (and moved) by 8
    QCOMPARE(rec.value(QStringLiteral("ok")).toInt(), 1);                // the success counted in the list as it is now
    QCOMPARE(rec.value(QStringLiteral("fail")).toInt(), 0);
    QVERIFY(qint64(rec.value(QStringLiteral("success")).toDouble()) >= asked - 5);
}

void TstGnutellaGwc::queryHitWhileTheSourcesSlotAddsDownloads()
{
    UpStub up;
    QTemporaryDir dir(QDir::currentPath() + QStringLiteral("/gnut-finders-XXXXXX"));
    QVERIFY(dir.isValid());
    MemSettings s;
    FileLibrary lib;
    CountingLimiter lim;
    s.setValue(QStringLiteral("gnutella/enabled"), true);
    s.setValue(QStringLiteral("gnutella/port"), 0);
    s.setValue(QStringLiteral("gnutella/maxUltrapeers"), 1);
    s.setValue(QStringLiteral("gnutella/bootstrapHosts"), QStringList{QStringLiteral("127.0.0.1:%1").arg(up.port())});
    s.setValue(QStringLiteral("gnutella/autoBootstrap"), false);
    s.setValue(QStringLiteral("connection/firewalled"), QStringLiteral("open"));
    GnutellaPlugin p;
    p.init(makeContext(&s, &lib, &lim, dir.filePath(QStringLiteral("profile"))));
    p.start();
    QTRY_COMPARE_WITH_TIMEOUT(p.connectedCount(), 1, 20000);
    QTRY_COMPARE_WITH_TIMEOUT(up.peers.size(), 1, 10000);

    const QByteArray sha1(20, 'S');
    mx::FileHashes h;
    h.sha1 = sha1;
    p.findSources(QStringLiteral("dl-a"), h, 5000, QStringLiteral("a commons song.bin"));
    // the first answer asks for the sources of 200 more downloads (the table is rehashed: it moves in memory)
    QStringList foundFor;
    int sources = 0;
    connect(&p, &mx::NetworkPlugin::sourcesFound, this, [&](const QString &id, const QList<mx::SearchSource> &l) {
        foundFor << id;
        sources += int(l.size());
        if (foundFor.size() > 1) return;
        for (int i = 0; i < 200; ++i) {
            mx::FileHashes other;
            other.sha1 = QByteArray(19, 'o') + char(i);
            p.findSources(QStringLiteral("dl-other-%1").arg(i), other, 1000, QStringLiteral("other.bin"));
        }
    });
    QList<HitResult> results;
    for (int i = 0; i < 3; ++i) {
        HitResult r;
        r.index = quint32(i + 1);
        r.size = 5000;
        r.name = QStringLiteral("a commons song.bin");
        r.hashes.sha1 = sha1;
        r.altLocs << HostPort::parse(QStringLiteral("80.1.1.%1:6346").arg(i + 1));
        results << r;
    }
    HitTrailer t;
    t.serventGuid = QByteArray(16, 'B');
    Message m = Message::make(MsgQueryHit, buildQueryHitPayload(HostPort::parse(QStringLiteral("80.2.2.2:6346")), 100, results, t), 3,
                              QByteArray(16, 'q'));
    m.hops = 2;
    up.sendTo(up.peers.first(), m);
    // one servent (one source), and each result's alternate location
    QTRY_COMPARE_WITH_TIMEOUT(sources, 4, 10000);
    QCOMPARE(foundFor, QStringList(4, QStringLiteral("dl-a")));
    p.stop();
}

// the list of web caches holds 100; one reply may name up to 1000 new ones, and nothing takes a cache out of the list
// again (it is saved with the hosts): a list filled by the replies of others must not shut out a cache the user enters
void TstGnutellaGwc::cacheTheUserNamesIsAskedWhenTheListIsFull()
{
    WebCache cache;
    cache.body = "H|80.3.3.3:6346\n";
    QVERIFY(cache.listen());
    const QString url = QStringLiteral("http://127.0.0.1:%1/gwc.php").arg(cache.server.serverPort());

    QTemporaryDir dir(QDir::currentPath() + QStringLiteral("/gnut-gwcfull-XXXXXX"));
    QVERIFY(dir.isValid());
    const QString profile = dir.filePath(QStringLiteral("profile"));
    const QString data = profile + QStringLiteral("/gnutella");
    retireBuiltinCaches(data);
    {
        // the list as replies left it: full of caches named by others (all failed three times just now)
        QFile f(data + QStringLiteral("/hosts.json"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
        QJsonArray g = root.value(QStringLiteral("gwcs")).toArray();
        for (int i = 0; g.size() < 100; ++i) {
            QJsonObject o = g.first().toObject();
            o[QStringLiteral("url")] = QStringLiteral("http://named%1.example/gwc.php").arg(i);
            g << o;
        }
        root[QStringLiteral("gwcs")] = g;
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(root).toJson());
    }
    MemSettings s;
    FileLibrary lib;
    CountingLimiter lim;
    s.setValue(QStringLiteral("gnutella/enabled"), true);
    s.setValue(QStringLiteral("gnutella/port"), 0);
    s.setValue(QStringLiteral("gnutella/autoBootstrap"), true);
    s.setValue(QStringLiteral("gnutella/bootstrapHosts"), QStringList());
    s.setValue(QStringLiteral("gnutella/udpHostCaches"), QStringList());
    s.setValue(QStringLiteral("gnutella/gwebcaches"), QStringList{url});
    auto *p = new GnutellaPlugin;
    p->init(makeContext(&s, &lib, &lim, profile));
    p->start();
    QTest::qWait(6000);   // the first test's cache was asked within a second
    p->stop();
    delete p;
    QCOMPARE(cache.requests, 1);
}

// the rules of the list itself: room, the user's caches, two spellings of one cache, the named caches that leave
void TstGnutellaGwc::cacheListRules()
{
    HostCache c;
    const QString b1 = QStringLiteral("http://b1.example/gwc.php");
    c.setBuiltinCaches({b1}, {});
    int added = 0;
    for (int i = 0; i < 150; ++i) added += c.addGwc(QStringLiteral("http://n%1.example/gwc.php").arg(i)) ? 1 : 0;
    QCOMPARE(added, HostCache::MaxCaches - 1);
    QCOMPARE(int(c.gwcs().size()), HostCache::MaxCaches);
    QVERIFY(!c.addGwc(QStringLiteral("HTTP://B1.Example:80/gwc.php/")));         // the same cache
    QVERIFY(!c.addGwc(QStringLiteral("http://n3.example/gwc.php?net=gnutella")));
    // the worst named entry gives way to a cache the user enters
    c.gwcs()[5].failures = 9;
    const QString worst = c.gwcs().at(5).url;
    const QString mine = QStringLiteral("http://mine.example/gwc.php");
    c.setBuiltinCaches({b1, mine}, {});
    QCOMPARE(int(c.gwcs().size()), HostCache::MaxCaches);
    bool hasMine = false, hasWorst = false;
    for (const CacheEntry &e : c.gwcs()) {
        hasMine = hasMine || (e.url == mine && e.builtin);
        hasWorst = hasWorst || e.url == worst;
    }
    QVERIFY(hasMine);
    QVERIFY(!hasWorst);
    // three failures and no success for a week: a named cache leaves, a built-in one stays
    const qint64 now = nowSecs();
    for (CacheEntry &e : c.gwcs()) {
        e.failures = 3;
        e.lastSuccess = 0;
    }
    c.gwcs()[10].lastSuccess = now - 24 * 3600;   // answered yesterday: stays
    const QString yesterday = c.gwcs().at(10).url;
    c.pruneCaches(now);
    QStringList left;
    for (const CacheEntry &e : c.gwcs()) left << e.url;
    std::sort(left.begin(), left.end());
    QStringList want{b1, mine, yesterday};
    std::sort(want.begin(), want.end());
    QCOMPARE(left, want);
}

// a cache named by the network under a name that leads to this computer is not asked, and leaves the list
void TstGnutellaGwc::namedCacheThatLeadsHereIsNotAsked()
{
    // "localhost" stands for a name of the internet that resolves here (the test hook classes the name as the internet;
    // its addresses stay this computer's)
    const QString name = QStringLiteral("localhost");
    mx::netpolicy::setOutsideForTest({name});
    const auto unmark = qScopeGuard([] { mx::netpolicy::setOutsideForTest({}); });
    QCOMPARE(mx::netpolicy::hostClass(name), mx::netpolicy::HostClass::Outside);
    WebCache cache;
    cache.body = "H|80.3.3.3:6346\n";
    QVERIFY(cache.listen(QHostAddress(QHostAddress::Any)));   // the name's address may be ::1 or 127.0.0.1
    const QString url = QStringLiteral("http://%1:%2/gwc.php").arg(name).arg(cache.server.serverPort());

    QTemporaryDir dir(QDir::currentPath() + QStringLiteral("/gnut-gwcname-XXXXXX"));
    QVERIFY(dir.isValid());
    const QString profile = dir.filePath(QStringLiteral("profile"));
    const QString data = profile + QStringLiteral("/gnutella");
    retireBuiltinCaches(data);
    {
        QFile f(data + QStringLiteral("/hosts.json"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QJsonObject root = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
        QJsonArray g = root.value(QStringLiteral("gwcs")).toArray();
        QJsonObject o;   // named by another cache once, answered well before: the first to ask
        o[QStringLiteral("url")] = url;
        o[QStringLiteral("ok")] = 5;
        o[QStringLiteral("success")] = double(nowSecs() - 3600);
        g << o;
        root[QStringLiteral("gwcs")] = g;
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(root).toJson());
    }
    MemSettings s;
    FileLibrary lib;
    CountingLimiter lim;
    s.setValue(QStringLiteral("gnutella/enabled"), true);
    s.setValue(QStringLiteral("gnutella/port"), 0);
    s.setValue(QStringLiteral("gnutella/autoBootstrap"), true);
    s.setValue(QStringLiteral("gnutella/bootstrapHosts"), QStringList());
    s.setValue(QStringLiteral("gnutella/udpHostCaches"), QStringList());
    s.setValue(QStringLiteral("gnutella/gwebcaches"), QStringList());
    auto *p = new GnutellaPlugin;
    p->init(makeContext(&s, &lib, &lim, profile));
    p->start();
    QTest::qWait(6000);   // a cache is asked within a second or two of the start
    p->stop();
    delete p;
    QCOMPARE(cache.requests, 0);
    int count = 0;
    QVERIFY(cacheRecord(data + QStringLiteral("/hosts.json"), url, &count).isEmpty());   // it left the list
}

QTEST_GUILESS_MAIN(TstGnutellaGwc)
#include "tst_gnutella_gwc.moc"
