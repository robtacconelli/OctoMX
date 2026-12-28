// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The web servers the HTTP plugin reports for the tab "Http" of the Networks page (src/net/http/http_map.cpp):
// connections of the most allowed over several downloads, who holds a download back, errors, redirects, and that nothing
// of a link but its host is in a row. Reading the list sends nothing.
// [maps-3] The servers are the nodes of the plugin's map (mx/maps/http_map.h), read with their numbers; servers()
// has none, and the plugin tells nothing by itself (the map is read while somebody looks).
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>
#include <memory>

#include "http_plugin.h"
#include "http_util.h"
#include "mx/maps/http_map.h"
#include "mx/network_map.h"
#include "mx/profile_clock.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "test_server.h"

using namespace mx;
using mxtest::TestServer;
namespace hm = mx::httpmap;

class TstHttpMap : public QObject {
    Q_OBJECT
    std::unique_ptr<TestServer> srv;
    std::unique_ptr<SimpleSettings> settings;
    std::unique_ptr<NetworkPlugin> plugin;

    QString url(const QByteArray &rest) const { return QString::fromLatin1(srv->base() + rest); }
    QString id() const { return QStringLiteral("127.0.0.1:%1").arg(srv->port()); }
    std::unique_ptr<RangeSource> open(const QString &u, qint64 size)
    {
        SearchSource ss;
        ss.net = Net::Http;
        ss.uri = u;
        std::unique_ptr<RangeSource> s(plugin->openSource(QStringLiteral("dl"), {}, size, ss));
        if (s) s->open();
        return s;
    }
    static bool settled(RangeSource *s) { return s->state() == RangeSource::Ready || s->state() == RangeSource::Failed; }
    MapNode node(const QString &id) const
    {
        for (const MapNode &n : plugin->networkMap().nodes)
            if (n.id == id) return n;
        return {};
    }
    hm::Node http(const QString &id) const
    {
        const MapNode n = node(id);
        const hm::Node *d = n.detail.get<hm::Node>();
        return d ? *d : hm::Node();
    }
    int servers() const { return int(plugin->networkMap().nodes.size()); }
    int waiting(const QString &id) const { return http(id).waiting; }

private slots:
    void init()
    {
        srv = std::make_unique<TestServer>();
        settings = std::make_unique<SimpleSettings>();
        settings->setValue(QLatin1String(httpkeys::RetryBaseMs), 300);
        settings->setValue(QLatin1String(httpkeys::MaxRetries), 1);
        plugin.reset(createHttpPlugin());
        PluginContext ctx;
        ctx.settings = settings.get();
        plugin->init(ctx);
        plugin->start();
    }
    void cleanup()
    {
        plugin.reset();
        settings.reset();
        srv.reset();
    }

    void nothingUsedYet()
    {
        QVERIFY(plugin->hasMap());
        const NetworkMap m = plugin->networkMap();
        QVERIFY(m.nodes.isEmpty() && m.detail.isEmpty());
        QVERIFY(plugin->servers().isEmpty());       // the rows are the map's nodes
    }

    void twoDownloadsShareTheLimit()
    {
        settings->setValue(keys::http::MaxConnectionsPerServer, 2);
        auto a = open(url("/f/a.bin?size=1000000&rate=200000"), 1000000);
        auto b = open(url("/f/b.bin?size=1000000&rate=200000"), 1000000);
        QTRY_VERIFY_WITH_TIMEOUT(settled(a.get()) && settled(b.get()), 5000);
        QCOMPARE(servers(), 1);                     // one server, two downloads
        QCOMPARE(http(id()).use, hm::Use::Ready);
        QCOMPARE(node(id()).name, id());
        QCOMPARE(node(id()).address, id());
        for (RangeSource *s : {a.get(), b.get()}) {
            s->request(0, 400000);
            s->request(400000, 400000);
        }
        const hm::Node d = http(id());
        QCOMPARE(d.use, hm::Use::Transferring);
        QCOMPARE(d.open, 2);
        QCOMPARE(d.allowed, 2);
        QCOMPARE(d.errors, 0);
        QCOMPARE(waiting(id()), 2);                 // the user's own limit holds two requests back
        b->close();
        QCOMPARE(waiting(id()), 0);
        QCOMPARE(http(id()).use, hm::Use::Transferring);
        a.reset();
        b.reset();
        QCOMPARE(http(id()).open, 0);               // the row stays for the session
        QCOMPARE(http(id()).use, hm::Use::NotUsed);
        QVERIFY(http(id()).lastError.text.isNull());
    }

    void theServerAllowsNoMore()
    {
        auto s = open(url("/f/cap.bin?size=4000000&maxconn=1&rate=200000"), 4000000);
        QTRY_VERIFY_WITH_TIMEOUT(settled(s.get()), 5000);
        s->request(0, 500000);
        s->request(500000, 500000);
        QTRY_VERIFY_WITH_TIMEOUT(http(id()).refusesMore, 5000);
        QCOMPARE(http(id()).use, hm::Use::Transferring);
        QCOMPARE(http(id()).open, 1);
        QCOMPARE(waiting(id()), 0);                 // the server holds it back, not the user's limit
    }

    // [maps-3] the moment the server named is noted once, on the wall clock: the view counts the seconds down. Two reads a
    // minute apart with nothing happening are the same map
    void busy()
    {
        const qint64 before = ProfileClock::wallMs();
        auto s = open(url("/f/busy.bin?size=1000&busy=1&retryafter=20"), 1000);
        QTRY_COMPARE_WITH_TIMEOUT(s->state(), RangeSource::Queued, 5000);
        const qint64 after = ProfileClock::wallMs();
        QCOMPARE(http(id()).use, hm::Use::Busy);
        QVERIFY2(http(id()).busyUntil >= before + 20000 && http(id()).busyUntil <= after + 20000, qPrintable(QString::number(http(id()).busyUntil - before)));
        QCOMPARE(http(id()).errors, 0);             // asked to wait: no error
        const NetworkMap first = plugin->networkMap();
        ProfileClock::setWallShiftForTest(60000);
        const NetworkMap later = plugin->networkMap();
        ProfileClock::setWallShiftForTest(0);
        QVERIFY(later == first);
    }

    void errorsOfSeveralDownloads()
    {
        auto a = open(url("/status/404"), 100);
        QTRY_COMPARE_WITH_TIMEOUT(a->state(), RangeSource::Failed, 5000);
        QCOMPARE(http(id()).errors, 1);
        QCOMPARE(http(id()).use, hm::Use::NotUsed);
        QCOMPARE(http(id()).lastError.text.english(), QStringLiteral("File not found (HTTP 404)"));
        a.reset();
        // asked, asked again, given up. "Trying again" lasts as long as the pause before the next try: it is caught when the
        // source says its state changed, not by looking now and then
        auto b = open(url("/status/502"), 100);
        bool retried = false;
        connect(b.get(), &RangeSource::stateChanged, this, [&] { retried = retried || http(id()).use == hm::Use::Retrying; });
        QTRY_COMPARE_WITH_TIMEOUT(b->state(), RangeSource::Failed, 10000);
        QVERIFY(retried);
        QCOMPARE(http(id()).errors, 3);
        // a request that works: the errors stay counted, the reason goes
        auto c = open(url("/f/ok.bin?size=1000"), 1000);
        QTRY_COMPARE_WITH_TIMEOUT(c->state(), RangeSource::Ready, 5000);
        QSignalSpy done(c.get(), &RangeSource::requestFinished);
        c->request(0, 1000);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 5000);
        c.reset();
        QCOMPARE(http(id()).errors, 3);
        QCOMPARE(http(id()).use, hm::Use::NotUsed);
        QVERIFY(http(id()).lastError.text.isNull());
    }

    void onlyTheHostOfALink()
    {
        const QString port = QString::number(srv->port());
        auto check = [this] {
            for (const MapNode &n : plugin->networkMap().nodes) {
                const hm::Node *d = n.detail.get<hm::Node>();
                for (const QString &t : {n.id, n.name, n.address, d ? d->lastError.text.english() : QString()})
                    for (const char *bad : {"anna", "secret", "token", "s3cr3t", "?", "@", "/"})
                        QVERIFY2(!t.contains(QLatin1String(bad)), qPrintable(t));
            }
        };
        // sent on from one host to another
        auto a = open(QStringLiteral("http://anna:secret@localhost:%1/redir/1/f/x.bin?size=1000&token=s3cr3t").arg(port), 1000);
        QTRY_COMPARE_WITH_TIMEOUT(a->state(), RangeSource::Ready, 5000);
        QCOMPARE(servers(), 2);
        QCOMPARE(node(id()).name, id());
        QCOMPARE(http(id()).use, hm::Use::Ready);
        QCOMPARE(http(QStringLiteral("localhost:") + port).use, hm::Use::PassedOn);
        check();
        // the reasons of a redirect name its whole target: the row does not
        auto b = open(url("/abs?to=ftp://anna:secret@127.0.0.1/x?token=s3cr3t"), 1000);
        QTRY_COMPARE_WITH_TIMEOUT(b->state(), RangeSource::Failed, 5000);
        QVERIFY2(b->stateText().contains(QLatin1String("redirect")), qPrintable(b->stateText()));
        b.reset();
        a.reset();
        QCOMPARE(http(id()).lastError.text.english(), QStringLiteral("Redirect not followed"));
        check();
    }

    // [maps-3] the words a server says of a failure are bounded as every text of a map
    void aServersOwnWordsAreBounded()
    {
        auto s = open(url("/status/599?phrase=Bad%09%1B%5B31m%C2%9B%E2%80%AE%20Gateway") + QString(300, QLatin1Char('x')), 100);
        QTRY_COMPARE_WITH_TIMEOUT(s->state(), RangeSource::Failed, 10000);
        const QString why = http(id()).lastError.text.english();
        QVERIFY2(!why.isEmpty() && why.size() <= kMapTextMax, qPrintable(why.left(40)));
    }

    // [maps-3] what a server says is plain as every text of a map: no control character. (Qt closes the connection for
    // ESC or DEL in the status line and reads it as Latin-1, so a tab and the C1 controls are what can come; the bytes of
    // a direction mark come as three Latin-1 characters, one of them a C1 control)
    void aServersOwnWordsArePlain()
    {
        auto s = open(url("/status/599?phrase=Bad%09%C2%9B%E2%80%AE%20Gateway"), 100);
        QTRY_COMPARE_WITH_TIMEOUT(s->state(), RangeSource::Failed, 10000);
        const QString why = http(id()).lastError.text.english();
        QCOMPARE(why, QStringLiteral("HTTP 599 Bad\u00C2\u00E2\u00AE Gateway"));
        for (const QChar c : why) QVERIFY2(c.category() != QChar::Other_Control, qPrintable(QString::number(c.unicode(), 16)));
    }

    // [maps-review] a server's reason phrase that holds a link (a status page, a mirror with its key): not kept, as a
    // redirect's words are not (plainReason() drops a text with "/", "?" or "@"). No row had this: dropping the check
    // turned nothing red
    void reviewAPhraseWithALinkIsDropped()
    {
        auto s = open(url("/status/599?phrase=see%20https%3A%2F%2Fstatus.example%2Fx%3Ftoken%3D1"), 100);
        QTRY_COMPARE_WITH_TIMEOUT(s->state(), RangeSource::Failed, 10000);
        QVERIFY2(s->stateText().contains(QLatin1String("status.example")), qPrintable(s->stateText()));   // the row of the download keeps it
        qInfo("kept: %s", qPrintable(http(id()).lastError.text.english()));
        QCOMPARE(http(id()).lastError.text.english(), QStringLiteral("Request failed"));
    }

    // [maps-3] a host so long that host and port are over a text of a map: the host is cut, the port stays, and two such
    // hosts are two rows
    void aLongHostKeepsItsPort()
    {
        const QString label(60, QLatin1Char('a'));
        const QString one = QStringList{label, label, label, label + QLatin1Char('1'), QStringLiteral("example")}.join(QLatin1Char('.'));
        const QString two = QStringList{label, label, label, label + QLatin1Char('2'), QStringLiteral("example")}.join(QLatin1Char('.'));
        auto a = open(QStringLiteral("http://%1:8080/x.bin").arg(one), 100);
        auto b = open(QStringLiteral("http://%1:8080/x.bin").arg(two), 100);
        QTRY_VERIFY_WITH_TIMEOUT(settled(a.get()) && settled(b.get()), 10000);
        const NetworkMap m = plugin->networkMap();
        QCOMPARE(m.nodes.size(), 2);
        QVERIFY(m.nodes.at(0).id != m.nodes.at(1).id);
        for (const MapNode &n : m.nodes) {
            for (const QString &t : {n.id, n.name, n.address}) {
                QVERIFY2(t.size() <= kMapTextMax && t.endsWith(QLatin1String(":8080")), qPrintable(t));
                QVERIFY2(t.startsWith(label), qPrintable(t));
            }
            QCOMPARE(n.name.size(), kMapTextMax);
        }
        NetworkMap cut = m;
        QVERIFY(!clampToLimits(cut));                // the model's cut has nothing to cut
    }

    void readingSendsNothing()
    {
        auto s = open(url("/f/r.bin?size=100000"), 100000);
        QTRY_COMPARE_WITH_TIMEOUT(s->state(), RangeSource::Ready, 5000);
        const int before = int(srv->log().size());
        QVERIFY(before > 0);
        const NetworkMap first = plugin->networkMap();
        for (int i = 0; i < 200; ++i) QVERIFY(plugin->networkMap() == first);   // nothing happened: the same map
        // a request of the source itself after the reads: whatever the reads had sent would be in the log before it
        QSignalSpy done(s.get(), &RangeSource::requestFinished);
        s->request(0, 1000);
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 5000);
        QCOMPARE(int(srv->log().size()), before + 1);
    }

    // [maps-3] M5: the plugin tells nothing by itself, however much a download does: the rows change when the map is read
    void nothingIsToldByItself()
    {
        QSignalSpy told(plugin.get(), &NetworkPlugin::serversChanged);
        settings->setValue(keys::http::MaxConnectionsPerServer, 3);   // a setting of the rows changes too
        auto s = open(url("/f/many.bin?size=1000000&rate=4000000"), 1000000);
        QTRY_COMPARE_WITH_TIMEOUT(s->state(), RangeSource::Ready, 5000);
        QSignalSpy done(s.get(), &RangeSource::requestFinished);
        for (int i = 0; i < 30; ++i) s->request(i * 10000, 10000);   // slots taken and given back, states changed
        QTRY_COMPARE_WITH_TIMEOUT(done.size(), 30, 20000);
        auto failing = open(url("/status/404"), 100);
        QTRY_COMPARE_WITH_TIMEOUT(failing->state(), RangeSource::Failed, 5000);
        failing.reset();
        s.reset();
        QCOMPARE(told.size(), 0);
        QCOMPARE(http(id()).errors, 1);             // and the map has it all the same
        QCOMPARE(http(id()).allowed, 3);
    }
};

QTEST_GUILESS_MAIN(TstHttpMap)
#include "tst_http_map.moc"
