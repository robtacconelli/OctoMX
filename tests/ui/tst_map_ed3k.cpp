// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the tab "Ed3k" (docs/designs/network-maps/ed3k.md) with the demo core: what is drawn, the list,
// clicks, the words, hidden addresses, every scale and theme, a very large map.
// [maps-3] On the common base (tests/ui/map_test_util.h): every map is built here by the small functions below, on a fixed
// clock. The look of every connection, contact and bar (colour key and shape, read from the marks the painter noted, and
// the pixels under them) against a table written in the test, the legends against the pictures, the columns, captions
// and header word for word, the row colours, Copy ID, the hint under the frame's sentence, the one clock and Pause, the
// names of the panes, and an unchanged map that is not drawn again.
#include <QtGui/QClipboard>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMenu>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>

#include "mx/maps/ed3k_map.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/theme_manager.h"
#include "ui/kit/widgets.h"
#include "ui/models/server_model.h"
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
namespace m = mx::ed3kmap;
using mx::ui::mapdraw::Look;
using mx::ui::mapdraw::Shape;

namespace {
namespace c = keys::colors;

// ------------------------------------------------------------------------------- the maps of this suite
constexpr qint64 kWall = 1'800'000'000'000;                    // the fixed clock; every map was read at this time

QString mapTr(const char *text, int n = -1) { return QCoreApplication::translate("NetworkMaps", text, nullptr, n); }
QString idOf(int i) { return QStringLiteral("%1").arg(quint64(i) * 7919 + 1, 32, 16, QLatin1Char('0')); }
QString addressOf(int i) { return mx::mock::demo::docAddress(i, 4680 + i); }

// a distance that shares `bits` bits with the own routing ID
QByteArray placeAt(int bits, int i)
{
    QByteArray p(8, '\0');
    const quint64 v = (quint64(1) << (63 - bits)) | (quint64(i) & ((quint64(1) << qMax(0, 62 - bits)) - 1));
    for (int b = 0; b < 8; ++b) p[b] = char(v >> (56 - 8 * b));
    return p;
}

// [maps-2] the parts of ed3k (mx/maps/ed3k_map.h)
m::Node &part(MapNode &n) { return n.detail.edit<m::Node>(); }
m::Figures &part(NetworkMap &map) { return map.detail.edit<m::Figures>(); }
const m::Node &ed3kOf(const MapNode &n)
{
    static const m::Node none;
    return n.detail.get<m::Node>() ? *n.detail.get<m::Node>() : none;
}

// a node with an open connection: its first role is its kind
MapNode connected(int i, m::Kind kind, qint64 openForMs, int pingMs, bool inbound = false)
{
    MapNode n;
    n.id = idOf(i);
    n.name = QStringLiteral("OctoMX 6.18");
    n.address = addressOf(i);
    m::Node d;
    d.kind = kind;
    d.relay = kind == m::Kind::Relay;
    d.router = kind == m::Kind::Relay || kind == m::Kind::Router;
    d.indexNode = kind == m::Kind::IndexNode;
    d.user = kind == m::Kind::User;
    d.leaf = kind == m::Kind::Leaf;
    d.open = true;
    d.openSince = kWall - openForMs;
    d.rttMs = pingMs;
    d.inbound = inbound;
    n.detail = d;
    return n;
}

// a contact of the routing table without a connection
MapNode contact(int i, m::TableState state, int bits)
{
    MapNode n;
    n.id = idOf(i);
    n.address = addressOf(i);
    n.place = placeAt(bits, i);
    m::Node d;
    d.kind = m::Kind::Router;
    d.router = true;
    d.table = state;
    d.lastCheck = kWall - 60000;
    n.detail = d;
    return n;
}

m::Figures running(m::Reach reach = m::Reach::NotConfirmed, bool reachable = true)
{
    m::Figures f;
    f.reach = reach;
    f.reachable = reachable;
    f.ownId = idOf(999);
    f.ownAddress = QStringLiteral("203.0.113.77:4680");
    return f;
}

// no figures: the network does not run
NetworkMap ed3kMap(const QList<MapNode> &nodes, const std::optional<m::Figures> &figures)
{
    NetworkMap map;
    map.id = mapIdOf(Net::Ed3k);
    map.taken = kWall;
    map.nodes = nodes;
    if (figures) map.detail = *figures;
    return map;
}

const QString kRelay1 = idOf(1), kRelay2 = idOf(2), kIndex = idOf(3), kTakes = idOf(4), kGives = idOf(5), kLeaf = idOf(6), kRouter = idOf(7),
              kVisitor = idOf(8);

// every kind of connection, every state of a contact, every part of the files
NetworkMap typical()
{
    MapNode takes = connected(4, m::Kind::User, 600000, 61);
    part(takes).downloads = QStringList{QStringLiteral("Lighthouse keeper.mkv")};
    MapNode gives = connected(5, m::Kind::User, 90000, 75, true);
    part(gives).introducedBy = kRelay1;
    part(gives).upload = QStringLiteral("Harbour at dusk.mkv");
    MapNode router = connected(7, m::Kind::Router, 30000, 22);
    part(router).table = m::TableState::Checked;
    router.place = placeAt(3, 7);
    QList<MapNode> nodes{connected(1, m::Kind::Relay, 3600000, 48), connected(2, m::Kind::Relay, 1800000, 52),
                         connected(3, m::Kind::IndexNode, 1200000, 33), takes, gives, connected(6, m::Kind::Leaf, 120000, 90, true), router,
                         connected(8, m::Kind::Other, 5000, -1, true)};
    for (int i = 0; i < 6; ++i) nodes << contact(20 + i, m::TableState::Checked, 1 + i);
    for (int i = 0; i < 3; ++i) nodes << contact(30 + i, m::TableState::CheckDue, 2 + i);
    for (int i = 0; i < 2; ++i) nodes << contact(40 + i, m::TableState::CheckFailed, 5 + i);
    m::Figures f = running();
    f.filesRead = 40;
    f.filesWaiting = 2;
    f.placesDone = 30;
    f.placesWaiting = 8;
    f.placesFailed = 2;
    f.wordsDone = 100;
    f.wordsWaiting = 5;
    f.wordsFailed = 1;
    f.wordsFull = 3;
    return ed3kMap(nodes, f);
}

// the expected looks, written here and not taken from the view
Look connectionLook(const MapNode &n)
{
    switch (ed3kOf(n).kind) {
    case m::Kind::Router: return {c::MapKnown, Shape::Square};
    case m::Kind::Relay: return {c::MapRelayed, Shape::Square};
    case m::Kind::IndexNode: return {c::MapTarget, Shape::Square};
    case m::Kind::User: return {c::MapGood, ed3kOf(n).introducedBy.isEmpty() ? Shape::Full : Shape::Ring};
    case m::Kind::Leaf: return {c::MapThey, Shape::SquareRing};
    default: return {c::MapIdle, Shape::Full};
    }
}
Look contactLook(m::TableState state)
{
    switch (state) {
    case m::TableState::Checked: return {c::MapGood, Shape::Square};
    case m::TableState::CheckDue: return {c::MapWaiting, Shape::SquareRing};
    default: return {c::MapBad, Shape::Full};
    }
}

} // namespace

class TstMapEd3k : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    int m_starts = 0;
    NetworkTab *m_tab = nullptr;
    MapCanvas *m_links = nullptr, *m_table = nullptr, *m_files = nullptr;

    NetworksPage *page() { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    static MapPane *paneOf(QWidget *content) { return qobject_cast<MapPane *>(content->parentWidget()); }
    void show(const NetworkMap &map) { m_tab->showMap(map, {}); }
    void open()
    {
        m_app.start(m_dir.filePath(QStringLiteral("p%1").arg(++m_starts)));
        m_app.mw->resize(S(1024), S(689));                        // start() knows nothing of the scale
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("ed3k")));
        m_tab = page()->tab(Net::Ed3k);
        QTRY_VERIFY(m_tab->panes());
        m_links = m_tab->findChild<MapCanvas *>(QStringLiteral("mapLinks_ed3k"));
        m_table = m_tab->findChild<MapCanvas *>(QStringLiteral("mapTable_ed3k"));
        m_files = m_tab->findChild<MapCanvas *>(QStringLiteral("mapFiles_ed3k"));
        QVERIFY(m_links && m_table && m_files);
        QTRY_VERIFY(m_links->width() > S(200) && m_table->height() > S(60) && m_files->height() > S(60));
    }
    void again(double scale)
    {
        m_app.stop();
        Fonts::instance()->attach(nullptr);
        setUiScale(scale);
        installClassicLook(qApp);
        open();
    }
    // the layout of a new size, now (no wait that may be too short)
    static void layOut()
    {
        for (int i = 0; i < 3; ++i) QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
    }
    int column(const QString &title) const
    {
        const ServerModel *l = m_tab->model();
        for (int i = 0; i < l->columnCount(); ++i)
            if (l->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString() == title) return i;
        return -1;
    }
    QString cell(const QString &id, const QString &title) const
    {
        const QModelIndex i = m_tab->model()->indexOf(id);
        return i.isValid() && column(title) >= 0 ? i.siblingAtColumn(column(title)).data().toString() : QStringLiteral("no cell");
    }
    static int countOf(MapCanvas *canvas, const Look &look)
    {
        int n = 0;
        for (const MapHit &h : maptest::marks(canvas)) n += h.look == look;
        return n;
    }
    static QSet<QString> linesOf(MapCanvas *canvas)
    {
        QSet<QString> s;
        for (const MapHit &h : maptest::marks(canvas))
            if (h.look.shape == Shape::Line) s << maptest::lookName(h.look);
        return s;
    }
    static const MapHit *tipAt(MapCanvas *canvas, const QString &first)
    {
        for (const MapHit &h : canvas->hits())
            if (h.tipText().startsWith(first)) return &h;
        return nullptr;
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_dir.isValid());
        open();
    }
    void init() { show(typical()); }
    void cleanupTestCase() { m_app.stop(); }

    // [maps-3] every connection has the look of what it is for; its link the colour; the legend says the same
    void eachConnectionHasTheLookOfWhatItIsFor()
    {
        maptest::setProbeColors(m_app.core->settings());
        const NetworkMap map = typical();
        int open = 0;
        for (const MapNode &n : map.nodes) {
            if (!ed3kOf(n).open) {
                QVERIFY(!maptest::markOf(m_links, n.id));
                continue;
            }
            ++open;
            const MapHit *h = maptest::markOf(m_links, n.id);
            QVERIFY2(h, qPrintable(n.id + QLatin1String(" is not drawn")));
            QVERIFY2(h->look == connectionLook(n), qPrintable(n.id + QLatin1String(": ") + maptest::lookName(h->look)));
            QVERIFY(h->tip.isEmpty() && h->makeTip);
        }
        QCOMPARE(maptest::nodes(m_links).size(), open);
        // a link to each, in the colour of its kind; the one of the user the relay introduced starts at the relay
        int lines = 0;
        for (const MapHit &h : maptest::marks(m_links)) lines += h.look.shape == Shape::Line;
        QCOMPARE(lines, open);
        QCOMPARE(linesOf(m_links), (QSet<QString>{QStringLiteral("colors/mapKnown Line"), QStringLiteral("colors/mapRelayed Line"),
                                                  QStringLiteral("colors/mapTarget Line"), QStringLiteral("colors/mapGood Line"),
                                                  QStringLiteral("colors/mapThey Line"), QStringLiteral("colors/mapIdle Line")}));
        const QRectF relay = maptest::markOf(m_links, kRelay1)->area, gives = maptest::markOf(m_links, kGives)->area;
        bool fromRelay = false;
        for (const MapHit &h : maptest::marks(m_links))
            fromRelay = fromRelay || (h.look.shape == Shape::Line && h.area.adjusted(-1, -1, 1, 1).contains(relay.center()) && h.area.adjusted(-1, -1, 1, 1).contains(gives.center()));
        QVERIFY(fromRelay);
        const QSet<QString> quiet = linesOf(m_links) + QSet<QString>{QStringLiteral("colors/mapYou Full")};
        const QString lies = maptest::legendLies(m_links, paneOf(m_links), {}, quiet);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        QStringList words;
        for (const LegendEntry &e : paneOf(m_links)->legend()) words << e.text;
        QCOMPARE(words, (QStringList{QStringLiteral("node"), QStringLiteral("relay for you"), QStringLiteral("index node"), QStringLiteral("file transfer"),
                                     QStringLiteral("introduced by a relay"), QStringLiteral("you are its relay"), QStringLiteral("visitor")}));
        int checked = 0;
        const QString wrong = maptest::pixelsLie(m_links, &checked);
        QVERIFY2(wrong.isEmpty() && checked >= 5, qPrintable(wrong));
        // You in the middle, in the colour of this computer
        QCOMPARE(countOf(m_links, Look{c::MapYou, Shape::Full}), 1);
        maptest::clearProbeColors(m_app.core->settings());
    }

    // [maps-3] every contact of the routing table has the look of its state; only open connections have an id there
    void eachContactHasTheLookOfItsState()
    {
        maptest::setProbeColors(m_app.core->settings());
        const NetworkMap map = typical();
        QMap<m::TableState, int> states;
        for (const MapNode &n : map.nodes)
            if (ed3kOf(n).table != m::TableState::NotInTable) ++states[ed3kOf(n).table];
        for (const m::TableState s : {m::TableState::Checked, m::TableState::CheckDue, m::TableState::CheckFailed})
            QVERIFY2(countOf(m_table, contactLook(s)) == states.value(s), qPrintable(maptest::lookName(contactLook(s))));
        QCOMPARE(maptest::nodes(m_table).size(), 1);
        QCOMPARE(maptest::nodes(m_table).first().id, kRouter);
        QVERIFY(maptest::nodes(m_table).first().look == contactLook(m::TableState::Checked));
        const QString lies = maptest::legendLies(m_table, paneOf(m_table));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        int checked = 0;
        const QString wrong = maptest::pixelsLie(m_table, &checked);
        QVERIFY2(wrong.isEmpty() && checked >= 7, qPrintable(wrong));
        maptest::clearProbeColors(m_app.core->settings());
        const MapHit *due = tipAt(m_table, QStringLiteral("Node\nID: ") + idOf(30));
        const MapHit *failed = tipAt(m_table, QStringLiteral("Node\nID: ") + idOf(40));
        QVERIFY(due && failed);
        {
            // [maps-3] the state and when it was checked last (the design: "with lastCheck"); the tip reads the clock
            maptest::FixedClock at(kWall);
            QCOMPARE(due->tipText().section(QLatin1Char('\n'), -1),
                     mapTr("%1, %2").arg(mapTr("%1, %2").arg(mapTr("Routing table: %n bit(s) shared", 2), QStringLiteral("check due")), QStringLiteral("last check ") + maptest::agoWords(60)));
            QCOMPARE(failed->tipText().section(QLatin1Char('\n'), -1),
                     mapTr("%1, %2").arg(mapTr("%1, %2").arg(mapTr("Routing table: %n bit(s) shared", 5), QStringLiteral("check failed")), QStringLiteral("last check ") + maptest::agoWords(60)));
        }
        // the same words in the legend
        QStringList legend;
        for (const LegendEntry &e : paneOf(m_table)->legend()) legend << e.text;
        QCOMPARE(legend, (QStringList{QStringLiteral("checked"), QStringLiteral("check due"), QStringLiteral("check failed")}));
        // [maps-3] the plugin says when a check is due, the view says "check due" from then on by its clock
        maptest::FixedClock wall(kWall);
        NetworkMap map2 = typical();
        int changed = 0;
        for (MapNode &n : map2.nodes) {
            if (ed3kOf(n).table != m::TableState::Checked || n.id == kRouter) continue;
            n.detail.edit<m::Node>().checkDueAt = changed % 2 ? kWall + 60000 : kWall - 1;   // due already, due in a minute
            if (++changed == 4) break;
        }
        QCOMPARE(changed, 4);
        maptest::setProbeColors(m_app.core->settings());
        show(map2);
        QCOMPARE(countOf(m_table, contactLook(m::TableState::CheckDue)), states.value(m::TableState::CheckDue) + 2);
        QCOMPARE(countOf(m_table, contactLook(m::TableState::Checked)), states.value(m::TableState::Checked) - 2);
        maptest::clearProbeColors(m_app.core->settings());
        show(typical());
    }

    // [maps-3] B: check due follows from the clock alone: the tick draws it when the time comes, without a new map, and not
    // while paused
    void checkDueFollowsTheClock()
    {
        NetworkMap map = typical();
        for (MapNode &n : map.nodes)
            if (n.id == idOf(20)) part(n).checkDueAt = kWall + 60000;
        {
            maptest::FixedClock at(kWall);
            show(map);
        }
        const QString first = QStringLiteral("Node\nID: ") + idOf(20);
        const QString lie = maptest::clockLies(m_tab, kWall, kWall + 120000, [&] { return maptest::lookName(tipAt(m_table, first)->look); });
        QVERIFY2(lie.isEmpty(), qPrintable(lie));
        QCOMPARE(tipAt(m_table, first)->look, contactLook(m::TableState::CheckDue));
    }

    // [maps-3] C1: the picture has room for ten contacts of one distance; more stay inside it, and the top one says how many
    // more there are
    void aFullBucketStaysInThePicture()
    {
        QList<MapNode> nodes;
        for (int i = 0; i < 14; ++i) nodes << contact(100 + i, m::TableState::Checked, 4);
        show(ed3kMap(nodes, running()));
        const QRectF all(QPointF(0, 0), QSizeF(m_table->contentsRect().size()));
        int cells = 0;
        QString more;
        for (const MapHit &h : maptest::marks(m_table)) {
            QVERIFY2(maptest::inside(all, h), qPrintable(QStringLiteral("%1,%2").arg(h.area.left()).arg(h.area.top())));
            ++cells;
            if (h.tipText().contains(QLatin1String("more at this distance"))) more = h.tipText().section(QLatin1Char('\n'), -1);
        }
        QCOMPARE(cells, 10);
        QCOMPARE(more, mapTr("%n more at this distance, not shown", 4));
    }

    // [maps-3] D5: the requests answered in the last minute are the last six steps of the counter's history; a step the
    // program missed (-1) adds nothing. The words say requests: routing ones count too
    void requestsAnsweredInTheLastMinute()
    {
        NetworkMap map = typical();
        part(map).serves = true;
        MapHistory h;
        h.stepMs = 10000;
        h.series.insert(int(m::Counter::Answers), {50, 7, -1, 3, 2, 4, 6, 1});
        m_tab->showMap(map, h);
        const QStringList texts = maptest::textsDrawn(m_files);
        const qsizetype at = texts.indexOf(QStringLiteral("Requests answered in the last minute"));
        QVERIFY2(at >= 0 && at + 1 < texts.size(), qPrintable(texts.join(QLatin1String(" | "))));
        QCOMPARE(texts.at(at + 1), QStringLiteral("16"));
        h.series.insert(int(m::Counter::Answers), {-1, -1, -1, -1, -1, -1});
        m_tab->showMap(map, h);
        QCOMPARE(maptest::textsDrawn(m_files).value(maptest::textsDrawn(m_files).indexOf(QStringLiteral("Requests answered in the last minute")) + 1), QStringLiteral("0"));
        show(typical());
    }

    // [maps-3] the bars of the user's files: a part for each count, the words under them
    void theBarsOfTheFiles()
    {
        maptest::setProbeColors(m_app.core->settings());
        QCOMPARE(countOf(m_files, Look{c::MapGood, Shape::Square}), 3);
        QCOMPARE(countOf(m_files, Look{c::MapWaiting, Shape::Square}), 3);
        QCOMPARE(countOf(m_files, Look{c::MapBad, Shape::Square}), 2);
        QCOMPARE(countOf(m_files, Look{c::MapBusy, Shape::Square}), 1);
        const QString lies = maptest::legendLies(m_files, paneOf(m_files));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        int checked = 0;
        const QString wrong = maptest::pixelsLie(m_files, &checked);
        QVERIFY2(wrong.isEmpty() && checked == 9, qPrintable(wrong));
        maptest::clearProbeColors(m_app.core->settings());
        QStringList tips;
        for (const MapHit &h : m_files->hits())
            if (!h.look.isMark()) tips << h.tipText();
        const QString few = QStringLiteral("too few nodes are known yet");
        QCOMPARE(tips, (QStringList{QStringLiteral("Files hashed\n40 done, 2 waiting"), QStringLiteral("Sources published\n30 done, 8 waiting, 2 failed: ") + few,
                                    QStringLiteral("Name words published\n100 done, 5 waiting, 1 failed, 3 no room: ") + few}));
        // nobody can reach this computer, and enough nodes to publish
        NetworkMap map = typical();
        part(map).reachable = false;
        part(map).canStore = true;
        show(map);
        QVERIFY(tipAt(m_files, QStringLiteral("Sources published"))->tipText().endsWith(QStringLiteral("2 failed: others cannot reach you")));
        QCOMPARE(tipAt(m_files, QStringLiteral("Name words published"))->tipText(), QStringLiteral("Name words published\n100 done, 5 waiting, 1 failed, 3 no room"));
        // this computer works for others, and shares nothing of its own
        map.detail = running(m::Reach::Open);
        part(map).serves = true;
        part(map).records = 1200;
        part(map).relayed = 3;
        part(map).relaySlots = 16;
        show(map);
        QCOMPARE(m_files->message(), QString());
        QVERIFY(m_files->hits().isEmpty());
    }

    void theColumns()
    {
        maptest::FixedClock wall(kWall);
        QStringList titles;
        for (int i = 0; i < m_tab->model()->columnCount(); ++i) titles << m_tab->model()->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString();
        QCOMPARE(titles, (QStringList{QStringLiteral("ID"), QStringLiteral("Program"), QStringLiteral("Address"), QStringLiteral("Role"),
                                      QStringLiteral("What For"), QStringLiteral("Ping"), QStringLiteral("Open For")}));
        QCOMPARE(cell(kRelay1, QStringLiteral("ID")), kRelay1.left(12));
        QCOMPARE(cell(kRelay1, QStringLiteral("Program")), QStringLiteral("OctoMX 6.18"));
        QCOMPARE(cell(kRelay1, QStringLiteral("Address")), addressOf(1));
        QCOMPARE(cell(kRelay1, QStringLiteral("Role")), QStringLiteral("Relay"));
        QCOMPARE(cell(kRelay1, QStringLiteral("What For")), QStringLiteral("holds a place for you"));
        QCOMPARE(cell(kRelay1, QStringLiteral("Ping")), QStringLiteral("48 ms"));
        QCOMPARE(cell(kRelay1, QStringLiteral("Open For")), fmt::etaText(3600));
        QCOMPARE(cell(kIndex, QStringLiteral("What For")), QStringLiteral("for searches and your records"));
        QCOMPARE(cell(kTakes, QStringLiteral("What For")), QStringLiteral("you download Lighthouse keeper.mkv"));
        QCOMPARE(cell(kGives, QStringLiteral("What For")), QStringLiteral("downloads Harbour at dusk.mkv from you, introduced by relay 1"));
        QCOMPARE(cell(kLeaf, QStringLiteral("Role")), QStringLiteral("Relayed user"));
        QCOMPARE(cell(kLeaf, QStringLiteral("What For")), QStringLiteral("you hold a place for it"));
        QCOMPARE(cell(kRouter, QStringLiteral("What For")), QStringLiteral("for lookups"));
        QCOMPARE(cell(kVisitor, QStringLiteral("Role")), QStringLiteral("Visitor"));
        QCOMPARE(cell(kVisitor, QStringLiteral("What For")), QStringLiteral("they called"));
        QCOMPARE(cell(kVisitor, QStringLiteral("Ping")), QString());
        QCOMPARE(cell(idOf(20), QStringLiteral("ID")), QStringLiteral("no cell"));   // the routing table is not in the list
        // the nodes the user added (the demo core's): not connected
        const QList<ServerEntry> added = m_app.core->network()->servers(Net::Ed3k);
        QVERIFY(!added.isEmpty());
        QCOMPARE(cell(added.last().id, QStringLiteral("Role")), QStringLiteral("Added node"));
        QCOMPARE(cell(added.last().id, QStringLiteral("What For")), QStringLiteral("added by you, not connected"));
        QCOMPARE(cell(added.last().id, QStringLiteral("Open For")), QString());
        // the colours of the rows: an open connection has the colour of its kind, an added node the list's own
        maptest::setProbeColors(m_app.core->settings());
        const QList<RowColumn> cols = m_tab->view()->columns();
        for (const NetRow &r : m_tab->model()->rows())
            for (const RowColumn &col : cols) {
                const QColor own = col.color(r);
                if (!r.hasNode || !ed3kOf(r.node).open) QVERIFY(!own.isValid());
                else QCOMPARE(own.name(), connectionLook(r.node).color().name());
            }
        QCOMPARE(m_tab->model()->indexOf(kRelay1).data(Qt::ForegroundRole).value<QColor>().name(), QStringLiteral("#ee7711"));
        maptest::clearProbeColors(m_app.core->settings());
    }

    // the caption says how many are left out, the header who can reach this computer, word for word
    void theCaptionAndTheHeader()
    {
        NetworkMap map = typical();
        QCOMPARE(paneOf(m_links)->caption(), QStringLiteral("Open connections by what they are for"));
        map.nodesLeftOut = 500;
        show(map);
        QCOMPARE(paneOf(m_links)->caption(), QStringLiteral("Open connections by what they are for (%1)")
                                                 .arg(mapTr("%1 of %n shown", int(map.nodes.size()) + 500).arg(fmt::number(map.nodes.size()))));
        NetworkView *v = m_tab->view();
        QCOMPARE(v->headerWords(map), mapTr("reached through %n relay(s)", 2));
        const auto words = [&](m::Reach reach, bool reachable, bool relays) {
            NetworkMap x = ed3kMap(relays ? typical().nodes : QList<MapNode>{}, running(reach, reachable));
            return v->headerWords(x);
        };
        QCOMPARE(words(m::Reach::Unknown, true, true), QString());
        QCOMPARE(words(m::Reach::Open, true, true), QStringLiteral("others can reach you"));
        QCOMPARE(words(m::Reach::NotConfirmed, true, false), QStringLiteral("no relay yet"));
        QCOMPARE(words(m::Reach::Closed, false, false), QStringLiteral("others cannot reach you"));
    }

    // [maps-3] the view's hints, set from the data alone; the frame's sentence covers them and takes nothing away
    void theHintUnderTheFrame()
    {
        NetworkView *v = m_tab->view();
        show(ed3kMap({}, std::nullopt));
        for (MapCanvas *canvas : {m_links, m_table, m_files}) QCOMPARE(canvas->hint(), QStringLiteral("Not connected"));
        v->showFrame(QStringLiteral("ed3k is switched off."));
        for (MapCanvas *canvas : {m_links, m_table, m_files}) {
            QCOMPARE(canvas->message(), QStringLiteral("ed3k is switched off."));
            QCOMPARE(canvas->hint(), QStringLiteral("Not connected"));
        }
        m_links->hits();
        const int draws = m_links->draws();
        v->showFrame(QStringLiteral("ed3k is switched off."));
        m_links->hits();
        QCOMPARE(m_links->draws(), draws);
        v->showFrame(QString());
        QCOMPARE(m_links->message(), QStringLiteral("Not connected"));
        // started, and nobody is there yet
        show(ed3kMap({}, running(m::Reach::Unknown)));
        QCOMPARE(m_links->message(), QString());
        QCOMPARE(maptest::marks(m_links).size(), 1);               // you
        QCOMPARE(m_table->message(), QStringLiteral("No node is known yet."));
        QCOMPARE(m_files->message(), QStringLiteral("You share no files on ed3k."));
        show(typical());
        for (MapCanvas *canvas : {m_links, m_table, m_files}) QVERIFY2(canvas->message().isEmpty() && !canvas->hits().isEmpty(), qPrintable(canvas->objectName()));
        // a map that comes while the frame says the network is off: its hints are set all the same, under the sentence
        m_app.core->network()->setEnabled(Net::Ed3k, false);
        show(ed3kMap({}, std::nullopt));
        QCOMPARE(m_links->message(), QStringLiteral("ed3k is switched off."));
        for (MapCanvas *canvas : {m_links, m_table, m_files}) QCOMPARE(canvas->hint(), QStringLiteral("Not connected"));
        m_app.core->network()->setEnabled(Net::Ed3k, true);
        m_app.core->network()->connectNetwork(Net::Ed3k);
        show(typical());
        QVERIFY(m_links->message().isEmpty());
    }

    // [maps-3] M5: the same map again draws nothing; a changed one draws; redraw() (Hide Addresses) draws again
    void anUnchangedMapIsNotDrawnAgain()
    {
        NetworkMap map = typical();
        show(map);
        for (MapCanvas *canvas : {m_links, m_table, m_files}) canvas->hits();
        const int links = m_links->draws(), table = m_table->draws(), files = m_files->draws();
        map.taken += 1000;
        show(map);
        for (MapCanvas *canvas : {m_links, m_table, m_files}) canvas->hits();
        QCOMPARE(m_links->draws(), links);
        QCOMPARE(m_table->draws(), table);
        QCOMPARE(m_files->draws(), files);
        part(map.nodes[0]).rttMs += 1;
        show(map);
        m_links->hits();
        QCOMPARE(m_links->draws(), links + 1);
        m_tab->redraw();
        m_links->hits();
        QCOMPARE(m_links->draws(), links + 2);
    }

    // [maps-3] the one clock: "Open for" on the wall clock, and at the moment Pause was pressed while the tab is paused;
    // Pause draws every picture once more, a map that comes then draws nothing
    void pauseFreezesTheClock()
    {
        maptest::FixedClock wall(kWall);
        show(typical());
        auto *pause = m_tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_ed3k"));
        QVERIFY(pause && pause->isVisible());
        QCOMPARE(cell(kGives, QStringLiteral("Open For")), fmt::etaText(90));
        wall.set(kWall + 30000);
        for (MapCanvas *canvas : {m_links, m_table, m_files}) canvas->hits();
        const int links = m_links->draws(), table = m_table->draws(), files = m_files->draws();
        pause->click();                                                 // the moment of Pause, not the time of the map
        QVERIFY(m_tab->isPaused());
        QCOMPARE(m_tab->view()->now(), kWall + 30000);
        for (MapCanvas *canvas : {m_links, m_table, m_files}) canvas->hits();
        QCOMPARE(m_links->draws(), links + 1);
        QCOMPARE(m_table->draws(), table + 1);
        QCOMPARE(m_files->draws(), files + 1);
        wall.set(kWall + 90000);
        QCOMPARE(cell(kGives, QStringLiteral("Open For")), fmt::etaText(120));       // a minute later: still the moment of Pause
        QVERIFY(maptest::markOf(m_links, kGives)->tipText().contains(QStringLiteral("Open for %1, they called").arg(fmt::etaText(120))));
        emit m_app.core->network()->networkMapChanged(mapIdOf(Net::Ed3k));
        for (MapCanvas *canvas : {m_links, m_table, m_files}) canvas->hits();
        QCOMPARE(m_links->draws(), links + 1);
        QCOMPARE(m_table->draws(), table + 1);
        QCOMPARE(m_files->draws(), files + 1);
        pause->click();
        QVERIFY(!m_tab->isPaused());
        show(typical());                                                // (the tab read the core's map again)
        QCOMPARE(cell(kGives, QStringLiteral("Open For")), fmt::etaText(180));
    }

    // [maps-3] the panes are named by the one scheme and the splitters keep their sizes as saveState()
    void namesAndSplitters()
    {
        auto *across = m_tab->findChild<QSplitter *>(QStringLiteral("mapPanes_ed3k"));
        auto *right = m_tab->findChild<QSplitter *>(QStringLiteral("mapPanesRight_ed3k"));
        QVERIFY(across && right && across->isVisible());
        QCOMPARE(paneOf(m_links)->parentWidget(), across);
        QCOMPARE(paneOf(m_table)->parentWidget(), right);
        QCOMPARE(paneOf(m_files)->parentWidget(), right);
        QVERIFY(paneOf(m_links)->width() > paneOf(m_table)->width());   // the design: 600 to 400
        for (QSplitter *s : {across, right}) {
            const QString key = keys::ui::splitterKey(s->objectName());
            const QList<int> sizes = s->sizes();
            s->setSizes({sizes.at(0) + sizes.at(1) - S(100), S(100)});
            emit s->splitterMoved(S(100), 1);
            QCOMPARE(m_app.core->settings()->value(key).toByteArray(), s->saveState());
            s->setSizes(sizes);
            m_app.core->settings()->resetToDefaults(key);
        }
    }

    void aClickSelects()
    {
        for (MapCanvas *canvas : {m_links, m_table}) {
            const QString want = canvas == m_links ? kTakes : kRouter;
            const MapHit *hit = maptest::markOf(canvas, want);
            QVERIFY(hit);
            QTest::mouseClick(canvas, Qt::LeftButton, {}, (hit->area.center() + canvas->contentsRect().topLeft()).toPoint());
            QCOMPARE(canvas->selected(), want);
            QCOMPARE(m_links->selected(), want);
            QCOMPARE(m_table->selected(), want);
            QCOMPARE(m_tab->model()->rowAt(m_tab->list()->selectedSourceRows().value(0)).id, want);
        }
        m_tab->selectNode(kRelay2);
        QCOMPARE(m_links->selected(), kRelay2);
        m_tab->selectNode(QString());
    }

    void aNodeAddedByItsLinkHasItsRow()
    {
        const int before = m_tab->model()->rowCount();
        // [maps-618] the demo core keeps a node link as the plugin does: by its node id, with its address
        m_app.core->network()->addServer(Net::Ed3k, QStringLiteral("ed3k:node?id=0f1e2d3c4b5a69788796a5b4c3d2e1f0&ep=192.0.2.31:4662"));
        uib::settleServers(m_app.core);   // [6.17] the page hears of it at the end of the turn
        QCOMPARE(m_tab->model()->rowCount(), before + 1);
        QVERIFY(m_tab->model()->indexOf(QStringLiteral("0f1e2d3c4b5a69788796a5b4c3d2e1f0")).isValid());
    }

    // every address and ID: in the list, the tool tips, the menu
    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(m_tab, mapIdOf(Net::Ed3k), m_app.core->network());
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
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Ed3k)), m_app.core->network()->mapHistory(mapIdOf(Net::Ed3k)));   // the demo core's data
        const QString lies = maptest::numericSortLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Ed3k)), m_app.core->network()->mapHistory(mapIdOf(Net::Ed3k)));   // the demo core's data
        const QString lies = maptest::labelsCutLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Ed3k)), m_app.core->network()->mapHistory(mapIdOf(Net::Ed3k)));   // the demo core's data
        const QString lies = maptest::numbersFitLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Ed3k)), m_app.core->network()->mapHistory(mapIdOf(Net::Ed3k)));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), m_tab, {QStringLiteral("You (leaf)"), QStringLiteral("Relay"), QStringLiteral("User"), QStringLiteral("your router lets nobody in")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Ed3k)), m_app.core->network()->mapHistory(mapIdOf(Net::Ed3k)));   // the demo core's data
        const QString lies = maptest::longNumbersLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Ed3k)), m_app.core->network()->mapHistory(mapIdOf(Net::Ed3k)));   // the demo core's data
        const QString lies = maptest::textsCutLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-3] Hide Addresses in all four places, on the demo map of the core (maptest::hiddenLies)
    void hiddenInAllFourPlaces()
    {
        NetworkService *s = m_app.core->network();
        const NetworkMap m = s->networkMap(mapIdOf(Net::Ed3k));
        m_tab->showMap(m, s->mapHistory(mapIdOf(Net::Ed3k)));
        const QString lies = maptest::hiddenLies(page(), m_tab, maptest::addressesOf(m));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    void hiddenAddresses()
    {
        const NetworkMap map = typical();
        QStringList secrets{map.detail.get<m::Figures>()->ownId, map.detail.get<m::Figures>()->ownAddress};
        for (const MapNode &n : map.nodes) secrets << n.id.left(12) << n.address;
        const auto shown = [&] {
            QString all;
            for (MapCanvas *canvas : {m_links, m_table, m_files})
                for (const MapHit &h : canvas->hits()) all += h.tipText() + QLatin1Char('\n');
            const ServerModel *l = m_tab->model();
            for (int r = 0; r < l->rowCount(); ++r)
                for (int col = 0; col < l->columnCount(); ++col)
                    for (int role : {int(Qt::DisplayRole), int(Qt::ToolTipRole)}) all += l->index(r, col).data(role).toString() + QLatin1Char('\n');
            return all + m_tab->stateText();
        };
        QMenu menu, hiddenMenu;
        const auto copyId = [this](QMenu &menu, const QList<NetRow> &rows) {
            m_tab->view()->extendMenu(&menu, rows);
            for (QAction *a : menu.actions())
                if (a->text() == QStringLiteral("Copy ID")) return a;
            return static_cast<QAction *>(nullptr);
        };
        const QModelIndex at = m_tab->model()->indexOf(kRelay1);
        const QList<NetRow> rows{m_tab->model()->rowAt(at)};
        QVERIFY(shown().contains(secrets.first()));
        QAction *copy = copyId(menu, rows);
        QVERIFY(copy && copy->isEnabled());
        copy->trigger();
        QCOMPARE(QGuiApplication::clipboard()->text(), kRelay1);
        page()->setAddressesHidden(true);
        show(map);
        const QString text = shown();
        QAction *off = copyId(hiddenMenu, rows);
        QVERIFY(off && !off->isEnabled());
        page()->setAddressesHidden(false);
        show(map);
        for (const QString &s : std::as_const(secrets)) QVERIFY2(!text.contains(s), qPrintable(s));
        QVERIFY(shown().contains(secrets.last()));
    }

    // 2,000 connections: every one drawn and inside, no tool tip made; the time is printed, the ceiling only catches a hang
    void aVeryLargeMap()
    {
        QList<MapNode> nodes;
        for (int i = 0; i < kMapMaxNodes; ++i) {
            MapNode n = connected(100 + i, i % 3 ? m::Kind::User : m::Kind::Router, 60000 + i, 20 + i % 300);
            if (i % 3 == 0) {
                part(n).table = m::TableState::Checked;
                n.place = placeAt(i % 20, i);
            }
            nodes << n;
        }
        NetworkMap map = ed3kMap(nodes, running(m::Reach::Open));
        map.nodesLeftOut = 500;
        QElapsedTimer t;
        t.start();
        show(map);
        QCOMPARE(maptest::nodes(m_links).size(), kMapMaxNodes);
        m_table->hits();
        const qint64 ms = t.elapsed();
        qInfo("2,000 nodes: %lld ms", ms);
        QVERIFY2(ms < 5000, qPrintable(QString::number(ms)));
        const QRectF all(QPointF(0, 0), QSizeF(m_links->contentsRect().size()));
        for (const MapHit &h : maptest::nodes(m_links)) QVERIFY(maptest::inside(all, h) && h.tip.isEmpty());
        QCOMPARE(paneOf(m_links)->caption(), QStringLiteral("Open connections by what they are for (%1)")
                                                 .arg(mapTr("%1 of %n shown", kMapMaxNodes + 500).arg(fmt::number(kMapMaxNodes))));
    }

    void theNetworkIsOff()
    {
        // the demo core tells of the switch (mock_core.cpp setEnabled); the tab reads the map when it is shown again
        const auto lookAgain = [this] {
            page()->selectSubTab(QStringLiteral("overview"));
            page()->selectSubTab(QStringLiteral("ed3k"));
        };
        m_app.core->network()->setEnabled(Net::Ed3k, false);
        lookAgain();
        QTRY_COMPARE(m_links->message(), QStringLiteral("ed3k is switched off."));
        QCOMPARE(m_files->message(), m_links->message());
        m_app.core->network()->setEnabled(Net::Ed3k, true);
        m_app.core->network()->connectNetwork(Net::Ed3k);
        lookAgain();
        QTRY_COMPARE(m_links->message(), QString());
    }

    void everyScaleAndTheme_data()
    {
        QTest::addColumn<double>("scale");
        QTest::addColumn<QString>("theme");
        for (const double s : {1.0, 1.25, 1.5, 2.0})
            for (const QString &t : themes::builtinIds()) QTest::addRow("%d %s", int(s * 100), qPrintable(t)) << s << t;
    }
    void everyScaleAndTheme()
    {
        QFETCH(double, scale);
        QFETCH(QString, theme);
        again(scale);
        if (QTest::currentTestFailed()) return;
        QString why;
        QVERIFY2(themes::Manager::instance()->choose(theme, &why), qPrintable(why));
        NetworkMap map = typical();                                     // five kinds: the legend of the connections in one line
        map.nodes.erase(std::remove_if(map.nodes.begin(), map.nodes.end(), [](const MapNode &n) { return n.id == kLeaf || n.id == kVisitor; }),
                        map.nodes.end());
        show(map);
        for (const QSize s : {QSize(1024, 689), QSize(800, 600)}) {
            m_app.mw->resize(S(s.width()), S(s.height()));
            layOut();
            for (MapCanvas *canvas : {m_links, m_table, m_files}) {
                const QString where = QStringLiteral("%1 px, %2").arg(QString::number(s.width()), canvas->objectName());
                QVERIFY2(!canvas->hits().isEmpty(), qPrintable(where));
                const QRectF all(QPointF(0, 0), QSizeF(canvas->contentsRect().size()));
                for (const MapHit &h : canvas->hits()) QVERIFY2(maptest::inside(all, h), qPrintable(where + QLatin1Char(' ') + h.tipText()));
                QVERIFY2(paneOf(canvas)->legendFits(), qPrintable(paneOf(canvas)->caption()));
                int checked = 0;                                        // drawn in the colours of this theme
                const QString wrong = maptest::pixelsLie(canvas, &checked);
                QVERIFY2(wrong.isEmpty() && checked > 0, qPrintable(where + QLatin1String(": ") + wrong));
            }
        }
        if (scale != 1.25 && theme == themes::classicId()) {           // [kadfit-618] the low windows (maptest::lowWindowLies), at 100, 150 and 200 %
            const QString low = maptest::lowWindowLies(m_app.mw, m_tab);
            QVERIFY2(low.isEmpty(), qPrintable(low));
        }
        themes::Manager::instance()->choose(themes::classicId(), &why);
    }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstMapEd3k t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_ed3k.moc"
