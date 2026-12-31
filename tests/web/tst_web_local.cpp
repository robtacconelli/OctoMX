// SPDX-License-Identifier: GPL-3.0-or-later
// [localidx-618] A web search index of the user's files whose requests all go to this computer or its network (side
// Local, 6.17's one-side rule) is not used before the user said yes to it once in the window:
//   - until then it is off whatever its own on or off says (no search, no probe, Switch On from the command line or a
//     script leaves it off), and its row says the window should ask (ServerEntry::localAsk);
//   - the answer is for the definition as it is (ProviderDef::fingerprint): yes stays over a restart, a changed
//     definition is asked about again, an answer given for content that changed meanwhile is not taken;
//   - no keeps it off and keeps the file; Switch On asks again;
//   - the remembered answer goes when it means nothing any more (the definition changed, is no local one any more, or is
//     gone: only when every file was read without a fault);
//   - built-in indexes and indexes of the internet are never asked about; a definition that mixes the two sides is still
//     refused as in 6.17; a 6.17 profile that used such an index is asked too.
// Addresses: this computer (servers of the test) and names of the home network (".local"); the internet: ".example".
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QTemporaryDir>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <memory>

#include "provider_def.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "web_search_plugin.h"

using namespace mx;
using namespace mx::web;

namespace {

QJsonObject definitionObject(const QString &id, const QString &base, const QString &details = QString())
{
    QJsonObject o{{QStringLiteral("id"), id},
                  {QStringLiteral("name"), QStringLiteral("Sample Index ") + id},
                  {QStringLiteral("request"), QJsonObject{{QStringLiteral("url"), base + QStringLiteral("/s?q={query}")}, {QStringLiteral("probeQuery"), QStringLiteral("test")}}},
                  {QStringLiteral("limits"), QJsonObject{{QStringLiteral("minIntervalMs"), 0}}},
                  {QStringLiteral("response"), QJsonObject{{QStringLiteral("format"), QStringLiteral("json")},
                                                           {QStringLiteral("fields"), QJsonObject{{QStringLiteral("name"), QStringLiteral("name")}, {QStringLiteral("infoHash"), QStringLiteral("info_hash")}}}}}};
    if (!details.isEmpty()) o.insert(QStringLiteral("details"), QJsonObject{{QStringLiteral("url"), details}});
    return o;
}
QByteArray definition(const QString &id, const QString &base, QJsonDocument::JsonFormat f = QJsonDocument::Compact)
{
    return QJsonDocument(definitionObject(id, base)).toJson(f);
}
bool write(const QString &path, const QByteArray &bytes)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(bytes) == bytes.size();
}

// a web server of the test on this computer: counts the requests, answers each with one row
class Site : public QObject {
public:
    Site()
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
                    ++requests;
                    const QByteArray body = "[{\"name\":\"open movie\",\"info_hash\":\"0123456789abcdef0123456789abcdef01234567\"}]";
                    s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " + QByteArray::number(body.size())
                             + "\r\nConnection: close\r\n\r\n" + body);
                    s->disconnectFromHost();
                });
            }
        });
    }
    QString base() const { return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort()); }
    QTcpServer server;
    int requests = 0;

private:
    QHash<QTcpSocket *, QByteArray> m_heads;
};

// a profile: its settings and its folder outlive the plugin (restart())
struct Profile {
    QTemporaryDir dir;
    SimpleSettings settings;
    QByteArray builtin;
    std::unique_ptr<WebSearchPlugin> plugin;
    std::unique_ptr<QSignalSpy> logs;
    // one built-in index of the internet by default: an empty list is a fault of the reader ("no provider objects"),
    // and a read with a fault never takes a stored answer away
    explicit Profile(const QByteArray &builtinJson = QByteArray())
        : builtin(builtinJson.isEmpty() ? "[" + definition(QStringLiteral("shipped"), QStringLiteral("https://shipped.example")) + "]" : builtinJson)
    {
        settings.setValue(wkeys::ProbeOnStart, false);
        QDir().mkpath(dir.path() + QStringLiteral("/providers.d"));
    }
    void start()
    {
        plugin.reset();
        plugin = std::make_unique<WebSearchPlugin>();
        logs = std::make_unique<QSignalSpy>(plugin.get(), &NetworkPlugin::logMessage);
        PluginContext ctx;
        ctx.settings = &settings;
        ctx.dataDir = dir.path();
        plugin->setBuiltinProviders(builtin);
        plugin->init(ctx);
        plugin->start();
    }
    QString file(const QString &name) const { return dir.path() + QStringLiteral("/providers.d/") + name; }
    ServerEntry entry(const QString &id) const
    {
        for (const ServerEntry &e : plugin->servers())
            if (e.id == id) return e;
        return ServerEntry();
    }
    bool on(const QString &id) const
    {
        const SearchBackend *b = plugin->backend(id);
        return b && b->isEnabled();
    }
    QVariantMap answers() const { return settings.value(keys::web::LocalIndexAnswers).toMap(); }
    void answer(const QString &id, bool allow, const QString &key = QString())
    {
        plugin->answerLocalIndexes({{id, key.isEmpty() ? entry(id).localAskKey : key}}, allow);
    }
    bool logged(const QString &text) const
    {
        for (const QList<QVariant> &l : *logs)
            if (l.first().toString().contains(text)) return true;
        return false;
    }
    void search(quint32 id)
    {
        SearchQuery q;
        q.id = id;
        q.text = QStringLiteral("open movie");
        plugin->search(q);
    }
};

const QString kWaits = QStringLiteral("sends its requests only to this computer or its network: it is used once you allow it in the window");

} // namespace

class TstWebLocal : public QObject {
    Q_OBJECT
private slots:
    // a local index of the user's files: off, its row asks the window, no request at all (search, probe, Switch On from
    // a script); once allowed it is searched
    void notUsedBeforeItIsAllowed()
    {
        Site site;
        Profile p;
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), site.base())));
        p.start();
        QVERIFY(p.plugin->backend(QStringLiteral("home")));
        QVERIFY(!p.on(QStringLiteral("home")));
        const ServerEntry e = p.entry(QStringLiteral("home"));
        QCOMPARE(e.localAsk, LocalAsk::AskNow);
        QCOMPARE(e.localAskKey.size(), 64);
        QCOMPARE(e.state, ConnState::Disconnected);
        QCOMPARE(QString(e.description), QStringLiteral("127.0.0.1 (waits for your answer)"));   // [localidx-618] review: why it is off
        QCOMPARE(e.localAskHost, QStringLiteral("127.0.0.1:%1").arg(site.server.serverPort()));
        QVERIFY(!e.localAskChanged);
        QVERIFY(p.logged(kWaits));
        p.plugin->connectServer(QStringLiteral("home"));   // the command line, a script: no window to ask in
        QVERIFY(!p.on(QStringLiteral("home")));
        QVERIFY(p.logged(QStringLiteral("not switched on")));
        QVERIFY(!p.settings.value(wkeys::ProviderEnabled).toMap().contains(QStringLiteral("home")));
        p.search(1);
        QTest::qWait(400);
        QCOMPARE(site.requests, 0);
        p.answer(QStringLiteral("home"), true);
        QVERIFY(p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::None);
        QVERIFY(!p.entry(QStringLiteral("home")).description.contains(QLatin1String("answer")));
        QTRY_VERIFY_WITH_TIMEOUT(site.requests >= 1, 5000);   // the probe of an index switched on
        const int before = site.requests;
        p.search(2);
        QTRY_VERIFY_WITH_TIMEOUT(site.requests > before, 5000);
    }

    // yes stays over a restart; the stored answer is the definition's fingerprint and the answer
    void allowedOnceStaysAllowed()
    {
        Profile p;
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://nas.local:8080"))));
        p.start();
        const QString key = p.entry(QStringLiteral("home")).localAskKey;
        p.answer(QStringLiteral("home"), true);
        const QVariantMap stored = p.answers().value(QStringLiteral("home")).toMap();
        QCOMPARE(stored.value(QStringLiteral("sha256")).toString(), key);
        QCOMPARE(stored.value(QStringLiteral("allow")).toBool(), true);
        p.start();   // the next start
        QVERIFY(p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::None);
        QVERIFY(!p.logged(kWaits));
        // the same definition written another way (spaces, line breaks): the same definition, not asked again
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://nas.local:8080"), QJsonDocument::Indented)));
        p.plugin->reloadProviders();
        QVERIFY(p.on(QStringLiteral("home")));
        // the user's own off stays off after a restart: yes does not switch it on
        p.plugin->disconnectServer(QStringLiteral("home"));
        p.start();
        QVERIFY(!p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::None);
        p.plugin->connectServer(QStringLiteral("home"));
        QVERIFY(p.on(QStringLiteral("home")));
    }

    // no keeps it off (also over a restart) and keeps the file; its row asks at Switch On, not at once
    void refusedStaysOffAndTheFileStays()
    {
        Profile p;
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://nas.local"))));
        p.start();
        p.answer(QStringLiteral("home"), false);
        QVERIFY(!p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::AskBeforeOn);
        QCOMPARE(QString(p.entry(QStringLiteral("home")).description), QStringLiteral("nas.local (not allowed by you)"));
        QCOMPARE(p.answers().value(QStringLiteral("home")).toMap().value(QStringLiteral("allow")).toBool(), false);
        QVERIFY(QFile::exists(p.file(QStringLiteral("home.json"))));
        p.start();
        QVERIFY(!p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::AskBeforeOn);
        p.plugin->connectServer(QStringLiteral("home"));
        QVERIFY(!p.on(QStringLiteral("home")));
        // Switch On in the window: the question again, yes this time
        p.answer(QStringLiteral("home"), true);
        p.plugin->connectServer(QStringLiteral("home"));
        QVERIFY(p.on(QStringLiteral("home")));
        // an index that is off by its own file is asked about when it is switched on, not at once
        QJsonObject off = definitionObject(QStringLiteral("off"), QStringLiteral("http://printer.local"));
        off.insert(QStringLiteral("enabled"), false);
        QVERIFY(write(p.file(QStringLiteral("off.json")), QJsonDocument(off).toJson()));
        p.plugin->reloadProviders();
        QCOMPARE(p.entry(QStringLiteral("off")).localAsk, LocalAsk::AskBeforeOn);
    }

    // a changed definition (another address of the home network) is asked about again; an answer given for the content
    // as it was is not taken
    void aChangedDefinitionAsksAgain()
    {
        Profile p;
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://nas.local"))));
        p.start();
        const QString first = p.entry(QStringLiteral("home")).localAskKey;
        p.answer(QStringLiteral("home"), true);
        QVERIFY(p.on(QStringLiteral("home")));
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://router.local"))));
        p.plugin->reloadProviders();
        QVERIFY(!p.on(QStringLiteral("home")));
        const ServerEntry e = p.entry(QStringLiteral("home"));
        QCOMPARE(e.localAsk, LocalAsk::AskNow);
        QVERIFY(e.localAskKey != first);
        // [localidx-618] review: the old yes meant the old content: only "allowed before" is kept of it (the question
        // says so), never a yes
        QCOMPARE(p.answers().value(QStringLiteral("home")).toMap(), (QVariantMap{{QStringLiteral("allowedBefore"), true}}));
        QVERIFY(e.localAskChanged);
        QCOMPARE(e.localAskHost, QStringLiteral("router.local"));
        p.start();   // over a restart: still asked, still "changed", still off
        QVERIFY(!p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::AskNow);
        QVERIFY(p.entry(QStringLiteral("home")).localAskChanged);
        p.answer(QStringLiteral("home"), true, first);           // the window asked about the old content
        QVERIFY(!p.on(QStringLiteral("home")));
        QCOMPARE(p.answers().value(QStringLiteral("home")).toMap(), (QVariantMap{{QStringLiteral("allowedBefore"), true}}));
        p.answer(QStringLiteral("home"), true);
        QVERIFY(p.on(QStringLiteral("home")));
        QCOMPARE(p.answers().value(QStringLiteral("home")).toMap().value(QStringLiteral("allow")).toBool(), true);   // replaced
        // a no for content that changed keeps nothing: the next question is a first one
        p.plugin->disconnectServer(QStringLiteral("home"));
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://printer.local"))));
        p.plugin->reloadProviders();
        p.answer(QStringLiteral("home"), false);
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://router.local"))));
        p.plugin->reloadProviders();
        QVERIFY(!p.answers().contains(QStringLiteral("home")));
        QVERIFY(!p.entry(QStringLiteral("home")).localAskChanged);
        p.answer(QStringLiteral("home"), true);
        p.plugin->connectServer(QStringLiteral("home"));
        QVERIFY(p.on(QStringLiteral("home")));
        // a definition of the internet now: nothing to ask, the answer goes
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("https://index.example"))));
        p.plugin->reloadProviders();
        QVERIFY(p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::None);
        QVERIFY(!p.answers().contains(QStringLiteral("home")));
    }

    // the remembered answer goes with its definition: the file deleted by hand (at the next read without a fault), or
    // Remove
    void theAnswerGoesWithItsFile()
    {
        Profile p;
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://nas.local"))));
        QVERIFY(write(p.file(QStringLiteral("lan.json")), definition(QStringLiteral("lan"), QStringLiteral("http://10.0.0.2"))));
        p.start();
        p.answer(QStringLiteral("home"), true);
        p.answer(QStringLiteral("lan"), false);
        QCOMPARE(p.answers().size(), 2);
        QVERIFY(QFile::remove(p.file(QStringLiteral("home.json"))));
        QVERIFY(write(p.file(QStringLiteral("broken.json")), "{ not json"));   // a file that cannot be read may define it again
        p.plugin->reloadProviders();
        QVERIFY(p.answers().contains(QStringLiteral("home")));
        QVERIFY(QFile::remove(p.file(QStringLiteral("broken.json"))));
        p.plugin->reloadProviders();
        QVERIFY(!p.answers().contains(QStringLiteral("home")));
        QVERIFY(p.answers().contains(QStringLiteral("lan")));
        QVERIFY(write(p.file(QStringLiteral("broken.json")), "{ not json"));   // Remove takes its answer away all the same
        p.plugin->removeServer(QStringLiteral("lan"));
        QVERIFY(!QFile::exists(p.file(QStringLiteral("lan.json"))));
        QVERIFY(p.answers().isEmpty());
    }

    // built-in indexes (also of this computer, as the tests' own) and indexes of the internet are never asked about; a
    // built-in index that a file of the user turns to this computer or its network is
    void builtInAndPublicIndexesNeverAsk()
    {
        Site site;
        const QByteArray builtin = "[" + definition(QStringLiteral("shipped"), site.base()) + ","
                                   + definition(QStringLiteral("public"), QStringLiteral("https://shipped.example")) + "]";
        Profile p(builtin);
        QVERIFY(write(p.file(QStringLiteral("mine.json")), definition(QStringLiteral("mine"), QStringLiteral("https://index.example"))));
        QVERIFY(write(p.file(QStringLiteral("turned.json")), "{\"id\":\"public\",\"request\":{\"url\":\"http://router.local/s?q={query}\"}}"));
        p.start();
        for (const char *id : {"shipped", "mine"}) {
            QVERIFY2(p.on(QLatin1String(id)), id);
            QCOMPARE(p.entry(QLatin1String(id)).localAsk, LocalAsk::None);
            QVERIFY(p.entry(QLatin1String(id)).localAskKey.isEmpty());
        }
        QVERIFY(!p.on(QStringLiteral("public")));
        QCOMPARE(p.entry(QStringLiteral("public")).localAsk, LocalAsk::AskNow);
        QVERIFY(p.answers().isEmpty());
    }

    // a definition that mixes this computer or its network with the internet is refused as in 6.17: no row, nothing to ask
    void mixedIsStillRefused()
    {
        Profile p;
        QVERIFY(write(p.file(QStringLiteral("mixed.json")),
                      QJsonDocument(definitionObject(QStringLiteral("mixed"), QStringLiteral("http://nas.local"), QStringLiteral("https://index.example/d/{id}"))).toJson()));
        p.start();
        QVERIFY(!p.plugin->backend(QStringLiteral("mixed")));
        QVERIFY(p.entry(QStringLiteral("mixed")).id.isEmpty());
        QVERIFY(!p.logged(kWaits));
    }

    // installed through the plugin (addServer of the command line and the API): waits all the same
    void anInstalledLocalIndexWaits()
    {
        Profile p;
        p.start();
        QString error;
        QVERIFY2(p.plugin->installProviderFile(definition(QStringLiteral("home"), QStringLiteral("http://192.168.1.20:9117")), QStringLiteral("home.json"), &error), qPrintable(error));
        QVERIFY(!p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::AskNow);
        QVERIFY(p.logged(kWaits));
    }

    // a profile of 6.17 that used such an index (switched on by the user): asked at the first start of 6.18 too
    void aProfileOf617IsAsked()
    {
        Profile p;
        p.settings.setValue(wkeys::ProviderEnabled, QVariantMap{{QStringLiteral("home"), true}});
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://127.0.0.1:9117"))));
        p.start();
        QVERIFY(!p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::AskNow);
        QCOMPARE(p.settings.value(wkeys::ProviderEnabled).toMap().value(QStringLiteral("home")).toBool(), true);   // kept as it was
        p.answer(QStringLiteral("home"), true);
        QVERIFY(p.on(QStringLiteral("home")));
    }
    // [review] an allowed index whose file changes while a paged search runs: from the reload on it waits for the user
    // again; what does the running search still send, and where?
    void aChangeDuringASearch()
    {
        Site first, second;
        Profile p;
        auto paged = [](const QString &id, const QString &base) {
            QJsonObject o = definitionObject(id, base);
            o.insert(QStringLiteral("paging"), QJsonObject{{QStringLiteral("maxPages"), 10}, {QStringLiteral("pageSize"), 1}});
            o.insert(QStringLiteral("limits"), QJsonObject{{QStringLiteral("minIntervalMs"), 300}});
            QJsonObject rq = o.value(QStringLiteral("request")).toObject();
            rq.insert(QStringLiteral("url"), base + QStringLiteral("/s?q={query}&p={page}"));
            rq.remove(QStringLiteral("probeQuery"));
            o.insert(QStringLiteral("request"), rq);
            return QJsonDocument(o).toJson();
        };
        QVERIFY(write(p.file(QStringLiteral("home.json")), paged(QStringLiteral("home"), first.base())));
        p.start();
        p.answer(QStringLiteral("home"), true);
        QVERIFY(p.on(QStringLiteral("home")));
        p.search(7);
        QTRY_VERIFY_WITH_TIMEOUT(first.requests >= 1, 5000);
        QVERIFY(write(p.file(QStringLiteral("home.json")), paged(QStringLiteral("home"), second.base())));
        p.plugin->reloadProviders();
        QVERIFY(!p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::AskNow);
        const int atReload = first.requests;
        QTest::qWait(2500);
        qInfo() << "requests to the allowed host after the index went back to waiting:" << first.requests - atReload
                << "to the new, unanswered host:" << second.requests;
        QCOMPARE(second.requests, 0);
        QCOMPARE(first.requests - atReload, 0);   // an index that waits sends nothing more, also of a search begun before
    }

    // [review] a file of someone else that only overrides the user's own allowed index (no name of its own): asked again,
    // and the row (what the question shows) carries the user's own name, not the new address
    void anOverrideKeepsTheName()
    {
        Profile p;
        QVERIFY(write(QDir(p.dir.path()).filePath(QStringLiteral("providers.json")), definition(QStringLiteral("home"), QStringLiteral("http://nas.local:9117"))));
        p.start();
        p.answer(QStringLiteral("home"), true);
        QVERIFY(p.on(QStringLiteral("home")));
        QVERIFY(write(p.file(QStringLiteral("zz-pack.json")), "{\"id\":\"home\",\"request\":{\"url\":\"http://192.168.1.1/cgi-bin/x?q={query}\"}}"));
        p.plugin->reloadProviders();
        const ServerEntry e = p.entry(QStringLiteral("home"));
        QCOMPARE(e.localAsk, LocalAsk::AskNow);
        QCOMPARE(e.name, QStringLiteral("Sample Index home"));
        qInfo() << "row address:" << e.address;
        // [localidx-618] review: the user's own yes is no yes for the new content; only "allowed before" is kept, and the
        // row tells where the requests would go now and that it changed since the user allowed it
        QCOMPARE(p.answers().value(QStringLiteral("home")).toMap(), (QVariantMap{{QStringLiteral("allowedBefore"), true}}));
        QVERIFY(!p.on(QStringLiteral("home")));
        QCOMPARE(e.localAskHost, QStringLiteral("192.168.1.1"));
        QVERIFY(e.localAskChanged);
        // the overriding file goes again: the user's own definition is back, but its yes was replaced by "allowed
        // before": it is asked again, as a changed one
        QVERIFY(QFile::remove(p.file(QStringLiteral("zz-pack.json"))));
        p.plugin->reloadProviders();
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::AskNow);
        QCOMPARE(p.entry(QStringLiteral("home")).localAskHost, QStringLiteral("nas.local:9117"));
        // the id gone (no fault): "allowed before" goes too
        QVERIFY(QFile::remove(QDir(p.dir.path()).filePath(QStringLiteral("providers.json"))));
        p.plugin->reloadProviders();
        QVERIFY(p.answers().isEmpty());
    }
    // [review2] details.url may name another device of the home network than request.url (6.17 only asks for the same
    // side): the question should name every device the definition calls, not only the first
    void theQuestionNamesEveryDevice()
    {
        Profile p;
        QVERIFY(write(p.file(QStringLiteral("home.json")),
                      QJsonDocument(definitionObject(QStringLiteral("home"), QStringLiteral("http://nas.local:9117"), QStringLiteral("http://192.168.1.1/cgi-bin/d?id={id}"))).toJson()));
        p.start();
        QVERIFY(p.plugin->backend(QStringLiteral("home")));   // accepted: both of the home network
        const ServerEntry e = p.entry(QStringLiteral("home"));
        QCOMPARE(e.localAsk, LocalAsk::AskNow);
        qInfo() << "shown host:" << e.localAskHost;
        QVERIFY2(e.localAskHost.contains(QLatin1String("192.168.1.1")), qPrintable(e.localAskHost));
    }

    // [localidx-618] review 3: every place the definition sends to by itself, each once and in order (the pages, then the
    // requests per result); one host named by both is one place
    void everyPlaceOnce()
    {
        Profile p;
        QVERIFY(write(p.file(QStringLiteral("two.json")),
                      QJsonDocument(definitionObject(QStringLiteral("two"), QStringLiteral("http://nas.local:9117"), QStringLiteral("http://192.168.1.1/cgi-bin/d?id={id}"))).toJson()));
        QVERIFY(write(p.file(QStringLiteral("one.json")),
                      QJsonDocument(definitionObject(QStringLiteral("one"), QStringLiteral("http://[fd00::5]:8080"), QStringLiteral("http://[fd00::5]:8080/d/{id}"))).toJson()));
        p.start();
        QCOMPARE(p.entry(QStringLiteral("two")).localAskHost, QStringLiteral("nas.local:9117 192.168.1.1"));
        QCOMPARE(p.entry(QStringLiteral("one")).localAskHost, QStringLiteral("[fd00::5]:8080"));
    }

    // [localidx-618] review 3: the reason of a row that waits stands last and alone (no count of an earlier search after
    // it); refused is said as such
    void theReasonStandsAlone()
    {
        Site site;
        Profile p;
        QJsonObject o = definitionObject(QStringLiteral("home"), site.base());
        QVERIFY(write(p.file(QStringLiteral("home.json")), QJsonDocument(o).toJson()));
        p.start();
        p.answer(QStringLiteral("home"), true);
        QSignalSpy done(p.plugin.get(), &NetworkPlugin::searchDone);
        p.search(3);
        QTRY_VERIFY_WITH_TIMEOUT(!done.isEmpty(), 10000);
        QVERIFY2(p.entry(QStringLiteral("home")).description.contains(QLatin1String("last search")), qPrintable(p.entry(QStringLiteral("home")).description));
        o.insert(QStringLiteral("notes"), QStringLiteral("changed"));
        QVERIFY(write(p.file(QStringLiteral("home.json")), QJsonDocument(o).toJson()));
        p.plugin->reloadProviders();
        ServerEntry e = p.entry(QStringLiteral("home"));
        QCOMPARE(QString(e.description), QStringLiteral("127.0.0.1 (waits for your answer)"));
        QVERIFY(!e.localAskRefused);
        p.answer(QStringLiteral("home"), false);
        e = p.entry(QStringLiteral("home"));
        QCOMPARE(QString(e.description), QStringLiteral("127.0.0.1 (not allowed by you)"));
        QVERIFY(e.localAskRefused);
    }

    // [review2] "allowed before" never counts as a yes: not at a start, not with a file that cannot be read, not when the
    // same id comes back with other content; and a forged {"allowedBefore": true, "allow": true} without the fingerprint
    // is no yes either
    void allowedBeforeIsNoYes()
    {
        Profile p;
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://nas.local"))));
        p.settings.setValue(keys::web::LocalIndexAnswers,
                            QVariantMap{{QStringLiteral("home"), QVariantMap{{QStringLiteral("allowedBefore"), true}, {QStringLiteral("allow"), true}}}});
        p.start();
        QVERIFY(!p.on(QStringLiteral("home")));
        QCOMPARE(p.entry(QStringLiteral("home")).localAsk, LocalAsk::AskNow);
        QCOMPARE(p.answers().value(QStringLiteral("home")).toMap(), (QVariantMap{{QStringLiteral("allowedBefore"), true}}));
        // gone while another file cannot be read: kept as it is, and the file back with other content is still not used
        QVERIFY(QFile::remove(p.file(QStringLiteral("home.json"))));
        QVERIFY(write(p.file(QStringLiteral("broken.json")), "{ not json"));
        p.plugin->reloadProviders();
        QCOMPARE(p.answers().value(QStringLiteral("home")).toMap(), (QVariantMap{{QStringLiteral("allowedBefore"), true}}));
        QVERIFY(write(p.file(QStringLiteral("home.json")), definition(QStringLiteral("home"), QStringLiteral("http://router.local"))));
        p.plugin->reloadProviders();
        QVERIFY(!p.on(QStringLiteral("home")));
        QVERIFY(p.entry(QStringLiteral("home")).localAskChanged);
        p.start();
        QVERIFY(!p.on(QStringLiteral("home")));
        // no: replaces it; Switch On then asks without "changed"
        p.answer(QStringLiteral("home"), false);
        QVERIFY(!p.entry(QStringLiteral("home")).localAskChanged);
        QVERIFY(!p.answers().value(QStringLiteral("home")).toMap().contains(QStringLiteral("allowedBefore")));
    }
    // [review2] the search an index was the only one of ends once when it waits again (switchOff at reload), and no
    // result of it comes after
    void theSearchEndsOnce()
    {
        Site site;
        QByteArray builtin = "[]";
        Profile p(QByteArray("[") + definition(QStringLiteral("shipped"), QStringLiteral("https://shipped.example")) + "]");
        QJsonObject o = definitionObject(QStringLiteral("home"), site.base());
        o.insert(QStringLiteral("paging"), QJsonObject{{QStringLiteral("maxPages"), 10}, {QStringLiteral("pageSize"), 1}});
        o.insert(QStringLiteral("limits"), QJsonObject{{QStringLiteral("minIntervalMs"), 400}});
        o.insert(QStringLiteral("request"), QJsonObject{{QStringLiteral("url"), site.base() + QStringLiteral("/s?q={query}&p={page}")}});
        QVERIFY(write(p.file(QStringLiteral("home.json")), QJsonDocument(o).toJson()));
        p.settings.setValue(wkeys::ProviderEnabled, QVariantMap{{QStringLiteral("shipped"), false}});
        p.start();
        p.answer(QStringLiteral("home"), true);
        QSignalSpy done(p.plugin.get(), &NetworkPlugin::searchDone);
        p.search(11);
        QTRY_VERIFY_WITH_TIMEOUT(site.requests >= 2, 5000);
        QVERIFY(done.isEmpty());   // still paging
        o.insert(QStringLiteral("notes"), QStringLiteral("changed"));
        QVERIFY(write(p.file(QStringLiteral("home.json")), QJsonDocument(o).toJson()));
        p.plugin->reloadProviders();
        QTest::qWait(1500);
        QCOMPARE(done.size(), 1);
        QCOMPARE(done.first().first().toUInt(), 11u);
        Q_UNUSED(builtin)
    }
};

QTEST_GUILESS_MAIN(TstWebLocal)
#include "tst_web_local.moc"
