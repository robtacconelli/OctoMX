// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab eD2k of the Networks page with the demo core: its panes, that picture and list are one selection, the
// columns, hidden addresses, a search that runs, empty maps, wild claims, and 2,000 servers.
// [maps-3] On the common base (tests/ui/map_test_util.h): every map is built here by the small functions below, on a fixed
// clock. The look of every server, bar and square (colour key and shape, read from the marks the painter noted, and the
// pixels under them) against a table written in the test, the legends against the pictures, every column and the header
// word for word, the row colours, the hint under the frame's sentence, the one clock and Pause, the names of the panes,
// and an unchanged map that is not drawn again.
#include <QtCore/QRegularExpression>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>

#include "mx/maps/ed2k_map.h"
#include "mx/settings_keys.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"
#include "map_tab_checks.h"
#include "map_test_util.h"
#include "mock/maps/demo_util.h"
#include "uib_helpers.h"

using namespace mx;
using namespace mx::ui;
using namespace mx::ed2kmap;
using mx::ui::mapdraw::Look;
using mx::ui::mapdraw::Shape;

namespace {
namespace c = keys::colors;

// ------------------------------------------------------------------------------- the maps of this suite
constexpr qint64 kWall = 1'800'000'000'000;                    // the fixed clock; every map was read at this time
const QString kOurs = QStringLiteral("192.0.2.10:4661");       // the server we are logged in to (no row of the list)
const QString kNorth = QStringLiteral("203.0.113.24:4661");    // a server of the demo's list: its row has a server
const QString kGale = QStringLiteral("198.51.100.40:4661"), kMistral = QStringLiteral("198.51.100.41:4661");
const QString kOwl = QStringLiteral("198.51.100.42:4661"), kCampus = QStringLiteral("198.51.100.43:4661");
const QString kBeacon = QStringLiteral("198.51.100.44:4661"), kNameless = QStringLiteral("192.0.2.62:4242");
constexpr qint64 kLoggedInFor = (3 * 3600 + 12 * 60 + 5) * qint64(1000);

QString mapTr(const char *text, int n = -1) { return QCoreApplication::translate("NetworkMaps", text, nullptr, n); }

// [maps-2] the parts of eD2k (mx/maps/ed2k_map.h)
Node &part(MapNode &n) { return n.detail.edit<Node>(); }
Figures &part(NetworkMap &m) { return m.detail.edit<Figures>(); }

MapNode server(const QString &id, const QString &name, ServerState state, int answerMs, qint64 users = -1, qint64 files = -1, qint64 heardAgoMs = -1)
{
    MapNode n;
    n.id = n.address = id;
    n.name = name;
    Node d;
    d.state = state;
    d.statusAnswerMs = answerMs;
    if (heardAgoMs >= 0) d.lastStatusAnswer = kWall - heardAgoMs;
    d.files = files;
    d.users = users;
    n.detail = d;
    return n;
}

MapNode loggedIn(bool low = false, qint64 forMs = kLoggedInFor)
{
    MapNode n = server(kOurs, QStringLiteral("Harbour One"), ServerState::LoggedIn, 48, 512341, 98123456, 9 * 60000);
    Node &d = part(n);
    d.loggedInSince = kWall - forMs;
    d.lowIdUsers = 201877;
    d.softFiles = 5000;
    d.hardFiles = 20000;
    d.version = QStringLiteral("17.15");
    d.obfuscation = d.largeFiles = d.compression = true;
    d.lowId = low;
    return n;
}

MapStep step(const QString &node, StepState state, int sent = 0, int fresh = 0, bool tcp = false, bool more = false)
{
    MapStep s;
    s.node = node;
    s.results = fresh;
    Step d;
    d.state = state;
    d.sent = sent;
    d.overTcp = tcp;
    d.more = more;
    s.detail = d;
    return s;
}

MapRun search(const QList<MapStep> &steps, bool ended = true)
{
    MapRun r;
    r.id = QStringLiteral("1");
    r.subject = QStringLiteral("open movie");
    r.started = kWall - 150000;
    r.ended = ended ? kWall - 118000 : 0;
    r.steps = steps;
    return r;
}

Figures files(int offered, int waiting, int over, int large, int callbacks = 0)
{
    Figures f;
    f.loggedIn = true;
    f.offered = offered;
    f.waiting = waiting;
    f.overLimit = over;
    f.tooLarge = large;
    f.limit = 5000;
    f.perPacket = 200;
    f.packetEveryMs = 60000;
    f.nextPacket = kWall + 38000;
    f.callbacks = callbacks;
    return f;
}

NetworkMap ed2kMap(const QList<MapNode> &nodes, const QList<MapRun> &runs = {}, const Figures &figures = {})
{
    NetworkMap m;
    m.id = mapIdOf(Net::ED2K);
    m.taken = kWall;
    m.nodes = nodes;
    m.runs = runs;
    m.detail = figures;
    return m;
}

// every state of a server and of a step
NetworkMap typical(bool low = false)
{
    using S = ServerState;
    return ed2kMap({loggedIn(low), server(kGale, QStringLiteral("Gale"), S::Connecting, 124, 21400, 3900000),
                    server(kNorth, QStringLiteral("Nordlicht"), S::Answers, 36, 96120, 18400000, 6 * 60000 + 20000),
                    server(kMistral, QStringLiteral("Mistral"), S::Answers, 92, 58300, 9100000, 60000),
                    server(kOwl, QStringLiteral("Night Owl"), S::Answers, 335, 1450, 210000, 13 * 60000),
                    server(kCampus, QStringLiteral("Campus Relay"), S::NoAnswer, -1, 4100, 600000),
                    server(kBeacon, QStringLiteral("Beacon"), S::NoAnswer, -1, 29800, 700000), server(kNameless, QString(), S::NotAsked, -1)},
                   // the steps in another order than the bars show them
                   {search({step(kOurs, StepState::Answered, 201, 200, true, true), step(kCampus, StepState::NotAsked),
                            step(kGale, StepState::Asked), step(kNorth, StepState::Answered, 80, 31), step(kOwl, StepState::Nothing),
                            step(kMistral, StepState::Answered, 51, 0)})},
                   files(12, 5, 2, 1, 4));
}

// the expected look of a server, written here and not taken from the view
Look lookOfServer(ServerState state)
{
    switch (state) {
    case ServerState::LoggedIn:
    case ServerState::Answers: return {c::MapGood, Shape::Full};
    case ServerState::Connecting: return {c::MapWaiting, Shape::Full};
    case ServerState::NoAnswer: return {c::MapBad, Shape::Square};
    case ServerState::NotAsked: break;
    }
    return {c::MapIdle, Shape::Ring};
}
ServerState stateOf(const MapNode &n) { return n.detail.get<Node>() ? n.detail.get<Node>()->state : ServerState::NotAsked; }

} // namespace

class TstMapEd2k : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    NetworkTab *m_tab = nullptr;
    MapCanvas *m_servers = nullptr, *m_files = nullptr, *m_found = nullptr;

    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    static MapPane *paneOf(QWidget *content) { return qobject_cast<MapPane *>(content->parentWidget()); }
    void show(const NetworkMap &m) { m_tab->showMap(m, {}); }
    static QStringList tips(MapCanvas *c)
    {
        QStringList l;
        for (const MapHit &h : c->hits()) l << h.tipText();
        return l;
    }
    // the row of a server in the bars of a search: its whole line (no look), not its bar
    static const MapHit *rowOf(MapCanvas *c, const QString &id)
    {
        for (const MapHit &h : c->hits())
            if (h.id == id && !h.look.isMark()) return &h;
        return nullptr;
    }
    int column(const QString &title) const
    {
        const ServerModel *m = m_tab->model();
        for (int i = 0; i < m->columnCount(); ++i)
            if (m->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString() == title) return i;
        return -1;
    }
    QString cell(const QString &id, const QString &title) const
    {
        const int i = column(title);
        return i < 0 ? QStringLiteral("no column ") + title : m_tab->model()->indexOf(id).siblingAtColumn(i).data().toString();
    }
    static int countOf(MapCanvas *c, const Look &look)
    {
        int n = 0;
        for (const MapHit &h : maptest::marks(c)) n += h.look == look;
        return n;
    }

    void open()
    {
        m_app.start(m_dir.path());
        m_app.mw->resize(SS(800, 600));                                 // (above 100 % the window opens within the screen)
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("ed2k")));
        m_tab = page()->tab(Net::ED2K);
        QTRY_VERIFY(m_tab->panes());
        m_servers = m_tab->findChild<MapCanvas *>(QStringLiteral("mapServers_ed2k"));
        m_files = m_tab->findChild<MapCanvas *>(QStringLiteral("mapFiles_ed2k"));
        m_found = m_tab->findChild<MapCanvas *>(QStringLiteral("mapFound_ed2k"));
        QVERIFY(m_servers && m_files && m_found);
        QTRY_VERIFY(m_servers->width() > S(200) && m_found->height() > S(60));
    }

private slots:
    void initTestCase() { open(); }
    void init() { show(typical()); }

    void everyServerIsInThePicture()
    {
        const NetworkMap m = typical();
        QCOMPARE(maptest::nodes(m_servers).size(), m.nodes.size());
        const QRectF all(QPointF(0, 0), QSizeF(m_servers->contentsRect().size()));
        for (const MapHit &h : maptest::marks(m_servers)) QVERIFY(maptest::inside(all, h));
        for (const MapNode &n : m.nodes) {
            const MapHit *h = maptest::markOf(m_servers, n.id);
            QVERIFY2(h, qPrintable(n.id));
            QVERIFY2(h->tip.isEmpty() && h->makeTip, qPrintable(n.id));   // made on hover, not at every draw
            QVERIFY2(h->tipText().contains(n.address), qPrintable(h->tipText()));
            QVERIFY(m_tab->model()->indexOf(n.id).isValid());
        }
        // further right = slower; the silent ones right of all that answer; more users = higher
        const auto at = [this](const QString &id) { return maptest::markOf(m_servers, id)->area; };
        QVERIFY(at(kNorth).center().x() < at(kOwl).center().x());
        QVERIFY(at(kOwl).right() < at(kCampus).left());
        QVERIFY(at(kCampus).right() < at(kNameless).left());           // no answer, then not measured
        QVERIFY(at(kOurs).center().y() < at(kNorth).center().y());
    }

    // [maps-3] every server has the look of its state, the server we are logged in to its ring, the legend says the same
    void eachServerHasTheLookOfItsState()
    {
        maptest::setProbeColors(m_app.core->settings());
        for (const bool low : {false, true}) {
            const NetworkMap m = typical(low);
            show(m);
            for (const MapNode &n : m.nodes) {
                const MapHit *h = maptest::markOf(m_servers, n.id);
                QVERIFY2(h, qPrintable(n.id + QLatin1String(" is not drawn")));
                QVERIFY2(h->look == lookOfServer(stateOf(n)), qPrintable(n.id + QLatin1String(": ") + maptest::lookName(h->look)));
            }
            const Look ring = low ? Look{c::MapWaiting, Shape::Ring} : Look{c::MapGood, Shape::Ring};
            const QPointF ours = maptest::markOf(m_servers, kOurs)->area.center();
            int rings = 0;
            for (const MapHit &h : maptest::marks(m_servers)) rings += h.id.isEmpty() && h.look == ring && h.area.contains(ours);
            QCOMPARE(rings, 1);
            QCOMPARE(countOf(m_servers, Look{c::MapGood, Shape::Ring}) + countOf(m_servers, Look{c::MapWaiting, Shape::Ring}), 1);
            const QString lies = maptest::legendLies(m_servers, paneOf(m_servers));
            QVERIFY2(lies.isEmpty(), qPrintable(lies));
            QStringList words;
            for (const LegendEntry &e : paneOf(m_servers)->legend()) words << e.text;
            QCOMPARE(words, (QStringList{QStringLiteral("logged in"), QStringLiteral("answers"), QStringLiteral("waiting"), QStringLiteral("no answer"),
                                         QStringLiteral("not asked yet")}));
            int checked = 0;
            const QString wrong = maptest::pixelsLie(m_servers, &checked);
            QVERIFY2(wrong.isEmpty() && checked >= 4, qPrintable(wrong));
        }
        // nobody is connecting: no "waiting" in the legend
        NetworkMap m = typical();
        m.nodes.removeAt(1);
        show(m);
        const QString lies = maptest::legendLies(m_servers, paneOf(m_servers));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        QCOMPARE(paneOf(m_servers)->legend().size(), 4);
        maptest::clearProbeColors(m_app.core->settings());
    }

    void theColumns()
    {
        maptest::FixedClock wall(kWall);
        QStringList titles;
        for (int i = 0; i < m_tab->model()->columnCount(); ++i) titles << m_tab->model()->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString();
        QCOMPARE(titles, (QStringList{QStringLiteral("Name"), QStringLiteral("Address"), QStringLiteral("State"), QStringLiteral("Ping"), QStringLiteral("Users"),
                                      QStringLiteral("Files"), QStringLiteral("Last Answer"), QStringLiteral("Features")}));
        QCOMPARE(cell(kOurs, QStringLiteral("Name")), QStringLiteral("Harbour One"));
        QCOMPARE(cell(kOurs, QStringLiteral("Address")), kOurs);
        QCOMPARE(cell(kOurs, QStringLiteral("Ping")), QStringLiteral("48 ms"));
        QCOMPARE(cell(kOurs, QStringLiteral("Users")), fmt::number(512341));           // not the users with a LowID
        QCOMPARE(cell(kOurs, QStringLiteral("Files")), fmt::number(98123456));
        QCOMPARE(cell(kOurs, QStringLiteral("State")), QStringLiteral("Logged in for %1, HighID").arg(fmt::etaText(int(kLoggedInFor / 1000))));
        QCOMPARE(cell(kOurs, QStringLiteral("Last Answer")), maptest::agoWords(9 * 60));
        QCOMPARE(cell(kOurs, QStringLiteral("Features")), QStringLiteral("obfuscation, over 4 GB, compression"));
        QCOMPARE(cell(kNorth, QStringLiteral("Last Answer")), maptest::agoWords(6 * 60 + 20));
        QCOMPARE(cell(kNorth, QStringLiteral("State")), QStringLiteral("Answers"));
        QCOMPARE(cell(kGale, QStringLiteral("State")), QStringLiteral("Connecting..."));
        QCOMPARE(cell(kCampus, QStringLiteral("State")), QStringLiteral("No answer"));
        QCOMPARE(cell(kCampus, QStringLiteral("Ping")), QString());
        QCOMPARE(cell(kCampus, QStringLiteral("Last Answer")), QString());
        QCOMPARE(cell(kNameless, QStringLiteral("Name")), kNameless);                    // no name: its address
        QCOMPARE(cell(kNameless, QStringLiteral("State")), QStringLiteral("Not asked yet"));
        QCOMPARE(cell(kNameless, QStringLiteral("Users")), QString());
        // logged in under a minute, and with a LowID
        NetworkMap m = typical(true);
        part(m.nodes[0]).loggedInSince = kWall - 59000;
        show(m);
        QCOMPARE(cell(kOurs, QStringLiteral("State")), QStringLiteral("Logged in, LowID"));
        part(m.nodes[0]).loggedInSince = kWall - 61000;
        show(m);
        QCOMPARE(cell(kOurs, QStringLiteral("State")), QStringLiteral("Logged in for %1, LowID").arg(fmt::etaText(61)));
    }

    // [maps-3] a row that has a server keeps the list's state colours while logged in or connecting; a server only of the
    // map has the colour of its state, and [maps-618] B2 so has a server of the list that is not logged in: one that
    // answers is never in the red of a server that is down
    void theRowColours()
    {
        maptest::setProbeColors(m_app.core->settings());
        const QList<RowColumn> cols = m_tab->view()->columns();
        const ServerModel *model = m_tab->model();
        int servers = 0, alone = 0;
        const auto up = [](const NetRow &r) { return r.server.state == ConnState::Connected || r.server.state == ConnState::Connecting; };
        for (const NetRow &r : model->rows()) {
            for (const RowColumn &col : cols) {
                QVERIFY(col.color);
                const QColor own = col.color(r);
                if (!r.hasNode || (r.hasServer && up(r))) QVERIFY2(!own.isValid(), qPrintable(r.id));
                else QCOMPARE(own.name(), lookOfServer(stateOf(r.node)).color().name());
            }
            if (r.hasNode) (r.hasServer ? servers : alone) += 1;
        }
        QVERIFY(servers >= 1 && alone >= 5);
        // the demo core: servers of the list that answer without a login are in the colour of "answers" (the map's legend)
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::ED2K)), {});
        const QString good = maptest::probeColors().value(QString(c::MapGood)), red = color(c::ServerDisconnected).name();
        int answering = 0;
        for (const NetRow &r : model->rows()) {
            if (!r.hasServer || !r.hasNode || up(r) || stateOf(r.node) != ServerState::Answers) continue;
            ++answering;
            const QColor shown = model->indexOf(r.id).data(Qt::ForegroundRole).value<QColor>();
            QCOMPARE(shown.name(), good);
            QVERIFY(shown.name() != red);
        }
        QVERIFY2(answering >= 3, qPrintable(QString::number(answering)));
        show(typical());
        const QModelIndex gale = model->indexOf(kGale);
        QCOMPARE(gale.data(Qt::ForegroundRole).value<QColor>().name(), QStringLiteral("#eedd11"));   // the probe of mapWaiting
        QCOMPARE(model->indexOf(kCampus).data(Qt::ForegroundRole).value<QColor>().name(), QStringLiteral("#ee1133"));
        maptest::clearProbeColors(m_app.core->settings());
    }

    // the words after the state of eD2k, word for word
    void theHeader()
    {
        NetworkView *v = m_tab->view();
        // the server we are logged in to answers too: 4 of 8. (The catalogue has the English words in the view's old
        // context: until they are carried over to NetworkMaps the plural shows as written)
        const auto answer = [](int n, int all) { return mapTr("%1 of %n server(s) answer", all).arg(fmt::number(n)); };
        QCOMPARE(v->headerWords(typical()), answer(4, 8));
        QCOMPARE(v->headerWords(typical(true)), QStringLiteral("others cannot reach you directly, ") + answer(4, 8));
        NetworkMap one = ed2kMap({loggedIn(), server(kCampus, QStringLiteral("Campus Relay"), ServerState::NoAnswer, -1)});
        one.nodesLeftOut = 3;
        QCOMPARE(v->headerWords(one), answer(1, 5) + QStringLiteral(", ") + mapTr("%1 of %n shown", 5).arg(fmt::number(2)));
        QCOMPARE(v->headerWords(ed2kMap({})), QString());
    }

    void pictureAndListAreOne()
    {
        const QRectF north = maptest::markOf(m_servers, kNorth)->area;
        QTest::mouseClick(m_servers, Qt::LeftButton, {}, (north.center() + m_servers->contentsRect().topLeft()).toPoint());
        QCOMPARE(m_tab->model()->rowAt(m_tab->list()->selectedSourceRows().value(0)).id, kNorth);
        QCOMPARE(m_servers->selected(), kNorth);
        QCOMPARE(m_found->selected(), kNorth);
        m_tab->selectNode(kOurs);
        QCOMPARE(m_servers->selected(), kOurs);
        // a double click on a dot changes nothing: it would cost the login
        QSignalSpy changed(m_app.core->network(), &NetworkService::serversChanged);
        QTest::mouseDClick(m_servers, Qt::LeftButton, {}, (north.center() + m_servers->contentsRect().topLeft()).toPoint());
        QCOMPARE(changed.count(), 0);
        m_tab->selectNode(QString());
        QVERIFY(m_servers->selected().isEmpty());
    }

    // [maps-3] the bars of the last search: ours first (TCP), then by what each brought; the legend says the same
    void whatWasFound()
    {
        maptest::setProbeColors(m_app.core->settings());
        QCOMPARE(paneOf(m_found)->caption(), QStringLiteral("Found for \"open movie\""));
        QStringList order;
        for (const MapHit &h : m_found->hits())
            if (!h.look.isMark()) order << h.id;
        QCOMPARE(order, (QStringList{kOurs, kNorth, kMistral, kOwl, kGale, kCampus}));
        // a bar for who brought something new, in the colour of how it was asked
        QCOMPARE(maptest::nodes(m_found).size(), 2);
        QVERIFY(maptest::markOf(m_found, kOurs)->look == (Look{c::MapGood, Shape::Square}));
        QVERIFY(maptest::markOf(m_found, kNorth)->look == (Look{c::MapKnown, Shape::Square}));
        QVERIFY(maptest::markOf(m_found, kNorth)->area.width() < maptest::markOf(m_found, kOurs)->area.width());
        const QString lies = maptest::legendLies(m_found, paneOf(m_found));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        int checked = 0;
        const QString wrong = maptest::pixelsLie(m_found, &checked);
        QVERIFY2(wrong.isEmpty() && checked == 2, qPrintable(wrong));
        maptest::clearProbeColors(m_app.core->settings());
        // what a row says
        // [maps-3] two counts: each its own plural
        const auto sent = [](int n, int fresh) {
            return mapTr("%1, %2").arg(mapTr("It sent %1 result(s)", n).arg(fmt::number(n)), mapTr("%1 of them no server had sent before", fresh).arg(fmt::number(fresh)));
        };
        QCOMPARE(rowOf(m_found, kNorth)->tipText(), QStringLiteral("Nordlicht, asked over UDP\n") + sent(80, 31));
        QCOMPARE(rowOf(m_found, kOurs)->tipText(), QStringLiteral("Harbour One, logged in (TCP)\n") + sent(201, 200) + QStringLiteral("\nIt has more than was asked for"));
        QCOMPARE(rowOf(m_found, kOwl)->tipText(), QStringLiteral("Night Owl, asked over UDP\nIt answered that it has nothing"));
        QCOMPARE(rowOf(m_found, kGale)->tipText(),
                 QStringLiteral("Gale, asked over UDP\nNothing found or no answer: over UDP a server that has nothing may stay silent"));
        QCOMPARE(rowOf(m_found, kCampus)->tipText(), QStringLiteral("Campus Relay, asked over UDP\nNot asked: the search was full or ended before its turn"));
        // a search that runs
        NetworkMap running = typical();
        running.runs.first().ended = 0;
        show(running);
        QCOMPARE(rowOf(m_found, kCampus)->tipText(), QStringLiteral("Campus Relay, asked over UDP\nNot asked yet: one server a second"));
        QCOMPARE(rowOf(m_found, kGale)->tipText(), QStringLiteral("Gale, asked over UDP\nAsked, no answer yet"));
        // more servers than lines: the last line says how many are left out, no row is cut
        NetworkMap many = typical();
        for (int i = 0; i < 80; ++i) {
            const QString id = mx::mock::demo::docAddress(i, 5000 + i);
            many.nodes << server(id, QStringLiteral("Listed %1").arg(i), ServerState::Answers, 50 + i, 100, 1000, 1000);
            many.runs.first().steps << step(id, StepState::Answered, 5, 1);
        }
        show(many);
        const QRectF all(QPointF(0, 0), QSizeF(m_found->contentsRect().size()));
        int rows = 0;
        for (const MapHit &h : m_found->hits()) {
            rows += !h.look.isMark();
            QVERIFY(maptest::inside(all, h));
        }
        QVERIFY2(rows > 0 && rows < many.runs.first().steps.size(), qPrintable(QString::number(rows)));
    }

    // [maps-3] the squares of the user's files, counted, and the words of the tool tip
    void yourFiles()
    {
        maptest::setProbeColors(m_app.core->settings());
        QCOMPARE(countOf(m_files, Look{c::MapGood, Shape::Square}), 12);
        QCOMPARE(countOf(m_files, Look{c::MapWaiting, Shape::Square}), 5);
        QCOMPARE(countOf(m_files, Look{c::MapIdle, Shape::Square}), 3);            // over the server's limit, and too large
        QCOMPARE(maptest::marks(m_files).size(), 20);
        const QString lies = maptest::legendLies(m_files, paneOf(m_files));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        int checked = 0;
        const QString wrong = maptest::pixelsLie(m_files, &checked);
        QVERIFY2(wrong.isEmpty() && checked == 20, qPrintable(wrong));
        maptest::clearProbeColors(m_app.core->settings());
        const QString next = QLocale::system().toString(QDateTime::fromMSecsSinceEpoch(kWall + 38000).time(), QLocale::ShortFormat);
        const QStringList want{QStringLiteral("12 offered"), mapTr("%1 waiting (all offered in about %n minute(s))", 1).arg(QStringLiteral("5")),
                               mapTr("%1, %2").arg(mapTr("One packet a minute with at most %1 file(s)", 200).arg(QStringLiteral("200")), mapTr("the next at %1").arg(next)),
                               mapTr("%1 over the server's limit of %2 file(s)", 5000).arg(QStringLiteral("2"), fmt::number(5000)),
                               QStringLiteral("1 too large for this server"),
                               mapTr("Asked by the server to connect to somebody: %1 time(s) in this session", 4).arg(QStringLiteral("4"))};
        QCOMPARE(maptest::nodes(m_files).size(), 0);
        QCOMPARE(m_files->hits().last().tipText(), want.join(QLatin1Char('\n')));
        // 250 waiting, 200 a packet: two packets, two minutes
        NetworkMap m = typical();
        part(m).waiting = 250;
        show(m);
        QVERIFY2(m_files->hits().last().tipText().contains(mapTr("%1 waiting (all offered in about %n minute(s))", 2).arg(fmt::number(250))),
                 qPrintable(m_files->hits().last().tipText()));
        // [maps-3] C11: no time of the next packet known (0): the line says no time
        part(m).nextPacket = 0;
        show(m);
        QVERIFY2(m_files->hits().last().tipText().split(QLatin1Char('\n')).contains(mapTr("One packet a minute with at most %1 file(s)", 200).arg(QStringLiteral("200"))),
                 qPrintable(m_files->hits().last().tipText()));
        QVERIFY(!m_files->hits().last().tipText().contains(QLatin1String("the next at")));
        // thousands of files, and sizes down to nothing: no endless loop, no crash, nothing outside
        for (const int n : {1, 3000, 2000000000}) {
            part(m).offered = n;
            part(m).waiting = n;
            show(m);
            const QRectF all(QPointF(0, 0), QSizeF(m_files->contentsRect().size()));
            QVERIFY(!maptest::marks(m_files).isEmpty());
            for (const MapHit &h : maptest::marks(m_files)) QVERIFY(maptest::inside(all, h));
        }
    }

    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(m_tab, mapIdOf(Net::ED2K), m_app.core->network());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the tick stops while the tab is paused and runs again after Go On (maptest::tickLies)
    void tickInOneForm()
    {
        const QString lies = maptest::tickLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] every column of numbers sorts as numbers (maptest::numericSortLies)
    void numbersSortAsNumbers()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::ED2K)), m_app.core->network()->mapHistory(mapIdOf(Net::ED2K)));   // the demo core's data
        const QString lies = maptest::numericSortLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::ED2K)), m_app.core->network()->mapHistory(mapIdOf(Net::ED2K)));   // the demo core's data
        const QString lies = maptest::labelsCutLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::ED2K)), m_app.core->network()->mapHistory(mapIdOf(Net::ED2K)));   // the demo core's data
        const QString lies = maptest::numbersFitLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::ED2K)), m_app.core->network()->mapHistory(mapIdOf(Net::ED2K)));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), m_tab, {QStringLiteral("Logged in for"), QStringLiteral("Answers"), QStringLiteral("No answer"), QStringLiteral("Not asked yet"), QStringLiteral("logged in")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::ED2K)), m_app.core->network()->mapHistory(mapIdOf(Net::ED2K)));   // the demo core's data
        const QString lies = maptest::longNumbersLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::ED2K)), m_app.core->network()->mapHistory(mapIdOf(Net::ED2K)));   // the demo core's data
        const QString lies = maptest::textsCutLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-2 the Forget of the search history takes the words of the searches off the tab, paused or not, on
    // the screen or not (maptest::forgetLies, on the runs of the demo core)
    void forgetInOneForm()
    {
        QStringList words;
        const NetworkMap demoMap = m_app.core->network()->networkMap(mapIdOf(Net::ED2K));
        for (const MapRun &r : demoMap.runs)
            if (r.subject.size() >= 4) words << r.subject;
        QVERIFY(!words.isEmpty());
        const QString lies = maptest::forgetLies(page(), m_tab, m_app.core, words);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-3] Hide Addresses in all four places, on the demo map of the core (maptest::hiddenLies)
    void hiddenInAllFourPlaces()
    {
        NetworkService *s = m_app.core->network();
        const NetworkMap m = s->networkMap(mapIdOf(Net::ED2K));
        m_tab->showMap(m, s->mapHistory(mapIdOf(Net::ED2K)));
        const QString lies = maptest::hiddenLies(page(), m_tab, maptest::addressesOf(m));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    void hiddenAddresses()
    {
        NetworkMap m = typical();
        m.nodes << server(QStringLiteral("198.51.100.7:4661"), QStringLiteral("Relay 198.51.100.7"), ServerState::Answers, 70, 10, 10, 1000);
        m.runs.first().steps << step(QStringLiteral("198.51.100.7:4661"), StepState::Answered, 3, 3);
        page()->setAddressesHidden(true);
        show(m);                                                        // (the tab read the core's map again)
        QVERIFY(maptest::markOf(m_servers, QStringLiteral("198.51.100.7:4661")));
        static const QRegularExpression address(QStringLiteral("\\d+\\.\\d+\\.\\d+\\.\\d+"));
        for (MapCanvas *c : {m_servers, m_found, m_files})
            for (const QString &t : tips(c)) QVERIFY2(!t.contains(address), qPrintable(c->objectName() + QLatin1String(": ") + t));
        const ServerModel *l = m_tab->model();
        for (int r = 0; r < l->rowCount(); ++r)
            for (int col = 0; col < l->columnCount(); ++col)
                QVERIFY2(!l->index(r, col).data().toString().contains(address), qPrintable(l->index(r, col).data().toString()));
        QVERIFY(!m_tab->stateText().contains(address));
        page()->setAddressesHidden(false);
        show(m);                                                        // (the tab read the core's map again)
        QVERIFY(tips(m_servers).join(QLatin1Char(' ')).contains(kNorth));
        QCOMPARE(cell(QStringLiteral("198.51.100.7:4661"), QStringLiteral("Name")), QStringLiteral("Relay 198.51.100.7"));
    }

    // [maps-3] the view's hints, set from the data alone; the frame's sentence covers them and takes nothing away
    void theHintUnderTheFrame()
    {
        NetworkView *v = m_tab->view();
        show(ed2kMap({}));
        QCOMPARE(m_servers->hint(), QStringLiteral("The list of servers is empty."));
        QCOMPARE(m_files->hint(), QStringLiteral("Not logged in to a server: your files are offered after the login."));
        QCOMPARE(m_found->hint(), QStringLiteral("Search for something: the map shows who answers."));
        v->showFrame(QStringLiteral("eD2k is switched off."));
        for (MapCanvas *c : {m_servers, m_files, m_found}) QCOMPARE(c->message(), QStringLiteral("eD2k is switched off."));
        QCOMPARE(m_servers->hint(), QStringLiteral("The list of servers is empty."));    // still there, under the frame's sentence
        m_servers->hits();
        const int draws = m_servers->draws();
        v->showFrame(QStringLiteral("eD2k is switched off."));
        m_servers->hits();
        QCOMPARE(m_servers->draws(), draws);
        v->showFrame(QString());
        QCOMPARE(m_servers->message(), QStringLiteral("The list of servers is empty."));
        // logged in, nothing to offer; a search that has asked nobody yet, and one that ended so
        NetworkMap m = typical();
        m.detail = files(0, 0, 0, 0);
        m.runs.first().steps.clear();
        m.runs.first().ended = 0;
        show(m);
        QCOMPARE(m_servers->message(), QString());
        QCOMPARE(m_files->hint(), QStringLiteral("You share no files that eD2k could offer."));
        QCOMPARE(m_found->hint(), QStringLiteral("Waiting for a server..."));
        m.runs.first().ended = kWall;
        show(m);
        QCOMPARE(m_found->hint(), QStringLiteral("No server was asked."));
        show(typical());
        for (MapCanvas *c : {m_servers, m_files, m_found}) QVERIFY2(c->message().isEmpty() && !c->hits().isEmpty(), qPrintable(c->objectName()));
        // a map that comes while the frame says the network is off: its hints are set all the same, under the sentence
        m_app.core->network()->setEnabled(Net::ED2K, false);
        show(ed2kMap({}));
        QCOMPARE(m_servers->message(), QStringLiteral("eD2k is switched off."));
        QCOMPARE(m_servers->hint(), QStringLiteral("The list of servers is empty."));
        QCOMPARE(m_found->hint(), QStringLiteral("Search for something: the map shows who answers."));
        m_app.core->network()->setEnabled(Net::ED2K, true);
        show(typical());
        QVERIFY(m_servers->message().isEmpty());
    }

    // [maps-3] M5: the same map again draws nothing; a changed one draws; redraw() (Hide Addresses) draws again
    void anUnchangedMapIsNotDrawnAgain()
    {
        NetworkMap m = typical();
        show(m);
        for (MapCanvas *c : {m_servers, m_files, m_found}) c->hits();
        const int servers = m_servers->draws(), files = m_files->draws(), found = m_found->draws();
        m.taken += 1000;                                                // a newer read of the same map
        show(m);
        for (MapCanvas *c : {m_servers, m_files, m_found}) c->hits();
        QCOMPARE(m_servers->draws(), servers);
        QCOMPARE(m_files->draws(), files);
        QCOMPARE(m_found->draws(), found);
        QCOMPARE(m_tab->view()->map().taken, m.taken);
        part(m.nodes[2]).statusAnswerMs += 1;
        show(m);
        m_servers->hits();
        QCOMPARE(m_servers->draws(), servers + 1);
        m_tab->redraw();
        m_servers->hits();
        QCOMPARE(m_servers->draws(), servers + 2);
    }

    // [maps-3] the one clock: the ages of the list and of the picture on the wall clock, and at the moment Pause was
    // pressed while the tab is paused; Pause draws every picture once more, a map that comes then draws nothing
    void pauseFreezesTheClock()
    {
        maptest::FixedClock wall(kWall);
        show(typical());
        auto *pause = m_tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_ed2k"));
        QVERIFY(pause && pause->isVisible());
        const auto ago = [](int s) { return maptest::agoWords(s); };
        const auto loggedInFor = [](int s) { return QStringLiteral("Logged in for %1, HighID").arg(fmt::etaText(s)); };
        QCOMPARE(cell(kNorth, QStringLiteral("Last Answer")), ago(6 * 60 + 20));
        wall.set(kWall + 30000);
        for (MapCanvas *c : {m_servers, m_files, m_found}) c->hits();
        const int servers = m_servers->draws(), files = m_files->draws(), found = m_found->draws();
        pause->click();                                                 // the moment of Pause, not the time of the map
        QVERIFY(m_tab->isPaused());
        QCOMPARE(m_tab->view()->now(), kWall + 30000);
        for (MapCanvas *c : {m_servers, m_files, m_found}) c->hits();
        QCOMPARE(m_servers->draws(), servers + 1);
        QCOMPARE(m_files->draws(), files + 1);
        QCOMPARE(m_found->draws(), found + 1);
        wall.set(kWall + 90000);
        QCOMPARE(cell(kNorth, QStringLiteral("Last Answer")), ago(6 * 60 + 50));   // a minute later: still the moment of Pause
        QCOMPARE(cell(kOurs, QStringLiteral("State")), loggedInFor(int(kLoggedInFor / 1000) + 30));
        QVERIFY(maptest::markOf(m_servers, kNorth)->tipText().contains(QStringLiteral("measured ") + ago(6 * 60 + 50)));
        emit m_app.core->network()->networkMapChanged(mapIdOf(Net::ED2K));
        for (MapCanvas *c : {m_servers, m_files, m_found}) c->hits();
        QCOMPARE(m_servers->draws(), servers + 1);
        QCOMPARE(m_files->draws(), files + 1);
        QCOMPARE(m_found->draws(), found + 1);
        pause->click();
        QVERIFY(!m_tab->isPaused());
        show(typical());                                                // (the tab read the core's map again)
        QCOMPARE(cell(kNorth, QStringLiteral("Last Answer")), ago(7 * 60 + 50));
        QCOMPARE(cell(kOurs, QStringLiteral("State")), loggedInFor(int(kLoggedInFor / 1000) + 90));
    }

    // [maps-3] the panes are named by the one scheme and the splitters keep their sizes as saveState()
    void namesAndSplitters()
    {
        auto *across = m_tab->findChild<QSplitter *>(QStringLiteral("mapPanes_ed2k"));
        auto *right = m_tab->findChild<QSplitter *>(QStringLiteral("mapPanesRight_ed2k"));
        QVERIFY(across && right);
        QVERIFY(across->isVisible() && right->isVisible());
        QCOMPARE(right->orientation(), Qt::Vertical);
        QCOMPARE(paneOf(m_files)->parentWidget(), right);
        QCOMPARE(paneOf(m_found)->parentWidget(), right);
        QCOMPARE(paneOf(m_servers)->parentWidget(), across);
        QVERIFY(paneOf(m_servers)->width() > paneOf(m_found)->width());   // the design: 620 to 380
        for (QSplitter *s : {across, right}) {
            const QString key = keys::ui::splitterKey(s->objectName());
            const QList<int> sizes = s->sizes();
            s->setSizes({sizes.at(0) + sizes.at(1) - S(100), S(100)});
            emit s->splitterMoved(S(100), 1);
            QCOMPARE(m_app.core->settings()->value(key).toByteArray(), s->saveState());
            s->setSizes(sizes);
            m_app.core->settings()->resetToDefaults(key);
            QVERIFY(m_app.core->settings()->value(key).toByteArray().isEmpty());
        }
    }

    void wildClaims()
    {
        NetworkMap m = typical();
        for (const auto &v : {std::pair<qint64, int>{Q_INT64_C(4294967295), 3600000}, {1, 0}, {0, 1}}) {
            part(m.nodes[2]).files = v.first;
            part(m.nodes[2]).users = v.first;
            part(m.nodes[2]).statusAnswerMs = v.second;
            show(m);
            const QRectF a = maptest::markOf(m_servers, kNorth)->area;
            QVERIFY(QRectF(QPointF(0, 0), QSizeF(m_servers->contentsRect().size())).contains(a));
            QVERIFY(a.width() <= S(46));
        }
    }

    // 2,000 servers: every one drawn, inside, no tool tip made; the time is printed, the ceiling only catches a hang
    void manyServers()
    {
        NetworkMap m = typical();
        for (int i = int(m.nodes.size()); i < kMapMaxNodes; ++i) {
            MapNode n = server(mx::mock::demo::docAddress(i, 4000 + i), QStringLiteral("server %1").arg(i),
                               i % 9 ? ServerState::Answers : i % 2 ? ServerState::NoAnswer : ServerState::NotAsked, i % 9 ? 20 + i % 700 : -1, qint64(i) * 31, qint64(i) * 977, 1000);
            m.nodes << n;
        }
        show(m);
        QElapsedTimer t;
        t.start();
        const QList<MapHit> nodes = maptest::nodes(m_servers);
        const qint64 ms = t.elapsed();
        QCOMPARE(nodes.size(), kMapMaxNodes);
        const QRectF all(QPointF(0, 0), QSizeF(m_servers->contentsRect().size()));
        for (const MapHit &h : nodes) QVERIFY(maptest::inside(all, h) && h.tip.isEmpty());
        qInfo("2000 servers drawn in %lld ms", ms);
        QVERIFY2(ms < 5000, qPrintable(QString::number(ms)));
    }

    // [kadfit-618] the low windows (maptest::lowWindowLies) at 100, 150 and 200 % (a new window for each scale: it is
    // chosen at the start); the last test of the suite
    void lowWindows_data()
    {
        QTest::addColumn<double>("scale");
        for (const double f : {1.0, 1.5, 2.0}) QTest::addRow("%d %%", int(f * 100)) << f;
    }
    void lowWindows()
    {
        QFETCH(double, scale);
        if (const QString why = maptest::scaleNotUsedHere(scale); !why.isEmpty()) QSKIP(qPrintable(why));
        if (scale != 1.0) {                                             // (the suite runs at 100 % until here)
            m_app.stop();
            setUiScale(scale);
            installClassicLook(qApp);
            open();
            if (QTest::currentTestFailed()) return;
        }
        show(typical());
        const QString low = maptest::lowWindowLies(m_app.mw, m_tab);
        QVERIFY2(low.isEmpty(), qPrintable(low));
    }

    void cleanupTestCase() { m_app.stop(); }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstMapEd2k t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_ed2k.moc"
