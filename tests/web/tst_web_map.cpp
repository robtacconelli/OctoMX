// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the web search indexes (docs/designs/network-maps/web.md): what is noted of a search and of the last
// day, that reading it sends nothing, and what Switch On, Switch Off, Try Now and Remove of its tab do.
// [maps-2] Typed: the parts are read with webOf() (mx/maps/web_map.h).
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QSignalSpy>
#include <QtTest/QTest>

#include <algorithm>

#include "mx/maps/web_map.h"
#include "mx/profile_clock.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "web_search_plugin.h"
#include "hit_builder.h"
#include "web_map.h"

using namespace mx;
using namespace mx::web;
namespace wm = mx::webmap;
using St = wm::StepState;

// the parts of the map; a part that is not there reads as one of nothing
const wm::Node &webOf(const MapNode &n)
{
    static const wm::Node none;
    const wm::Node *d = n.detail.get<wm::Node>();
    return d ? *d : none;
}
const wm::Step &webOf(const MapStep &s)
{
    static const wm::Step none;
    const wm::Step *d = s.detail.get<wm::Step>();
    return d ? *d : none;
}
wm::Figures figuresOf(const NetworkMap &m)
{
    const wm::Figures *d = m.detail.get<wm::Figures>();
    return d ? *d : wm::Figures();
}
int zeros(const wm::Day &d) { return int(std::count(d.begin(), d.end(), quint8(0))); }

// an index without a network: the test says what it answers
class FakeIndex : public SearchBackend {
public:
    explicit FakeIndex(const QString &id) : m_id(id) {}
    QString id() const override { return m_id; }
    QString displayName() const override { return m_id.toUpper(); }
    QString description() const override { return m_id + QStringLiteral(".example"); }
    QString address() const override { return QStringLiteral("https://%1.example/").arg(m_id); }
    bool accepts(const BackendQuery &q) const override { return q.type != refused; }
    void search(const BackendQuery &q) override
    {
        ++searches;
        if (!noRequest) emit asked(q.searchId);
    }
    void cancel(quint32) override { ++cancels; }
    void cancelAll() override {}
    void probe() override { ++probes; }
    bool canProbe() const override { return true; }

    void rows(quint32 search, const QList<QByteArray> &hashes)
    {
        QList<TorrentRecord> l;
        for (const QByteArray &h : hashes) {
            TorrentRecord r;
            r.providerId = m_id;
            r.name = QStringLiteral("open movie ") + QString::fromLatin1(h);
            if (h.startsWith("web")) r.httpUrl = QStringLiteral("https://files.example/") + QString::fromLatin1(h);   // no hash
            else r.btih = h.leftJustified(20, '0');
            l << r;
        }
        emit results(search, l);
    }
    void done(quint32 search, int found) { markOk(120, found); emit finished(search, true, QString()); }
    void fails(quint32 search)
    {
        markFailed(MX_TT("HTTP %1, refused by the site").num(403), 80, 0, FailKind::Refused);
        if (search) emit finished(search, false, m_health.lastError);
    }
    void failsBetweenSearches() { fails(0); }
    // [maps-3] the index notes a failure in its own words, and the search is told other words (an unreadable page: the
    // parser's message)
    void failsWith(quint32 search, const TypedText &noted, FailKind kind, const QString &told)
    {
        markFailed(noted, 80, 0, kind);
        emit finished(search, false, told);
    }
    // a search that ends before a request could leave (a link that is no link)
    void endsBeforeTheRequest(quint32 search, const QString &why) { emit finished(search, false, why); }

    MediaType refused = MediaType::Software;
    bool noRequest = false;                     // search() sends nothing: no asked()
    int searches = 0, probes = 0, cancels = 0;

private:
    QString m_id;
};

// counts who connects and what is asked, and answers every request with an empty list. A request may come in pieces: the
// head is gathered until its end
class Counter : public QObject {
public:
    Counter()
    {
        server.listen(QHostAddress::LocalHost, 0);
        connect(&server, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = server.nextPendingConnection()) {
                ++connections;
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, this, [this, s] {
                    QByteArray &head = m_heads[s];
                    head += s->readAll();
                    const qsizetype end = head.indexOf("\r\n\r\n");
                    if (end < 0) return;
                    paths << QString::fromLatin1(head.left(head.indexOf("\r\n")).split(' ').value(1));   // "GET /x?q=... HTTP/1.1"
                    m_heads.remove(s);
                    s->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 2\r\nConnection: close\r\n\r\n[]");
                    s->disconnectFromHost();
                });
            }
        });
    }
    // the indexes asked, each once ("/x", "/y"), whatever connections the requests took
    QStringList askedIndexes() const
    {
        QStringList l;
        for (const QString &p : paths) l << p.section(QLatin1Char('?'), 0, 0);
        l.removeDuplicates();
        l.sort();
        return l;
    }
    QTcpServer server;
    int connections = 0;
    QStringList paths;

private:
    QHash<QTcpSocket *, QByteArray> m_heads;
};

static QByteArray definition(const QString &id, const QString &base = QStringLiteral("https://index.example"))
{
    return QStringLiteral("{\"id\":\"%1\",\"name\":\"Index %1\",\"request\":{\"url\":\"%2/%1?q={query}\"},\"limits\":{\"minIntervalMs\":0},"
                          "\"response\":{\"format\":\"json\",\"fields\":{\"name\":\"name\",\"infoHash\":\"info_hash\"}}}").arg(id, base).toUtf8();
}

class TstWebMap : public QObject {
    Q_OBJECT

    struct Setup {
        QTemporaryDir dir;
        SimpleSettings settings;
        WebSearchPlugin plugin;
        QHash<QString, FakeIndex *> index;
        explicit Setup(const QStringList &ids, const QByteArray &builtin = "[]")
        {
            settings.setValue(wkeys::ProbeOnStart, false);
            PluginContext ctx;
            ctx.settings = &settings;
            ctx.dataDir = dir.path();
            plugin.setBuiltinProviders(builtin);
            plugin.init(ctx);
            for (const QString &id : ids) {
                index.insert(id, new FakeIndex(id));
                plugin.addBackend(index.value(id));
            }
            plugin.start();
        }
        void search(quint32 id, MediaType type = MediaType::Any, bool background = false)
        {
            SearchQuery q;
            q.id = id;
            q.text = QStringLiteral("open movie");
            q.type = type;
            q.background = background;
            plugin.search(q);
        }
        MapStep step(const QString &id, int run = 0) const
        {
            const NetworkMap m = plugin.networkMap();
            if (run < m.runs.size())
                for (const MapStep &s : m.runs.at(run).steps)
                    if (s.node == id) return s;
            return {};
        }
        MapNode node(const QString &id) const
        {
            for (const MapNode &n : plugin.networkMap().nodes)
                if (n.id == id) return n;
            return {};
        }
    };
    static QStringList abc() { return {QStringLiteral("a"), QStringLiteral("b"), QStringLiteral("c")}; }

private slots:
    void theDayMovesOn()
    {
        const qint64 t0 = 1000 * wm::kFieldMs + 5;
        DayFields d;
        QVERIFY(d.answered(t0) == wm::Day{});
        d.note(true, t0);
        d.note(true, t0 + 1);
        d.note(false, t0 + 2);
        QCOMPARE(int(d.answered(t0).back()), 2);
        QCOMPARE(int(d.failed(t0).back()), 1);
        // reading later moves the fields, and changes nothing that is kept
        const qint64 later = t0 + 3 * wm::kFieldMs;
        QCOMPARE(int(d.answered(later).at(44)), 2);
        QCOMPARE(zeros(d.answered(later)), 47);
        QCOMPARE(int(d.answered(t0).back()), 2);
        d.note(true, later);
        QCOMPARE(int(d.answered(later).at(44)), 2);
        QCOMPARE(int(d.answered(later).back()), 1);
        QCOMPARE(int(d.answered(t0 + 47 * wm::kFieldMs).front()), 2);     // the oldest field
        QCOMPARE(zeros(d.failed(t0 + 48 * wm::kFieldMs)), 48);            // a day later it is gone
        d.note(false, later - 2 * wm::kFieldMs);                          // the clock was set back
        QCOMPARE(int(d.failed(later).back()), 1);
        for (int i = 0; i < 400; ++i) d.note(true, later);
        QCOMPARE(int(d.answered(later).back()), 255);
    }

    // [maps-3] the day of the map ends with the newest field noted by any index: hours without an event change nothing,
    // the next answer moves the day on, and an index that was quiet moves with it
    void theDayEndsWithItsNewestField()
    {
        Setup s({QStringLiteral("a"), QStringLiteral("b")});
        s.index[QStringLiteral("a")]->done(0, 1);
        s.index[QStringLiteral("b")]->failsBetweenSearches();
        const NetworkMap first = s.plugin.networkMap();
        QCOMPARE(int(webOf(first.nodes.at(0)).answered.back()), 1);
        ProfileClock::setWallShiftForTest(2 * 3600 * 1000);   // two hours later
        QVERIFY(s.plugin.networkMap() == first);
        s.index[QStringLiteral("a")]->done(0, 1);
        const NetworkMap moved = s.plugin.networkMap();
        ProfileClock::setWallShiftForTest(0);
        const qint64 fields = (figuresOf(moved).dayFrom - figuresOf(first).dayFrom) / wm::kFieldMs;
        QVERIFY2(fields == 4 || fields == 5, qPrintable(QString::number(fields)));   // 5: a full half hour passed meanwhile
        QCOMPARE(int(webOf(moved.nodes.at(0)).answered.back()), 1);
        QCOMPARE(int(webOf(moved.nodes.at(0)).answered.at(wm::kFields - 1 - fields)), 1);
        QCOMPARE(int(webOf(moved.nodes.at(1)).failed.at(wm::kFields - 1 - fields)), 1);
        QCOMPARE(int(webOf(moved.nodes.at(1)).failed.back()), 0);
    }

    void aSearch()
    {
        const qint64 made = QDateTime::currentMSecsSinceEpoch();
        Setup s(QStringList(abc()) << QStringLiteral("off") << QStringLiteral("bad") << QStringLiteral("audio"));
        s.plugin.disconnectServer(QStringLiteral("off"));
        s.index[QStringLiteral("bad")]->failsBetweenSearches();
        s.index[QStringLiteral("audio")]->refused = MediaType::Video;
        const qint64 before = QDateTime::currentMSecsSinceEpoch();
        s.search(7, MediaType::Video);
        FakeIndex *a = s.index[QStringLiteral("a")], *b = s.index[QStringLiteral("b")], *c = s.index[QStringLiteral("c")];
        QCOMPARE(a->searches + b->searches + c->searches, 3);

        // still running: what is there so far
        a->rows(7, {"one", "two", "web1"});
        QCOMPARE(s.step(QStringLiteral("a")).results, 3);
        QCOMPARE(webOf(s.step(QStringLiteral("a"))).state, St::Waiting);
        QCOMPARE(s.plugin.networkMap().runs.first().ended, 0);
        QTest::qWait(5);
        b->rows(7, {"two", "three"});
        a->done(7, 3);
        b->done(7, 2);
        c->fails(7);

        const qint64 at = QDateTime::currentMSecsSinceEpoch();
        const NetworkMap m = s.plugin.networkMap();
        QCOMPARE(m.id, MapId::None);              // the hub says which map it is
        QCOMPARE(m.runs.size(), 1);
        const MapRun run = m.runs.first();
        QCOMPARE(run.subject, QStringLiteral("open movie"));
        QVERIFY(run.started >= before && run.ended >= run.started);
        QCOMPARE(run.asked, 3);
        QCOMPARE(run.answered, 2);
        QCOMPARE(run.results, 4);                 // one, two, web1, three
        QCOMPARE(run.steps.size(), 6);

        const MapStep sa = s.step(QStringLiteral("a")), sb = s.step(QStringLiteral("b")), sc = s.step(QStringLiteral("c"));
        QCOMPARE(webOf(sa).state, St::Found);
        QCOMPARE(sa.results, 3);
        QCOMPARE(webOf(sa).onlyHere, 2);
        QCOMPARE(webOf(sa).noHash, 1);
        QCOMPARE(webOf(sa).name, QStringLiteral("A"));
        QCOMPARE(webOf(sb).onlyHere, 1);
        QCOMPARE(webOf(sb).noHash, 0);
        QVERIFY(sa.heardOf >= run.started && sa.asked >= sa.heardOf && sa.answered >= sa.asked);
        QVERIFY(sb.answered > sa.answered && webOf(sb).ended >= sb.answered);
        QCOMPARE(webOf(sc).state, St::Failed);
        QCOMPARE(sc.answered, 0);
        QCOMPARE(webOf(sc).fail, wm::Fail::Refused);
        QCOMPARE(webOf(sc).why.text.english(), QStringLiteral("HTTP 403, refused by the site"));

        // why the others were not asked
        const auto why = [&s](const char *id) { return webOf(s.step(QLatin1String(id))).notAsked; };
        QCOMPARE(why("off"), wm::NotAsked::SwitchedOff);
        QCOMPARE(why("bad"), wm::NotAsked::WaitsAfterFailure);
        QCOMPARE(why("audio"), wm::NotAsked::WrongKind);
        QCOMPARE(webOf(s.step(QStringLiteral("off"))).state, St::NotAsked);
        QCOMPARE(s.step(QStringLiteral("off")).asked, 0);
        QCOMPARE(s.step(QStringLiteral("off")).heardOf, 0);
        QVERIFY(webOf(s.step(QStringLiteral("bad"))).nextTry > before);

        // the indexes themselves
        const MapNode na = s.node(QStringLiteral("a")), nc = s.node(QStringLiteral("c"));
        QCOMPARE(webOf(na).state, wm::State::Answers);
        QCOMPARE(webOf(na).lastAnswerMs, 120);
        QVERIFY(webOf(na).lastGoodAnswer >= before);
        QCOMPARE(webOf(na).lastCount, 3);
        QCOMPARE(int(webOf(na).answered.back()), 1);
        QCOMPARE(webOf(nc).state, wm::State::Fails);
        QCOMPARE(webOf(nc).lastAnswerMs, -1);       // how long a failure took is no answer time
        QCOMPARE(int(webOf(nc).failed.back()), 1);
        QVERIFY(webOf(nc).nextTry > before);
        QCOMPARE(webOf(nc).why.text.english(), QStringLiteral("HTTP 403, refused by the site"));
        QCOMPARE(webOf(s.node(QStringLiteral("off"))).state, wm::State::Off);
        QCOMPARE(webOf(s.node(QStringLiteral("audio"))).state, wm::State::NotChecked);
        // every row of the list and every node are the same index
        QStringList rows, nodes;
        for (const ServerEntry &e : s.plugin.servers()) rows << e.id;
        for (const MapNode &n : m.nodes) nodes << n.id;
        QCOMPARE(rows, nodes);

        // [maps-3] the day: its newest field, the 48th, is the one of the newest answer or failure; fields begin at full half
        // hours. Nothing was counted before the plugin was made
        const qint64 from = figuresOf(m).dayFrom, newest = from + (wm::kFields - 1) * wm::kFieldMs;
        QCOMPARE(from % wm::kFieldMs, 0);
        QVERIFY2(newest >= wm::fieldOf(before) * wm::kFieldMs && newest <= wm::fieldOf(at) * wm::kFieldMs, qPrintable(QString::number(at - from)));
        // half an hour later with nothing happening: the same map
        ProfileClock::setWallShiftForTest(wm::kFieldMs);
        const NetworkMap later = s.plugin.networkMap();
        ProfileClock::setWallShiftForTest(0);
        QVERIFY(later == m);
        const qint64 since = figuresOf(m).countsSince;
        QVERIFY2(since >= made && since <= before, qPrintable(QStringLiteral("%1 %2 %3").arg(QString::number(made), QString::number(since), QString::number(before))));
        QCOMPARE(figuresOf(later).countsSince, since);
    }

    void searchesThatEndEarly()
    {
        // the user stops it
        Setup s(abc());
        s.search(1);
        s.index[QStringLiteral("a")]->rows(1, {"one"});
        s.index[QStringLiteral("b")]->done(1, 0);
        s.plugin.cancelSearch(1);
        QCOMPARE(webOf(s.step(QStringLiteral("a"))).state, St::Stopped);
        QCOMPARE(s.step(QStringLiteral("a")).results, 1);
        QCOMPARE(webOf(s.step(QStringLiteral("b"))).state, St::Nothing);
        QVERIFY(s.step(QStringLiteral("b")).answered > 0);
        QVERIFY(s.plugin.networkMap().runs.first().ended > 0);

        // an index is switched off while the search waits for it
        s.search(2);
        s.plugin.disconnectServer(QStringLiteral("c"));
        QCOMPARE(webOf(s.step(QStringLiteral("c"))).state, St::Stopped);
        QCOMPARE(webOf(s.step(QStringLiteral("a"))).state, St::Waiting);

        // the time of the search is over (3 seconds is the shortest)
        s.settings.setValue(wkeys::TimeoutSec, 1);
        s.search(3);
        QSignalSpy done(&s.plugin, &NetworkPlugin::searchDone);
        QVERIFY(done.wait(6000));
        QCOMPARE(webOf(s.step(QStringLiteral("a"))).state, St::OutOfTime);

        // the network is switched off
        s.search(4);
        s.plugin.stop();
        QCOMPARE(webOf(s.step(QStringLiteral("a"))).state, St::Stopped);
        QCOMPARE(s.plugin.networkMap().runs.size(), 4);
    }

    void whichSearchesAreKept()
    {
        Setup s({QStringLiteral("a")});
        s.search(1, MediaType::Any, true);        // a download looks for sources: not the user's search
        QVERIFY(s.plugin.networkMap().runs.isEmpty());
        for (quint32 i = 2; i < 9; ++i) {
            s.search(i);
            s.index[QStringLiteral("a")]->done(i, 0);
        }
        QCOMPARE(s.plugin.networkMap().runs.size(), kMapUserRuns);
        QCOMPARE(s.plugin.networkMap().runs.first().id, QStringLiteral("8"));
        // no index is left to ask: the search is there all the same and says why
        s.plugin.disconnectServer(QStringLiteral("a"));
        s.search(20);
        QCOMPARE(s.plugin.networkMap().runs.first().asked, 0);
        QVERIFY(s.plugin.networkMap().runs.first().ended > 0);
        QCOMPARE(webOf(s.step(QStringLiteral("a"))).notAsked, wm::NotAsked::SwitchedOff);
        // the user clears the history, also while a search runs
        s.plugin.connectServer(QStringLiteral("a"));
        s.search(21);
        s.plugin.forgetMapRuns();
        QVERIFY(s.plugin.networkMap().runs.isEmpty());
        s.index[QStringLiteral("a")]->rows(21, {"one"});
        s.index[QStringLiteral("a")]->done(21, 1);
        QVERIFY(s.plugin.networkMap().runs.isEmpty());
    }

    // [maps-3] which failure a step shows: the one the index noted after the request left, in its own typed words and of
    // its kind, also when the search is told other words; one before any request with the words it was told. Words from
    // outside are bounded as every text of a map
    void theFailureOfAStep()
    {
        Setup s(abc());
        FakeIndex *a = s.index[QStringLiteral("a")], *b = s.index[QStringLiteral("b")], *c = s.index[QStringLiteral("c")];
        c->noRequest = true;
        s.search(1);
        a->failsWith(1, MX_TT("refused by the site's bot protection"), FailKind::Protected, QStringLiteral("parser: unexpected '<' at 1"));
        QCOMPARE(webOf(s.step(QStringLiteral("a"))).state, St::Failed);
        QCOMPARE(webOf(s.step(QStringLiteral("a"))).fail, wm::Fail::Protected);
        QCOMPARE(webOf(s.step(QStringLiteral("a"))).why.text.english(), QStringLiteral("refused by the site's bot protection"));
        c->failsBetweenSearches();                   // a failure it noted before: not this search's, no request left
        c->endsBeforeTheRequest(1, QStringLiteral("invalid URL"));
        const MapStep sc = s.step(QStringLiteral("c"));
        QCOMPARE(webOf(sc).state, St::Failed);
        QCOMPARE(sc.asked, 0);
        QCOMPARE(webOf(sc).fail, wm::Fail::Broken);
        QCOMPARE(webOf(sc).why.text.english(), QStringLiteral("invalid URL"));
        QCOMPARE(s.plugin.networkMap().runs.first().asked, 2);   // c: no request left
        const QString longWords = QStringLiteral("Bad\nGateway ") + QString(300, QLatin1Char('x'));
        b->failsWith(1, TypedText::outside(longWords), FailKind::Broken, longWords);
        for (const QString &words : {webOf(s.step(QStringLiteral("b"))).why.text.english(), webOf(s.node(QStringLiteral("b"))).why.text.english()}) {
            QCOMPARE(words.size(), kMapTextMax);
            QVERIFY2(!words.contains(QLatin1Char('\n')), qPrintable(words));
        }
        // typed words of the program keep their pieces: they are shown in the user's language
        QVERIFY(webOf(s.node(QStringLiteral("a"))).why.text.node());
    }

    void readingSendsNothing()
    {
        Counter http;
        const QString base = QStringLiteral("http://127.0.0.1:%1").arg(http.server.serverPort());
        Setup s({QStringLiteral("a")}, "[" + definition(QStringLiteral("x"), base) + "," + definition(QStringLiteral("y"), base) + "]");
        s.index[QStringLiteral("a")]->failsBetweenSearches();
        const QStringList files = QDir(s.dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
        QVERIFY(s.plugin.hasMap());
        s.plugin.setMapWatched(true);
        const NetworkMap first = s.plugin.networkMap();
        QCOMPARE(first.nodes.size(), 3);
        for (int i = 0; i < 200; ++i) {
            // nothing happened: the same map, so the page has nothing to draw (the error text is compared too)
            QVERIFY(s.plugin.networkMap() == first);
            s.plugin.mapCounters();
        }
        QTest::qWait(300);
        QCOMPARE(http.connections, 0);
        QVERIFY(http.paths.isEmpty());
        QCOMPARE(s.index[QStringLiteral("a")]->searches + s.index[QStringLiteral("a")]->probes, 0);
        QCOMPARE(QDir(s.dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), files);
        // the counter works: a search does connect, and the real provider says when its request left
        QSignalSpy done(&s.plugin, &NetworkPlugin::searchDone);
        s.search(1);
        QVERIFY(done.wait(5000));
        // (not the number of connections: a loaded machine may open one more for the same two requests, seen 3 of 3 times
        // pinned to one busy CPU)
        QCOMPARE(http.askedIndexes(), (QStringList{QStringLiteral("/x"), QStringLiteral("/y")}));
        QVERIFY(http.connections >= 2);
        QCOMPARE(webOf(s.step(QStringLiteral("x"))).state, St::Nothing);
        QVERIFY(s.step(QStringLiteral("x")).asked >= s.step(QStringLiteral("x")).heardOf);
        QVERIFY(s.step(QStringLiteral("x")).asked > 0);
    }

    void switchOnSwitchOffTryNow()
    {
        Setup s(abc());
        FakeIndex *a = s.index[QStringLiteral("a")];
        s.index[QStringLiteral("b")]->done(0, 1);  // not every index fails: the connection works
        a->failsBetweenSearches();
        a->failsBetweenSearches();
        // Try Now: this one index is asked, once, and what is known of it stays until it answers
        s.plugin.connectServer(QStringLiteral("a"));
        QCOMPARE(a->probes, 1);
        QCOMPARE(s.index[QStringLiteral("b")]->probes + s.index[QStringLiteral("c")]->probes, 0);
        QCOMPARE(webOf(s.node(QStringLiteral("a"))).state, wm::State::Fails);
        QCOMPARE(int(webOf(s.node(QStringLiteral("a"))).failed.back()), 2);
        s.search(1);
        QCOMPARE(a->searches, 0);                  // so no search waits for it
        // Switch Off: no search asks it, also after a restart
        s.plugin.disconnectServer(QStringLiteral("a"));
        QCOMPARE(webOf(s.node(QStringLiteral("a"))).state, wm::State::Off);
        QCOMPARE(s.settings.value(wkeys::ProviderEnabled).toMap().value(QStringLiteral("a")).toBool(), false);
        // Switch On: a new start for it, but the day it had stays
        s.plugin.connectServer(QStringLiteral("a"));
        QCOMPARE(webOf(s.node(QStringLiteral("a"))).state, wm::State::NotChecked);
        QCOMPARE(a->probes, 2);
        QCOMPARE(int(webOf(s.node(QStringLiteral("a"))).failed.back()), 2);
        QCOMPARE(s.settings.value(wkeys::ProviderEnabled).toMap().value(QStringLiteral("a")).toBool(), true);
        s.search(2);
        QCOMPARE(a->searches, 1);
    }

    // the page offers Remove where ServerEntry::isStatic is set: only where the index is gone afterwards
    void removeIsOfferedWhereItRemoves()
    {
        Setup s({}, "[" + definition(QStringLiteral("built")) + "]");
        QString error;
        QVERIFY2(s.plugin.installProviderFile(definition(QStringLiteral("mine")), QStringLiteral("mine.json"), &error), qPrintable(error));
        QVERIFY2(s.plugin.installProviderFile("[" + definition(QStringLiteral("two1")) + "," + definition(QStringLiteral("two2")) + "]",
                                              QStringLiteral("two.json"), &error), qPrintable(error));
        // [maps-618] a change of a built-in: by hand (an install refuses it)
        QFile changed(s.plugin.providersDir() + QStringLiteral("/built.json"));
        QVERIFY(changed.open(QIODevice::WriteOnly) && changed.write("{\"id\":\"built\",\"name\":\"Renamed\"}") > 0);
        changed.close();
        s.plugin.reloadProviders();
        QStringList offered;
        for (const ServerEntry &e : s.plugin.servers())
            if (e.isStatic) offered << e.id;
        QCOMPARE(offered, QStringList{QStringLiteral("mine")});
        s.plugin.removeServer(QStringLiteral("mine"));
        QVERIFY(!s.plugin.backend(QStringLiteral("mine")));
        QVERIFY(!QFile::exists(s.plugin.providersDir() + QStringLiteral("/mine.json")));
        // [maps-3] the others are not removed and stay as they are, their files too (tests/web/tst_web_actions.cpp)
        for (const char *id : {"built", "two1"}) {
            s.plugin.removeServer(QLatin1String(id));
            QVERIFY(s.plugin.backend(QLatin1String(id)));
            QVERIFY(s.plugin.backend(QLatin1String(id))->isEnabled());
        }
        QVERIFY(QFile::exists(s.plugin.providersDir() + QStringLiteral("/two.json")));
        QVERIFY(s.plugin.backend(QStringLiteral("two2"))->isEnabled());
    }

    // [maps-review] "without a hash": the tip of a bar says such results "cannot be compared and count as only here"
    // (view_web.cpp). The merger compares them by their link (HitMerger::keyFor(): "url:"), so one link from two indexes
    // is "also from other indexes" and counted in noHash all the same: the words and the numbers disagree.
    // [maps-618] The count stays (the view's words change): the three numbers add up one way, stated in mx/maps/web_map.h:
    // results = onlyHere + also from other indexes; noHash counts among all results, in either part (a subset of all)
    void reviewWithoutAHashIsOnlyHere()
    {
        HitMerger merger;
        for (const char *index : {"a", "b"}) {
            TorrentRecord r;
            r.providerId = QLatin1String(index);
            r.name = QStringLiteral("open movie");
            r.httpUrl = QStringLiteral("https://files.example/open-movie.mkv");   // the same link, no hash
            merger.add(r, 1, QString::fromLatin1(index).toUpper(), {});
        }
        {   // only a has this one, without a hash; and a torrent only a has
            TorrentRecord r;
            r.providerId = QStringLiteral("a");
            r.name = QStringLiteral("open movie extras");
            r.httpUrl = QStringLiteral("https://files.example/extras.mkv");
            merger.add(r, 1, QStringLiteral("A"), {});
            r.httpUrl.clear();
            r.name = QStringLiteral("open movie torrent");
            r.btih = QByteArray(20, 'a');
            merger.add(r, 1, QStringLiteral("A"), {});
        }
        QCOMPARE(merger.size(), 3);
        QList<MapStep> steps;
        for (const char *index : {"a", "b"}) {
            MapStep st;
            st.node = QLatin1String(index);
            st.detail = wm::Step{};
            steps << st;
        }
        countResults(merger, steps);
        qInfo("a: results %d, only here %d, without a hash %d", steps.at(0).results, webOf(steps.at(0)).onlyHere, webOf(steps.at(0)).noHash);
        for (const MapStep &st : std::as_const(steps)) {
            const int also = st.results - webOf(st).onlyHere;   // also from other indexes
            QVERIFY(webOf(st).onlyHere >= 0 && also >= 0);
            QCOMPARE(webOf(st).onlyHere + also, st.results);
            QVERIFY(webOf(st).noHash <= st.results);
        }
        // a: the shared link (also elsewhere, no hash), its extras (only here, no hash), its torrent (only here, a hash)
        QCOMPARE(steps.at(0).results, 3);
        QCOMPARE(webOf(steps.at(0)).onlyHere, 2);
        QCOMPARE(webOf(steps.at(0)).noHash, 2);
        // b: the shared link only: also elsewhere, without a hash
        QCOMPARE(steps.at(1).results, 1);
        QCOMPARE(webOf(steps.at(1)).onlyHere, 0);
        QCOMPARE(webOf(steps.at(1)).noHash, 1);
    }

    // [maps-618] one clock: the counting starts on the clock of the day fields (ProfileClock::wallMs()). A wall clock that
    // is three days behind when OctoMX starts: an answer is in the last field of the day, not left out of it
    void theCountingStartsOnTheClockOfTheDay()
    {
        ProfileClock::setWallShiftForTest(-3LL * 24 * 3600 * 1000);
        Setup s({QStringLiteral("a")});
        s.index[QStringLiteral("a")]->done(0, 1);
        const NetworkMap m = s.plugin.networkMap();
        ProfileClock::setWallShiftForTest(0);
        QCOMPARE(int(webOf(m.nodes.at(0)).answered.back()), 1);
        QVERIFY(figuresOf(m).countsSince >= figuresOf(m).dayFrom);
        QVERIFY(figuresOf(m).countsSince < figuresOf(m).dayFrom + wm::kFields * wm::kFieldMs);
    }
};

QTEST_GUILESS_MAIN(TstWebMap)
#include "tst_web_map.moc"
