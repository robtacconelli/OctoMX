// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-3] The common base of the network maps (src/ui/pages/maps/network_view.h and its parts): the sentence rule of a
// canvas, present() and an unchanged map, the one clock and its tick, the splitters kept as saveState() with sizes
// scaled from the design, the one naming scheme, Copy ID, the column builder, the keyed list of lookups, the sums over
// the history and the axes, tool tips made on hover, the picture in the pixels of the screen, and the test helper of
// the pictures itself (tests/ui/map_test_util.h). Runs with a pixel ratio of 2 (QT_SCALE_FACTOR, see main()).
#include <QtCore/QTemporaryDir>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtGui/QHelpEvent>
#include <QtGui/QPainter>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMenu>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>

#include "map_test_util.h"
#include "mx/settings_keys.h"
#include "ui/kit/format.h"
#include "ui/kit/scale.h"
#include "ui/kit/theme.h"
#include "ui/models/roles.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_clock.h"
#include "ui/pages/maps/map_columns.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/maps/run_list_model.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"
#include "uib_helpers.h"

using namespace mx;
using namespace mx::ui;
using mapdraw::Look;
using mapdraw::Shape;
namespace colors = mx::keys::colors;

namespace {

// a view made only for this test: one canvas, counts what the base asks of it
class ProbeView : public NetworkView {
public:
    explicit ProbeView(NetworkTab *tab) : NetworkView(tab)
    {
        canvas = addCanvas(QStringLiteral("probe"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paint(p, r, hits); }, NoRows);
    }
    void showMap(const NetworkMap &map, const MapHistory &) override
    {
        ++shown;
        setHint(canvas, map.nodes.isEmpty() ? QStringLiteral("No node yet.") : QString());
    }
    void paint(QPainter &p, const QRect &, QList<MapHit> &hits) const
    {
        for (const MapNode &n : map().nodes) mapdraw::node(&p, hits, n.id, QPointF(20, 20), 10, {colors::MapGood, Shape::Full});
    }
    using NetworkView::partName;
    using NetworkView::setHint;
    using NetworkView::setHints;
    MapCanvas *canvas = nullptr;
    int shown = 0;
};

// [maps-3] a view with a word of the clock: one canvas drawn with the clock, one not, and what the base tells it
class ClockView : public ProbeView {
public:
    explicit ClockView(NetworkTab *tab) : ProbeView(tab)
    {
        timed = addCanvas(QStringLiteral("timed"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paint(p, r, hits); }, NoRows);
        drawWithClock(timed);
    }
    void clockMoved() override { ++moved; }
    MapCanvas *timed = nullptr;
    int moved = 0;
};

NetworkMap oneNode(const QString &id)
{
    NetworkMap m;
    MapNode n;
    n.id = id;
    m.nodes << n;
    return m;
}

MapRun run(const QString &id, int asked = 0)
{
    MapRun r;
    r.id = id;
    r.asked = asked;
    return r;
}

QStringList ids(const RunListModel &m)
{
    QStringList l;
    for (int i = 0; i < m.rowCount(); ++i) l << m.index(i, 0).data(IdRole).toString();
    return l;
}

} // namespace

class TstMapBase : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkTab *tab() const { return page()->tab(Net::Rats); }
    void openRats()
    {
        m_app.start(m_dir.path());
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("rats")));
        QTRY_VERIFY(tab()->panes());
        QTest::qWait(30);
    }

private slots:
    void initTestCase()
    {
        QCOMPARE(qApp->devicePixelRatio(), 2.0);   // main() asks for it
        openRats();
    }

    // ------------------------------------------------------------------------------------------- the canvas
    void theSentenceRule()
    {
        MapCanvas c;
        c.resize(200, 100);
        int painted = 0;
        c.setPainter([&](QPainter &, const QRect &, QList<MapHit> &) { ++painted; });
        c.hits();
        QCOMPARE(painted, 1);
        c.setHint(QStringLiteral("No lookup yet."));
        QCOMPARE(c.message(), QStringLiteral("No lookup yet."));
        c.hits();
        const int draws = c.draws();
        c.setFrame(QStringLiteral("Kad is switched off."));     // the frame covers the hint
        QCOMPARE(c.message(), QStringLiteral("Kad is switched off."));
        QCOMPARE(c.hint(), QStringLiteral("No lookup yet."));
        c.hits();
        QCOMPARE(c.draws(), draws + 1);
        c.setHint(QStringLiteral("Another hint."));              // under the frame: nothing to draw
        c.setFrame(QStringLiteral("Kad is switched off."));      // the same sentence: nothing to draw
        c.hits();
        QCOMPARE(c.draws(), draws + 1);
        c.setFrame(QString());
        QCOMPARE(c.message(), QStringLiteral("Another hint."));
        c.setHint(QString());
        QVERIFY(c.message().isEmpty());
        c.hits();
        QCOMPARE(painted, 2);                                     // a sentence draws no picture
    }

    void tipsAreMadeOnHover()
    {
        MapCanvas c;
        c.resize(200, 100);
        int made = 0;
        c.setPainter([&](QPainter &p, const QRect &, QList<MapHit> &hits) {
            mapdraw::node(&p, hits, QStringLiteral("a"), QPointF(50, 50), 20, {colors::MapGood, Shape::Full}, [&made] { ++made; return QStringLiteral("tip"); });
            mapdraw::mark(&p, hits, QPointF(150, 50), 20, {colors::MapBad, Shape::Full});   // only a picture
        });
        c.show();
        QVERIFY(QTest::qWaitForWindowExposed(&c));
        QCOMPARE(c.hits().size(), 2);
        QCOMPARE(made, 0);
        const QPoint at = (c.hits().first().area.center() + c.contentsRect().topLeft()).toPoint();
        QHelpEvent e(QEvent::ToolTip, at, c.mapToGlobal(at));
        QCoreApplication::sendEvent(&c, &e);
        QCOMPARE(made, 1);
        QVERIFY(!c.hits().at(1).isTarget());                      // a click there finds nothing
        QSignalSpy picked(&c, &MapCanvas::picked);
        QTest::mouseClick(&c, Qt::LeftButton, {}, (c.hits().at(1).area.center() + c.contentsRect().topLeft()).toPoint());
        QCOMPARE(picked.first().first().toString(), QString());
    }

    // M7: the picture has the pixels of the screen
    void thePictureHasTheScreensPixels()
    {
        MapCanvas c;
        c.resize(200, 100);
        c.setPainter([](QPainter &p, const QRect &, QList<MapHit> &hits) { mapdraw::cell(&p, hits, QRectF(10, 10, 30, 30), {colors::MapGood, Shape::Square}); });
        c.show();
        QVERIFY(QTest::qWaitForWindowExposed(&c));
        QCOMPARE(c.devicePixelRatioF(), 2.0);
        QCOMPARE(c.picture().devicePixelRatio(), 2.0);
        QCOMPARE(c.picture().size(), c.contentsRect().size() * 2);
        int checked = 0;
        QCOMPARE(maptest::pixelsLie(&c, &checked), QString());
        QCOMPARE(checked, 1);
    }

    // the helper finds a look noted right and drawn wrong, and a legend that names what is not there
    void theHelperFindsLies()
    {
        MapCanvas c;
        c.resize(200, 100);
        c.setPainter([](QPainter &p, const QRect &, QList<MapHit> &hits) {
            mapdraw::cell(&p, hits, QRectF(10, 10, 30, 30), {colors::MapGood, Shape::Square});
            p.fillRect(QRectF(60, 10, 30, 30), color(colors::MapBad));                       // drawn by hand ...
            hits << MapHit{QStringLiteral("x"), QRectF(60, 10, 30, 30), {}, {}, {colors::MapGood, Shape::Square}};   // ... noted as good
        });
        int checked = 0;
        QVERIFY(maptest::pixelsLie(&c, &checked).contains(QStringLiteral("x at")));
        QCOMPARE(checked, 2);
        MapPane pane(QStringLiteral("caption"), new QWidget);
        pane.setLegend({legendEntry({colors::MapGood, Shape::Square}, QStringLiteral("good")), legendEntry({colors::MapBad, Shape::Ring}, QStringLiteral("bad"))});
        QCOMPARE(maptest::legendLies(&c, &pane), QStringLiteral("in the legend, not drawn: colors/mapBad Ring"));
        QCOMPARE(maptest::legendLies(&c, &pane, {QStringLiteral("colors/mapBad Ring")}), QString());
        pane.setLegend({});
        QCOMPARE(maptest::legendLies(&c, &pane), QStringLiteral("drawn, not in the legend: colors/mapGood Square"));
    }

    // [maps-3] a ring too small to be round is still hollow, as the legend draws it: a filled cell is another state
    void aSmallRingStaysHollow()
    {
        MapCanvas c;
        c.resize(100, 40);
        c.setPainter([](QPainter &p, const QRect &, QList<MapHit> &hits) {
            p.fillRect(QRect(0, 0, 100, 40), color(colors::GraphBackground));
            mapdraw::cell(&p, hits, QRectF(10, 10, 4, 4), {colors::MapBad, Shape::Ring});
            mapdraw::cell(&p, hits, QRectF(30, 10, 4, 4), {colors::MapWaiting, Shape::SquareRing});
            mapdraw::cell(&p, hits, QRectF(50, 10, 4, 4), {colors::MapGood, Shape::Full});
        });
        const QImage im = c.picture().toImage();
        const qreal ratio = c.picture().devicePixelRatio();
        const auto at = [&](double x, double y) { return im.pixelColor((QPointF(x, y) * ratio).toPoint()); };
        const QColor back = color(colors::GraphBackground);
        QCOMPARE(at(12, 12), back);                                // the middle of each ring: the background
        QCOMPARE(at(32, 12), back);
        QCOMPARE(at(10.5, 12), color(colors::MapBad));             // its edge: its colour
        QCOMPARE(at(52, 12), color(colors::MapGood));              // a dot that small: filled
    }

    // [maps-3] D3: a line drawn over a dot is found (lines first, then the dots), whatever colour it has; the right order
    // passes, and a line beside the dot is no lie
    void theHelperFindsALineOverADot()
    {
        for (const bool lineLast : {true, false}) {
            MapCanvas c;
            c.resize(200, 100);
            c.setPainter([lineLast](QPainter &p, const QRect &, QList<MapHit> &hits) {
                const auto link = [&] { mapdraw::line(&p, hits, QPointF(10, 50), QPointF(190, 50), {colors::MapGood, Shape::Line}); };
                if (!lineLast) link();
                mapdraw::node(&p, hits, QStringLiteral("dot"), QPointF(100, 50), 12, {colors::MapGood, Shape::Full});
                mapdraw::node(&p, hits, QStringLiteral("beside"), QPointF(100, 20), 12, {colors::MapBad, Shape::Full});
                if (lineLast) link();
            });
            int checked = 0;
            const QString lies = maptest::pixelsLie(&c, &checked);
            if (lineLast) QVERIFY2(lies.contains(QStringLiteral("dot at 100,50 is crossed by a line drawn after it")) && !lies.contains(QLatin1String("beside")), qPrintable(lies));
            else QVERIFY2(lies.isEmpty() && checked == 2, qPrintable(lies));
        }
    }

    // ------------------------------------------------------------------------------------------- the view
    void presentDrawsOnlyWhatChanged()
    {
        auto *v = new ProbeView(tab());
        QCOMPARE(v->canvas->objectName(), QStringLiteral("mapProbe_rats"));
        QCOMPARE(v->partName(QStringLiteral("panesLeft")), QStringLiteral("mapPanesLeft_rats"));
        v->canvas->resize(100, 60);
        const NetworkMap a = oneNode(QStringLiteral("a"));
        v->present(QString(), a, {});
        QCOMPARE(v->shown, 1);
        v->canvas->hits();
        const int draws = v->canvas->draws();
        NetworkMap later = a;
        later.taken = 5000;                                       // only the time of the read
        v->present(QString(), later, {});
        v->canvas->hits();
        QCOMPARE(v->shown, 1);
        QCOMPARE(v->canvas->draws(), draws);
        QCOMPARE(v->map().taken, 5000);
        MapHistory h;
        h.stepMs = 10000;
        h.series.insert(1, {1, 2});
        v->present(QString(), later, h);                          // the history alone changed
        QCOMPARE(v->shown, 2);
        v->canvas->hits();
        QCOMPARE(v->canvas->draws(), draws + 1);
        v->redraw();                                              // Hide Addresses: drawn again, and shown again
        v->canvas->hits();
        QCOMPARE(v->canvas->draws(), draws + 2);
        v->present(QString(), later, h);
        QCOMPARE(v->shown, 3);
        // the frame's sentence over the view's hint, both kept apart
        v->present(QString(), {}, {});
        QCOMPARE(v->canvas->message(), QStringLiteral("No node yet."));
        v->present(QStringLiteral("Rats is switched off."), {}, {});
        QCOMPARE(v->shown, 4);                                    // the frame alone shows no map again
        QCOMPARE(v->canvas->message(), QStringLiteral("Rats is switched off."));
        QCOMPARE(v->canvas->hint(), QStringLiteral("No node yet."));
        v->present(QString(), {}, {});
        QCOMPARE(v->canvas->message(), QStringLiteral("No node yet."));
        v->setHints(QStringLiteral("one for all"));
        QCOMPARE(v->canvas->hint(), QStringLiteral("one for all"));
        delete v;
    }

    // the one clock: wall, or the time of the map while paused; ages in words
    void theOneClock()
    {
        maptest::FixedClock wall(1'800'000'000'000);
        QCOMPARE(mapclock::wall(), 1'800'000'000'000);
        QCOMPARE(mapclock::ageSeconds(1'800'000'000'000, 1'799'999'990'000), 10);
        QCOMPARE(mapclock::ageSeconds(1'800'000'000'000, 0), -1);   // 0: not known
        QCOMPARE(mapclock::ageSeconds(1'800'000'000'000, 1'800'000'005'000), 0);   // a clock of another computer ahead
        QCOMPARE(mapclock::ageText(1'800'000'000'000, 0), QString());
        QCOMPARE(mapclock::ageText(1'800'000'000'000, 1'799'999'990'000), maptest::agoWords(10));
        QCOMPARE(mapclock::durationText(1'800'000'000'000, 1'799'999'700'000), fmt::etaText(300));
        NetworkView *v = tab()->view();
        NetworkMap m = tab()->view()->map();
        m.taken = 1'700'000'000'000;
        tab()->showMap(m, {});
        QCOMPARE(v->now(), 1'800'000'000'000);
        auto *pause = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_rats"));
        pause->click();
        QCOMPARE(v->now(), 1'800'000'000'000);                    // the moment of Pause (not the map's 1'700'...)
        wall.set(1'800'000'005'000);
        QCOMPARE(v->now(), 1'800'000'000'000);
        QCOMPARE(v->ageText(1'799'999'999'000), maptest::agoWords(1));
        pause->click();
        QCOMPARE(v->now(), 1'800'000'005'000);
        wall.set(0);
        QVERIFY(qAbs(mapclock::wall() - QDateTime::currentMSecsSinceEpoch()) < 5000);
    }

    // one tick, only while the tab is on the screen
    void theTickRunsWhileTheTabIsShown()
    {
        NetworkView *v = tab()->view();
        QVERIFY(v->ageTickRunning());
        QCOMPARE(NetworkView::kAgeTickMs, 1000);
        m_app.mw->showPage(QStringLiteral("search"));
        QVERIFY(!v->ageTickRunning());
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(v->ageTickRunning());
        QVERIFY(page()->selectSubTab(QStringLiteral("kad")));
        QVERIFY(!v->ageTickRunning());
        QVERIFY(page()->tab(Net::Kad)->view()->ageTickRunning());
        QVERIFY(page()->selectSubTab(QStringLiteral("rats")));
        QVERIFY(v->ageTickRunning());
    }

    // [maps-3] B: the tick draws again the canvases with a word of the clock and tells the view, the others not; nothing
    // while paused, nothing before the first map
    void theTickDrawsTheWordsOfTheClock()
    {
        auto *v = new ClockView(tab());
        v->canvas->resize(100, 60);
        v->timed->resize(100, 60);
        v->tickForTests();
        QCOMPARE(v->moved, 0);                                     // no map yet
        v->present(QString(), oneNode(QStringLiteral("a")), {});
        v->canvas->hits();
        v->timed->hits();
        const int plain = v->canvas->draws(), timed = v->timed->draws();
        v->tickForTests();
        v->canvas->hits();
        v->timed->hits();
        QCOMPARE(v->moved, 1);
        QCOMPARE(v->timed->draws(), timed + 1);
        QCOMPARE(v->canvas->draws(), plain);
        auto *pause = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_rats"));
        pause->click();
        v->tickForTests();
        v->timed->hits();
        QCOMPARE(v->moved, 1);
        QCOMPARE(v->timed->draws(), timed + 1);
        pause->click();
        v->tickForTests();
        v->timed->hits();
        QCOMPARE(v->moved, 2);
        QCOMPARE(v->timed->draws(), timed + 2);
        delete v;
    }

    // the splitter: the design sizes scaled the first time, then what the user left, as saveState()
    void splittersKeepTheirSizes()
    {
        auto *s = tab()->findChild<QSplitter *>(QStringLiteral("mapPanes_rats"));
        QVERIFY(s && s->isVisible());
        QVERIFY(m_app.core->settings()->value(keys::ui::splitterKey(s->objectName())).toByteArray().isEmpty());
        const QList<int> first = s->sizes();
        const double share = double(first.at(0)) / (first.at(0) + first.at(1));
        QVERIFY2(qAbs(share - 0.67) < 0.03, qPrintable(QString::number(share)));   // 670 : 330
        const int all = first.at(0) + first.at(1);
        s->setSizes({all / 4, all - all / 4});
        emit s->splitterMoved(all / 4, 1);
        const QByteArray kept = m_app.core->settings()->value(keys::ui::splitterKey(s->objectName())).toByteArray();
        QCOMPARE(kept, s->saveState());
        const QList<int> moved = s->sizes();
        m_app.stop();
        openRats();
        auto *again = tab()->findChild<QSplitter *>(QStringLiteral("mapPanes_rats"));
        QVERIFY(again);
        QVERIFY2(qAbs(again->sizes().at(0) - moved.at(0)) <= 2, qPrintable(QStringLiteral("%1 / %2").arg(QString::number(again->sizes().at(0)), QString::number(moved.at(0)))));
        m_app.core->settings()->resetToDefaults(keys::ui::splitterKey(QStringLiteral("mapPanes_rats")));
    }

    // Copy ID: one ID per line, off while addresses are hidden
    void copyId()
    {
        const ServerModel *m = tab()->model();
        QList<NetRow> rows{m->rowAt(m->index(0, 0)), m->rowAt(m->index(1, 0))};
        QMenu menu;
        tab()->view()->extendMenu(&menu, rows);
        QAction *copy = nullptr;
        for (QAction *a : menu.actions())
            if (a->text() == words::copyId()) copy = a;
        QVERIFY(copy && copy->isEnabled());
        copy->trigger();
        QCOMPARE(QGuiApplication::clipboard()->text(), rows.at(0).id + QLatin1Char('\n') + rows.at(1).id);
        page()->setAddressesHidden(true);
        QMenu hidden;
        tab()->view()->extendMenu(&hidden, rows);
        QVERIFY(!hidden.actions().isEmpty() && !hidden.actions().last()->isEnabled());
        page()->setAddressesHidden(false);
    }

    // ------------------------------------------------------------------------------------------- the parts
    void theColumnBuilder()
    {
        NetRow row;
        row.id = QStringLiteral("r");
        ColumnList l([](const NetRow &) { return QColor(Qt::red); });
        l.add(QStringLiteral("A"), 50, [](const NetRow &r) { return r.id; });
        l.add(QStringLiteral("B"), 60, [](const NetRow &) { return QStringLiteral("7"); }).right().sortBy([](const NetRow &) { return QVariant(7); });
        l.add(QStringLiteral("C"), 70, [](const NetRow &) { return QString(); }).fill().colorBy([](const NetRow &) { return QColor(Qt::blue); });
        const QList<RowColumn> &c = l.list();
        QCOMPARE(c.size(), 3);
        QCOMPARE(c.at(0).title, QStringLiteral("A"));
        QCOMPARE(c.at(0).width, 50);
        QCOMPARE(c.at(0).text(row), QStringLiteral("r"));
        QVERIFY(!c.at(0).right && !c.at(0).fill && !c.at(0).sort);
        QCOMPARE(c.at(0).color(row), QColor(Qt::red));             // the colour of the whole row
        QVERIFY(c.at(1).right && c.at(1).sort(row) == QVariant(7));
        QVERIFY(c.at(2).fill);
        QCOMPARE(c.at(2).color(row), QColor(Qt::blue));
    }

    // the keyed list of lookups: a row that stays keeps its place in the view (the selection stays with it)
    void theListOfLookupsIsKeyed()
    {
        RunListModel m({{QStringLiteral("Asked"), [](const MapRun &r) { return QString::number(r.asked); }, true}});
        m.setRuns({run(QStringLiteral("1")), run(QStringLiteral("2")), run(QStringLiteral("3"))});
        QCOMPARE(ids(m), (QStringList{QStringLiteral("1"), QStringLiteral("2"), QStringLiteral("3")}));
        QSignalSpy reset(&m, &QAbstractItemModel::modelReset), changed(&m, &QAbstractItemModel::dataChanged), moved(&m, &QAbstractItemModel::rowsMoved),
            inserted(&m, &QAbstractItemModel::rowsInserted), removed(&m, &QAbstractItemModel::rowsRemoved);
        QPersistentModelIndex two = m.index(1, 0);
        m.setRuns({run(QStringLiteral("4")), run(QStringLiteral("1")), run(QStringLiteral("2"), 5)});   // new, same, changed; 3 gone
        QCOMPARE(ids(m), (QStringList{QStringLiteral("4"), QStringLiteral("1"), QStringLiteral("2")}));
        QCOMPARE(reset.count(), 0);
        QCOMPARE(removed.count(), 1);
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(two.row(), 2);                                   // the row of "2" went with it
        QCOMPARE(m.index(2, 0).data().toString(), QStringLiteral("5"));
        QCOMPARE(m.index(2, 0).data(Qt::TextAlignmentRole).toInt() & Qt::AlignRight, int(Qt::AlignRight));
        m.setRuns({run(QStringLiteral("2"), 5), run(QStringLiteral("4")), run(QStringLiteral("1"))});   // a move up
        QCOMPARE(ids(m), (QStringList{QStringLiteral("2"), QStringLiteral("4"), QStringLiteral("1")}));
        QCOMPARE(moved.count(), 1);
        QCOMPARE(two.row(), 0);
        QCOMPARE(m.rowOf(QStringLiteral("1")), 2);
        QCOMPARE(m.rowOf(QStringLiteral("9")), -1);
#if defined(QT_NO_DEBUG)
        m.setRuns({run(QStringLiteral("7")), run(QStringLiteral("7"))});   // the precondition broken: one row per id
        QCOMPARE(ids(m), QStringList{QStringLiteral("7")});
#endif
    }

    // one sum over the history: -1 is a step when the network was off, it counts neither as 0 nor as a step
    void sumsSkipTheGaps()
    {
        const mapdraw::Sum s = mapdraw::sumOf({-1, 6, -1, 6});
        QCOMPARE(s.sum, 12);
        QCOMPARE(s.steps, 2);
        QCOMPARE(s.perMinute(10000), 36.0);                       // 12 in 20 s
        QCOMPARE(mapdraw::sumOf({5, 5, 5}, 2).sum, 10);
        QCOMPARE(mapdraw::sumOf({-1, -1}).perMinute(10000), 0.0);
        QCOMPARE(mapdraw::sumOf({}).steps, 0);
    }

    void theAxes()
    {
        QCOMPARE(mapdraw::labelStep(8, 400, 20), 1);
        QCOMPARE(mapdraw::labelStep(64, 100, 20), 16);
        QCOMPARE(mapdraw::labelStep(0, 100, 20), 1);
        QCOMPARE(mapdraw::timeStepMs(10000, 500, 50), 1000);
        QCOMPARE(mapdraw::timeStepMs(100, 500, 50), 200);          // never less than leastMs
        QCOMPARE(mapdraw::secondsLabel(2000, 1000), words::seconds(QStringLiteral("2")));
        QCOMPARE(mapdraw::secondsLabel(1500, 500), words::seconds(QStringLiteral("1") + fmt::decimalPoint() + QStringLiteral("5")));
        QCOMPARE(mapdraw::decades(1500), (QList<qint64>{1, 10, 100, 1000}));
        mapdraw::Spacer up(4);
        QVERIFY(up.fits(0, 10));
        QVERIFY(!up.fits(12, 10));                                 // 2 px after the last one: too close
        QVERIFY(up.fits(14, 10));
        mapdraw::Spacer down(4, true);
        QVERIFY(down.fits(100, 10));
        QVERIFY(!down.fits(88, 10));
        QVERIFY(down.fits(86, 10));
    }

    void sharedWords()
    {
        QCOMPARE(words::shownOf(1, 3), QStringLiteral("1 of 3 shown"));
        QCOMPARE(words::shownOf(20, 2000), QStringLiteral("20 of 2000 shown"));
        QCOMPARE(words::ms(48), QStringLiteral("48 ms"));
        QCOMPARE(words::copyId(), QStringLiteral("Copy ID"));
    }

    // [maps-3] how long ago, coarse and steady (map_clock.h): "just now" below 5 s, then seconds in steps of 5 (the text
    // changes at most every 5 s and never says "0 s ago"), then one unit only, never two
    void agesAreCoarseAndSteady()
    {
        static constexpr qint64 now = 1'800'000'000'000;
        const auto ago = [](qint64 s) { return mapclock::ageText(now, now - s * 1000); };
        QCOMPARE(ago(0), QStringLiteral("just now"));
        QCOMPARE(ago(4), QStringLiteral("just now"));
        QCOMPARE(ago(5), QStringLiteral("5 s ago"));
        QCOMPARE(ago(9), QStringLiteral("5 s ago"));
        QCOMPARE(ago(10), QStringLiteral("10 s ago"));
        QCOMPARE(ago(59), QStringLiteral("55 s ago"));
        QCOMPARE(ago(60), QStringLiteral("1 min ago"));
        QCOMPARE(ago(6 * 60 + 20), QStringLiteral("6 min ago"));
        QCOMPARE(ago(3599), QStringLiteral("59 min ago"));
        QCOMPARE(ago(3600), QStringLiteral("1 h ago"));
        QCOMPARE(ago(86399), QStringLiteral("23 h ago"));
        QCOMPARE(ago(86400), QStringLiteral("1 d ago"));
        QCOMPARE(ago(10 * 86400 + 5), QStringLiteral("10 d ago"));
        QCOMPARE(mapclock::ageText(now, now + 3000), QStringLiteral("just now"));   // a clock of another computer ahead
        QString last;
        int changes = 0;
        for (qint64 ms = 0; ms < 120'000; ms += 250) {   // a tick every 250 ms for two minutes
            const QString t = mapclock::ageText(now + ms, now);
            QVERIFY2(!t.contains(QLatin1String(" 0 s")) && !(t.contains(QLatin1String("min")) && t.contains(QLatin1String(" s "))), qPrintable(t));
            changes += t != last;
            last = t;
        }
        QCOMPARE(changes, 1 + 11 + 1);   // "just now", "5 s ago" ... "55 s ago", "1 min ago" (to 119 s)
        // a measured length stays exact
        QCOMPARE(mapclock::durationText(now, now - 380'000), fmt::etaText(380));
        QCOMPARE(mapclock::secondsText(1250, 2), QStringLiteral("1.25 s"));
        QCOMPARE(mapclock::secondsText(1250, 0), QStringLiteral("1 s"));
        QCOMPARE(mapclock::secondsNumber(2600, 0), QStringLiteral("3"));
    }

    // [maps-3] labels never cover each other or a dot: four places around a dot, then no more (Labels by cells)
    void labelsNeverOverlap()
    {
        QImage img(400, 300, QImage::Format_ARGB32);
        QPainter p(&img);
        // the oracle: the four places of map_draw.cpp, each checked against everything used before (no cells)
        const auto expected = [&p](const QList<QRectF> &dots, const QString &text, int tries) {
            const QFontMetrics fm(p.font());
            const double w = fm.horizontalAdvance(text) + S(2), h = fm.height();
            QList<QRectF> used = dots;
            int n = 0;
            for (int t = 0; t < tries; ++t)
                for (const QRectF &d : dots) {
                    const QPointF spots[] = {{d.center().x() - w / 2, d.bottom() + S(1)}, {d.center().x() - w / 2, d.top() - S(1) - h},
                                             {d.right() + S(3), d.center().y() - h / 2}, {d.left() - S(3) - w, d.center().y() - h / 2}};
                    for (const QPointF &s : spots) {
                        const QRectF a(s, QSizeF(w, h));
                        if (!QRectF(0, 0, 400, 300).contains(a)) continue;
                        if (std::any_of(used.begin(), used.end(), [&](const QRectF &u) { return u.intersects(a) && u != d; })) continue;
                        used << a;
                        ++n;
                        break;
                    }
                }
            return n;
        };
        // dots inside a cell, across the corners of four, and a crowd of them: as many labels as the oracle allows
        const QList<QList<QRectF>> cases{{QRectF(100, 100, 10, 10)}, {QRectF(45, 45, 6, 6)},
                                         {QRectF(90, 90, 8, 8), QRectF(100, 92, 8, 8), QRectF(110, 96, 8, 8), QRectF(95, 140, 8, 8), QRectF(140, 95, 8, 8)}};
        for (const QList<QRectF> &dots : cases)
            for (const QString &text : {QStringLiteral("x"), QStringLiteral("a longer label")}) {
                mapdraw::Labels labels(&p, img.rect());
                for (const QRectF &d : dots) labels.block(d);
                int put = 0;
                for (int t = 0; t < 6; ++t)
                    for (const QRectF &d : dots) put += labels.put(d, text, Qt::white);
                QCOMPARE(put, expected(dots, text, 6));
                QVERIFY(put > 0);
            }
    }

    // [maps-3] a canvas in a pane is named by the caption the pane paints, and describes the sentence it shows instead
    // of its picture
    void canvasesHaveAccessibleNames()
    {
        for (const NetworkTabInfo &t : networkTabs()) {
            NetworkTab *nt = page()->tab(t.net);
            for (MapCanvas *c : nt->findChildren<MapCanvas *>()) {
                const MapPane *pane = qobject_cast<MapPane *>(c->parentWidget());
                QVERIFY2(pane, qPrintable(c->objectName()));
                QCOMPARE(c->accessibleName(), pane->caption());
                QVERIFY2(!c->accessibleName().isEmpty(), qPrintable(c->objectName()));
            }
        }
        auto *v = new ProbeView(tab());
        new MapPane(QStringLiteral("Probe"), v->canvas);
        QCOMPARE(v->canvas->accessibleName(), QStringLiteral("Probe"));
        v->present(QString(), NetworkMap{}, {});
        QCOMPARE(v->canvas->accessibleDescription(), QStringLiteral("No node yet."));
        v->showFrame(QStringLiteral("The network is off."));
        QCOMPARE(v->canvas->accessibleDescription(), QStringLiteral("The network is off."));
        delete v->canvas->parentWidget();
        delete v;
    }

    void cleanupTestCase() { m_app.stop(); }
};

int main(int argc, char **argv)
{
    qputenv("QT_SCALE_FACTOR", "2");                              // M7: a screen with a pixel ratio of 2
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstMapBase t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_base.moc"
