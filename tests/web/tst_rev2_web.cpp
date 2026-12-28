// SPDX-License-Identifier: GPL-3.0-or-later
// [rev2] Second review of the Web index rules (W2: one side only). The links of a result of an index of the internet are
// read by resultLink() with QUrl; the trackers and web seeds of a magnet link are read later by libtorrent 2.1.3, whose
// parser (aux::parse_url_components) takes a port above 65535 and the connection casts it to 16 bits
// (http_connection.cpp: m_port = std::uint16_t(port); udp_tracker_connection.cpp: m_target.port(std::uint16_t(port))).
// QUrl calls such a link invalid; resultLink() must not keep what it cannot read. Result: the port rows are green (QUrl
// keeps the host of an invalid port); a host in brackets that is no IPv6 address ("[192.168.1.1]") is red: QUrl gives no
// host, leadsHome() says "not home", libtorrent strips the brackets and connects there.
#include <QtCore/QJsonArray>
#include <QtCore/QJsonObject>
#include <QtCore/QElapsedTimer>
#include <QtCore/QUrl>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include "http_index_provider.h"
#include "provider_def.h"

using namespace mx;
using namespace mx::web;
using mx::netpolicy::HostClass;

namespace {
const char *const kHash = "0123456789abcdef0123456789abcdef01234567";
QString magnetWith(const QString &params)
{
    return QStringLiteral("magnet:?xt=urn:btih:") + QLatin1String(kHash) + QStringLiteral("&dn=x&") + params;
}
// a site of the test on this computer: answers every request with `answer(path)`, notes when each came
class Site : public QObject {
public:
    explicit Site(std::function<QByteArray(const QByteArray &)> answer) : m_answer(std::move(answer))
    {
        server.listen(QHostAddress::LocalHost, 0);
        clock.start();
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, this, [this, s] {
                    QByteArray &head = m_heads[s];
                    head += s->readAll();
                    if (!head.contains("\r\n\r\n")) return;
                    const QByteArray path = head.left(head.indexOf("\r\n")).split(' ').value(1);
                    m_heads.remove(s);
                    at << clock.elapsed();
                    const QByteArray body = m_answer(path);
                    s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                    s->disconnectFromHost();
                });
            }
        });
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }
    QTcpServer server;
    QElapsedTimer clock;
    QList<qint64> at;   // ms since the site began, one per request

private:
    std::function<QByteArray(const QByteArray &)> m_answer;
    QHash<QTcpSocket *, QByteArray> m_heads;
};
} // namespace

class TstRev2Web : public QObject {
    Q_OBJECT
private slots:
    // what QUrl makes of the links (informative, pinned)
    void qurlCallsThemInvalid()
    {
        const QUrl u(QStringLiteral("http://192.168.1.1:65616/cgi-bin/x"), QUrl::TolerantMode);
        QVERIFY(!u.isValid());
        qInfo() << "QUrl of http://192.168.1.1:65616/ host:" << u.host() << "class:" << int(mx::netpolicy::hostClassOf(u));
        for (const char *l : {"http://[192.168.1.1]:8080/x", "http://[localhost]/x"}) {
            const QUrl b(QLatin1String(l), QUrl::TolerantMode);
            qInfo() << l << "valid:" << b.isValid() << "host:" << b.host() << "error:" << b.errorString();
        }
    }

    void magnetPlacesThatLeadHome_data()
    {
        QTest::addColumn<QString>("param");
        QTest::addColumn<QString>("local");   // what must not stay in the link
        // 65616 = 65536 + 80, 65589 = 65536 + 53: libtorrent connects to port 80 / 53 of the router
        QTest::newRow("tr http, port over 65535") << QStringLiteral("tr=http%3A%2F%2F192.168.1.1%3A65616%2Fcgi-bin%2Fx") << QStringLiteral("192.168.1.1");
        QTest::newRow("tr plain, port over 65535") << QStringLiteral("tr=http://192.168.1.1:65616/cgi-bin/x") << QStringLiteral("192.168.1.1");
        QTest::newRow("tr udp, port over 65535") << QStringLiteral("tr=udp://127.0.0.1:65589/announce") << QStringLiteral("127.0.0.1");
        QTest::newRow("tr.1 loopback, port over 65535") << QStringLiteral("tr.1=http://127.0.0.1:71072/announce") << QStringLiteral("127.0.0.1");
        QTest::newRow("ws, port over 65535") << QStringLiteral("ws=http://10.0.0.2:65616/f") << QStringLiteral("10.0.0.2");
        // brackets around what is no IPv6 address: QUrl calls the host invalid (empty), libtorrent strips the brackets
        // (parse_url.cpp: "this is for IPv6 addresses", hostname.assign(start + 1, port_pos)) and resolves the rest
        QTest::newRow("tr, IPv4 in brackets") << QStringLiteral("tr=http://[192.168.1.1]:8080/cgi-bin/x") << QStringLiteral("192.168.1.1");
        QTest::newRow("tr, loopback in brackets") << QStringLiteral("tr=http://[127.0.0.1]/announce") << QStringLiteral("127.0.0.1");
        QTest::newRow("tr, localhost in brackets") << QStringLiteral("tr=http://[localhost]:6969/announce") << QStringLiteral("localhost");
        QTest::newRow("tr udp, IPv4 in brackets") << QStringLiteral("tr=udp://[10.0.0.1]:6969/announce") << QStringLiteral("10.0.0.1");
        QTest::newRow("ws, IPv4 in brackets") << QStringLiteral("ws=http://[10.0.0.2]/f") << QStringLiteral("10.0.0.2");
        // controls (the text rule as it is meant)
        QTest::newRow("tr http, plain port (control)") << QStringLiteral("tr=http://192.168.1.1:8080/a") << QStringLiteral("192.168.1.1");
        QTest::newRow("x.pe link-local with zone") << QStringLiteral("x.pe=%5Bfe80::1%25eth0%5D:6881") << QStringLiteral("fe80");
    }
    void magnetPlacesThatLeadHome()
    {
        QFETCH(QString, param);
        QFETCH(QString, local);
        const QString kept = resultLink(magnetWith(param), HostClass::Outside);
        QVERIFY2(!kept.isEmpty(), "the magnet link itself stays");
        QVERIFY2(!QUrl::fromPercentEncoding(kept.toUtf8()).contains(local),
                 qPrintable(QStringLiteral("a result of an index of the internet keeps a place on this computer or its network: ") + kept));
    }

    // the http(s) links of a result (torrentUrl, httpUrl, detailsUrl) with such a port: webLink() wants a valid URL (control)
    void webLinksWithSuchAPort()
    {
        QVERIFY(resultLink(QStringLiteral("http://192.168.1.1:65616/x.torrent"), HostClass::Outside).isEmpty());
    }

    // [rev2] W5: a definition asks for 60 s between its requests (limits.minIntervalMs, the most it may ask); the details
    // requests of a page (details.maxItems, up to 50) go all at once, past that gate (HttpIndexProvider::runDetails sends
    // them directly, not through enqueue()/pumpQueue())
    void detailsKeepTheIntervalOfTheDefinition()
    {
        Site site([](const QByteArray &path) -> QByteArray {
            if (path.startsWith("/d/")) return "{\"x\":1}";
            QByteArray items;
            for (int i = 0; i < 50; ++i)
                items += QByteArray(i ? "," : "") + "{\"name\":\"open movie " + QByteArray::number(i) + "\",\"id\":\"" + QByteArray::number(i)
                         + "\",\"h\":\"" + QByteArray::number(i, 16).rightJustified(40, 'a') + "\"}";
            return "[" + items + "]";
        });
        QJsonObject o{{QStringLiteral("id"), QStringLiteral("rev2-rate")},
                      {QStringLiteral("request"), QJsonObject{{QStringLiteral("url"), site.base() + QStringLiteral("/s?q={query}")}}},
                      {QStringLiteral("limits"), QJsonObject{{QStringLiteral("minIntervalMs"), 60000}}},
                      {QStringLiteral("response"), QJsonObject{{QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QStringLiteral("name")},
                                                                                                         {QStringLiteral("infoHash"), QStringLiteral("h")}}}}},
                      {QStringLiteral("details"), QJsonObject{{QStringLiteral("url"), site.base() + QStringLiteral("/d/{id}")}, {QStringLiteral("maxItems"), 50}}}};
        ProviderDef def;
        QString err;
        QVERIFY2(parseProviderDef(o, &def, &err), qPrintable(err));
        QCOMPARE(def.minIntervalMs, 60000);
        QCOMPARE(def.details.maxItems, 50);
        def.matchName = false;
        QNetworkAccessManager nam;
        HttpEnvironment env;
        env.nam = &nam;
        HttpIndexProvider index(def, &env);
        QSignalSpy done(&index, &SearchBackend::finished);
        BackendQuery q;
        q.searchId = 1;
        q.text = QStringLiteral("open movie");
        q.maxResults = 100;
        index.search(q);
        QVERIFY(QTest::qWaitFor([&] { return done.size() == 1; }, 15000));
        const qint64 first = site.at.value(0);
        int within = 0;
        for (qint64 t : std::as_const(site.at)) within += t - first < 5000 ? 1 : 0;
        QVERIFY2(within <= 1, qPrintable(QStringLiteral("%1 requests to the site within 5 s of the first, the definition asks for one a minute").arg(within)));
    }

    // the trackers of a definition of an index of the internet are put into every magnet link built for its rows
    void definitionTrackers()
    {
        QJsonObject o{{QStringLiteral("id"), QStringLiteral("rev2")},
                      {QStringLiteral("request"), QJsonObject{{QStringLiteral("url"), QStringLiteral("https://index.example/s?q={query}")}}},
                      {QStringLiteral("response"), QJsonObject{{QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QStringLiteral("name")},
                                                                                                         {QStringLiteral("infoHash"), QStringLiteral("h")}}}}},
                      {QStringLiteral("trackers"), QJsonArray{QStringLiteral("http://192.168.1.1:65616/cgi-bin/x"), QStringLiteral("udp://127.0.0.1:65589/announce"),
                                                              QStringLiteral("http://192.168.1.1/announce"), QStringLiteral("http://[192.168.1.1]:8080/announce"),
                                                              QStringLiteral("udp://[127.0.0.1]:6969/announce"), QStringLiteral("udp://tracker.example:1337/announce")}}};
        ProviderDef d;
        QString err;
        QVERIFY2(parseProviderDef(o, &d, &err), qPrintable(err));
        QCOMPARE(d.side, HostClass::Outside);
        QVERIFY2(d.trackers == QStringList{QStringLiteral("udp://tracker.example:1337/announce")},
                 qPrintable(QStringLiteral("trackers kept: ") + d.trackers.join(QStringLiteral(", "))));
    }
};

QTEST_GUILESS_MAIN(TstRev2Web)
#include "tst_rev2_web.moc"
