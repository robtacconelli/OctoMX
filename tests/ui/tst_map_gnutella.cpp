// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Gnutella" of the Networks page (docs/designs/network-maps/gnutella.md) with the demo core: the picture
// and the list belong together, places stay, hidden addresses, sentences instead of an empty picture, and how long a large
// search takes to draw.
// [maps-3] On the common base: maps go through the tab (NetworkTab::showMap: the list and the picture), built by the few
// builders below. The look of every ultrapeer and every user who answered (marks and pixels), the legend against the
// picture, every cell of the list in full, "Connected for" on the one clock that Pause stops, the hints under the frame's
// sentence, an unchanged map that is not drawn again, the sums of the messages with gaps (tests/ui/map_test_util.h).
#include <QtCore/QRegularExpression>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>

#include "map_tab_checks.h"
#include "map_test_util.h"
#include "uib_helpers.h"
#include "mx/maps/gnutella_map.h"
#include "mx/settings_keys.h"
#include "ui/kit/fit_check.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/theme.h"
#include "ui/kit/theme_manager.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"

using namespace mx;
using namespace mx::ui;
namespace gm = mx::gnutmap;
using mx::ui::mapdraw::Look;
using mx::ui::mapdraw::Shape;

namespace {
// ------------------------------------------------------------------------------------------------ the builders
// The one place of this suite that knows the fields of the Gnutella map (mx/maps/gnutella_map.h): every map of a test is
// made here, every value of the demo's map is read here.
struct Up {                                  // an ultrapeer as a test wants it
    QString id;
    gm::Link link = gm::Link::Linked;
    QString program;
    qint64 since = 0;
    int pingMs = -1;
    bool tls = false, deflate = false, noQueries = false, pushProxy = false;
    qint64 bytesIn = 0, bytesOut = 0, messagesIn = 0, messagesOut = 0;
    gm::Table table = gm::Table::Current;
    int found = 0;
};
MapNode ultrapeer(const Up &u)
{
    MapNode n;
    n.id = n.address = u.id;
    n.name = u.program;
    gm::Node d;
    d.link = u.link;
    d.tls = u.tls;
    d.linkedSince = u.since;
    d.pingMs = u.pingMs;
    d.bytesIn = u.bytesIn;
    d.bytesOut = u.bytesOut;
    d.messagesIn = u.messagesIn;
    d.messagesOut = u.messagesOut;
    d.deflate = u.deflate;
    d.table = u.table;
    d.noQueries = u.noQueries;
    d.pushProxy = u.pushProxy;
    d.found = u.found;
    n.detail = d;
    return n;
}
MapStep answer(const QString &user, const QString &from, int hops, gm::Answer a, int files, const QString &program, const QString &address = {})
{
    MapStep s;
    s.node = user;
    s.from = from;
    s.results = files;
    gm::Step d;
    d.answer = a;
    d.hops = hops;
    d.program = program;
    d.firewalled = a == gm::Answer::Firewalled;
    d.address = address;
    s.detail = d;
    return s;
}
MapRun search(const QString &subject, const QList<MapStep> &steps, qint64 started)
{
    MapRun r;
    r.id = QStringLiteral("1");
    r.subject = subject;
    r.started = started;
    r.asked = 2;                              // the ultrapeers it went to
    r.steps = steps;
    for (MapStep &s : r.steps) {
        s.answered = started + 1500;
        r.results += s.results;
    }
    r.answered = int(steps.size());
    return r;
}
void setFigures(NetworkMap &m, int used, const QByteArray &cells, int files, int known, bool firewalled = false)
{
    gm::Figures f;
    f.tableSlots = 65536;
    f.tableSlotsUsed = used;
    f.cells = cells;
    f.files = files;
    f.known = known;
    f.wanted = 3;
    f.firewalled = firewalled;
    m.detail = f;
}
void setNoQueries(MapNode &n) { n.detail.edit<gm::Node>().noQueries = true; }
void setBytesIn(MapNode &n, qint64 bytes) { n.detail.edit<gm::Node>().bytesIn = bytes; }
// reading a map
gm::Node gnutOf(const MapNode &n) { const gm::Node *d = n.detail.get<gm::Node>(); return d ? *d : gm::Node(); }
gm::Step gnutOf(const MapStep &s) { const gm::Step *d = s.detail.get<gm::Step>(); return d ? *d : gm::Step(); }
gm::Link linkOf(const MapNode &n) { return gnutOf(n).link; }
gm::Answer answerOf(const MapStep &s) { return gnutOf(s).answer; }
int hopsOf(const MapStep &s) { return gnutOf(s).hops; }
QString programOf(const MapStep &s) { return gnutOf(s).program; }
int foundOf(const MapNode &n) { return gnutOf(n).found; }
void history(MapHistory &h, gm::Counter key, const QList<qint64> &values) { h.series.insert(int(key), values); }

// a counted text as the program says it (the plural form comes from the translation, "(s)" without one)
QString counted(const char *text, qint64 n) { return QCoreApplication::translate("NetworkMaps", text, nullptr, int(n)).arg(fmt::number(n)); }

constexpr qint64 kNow = 1'800'000'000'000;   // the fixed wall clock of a test
const QString kA = QStringLiteral("192.0.2.10:6346"), kB = QStringLiteral("192.0.2.20:6346"), kGreeting = QStringLiteral("198.51.100.30:6346"),
              kConnecting = QStringLiteral("198.51.100.40:6346"), kGone = QStringLiteral("203.0.113.50:6346"), kSix = QStringLiteral("[2001:db8::7]:6346");

// every state the picture knows: two linked, one greeting, one being connected, one gone that brought an answer; users
// of every kind of answer; one answer of an ultrapeer itself
NetworkMap testMap()
{
    NetworkMap m;
    m.id = mapIdOf(Net::Gnutella);
    m.taken = kNow;
    Up a;
    a.id = kA;
    a.program = QStringLiteral("Quillnet/1.2.2 (2022-02-25; GTK2; Linux x86_64)");
    a.since = kNow - 8040 * 1000;
    a.pingMs = 38;
    a.tls = a.deflate = a.pushProxy = true;
    a.bytesIn = 4299161;
    a.bytesOut = 217088;
    a.messagesIn = 9120;
    a.messagesOut = 611;
    a.found = 3;
    Up b;
    b.id = kB;
    b.program = QStringLiteral("Ferngate/6.0.2");
    b.since = kNow - 720 * 1000;
    b.pingMs = 121;
    b.bytesIn = 317440;
    b.bytesOut = 31744;
    b.table = gm::Table::Old;
    b.found = 1;
    Up greeting;
    greeting.id = kGreeting;
    greeting.link = gm::Link::Greeting;
    Up connecting;
    connecting.id = kConnecting;
    connecting.link = gm::Link::Connecting;
    Up six;
    six.id = kSix;
    six.program = QStringLiteral("Tidewell/5.5");
    six.since = kNow - 60 * 1000;
    m.nodes << ultrapeer(a) << ultrapeer(b) << ultrapeer(greeting) << ultrapeer(connecting) << ultrapeer(six);
    setNoQueries(m.nodes[1]);
    m.runs << search(QStringLiteral("creative commons"),
                     {answer(QStringLiteral("AAAA0001"), kA, 1, gm::Answer::Direct, 3, QStringLiteral("prog-1"), QStringLiteral("198.51.100.101:6346")),
                      answer(QStringLiteral("AAAA0002"), kA, 2, gm::Answer::Firewalled, 1, QStringLiteral("prog-2")),
                      answer(QStringLiteral("AAAA0003"), kB, 3, gm::Answer::Busy, 2, QStringLiteral("prog-3"), QStringLiteral("198.51.100.103:6346")),
                      answer(QStringLiteral("AAAA0004"), kGone, 1, gm::Answer::Direct, 5, QStringLiteral("prog-4"), QStringLiteral("198.51.100.104:6346")),
                      answer(QStringLiteral("AAAA0005"), kA, 0, gm::Answer::Direct, 4, QStringLiteral("prog-5"), QStringLiteral("192.0.2.10:6346"))},
                     kNow - 95 * 1000);
    QByteArray cells(gm::kCells, '\0');
    for (int i = 0; i < gm::kCells; i += 3) cells[i] = 1;
    cells[0] = 9;                                                       // the fullest
    setFigures(m, 1214, cells, 187, 1412);
    return m;
}
} // namespace

class TstMapGnutella : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkTab *tab() const { return page()->tab(Net::Gnutella); }
    MapCanvas *answers() const { return tab()->findChild<MapCanvas *>(QStringLiteral("mapAnswers_gnutella")); }
    MapCanvas *messages() const { return tab()->findChild<MapCanvas *>(QStringLiteral("mapMessages_gnutella")); }
    MapCanvas *table() const { return tab()->findChild<MapCanvas *>(QStringLiteral("mapTable_gnutella")); }
    static MapPane *paneOf(QWidget *c) { return qobject_cast<MapPane *>(c->parentWidget()); }
    NetworkMap demo() const { return m_app.core->network()->networkMap(mapIdOf(Net::Gnutella)); }
    MapHistory demoHistory() const { return m_app.core->network()->mapHistory(mapIdOf(Net::Gnutella)); }
    void showDemo() const { tab()->showMap(demo(), demoHistory()); }
    QString everyText() const
    {
        QStringList l{tab()->stateText()};
        for (MapCanvas *c : {answers(), messages(), table()})
            for (const MapHit &h : c->hits()) l << h.tipText();
        const ServerModel *m = tab()->model();
        for (int r = 0; r < m->rowCount(); ++r)
            for (int c = 0; c < m->columnCount(); ++c) l << m->index(r, c).data().toString();
        for (const MapPane *p : tab()->findChildren<MapPane *>()) l << p->caption();
        return l.join(QLatin1Char('\n'));
    }
    QString cell(const QString &id, const char *title) const
    {
        const ServerModel *m = tab()->model();
        for (int c = 0; c < m->columnCount(); ++c)
            if (m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString() == QLatin1String(title)) return m->indexOf(id).siblingAtColumn(c).data().toString();
        return QStringLiteral("no such column");
    }
    // the dot of a user who answered: it has no row, its tool tip begins with its program
    static const MapHit *userDot(MapCanvas *c, const QString &program)
    {
        for (const MapHit &h : c->hits())
            if (h.look.isMark() && h.look.shape != Shape::Line && h.id.isEmpty() && h.tipText().startsWith(program + QLatin1Char('\n'))) return &h;
        return nullptr;
    }
    void openTheTab()
    {
        m_app.start(m_dir.path());
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("gnutella")));
        QVERIFY(tab()->panes() && answers() && messages() && table());
    }

private slots:
    void initTestCase() { openTheTab(); }
    // every row starts from the demo's map, and leaves nothing behind
    void init() { showDemo(); }
    void cleanup()
    {
        maptest::clearProbeColors(m_app.core->settings());
        page()->setAddressesHidden(false);
        if (auto *b = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_gnutella")); b && tab()->isPaused()) b->click();
        mx::ui::mapclock::setWallForTests(0);
    }

    // every column says it in full, for every kind of row
    void theList()
    {
        maptest::FixedClock wall(kNow);
        tab()->showMap(testMap(), {});
        const ServerModel *m = tab()->model();
        QStringList titles;
        for (int i = 0; i < m->columnCount(); ++i) titles << m->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString();
        QCOMPARE(titles, (QStringList{QStringLiteral("Address"), QStringLiteral("Program"), QStringLiteral("State"), QStringLiteral("Ping"),
                                      QStringLiteral("Received"), QStringLiteral("Sent"), QStringLiteral("Link"), QStringLiteral("Search Table"),
                                      QStringLiteral("Users Found")}));
        QCOMPARE(cell(kA, "Address"), kA);
        QCOMPARE(cell(kA, "Program"), QStringLiteral("Quillnet/1.2.2 (2022-02-25; GTK2; Linux x86_64)"));
        QCOMPARE(cell(kA, "State"), QStringLiteral("Connected for ") + fmt::etaText(8040));
        QCOMPARE(cell(kA, "Ping"), QStringLiteral("38 ms"));
        QCOMPARE(cell(kA, "Received"), fmt::size(4299161));
        QCOMPARE(cell(kA, "Sent"), fmt::size(217088));
        QCOMPARE(cell(kA, "Link"), QStringLiteral("TLS, deflate"));
        QCOMPARE(cell(kA, "Search Table"), QStringLiteral("sent"));
        QCOMPARE(cell(kA, "Users Found"), QStringLiteral("3"));
        QCOMPARE(cell(kB, "State"), QStringLiteral("Connected for ") + fmt::etaText(720) + QStringLiteral(", takes no searches now"));
        QCOMPARE(cell(kB, "Received"), fmt::size(317440));
        QCOMPARE(cell(kB, "Sent"), fmt::size(31744));
        QCOMPARE(cell(kB, "Link"), QString());
        QCOMPARE(cell(kB, "Search Table"), QStringLiteral("old, sent again soon"));
        QCOMPARE(cell(kGreeting, "State"), QStringLiteral("Connected, waiting for its answer"));
        QCOMPARE(cell(kConnecting, "State"), QStringLiteral("Connecting..."));
        for (const char *title : {"Ping", "Received", "Sent", "Search Table", "Users Found"}) QCOMPARE(cell(kConnecting, title), QString());
        // a remembered one is a row, not a dot
        const QString known = QStringLiteral("192.0.2.253:6346");
        QCOMPARE(cell(known, "Program"), QStringLiteral("Quillnet/1.2.2"));
        QVERIFY(!maptest::markOf(answers(), known));
        // the header: how many it remembers
        QCOMPARE(tab()->view()->headerWords(testMap()), fmt::number(1412) + QStringLiteral(" known"));
    }

    // [maps-3] every ultrapeer and every user has the look of its state, in the marks and in the pixels; the legend
    // names what is drawn and nothing else
    void eachDotHasTheLookOfItsState()
    {
        namespace c = keys::colors;
        const QHash<gm::Answer, Look> users{{gm::Answer::Direct, {c::MapGood, Shape::Full}}, {gm::Answer::Firewalled, {c::MapWaiting, Shape::Ring}},
                                            {gm::Answer::Busy, {c::MapBusy, Shape::SquareRing}}};
        const Look linked{c::MapThey, Shape::Square}, connecting{c::MapWaiting, Shape::SquareRing}, gone{c::MapIdle, Shape::SquareRing};
        maptest::setProbeColors(m_app.core->settings());
        const NetworkMap m = testMap();
        tab()->showMap(m, {});
        for (const MapNode &n : m.nodes) {
            const MapHit *h = maptest::markOf(answers(), n.id);
            QVERIFY2(h, qPrintable(n.id + QLatin1String(" is not drawn")));
            QVERIFY2(h->look == (linkOf(n) == gm::Link::Linked ? linked : connecting), qPrintable(n.id + QLatin1String(": ") + maptest::lookName(h->look)));
        }
        const MapHit *g = maptest::markOf(answers(), kGone);
        QVERIFY2(g && g->look == gone, "the ultrapeer that brought an answer and is gone");
        int dots = 0;
        for (const MapStep &s : m.runs.first().steps) {
            const MapHit *h = userDot(answers(), programOf(s));
            if (hopsOf(s) == 0) {                                       // the ultrapeer's own: in its tool tip
                QVERIFY(!h);
                QVERIFY2(maptest::markOf(answers(), s.from)->tipText().contains(QStringLiteral("It answered the search itself: ") + counted("%1 file(s)", 4)),
                         qPrintable(maptest::markOf(answers(), s.from)->tipText()));
                continue;
            }
            ++dots;
            QVERIFY2(h, qPrintable(programOf(s) + QLatin1String(" is not drawn")));
            QVERIFY2(h->look == users.value(answerOf(s)), qPrintable(programOf(s) + QLatin1String(": ") + maptest::lookName(h->look)));
        }
        QCOMPARE(dots, 4);
        // you in the middle; the lines: to a linked ultrapeer, to one being connected, and from each to its users
        QSet<QString> centre, lines;
        for (const MapHit &h : maptest::marks(answers())) {
            if (h.look.shape == Shape::Line) lines << QString(h.look.colorKey);
            else if (h.id.isEmpty() && !h.tipText().contains(QLatin1String("Matching files"))) centre << maptest::lookName(h.look);
        }
        QCOMPARE(centre, QSet<QString>{QStringLiteral("colors/mapYou Full")});
        QCOMPARE(lines, (QSet<QString>{QString(c::MapThey), QString(c::MapWaiting), QString(c::MapGood), QString(c::MapBusy)}));
        const QString lies = maptest::legendLies(answers(), paneOf(answers()), {},
                                                 {QStringLiteral("colors/mapYou Full"), QStringLiteral("colors/mapThey Line"), QStringLiteral("colors/mapWaiting Line"),
                                                  QStringLiteral("colors/mapGood Line"), QStringLiteral("colors/mapBusy Line")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        int checked = 0;
        const QString wrong = maptest::pixelsLie(answers(), &checked);
        QVERIFY2(wrong.isEmpty() && checked >= 5, qPrintable(wrong + QStringLiteral(" (%1 checked)").arg(QString::number(checked))));
        // without a gone or a connecting one the legend still names them (it does not change with them), and nothing else
        NetworkMap only = m;
        only.nodes = {m.nodes.at(0), m.nodes.at(1)};
        only.runs.first().steps.removeAt(3);
        tab()->showMap(only, {});
        const QString notDrawn = maptest::legendLies(answers(), paneOf(answers()), {QStringLiteral("colors/mapWaiting SquareRing"), QStringLiteral("colors/mapIdle SquareRing")},
                                                     {QStringLiteral("colors/mapYou Full"), QStringLiteral("colors/mapThey Line"), QStringLiteral("colors/mapGood Line"),
                                                      QStringLiteral("colors/mapWaiting Line"), QStringLiteral("colors/mapBusy Line")});
        QVERIFY2(notDrawn.isEmpty(), qPrintable(notDrawn));
        // the bars and the table in their keys
        QCOMPARE(maptest::looksOf(paneOf(messages())), (QSet<QString>{QStringLiteral("colors/mapKnown Square"), QStringLiteral("colors/mapYou Square")}));
        QCOMPARE(maptest::looksOf(paneOf(table())), QSet<QString>{QStringLiteral("colors/mapThey Square")});
    }

    // the demo shows every state the legend can name
    void theDemo()
    {
        const NetworkMap m = demo();
        QSet<gm::Answer> kinds;
        int own = 0;
        for (const MapStep &s : m.runs.first().steps) {
            kinds << answerOf(s);
            own += hopsOf(s) == 0 ? 1 : 0;
        }
        QCOMPARE(kinds, (QSet<gm::Answer>{gm::Answer::Direct, gm::Answer::Firewalled, gm::Answer::Busy}));
        QVERIFY(own > 0);
        QCOMPARE(maptest::nodes(answers()).size(), m.nodes.size() + 1);   // and the one that is gone
        const QString lies = maptest::legendLies(answers(), paneOf(answers()), {}, {QStringLiteral("colors/mapYou Full"), QStringLiteral("colors/mapThey Line"),
                                                                                    QStringLiteral("colors/mapWaiting Line"), QStringLiteral("colors/mapGood Line"),
                                                                                    QStringLiteral("colors/mapBusy Line")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        for (const MapNode &n : m.nodes) QCOMPARE(cell(n.id, "Users Found"), linkOf(n) == gm::Link::Linked ? QString::number(foundOf(n)) : QString());
        QCOMPARE(paneOf(answers())->caption(), QStringLiteral("Who answered \"creative commons\": ") + counted("%1 user(s)", 74));
    }

    void clickInPictureAndList()
    {
        MapCanvas *c = answers();
        const QString id = demo().nodes.first().id;
        QTest::mouseClick(c, Qt::LeftButton, {}, (maptest::markOf(c, id)->area.center() + QPointF(c->contentsRect().topLeft())).toPoint());
        QCOMPARE(c->selected(), id);
        QCOMPARE(tab()->list()->selectedSourceRows().size(), 1);
        QCOMPARE(tab()->model()->rowAt(tab()->list()->selectedSourceRows().first()).id, id);
        const QString other = demo().nodes.at(1).id;
        tab()->list()->selectRow(tab()->list()->mapFromSource(tab()->model()->indexOf(other)));
        QCOMPARE(c->selected(), other);
        QTest::mouseClick(c, Qt::LeftButton, {}, QPoint(S(6), S(6)));
        QVERIFY(tab()->list()->selectedSourceRows().isEmpty());
    }

    // [maps-1] the stable placement: an ultrapeer keeps its place whoever comes or goes, and none covers another
    void placesStayWhenOthersComeAndGo()
    {
        NetworkMap m = demo();                                          // three ultrapeers and one that is gone, then seven more
        const QString kB = m.nodes.at(1).id;
        const QRectF before = maptest::markOf(answers(), kB)->area;
        for (int i = 0; i < 7; ++i) {
            Up u;
            u.id = QStringLiteral("203.0.113.%1:6346").arg(i + 100);
            m.nodes.prepend(ultrapeer(u));
        }
        tab()->showMap(m, {});
        QCOMPARE(maptest::markOf(answers(), kB)->area, before);
        for (const MapNode &a : std::as_const(m.nodes))
            for (const MapNode &b : std::as_const(m.nodes))
                if (a.id != b.id)
                    QVERIFY2(!maptest::markOf(answers(), a.id)->area.intersects(maptest::markOf(answers(), b.id)->area), qPrintable(a.id + QLatin1Char(' ') + b.id));
        m.nodes = {demo().nodes.at(1)};
        tab()->showMap(m, {});
        QCOMPARE(maptest::markOf(answers(), kB)->area, before);
    }

    // no address, IPv4 or IPv6, in any text of the tab; the users' IDs are in none at all
    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(tab(), mapIdOf(Net::Gnutella), m_app.core->network());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the tick stops while the tab is paused and runs again after Go On (maptest::tickLies)
    void tickInOneForm()
    {
        const QString lies = maptest::tickLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] every column of numbers sorts as numbers (maptest::numericSortLies)
    void numbersSortAsNumbers()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Gnutella)), m_app.core->network()->mapHistory(mapIdOf(Net::Gnutella)));   // the demo core's data
        const QString lies = maptest::numericSortLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Gnutella)), m_app.core->network()->mapHistory(mapIdOf(Net::Gnutella)));   // the demo core's data
        const QString lies = maptest::labelsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Gnutella)), m_app.core->network()->mapHistory(mapIdOf(Net::Gnutella)));   // the demo core's data
        const QString lies = maptest::numbersFitLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Gnutella)), m_app.core->network()->mapHistory(mapIdOf(Net::Gnutella)));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), tab(), {QStringLiteral("You (leaf)"), QStringLiteral("Connected for"), QStringLiteral("Connecting...")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Gnutella)), m_app.core->network()->mapHistory(mapIdOf(Net::Gnutella)));   // the demo core's data
        const QString lies = maptest::longNumbersLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B7 the numbers of the messages stay in a small window (the pane at 800x600 and a little larger): each
    // bar's number is written, on one line with its twin when the bars are thin, and no two words overlap
    // (maptest::barNumbersLies)
    void messageNumbersStayInASmallWindow()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Gnutella)), m_app.core->network()->mapHistory(mapIdOf(Net::Gnutella)));   // the demo core's data
        for (const int h : {S(100), S(115), S(130), S(170)}) {
            const QString lies = maptest::barNumbersLies(messages(), QSize(S(270), h), 2 * 6);
            QVERIFY2(lies.isEmpty(), qPrintable(lies));
        }
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Gnutella)), m_app.core->network()->mapHistory(mapIdOf(Net::Gnutella)));   // the demo core's data
        const QString lies = maptest::textsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-2 the Forget of the search history takes the words of the searches off the tab, paused or not, on
    // the screen or not (maptest::forgetLies, on the runs of the demo core)
    void forgetInOneForm()
    {
        QStringList words;
        const NetworkMap demoMap = m_app.core->network()->networkMap(mapIdOf(Net::Gnutella));
        for (const MapRun &r : demoMap.runs)
            if (r.subject.size() >= 4) words << r.subject;
        QVERIFY(!words.isEmpty());
        const QString lies = maptest::forgetLies(page(), tab(), m_app.core, words);
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-3] Hide Addresses in all four places, on the demo map of the core (maptest::hiddenLies)
    void hiddenInAllFourPlaces()
    {
        NetworkService *s = m_app.core->network();
        const NetworkMap m = s->networkMap(mapIdOf(Net::Gnutella));
        tab()->showMap(m, s->mapHistory(mapIdOf(Net::Gnutella)));
        const QString lies = maptest::hiddenLies(page(), tab(), maptest::addressesOf(m));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    void hiddenAddresses()
    {
        static const QRegularExpression v4(QStringLiteral("\\d+\\.\\d+\\.\\d+\\.\\d+"));
        tab()->showMap(testMap(), {});
        QVERIFY(everyText().contains(v4) && everyText().contains(kSix));
        page()->setAddressesHidden(true);
        const QString all = everyText();
        QVERIFY2(!all.contains(v4), qPrintable(v4.match(all).captured()));
        QVERIFY(!all.contains(QStringLiteral("2001:db8")));
        const NetworkMap m = testMap();                                 // kept: a loop over a part of a temporary map would read freed memory
        for (const MapStep &s : m.runs.first().steps) QVERIFY(!all.contains(s.node));
        QVERIFY(all.contains(QStringLiteral("hidden")));
        page()->setAddressesHidden(false);
        QVERIFY(everyText().contains(v4));
    }

    // [maps-3] the view's sentences come from the map alone; the frame's sentence covers them and takes nothing away
    void theHintsUnderTheFrame()
    {
        const QString noUp = QStringLiteral("No ultrapeer is connected yet."), first = QStringLiteral("The first numbers come a few seconds after the start."),
                      empty = QStringLiteral("The search table is empty: no file is shared here, so the ultrapeers pass no searches on to you.");
        tab()->showMap({}, {});
        QCOMPARE(answers()->message(), noUp);
        QCOMPARE(messages()->message(), first);
        QCOMPARE(table()->message(), empty);
        tab()->view()->showFrame(QStringLiteral("Gnutella is switched off."));
        for (MapCanvas *c : {answers(), messages(), table()}) QCOMPARE(c->message(), QStringLiteral("Gnutella is switched off."));
        QCOMPARE(answers()->hint(), noUp);                              // still there, under the frame's sentence
        tab()->view()->showFrame(QString());
        QCOMPARE(table()->message(), empty);
        // ultrapeers, no search: the picture shows them, with a line under it
        NetworkMap m = testMap();
        m.runs.clear();
        tab()->showMap(m, {});
        QVERIFY(answers()->message().isEmpty());
        QCOMPARE(maptest::nodes(answers()).size(), m.nodes.size());
        // a search that nobody answered yet: still the picture
        m = testMap();
        m.runs.first().steps.clear();
        tab()->showMap(m, demoHistory());
        for (MapCanvas *c : {answers(), messages(), table()}) QVERIFY2(c->message().isEmpty(), qPrintable(c->objectName()));
        // [maps-3] the line under it: by the ultrapeers the search went to (MapRun::asked), and whether it ended
        const auto line = [this] {
            QStringList l;
            for (const MapHit &h : answers()->hits())
                if (h.id.isEmpty() && !h.look.isMark()) l << h.tipText();
            return l;
        };
        QVERIFY2(line().contains(QCoreApplication::translate("NetworkMaps", "Sent to %n ultrapeer(s), waiting for answers", nullptr, m.runs.first().asked)), qPrintable(line().join(QLatin1Char('|'))));
        m.runs.first().asked = 0;
        tab()->showMap(m, {});
        QVERIFY(line().contains(QStringLiteral("No ultrapeer has this search yet.")));
        m.runs.first().ended = kNow;
        tab()->showMap(m, {});
        QVERIFY(line().contains(QStringLiteral("Nobody answered this search.")));
        m.runs.clear();
        tab()->showMap(m, {});
        QVERIFY(line().contains(mx::ui::words::searchHint()));
        tab()->showMap(testMap(), {});
        QVERIFY(line().isEmpty());                                       // answers: no line
        // switched off: the frame's sentence on every pane, and gone again when it is on
        m_app.core->network()->setEnabled(Net::Gnutella, false);
        tab()->redraw();
        for (MapCanvas *c : {answers(), messages(), table()}) QCOMPARE(c->message(), QStringLiteral("Gnutella is switched off."));
        m_app.core->network()->setEnabled(Net::Gnutella, true);
        tab()->redraw();
        QVERIFY(answers()->message().isEmpty());
    }

    // [maps-3] M5: the same map again draws nothing; a changed one draws
    void anUnchangedMapIsNotDrawnAgain()
    {
        NetworkMap m = testMap();
        const MapHistory h = demoHistory();
        tab()->showMap(m, h);
        int draws[3];
        int i = 0;
        for (MapCanvas *c : {answers(), messages(), table()}) {
            c->hits();
            draws[i++] = c->draws();
        }
        m.taken += 1000;
        tab()->showMap(m, h);
        i = 0;
        for (MapCanvas *c : {answers(), messages(), table()}) {
            c->hits();
            QCOMPARE(c->draws(), draws[i++]);
        }
        setBytesIn(m.nodes.first(), 1);
        tab()->showMap(m, h);
        answers()->hits();
        QCOMPARE(answers()->draws(), draws[0] + 1);
    }

    // [maps-3] "Connected for" counts on the one clock: the wall clock, and while the tab is paused the moment of Pause
    void pauseFreezesConnectedFor()
    {
        maptest::FixedClock wall(kNow);
        tab()->showMap(testMap(), {});
        QCOMPARE(cell(kA, "State"), QStringLiteral("Connected for ") + fmt::etaText(8040));
        wall.set(kNow + 60'000);
        QCOMPARE(cell(kA, "State"), QStringLiteral("Connected for ") + fmt::etaText(8100));   // the list asks again at every tick
        auto *b = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_gnutella"));
        QVERIFY(b && b->isVisible());
        b->click();                                                     // at kNow + 1 min, not the time of the map
        QVERIFY(tab()->isPaused());
        wall.set(kNow + 600'000);
        QCOMPARE(cell(kA, "State"), QStringLiteral("Connected for ") + fmt::etaText(8100));   // paused: the moment of Pause
        // the tool tip of the ultrapeer says the same
        QVERIFY(maptest::markOf(answers(), kA)->tipText().contains(QStringLiteral("Connected for ") + fmt::etaText(8100)));
        b->click();
        QVERIFY(!tab()->isPaused() && tab()->view()->ageTickRunning());
        tab()->showMap(testMap(), {});                                  // (live: the core's map came back)
        QCOMPARE(cell(kA, "State"), QStringLiteral("Connected for ") + fmt::etaText(8640));   // live: the wall clock again
    }

    void pause()
    {
        auto *b = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_gnutella"));
        NetworkMap other = testMap();                                   // on the screen: not the map of the core
        tab()->showMap(other, {});
        answers()->hits();
        const int before = answers()->draws();
        b->click();
        answers()->hits();
        QCOMPARE(answers()->draws(), before + 1);                       // drawn once, at the moment of Pause
        const int draws = answers()->draws();
        emit m_app.core->network()->networkMapChanged(mapIdOf(Net::Gnutella));
        answers()->hits();
        QCOMPARE(answers()->draws(), draws);
        QVERIFY(maptest::markOf(answers(), kGreeting));
        b->click();                                                     // the map of the core again
        answers()->grab();
        QVERIFY(answers()->draws() > draws);
        QVERIFY(!maptest::markOf(answers(), kGreeting));
    }

    // the messages of the last minute and hour: a step the network was off adds nothing
    void messagesOfTheLastMinute()
    {
        MapHistory h;
        h.stepMs = 10000;
        QList<qint64> in(360, 10), out(360, 2);
        const qint64 lastSix[] = {5, -1, 7, 8, -1, 9};
        for (int i = 0; i < 6; ++i) in[354 + i] = lastSix[i];
        in[0] = -1;
        history(h, gm::Counter::QueryIn, in);
        history(h, gm::Counter::QueryOut, out);
        tab()->showMap(testMap(), h);
        const MapHit *queries = nullptr;
        for (const MapHit &x : messages()->hits())
            if (x.tipText().startsWith(QStringLiteral("Queries: "))) queries = &x;
        QVERIFY(queries);
        const QStringList tip = queries->tipText().split(QLatin1Char('\n'));
        QCOMPARE(tip.size(), 3);
        QCOMPARE(tip.at(1), QStringLiteral("In the last minute: 29 received, 12 sent"));
        QCOMPARE(tip.at(2), QStringLiteral("In the last hour: %1 received, %2 sent").arg(fmt::number(353 * 10 + 29), fmt::number(720)));
        QCOMPARE(messages()->hits().size(), gm::kMessageKinds);
        // the bars are the sums of the last minute too: received 29, sent 12 (in the hour the received ones are far more)
        maptest::setProbeColors(m_app.core->settings());
        const QImage im = messages()->picture().toImage();
        const qreal ratio = messages()->picture().devicePixelRatio();
        const auto longestRun = [&](const char *probe) {
            int most = 0;
            const QRect row = QRectF(queries->area.topLeft() * ratio, queries->area.size() * ratio).toRect() & im.rect();
            for (int y = row.top(); y <= row.bottom(); ++y)
                for (int x = row.left(), run = 0; x <= row.right(); ++x) {
                    run = im.pixelColor(x, y).name() == QLatin1String(probe) ? run + 1 : 0;
                    most = qMax(most, run);
                }
            return most;
        };
        for (const MapHit &x : messages()->hits())
            if (x.tipText().startsWith(QStringLiteral("Queries: "))) queries = &x;   // drawn again in the probe colours
        const int received = longestRun("#2244ee"), sent = longestRun("#ffaa01");   // MapKnown, MapYou
        QVERIFY2(sent > 5 && qAbs(received * 12 - sent * 29) <= 29 + 12, qPrintable(QStringLiteral("%1 px and %2 px").arg(QString::number(received), QString::number(sent))));
    }

    // the search table: its words, and the fullest square in the colour of "used"
    void theSearchTable()
    {
        maptest::setProbeColors(m_app.core->settings());
        tab()->showMap(testMap(), {});
        QCOMPARE(table()->hits().size(), 1);
        const QStringList tip = table()->hits().first().tipText().split(QLatin1Char('\n'));
        QCOMPARE(tip.at(0), QCoreApplication::translate("NetworkMaps", "%1 of %2 slot(s) used (%3)", nullptr, 65536).arg(fmt::number(1214), fmt::number(65536), counted("%1 file(s)", 187)));
        QCOMPARE(tip.at(1), QStringLiteral("Ultrapeers that have it: 2 of 3"));   // linked: A, B and the IPv6 one; B has an old one
        QCOMPARE(tip.at(2), counted("One square is %1 slot(s); the brighter, the more of them are used.", 64));
        const QImage im = table()->picture().toImage();
        int used = 0;
        for (int y = 0; y < im.height(); ++y)
            for (int x = 0; x < im.width(); ++x) used += im.pixelColor(x, y).name() == QLatin1String("#11eeee");
        QVERIFY2(used > 0, "the fullest square has the colour of the key of \"used\"");
    }

    // the caption: the user's words (cut to their room), how many answered, how many are drawn
    void theCaption()
    {
        NetworkMap m = testMap();
        // a reference into the list is taken again after each showMap: the view shares the list, first() copies it then
        const auto run = [&m]() -> MapRun & { return m.runs.first(); };
        run().steps = {run().steps.first()};
        run().answered = 1;
        tab()->showMap(m, {});
        QCOMPARE(paneOf(answers())->caption(), QStringLiteral("Who answered \"creative commons\": ") + counted("%1 user(s)", 1));
        run().answered = 812;
        run().stepsLeftOut = 811;
        tab()->showMap(m, {});
        QCOMPARE(paneOf(answers())->caption(), QStringLiteral("Who answered \"creative commons\": %1, %2").arg(counted("%1 user(s)", 812), QCoreApplication::translate("NetworkMaps", "%1 of %n shown", nullptr, 812).arg(fmt::number(1))));
        run().subject = QString(200, QLatin1Char('w'));
        run().stepsLeftOut = 0;
        tab()->showMap(m, {});
        const QString caption = paneOf(answers())->caption();
        QVERIFY2(!caption.contains(run().subject) && caption.endsWith(QStringLiteral("\": ") + counted("%1 user(s)", 812)), qPrintable(caption));
    }

    // 500 users: each dot no larger than the largest, however many files a user claims
    void aLargeSearch()
    {
        NetworkMap m = testMap();
        MapRun &r = m.runs.first();
        const QList<MapStep> some = r.steps;
        r.steps.clear();
        for (int i = 0; i < kMapMaxSteps; ++i) {
            MapStep s = some.at(i % (some.size() - 1));
            s.node = QString::number(i);
            s.results = i == 0 ? 2000000000 : s.results;
            r.steps << s;
        }
        r.answered = 812;
        r.stepsLeftOut = 812 - kMapMaxSteps;
        tab()->showMap(m, {});
        QElapsedTimer t;
        t.start();
        int dots = 0;
        for (const MapHit &h : answers()->hits())
            if (h.look.isMark() && h.look.shape != Shape::Line && h.id.isEmpty() && h.tipText().contains(QLatin1String("Matching files"))) {
                ++dots;
                QVERIFY(h.area.width() <= S(12) + 1);
            }
        QCOMPARE(dots, kMapMaxSteps);
        qInfo("%d users drawn in %lld ms", kMapMaxSteps, t.elapsed());
        QVERIFY(t.elapsed() < 2000);                                    // only a hang: the line above has the time
        QVERIFY(paneOf(answers())->caption().endsWith(QStringLiteral(", ") + QCoreApplication::translate("NetworkMaps", "%1 of %n shown", nullptr, 812).arg(fmt::number(500))));
    }

    // [maps-3] the panes are named by the one scheme and the splitters keep their sizes
    void namesAndSplitters()
    {
        auto *all = tab()->findChild<QSplitter *>(QStringLiteral("mapPanes_gnutella"));
        auto *right = tab()->findChild<QSplitter *>(QStringLiteral("mapPanesRight_gnutella"));
        QVERIFY(all && right && all->isVisible());
        const QList<int> sizes = all->sizes();
        all->setSizes({sizes.at(0) + sizes.at(1) - S(200), S(200)});
        emit all->splitterMoved(S(200), 1);
        const QString key = keys::ui::splitterKey(QStringLiteral("mapPanes_gnutella"));
        QCOMPARE(m_app.core->settings()->value(key).toByteArray(), all->saveState());
        all->setSizes(sizes);
        m_app.core->settings()->resetToDefaults(key);
        QVERIFY(m_app.core->settings()->value(key).toByteArray().isEmpty());
    }

    // each theme: the picture is drawn again in its colours
    void themes()
    {
        Settings *s = m_app.core->settings();
        tab()->showMap(testMap(), {});                                  // (the demo's dots may touch: a label on one is no lie)
        for (const char *id : {"classic-light", "modern-dark", "modern-light", "classic"}) {
            const int draws = answers()->draws();
            s->setValue(QString(keys::ui::Theme), QString::fromLatin1(id));
            QTRY_COMPARE(themes::Manager::instance()->appliedId(), QString::fromLatin1(id));
            answers()->grab();
            QVERIFY(answers()->draws() > draws);
            int checked = 0;
            const QString wrong = maptest::pixelsLie(answers(), &checked);
            QVERIFY2(wrong.isEmpty() && checked > 0, qPrintable(QLatin1String(id) + QLatin1String(": ") + wrong));
        }
    }

    // at each scale, in a window of 800, 1024 and 1600 (a new window: the scale is chosen at the start): the legends have
    // room, no dot leaves its pane, nothing of the panes is cut
    void scalesAndSizes_data()
    {
        QTest::addColumn<double>("scale");
        for (const double f : {1.25, 1.5, 2.0, 1.0}) QTest::addRow("%d %%", int(f * 100)) << f;
    }
    void scalesAndSizes()
    {
        QFETCH(double, scale);
        // [mac-617] not a scale the program uses on this screen (maptest::scaleNotUsedHere)
        if (const QString why = maptest::scaleNotUsedHere(scale); !why.isEmpty()) QSKIP(qPrintable(why));
        m_app.stop();
        setUiScale(scale);
        installClassicLook(qApp);
        openTheTab();
        for (const QSize &size : {QSize(800, 600), QSize(1024, 689), QSize(1600, 1000)}) {
            m_app.mw->resize(SS(size.width(), size.height()));
            QCoreApplication::processEvents();
            for (MapCanvas *c : {answers(), messages(), table()}) {
                const QRectF pane(QPointF(0, 0), c->contentsRect().size());
                QVERIFY2(!c->hits().isEmpty(), qPrintable(c->objectName()));
                for (const MapHit &h : c->hits()) QVERIFY2(maptest::inside(pane, h), qPrintable(c->objectName() + QLatin1Char(' ') + h.tipText()));
            }
            for (const MapPane *p : tab()->findChildren<MapPane *>())
                QVERIFY2(p->legendFits(), qPrintable(QStringLiteral("%1: %2 px").arg(p->caption(), QString::number(p->width()))));
            for (const fit::Finding &f : fit::check(m_app.mw, false))
                QVERIFY2(!f.path.contains(QStringLiteral("mapPanes_gnutella")), qPrintable(f.describe()));
        }
        if (scale == 1.25) return;
        // [kadfit-618] the low windows (maptest::lowWindowLies), at 100, 150 and 200 %
        const QString low = maptest::lowWindowLies(m_app.mw, tab());
        QVERIFY2(low.isEmpty(), qPrintable(low));
    }

    void cleanupTestCase() { m_app.stop(); }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstMapGnutella t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_gnutella.moc"
