// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the tab "BitTorrent" (src/ui/pages/maps/view_bittorrent.cpp) with the demo core: the nodes on the
// ring and in the list, the two tables, buckets, lookups, hidden addresses, no DHT, every scale and theme.
// [maps-3] On the common base, on the pattern of tst_map_kad.cpp: every map is built here (the builders below) and goes
// through the tab (NetworkTab::showMap: the list and the view); the look of every node, bucket and line is read from the
// marks the painter noted and the pixels under them (tests/ui/map_test_util.h), the legends against the pictures, whole
// cell texts and captions, the lookups kept by their id, the frame's sentence, the one clock and Pause, an unchanged map
// that is not drawn again, the names of the panes and the splitters that keep their sizes.
#include <QtCore/QTemporaryDir>
#include <QtGui/QClipboard>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMenu>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>

#include "mx/maps/bittorrent_map.h"
#include "mx/settings_keys.h"
#include "ui/kit/colors.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"
#include "map_tab_checks.h"
#include "map_test_util.h"
#include "uib_helpers.h"

using namespace mx;
using namespace mx::ui;
using mx::ui::mapdraw::Look;
using mx::ui::mapdraw::Shape;
namespace c = mx::keys::colors;

namespace {
// ------------------------------------------------------------------------------------------------ builders
// [maps-3] The ONE place of this suite that knows the parts of BitTorrent's map ([maps-618] the typed btmap parts of
// mx/maps/bittorrent_map.h).
struct TTable {
    QString key;
    bool ipv6 = false;
    QByteArray ownId;
    QList<int> inUse, spare;
    int moreRunning = 0;               // lookups that run and are not in the map
};
struct TNode {
    QString address;
    int table = 0;                     // index in the tables
    QByteArray id;
    qint64 since = 0;
};
struct TLookup {
    int table = 0;
    btmap::RunKind kind = btmap::RunKind::FindPeers;
    QByteArray target;
    QString subject;                   // an own torrent's name
    qint64 started = 0;
    int waiting = 0, answers = 0, timeouts = 0, left = 0;
};

QByteArray id20(const char *firstHex)
{
    QByteArray b = QByteArray::fromHex(firstHex);
    return b + QByteArray(20 - int(b.size()), '\0');
}
QByteArray distance8(const QByteArray &a, const QByteArray &b)
{
    QByteArray d(8, '\0');
    for (int i = 0; i < 8; ++i) d[i] = char(a.at(i) ^ b.at(i));
    return d;
}
QString lookupId(const TTable &t, const TLookup &l) { return t.key + QLatin1Char(' ') + QString::fromLatin1(l.target.toHex()); }

NetworkMap makeMap(const QList<TTable> &tables, const QList<TNode> &nodes, const QList<TLookup> &lookups, int stored = 0)
{
    NetworkMap m;
    btmap::Figures f;
    for (int i = 0; i < tables.size(); ++i) {
        const TTable &t = tables.at(i);
        btmap::Table x;
        x.key = t.key;
        x.ipv6 = t.ipv6;
        x.ownId = t.ownId;
        x.inUse = t.inUse;
        x.spare = t.spare;
        x.lookups = t.moreRunning;
        for (const TLookup &l : lookups) x.lookups += l.table == i;
        f.tables << x;
    }
    f.storedTorrents = stored;
    for (const TNode &n : nodes) {
        MapNode x;
        x.id = x.address = n.address;
        x.place = distance8(n.id, tables.at(n.table).ownId);
        btmap::Node d;
        d.table = tables.at(n.table).key;
        d.nodeId = n.id;
        d.seenSince = n.since;
        x.detail = d;
        m.nodes << x;
    }
    for (const TLookup &l : lookups) {
        MapRun r;
        r.id = lookupId(tables.at(l.table), l);
        r.target = l.target;
        r.subject = l.subject;
        r.started = l.started;
        r.asked = l.waiting + l.answers + l.timeouts;
        r.answered = l.answers;
        r.results = -1;
        btmap::Run d;
        d.kind = l.kind;
        d.table = tables.at(l.table).key;
        d.waiting = l.waiting;
        d.timeouts = l.timeouts;
        d.left = l.left;
        r.detail = d;
        m.runs << r;
    }
    if (!tables.isEmpty()) m.detail = f;   // no table: the DHT does not run
    return m;
}
QByteArray nodeIdOf(const MapNode &n) { return n.detail.get<btmap::Node>() ? n.detail.get<btmap::Node>()->nodeId : QByteArray(); }
// the counters of the messages in every step of the last hour: each kind its own height (`per10s` for find peers, less
// for the others), so that no line covers another
MapHistory messages(qint64 per10s)
{
    using C = btmap::Counter;
    MapHistory h;
    const QList<QPair<C, int>> kinds{{C::FindPeersIn, 8}, {C::FindNodeIn, 6}, {C::AnnounceIn, 4}, {C::PingIn, 2},
                                     {C::FindPeersOut, 7}, {C::AnnounceOut, 3}, {C::PingOut, 1}};
    for (const auto &k : kinds) {
        QList<qint64> v;
        for (int i = 0; i < 360; ++i) v << per10s * k.second / 8 + i % 2;
        h.series.insert(int(k.first), v);
    }
    return h;
}
// ------------------------------------------------------------------------------------- (end of the builders)

constexpr qint64 kWall = 1'800'000'000'000;
const QString kAdded = QStringLiteral("198.51.100.24:6881");   // a node the demo's user added (demo_bittorrent.cpp)

// the map of most rows: two tables; on the IPv4 one two old nodes, two newer ones and three lookups
QList<TTable> twoTables()
{
    return {{QStringLiteral("192.0.2.1:6881"), false, id20("f0"), {1, 0, 0, 0, 1, 1, 0, 1}, {2, 0, 0, 0, 0, 0, 0, 1}, 4},
            {QStringLiteral("[2001:db8::1]:6881"), true, id20("0f"), {0, 0, 0, 0, 0, 0, 0, 1}, {0, 0, 0, 0, 0, 0, 0, 0}, 0}};
}
QList<TNode> someNodes()
{
    return {{QStringLiteral("198.51.100.4:6881"), 0, id20("7034"), kWall - 20 * 60000},   // 0 bits shared, old
            {QStringLiteral("198.51.100.5:1024"), 0, id20("f8c1"), kWall - 125000},       // 4 bits, newer
            {kAdded, 0, id20("f45e"), kWall - 16 * 60000},                                // 5 bits, old; also a row of the user
            {QStringLiteral("203.0.113.9:6881"), 0, id20("f19a"), kWall - 3000},          // 7 bits, newer
            {QStringLiteral("[2001:db8::7]:6881"), 1, id20("0e"), kWall - 60000}};
}
QList<TLookup> someLookups()
{
    return {{0, btmap::RunKind::FindPeers, id20("ab"), QStringLiteral("Harbour at Dawn"), kWall - 2000, 3, 41, 6, 12},
            {0, btmap::RunKind::Refresh, id20("f3"), QString(), kWall - 4000, 1, 15, 0, 2},
            {0, btmap::RunKind::FindPeers, id20("cd01"), QString(), kWall - 5000, 5, 7, 1, 38},
            {1, btmap::RunKind::FindPeers, id20("ab"), QStringLiteral("Harbour at Dawn"), kWall - 2000, 4, 11, 2, 9}};
}
NetworkMap testMap() { return makeMap(twoTables(), someNodes(), someLookups(), 5); }

// the probe colours of map_test_util.h for a scope: put back also when a check fails
struct ProbeColors {
    mx::Settings *s;
    explicit ProbeColors(mx::Settings *settings) : s(settings) { maptest::setProbeColors(s); }
    ~ProbeColors() { maptest::clearProbeColors(s); }
};

// a text with a number, as the view says it (the plural of NetworkMaps)
QString plural(const char *text, int n) { return QCoreApplication::translate("NetworkMaps", text, nullptr, n); }
} // namespace

class TstMapBittorrent : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    NetworkTab *m_tab = nullptr;
    MapCanvas *m_ring = nullptr, *m_buckets = nullptr, *m_messages = nullptr;
    MxListView *m_lookups = nullptr;

    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    QPushButton *tableButton(int i) const { return m_tab->findChild<QPushButton *>(QStringLiteral("btnDhtTable_%1").arg(i)); }
    static MapPane *paneOf(QWidget *content) { return qobject_cast<MapPane *>(content->parentWidget()); }
    QAbstractItemModel *runs() const { return m_lookups->model(); }
    // a cell of the tab's list by its column's title
    QString cell(const QString &id, const QString &title) const
    {
        const ServerModel *l = m_tab->model();
        for (int col = 0; col < l->columnCount(); ++col)
            if (l->headerData(col, Qt::Horizontal, Qt::DisplayRole).toString() == title) return l->indexOf(id).siblingAtColumn(col).data().toString();
        return QStringLiteral("(no column %1)").arg(title);
    }
    // a cell of the list of lookups by the lookup's "For" and the column's title
    QString lookupCell(const QString &what, const QString &title) const
    {
        int col = -1, forCol = -1;
        for (int i = 0; i < runs()->columnCount(); ++i) {
            const QString t = runs()->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString();
            if (t == title) col = i;
            if (t == QLatin1String("For")) forCol = i;
        }
        for (int r = 0; r < runs()->rowCount(); ++r)
            if (runs()->index(r, forCol).data().toString() == what) return runs()->index(r, col).data().toString();
        return QStringLiteral("(no lookup for %1)").arg(what);
    }
    QMenu *menuOf(const QString &id)
    {
        uib::armMenu();
        m_tab->showNodeMenu(id, m_app.mw->mapToGlobal(QPoint(50, 50)));
        return uib::waitMenu("bittorrent");
    }
    static QAction *entry(QMenu *menu, const QString &text)
    {
        for (QAction *a : menu->actions())
            if (a->text().remove(QLatin1Char('&')) == text) return a;
        return nullptr;
    }
    static QStringList tips(MapCanvas *c)
    {
        QStringList l;
        for (const MapHit &h : c->hits()) l << h.tipText();
        return l;
    }
    // how many pixels of the picture have this colour
    static int pixelsOf(MapCanvas *c, const QColor &want)
    {
        const QImage im = c->picture().toImage();
        int n = 0;
        for (int y = 0; y < im.height(); ++y)
            for (int x = 0; x < im.width(); ++x) {
                const QColor p = im.pixelColor(x, y);
                n += qAbs(p.red() - want.red()) + qAbs(p.green() - want.green()) + qAbs(p.blue() - want.blue()) <= 12;
            }
        return n;
    }

    void open()
    {
        m_app.start(m_dir.path());
        m_app.mw->resize(SS(1024, 689));       // start() takes pixels: at 200 % the panes would begin squeezed and stay so
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("bittorrent")));
        m_tab = page()->tab(Net::BitTorrent);
        QTRY_VERIFY(m_tab->panes());
        m_ring = m_tab->findChild<MapCanvas *>(QStringLiteral("mapRing_bittorrent"));
        m_buckets = m_tab->findChild<MapCanvas *>(QStringLiteral("mapBuckets_bittorrent"));
        m_messages = m_tab->findChild<MapCanvas *>(QStringLiteral("mapMessages_bittorrent"));
        m_lookups = m_tab->findChild<MxListView *>(QStringLiteral("mapLookups_bittorrent"));
        QVERIFY(m_ring && m_buckets && m_messages && m_lookups);
        QTRY_VERIFY(m_tab->findChild<QSplitter *>(QStringLiteral("mapPanes_bittorrent"))->isVisible());
    }

private slots:
    void initTestCase() { open(); }
    void cleanupTestCase() { m_app.stop(); }

    // the columns of the list, whole texts: a node, a node the user added, a tracker
    void theList()
    {
        maptest::FixedClock wall(kWall);
        const ProbeColors probe(m_app.core->settings());
        m_tab->showMap(testMap(), {});
        const ServerModel *l = m_tab->model();
        QStringList titles;
        for (int i = 0; i < l->columnCount(); ++i) titles << l->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString();
        QCOMPARE(titles, (QStringList{QStringLiteral("Name or ID"), QStringLiteral("Address"), QStringLiteral("Kind"), QStringLiteral("Shared Bits"),
                                      QStringLiteral("Seen For"), QStringLiteral("State")}));
        const QString newer = QStringLiteral("198.51.100.5:1024");
        QCOMPARE(cell(newer, QStringLiteral("Name or ID")), QString::fromLatin1(id20("f8c1").toHex()).toUpper());
        QCOMPARE(cell(newer, QStringLiteral("Address")), newer);
        QCOMPARE(cell(newer, QStringLiteral("Kind")), QStringLiteral("DHT node"));
        QCOMPARE(cell(newer, QStringLiteral("Shared Bits")), QStringLiteral("4"));
        QCOMPARE(cell(newer, QStringLiteral("Seen For")), fmt::etaText(125));
        QCOMPARE(cell(newer, QStringLiteral("State")), QStringLiteral("In use"));
        QCOMPARE(cell(QStringLiteral("198.51.100.4:6881"), QStringLiteral("Shared Bits")), QStringLiteral("0"));
        QCOMPARE(cell(QStringLiteral("203.0.113.9:6881"), QStringLiteral("Shared Bits")), QStringLiteral("7"));
        // the node the user added is one row, with what the map knows of it
        QCOMPARE(cell(kAdded, QStringLiteral("Kind")), QStringLiteral("DHT node (added)"));
        QCOMPARE(cell(kAdded, QStringLiteral("Seen For")), fmt::etaText(16 * 60));
        const QString tracker = QStringLiteral("udp://tracker.example.org:6969/announce");
        QCOMPARE(cell(tracker, QStringLiteral("Kind")), QStringLiteral("Tracker"));
        QCOMPARE(cell(tracker, QStringLiteral("Seen For")), QString());
        QCOMPARE(l->rowCount(), int(m_app.core->network()->servers(Net::BitTorrent).size()) + 5 - 1);
        // a node's row has the colour of its look: old, newer
        QCOMPARE(l->indexOf(QStringLiteral("198.51.100.4:6881")).data(Qt::ForegroundRole).value<QColor>().name(), QStringLiteral("#11ee22"));
        QCOMPARE(l->indexOf(newer).data(Qt::ForegroundRole).value<QColor>().name(), QStringLiteral("#2244ee"));
        // the header: what the DHT keeps here for others
        QVERIFY2(m_tab->stateText().contains(QCoreApplication::translate("NetworkMaps", "keeps the peers of %n torrent(s) of others", nullptr, 5)), qPrintable(m_tab->stateText()));
        m_tab->showMap(makeMap(twoTables(), someNodes(), {}, 0), {});
        QVERIFY2(!m_tab->stateText().contains(QStringLiteral("noted here")), qPrintable(m_tab->stateText()));
    }

    // [maps-3] every node on the ring has the look of its age, every lookup a square; the legend says the same; the pixels
    void eachNodeHasTheLookOfItsAge()
    {
        maptest::FixedClock wall(kWall);
        const QHash<QString, Look> want{{QStringLiteral("198.51.100.4:6881"), {c::MapGood, Shape::Full}},
                                        {QStringLiteral("198.51.100.5:1024"), {c::MapKnown, Shape::Ring}},
                                        {kAdded, {c::MapGood, Shape::Full}},
                                        {QStringLiteral("203.0.113.9:6881"), {c::MapKnown, Shape::Ring}}};
        const ProbeColors probe(m_app.core->settings());
        m_tab->showMap(testMap(), {});
        QCOMPARE(maptest::nodes(m_ring).size(), want.size());          // the nodes of the shown table, each once
        for (auto i = want.cbegin(); i != want.cend(); ++i) {
            const MapHit *h = maptest::markOf(m_ring, i.key());
            QVERIFY2(h, qPrintable(i.key() + QLatin1String(" is not drawn")));
            QVERIFY2(h->look == i.value(), qPrintable(i.key() + QLatin1String(": ") + maptest::lookName(h->look)));
        }
        QVERIFY(!maptest::markOf(m_ring, QStringLiteral("[2001:db8::7]:6881")));   // of the other table
        int targets = 0, you = 0;
        for (const MapHit &h : maptest::marks(m_ring)) {
            targets += h.look == Look{c::MapTarget, Shape::SquareRing};
            you += h.look == Look{c::MapYou, Shape::Full};
        }
        QCOMPARE(targets, 3);
        QCOMPARE(you, 1);
        const QString lies = maptest::legendLies(m_ring, paneOf(m_ring), {}, {QStringLiteral("colors/mapYou Full")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        int checked = 0;
        QString wrong = maptest::pixelsLie(m_ring, &checked);
        QVERIFY2(wrong.isEmpty() && checked >= 3, qPrintable(wrong + QString::number(checked)));
        // the closer the ID, the nearer the middle
        const QPointF mid = QRectF(QPointF(0, 0), QSizeF(m_ring->contentsRect().size())).center();
        const auto from = [&](const QString &id) { return QLineF(mid, maptest::markOf(m_ring, id)->area.center()).length(); };
        QVERIFY(from(QStringLiteral("198.51.100.4:6881")) > from(QStringLiteral("198.51.100.5:1024")));
        QVERIFY(from(QStringLiteral("198.51.100.5:1024")) > from(kAdded));
        QVERIFY(from(kAdded) > from(QStringLiteral("203.0.113.9:6881")));
        // the buckets: in use and spare, the legend and the pixels
        const QString bucketLies = maptest::legendLies(m_buckets, paneOf(m_buckets));
        QVERIFY2(bucketLies.isEmpty(), qPrintable(bucketLies));
        int inUse = 0, spare = 0;               // buckets with nodes in use (4), buckets with spare ones (2)
        for (const MapHit &h : maptest::marks(m_buckets)) {
            inUse += h.look == Look{c::MapGood, Shape::Square};
            spare += h.look == Look{c::MapKnown, Shape::Square};
        }
        QCOMPARE(inUse, 4);
        QCOMPARE(spare, 2);
        QCOMPARE(maptest::marks(m_buckets).size(), 4 + 2);
        wrong = maptest::pixelsLie(m_buckets, &checked);
        QVERIFY2(wrong.isEmpty() && checked >= 4, qPrintable(wrong + QString::number(checked)));
    }

    // [maps-3] the lines of the messages: the legend names a colour for each kind, and each colour is in the picture
    void theMessagesOfTheLastHour()
    {
        const ProbeColors probe(m_app.core->settings());
        m_tab->showMap(testMap(), messages(20));
        const QList<QPair<QString, QString>> want{{QString(c::MapFound), QStringLiteral("find peers")}, {QString(c::MapKnown), QStringLiteral("find node")},
                                                  {QString(c::MapGood), QStringLiteral("announce")}, {QString(c::MapIdle), QStringLiteral("ping")}};
        QList<QPair<QString, QString>> legend;
        for (const LegendEntry &e : paneOf(m_messages)->legend()) legend << qMakePair(e.colorKey, e.text);
        QCOMPARE(legend, want);
        for (const auto &k : want) QVERIFY2(pixelsOf(m_messages, color(k.first)) > 5, qPrintable(k.second));
        // per minute: 20 to 24 in 10 s is about 130 a minute, the top of the axis is a round number above it
        const QStringList t = tips(m_messages);
        QVERIFY(std::any_of(t.cbegin(), t.cend(), [](const QString &s) { return s.startsWith(QLatin1String("What other nodes asked this computer\nreceived per minute\nfind peers: ")); }));
        // [maps-618] F-14 the numbers of the last minute are the chart's accessible description too
        QVERIFY2(m_messages->accessibleDescription() == t.join(QLatin1Char('\n')), qPrintable(m_messages->accessibleDescription()));
        m_tab->showMap(testMap(), {});
        for (const auto &k : want) QCOMPARE(pixelsOf(m_messages, color(k.first)), 0);   // no history: no line
    }

    void theTwoTables()
    {
        maptest::FixedClock wall(kWall);
        m_tab->showMap(testMap(), {});
        QVERIFY(tableButton(0) && tableButton(1) && !tableButton(2));
        QCOMPARE(tableButton(0)->text(), QStringLiteral("IPv4"));
        QCOMPARE(tableButton(1)->text(), QStringLiteral("IPv6"));
        QCOMPARE(tableButton(1)->toolTip(), QStringLiteral("Show the DHT nodes known through this computer's address [2001:db8::1]:6881"));
        QVERIFY(tableButton(0)->isChecked() && !tableButton(1)->isChecked());   // the one with the most nodes
        QCOMPARE(runs()->rowCount(), 3);
        tableButton(1)->click();
        QVERIFY(!tableButton(0)->isChecked() && tableButton(1)->isChecked());
        QCOMPARE(maptest::nodes(m_ring).size(), 1);
        QVERIFY(maptest::markOf(m_ring, QStringLiteral("[2001:db8::7]:6881")));
        QCOMPARE(runs()->rowCount(), 1);
        tableButton(1)->click();               // pressed again: it stays
        QVERIFY(tableButton(1)->isChecked());
        // a row of the other table brings its picture
        m_tab->selectNode(QStringLiteral("198.51.100.5:1024"));
        QVERIFY(tableButton(0)->isChecked());
        QVERIFY(maptest::markOf(m_ring, QStringLiteral("198.51.100.5:1024")));
        QCOMPARE(m_ring->selected(), QStringLiteral("198.51.100.5:1024"));
        m_tab->selectNode(QString());
        // with one table there is nothing to choose; a table no node was reached through is no choice either
        QList<TTable> one = twoTables();
        one.removeLast();
        m_tab->showMap(makeMap(one, someNodes().mid(0, 4), {}), {});
        QVERIFY(!tableButton(0));
        QList<TTable> silent = twoTables();
        silent[1].inUse = {0, 0, 0, 0, 0, 0, 0, 0};
        m_tab->showMap(makeMap(silent, someNodes().mid(0, 4), {}), {});
        QVERIFY(!tableButton(0));
    }

    // [maps-3] C2: "4 of 12 shown" counts the nodes of the table on the screen, not those of both tables
    void eachTableCountsItsOwnNodes()
    {
        maptest::FixedClock wall(kWall);
        QList<TTable> t = twoTables();
        t[0].inUse = {1, 0, 0, 0, 1, 1, 0, 9};          // 12 in use, 4 of them in the map
        NetworkMap m = makeMap(t, someNodes(), {});
        m.nodesLeftOut = 8;
        m_tab->showMap(m, {});
        QVERIFY(tableButton(0)->isChecked());
        QVERIFY2(maptest::textsDrawn(m_ring).contains(QStringLiteral("4 of 12 shown")), qPrintable(maptest::textsDrawn(m_ring).join(QLatin1String(" | "))));
        tableButton(1)->click();                         // the other one has its one node: nothing left out there
        for (const QString &w : maptest::textsDrawn(m_ring)) QVERIFY2(!w.contains(QLatin1String(" shown")), qPrintable(w));
        tableButton(0)->click();
    }

    // [maps-3] B: a node turns old after 15 min by the clock alone: the tick draws it, without a new map, and not while
    // paused
    void theAgeFollowsTheClock()
    {
        maptest::FixedClock wall(kWall);
        m_tab->showMap(testMap(), {});
        const QString newer = QStringLiteral("198.51.100.5:1024");      // seen for 125 s
        const QString lie = maptest::clockLies(m_tab, kWall, kWall + 15 * 60000, [&] { return maptest::lookName(maptest::markOf(m_ring, newer)->look); });
        QVERIFY2(lie.isEmpty(), qPrintable(lie));
        QCOMPARE(maptest::markOf(m_ring, newer)->look, (Look{c::MapGood, Shape::Full}));
    }

    // the tool tip of each bucket, whole texts with their plurals
    void bucketsSayTheirNumbers()
    {
        QList<TTable> t = twoTables();
        t[0].inUse = {3, 0, 1};
        t[0].spare = {2, 1, 0};
        m_tab->showMap(makeMap(t, {}, {}), {});
        QStringList bucketTips;
        for (const MapHit &h : m_buckets->hits())
            if (!h.look.isMark()) bucketTips << h.tipText();
        QCOMPARE(bucketTips.size(), 3);
        // the English plural forms come with octomx_en.qm, which every program of the interface loads first (also the tests:
        // translation.cpp, installEnglishPlurals), whatever the language of the machine
        const auto places = [](int inUse, int room) { return plural("%1 of %n place(s) in use", room).arg(inUse); };
        QCOMPARE(bucketTips.at(0), QStringLiteral("Bits shared with your ID: 0\n") + places(3, 128) + QStringLiteral("\nSpare nodes: 2"));
        QCOMPARE(bucketTips.at(1), QStringLiteral("Bits shared with your ID: 1\n") + places(0, 64) + QStringLiteral("\nSpare nodes: 1"));
        QCOMPARE(bucketTips.at(2), QStringLiteral("Bits shared with your ID: 2 or more\n") + places(1, 32) + QStringLiteral("\nSpare nodes: 0"));
        QCOMPARE(places(3, 128), QStringLiteral("3 of 128 places in use"));
        QCOMPARE(plural("%1 of %n place(s) in use", 1).arg(1), QStringLiteral("1 of 1 place in use"));
    }

    // [maps-3] the lookups: whole cells, a number that stays while the lookup runs, rows kept by their id (no reset)
    void lookupsKeepTheirNumbers()
    {
        maptest::FixedClock wall(kWall);
        m_tab->showMap(testMap(), {});
        const QString mine = QStringLiteral("Harbour at Dawn"), other = QString::fromLatin1(id20("cd01").toHex()).toUpper();
        QStringList titles;
        for (int i = 0; i < runs()->columnCount(); ++i) titles << runs()->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString();
        QCOMPARE(titles, (QStringList{QStringLiteral("No."), QStringLiteral("Kind"), QStringLiteral("For"), QStringLiteral("Waiting"), QStringLiteral("Answers"),
                                      QStringLiteral("Timeouts"), QStringLiteral("Left")}));
        QCOMPARE(lookupCell(mine, QStringLiteral("No.")), QStringLiteral("1"));
        QCOMPARE(lookupCell(mine, QStringLiteral("Kind")), QStringLiteral("Find peers"));
        QCOMPARE(lookupCell(mine, QStringLiteral("Waiting")), QStringLiteral("3"));
        QCOMPARE(lookupCell(mine, QStringLiteral("Answers")), QStringLiteral("41"));
        QCOMPARE(lookupCell(mine, QStringLiteral("Timeouts")), QStringLiteral("6"));
        QCOMPARE(lookupCell(mine, QStringLiteral("Left")), QStringLiteral("12"));
        QCOMPARE(lookupCell(QStringLiteral("nodes near your ID"), QStringLiteral("Kind")), QStringLiteral("Refresh"));
        QCOMPARE(lookupCell(other, QStringLiteral("No.")), QStringLiteral("3"));
        QCOMPARE(paneOf(m_lookups)->caption(), QStringLiteral("DHT lookups running now (3 of 7)"));
        // the same number at the lookup's place in the picture
        QVERIFY2(tips(m_ring).contains(QStringLiteral("Lookup 3: Find peers, ") + other), qPrintable(tips(m_ring).join(QLatin1Char('|'))));
        // the first one ends, the last is chosen: the others keep their numbers and their rows
        m_lookups->selectRow(m_lookups->model()->index(2, 0));
        QSignalSpy reset(runs(), &QAbstractItemModel::modelReset);
        QList<TLookup> less = someLookups();
        less.removeFirst();
        less[1].waiting = 9;
        m_tab->showMap(makeMap(twoTables(), someNodes(), less, 5), {});
        QCOMPARE(runs()->rowCount(), 2);
        QCOMPARE(lookupCell(other, QStringLiteral("No.")), QStringLiteral("3"));
        QCOMPARE(lookupCell(other, QStringLiteral("Waiting")), QStringLiteral("9"));   // a change of the lookup is in its row
        QCOMPARE(m_lookups->selectedSourceRows().size(), 1);
        QCOMPARE(m_lookups->selectedSourceRows().first().siblingAtColumn(2).data().toString(), other);
        QCOMPARE(reset.count(), 0);
        // a new one takes the first free number
        less.prepend({0, btmap::RunKind::FindPeers, id20("ee"), QStringLiteral("Garden Tour"), kWall, 1, 0, 0, 8});
        m_tab->showMap(makeMap(twoTables(), someNodes(), less, 5), {});
        QCOMPARE(lookupCell(QStringLiteral("Garden Tour"), QStringLiteral("No.")), QStringLiteral("1"));
        QCOMPARE(lookupCell(other, QStringLiteral("No.")), QStringLiteral("3"));
        QCOMPARE(reset.count(), 0);
        // an own torrent's lookup in the colour of what works
        int row = -1;
        for (int r = 0; r < runs()->rowCount(); ++r)
            if (runs()->index(r, 2).data().toString() == QLatin1String("Garden Tour")) row = r;
        QCOMPARE(runs()->index(row, 0).data(Qt::ForegroundRole).value<QColor>(), color(c::MapGood));
        m_lookups->clearSelection();
        // all of them in the list: the caption says how many
        TTable all = twoTables().first();
        all.moreRunning = 0;
        m_tab->showMap(makeMap({all}, {}, someLookups().mid(0, 3)), {});
        QCOMPARE(paneOf(m_lookups)->caption(), QStringLiteral("DHT lookups running now (3)"));
    }

    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(m_tab, mapIdOf(Net::BitTorrent), m_app.core->network());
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
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::BitTorrent)), m_app.core->network()->mapHistory(mapIdOf(Net::BitTorrent)));   // the demo core's data
        const QString lies = maptest::numericSortLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::BitTorrent)), m_app.core->network()->mapHistory(mapIdOf(Net::BitTorrent)));   // the demo core's data
        const QString lies = maptest::labelsCutLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::BitTorrent)), m_app.core->network()->mapHistory(mapIdOf(Net::BitTorrent)));   // the demo core's data
        const QString lies = maptest::numbersFitLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::BitTorrent)), m_app.core->network()->mapHistory(mapIdOf(Net::BitTorrent)));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), m_tab, {QStringLiteral("You"), QStringLiteral("Tracker"), QStringLiteral("DHT node"), QStringLiteral("Bootstrap router"), QStringLiteral("In use")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::BitTorrent)), m_app.core->network()->mapHistory(mapIdOf(Net::BitTorrent)));   // the demo core's data
        const QString lies = maptest::longNumbersLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::BitTorrent)), m_app.core->network()->mapHistory(mapIdOf(Net::BitTorrent)));   // the demo core's data
        const QString lies = maptest::textsCutLies(m_tab);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-2 the Forget of the search history takes the words of the searches off the tab, paused or not, on
    // the screen or not (maptest::forgetLies, on the runs of the demo core)
    void forgetInOneForm()
    {
        QStringList words;
        const NetworkMap demoMap = m_app.core->network()->networkMap(mapIdOf(Net::BitTorrent));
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
        const NetworkMap m = s->networkMap(mapIdOf(Net::BitTorrent));
        m_tab->showMap(m, s->mapHistory(mapIdOf(Net::BitTorrent)));
        // [maps-3] also the trackers and routers of the list, by their whole address and by their host alone
        QStringList secrets = maptest::addressesOf(m);
        for (const ServerEntry &e : s->servers(Net::BitTorrent)) {
            secrets << e.address;
            if (const QString host = QUrl(e.address).host(); !host.isEmpty()) secrets << host;
        }
        QVERIFY(secrets.contains(QStringLiteral("tracker.example.org")));
        // [maps-618] review C: the names of the user's torrents that lookups look for
        for (const MapRun &r : m.runs)
            if (!r.subject.isEmpty()) secrets << r.subject;
        QVERIFY(secrets.contains(QStringLiteral("Night Market Walk")));
        const QString lies = maptest::hiddenLies(page(), m_tab, secrets);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] review C (the owner's decision): under Hide Addresses a lookup for one of the user's torrents says "your
    // torrent" for its name, in the list and in the picture; a lookup of no named torrent keeps its target, hidden
    void ownTorrentNamesHidden()
    {
        struct Shown {
            NetworksPage *page;
            ~Shown() { page->setAddressesHidden(false); }
        } shownAgain{page()};
        NetworkService *s = m_app.core->network();
        const NetworkMap m = s->networkMap(mapIdOf(Net::BitTorrent));
        m_tab->showMap(m, s->mapHistory(mapIdOf(Net::BitTorrent)));
        const auto forColumn = [this] {
            QStringList l;
            for (int r = 0; r < runs()->rowCount(); ++r) l << runs()->index(r, 2).data().toString();
            return l;
        };
        const QStringList shown = forColumn();
        QVERIFY(shown.contains(QStringLiteral("Night Market Walk")));
        int named = 0;                                     // the rows of the table on the screen that name a torrent
        for (const QString &cell : shown)
            named += std::any_of(m.runs.cbegin(), m.runs.cend(), [&cell](const MapRun &r) { return !r.subject.isEmpty() && r.subject == cell; }) ? 1 : 0;
        QVERIFY(named >= 3);
        page()->setAddressesHidden(true);
        const QStringList hidden = forColumn();
        QCOMPARE(int(hidden.count(QStringLiteral("your torrent"))), named);
        QVERIFY2(hidden.contains(QCoreApplication::translate("QObject", "hidden")), qPrintable(hidden.join(QStringLiteral(", "))));
        QStringList tips;
        for (const MapHit &h : m_ring->hits()) tips << h.tipText();
        QVERIFY(tips.join(QLatin1Char('\n')).contains(QStringLiteral("your torrent")));
    }

    void hiddenAddresses()
    {
        maptest::FixedClock wall(kWall);
        struct Shown {                         // addresses shown again also when a check fails
            NetworksPage *page;
            ~Shown() { page->setAddressesHidden(false); }
        } shownAgain{page()};
        const NetworkMap m = testMap();
        m_tab->showMap(m, {});
        QStringList secrets;
        for (const MapNode &n : m.nodes) secrets << n.address << QString::fromLatin1(nodeIdOf(n).toHex()).left(12);
        for (const TTable &t : twoTables()) secrets << t.key;
        secrets << QString::fromLatin1(twoTables().first().ownId.toHex()).left(12);   // "You" of the table shown
        secrets << QString::fromLatin1(id20("cd01").toHex()).left(12);   // what a lookup of another looks for
        const auto shown = [&] {
            QString all;
            for (MapCanvas *x : {m_ring, m_buckets, m_messages}) all += tips(x).join(QLatin1Char('\n'));
            for (int i = 0; tableButton(i); ++i) all += tableButton(i)->toolTip() + QLatin1Char('\n');
            for (QAbstractItemModel *x : {static_cast<QAbstractItemModel *>(m_tab->model()), runs()})
                for (int r = 0; r < x->rowCount(); ++r)
                    for (int col = 0; col < x->columnCount(); ++col)
                        // the name of what the user added is what they typed
                        if (x != m_tab->model() || col != 0 || !m_tab->model()->rowAt(m_tab->model()->index(r, 0)).hasServer)
                            all += x->index(r, col).data().toString() + QLatin1Char('\n');
            return all.toLower();
        };
        for (const QString &s : std::as_const(secrets)) QVERIFY2(shown().contains(s.toLower()), qPrintable(s));
        page()->setAddressesHidden(true);
        m_tab->showMap(m, {});                 // (the tab draws again with the core's map)
        const QString text = shown();
        for (const QString &s : std::as_const(secrets)) QVERIFY2(!text.contains(s.toLower()), qPrintable(s));
        QMenu *menu = menuOf(QStringLiteral("198.51.100.5:1024"));
        QVERIFY(menu);
        QAction *copy = entry(menu, QStringLiteral("Copy ID"));
        QVERIFY(copy && !copy->isEnabled());
        uib::closeMenus();
        page()->setAddressesHidden(false);
        m_tab->showMap(m, {});
        QVERIFY(shown().contains(secrets.first().toLower()));
    }

    // [maps-review] Pause, then Hide Addresses (the page's switch, as the menu does it): the tool tips of the buttons
    // of the tables name this computer's own address; they must be hidden on the paused tab too
    void reviewTableTipsHiddenWhilePaused()
    {
        struct Shown {
            NetworksPage *page;
            ~Shown() { page->setAddressesHidden(false); }
        } shownAgain{page()};
        m_tab->showMap(testMap(), {});
        QVERIFY(tableButton(0) && tableButton(0)->toolTip().contains(QStringLiteral("192.0.2.1")));
        auto *b = m_tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_bittorrent"));
        QVERIFY(b);
        b->click();
        page()->setAddressesHidden(true);
        const QString tip = tableButton(0)->toolTip();
        b->click();
        QVERIFY2(!tip.contains(QStringLiteral("192.0.2.1")), qPrintable(tip));
    }

    // [maps-review] Hide Addresses on a live tab whose map does not change: the list of lookups ("For": the ID another
    // looks for) must be painted again, or the old words stay on the screen. [maps-618] F-7: the demo core's map has a
    // lookup that shows an ID (a seed of the library has no name), so the row always runs
    void reviewLookupsRepaintOnHide()
    {
        struct Shown {
            NetworksPage *page;
            ~Shown() { page->setAddressesHidden(false); }
        } shownAgain{page()};
        m_tab->showMap(m_app.core->network()->networkMap(mapIdOf(Net::BitTorrent)), m_app.core->network()->mapHistory(mapIdOf(Net::BitTorrent)));
        QTest::qWait(50);
        QStringList before;
        for (int r = 0; r < runs()->rowCount(); ++r) before << runs()->index(r, 2).data().toString();
        struct Count : QObject {
            int paints = 0;
            bool eventFilter(QObject *, QEvent *e) override { paints += e->type() == QEvent::Paint; return false; }
        } count;
        m_lookups->viewport()->installEventFilter(&count);
        page()->setAddressesHidden(true);
        QTest::qWait(100);
        m_lookups->viewport()->removeEventFilter(&count);
        QStringList after;
        for (int r = 0; r < runs()->rowCount(); ++r) after << runs()->index(r, 2).data().toString();
        static const QRegularExpression hex(QStringLiteral("^[0-9A-F]{40}$"));
        QVERIFY2(std::any_of(before.cbegin(), before.cend(), [](const QString &s) { return hex.match(s).hasMatch(); }), qPrintable(before.join(QStringLiteral(", "))));
        QVERIFY(before != after);
        QVERIFY2(count.paints > 0, qPrintable(QStringLiteral("no paint; the screen still shows: ") + before.join(QStringLiteral(", "))));
    }

    void copyId()
    {
        m_tab->showMap(testMap(), {});
        QMenu *menu = menuOf(QStringLiteral("198.51.100.5:1024"));
        QVERIFY(menu);
        QAction *copy = entry(menu, QStringLiteral("Copy ID"));
        QVERIFY(copy && copy->isEnabled());
        copy->trigger();
        QCOMPARE(QGuiApplication::clipboard()->text(), QString::fromLatin1(id20("f8c1").toHex()));
        uib::closeMenus();
    }

    // [maps-3] no DHT: no picture; [maps-618] the view's hint "The DHT is off." on the ring and the buckets (the messages
    // still count what came before), under the frame's sentence, which is on every canvas
    void theFrameAndNoDht()
    {
        NetworkView *v = m_tab->view();
        const QString off = QCoreApplication::translate("NetworkMaps", "The DHT is off.");
        m_tab->showMap({}, {});
        for (MapCanvas *x : {m_ring, m_buckets}) {
            QVERIFY(x->hits().isEmpty());
            QCOMPARE(x->message(), off);
        }
        // [maps-3] no history yet: the chart of messages says when its numbers come
        QCOMPARE(m_messages->message(), QCoreApplication::translate("NetworkMaps", "The first numbers come a few seconds after the start."));
        QCOMPARE(runs()->rowCount(), 0);
        QVERIFY(!tableButton(0));
        v->showFrame(QStringLiteral("BitTorrent is switched off."));
        for (MapCanvas *x : {m_ring, m_buckets, m_messages}) QCOMPARE(x->message(), QStringLiteral("BitTorrent is switched off."));
        v->showFrame(QString());
        for (MapCanvas *x : {m_ring, m_buckets}) QCOMPARE(x->message(), off);
        // a DHT that has just started: a table without nodes is drawn, "You" in the middle, and no hint
        m_tab->showMap(makeMap({{QStringLiteral("192.0.2.1:6881"), false, id20("aa"), {}, {}, 0}}, {}, {}), {});
        for (MapCanvas *x : {m_ring, m_buckets}) QCOMPARE(x->message(), QString());
        QCOMPARE(maptest::marks(m_ring).size(), 1);
        QCOMPARE(maptest::marks(m_ring).first().look, (Look{c::MapYou, Shape::Full}));
        QVERIFY(tips(m_ring).contains(QStringLiteral("You, with the ID ") + QString::fromLatin1(id20("aa").toHex()).toUpper()));
        v->showFrame(QStringLiteral("BitTorrent is switched off."));
        for (MapCanvas *x : {m_ring, m_buckets, m_messages}) QCOMPARE(x->message(), QStringLiteral("BitTorrent is switched off."));
        m_ring->hits();
        const int draws = m_ring->draws();
        v->showFrame(QStringLiteral("BitTorrent is switched off."));   // the same sentence again draws nothing
        m_ring->hits();
        QCOMPARE(m_ring->draws(), draws);
        v->showFrame(QString());
        for (MapCanvas *x : {m_ring, m_buckets}) QCOMPARE(x->message(), QString());
        QCOMPARE(m_messages->message(), QCoreApplication::translate("NetworkMaps", "The first numbers come a few seconds after the start."));
        // switched off: the sentence of the tab
        m_app.core->network()->setEnabled(Net::BitTorrent, false);
        m_tab->redraw();
        QCOMPARE(m_ring->message(), QStringLiteral("BitTorrent is switched off."));
        m_app.core->network()->setEnabled(Net::BitTorrent, true);
        m_tab->redraw();
        QCOMPARE(m_ring->message(), QString());
    }

    // [maps-3] M5: the same map again draws nothing; a changed one draws; redraw() (Hide Addresses) draws again
    void anUnchangedMapIsNotDrawnAgain()
    {
        maptest::FixedClock wall(kWall);
        NetworkMap m = testMap();
        m_tab->showMap(m, {});
        for (MapCanvas *x : {m_ring, m_buckets, m_messages}) x->hits();
        const int ring = m_ring->draws(), buckets = m_buckets->draws(), messages = m_messages->draws();
        m.taken += 1000;
        m_tab->showMap(m, {});
        for (MapCanvas *x : {m_ring, m_buckets, m_messages}) x->hits();
        QCOMPARE(m_ring->draws(), ring);
        QCOMPARE(m_buckets->draws(), buckets);
        QCOMPARE(m_messages->draws(), messages);
        QList<TNode> nodes = someNodes();
        nodes.removeAt(1);                     // a node went
        m_tab->showMap(makeMap(twoTables(), nodes, someLookups(), 5), {});
        m_ring->hits();
        QCOMPARE(m_ring->draws(), ring + 1);
        m_tab->redraw();
        m_ring->hits();
        QCOMPARE(m_ring->draws(), ring + 2);
    }

    // [maps-3] the one clock: "Seen for" and the age of a node on the wall clock, and on the moment of Pause while paused
    // [maps-618] (the new rule: not the time of the map, which is older); Pause draws every picture once, then nothing
    void pauseFreezesTheClock()
    {
        maptest::FixedClock wall(kWall - 30000);
        NetworkMap m = testMap();
        m.taken = kWall - 30000;               // a map read half a minute before Pause
        m_tab->showMap(m, {});
        wall.set(kWall);
        const QString newer = QStringLiteral("198.51.100.5:1024");
        QCOMPARE(cell(newer, QStringLiteral("Seen For")), fmt::etaText(125));
        auto *pause = m_tab->findChild<QPushButton *>(QStringLiteral("btnMapPause_bittorrent"));
        QVERIFY(pause && pause->isVisible());
        m_ring->hits();
        const int ring = m_ring->draws(), buckets = m_buckets->draws();
        pause->click();
        QVERIFY(m_tab->isPaused());
        QCOMPARE(m_tab->view()->now(), kWall);
        m_ring->hits();
        m_buckets->hits();
        QCOMPARE(m_ring->draws(), ring + 1);   // the pictures show the same frozen instant as the list
        QCOMPARE(m_buckets->draws(), buckets + 1);
        emit m_app.core->network()->networkMapChanged(mapIdOf(Net::BitTorrent));
        m_ring->hits();
        QCOMPARE(m_ring->draws(), ring + 1);   // paused: nothing new is drawn
        wall.set(kWall + 20 * 60000);          // 20 minutes later: still the moment of Pause
        QCOMPARE(cell(newer, QStringLiteral("Seen For")), fmt::etaText(125));
        QCOMPARE(maptest::markOf(m_ring, newer)->look, (Look{c::MapKnown, Shape::Ring}));
        pause->click();                        // (the tab shows the core's map again: this one once more)
        m_tab->showMap(m, {});
        QCOMPARE(cell(newer, QStringLiteral("Seen For")), fmt::etaText(125 + 20 * 60));
        m_tab->view()->redraw();               // drawn now: seen for over 15 minutes
        QCOMPARE(maptest::markOf(m_ring, newer)->look, (Look{c::MapGood, Shape::Full}));
        QVERIFY(m_tab->view()->ageTickRunning());
    }

    // [maps-3] the panes are named by the one scheme, the splitters start from their design shares and keep the user's
    void namesAndSplitters()
    {
        const QStringList names{QStringLiteral("mapPanes_bittorrent"), QStringLiteral("mapPanesDown_bittorrent"), QStringLiteral("mapPanesTop_bittorrent")};
        QList<QSplitter *> s;
        for (const QString &n : names) {
            s << m_tab->findChild<QSplitter *>(n);
            QVERIFY2(s.last() && s.last()->isVisible(), qPrintable(n));
        }
        const auto share = [](QSplitter *x) { return qRound(100.0 * x->sizes().at(0) / (x->sizes().at(0) + x->sizes().at(1))); };
        const QList<int> design{30, 65, 45};   // the ring; buckets and messages over the lookups; the buckets
        for (int i = 0; i < 3; ++i) QVERIFY2(qAbs(share(s.at(i)) - design.at(i)) <= 3, qPrintable(names.at(i) + QLatin1Char(' ') + QString::number(share(s.at(i)))));
        QSplitter *down = s.at(1);
        const QList<int> before = down->sizes();
        const int all = before.at(0) + before.at(1);
        down->setSizes({all / 2, all - all / 2});
        emit down->splitterMoved(all / 2, 1);
        const QString key = keys::ui::splitterKey(names.at(1));
        QCOMPARE(m_app.core->settings()->value(key).toByteArray(), down->saveState());
        down->setSizes(before);                // as it was, and nothing kept: the next window starts from the design sizes
        m_app.core->settings()->resetToDefaults(key);
        QVERIFY(m_app.core->settings()->value(key).toByteArray().isEmpty());
    }

    void everySizeAndTheme_data()
    {
        QTest::addColumn<double>("scale");
        for (const double f : {1.25, 1.5, 2.0, 1.0}) QTest::addRow("%d %%", int(f * 100)) << f;
    }
    void everySizeAndTheme()
    {
        QFETCH(double, scale);
        // [mac-617] not a scale the program uses on this screen (maptest::scaleNotUsedHere)
        if (const QString why = maptest::scaleNotUsedHere(scale); !why.isEmpty()) QSKIP(qPrintable(why));
        m_app.stop();                          // the scale is set before there are widgets
        setUiScale(scale);
        open();
        if (QTest::currentTestFailed()) return;
        maptest::FixedClock wall(kWall);
        for (const char *theme : {"light", "dark"}) {
            m_app.core->settings()->setValue(QStringLiteral("ui/colorTheme"), QLatin1String(theme));
            for (const QSize size : {QSize(800, 600), QSize(1600, 1000), QSize(1024, 689)}) {
                m_app.mw->resize(SS(size));
                QTRY_COMPARE(m_app.mw->size(), SS(size));
                QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
                m_tab->view()->redraw();       // in the colours of this theme
                m_tab->showMap(testMap(), messages(20));
                for (MapPane *p : m_tab->findChildren<MapPane *>()) {
                    const QString where = QStringLiteral("%1, %2 px: %3").arg(QLatin1String(theme)).arg(size.width()).arg(p->caption());
                    QVERIFY2(p->legendFits(), qPrintable(where));
                    QVERIFY2(p->fontMetrics().horizontalAdvance(p->caption()) <= p->width() - S(4), qPrintable(where));
                }
                for (MapCanvas *x : {m_ring, m_buckets}) {
                    const QString where = QStringLiteral("%1, %2 px, %3").arg(QLatin1String(theme)).arg(size.width()).arg(x->objectName());
                    const QRectF all(QPointF(0, 0), QSizeF(x->contentsRect().size()));
                    QVERIFY2(!maptest::marks(x).isEmpty(), qPrintable(where));
                    for (const MapHit &h : x->hits()) QVERIFY2(maptest::inside(all, h), qPrintable(where));
                    int checked = 0;                   // drawn in the colours of this theme
                    const QString wrong = maptest::pixelsLie(x, &checked);
                    QVERIFY2(wrong.isEmpty() && checked > 0, qPrintable(where + QLatin1String(": ") + wrong));
                }
                QCOMPARE(maptest::nodes(m_ring).size(), 4);
            }
        }
        if (scale != 1.25) {                   // [kadfit-618] the low windows (maptest::lowWindowLies), at 100, 150 and 200 %
            const QString low = maptest::lowWindowLies(m_app.mw, m_tab);
            QVERIFY2(low.isEmpty(), qPrintable(low));
        }
        setUiScale(1.0);
        m_app.stop();
        open();
    }

    // 2,000 nodes are all drawn. The time is printed; the ceiling only catches a hang, not a slow machine
    void aFullMapIsDrawn()
    {
        maptest::FixedClock wall(kWall);
        QList<TNode> nodes;
        for (int i = 0; i < kMapMaxNodes; ++i) {
            QByteArray id = id20("f0");
            for (int k = 0; k < 4; ++k) id[k + 1] = char((quint32(i) * 2654435761u) >> (24 - 8 * k));
            id[0] = char(0xf0 ^ (i % 255 + 1));
            nodes << TNode{QStringLiteral("198.51.100.%1:%2").arg(i % 250 + 1).arg(1025 + i), 0, id, kWall - (i % 2) * 20 * 60000};
        }
        m_tab->showMap(makeMap(twoTables(), nodes, someLookups()), {});
        QElapsedTimer t;
        t.start();
        QCOMPARE(maptest::nodes(m_ring).size(), kMapMaxNodes);
        qInfo("%d nodes drawn in %lld ms", kMapMaxNodes, static_cast<long long>(t.elapsed()));
        QVERIFY(t.elapsed() < 10000);
        m_tab->showMap(testMap(), {});
    }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstMapBittorrent t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_bittorrent.moc"
