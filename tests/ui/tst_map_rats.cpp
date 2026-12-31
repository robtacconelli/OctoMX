// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the Rats tab with the demo core: the picture and the list belong together, every state has its word,
// distance and size say what they should, hidden addresses, Pause, empty maps, wild claims, themes and scales.
// [maps-3] On the common base: the look of every peer and every line (marks and pixels), the legend against the picture,
// "Connected" on the one clock that Pause stops (tests/ui/map_test_util.h).
#include <QtCore/QTemporaryDir>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMenu>
#include <QtWidgets/QPushButton>

#include <cmath>

#include "map_tab_checks.h"
#include "map_test_util.h"
#include "uib_helpers.h"
#include "mx/maps/rats_map.h"
#include "mx/settings_keys.h"
#include "ui/kit/fit_check.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/theme.h"
#include "ui/kit/theme_manager.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"

using namespace mx;
using namespace mx::ui;

class TstMapRats : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkTab *tab() const { return page()->tab(Net::Rats); }
    NetworkService *net() const { return m_app.core->network(); }
    MapCanvas *peers() const { return tab()->findChild<MapCanvas *>(QStringLiteral("mapPeers_rats")); }
    MapCanvas *answers() const { return tab()->findChild<MapCanvas *>(QStringLiteral("mapAnswers_rats")); }
    static MapHit hitOf(MapCanvas *c, const QString &id)
    {
        const MapHit *h = maptest::markOf(c, id);
        if (h) return *h;
        for (const MapHit &x : c->hits())                       // a bar: a row with its tool tip
            if (x.id == id) return x;
        return {};
    }
    QString cell(const QString &id, const char *title) const
    {
        const ServerModel *m = tab()->model();
        for (int c = 0; c < m->columnCount(); ++c)
            if (m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString() == QLatin1String(title))
                return m->indexOf(id).siblingAtColumn(c).data().toString();
        return QStringLiteral("no such column");
    }
    static MapNode node(const QString &id, int ms, qint64 torrents, ratsmap::Answer answer = ratsmap::Answer::GaveResults)
    {
        MapNode n;
        n.id = id;
        ratsmap::Node d;
        d.firstResultMs = ms;
        d.torrents = torrents;
        d.newest = answer;
        n.detail = d;
        n.place = QByteArray::fromHex("2000000000000000");   // all on one ray
        return n;
    }
    static double wayOut(MapCanvas *c, const QString &id)
    {
        const QPointF d = hitOf(c, id).area.center() - QRectF(QPointF(0, 0), c->contentsRect().size()).center();
        return std::hypot(d.x(), d.y());
    }
    void openTheTab()
    {
        m_app.start(m_dir.path());
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("rats")));
        QVERIFY(tab()->panes() && peers() && answers());
    }
    void showDemo() const { tab()->showMap(net()->networkMap(mapIdOf(Net::Rats)), {}); }

private slots:
    void initTestCase()
    {
        openTheTab();
    }

    void everyPeerIsADotAndARow()
    {
        const NetworkMap map = net()->networkMap(mapIdOf(Net::Rats));
        QVERIFY(map.nodes.size() >= 15);
        QCOMPARE(tab()->model()->rowCount(), int(map.nodes.size()));   // a server and its dot are one row
        QSet<ratsmap::Answer> states;
        for (const MapNode &n : map.nodes) {
            states << n.detail.get<ratsmap::Node>()->newest;
            const MapHit h = hitOf(peers(), n.id);
            QVERIFY2(!h.area.isEmpty() && h.tipText().contains(n.id.left(12)), qPrintable(n.id));
            QVERIFY(QRectF(QPointF(0, 0), peers()->contentsRect().size()).contains(h.area));
            QVERIFY(!cell(n.id, "Last Search").isEmpty() && !cell(n.id, "Opened").isEmpty() && !cell(n.id, "Linked For").isEmpty());
        }
        QCOMPARE(states, (QSet<ratsmap::Answer>{ratsmap::Answer::NotAsked, ratsmap::Answer::GaveResults, ratsmap::Answer::NothingNew,
                                                ratsmap::Answer::GaveNothing}));
        QCOMPARE(map.runs.size(), 1);
        for (const MapStep &s : map.runs.first().steps) QVERIFY(tab()->model()->indexOf(s.node).isValid());
        // the words of the header: the plugin's own, and what the map adds
        QVERIFY2(tab()->stateText().contains(QStringLiteral("torrents indexed")), qPrintable(tab()->stateText()));
        QVERIFY(tab()->stateText().contains(QStringLiteral("DHT nodes: 231")));
        QVERIFY(tab()->stateText().contains(QStringLiteral("you offer no index")));
    }

    void theListSaysItInWords()
    {
        const NetworkMap map = net()->networkMap(mapIdOf(Net::Rats));
        for (const MapNode &n : map.nodes) {
            const QString last = cell(n.id, "Last Search");
            const ratsmap::Node &d = *n.detail.get<ratsmap::Node>();
            if (d.newest == ratsmap::Answer::GaveResults) QVERIFY(last.contains(QStringLiteral(" new, ")));
            if (d.newest == ratsmap::Answer::NothingNew) QVERIFY(last.startsWith(QStringLiteral("nothing new")));
            if (d.newest == ratsmap::Answer::GaveNothing) QCOMPARE(last, QStringLiteral("gave nothing"));   // never "failed"
            if (d.newest == ratsmap::Answer::NotAsked) QCOMPARE(last, QStringLiteral("not asked"));
            if (d.link == ratsmap::Link::Relay) {
                QCOMPARE(cell(n.id, "Address"), QStringLiteral("through another user"));
                QCOMPARE(cell(n.id, "Link"), QStringLiteral("relayed"));
            }
            QCOMPARE(cell(n.id, "First Result").isEmpty(), d.firstResultMs < 0);
        }
    }

    void pictureAndList()
    {
        const QString id = net()->networkMap(mapIdOf(Net::Rats)).nodes.at(3).id;
        const QPoint at = hitOf(peers(), id).area.center().toPoint() + peers()->contentsRect().topLeft();
        QTest::mouseClick(peers(), Qt::LeftButton, {}, at);
        QCOMPARE(tab()->list()->selectedSourceRows().size(), 1);
        QCOMPARE(tab()->model()->rowAt(tab()->list()->selectedSourceRows().first()).id, id);
        QCOMPARE(peers()->selected(), id);
        QCOMPARE(answers()->selected(), id);      // the ring is in both panes
        const QString other = net()->networkMap(mapIdOf(Net::Rats)).nodes.at(5).id;
        tab()->selectNode(other);
        QCOMPARE(peers()->selected(), other);
        // the menu of a dot has the entries of its row
        uib::armMenu();
        emit peers()->menuAt(other, m_app.mw->mapToGlobal(QPoint(50, 50)));
        QMenu *m = uib::waitMenu("a dot of the Rats map");
        QVERIFY(m);
        QStringList entries;
        for (const QAction *a : m->actions())
            if (!a->isSeparator() && a->isEnabled()) entries << a->text().remove(QLatin1Char('&'));
        for (const char *want : {"Disconnect", "Copy Address", "Copy ID", "Hide Addresses"}) QVERIFY2(entries.contains(QLatin1String(want)), want);
        m->close();
        tab()->selectNode(QString());
        QVERIFY(peers()->selected().isEmpty());
    }

    void distanceIsTimeAndSizeIsTorrents()
    {
        NetworkMap map;
        map.nodes << node(QStringLiteral("fast"), 150, 1000) << node(QStringLiteral("slow"), 1500, 1000) << node(QStringLiteral("slowest"), 9000000, 1000)
                  << node(QStringLiteral("none"), -1, 1000, ratsmap::Answer::NotAsked) << node(QStringLiteral("silent"), 150, 1000, ratsmap::Answer::GaveNothing)
                  << node(QStringLiteral("unknown"), 400, -1) << node(QStringLiteral("many"), 400, 5000000)
                  << node(QStringLiteral("wild"), 400, Q_INT64_C(9000000000000000000));
        tab()->showMap(map, {});
        QVERIFY(wayOut(peers(), QStringLiteral("fast")) < wayOut(peers(), QStringLiteral("slow")));
        QVERIFY(wayOut(peers(), QStringLiteral("slow")) < wayOut(peers(), QStringLiteral("slowest")));
        QVERIFY(wayOut(peers(), QStringLiteral("slowest")) < wayOut(peers(), QStringLiteral("none")));
        QCOMPARE(wayOut(peers(), QStringLiteral("silent")), wayOut(peers(), QStringLiteral("none")));
        const auto size = [&](const char *id) { return hitOf(peers(), QLatin1String(id)).area.width(); };
        QVERIFY(size("unknown") < size("fast") && size("fast") < size("many"));
        QVERIFY(size("wild") <= S(38) + 0.01);     // a claim of any number covers no more than this
        // a peer stays where it is when another one comes
        const QPointF before = hitOf(peers(), QStringLiteral("slow")).area.center();
        map.nodes.prepend(node(QStringLiteral("new one"), 7000, 9000000));
        tab()->showMap(map, {});
        QCOMPARE(hitOf(peers(), QStringLiteral("slow")).area.center(), before);
        showDemo();
    }

    void whileASearchRuns()
    {
        NetworkMap map;
        map.nodes << node(QStringLiteral("aaaa"), -1, 10, ratsmap::Answer::Waiting);
        MapRun run;
        run.subject = QStringLiteral("big <b>buck</b>");
        run.started = 1000;
        MapStep s;
        s.node = QStringLiteral("aaaa");
        s.detail = ratsmap::Step{ratsmap::Answer::Waiting, 0, 0};
        run.steps << s;
        map.runs << run;
        tab()->showMap(map, {});
        auto *pane = qobject_cast<MapPane *>(peers()->parentWidget());
        const auto words = [&] {
            QStringList l;
            for (const LegendEntry &e : pane->legend()) l << e.text;
            return l;
        };
        QVERIFY(words().contains(QStringLiteral("nothing yet")) && !words().contains(QStringLiteral("gave nothing")));
        QVERIFY(hitOf(answers(), QStringLiteral("aaaa")).tipText().contains(QStringLiteral("nothing yet")));
        QCOMPARE(qobject_cast<MapPane *>(answers()->parentWidget())->caption(), QStringLiteral("Results for \"big <b>buck</b>\""));
        showDemo();
        QVERIFY(words().contains(QStringLiteral("gave nothing")) && !words().contains(QStringLiteral("nothing yet")));
    }

    void emptyMaps()
    {
        tab()->showMap({}, {});
        QVERIFY(!peers()->message().isEmpty());
        QCOMPARE(answers()->message(), QStringLiteral("Search for something: the map shows who answers."));
        QVERIFY(peers()->hits().isEmpty());
        // peers, but no search yet: they stand on the edge and the other pane says what to do
        NetworkMap map;
        map.nodes << node(QStringLiteral("a"), -1, 10, ratsmap::Answer::NotAsked);
        tab()->showMap(map, {});
        QVERIFY(peers()->message().isEmpty() && !answers()->message().isEmpty());
        showDemo();
        QVERIFY(peers()->message().isEmpty() && answers()->message().isEmpty());
        // switched off: the frame's sentence stays
        net()->setEnabled(Net::Rats, false);
        page()->selectSubTab(QStringLiteral("overview"));
        page()->selectSubTab(QStringLiteral("rats"));
        QCOMPARE(peers()->message(), QStringLiteral("Rats is switched off."));
        QCOMPARE(answers()->message(), peers()->message());
        net()->setEnabled(Net::Rats, true);
        net()->connectNetwork(Net::Rats);
        QTRY_VERIFY(net()->status(Net::Rats).state != ConnState::Disabled);
        page()->selectSubTab(QStringLiteral("overview"));
        page()->selectSubTab(QStringLiteral("rats"));
        QTRY_VERIFY(peers()->message().isEmpty());
    }

    // [maps-3] every peer has the look of what it did for the newest search, every line the look of its link, "You" is
    // in the middle; the legend names what is drawn
    void eachPeerHasTheLookOfItsAnswer()
    {
        namespace c = keys::colors;
        using mapdraw::Look;
        using mapdraw::Shape;
        const QHash<ratsmap::Answer, Look> want{{ratsmap::Answer::GaveResults, {c::MapGood, Shape::Full}}, {ratsmap::Answer::NothingNew, {c::MapKnown, Shape::SquareRing}},
                                                {ratsmap::Answer::Waiting, {c::MapWaiting, Shape::Ring}}, {ratsmap::Answer::GaveNothing, {c::MapIdle, Shape::Ring}},
                                                {ratsmap::Answer::NotAsked, {c::MapIdle, Shape::SquareRing}}};
        maptest::setProbeColors(m_app.core->settings());
        const NetworkMap map = net()->networkMap(mapIdOf(Net::Rats));
        QSet<QString> links;
        for (const MapNode &n : map.nodes) {
            const ratsmap::Node &d = *n.detail.get<ratsmap::Node>();
            const MapHit *h = maptest::markOf(peers(), n.id);
            QVERIFY2(h, qPrintable(n.id + QLatin1String(" is not drawn")));
            QVERIFY2(h->look == want.value(d.newest), qPrintable(n.id + QLatin1String(": ") + maptest::lookName(h->look)));
            links << QString(d.link == ratsmap::Link::Relay ? c::MapRelayed : d.inbound ? c::MapThey : c::MapIdle);
        }
        QSet<QString> drawnLinks, centre;
        for (const MapHit &h : maptest::marks(peers())) {
            if (h.look.shape == Shape::Line) drawnLinks << QString(h.look.colorKey);
            if (h.id.isEmpty() && h.look.shape != Shape::Line) centre << maptest::lookName(h.look);
        }
        QCOMPARE(drawnLinks, links);
        QCOMPARE(centre, QSet<QString>{QStringLiteral("colors/mapYou Full")});
        QVERIFY(links.contains(QString(c::MapRelayed)) && links.contains(QString(c::MapThey)));   // the demo has both
        // the legend: no state that is not drawn, no state drawn without its word (outgoing lines and "You" need none)
        const QString lies = maptest::legendLies(peers(), qobject_cast<MapPane *>(peers()->parentWidget()), {},
                                                 {QStringLiteral("colors/mapIdle Line"), QStringLiteral("colors/mapYou Full")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        QCOMPARE(maptest::nodes(peers()).size(), map.nodes.size());
        int checked = 0;
        const QString wrong = maptest::pixelsLie(peers(), &checked);
        QVERIFY2(wrong.isEmpty() && checked > 3, qPrintable(wrong));
        const QImage im = peers()->picture().toImage();
        QCOMPARE(im.pixelColor(QRectF(QPointF(0, 0), peers()->contentsRect().size()).center().toPoint()).name(), QStringLiteral("#ffaa01"));   // "You"
        // the bars: new and repeated in their keys
        QCOMPARE(qobject_cast<MapPane *>(answers()->parentWidget())->legend().at(0).colorKey, QString(c::MapGood));
        QCOMPARE(qobject_cast<MapPane *>(answers()->parentWidget())->legend().at(1).colorKey, QString(c::MapKnown));
        maptest::clearProbeColors(m_app.core->settings());
    }

    // [maps-3] "Connected" counts on the one clock: the wall clock, the time of the map while the tab is paused
    void connectedOnTheOneClock()
    {
        maptest::FixedClock wall(1'800'000'000'000);
        NetworkMap map = net()->networkMap(mapIdOf(Net::Rats));
        map.taken = 1'800'000'000'000;
        const QString id = map.nodes.first().id;
        map.nodes.first().detail.edit<ratsmap::Node>().linkedSince = 1'800'000'000'000 - 125'000;
        tab()->showMap(map, {});
        QCOMPARE(cell(id, "Linked For"), fmt::etaText(125));
        wall.set(1'800'000'060'000);
        QCOMPARE(cell(id, "Linked For"), fmt::etaText(185));             // the list asks again at every tick
        auto *b = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_rats"));
        b->click();
        QVERIFY(tab()->isPaused());
        wall.set(1'800'000'600'000);
        QCOMPARE(cell(id, "Linked For"), fmt::etaText(185));             // paused: the moment of Pause
        b->click();
        QVERIFY(tab()->view()->ageTickRunning());
        showDemo();
    }

    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(tab(), mapIdOf(Net::Rats), m_app.core->network());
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
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Rats)), m_app.core->network()->mapHistory(mapIdOf(Net::Rats)));   // the demo core's data
        const QString lies = maptest::numericSortLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Rats)), m_app.core->network()->mapHistory(mapIdOf(Net::Rats)));   // the demo core's data
        const QString lies = maptest::labelsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Rats)), m_app.core->network()->mapHistory(mapIdOf(Net::Rats)));   // the demo core's data
        const QString lies = maptest::numbersFitLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Rats)), m_app.core->network()->mapHistory(mapIdOf(Net::Rats)));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), tab(), {QStringLiteral("You"), QStringLiteral("you called"), QStringLiteral("they called"), QStringLiteral("not asked")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Rats)), m_app.core->network()->mapHistory(mapIdOf(Net::Rats)));   // the demo core's data
        const QString lies = maptest::longNumbersLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Rats)), m_app.core->network()->mapHistory(mapIdOf(Net::Rats)));   // the demo core's data
        const QString lies = maptest::textsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-2 the Forget of the search history takes the words of the searches off the tab, paused or not, on
    // the screen or not (maptest::forgetLies, on the runs of the demo core)
    void forgetInOneForm()
    {
        QStringList words;
        const NetworkMap demoMap = m_app.core->network()->networkMap(mapIdOf(Net::Rats));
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
        const NetworkMap m = s->networkMap(mapIdOf(Net::Rats));
        tab()->showMap(m, s->mapHistory(mapIdOf(Net::Rats)));
        const QString lies = maptest::hiddenLies(page(), tab(), maptest::addressesOf(m));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    void hiddenAddresses()
    {
        const NetworkMap map = net()->networkMap(mapIdOf(Net::Rats));
        page()->setAddressesHidden(true);
        QStringList texts{tab()->stateText()};
        for (MapCanvas *c : {peers(), answers()})
            for (const MapHit &h : c->hits()) texts << h.tipText();
        const ServerModel *m = tab()->model();
        for (int r = 0; r < m->rowCount(); ++r)
            for (int c = 0; c < m->columnCount(); ++c) texts << m->index(r, c).data().toString();
        const QString all = texts.join(QLatin1Char('\n'));
        for (const MapNode &n : map.nodes) {
            QVERIFY2(!all.contains(n.id.left(6)), qPrintable(n.id));
            QVERIFY2(n.address.isEmpty() || !all.contains(n.address.section(QLatin1Char(':'), 0, 0)), qPrintable(n.address));
        }
        page()->setAddressesHidden(false);
        QVERIFY(hitOf(peers(), map.nodes.first().id).tipText().contains(map.nodes.first().address));
    }

    void pause()
    {
        auto *b = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_rats"));
        QVERIFY(b && !b->isHidden());
        NetworkMap other;                                       // on the screen: not the map of the core
        other.nodes << node(QStringLiteral("other"), 300, 10);
        tab()->showMap(other, {});
        b->click();
        peers()->grab();
        const int draws = peers()->draws();
        emit net()->networkMapChanged(mapIdOf(Net::Rats));
        peers()->grab();
        QCOMPARE(peers()->draws(), draws);
        QVERIFY(maptest::markOf(peers(), QStringLiteral("other")));
        b->click();                                             // the map of the core again
        peers()->grab();
        QVERIFY(peers()->draws() > draws);
        QVERIFY(!maptest::markOf(peers(), QStringLiteral("other")));
    }

    void manyPeersAreDrawnFast()
    {
        NetworkMap map;
        for (int i = 0; i < kMapMaxNodes; ++i) {
            MapNode n = node(QStringLiteral("%1aaaaaaaa").arg(i, 6, 16, QLatin1Char('0')), 100 + i * 3, i * 1000);
            n.place = QByteArray::fromHex(QByteArray::number(i * 2097143u, 16).rightJustified(8, '0') + "00000000");
            map.nodes << n;
        }
        tab()->showMap(map, {});
        QElapsedTimer t;
        t.start();
        int dots = 0;
        for (const MapHit &h : maptest::marks(peers())) dots += h.look.shape != mapdraw::Shape::Line;
        QCOMPARE(dots, kMapMaxNodes + 1);   // and you
        qInfo("%d peers drawn in %lld ms", kMapMaxNodes, t.elapsed());
        QVERIFY(t.elapsed() < 1000);              // measured without a load: see the line above
        showDemo();
    }

    // each theme: the picture is drawn again in its colours, and every state differs from the background
    void themes()
    {
        Settings *s = m_app.core->settings();
        for (const char *id : {"classic-light", "modern-dark", "modern-light", "classic"}) {
            const int draws = peers()->draws();
            s->setValue(QString(keys::ui::Theme), QString::fromLatin1(id));
            QTRY_COMPARE(themes::Manager::instance()->appliedId(), QString::fromLatin1(id));
            const QImage im = peers()->grab().toImage();
            QVERIFY(peers()->draws() > draws);
            const QColor back = color(keys::colors::GraphBackground);
            for (const auto &k : {keys::colors::MapGood, keys::colors::MapKnown, keys::colors::MapWaiting, keys::colors::MapIdle, keys::colors::MapThey,
                                  keys::colors::MapRelayed, keys::colors::MapYou})
                QVERIFY2(color(k) != back, qPrintable(QLatin1String(id) + QLatin1Char(' ') + QString(k)));
            // the middle is "You"
            QCOMPARE(im.pixelColor(QRectF(peers()->contentsRect()).center().toPoint()), color(keys::colors::MapYou));
            int checked = 0;
            const QString wrong = maptest::pixelsLie(peers(), &checked);
            QVERIFY2(wrong.isEmpty() && checked > 0, qPrintable(QLatin1String(id) + QLatin1String(": ") + wrong));
        }
    }

    // at each scale, in a window of 800 and of 1024 (a new window: the scale is chosen at the start): the legends have
    // room, no text of the panes is cut, no dot leaves its pane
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
        for (const QSize &size : {QSize(800, 600), QSize(1024, 689)}) {
            m_app.mw->resize(SS(size.width(), size.height()));
            QTest::qWait(30);
            const QRectF pane(QPointF(0, 0), peers()->contentsRect().size());
            QVERIFY(peers()->hits().size() > 15);
            for (const MapHit &h : peers()->hits()) QVERIFY2(maptest::inside(pane, h), qPrintable(h.tipText()));
            for (const MapPane *p : tab()->findChildren<MapPane *>())
                QVERIFY2(p->legendFits(), qPrintable(QStringLiteral("%1: %2 px").arg(p->caption()).arg(p->width())));
            for (const fit::Finding &f : fit::check(m_app.mw, false))
                QVERIFY2(!f.path.contains(QStringLiteral("mapPanes_rats")), qPrintable(f.describe()));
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
    TstMapRats t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_rats.moc"
