// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "I2P" of the Networks page with the demo core: its charts, its list, the words of the header, hidden
// addresses, Pause, the router of the user, a router that has told nothing yet, and every size and scale it has to fit.
// [maps-3] On the common base, on the pattern of tst_map_kad.cpp: the maps are built here (the builders below) and go
// through the tab (NetworkTab::showMap); whole cell texts, tool tips and header words; the colour of each line read from
// the picture with the probe colours of tests/ui/map_test_util.h, and the legend against them; the hints under the
// frame's sentence; an unchanged map that is not drawn again; the name of the splitter, which keeps its sizes.
#include <QtCore/QDateTime>
#include <QtCore/QRegularExpression>
#include <QtCore/QCryptographicHash>
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>

#include "mx/maps/i2p_map.h"
#include "mx/settings_keys.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/fit_check.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/theme.h"
#include "ui/kit/theme_manager.h"
#include "ui/kit/widgets.h"
#include "ui/models/roles.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"
#include "map_tab_checks.h"
#include "map_test_util.h"
#include "uib_helpers.h"

using namespace mx;
using namespace mx::ui;
namespace c = mx::keys::colors;

namespace {
// ------------------------------------------------------------------------------------------------ builders
// [maps-3] The ONE place of this suite that knows the parts of I2P's map ([maps-618] the typed i2pmap parts of
// mx/maps/i2p_map.h).
struct TContact {
    QString address;
    bool inbound = false;
    qint64 since = 0;
};
using TRouter = i2pmap::Router;        // what the router told; -1: not told
// a contact's id as the network has it: no address ([maps-618] the demo had the address)
QString idOf(const QString &address) { return QString::fromLatin1(QCryptographicHash::hash(address.toLatin1(), QCryptographicHash::Sha1).toHex()); }
NetworkMap makeMap(const QList<TContact> &contacts, const QStringList &trackers, const TRouter &router, bool ownRouter = false)
{
    NetworkMap m;
    i2pmap::Figures f;
    f.ownRouter = ownRouter;
    f.router = router;
    m.detail = f;
    for (const TContact &x : contacts) {
        MapNode n;
        n.address = x.address;
        n.id = idOf(x.address);
        i2pmap::Node d;
        d.kind = i2pmap::Kind::Contact;
        d.inbound = x.inbound;
        d.linkedSince = x.since;
        n.detail = d;
        m.nodes << n;
    }
    for (const QString &t : trackers) {
        MapNode n;
        n.address = t;
        n.id = QStringLiteral("tracker ") + t;
        i2pmap::Node d;
        d.kind = i2pmap::Kind::Tracker;
        n.detail = d;
        m.nodes << n;
    }
    return m;
}
// the counters of the last hour: each one with `value` in every step
MapHistory hour(const QMap<i2pmap::Counter, qint64> &values)
{
    MapHistory h;
    for (auto i = values.cbegin(); i != values.cend(); ++i) {
        QList<qint64> v;
        for (int k = 0; k < 360; ++k) v << i.value() + k % 3;
        h.series.insert(int(i.key()), v);
    }
    return h;
}
TRouter router(qint64 routers, qint64 in, qint64 out, qint64 transit, qint64 down, qint64 up, qint64 passed, i2pmap::Reach reach)
{
    return TRouter{routers, in, out, transit, down, up, passed, reach};
}
// ------------------------------------------------------------------------------------- (end of the builders)

QString address(char letter, const char *rest) { return QString(44, QLatin1Char(letter)) + QLatin1String(rest) + QStringLiteral(".b32.i2p"); }
const QString kOut = address('a', "outgoin"), kIn = address('b', "incomin"), kTracker = address('c', "tracker");
constexpr qint64 kSince = 1'790'000'000'000;
const TRouter kRouter = router(812, 6, 7, 14, 9000, 8000, 123456, i2pmap::Reach::Firewalled);
NetworkMap testMap() { return makeMap({{kOut, false, kSince}, {kIn, true, kSince + 60000}}, {kTracker}, kRouter); }
MapHistory testHour()
{
    using n = i2pmap::Counter;
    return hour({{n::Routers, 800}, {n::TunnelsIn, 6}, {n::TunnelsOut, 9}, {n::Transit, 14}});
}
QString plural(const char *text, int n) { return QCoreApplication::translate("NetworkMaps", text, nullptr, n); }
QString words(const char *text) { return QCoreApplication::translate("NetworkMaps", text); }
QString counted(const char *text, int n) { return QCoreApplication::translate("NetworkMaps", text, nullptr, n).arg(QString::number(n)); }

struct ProbeColors {
    mx::Settings *s;
    explicit ProbeColors(mx::Settings *settings) : s(settings) { maptest::setProbeColors(s); }
    ~ProbeColors() { maptest::clearProbeColors(s); }
};
} // namespace

class TstMapI2p : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkTab *tab() const { return page()->tab(Net::Unknown); }
    MapCanvas *tunnels() const { return tab()->findChild<MapCanvas *>(QStringLiteral("mapTunnels_i2p")); }
    MapCanvas *routers() const { return tab()->findChild<MapCanvas *>(QStringLiteral("mapRouters_i2p")); }
    static MapPane *paneOf(QWidget *content) { return qobject_cast<MapPane *>(content->parentWidget()); }
    QString cell(const QString &id, int column) const { return tab()->model()->indexOf(id).siblingAtColumn(column).data().toString(); }
    QString everyText() const
    {
        QStringList l{tab()->stateText()};
        const ServerModel *m = tab()->model();
        for (int r = 0; r < m->rowCount(); ++r)
            for (int col = 0; col < m->columnCount(); ++col) l << m->index(r, col).data().toString();
        for (MapCanvas *x : {tunnels(), routers()})
            for (const MapHit &h : x->hits()) l << h.id << h.tipText();
        return l.join(QLatin1Char('\n'));
    }
    // how many pixels of the picture are near this colour (a line of one pixel is drawn with antialiasing)
    static int pixelsOf(MapCanvas *x, const QColor &want)
    {
        const QImage im = x->picture().toImage();
        int n = 0;
        for (int y = 0; y < im.height(); ++y)
            for (int col = 0; col < im.width(); ++col) {
                const QColor p = im.pixelColor(col, y);
                n += qAbs(p.red() - want.red()) + qAbs(p.green() - want.green()) + qAbs(p.blue() - want.blue()) <= 90;
            }
        return n;
    }

private slots:
    void initTestCase()
    {
        m_app.start(m_dir.path());
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("i2p")));
        QVERIFY(tab() && tab()->panes() && tunnels() && routers());
        QTRY_VERIFY(tab()->findChild<QSplitter *>(QStringLiteral("mapPanes_i2p"))->isVisible());
    }
    void cleanupTestCase() { m_app.stop(); }

    // the words after the state, whole: the routers it knows, how it is reached, its traffic
    void theHeader()
    {
        tab()->showMap(testMap(), testHour());
        const QString s = tab()->stateText();
        const QString want = QStringList{QStringLiteral("routers known: 812"), coreText(QStringLiteral("firewalled")),
                                         words("%1 in, %2 out").arg(fmt::rateLong(9000), fmt::rateLong(8000))}
                                 .join(QStringLiteral(", "));
        QVERIFY2(s.endsWith(want), qPrintable(s + QLatin1String(" | ") + want));
        QVERIFY2(s.startsWith(QStringLiteral("Ready, ")), qPrintable(s));   // the demo core has no router to ask: "Ready"
        TRouter proxy;
        proxy.reach = i2pmap::Reach::Proxy;
        tab()->showMap(makeMap({}, {}, proxy), {});
        QVERIFY2(tab()->stateText().endsWith(words("through a proxy")), qPrintable(tab()->stateText()));
        // I2P is switched on in its settings: no box and no Connect
        QVERIFY(tab()->findChildren<QCheckBox *>().isEmpty());
        QVERIFY(!tab()->findChild<QPushButton *>(QStringLiteral("btnNetConnect_i2p")));
        QVERIFY(tab()->findChild<QPushButton *>(QStringLiteral("btnNetSettings_i2p")));
        // the same state on the strip, also after another tab was open
        page()->selectSubTab(QStringLiteral("kad"));
        tab()->refreshState();
        QCOMPARE(tab()->stateColor(), ServerModel::stateColor(ConnState::Connected));
        page()->selectSubTab(QStringLiteral("i2p"));
    }

    // [maps-3] each line in its colour, the legend names them, the tool tips say the figures now
    void theCharts()
    {
        const ProbeColors probe(m_app.core->settings());
        tab()->showMap(testMap(), testHour());
        for (MapCanvas *x : {tunnels(), routers()}) {
            QCOMPARE(x->message(), QString());
            QCOMPARE(x->hits().size(), 1);
            QVERIFY(x->hits().first().id.isEmpty());      // a chart is no row
        }
        const QList<QPair<QString, QString>> want{{QString(c::MapGood), QStringLiteral("to you")}, {QString(c::MapYou), QStringLiteral("from you")},
                                                  {QString(c::MapThey), QStringLiteral("passed on for others")}};
        QList<QPair<QString, QString>> legend;
        for (const LegendEntry &e : paneOf(tunnels())->legend()) legend << qMakePair(e.colorKey, e.text);
        QCOMPARE(legend, want);
        for (const auto &k : want) QVERIFY2(pixelsOf(tunnels(), color(k.first)) > 5, qPrintable(k.second));
        QVERIFY(pixelsOf(routers(), color(c::MapKnown)) > 5);
        // each counter has its own colour: only "to you" counted, only its colour is drawn
        using n = i2pmap::Counter;
        tab()->showMap(testMap(), hour({{n::TunnelsIn, 6}}));
        QVERIFY(pixelsOf(tunnels(), color(c::MapGood)) > 5);
        QCOMPARE(pixelsOf(tunnels(), color(c::MapYou)), 0);
        tab()->showMap(testMap(), hour({{n::TunnelsOut, 6}}));
        QCOMPARE(pixelsOf(tunnels(), color(c::MapGood)), 0);
        QVERIFY(pixelsOf(tunnels(), color(c::MapYou)) > 5);
        tab()->showMap(testMap(), hour({{n::Transit, 6}, {n::TunnelsIn, 1}}));
        QVERIFY(pixelsOf(tunnels(), color(c::MapThey)) > 5);
        // the tool tips, whole
        QCOMPARE(tunnels()->hits().first().tipText(),
                 QStringList({counted("Now: %1 tunnel(s) to you", 6) + QStringLiteral(", ") + counted("%1 from you", 7) + QStringLiteral(", ") + counted("%1 passed on for others", 14),
                              words("A tunnel is a way through several other routers. Those the router keeps for itself are counted too."),
                              words("Passed on is the traffic of others through your router. That is normal in I2P: it is encrypted, and nobody can read it here."),
                              words("Passed on since the router started: %1").arg(fmt::size(123456))})
                     .join(QLatin1Char('\n')));
        QVERIFY2(routers()->hits().first().tipText().startsWith(plural("Now: %n router(s)", 812) + QLatin1Char('\n')), qPrintable(routers()->hits().first().tipText()));
        tab()->showMap(makeMap({}, {}, TRouter{}), testHour());     // a router that told nothing
        QVERIFY(tunnels()->hits().first().tipText().startsWith(plural("Now: %1 tunnel(s) to you", 0).arg(QStringLiteral("?")) + QStringLiteral(", ") + plural("%1 from you", 0).arg(QStringLiteral("?")) +
                                                                QStringLiteral(", ") + plural("%1 passed on for others", 0).arg(QStringLiteral("?"))));
        QVERIFY(!tunnels()->hits().first().tipText().contains(QStringLiteral("since the router started")));
    }

    // the list, whole cells: the direction of each contact, the trackers of the settings
    void theList()
    {
        tab()->showMap(testMap(), testHour());
        ServerModel *m = tab()->model();
        QCOMPARE(m->rowCount(), 3);
        QStringList titles;
        for (int i = 0; i < m->columnCount(); ++i) titles << m->headerData(i, Qt::Horizontal, Qt::DisplayRole).toString();
        QCOMPARE(titles, (QStringList{QStringLiteral("Address"), QStringLiteral("Kind"), QStringLiteral("Direction"), QStringLiteral("State")}));
        QCOMPARE(cell(idOf(kOut), 0), kOut.left(8) + QStringLiteral("..."));
        QCOMPARE(cell(idOf(kOut), 1), QStringLiteral("OctoMX user"));
        QCOMPARE(cell(idOf(kOut), 2), QStringLiteral("Outgoing"));
        QCOMPARE(cell(idOf(kIn), 2), QStringLiteral("Incoming"));
        QCOMPARE(cell(idOf(kOut), 3), QStringLiteral("Linked since %1").arg(fmt::dateTime(QDateTime::fromMSecsSinceEpoch(kSince))));
        QCOMPARE(m->indexOf(idOf(kIn)).siblingAtColumn(3).data(SortRole).toLongLong(), kSince + 60000);   // by time, not by its words
        const QString tracker = QStringLiteral("tracker ") + kTracker;
        QCOMPARE(cell(tracker, 1), QStringLiteral("Tracker"));
        QCOMPARE(cell(tracker, 2), QString());
        QCOMPARE(cell(tracker, 3), QStringLiteral("Named in Settings, for torrents over I2P"));
        // the demo too: no open address anywhere, and no name of a router
        tab()->showMap(m_app.core->network()->networkMap(MapId::I2p), m_app.core->network()->mapHistory(MapId::I2p));
        const QString all = everyText();
        QVERIFY2(!QRegularExpression(QStringLiteral("\\d+\\.\\d+\\.\\d+\\.\\d+")).match(all).hasMatch(), qPrintable(all));
    }

    // Hide Addresses: no destination, whole or in part, in the list, the tips or the header
    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(tab(), MapId::I2p, m_app.core->network());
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
        tab()->showMap(m_app.core->network()->networkMap(MapId::I2p), m_app.core->network()->mapHistory(MapId::I2p));   // the demo core's data
        const QString lies = maptest::numericSortLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        tab()->showMap(m_app.core->network()->networkMap(MapId::I2p), m_app.core->network()->mapHistory(MapId::I2p));   // the demo core's data
        const QString lies = maptest::labelsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(MapId::I2p), m_app.core->network()->mapHistory(MapId::I2p));   // the demo core's data
        const QString lies = maptest::numbersFitLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        tab()->showMap(m_app.core->network()->networkMap(MapId::I2p), m_app.core->network()->mapHistory(MapId::I2p));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), tab(), {QStringLiteral("Tracker"), QStringLiteral("Outgoing"), QStringLiteral("Incoming"), QStringLiteral("OctoMX user")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        tab()->showMap(m_app.core->network()->networkMap(MapId::I2p), m_app.core->network()->mapHistory(MapId::I2p));   // the demo core's data
        const QString lies = maptest::longNumbersLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(MapId::I2p), m_app.core->network()->mapHistory(MapId::I2p));   // the demo core's data
        const QString lies = maptest::textsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-3] Hide Addresses in all four places, on the demo map of the core (maptest::hiddenLies)
    void hiddenInAllFourPlaces()
    {
        NetworkService *s = m_app.core->network();
        const NetworkMap m = s->networkMap(MapId::I2p);
        tab()->showMap(m, s->mapHistory(MapId::I2p));
        const QString lies = maptest::hiddenLies(page(), tab(), maptest::addressesOf(m));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    void hiddenAddresses()
    {
        tab()->showMap(testMap(), testHour());
        QVERIFY(everyText().contains(kOut.left(8)));
        page()->setAddressesHidden(true);
        tab()->showMap(testMap(), testHour());   // (the tab draws again with the core's map)
        const QString all = everyText();
        for (const QString &a : {kOut, kIn, kTracker}) QVERIFY2(!all.contains(a.left(8)), qPrintable(all));
        QVERIFY2(!all.contains(QStringLiteral(".i2p")), qPrintable(all));
        page()->setAddressesHidden(false);
        tab()->showMap(testMap(), testHour());
        QVERIFY(everyText().contains(kIn.left(8)));
    }

    void pause()
    {
        auto *b = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_i2p"));
        QVERIFY(b && b->isVisible());
        b->click();
        QVERIFY(tab()->isPaused());
        QVERIFY(m_app.core->network()->networkMap(MapId::I2p).detail.isEmpty());   // nobody watches
        tunnels()->hits();                     // [maps-618] Pause draws once (the frozen instant), then nothing
        const int draws = tunnels()->draws();
        emit m_app.core->network()->networkMapChanged(MapId::I2p);
        tunnels()->hits();
        QCOMPARE(tunnels()->draws(), draws);
        b->click();
        const NetworkMap i2p = m_app.core->network()->networkMap(MapId::I2p);   // kept: no typed read of a temporary map
        QVERIFY(i2p.detail.get<i2pmap::Figures>());
    }

    // [maps-3] the hints come from the map alone and stay under the frame's sentence
    void theHints()
    {
        using n = i2pmap::Counter;
        const QString fill = words("The charts fill while the I2P router runs."), own = words("You use your own I2P router: it does not tell OctoMX these numbers, its own pages show them.");
        // a router that has told nothing yet
        tab()->showMap(makeMap({}, {}, TRouter{}), {});
        for (MapCanvas *x : {tunnels(), routers()}) QCOMPARE(x->message(), fill);
        QCOMPARE(tab()->view()->headerWords(makeMap({}, {}, TRouter{})), QString());
        // one value is no line, two are
        MapHistory h;
        h.series.insert(int(n::Routers), {-1, 90});
        tab()->showMap(makeMap({}, {}, TRouter{}), h);
        QCOMPARE(routers()->message(), fill);
        h.series.insert(int(n::Routers), {-1, 90, 95});
        tab()->showMap(makeMap({}, {}, TRouter{}), h);
        QCOMPARE(routers()->message(), QString());
        QCOMPARE(tunnels()->message(), fill);
        // the tunnels one way are a line
        tab()->showMap(makeMap({}, {}, TRouter{}), hour({{n::TunnelsOut, 6}}));
        QCOMPARE(tunnels()->message(), QString());
        QCOMPARE(routers()->message(), fill);
        // the user's own router tells none, whatever the hour before it had
        tab()->showMap(makeMap({}, {}, TRouter{}, true), testHour());
        for (MapCanvas *x : {tunnels(), routers()}) QCOMPARE(x->message(), own);
        // switched off: the frame's sentence covers the hint, which is back when the frame has none
        NetworkView *v = tab()->view();
        v->showFrame(QStringLiteral("I2P is switched off."));
        for (MapCanvas *x : {tunnels(), routers()}) {
            QCOMPARE(x->message(), QStringLiteral("I2P is switched off."));
            QCOMPARE(x->hint(), own);
        }
        v->showFrame(QString());
        QCOMPARE(tunnels()->message(), own);
        tab()->showMap(testMap(), testHour());
        for (MapCanvas *x : {tunnels(), routers()}) QCOMPARE(x->message(), QString());
    }

    // [maps-3] M5: the same map and history again draw nothing; a changed history draws
    void anUnchangedMapIsNotDrawnAgain()
    {
        NetworkMap m = testMap();
        tab()->showMap(m, testHour());
        tunnels()->hits();
        routers()->hits();
        const int t = tunnels()->draws(), r = routers()->draws();
        m.taken += 1000;
        tab()->showMap(m, testHour());
        tunnels()->hits();
        routers()->hits();
        QCOMPARE(tunnels()->draws(), t);
        QCOMPARE(routers()->draws(), r);
        MapHistory h = testHour();
        h.series[int(i2pmap::Counter::TunnelsIn)].last() += 1;
        tab()->showMap(m, h);
        tunnels()->hits();
        QCOMPARE(tunnels()->draws(), t + 1);
    }

    // [maps-3] the splitter is named by the one scheme, starts from its design share (scaled) and keeps the user's
    void namesAndSplitters()
    {
        auto *s = tab()->findChild<QSplitter *>(QStringLiteral("mapPanes_i2p"));
        QVERIFY(s && s->isVisible());
        const QList<int> before = s->sizes();
        QVERIFY2(qAbs(qRound(100.0 * before.at(0) / (before.at(0) + before.at(1))) - 60) <= 3, qPrintable(QString::number(before.at(0))));
        const int all = before.at(0) + before.at(1);
        s->setSizes({all / 2, all - all / 2});
        emit s->splitterMoved(all / 2, 1);
        const QString key = keys::ui::splitterKey(QStringLiteral("mapPanes_i2p"));
        QCOMPARE(m_app.core->settings()->value(key).toByteArray(), s->saveState());
        s->setSizes(before);
        m_app.core->settings()->resetToDefaults(key);
        QVERIFY(m_app.core->settings()->value(key).toByteArray().isEmpty());
    }

    void sizes()
    {
        for (const QSize s : {QSize(1024, 689), QSize(800, 600)}) {
            m_app.mw->resize(s);
            QTRY_COMPARE(m_app.mw->size(), s);
            QCoreApplication::sendPostedEvents(nullptr, QEvent::LayoutRequest);
            for (MapPane *p : tab()->findChildren<MapPane *>()) {
                QVERIFY2(p->legendFits(), qPrintable(QStringLiteral("%1 at %2").arg(p->caption()).arg(s.width())));
                QVERIFY(p->content()->height() > S(60));
            }
            QVERIFY(tab()->rect().contains(tab()->panes()->parentWidget()->geometry()));
            for (const fit::Finding &x : fit::check(m_app.mw, false))
                QVERIFY2(!x.widget || !page()->isAncestorOf(x.widget) || x.kind == fit::Kind::Header, qPrintable(x.describe()));
        }
        m_app.mw->resize(1024, 689);
    }

    // in every theme the lines are drawn in that theme's colours, and the three of the tunnels differ
    void everyTheme()
    {
        const QList<themes::Entry> all = themes::Manager::instance()->available();
        for (const themes::Entry &e : all) {
            QString error;
            QVERIFY2(themes::Manager::instance()->choose(e.id, &error), qPrintable(error));
            tab()->showMap(testMap(), testHour());
            tab()->view()->redraw();
            QCOMPARE(tunnels()->message(), QString());
            const QColor a = color(c::MapGood), b = color(c::MapYou), t = color(c::MapThey);
            QVERIFY2(a != b && b != t && a != t, qPrintable(e.id));
            for (const QColor &x : {a, b, t}) QVERIFY2(pixelsOf(tunnels(), x) > 5, qPrintable(e.id + QLatin1Char(' ') + x.name()));
        }
        QString error;
        QVERIFY2(themes::Manager::instance()->choose(QStringLiteral("classic"), &error), qPrintable(error));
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
            initTestCase();
            if (QTest::currentTestFailed()) return;
        }
        tab()->showMap(testMap(), testHour());
        const QString low = maptest::lowWindowLies(m_app.mw, tab());
        QVERIFY2(low.isEmpty(), qPrintable(low));
    }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstMapI2p t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_i2p.moc"
