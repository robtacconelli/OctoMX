// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Soulseek" of the Networks page with the demo core: the pictures and the list show the same things,
// clicks, Pause, Hide Addresses (names are IDs there), what is said when there is nothing to show, and how long drawing takes.
// [maps-3] On the common base: maps go through the tab (NetworkTab::showMap: the list and the pictures), built by the few
// builders below. The look of every dot (marks and pixels), the legends against the pictures, every cell of the list in
// full, "Open for" on the one clock that Pause stops, the hints under the frame's sentence, an unchanged map that is not
// drawn again, the chart per second against a picture drawn with the numbers it must show (tests/ui/map_test_util.h).
#include <QtCore/QTemporaryDir>
#include <QtGui/QPainter>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>

#include <limits>

#include "map_tab_checks.h"
#include "map_test_util.h"
#include "uib_helpers.h"
#include "mx/maps/soulseek_map.h"
#include "mx/settings_keys.h"
#include "ui/kit/colors.h"
#include "ui/kit/fit_check.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/theme.h"
#include "ui/kit/theme_manager.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"

using namespace mx;
using namespace mx::ui;
namespace sm = mx::slskmap;
using mx::ui::mapdraw::Look;
using mx::ui::mapdraw::Shape;

namespace {
// ------------------------------------------------------------------------------------------------ the builders
// The one place of this suite that knows the fields of the Soulseek map (mx/maps/soulseek_map.h): every map of a test is
// made here, every value of a map is read here.
constexpr qint64 kNow = 1'800'000'000'000;   // the fixed wall clock of a test
constexpr qint64 kMinute = 60'000;
const QString kServer = QStringLiteral("server.example.org:2242");   // the demo's server: its row is the server's row of the list

MapNode server(qint64 since)
{
    MapNode n;
    n.id = n.address = kServer;
    sm::Node d;
    d.kind = sm::Kind::Server;
    d.since = since;
    n.detail = d;
    return n;
}
struct Link {                                // a connection to a user as a test wants it
    QString id, user, address;
    sm::Purpose purpose = sm::Purpose::Messages;
    qint64 since = 0;
    bool inbound = false, throughServer = false, obfuscated = false, claimed = false;
    QString file;
    int level = -1;
};
Link link(const QString &id, const QString &user, const QString &address, sm::Purpose purpose, qint64 since)
{
    Link l;
    l.id = id;
    l.user = user;
    l.address = address;
    l.purpose = purpose;
    l.since = since;
    return l;
}
MapNode connection(const Link &l)
{
    MapNode n;
    n.id = l.id;
    n.name = l.user;
    n.address = l.address;
    sm::Node d;
    d.kind = l.purpose == sm::Purpose::Searches ? sm::Kind::Parent : sm::Kind::Connection;
    d.purpose = l.purpose;
    d.since = l.since;
    d.inbound = l.inbound;
    d.throughServer = l.throughServer;
    d.obfuscated = l.obfuscated;
    d.claimed = l.claimed;
    d.file = l.file;
    d.level = l.level;
    n.detail = d;
    return n;
}
MapNode branchTop(const QString &user)
{
    MapNode n;
    n.id = QStringLiteral("top-of-branch");
    n.name = user;
    sm::Node d;
    d.kind = sm::Kind::BranchTop;
    n.detail = d;
    return n;
}
MapStep answer(const QString &user, qint64 started, qint64 afterMs, qint64 speed, int files, sm::Queue q, int waiting = 0)
{
    MapStep s;
    s.node = user;
    s.heardOf = s.answered = started + afterMs;
    s.results = files;
    sm::Step d;
    d.queue = q;
    d.bytesPerSecond = speed;
    d.waiting = waiting;
    s.detail = d;
    return s;
}
// leftOut: users that are no step; nothingFits: of the users, those with nothing that fits; notRead: answers not read
MapRun search(const QString &subject, const QList<MapStep> &steps, qint64 started, int leftOut = 0, int nothingFits = 0, int notRead = 0)
{
    MapRun r;
    r.id = QStringLiteral("search-1");
    r.subject = subject;
    r.started = started;
    r.steps = steps;
    qint64 results = 0;                            // (a row gives INT_MAX results and users left out: no overflow)
    for (const MapStep &s : steps) results += s.results;
    r.results = int(qMin<qint64>(results, INT_MAX));
    r.answered = int(qMin<qint64>(qint64(steps.size()) + leftOut, INT_MAX));
    r.stepsLeftOut = leftOut;
    sm::Run d;
    d.nothingFits = nothingFits;
    d.notRead = notRead;
    r.detail = d;
    return r;
}
sm::Figures &figuresOf(NetworkMap &m) { return m.detail.edit<sm::Figures>(); }
void setFigures(NetworkMap &m, const QString &user, sm::SearchSource source, int level, int folders, int files)
{
    sm::Figures f;
    f.userName = user;
    f.searchSource = source;
    f.level = level > 0 ? level : -1;
    f.folders = folders;
    f.files = files;
    f.reached = true;
    m.detail = f;
}
void setLevel(NetworkMap &m, int level) { figuresOf(m).level = level; }
sm::Kind kindOf(const MapNode &n) { const sm::Node *d = n.detail.get<sm::Node>(); return d ? d->kind : sm::Kind::None; }
sm::Queue queueOf(const MapStep &s) { const sm::Step *d = s.detail.get<sm::Step>(); return d ? d->queue : sm::Queue::None; }
void dropKind(NetworkMap &m, sm::Kind kind)
{
    QList<MapNode> nodes;
    for (const MapNode &n : std::as_const(m.nodes))
        if (kindOf(n) != kind) nodes << n;
    m.nodes = nodes;
}
MapHistory searchesOfOthers(int steps, qint64 passed, qint64 matched)
{
    MapHistory h;
    h.stepMs = 10000;
    h.series.insert(int(sm::Counter::Passed), QList<qint64>(steps, passed));
    h.series.insert(int(sm::Counter::Matched), QList<qint64>(steps, matched));
    return h;
}
// reading a map
QStringList namesIn(const NetworkMap &m)
{
    const sm::Figures *f = m.detail.get<sm::Figures>();
    QStringList l{f ? f->userName : QString()};
    for (const MapNode &n : m.nodes) l << n.name;
    for (const MapRun &r : m.runs)
        for (const MapStep &s : r.steps)
            if (s.results > 0) l << s.node;                               // (one with nothing that fits is shown nowhere)
    l.removeAll(QString());
    return l;
}
QStringList addressesIn(const NetworkMap &m)
{
    QStringList l;
    for (const MapNode &n : m.nodes) l << n.address;
    l.removeAll(QString());
    return l;
}
void renameEveryUser(NetworkMap &m)
{
    for (MapNode &n : m.nodes)
        if (!n.name.isEmpty()) n.name = QStringLiteral("someone-") + n.name;
    for (MapRun &r : m.runs)
        for (MapStep &s : r.steps) s.node = QStringLiteral("someone-") + s.node;
    figuresOf(m).userName = QStringLiteral("someone-else");
}

// every state the pictures know: the server, a parent at level 6 under a known top, a file each way, a candidate, one
// being opened, an answer through the server; answers of every queue, one without a speed
NetworkMap testMap()
{
    NetworkMap m;
    m.id = mapIdOf(Net::Soulseek);
    m.taken = kNow;
    m.nodes << server(kNow - 180 * kMinute);
    Link parent = link(QStringLiteral("link-1"), QStringLiteral("tapehead"), QStringLiteral("198.51.100.2:51997"), sm::Purpose::Searches, kNow - 22 * kMinute);
    parent.level = 5;
    Link in = link(QStringLiteral("link-2"), QStringLiteral("radiohut60"), QStringLiteral("198.51.100.176:58638"), sm::Purpose::FileIn, kNow - 15 * kMinute);
    in.inbound = in.obfuscated = true;
    in.file = QStringLiteral("Rain on a tin roof.flac");
    Link out = link(QStringLiteral("link-3"), QStringLiteral("paperboat33"), QStringLiteral("203.0.113.24:16600"), sm::Purpose::FileOut, kNow - 35 * kMinute);
    out.file = QStringLiteral("Harbour at dawn.flac");
    Link answered = link(QStringLiteral("link-4"), QStringLiteral("oldvinyl15"), QStringLiteral("192.0.2.204:14297"), sm::Purpose::AnsweredYou, kNow - 118 * 1000);
    answered.inbound = answered.throughServer = answered.claimed = true;
    Link candidate = link(QStringLiteral("link-5"), QStringLiteral("kiwi17"), QStringLiteral("192.0.2.191:48337"), sm::Purpose::Candidate, kNow - 40 * 1000);
    candidate.throughServer = true;
    candidate.level = 4;
    m.nodes << connection(parent) << branchTop(QStringLiteral("quietriver")) << connection(in) << connection(out) << connection(answered) << connection(candidate)
            << connection(link(QStringLiteral("link-6"), QStringLiteral("stoneleaf48"), QString(), sm::Purpose::Opening, 0));
    const qint64 started = kNow - 2 * kMinute;
    m.runs << search(QStringLiteral("field recordings"),
                     {answer(QStringLiteral("oldvinyl15"), started, 1200, 300 * 1024, 12, sm::Queue::FreeSlot),
                      answer(QStringLiteral("bluefield22"), started, 2500, 2 << 20, 3, sm::Queue::Short, 4),
                      answer(QStringLiteral("lampmoth71"), started, 7000, 50 * 1024, 30, sm::Queue::Long, 120),
                      answer(QStringLiteral("riverbird77"), started, 4000, 0, 1, sm::Queue::FreeSlot)},
                     started, 2, 9);
    setFigures(m, QStringLiteral("northwind_demo"), sm::SearchSource::FromParent, 6, 14, 187);
    return m;
}

// a counted text as the program says it (the plural form comes from the translation, "(s)" without one)
QString counted(const char *text, qint64 n) { return QCoreApplication::translate("NetworkMaps", text, nullptr, int(n)).arg(fmt::number(n)); }
} // namespace

class TstMapSoulseek : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkTab *tab() const { return page()->tab(Net::Soulseek); }
    NetworkService *net() const { return m_app.core->network(); }
    MapCanvas *canvas(const char *name) const { return tab()->findChild<MapCanvas *>(QLatin1String(name) + QStringLiteral("_soulseek")); }
    MapCanvas *answers() const { return canvas("mapAnswers"); }
    MapCanvas *tree() const { return canvas("mapTree"); }
    MapCanvas *searches() const { return canvas("mapSearches"); }
    static MapPane *paneOf(QWidget *c) { return qobject_cast<MapPane *>(c->parentWidget()); }
    NetworkMap demo() const { return net()->networkMap(mapIdOf(Net::Soulseek)); }
    MapHistory demoHistory() const { return net()->mapHistory(mapIdOf(Net::Soulseek)); }
    void showDemo() const { tab()->showMap(demo(), demoHistory()); }
    QString everyText() const
    {
        QStringList l{tab()->stateText()};
        for (MapCanvas *c : {answers(), tree(), searches()}) l << tipsOf(c);
        const ServerModel *m = tab()->model();
        for (int r = 0; r < m->rowCount(); ++r)
            for (int c = 0; c < m->columnCount(); ++c) l << m->index(r, c).data().toString();
        for (MapPane *p : tab()->findChildren<MapPane *>()) l << p->caption();
        return l.join(QLatin1Char('\n'));
    }
    static QString tipsOf(MapCanvas *c)
    {
        QStringList l;
        for (const MapHit &h : c->hits()) l << h.tipText();
        return l.join(QLatin1Char('\n'));
    }
    QString cell(const QString &id, const char *title) const
    {
        const ServerModel *m = tab()->model();
        for (int c = 0; c < m->columnCount(); ++c)
            if (m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString() == QLatin1String(title)) return m->indexOf(id).siblingAtColumn(c).data().toString();
        return QStringLiteral("no such column");
    }
    static QPoint pointOf(MapCanvas *c, const QString &id)
    {
        const MapHit *h = maptest::markOf(c, id);
        return h ? (h->area.center() + c->contentsRect().topLeft()).toPoint() : QPoint(-1, -1);
    }
    // the dot of a user who answered: its tool tip begins with the name
    static const MapHit *answerOf(MapCanvas *c, const QString &user)
    {
        for (const MapHit &h : c->hits())
            if (h.look.isMark() && h.tipText().startsWith(user + QLatin1Char('\n'))) return &h;
        return nullptr;
    }
    QPushButton *pauseButton() const { return tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_soulseek")); }
    void openTheTab()
    {
        m_app.start(m_dir.path());
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("soulseek")));
        QVERIFY(tab()->panes() && answers() && tree() && searches());
    }

private slots:
    void initTestCase() { openTheTab(); }
    // every row starts from the demo's map, and leaves nothing behind
    void init() { showDemo(); }
    void cleanup()
    {
        maptest::clearProbeColors(m_app.core->settings());
        page()->setAddressesHidden(false);
        if (pauseButton() && tab()->isPaused()) pauseButton()->click();
        mx::ui::mapclock::setWallForTests(0);
    }
    void cleanupTestCase() { m_app.stop(); }

    // every column says it in full, for every kind of row; the header says what the server was told
    void theList()
    {
        maptest::FixedClock wall(kNow);
        tab()->showMap(testMap(), {});
        const ServerModel *m = tab()->model();
        QStringList titles;
        for (int i = 0; i < m->columnCount(); ++i) titles << m->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString();
        QCOMPARE(titles, (QStringList{QStringLiteral("User"), QStringLiteral("Kind"), QStringLiteral("Address"), QStringLiteral("Opened"),
                                      QStringLiteral("Obfuscated"), QStringLiteral("What For"), QStringLiteral("Open For")}));
        // the server's row: the one of the list and the one of the map are one row, the first
        const NetRow first = m->rows().first();
        QVERIFY(first.hasServer && first.hasNode);
        QCOMPARE(first.id, kServer);
        QCOMPARE(cell(kServer, "User"), QStringLiteral("Soulseek server"));
        QCOMPARE(cell(kServer, "Kind"), QStringLiteral("Server"));
        QCOMPARE(cell(kServer, "Address"), kServer);
        QCOMPARE(cell(kServer, "Opened"), QString());
        QCOMPARE(cell(kServer, "What For"), QStringLiteral("your login and your searches"));
        QCOMPARE(cell(kServer, "Open For"), fmt::etaText(180 * 60));
        // the parent
        QCOMPARE(cell(QStringLiteral("link-1"), "User"), QStringLiteral("tapehead"));
        QCOMPARE(cell(QStringLiteral("link-1"), "Kind"), QStringLiteral("Search tree"));
        QCOMPARE(cell(QStringLiteral("link-1"), "Address"), QStringLiteral("198.51.100.2:51997"));
        QCOMPARE(cell(QStringLiteral("link-1"), "Opened"), QStringLiteral("you called"));   // [maps-3] the shared word (words::youCalled())
        QCOMPARE(cell(QStringLiteral("link-1"), "Obfuscated"), QString());
        QCOMPARE(cell(QStringLiteral("link-1"), "What For"), QStringLiteral("brings you the searches of others, level 5"));
        QCOMPARE(cell(QStringLiteral("link-1"), "Open For"), fmt::etaText(22 * 60));
        // the top of the branch: known by name only
        QCOMPARE(cell(QStringLiteral("top-of-branch"), "Kind"), QStringLiteral("Search tree"));
        QCOMPARE(cell(QStringLiteral("top-of-branch"), "Opened"), QString());
        QCOMPARE(cell(QStringLiteral("top-of-branch"), "What For"), QStringLiteral("the top of your branch, not connected to you"));
        QCOMPARE(cell(QStringLiteral("top-of-branch"), "Open For"), QString());
        // files
        QCOMPARE(cell(QStringLiteral("link-2"), "Kind"), QStringLiteral("File"));
        QCOMPARE(cell(QStringLiteral("link-2"), "Opened"), QStringLiteral("they called"));
        QCOMPARE(cell(QStringLiteral("link-2"), "Obfuscated"), QStringLiteral("yes"));
        QCOMPARE(cell(QStringLiteral("link-2"), "What For"), QStringLiteral("sends you Rain on a tin roof.flac"));
        QCOMPARE(cell(QStringLiteral("link-3"), "What For"), QStringLiteral("gets Harbour at dawn.flac from you"));
        QCOMPARE(cell(QStringLiteral("link-3"), "Open For"), fmt::etaText(35 * 60));
        // an answer, through the server, with a name the other side claims
        QCOMPARE(cell(QStringLiteral("link-4"), "Kind"), QStringLiteral("Messages"));
        QCOMPARE(cell(QStringLiteral("link-4"), "Opened"), QStringLiteral("they called, through the server"));
        QCOMPARE(cell(QStringLiteral("link-4"), "What For"), QStringLiteral("answered your search, name not checked"));
        QCOMPARE(cell(QStringLiteral("link-4"), "Open For"), fmt::etaText(118));
        QCOMPARE(cell(QStringLiteral("link-5"), "Opened"), QStringLiteral("you called, through the server"));
        QCOMPARE(cell(QStringLiteral("link-5"), "What For"), QStringLiteral("may bring you the searches of others, level 4"));
        // being opened: no time yet
        QCOMPARE(cell(QStringLiteral("link-6"), "What For"), QStringLiteral("being opened"));
        QCOMPARE(cell(QStringLiteral("link-6"), "Open For"), QString());
        // the header
        const QString shares = QCoreApplication::translate("NetworkMaps", "%1 in %n folder(s) told to the server", nullptr, 14).arg(counted("%1 file(s)", 187));
        QCOMPARE(tab()->view()->headerWords(testMap()), shares + QStringLiteral(", others can reach you"));
        // a user nobody named yet
        NetworkMap unnamed = testMap();
        unnamed.nodes << connection(link(QStringLiteral("link-99"), QString(), QString(), sm::Purpose::Candidate, 0));
        tab()->showMap(unnamed, {});
        QCOMPARE(cell(QStringLiteral("link-99"), "User"), QStringLiteral("not known yet"));
        QCOMPARE(cell(QStringLiteral("link-99"), "What For"), QStringLiteral("may bring you the searches of others"));
    }

    // [maps-3] every dot has the look of its state, in the marks and in the pixels; the legends name what is drawn
    void eachDotHasTheLookOfItsState()
    {
        namespace c = keys::colors;
        const QHash<sm::Queue, Look> queues{{sm::Queue::FreeSlot, {c::MapGood, Shape::Full}}, {sm::Queue::Short, {c::MapWaiting, Shape::Ring}},
                                      {sm::Queue::Long, {c::MapBad, Shape::Square}}};
        maptest::setProbeColors(m_app.core->settings());
        const NetworkMap m = testMap();
        tab()->showMap(m, {});
        for (const MapStep &s : m.runs.first().steps) {
            const MapHit *h = answerOf(answers(), s.node);
            QVERIFY2(h, qPrintable(s.node + QLatin1String(" is not drawn")));
            QVERIFY2(h->look == queues.value(queueOf(s)), qPrintable(s.node + QLatin1String(": ") + maptest::lookName(h->look)));
        }
        QCOMPARE(maptest::markOf(answers(), QStringLiteral("link-4"))->tipText().section(QLatin1Char('\n'), 0, 0), QStringLiteral("oldvinyl15"));   // still connected: its row
        QString lies = maptest::legendLies(answers(), paneOf(answers()));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        int checked = 0;
        QString wrong = maptest::pixelsLie(answers(), &checked);
        QVERIFY2(wrong.isEmpty() && checked >= 2, qPrintable(wrong));
        // the tree: the parent, the top, the levels between, the server, you
        const QHash<QString, Look> tree{{QStringLiteral("link-1"), {c::MapGood, Shape::Full}},
                                        {QStringLiteral("top-of-branch"), {c::MapKnown, Shape::Ring}},
                                        {kServer, {c::MapGood, Shape::Square}}};
        for (auto it = tree.cbegin(); it != tree.cend(); ++it) {
            const MapHit *h = maptest::markOf(this->tree(), it.key());
            QVERIFY2(h && h->look == it.value(), qPrintable(it.key() + QLatin1String(": ") + (h ? maptest::lookName(h->look) : QStringLiteral("not drawn"))));
        }
        QMultiHash<QString, QString> nameless;   // look -> the first line of its tool tip
        for (const MapHit &h : maptest::marks(this->tree()))
            if (h.id.isEmpty() && h.look.shape != Shape::Line) nameless.insert(maptest::lookName(h.look), h.tipText().section(QLatin1Char('\n'), 0, 0));
        QCOMPARE(nameless.values(QStringLiteral("colors/mapYou Full")), QStringList{QStringLiteral("You (northwind_demo)")});
        QCOMPARE(QSet<QString>(nameless.keyBegin(), nameless.keyEnd()), (QSet<QString>{QStringLiteral("colors/mapYou Full"), QStringLiteral("colors/mapIdle SquareRing")}));
        lies = maptest::legendLies(this->tree(), paneOf(this->tree()), {},
                                   {QStringLiteral("colors/mapYou Full"), QStringLiteral("colors/mapIdle SquareRing"), QStringLiteral("colors/mapGood Square"),
                                    QStringLiteral("colors/mapGood Line"), QStringLiteral("colors/mapIdle Line")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        wrong = maptest::pixelsLie(this->tree(), &checked);
        QVERIFY2(wrong.isEmpty() && checked >= 3, qPrintable(wrong));
        QCOMPARE(maptest::looksOf(paneOf(searches())), (QSet<QString>{QStringLiteral("colors/mapKnown Square"), QStringLiteral("colors/mapGood Square")}));
    }

    // the demo: a dot for each who answered, those still connected with their row, the words above the picture
    void theDemo()
    {
        const NetworkMap m = demo();
        const MapRun run = m.runs.first();
        int dots = 0, linked = 0;
        for (const MapHit &h : answers()->hits()) {
            if (!h.tipText().contains(QStringLiteral("Answered after"))) continue;
            ++dots;
            if (!h.id.isEmpty()) {
                ++linked;
                QVERIFY(tab()->model()->indexOf(h.id).isValid());
            }
        }
        // [maps-3] a user whose answer had nothing that fits is a step without results: counted, not drawn
        int withFiles = 0;
        for (const MapStep &s : run.steps) withFiles += s.results > 0 ? 1 : 0;
        QCOMPARE(withFiles, 109);
        QCOMPARE(int(run.steps.size()), 109 + 9);
        QCOMPARE(dots, withFiles);
        QCOMPARE(linked, 4);                                            // whose connection is still open
        QCOMPARE(answers()->hits().first().tipText(), QStringLiteral("Users who answered: %1, files that fit: %2, users with no file that fits: 9")
                                                         .arg(fmt::number(run.answered), fmt::number(run.results)));
        QCOMPARE(run.answered, 109 + 9);                                // as many users as steps: none left out
        QCOMPARE(paneOf(answers())->caption(), QStringLiteral("Who answered \"field recordings\" (size: files that fit)"));
        QVERIFY(tipsOf(answers()).contains(QStringLiteral("Does not say its speed")));
        QVERIFY2(tab()->stateText().startsWith(QStringLiteral("Logged in")), qPrintable(tab()->stateText()));
        QVERIFY(tab()->stateText().endsWith(QStringLiteral("others can reach you")));
    }

    // a tool tip of an answer says it in full; the seconds in the way of the language
    void theToolTipOfAnAnswer()
    {
        tab()->showMap(testMap(), {});
        const QLocale here = QLocale::system();
        QCOMPARE(answerOf(answers(), QStringLiteral("bluefield22"))->tipText(),
                 QStringList({QStringLiteral("bluefield22"), QStringLiteral("Answered after %1 s").arg(here.toString(2.5, 'f', 1)), QStringLiteral("Files that fit: 3"),
                              QStringLiteral("Says its speed is %1").arg(fmt::rate(2 << 20)), QStringLiteral("Says no slot is free, waiting: 4")})
                     .join(QLatin1Char('\n')));
        QCOMPARE(answerOf(answers(), QStringLiteral("riverbird77"))->tipText().section(QLatin1Char('\n'), 3),
                 QStringLiteral("Does not say its speed\nSays it has a free slot"));
    }

    // up: faster; across: later; the untold speeds are below all others; a wild claim stays in the picture
    void whereTheDotsAre()
    {
        NetworkMap m = testMap();
        const qint64 started = 1000000;
        m.runs = {search(QStringLiteral("x"),
                         {answer(QStringLiteral("slow"), started, 1000, 20 * 1024, 1, sm::Queue::FreeSlot, 3), answer(QStringLiteral("fast"), started, 9000, 5 << 20, 1, sm::Queue::Long, 3),
                          answer(QStringLiteral("untold"), started, 5000, 0, 1, sm::Queue::Short, 3),
                          answer(QStringLiteral("wild"), started, 24000, std::numeric_limits<qint64>::max(), std::numeric_limits<int>::max(), sm::Queue::Short, 3),
                          answer(QStringLiteral("nothing"), started, 3000, 1 << 20, 0, sm::Queue::FreeSlot)},
                         started, 4, 1, 3)};
        tab()->showMap(m, {});
        const auto at = [&](const char *user) { return answerOf(answers(), QLatin1String(user))->area; };
        QVERIFY(at("slow").center().y() > at("fast").center().y());
        QVERIFY(at("untold").center().y() > at("slow").center().y());
        QVERIFY(at("slow").center().x() < at("untold").center().x() && at("untold").center().x() < at("fast").center().x());
        QVERIFY(at("wild").width() <= S(20) && QRectF(QPointF(), QSizeF(answers()->contentsRect().size())).contains(at("wild")));
        // users left out and answers not read (slskmap::Run::notRead): 4 + 3; the one with nothing that fits is not drawn
        QVERIFY(tipsOf(answers()).contains(QStringLiteral("Later answers that are not in the picture: 7")));   // the list was full
        QVERIFY(!answerOf(answers(), QStringLiteral("nothing")));
        const QRectF before = at("slow");
        m.taken += 5000;
        m.nodes.removeLast();
        tab()->showMap(m, {});
        QCOMPARE(at("slow"), before);                                   // a dot stays where it is
    }

    void clicks()
    {
        const NetworkMap m = demo();
        for (const MapNode &n : m.nodes) {
            if (kindOf(n) == sm::Kind::Connection) continue;                     // the tree: server, parent, top
            const QPoint at = pointOf(tree(), n.id);
            QVERIFY2(at.x() >= 0, qPrintable(n.id));
            QTest::mouseClick(tree(), Qt::LeftButton, {}, at);
            const QModelIndexList rows = tab()->list()->selectedSourceRows();
            QCOMPARE(rows.size(), 1);
            QCOMPARE(tab()->model()->rowAt(rows.first()).id, n.id);
            QCOMPARE(tree()->selected(), n.id);
        }
        // a row marks its dot in the picture of the answers
        QString user;
        for (const MapHit &h : answers()->hits())
            if (!h.id.isEmpty()) user = h.id;
        tab()->selectNode(user);
        QCOMPARE(answers()->selected(), user);
        // the menu of the server's dot is that of its row
        uib::armMenu();
        const QPoint at = pointOf(tree(), net()->servers(Net::Soulseek).first().id);
        QContextMenuEvent e(QContextMenuEvent::Mouse, at, tree()->mapToGlobal(at));
        QCoreApplication::sendEvent(tree(), &e);
        QMenu *menu = uib::waitMenu("the server's dot");
        QVERIFY(menu);
        QVERIFY(uib::menuAction(menu, QStringLiteral("Disconnect")) && uib::menuAction(menu, QStringLiteral("Disconnect"))->isEnabled());
        QVERIFY(uib::menuAction(menu, QStringLiteral("View Server Messages")));
        uib::closeMenus();
    }

    void theTree()
    {
        NetworkMap m = testMap();
        tab()->showMap(m, {});
        // level 6 under a known top: the top (0), levels 1 to 4 not known, the parent (5), you (6)
        QVERIFY(tipsOf(tree()).contains(QStringLiteral("Between the top and your parent: not known to OctoMX")));
        QVERIFY(tipsOf(tree()).contains(QStringLiteral("Level 6 of the search tree. You pass nothing on: nobody is below you")));
        // 100000 levels: a claim of others, no reason to draw them all; the words say which are left out
        setLevel(m, 100001);
        tab()->showMap(m, {});
        QVERIFY(tree()->hits().size() < 60);
        QVERIFY(tipsOf(tree()).contains(QStringLiteral("quietriver")) && tipsOf(tree()).contains(QStringLiteral("tapehead")));
        QVERIFY2(tipsOf(tree()).split(QLatin1Char('\n')).contains(QStringLiteral("levels 1 to 99999: not known to OctoMX")), qPrintable(tipsOf(tree())));
        // the parent is the top itself
        dropKind(m, sm::Kind::BranchTop);
        setLevel(m, 1);
        tab()->showMap(m, {});
        QVERIFY(!tipsOf(tree()).contains(QStringLiteral("not known to OctoMX")));
        // no parent: the picture says who sends the searches, or that nobody does
        dropKind(m, sm::Kind::Parent);
        setLevel(m, -1);
        // [maps-3] the server sends them while its last one is less than a minute old by the view's now (the map has the time)
        const QString server = QStringLiteral("You have no parent now: the server sends you the searches of others itself."),
                      nobody = QStringLiteral("You have no parent now, and no searches of others reach you: nobody finds your files by a search.");
        const struct { sm::SearchSource source; qint64 at; QString words; } says[]{
            {sm::SearchSource::Nobody, kNow - kMinute + 1, server}, {sm::SearchSource::Nobody, kNow - kMinute, nobody},
            {sm::SearchSource::Nobody, 0, nobody}, {sm::SearchSource::NotAsked, kNow, QStringLiteral("You share no files, so the searches of others are not asked for.")}};
        maptest::FixedClock wall(kNow);
        for (const auto &s : says) {
            figuresOf(m).searchSource = s.source;
            figuresOf(m).serverSearchAt = s.at;
            tab()->showMap(m, {});
            // [maps-3] C6: the candidates on a line of their own, with their plural
            QVERIFY2(tipsOf(tree()).startsWith(s.words + QLatin1Char('\n') + QCoreApplication::translate("NetworkMaps", "%n possible parent(s) being tried.", nullptr, 1)),
                     qPrintable(tipsOf(tree())));
        }
        // the same map a minute later (no new map: the clock alone): the view says it from its now
        figuresOf(m).searchSource = sm::SearchSource::Nobody;
        figuresOf(m).serverSearchAt = kNow - 1000;
        tab()->showMap(m, {});
        QVERIFY(tipsOf(tree()).startsWith(server));
        // [maps-3] B: the tick draws it when the minute is over, without a new map; paused, it does not
        const QString lie = maptest::clockLies(tab(), kNow, kNow + kMinute, [this] { return tipsOf(tree()).section(QLatin1Char('\n'), 0, 0); });
        QVERIFY2(lie.isEmpty(), qPrintable(lie));
        QVERIFY2(tipsOf(tree()).startsWith(nobody), qPrintable(tipsOf(tree())));
    }

    // [maps-3] the view's sentences come from the map alone; the frame's sentence covers them and takes nothing away
    void theHintsUnderTheFrame()
    {
        tab()->showMap(NetworkMap(), {});                               // not logged in
        QCOMPARE(answers()->message(), QStringLiteral("Search for something: the map shows who answers."));
        QCOMPARE(tree()->message(), QStringLiteral("Not logged in to Soulseek"));
        tab()->view()->showFrame(QStringLiteral("Soulseek is switched off."));
        for (MapCanvas *c : {answers(), tree(), searches()}) QCOMPARE(c->message(), QStringLiteral("Soulseek is switched off."));
        QCOMPARE(tree()->hint(), QStringLiteral("Not logged in to Soulseek"));
        tab()->view()->showFrame(QString());
        QCOMPARE(tree()->message(), QStringLiteral("Not logged in to Soulseek"));
        // logged in again: the hint goes (it stayed before)
        tab()->showMap(testMap(), {});
        for (MapCanvas *c : {answers(), tree()}) QVERIFY2(c->message().isEmpty(), qPrintable(c->objectName()));
        QCOMPARE(searches()->message(), QStringLiteral("The first numbers come a few seconds after the start."));   // [maps-3] no history yet
        // switched off, then on: the frame's sentence on every pane, and gone again
        net()->setEnabled(Net::Soulseek, false);
        tab()->redraw();
        for (MapCanvas *c : {answers(), tree(), searches()}) QCOMPARE(c->message(), QStringLiteral("Soulseek is switched off."));
        net()->setEnabled(Net::Soulseek, true);
        net()->connectNetwork(Net::Soulseek);
        tab()->redraw();
        QVERIFY(answers()->message().isEmpty() && tree()->message().isEmpty());
    }

    // names are the IDs of Soulseek: neither they nor addresses are left in any text, nor in the pixels
    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(tab(), mapIdOf(Net::Soulseek), m_app.core->network());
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
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Soulseek)), m_app.core->network()->mapHistory(mapIdOf(Net::Soulseek)));   // the demo core's data
        const QString lies = maptest::numericSortLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Soulseek)), m_app.core->network()->mapHistory(mapIdOf(Net::Soulseek)));   // the demo core's data
        const QString lies = maptest::labelsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Soulseek)), m_app.core->network()->mapHistory(mapIdOf(Net::Soulseek)));   // the demo core's data
        const QString lies = maptest::numbersFitLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Soulseek)), m_app.core->network()->mapHistory(mapIdOf(Net::Soulseek)));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), tab(), {QStringLiteral("you called"), QStringLiteral("they called"), QStringLiteral("your login and your searches")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Soulseek)), m_app.core->network()->mapHistory(mapIdOf(Net::Soulseek)));   // the demo core's data
        const QString lies = maptest::longNumbersLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Soulseek)), m_app.core->network()->mapHistory(mapIdOf(Net::Soulseek)));   // the demo core's data
        const QString lies = maptest::textsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-2 the Forget of the search history takes the words of the searches off the tab, paused or not, on
    // the screen or not (maptest::forgetLies, on the runs of the demo core)
    void forgetInOneForm()
    {
        QStringList words;
        const NetworkMap demoMap = m_app.core->network()->networkMap(mapIdOf(Net::Soulseek));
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
        const NetworkMap m = s->networkMap(mapIdOf(Net::Soulseek));
        tab()->showMap(m, s->mapHistory(mapIdOf(Net::Soulseek)));
        const QString lies = maptest::hiddenLies(page(), tab(), maptest::addressesOf(m));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    void hiddenAddresses()
    {
        const NetworkMap m = demo();
        QStringList secret = namesIn(m) + addressesIn(m);
        QVERIFY(secret.size() > 100);
        const QString open = everyText();
        for (const QString &s : std::as_const(secret)) QVERIFY2(open.contains(s), qPrintable(s));
        page()->setAddressesHidden(true);
        const QString hidden = everyText();
        for (const QString &s : std::as_const(secret)) QVERIFY2(!hidden.contains(s), qPrintable(s));
        QVERIFY(hidden.contains(QStringLiteral("hidden")));
        // the labels of the pictures: with other names the pictures are the same, so no name is drawn (the test's map:
        // in the demo's crowd of dots no label may find room, and the last line would prove nothing)
        tab()->showMap(testMap(), demoHistory());
        const QImage answersBefore = answers()->picture().toImage(), treeBefore = tree()->picture().toImage();
        NetworkMap other = testMap();
        renameEveryUser(other);
        tab()->showMap(other, demoHistory());
        QVERIFY(answers()->draws() > 0);
        QCOMPARE(answers()->picture().toImage(), answersBefore);
        QCOMPARE(tree()->picture().toImage(), treeBefore);
        page()->setAddressesHidden(false);
        QVERIFY(answers()->picture().toImage() != answersBefore);       // shown: the names are drawn
    }

    // [maps-3] "Open for" counts on the one clock: the wall clock, and while the tab is paused the moment of Pause
    void pauseFreezesOpenFor()
    {
        maptest::FixedClock wall(kNow);
        tab()->showMap(testMap(), {});
        QCOMPARE(cell(QStringLiteral("link-1"), "Open For"), fmt::etaText(22 * 60));
        wall.set(kNow + kMinute);
        QCOMPARE(cell(QStringLiteral("link-1"), "Open For"), fmt::etaText(23 * 60));
        QVERIFY(maptest::markOf(tree(), QStringLiteral("link-1"))->tipText().endsWith(QStringLiteral("Open for ") + fmt::etaText(23 * 60)));
        pauseButton()->click();
        QVERIFY(tab()->isPaused());
        wall.set(kNow + 10 * kMinute);
        QCOMPARE(cell(QStringLiteral("link-1"), "Open For"), fmt::etaText(23 * 60));   // paused: the moment of Pause
        QVERIFY(maptest::markOf(tree(), QStringLiteral("link-1"))->tipText().endsWith(QStringLiteral("Open for ") + fmt::etaText(23 * 60)));
        QVERIFY(maptest::markOf(tree(), kServer)->tipText().endsWith(QStringLiteral("Open for ") + fmt::etaText(181 * 60)));
        pauseButton()->click();
        QVERIFY(!tab()->isPaused() && tab()->view()->ageTickRunning());
        tab()->showMap(testMap(), {});                                  // (live: the core's map came back)
        QCOMPARE(cell(QStringLiteral("link-1"), "Open For"), fmt::etaText(32 * 60));   // live: the wall clock again
    }

    void pause()
    {
        QVERIFY(pauseButton() && !pauseButton()->isHidden());
        tab()->showMap(testMap(), {});                                  // on the screen: not the map of the core
        tree()->hits();
        const int before = tree()->draws();
        pauseButton()->click();
        QVERIFY(net()->networkMap(mapIdOf(Net::Soulseek)).nodes.isEmpty());   // nobody watches
        tree()->hits();
        QCOMPARE(tree()->draws(), before + 1);                          // drawn once, at the moment of Pause
        const int draws = tree()->draws();
        emit net()->networkMapChanged(mapIdOf(Net::Soulseek));
        QVERIFY(!answers()->hits().isEmpty());                          // the picture stays
        tree()->hits();
        QCOMPARE(tree()->draws(), draws);
        QVERIFY(maptest::markOf(tree(), QStringLiteral("link-1")));     // the test's map, not the core's
        pauseButton()->click();
        QVERIFY(!net()->networkMap(mapIdOf(Net::Soulseek)).nodes.isEmpty());
    }

    // [maps-3] M5: the same map again draws nothing; a changed one draws
    void anUnchangedMapIsNotDrawnAgain()
    {
        NetworkMap m = testMap();
        const MapHistory h = searchesOfOthers(30, 400, 20);
        tab()->showMap(m, h);
        int draws[3];
        int i = 0;
        for (MapCanvas *c : {answers(), tree(), searches()}) {
            c->hits();
            draws[i++] = c->draws();
        }
        m.taken += 1000;
        tab()->showMap(m, h);
        i = 0;
        for (MapCanvas *c : {answers(), tree(), searches()}) {
            c->hits();
            QCOMPARE(c->draws(), draws[i++]);
        }
        setLevel(m, 7);
        tab()->showMap(m, h);
        tree()->hits();
        QCOMPARE(tree()->draws(), draws[1] + 1);
    }

    // the chart shows each step's sum per second (a step of 10 s: a tenth), drawn here again with those numbers; its tool
    // tip sums the last hour only, and a step the network was off adds nothing
    void theSearchesOfOthersPerSecond()
    {
        MapHistory h = searchesOfOthers(400, 400, 20);
        h.series[int(sm::Counter::Passed)][399] = -1;
        tab()->showMap(testMap(), h);
        const auto drawnWith = [&](double scale) {
            const QPixmap &shown = searches()->picture();
            QPixmap pm(shown.size());
            pm.setDevicePixelRatio(shown.devicePixelRatio());
            QPainter p(&pm);
            p.setFont(searches()->font());
            const QRect all(QPoint(0, 0), searches()->contentsRect().size());
            p.fillRect(all, color(keys::colors::GraphBackground));
            p.setPen(color(keys::colors::GraphText));
            mapdraw::history(&p, all, h,
                             {mapdraw::series(sm::Counter::Passed, keys::colors::MapKnown, scale), mapdraw::series(sm::Counter::Matched, keys::colors::MapGood, scale)});
            p.end();
            return pm.toImage();
        };
        QVERIFY(!searches()->hits().isEmpty());
        QCOMPARE(searches()->picture().toImage(), drawnWith(0.1));
        QVERIFY(searches()->picture().toImage() != drawnWith(6.0));     // per minute: other numbers
        QCOMPARE(searches()->hits().first().tipText(),
                 QStringLiteral("Searches of others in the last hour: %1\nYou had files for: %2").arg(fmt::number(359 * 400), fmt::number(360 * 20)));
    }

    // [maps-3] the panes are named by the one scheme and the splitters keep their sizes
    void namesAndSplitters()
    {
        auto *all = tab()->findChild<QSplitter *>(QStringLiteral("mapPanes_soulseek"));
        auto *right = tab()->findChild<QSplitter *>(QStringLiteral("mapPanesRight_soulseek"));
        QVERIFY(all && right && all->isVisible());
        const QList<int> sizes = all->sizes();
        all->setSizes({sizes.at(0) + sizes.at(1) - S(200), S(200)});
        emit all->splitterMoved(S(200), 1);
        const QString key = keys::ui::splitterKey(QStringLiteral("mapPanes_soulseek"));
        QCOMPARE(m_app.core->settings()->value(key).toByteArray(), all->saveState());
        all->setSizes(sizes);
        m_app.core->settings()->resetToDefaults(key);
        QVERIFY(m_app.core->settings()->value(key).toByteArray().isEmpty());
    }

    // each theme: the pictures are drawn again in its colours (a map whose dots do not touch: the demo's 109 do)
    void themes()
    {
        Settings *s = m_app.core->settings();
        tab()->showMap(testMap(), {});
        for (const char *id : {"classic-light", "modern-dark", "modern-light", "classic"}) {
            const int draws = tree()->draws();
            s->setValue(QString(keys::ui::Theme), QString::fromLatin1(id));
            QTRY_COMPARE(themes::Manager::instance()->appliedId(), QString::fromLatin1(id));
            tree()->grab();
            QVERIFY(tree()->draws() > draws);
            for (MapCanvas *c : {answers(), tree()}) {
                int checked = 0;
                const QString wrong = maptest::pixelsLie(c, &checked);
                QVERIFY2(wrong.isEmpty() && checked > 0, qPrintable(QLatin1String(id) + QLatin1String(": ") + wrong));
            }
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
            for (MapCanvas *c : {answers(), tree(), searches()}) {
                const QRectF pane(QPointF(0, 0), c->contentsRect().size());
                QVERIFY2(!c->hits().isEmpty(), qPrintable(c->objectName()));
                for (const MapHit &h : c->hits()) QVERIFY2(maptest::inside(pane, h), qPrintable(c->objectName() + QLatin1Char(' ') + h.tipText()));
            }
            for (const MapPane *p : tab()->findChildren<MapPane *>())
                QVERIFY2(p->legendFits(), qPrintable(QStringLiteral("%1: %2 px").arg(p->caption(), QString::number(p->width()))));
            for (const fit::Finding &f : fit::check(m_app.mw, false))
                QVERIFY2(!f.path.contains(QStringLiteral("mapPanes_soulseek")), qPrintable(f.describe()));
        }
        if (scale == 1.25) return;
        // [kadfit-618] the low windows (maptest::lowWindowLies), at 100, 150 and 200 %
        const QString low = maptest::lowWindowLies(m_app.mw, tab());
        QVERIFY2(low.isEmpty(), qPrintable(low));
    }

    // the most a map has: the time goes to the log; the bound only catches a hang
    void aFullMapIsDrawnQuickly()
    {
        NetworkMap m = demo();
        MapRun &r = m.runs.first();
        while (r.steps.size() < kMapMaxSteps) {
            MapStep s = r.steps.at(r.steps.size() % 100);
            s.node = QStringLiteral("user%1").arg(r.steps.size());
            r.steps << s;
        }
        while (m.nodes.size() < kMapMaxNodes) {
            MapNode n = m.nodes.last();
            n.id = QStringLiteral("many-%1").arg(m.nodes.size());
            n.name = QStringLiteral("user%1").arg(m.nodes.size());
            m.nodes << n;
        }
        tab()->showMap(m, demoHistory());
        double best = 1e9;
        for (int i = 0; i < 10; ++i) {
            QElapsedTimer t;
            for (MapCanvas *c : {answers(), tree(), searches()}) c->refresh();
            t.start();
            for (MapCanvas *c : {answers(), tree(), searches()}) c->hits();
            best = qMin(best, double(t.nsecsElapsed()) / 1e6);
        }
        qInfo("drawn in %.1f ms", best);
        QVERIFY2(best < 2000, qPrintable(QString::number(best)));
    }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstMapSoulseek t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_soulseek.moc"
