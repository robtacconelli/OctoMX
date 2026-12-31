// SPDX-License-Identifier: GPL-3.0-or-later
// [webtext-618] The state of a web search index's row on the Networks page (Protocol Networks, the network tree) in the
// language of the interface. The rows come from the real plugin (WebSearchPlugin::servers(), its indexes asking servers
// of the test on this computer) and are shown as the page shows them (ServerModel::shownServer, serverStatusText,
// NetworkTreeModel::serverRowText), with the Italian catalogue loaded:
//   - each kind of row: waits for the user's answer, not allowed by the user, an error with its reason (refused by the
//     site, connection refused, name not found), switched off after a search (the count of the last search), answering;
//   - the program's words are translated, the host name and the words of others (Qt's words of a JSON error) stay as
//     they came; under Hide Addresses the host name is "hidden" (as before: no address, no host name);
//   - an outside piece of a row is never translated, never read as markup, and the row stays bounded (kMapTextMax).
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QTemporaryDir>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>

#include <memory>

#include "mx/map_limits.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/core_text.h"
#include "ui/kit/translation.h"
#include "ui/models/network_tree_model.h"
#include "ui/models/server_model.h"
#include "web_search_plugin.h"

using namespace mx;
using namespace mx::ui;
using namespace mx::web;

namespace {

QJsonObject definitionObject(const QString &id, const QString &base)
{
    return QJsonObject{{QStringLiteral("id"), id},
                       {QStringLiteral("name"), QStringLiteral("Sample Index ") + id},
                       {QStringLiteral("request"), QJsonObject{{QStringLiteral("url"), base + QStringLiteral("/s?q={query}")}, {QStringLiteral("probeQuery"), QStringLiteral("test")}}},
                       {QStringLiteral("limits"), QJsonObject{{QStringLiteral("minIntervalMs"), 0}}},
                       {QStringLiteral("response"), QJsonObject{{QStringLiteral("format"), QStringLiteral("json")},
                                                                {QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QStringLiteral("name")}, {QStringLiteral("infoHash"), QStringLiteral("info_hash")}}}}}};
}
bool write(const QString &path, const QByteArray &bytes)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
}

// a web server of the test on this computer: answers every request with the same status and body
class Site : public QObject {
public:
    Site(const QByteArray &status, const QByteArray &body) : m_status(status), m_body(body)
    {
        server.listen(QHostAddress::LocalHost, 0);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, this, [this, s] {
                    QByteArray &head = m_heads[s];
                    head += s->readAll();
                    if (!head.contains("\r\n\r\n")) return;
                    m_heads.remove(s);
                    s->write("HTTP/1.1 " + m_status + "\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(m_body.size())
                             + "\r\nConnection: close\r\n\r\n" + m_body);
                    s->disconnectFromHost();
                });
            }
        });
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }
    QTcpServer server;

private:
    QByteArray m_status, m_body;
    QHash<QTcpSocket *, QByteArray> m_heads;
};

const QByteArray kOneRow = "[{\"name\":\"open movie\",\"info_hash\":\"0123456789abcdef0123456789abcdef01234567\"}]";

// a port of this computer where nothing listens
quint16 closedPort()
{
    QTcpServer s;
    s.listen(QHostAddress::LocalHost, 0);
    const quint16 p = s.serverPort();
    s.close();
    return p;
}

// [winrows-618] a refused connect reaches Qt as a refusal: not under wine 10, where QTcpSocket waits for its own timeout
// (winsock itself says WSAECONNREFUSED at once). Windows takes about 2 s for it (it tries again)
bool refusalSeen(quint16 port)
{
    QTcpSocket s;
    s.connectToHost(QHostAddress(QHostAddress::LocalHost), port);
    return QTest::qWaitFor([&s] { return s.error() == QAbstractSocket::ConnectionRefusedError; }, 8000);
}

struct Profile {
    QTemporaryDir dir;
    SimpleSettings settings;
    std::unique_ptr<WebSearchPlugin> plugin;
    Profile()
    {
        settings.setValue(wkeys::ProbeOnStart, false);
        QDir().mkpath(dir.path() + QStringLiteral("/providers.d"));
    }
    bool add(const QString &id, const QString &base)
    {
        return write(dir.path() + QStringLiteral("/providers.d/") + id + QStringLiteral(".json"), QJsonDocument(definitionObject(id, base)).toJson());
    }
    void start()
    {
        plugin = std::make_unique<WebSearchPlugin>();
        PluginContext ctx;
        ctx.settings = &settings;
        ctx.dataDir = dir.path();
        // one built-in index of the internet, off: nothing asks it
        QJsonObject shipped = definitionObject(QStringLiteral("shipped"), QStringLiteral("https://shipped.example"));
        shipped.insert(QStringLiteral("enabled"), false);
        plugin->setBuiltinProviders("[" + QJsonDocument(shipped).toJson(QJsonDocument::Compact) + "]");
        plugin->init(ctx);
        plugin->start();
    }
    ServerEntry entry(const QString &id) const
    {
        for (ServerEntry e : plugin->servers())
            if (e.id == id) {
                e.net = Net::Web;   // as ServerSource sets it
                return e;
            }
        return ServerEntry();
    }
    void answer(const QString &id, bool allow) { plugin->answerLocalIndexes({{id, entry(id).localAskKey}}, allow); }
    void search(quint32 id)
    {
        SearchQuery q;
        q.id = id;
        q.text = QStringLiteral("open movie");
        plugin->search(q);
    }
};

} // namespace

class TstWebRowsLang : public QObject {
    Q_OBJECT
    SimpleSettings m_ui;   // the interface's settings: Hide Addresses

    void hide(bool on) { m_ui.setValue(keys::ui::NetworkMapHideAddresses, on); }
    // the state of the row as the State column and the tree say it, Hide Addresses off and on
    static QString shown(const ServerEntry &e) { return ServerModel::serverStatusText(ServerModel::shownServer(e)); }
    static QString treeRow(const ServerEntry &e)
    {
        NetRow r;
        r.net = Net::Web;
        r.id = e.id;
        r.hasServer = true;
        r.server = ServerModel::shownServer(e);
        return NetworkTreeModel::serverRowText(r);
    }
    void expect(const ServerEntry &e, const QString &off, const QString &on)
    {
        hide(false);
        const QString a = shown(e);
        hide(true);
        const QString b = shown(e);
        const QString tree = treeRow(e);
        hide(false);
        qInfo().noquote() << "row" << e.id << "|" << QString(e.description) << "| off:" << a << "| on:" << b;
        QCOMPARE(a, off);
        QCOMPARE(b, on);
        QVERIFY2(tree.endsWith(QStringLiteral("  ") + on), qPrintable(tree));   // the tree says the same
    }

private slots:
    void initTestCase()
    {
        AddressPrivacy::instance()->attach(&m_ui);
        QVERIFY(translation::setLanguage(QStringLiteral("it")));
        QCOMPARE(QObject::tr("Disabled"), QStringLiteral("Disattivato"));   // the catalogue is there
    }
    void cleanupTestCase()
    {
        hide(false);
        AddressPrivacy::instance()->attach(nullptr);
        translation::setLanguage(QStringLiteral("en"));
    }

    // an index of the user's own network: waits for the answer, then not allowed (a host name: hidden as before)
    void waitsAndNotAllowed()
    {
        Profile p;
        QVERIFY(p.add(QStringLiteral("home"), QStringLiteral("http://nas.local:8080")));
        p.start();
        ServerEntry e = p.entry(QStringLiteral("home"));
        QCOMPARE(e.localAsk, LocalAsk::AskNow);
        QCOMPARE(QString(e.description), QStringLiteral("nas.local (waits for your answer)"));   // the English stays (API, log)
        expect(e, QStringLiteral("nas.local (in attesa della tua risposta)"), QStringLiteral("nascosto (in attesa della tua risposta)"));
        p.answer(QStringLiteral("home"), false);
        e = p.entry(QStringLiteral("home"));
        QCOMPARE(QString(e.description), QStringLiteral("nas.local (not allowed by you)"));
        expect(e, QStringLiteral("nas.local (non consentito da te)"), QStringLiteral("nascosto (non consentito da te)"));
        // an address in place of the name: hidden too
        Profile q;
        QVERIFY(q.add(QStringLiteral("box"), QStringLiteral("http://192.168.1.20")));
        q.start();
        q.answer(QStringLiteral("box"), false);
        expect(q.entry(QStringLiteral("box")), QStringLiteral("192.168.1.20 (non consentito da te)"), QStringLiteral("nascosto (non consentito da te)"));
    }

    // an index that answered: "Ready" while it is on; switched off, the count of its last search
    void answeredThenSwitchedOff()
    {
        Site site("200 OK", kOneRow);
        Profile p;
        QVERIFY(p.add(QStringLiteral("home"), site.base()));
        p.start();
        p.answer(QStringLiteral("home"), true);
        QSignalSpy done(p.plugin.get(), &NetworkPlugin::searchDone);
        p.search(1);
        QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 10000);
        QTRY_COMPARE_WITH_TIMEOUT(p.entry(QStringLiteral("home")).state, ConnState::Connected, 5000);
        expect(p.entry(QStringLiteral("home")), QStringLiteral("Pronto"), QStringLiteral("Pronto"));
        p.plugin->disconnectServer(QStringLiteral("home"));
        const ServerEntry e = p.entry(QStringLiteral("home"));
        QCOMPARE(e.state, ConnState::Disconnected);
        QCOMPARE(QString(e.description), QStringLiteral("127.0.0.1, 1 result last search"));
        expect(e, QStringLiteral("127.0.0.1, 1 risultato nell'ultima ricerca"), QStringLiteral("nascosto, 1 risultato nell'ultima ricerca"));
        // switched off before it ever answered: its host alone
        Profile q;
        QVERIFY(q.add(QStringLiteral("idle"), site.base()));
        q.start();
        q.answer(QStringLiteral("idle"), true);
        q.plugin->disconnectServer(QStringLiteral("idle"));
        expect(q.entry(QStringLiteral("idle")), QStringLiteral("127.0.0.1"), QStringLiteral("nascosto"));
    }

    // an error with its reason, in the words of the program
    void errorWithReason_data()
    {
        QTest::addColumn<QString>("base");
        QTest::addColumn<QString>("english");
        QTest::addColumn<QString>("off");
        QTest::addColumn<QString>("on");
        QTest::newRow("refused by the site") << QString() << QStringLiteral("127.0.0.1 (HTTP 403, refused by the site)")
                                             << QStringLiteral("127.0.0.1 (HTTP 403, rifiutato dal sito)") << QStringLiteral("nascosto (HTTP 403, rifiutato dal sito)");
        QTest::newRow("connection refused") << QStringLiteral("http://127.0.0.1:%1").arg(closedPort())
                                            << QStringLiteral("127.0.0.1 (connection refused, not reachable from this connection)")
                                            << QStringLiteral("127.0.0.1 (connessione rifiutata, non raggiungibile da questa connessione)")
                                            << QStringLiteral("nascosto (connessione rifiutata, non raggiungibile da questa connessione)");
    }
    void errorWithReason()
    {
        QFETCH(QString, base);
        QFETCH(QString, english);
        QFETCH(QString, off);
        QFETCH(QString, on);
        if (!base.isEmpty() && !refusalSeen(quint16(QUrl(base).port())))
            QSKIP("Qt gets no refusal from a closed port of this computer here (wine): the program sees a timeout");
        Site site("403 Forbidden", "no");
        Profile p;
        QVERIFY(p.add(QStringLiteral("home"), base.isEmpty() ? site.base() : base));
        p.start();
        p.answer(QStringLiteral("home"), true);   // switched on: the probe asks it
        QTRY_COMPARE_WITH_TIMEOUT(p.entry(QStringLiteral("home")).state, ConnState::Error, 10000);
        const ServerEntry e = p.entry(QStringLiteral("home"));
        QCOMPARE(QString(e.description), english);
        expect(e, off, on);
    }

    // an index of the internet whose name is not found (nothing is sent; no network is needed: the test's network has
    // no name server, and an ".invalid" name is found by none)
    void nameNotFound()
    {
        Profile p;
        QVERIFY(p.add(QStringLiteral("far"), QStringLiteral("https://index.nothing.invalid")));
        p.start();
        p.plugin->connectServer(QStringLiteral("far"));
        QTRY_COMPARE_WITH_TIMEOUT(p.entry(QStringLiteral("far")).state, ConnState::Error, 30000);
        const ServerEntry e = p.entry(QStringLiteral("far"));
        QCOMPARE(QString(e.description), QStringLiteral("index.nothing.invalid (name not found, not reachable from this connection)"));
        expect(e, QStringLiteral("index.nothing.invalid (nome non trovato, non raggiungibile da questa connessione)"),
               QStringLiteral("nascosto (nome non trovato, non raggiungibile da questa connessione)"));
    }

    // the words of others in a row stay as they came: Qt's words of a JSON error are not ours (not translated by the
    // catalogue), and under Hide Addresses they are "hidden" as every value of someone else in a text of ours
    void outsideWordsStayOutside()
    {
        Site site("200 OK", "<b>Disattivato</b>");
        Profile p;
        QVERIFY(p.add(QStringLiteral("home"), site.base()));
        p.start();
        p.answer(QStringLiteral("home"), true);
        QTRY_COMPARE_WITH_TIMEOUT(p.entry(QStringLiteral("home")).state, ConnState::Error, 10000);
        QJsonParseError pe;
        (void)QJsonDocument::fromJson("<b>Disattivato</b>", &pe);
        const ServerEntry e = p.entry(QStringLiteral("home"));
        QCOMPARE(QString(e.description), QStringLiteral("127.0.0.1 (invalid JSON (%1 at %2))").arg(pe.errorString(), QString::number(pe.offset)));
        expect(e, QStringLiteral("127.0.0.1 (JSON non valido (%1 alla posizione %2))").arg(pe.errorString(), QString::number(pe.offset)),
               QStringLiteral("nascosto (JSON non valido (nascosto alla posizione %1))").arg(pe.offset));
    }

    // a row of ours with an outside piece, as the plugin makes one: the piece is never translated (even when it is the
    // English of a text of ours), never markup, never a place to fill, and the row stays bounded
    void outsidePieceOfARow()
    {
        ServerEntry e;
        e.net = Net::Web;
        e.id = QStringLiteral("x");
        e.address = QStringLiteral("https://evil.example.org/");
        e.state = ConnState::Error;
        e.description = MX_TT("%1 (%2)").arg(TypedText::outside(QStringLiteral("<b>Disabled</b> %1 evil.example.org"))).arg(MX_TT("not allowed by you"));
        e.ownDescription = true;   // as WebSearchPlugin::servers()
        expect(e, QStringLiteral("<b>Disabled</b> %1 evil.example.org (non consentito da te)"), QStringLiteral("nascosto (non consentito da te)"));
        e.description = MX_TT("%1 (%2)").arg(TypedText::outside(QString(500, QLatin1Char('w')))).arg(MX_TT("not allowed by you"));
        hide(false);
        QVERIFY2(shown(e).size() <= kMapTextMax, qPrintable(QString::number(shown(e).size())));
        QVERIFY(shown(e).startsWith(QString(100, QLatin1Char('w'))));
    }
};

QTEST_MAIN(TstWebRowsLang)
#include "tst_web_rows_lang.moc"
