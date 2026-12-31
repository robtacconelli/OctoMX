// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Web" of the Networks page with the demo core (docs/designs/network-maps/web.md): the three pictures and
// the list, clicks in both, Try Now, Switch On, Switch Off and Remove, Pause, hidden addresses, every scale and theme,
// maps with nothing in them and with far too much.
// [maps-3] On the common base: the look of every step and every field of the day (marks and pixels), the legends against
// the pictures, the ages on the one clock that Pause stops, the hint under the frame's sentence, an unchanged map that is
// not drawn again, the names of the panes (tests/ui/map_test_util.h). Every map of a test is made by the builders at the
// top: the one place that knows the fields of the model.
#include <QtCore/QElapsedTimer>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTimer>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>

#include "map_tab_checks.h"
#include "map_test_util.h"
#include "uib_helpers.h"
#include "mx/maps/web_map.h"
#include "mx/settings_keys.h"
#include "ui/kit/core_text.h"
#include "ui/kit/translation.h"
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
namespace wm = mx::webmap;
using mapdraw::Look;
using mapdraw::Shape;
namespace colors = mx::keys::colors;

namespace {
// ------------------------------------------------------------------------------------- the builders of maps
constexpr qint64 kNow = 1'800'000'000'000;
constexpr qint64 kMin = 60'000;

// [maps-2] the parts of the map (mx/maps/web_map.h)
using St = wm::StepState;
const wm::Node &web(const MapNode &n)
{
    static const wm::Node none;
    const wm::Node *d = n.detail.get<wm::Node>();
    return d ? *d : none;
}
const wm::Step &web(const MapStep &s)
{
    static const wm::Step none;
    const wm::Step *d = s.detail.get<wm::Step>();
    return d ? *d : none;
}
template<typename F> MapNode with(MapNode n, F change)
{
    wm::Node d = web(n);
    change(d);
    n.detail = d;
    return n;
}
template<typename F> MapStep with(MapStep s, F change)
{
    wm::Step d = web(s);
    change(d);
    s.detail = d;
    return s;
}

// an index; `answered` and `failed`: its last day, one character per field of 30 minutes, the newest last ('1' to '9',
// '.' for none)
MapNode index(const QString &id, wm::State state, int answerMs = 400, const QByteArray &answered = {}, const QByteArray &failed = {})
{
    MapNode n;
    wm::Node d;
    n.id = id;
    d.state = state;
    n.name = id.toUpper();
    n.address = QStringLiteral("https://%1.example/").arg(id);
    d.lastAnswerMs = state == wm::State::Answers ? answerMs : -1;
    d.lastGoodAnswer = state == wm::State::Answers ? kNow - 4 * kMin : 0;
    auto day = [](const QByteArray &s) {
        wm::Day b{};
        for (int i = 0; i < s.size() && i < wm::kFields; ++i) b[wm::kFields - s.size() + i] = s.at(i) == '.' ? 0 : quint8(s.at(i) - '0');
        return b;
    };
    d.answered = day(answered);
    d.failed = day(failed);
    d.lastCount = state == wm::State::Answers ? 12 : -1;
    n.detail = d;
    return n;
}
MapNode failing(MapNode n, const char *why, qint64 nextTry)
{
    return with(n, [&](wm::Node &d) {
        d.state = wm::State::Fails;
        d.lastAnswerMs = -1;
        d.why = MapReason{TypedText(QString::fromLatin1(why))};
        d.nextTry = nextTry;
    });
}
// a step of the search started at kNow - 1 min: asked after `asked` ms, first rows at `first`, done at `ended` (0: not yet)
MapStep step(const MapNode &n, St state, int asked, int first, int ended, int results = 0, int only = 0)
{
    MapStep s;
    wm::Step d;
    s.node = n.id;
    d.state = state;
    d.name = n.name;
    if (state == St::NotAsked) {
        d.notAsked = wm::NotAsked::SwitchedOff;
        s.detail = d;
        return s;
    }
    s.heardOf = kNow - kMin;
    s.asked = kNow - kMin + asked;
    s.answered = first > 0 ? kNow - kMin + first : 0;
    s.results = results;
    if (ended > 0) d.ended = kNow - kMin + ended;
    if (results > 0) d.onlyHere = only;
    s.detail = d;
    return s;
}
MapRun search(const QString &words, const QList<MapStep> &steps, bool done = true)
{
    MapRun r;
    r.id = QStringLiteral("1");
    r.subject = words;
    r.started = kNow - kMin;
    r.steps = steps;
    for (const MapStep &s : steps) {
        if (web(s).state == St::NotAsked) continue;
        ++r.asked;
        r.results += s.results;
        if (done) r.ended = qMax(r.ended, web(s).ended);
    }
    return r;
}
NetworkMap mapOf(const QList<MapNode> &nodes, const QList<MapRun> &runs = {}, qint64 countsSince = kNow - 30 * kMin)
{
    NetworkMap m;
    m.id = mapIdOf(Net::Web);
    m.taken = kNow;
    m.nodes = nodes;
    m.runs = runs;
    wm::Figures f;
    f.dayFrom = (wm::fieldOf(kNow) - wm::kFields + 1) * wm::kFieldMs;
    f.countsSince = countsSince;
    m.detail = f;
    return m;
}
// one index of every kind and a search with every end; the day counted for the last 26 hours
NetworkMap everyKind()
{
    const MapNode a = index(QStringLiteral("alpha"), wm::State::Answers, 300, "11.2", "...."), b = index(QStringLiteral("beta"), wm::State::Answers, 900, "1.", "..");
    const MapNode c = failing(index(QStringLiteral("gamma"), wm::State::Answers, 0, "1..", ".11"), "timed out", kNow + 12 * kMin);
    const MapNode d = index(QStringLiteral("delta"), wm::State::Answers, 200, "1", "."), e = index(QStringLiteral("epsilon"), wm::State::Answers, 500, "1", ".");
    const MapNode f = index(QStringLiteral("zeta"), wm::State::Answers), off = index(QStringLiteral("off"), wm::State::Off);
    return mapOf({a, b, c, d, e, f, off},
                 {search(QStringLiteral("free film"), {step(a, St::Found, 100, 2000, 9000, 40, 30), step(b, St::Nothing, 100, 0, 3000),
                                                       step(c, St::Failed, 100, 0, 5000), step(d, St::Stopped, 100, 4000, 7000, 3, 0),
                                                       step(e, St::OutOfTime, 100, 0, 20000), step(f, St::Waiting, 100, 0, 0),
                                                       step(off, St::NotAsked, 0, 0, 0)})},
                 kNow - 26 * 60 * kMin);
}
} // namespace

class TstMapWeb : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    int m_profile = 0;

    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkTab *tab() const { return page()->tab(Net::Web); }
    MapCanvas *canvas(const char *name) const { return tab()->findChild<MapCanvas *>(QLatin1String(name)); }
    MapCanvas *searchPic() const { return canvas("mapSearch_web"); }
    MapCanvas *resultsPic() const { return canvas("mapResults_web"); }
    MapCanvas *dayPic() const { return canvas("mapDay_web"); }
    QList<MapCanvas *> canvases() const { return {searchPic(), resultsPic(), dayPic()}; }
    static MapPane *paneOf(QWidget *content) { return qobject_cast<MapPane *>(content->parentWidget()); }
    NetworkMap demo() const { return m_app.core->network()->networkMap(mapIdOf(Net::Web)); }
    void show(const NetworkMap &m) const
    {
        tab()->view()->showFrame(QString());
        tab()->showMap(m, {});
    }
    void open()
    {
        m_app.start(m_dir.filePath(QString::number(++m_profile)));
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("web")));
        QVERIFY(tab()->panes() && searchPic() && resultsPic() && dayPic());
    }
    QString cell(const QString &id, const char *title) const
    {
        const ServerModel *m = tab()->model();
        for (int c = 0; c < m->columnCount(); ++c)
            if (m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString() == QLatin1String(title))
                return m->indexOf(id).siblingAtColumn(c).data().toString();
        return QStringLiteral("no such column");
    }
    // the row of a step, of a bar or of an index: the hit with its tool tip, not a mark
    static MapHit rowOf(MapCanvas *c, const QString &id)
    {
        for (const MapHit &h : c->hits())
            if (h.id == id && h.look.colorKey.isEmpty()) return h;
        return {};
    }
    static QString tipOf(MapCanvas *c, const QString &id) { return rowOf(c, id).tipText(); }
    static QStringList rowIds(MapCanvas *c)
    {
        QStringList l;
        for (const MapHit &h : c->hits())
            if (h.look.colorKey.isEmpty()) l << h.id;
        return l;
    }
    // the looks drawn in a row of a picture, in the order they were drawn
    static QStringList looksIn(MapCanvas *c, const MapHit &row)
    {
        QStringList l;
        for (const MapHit &h : maptest::marks(c))
            if (row.area.contains(h.area.center())) l << maptest::lookName(h.look);
        return l;
    }
    // how many pixels of an area have this colour (probe colours: each key its own)
    static int pixelsOf(MapCanvas *c, const QRectF &area, const QColor &want)
    {
        const QImage im = c->picture().toImage();
        const qreal ratio = c->picture().devicePixelRatio();
        int n = 0;
        for (qreal y = area.top(); y < area.bottom(); y += 1)
            for (qreal x = area.left(); x < area.right(); x += 1) n += im.pixelColor((QPointF(x, y) * ratio).toPoint()) == want ? 1 : 0;
        return n;
    }
    static QString lookName(QLatin1StringView key, Shape s) { return maptest::lookName(Look{key, s}); }

private slots:
    void init() { open(); }
    void cleanup() { m_app.stop(); }

    void picturesAndList()
    {
        const NetworkMap m = demo();
        QVERIFY(m.nodes.size() >= 8);
        QCOMPARE(tab()->model()->rowCount(), int(m.nodes.size()));       // a server and its node are one row
        QStringList ids;
        for (const MapNode &n : m.nodes) ids << n.id;
        QStringList drawn = rowIds(searchPic());
        drawn.sort();
        QStringList all = ids;
        all.sort();
        QCOMPARE(drawn, all);                                            // also those that were not asked
        ids.removeOne(QStringLiteral("second-hand"));                    // the one that is off comes last
        QCOMPARE(rowIds(dayPic()), ids << QStringLiteral("second-hand"));
        QCOMPARE(rowIds(resultsPic()).size(), 4);                        // those that found something
        QVERIFY(tipOf(resultsPic(), QStringLiteral("open-shelf")).contains(QLatin1String("48 only here, 6 also")));
        // [maps-618] the results without a hash are a part of all of them, compared by their link (not "only here")
        QVERIFY(tipOf(resultsPic(), QStringLiteral("open-shelf")).contains(QLatin1String("6 of them without a hash: compared by their link alone")));
        QVERIFY(!tipOf(resultsPic(), QStringLiteral("open-shelf")).contains(QLatin1String("count as only here")));
        // the numbers of every index add up as its first line says: only here + also from other indexes = its results
        static const QRegularExpression three(QStringLiteral("^.*: (\\d+) results?\\n(\\d+) only here, (\\d+) also from other indexes(?:\\n(\\d+) of them without a hash.*)?"),
                                              QRegularExpression::DotMatchesEverythingOption);
        for (const QString &id : rowIds(resultsPic())) {
            const QRegularExpressionMatch k = three.match(tipOf(resultsPic(), id));
            QVERIFY2(k.hasMatch(), qPrintable(tipOf(resultsPic(), id)));
            QCOMPARE(k.captured(2).toInt() + k.captured(3).toInt(), k.captured(1).toInt());
            QVERIFY(k.captured(4).toInt() <= k.captured(1).toInt());
        }
        QVERIFY(tipOf(resultsPic(), QStringLiteral("torrent-library")).contains(QLatin1String("more than OctoMX took")));
        const auto stepTip = [this](const char *id) { return tipOf(searchPic(), QLatin1String(id)); };
        QVERIFY(stepTip("open-shelf").contains(QLatin1String("54 results")) && stepTip("open-shelf").contains(QLatin1String("Done after 1")));
        QVERIFY(stepTip("distro-tracker").contains(QLatin1String("nothing found")));
        QVERIFY(stepTip("old-harbour").contains(QLatin1String("bot protection")));
        QVERIFY(stepTip("anime-corner").contains(QLatin1String("not for this kind of file")));
        QVERIFY(stepTip("second-hand").contains(QLatin1String("switched off")));
        QVERIFY(stepTip("my-index").contains(QLatin1String("it failed before")));

        // the day has more rows than the results: it gets more of the height
        QVERIFY(dayPic()->height() > resultsPic()->height() * 3 / 2);

        QCOMPARE(cell(QStringLiteral("open-shelf"), "State"), QStringLiteral("Ready"));
        QVERIFY(cell(QStringLiteral("open-shelf"), "Answer Time").endsWith(QLatin1String("480 ms")));
        QCOMPARE(cell(QStringLiteral("open-shelf"), "Results"), QStringLiteral("54"));
        QCOMPARE(cell(QStringLiteral("open-shelf"), "Next Try"), QString());
        QCOMPARE(cell(QStringLiteral("old-harbour"), "State"), QStringLiteral("Fails: HTTP 403, refused by the site's bot protection"));
        QCOMPARE(cell(QStringLiteral("old-harbour"), "Answer Time"), QString());
        QCOMPARE(cell(QStringLiteral("second-hand"), "State"), QStringLiteral("Switched off"));
        QCOMPARE(cell(QStringLiteral("second-hand"), "Last Answer"), QString());
    }

    // [maps-3] the header: one sentence
    void theHeader()
    {
        maptest::FixedClock wall(kNow);                // [maps-3] the maps of this suite are of kNow: the day moves on with the clock
        QCOMPARE(tab()->view()->headerWords(demo()), QStringLiteral("last search: 193 results, 140 from one index only"));
        QVERIFY2(tab()->stateText().endsWith(QStringLiteral("last search: 193 results, 140 from one index only")), qPrintable(tab()->stateText()));
        QVERIFY(tab()->view()->headerWords(mapOf({index(QStringLiteral("a"), wm::State::Answers)})).isEmpty());
    }

    // [maps-3] every step has the look of its end, the legend names what is drawn and nothing else, the pixels have those
    // colours; the same for the fields of the day, and the shares of a bar of results
    void eachStepHasTheLookOfItsEnd()
    {
        maptest::FixedClock wall(kNow);                // [maps-3] the maps of this suite are of kNow: the day moves on with the clock
        maptest::setProbeColors(m_app.core->settings());
        const NetworkMap m = everyKind();
        show(m);
        const QString waiting = lookName(colors::MapWaiting, Shape::Square);
        const QList<std::pair<QString, QStringList>> wanted{
            {QStringLiteral("alpha"), {waiting, lookName(colors::MapGood, Shape::Square)}},
            {QStringLiteral("beta"), {waiting, lookName(colors::MapKnown, Shape::Ring)}},
            {QStringLiteral("gamma"), {waiting, lookName(colors::MapBad, Shape::Full)}},
            {QStringLiteral("delta"), {waiting, lookName(colors::MapGood, Shape::Square), lookName(colors::MapWaiting, Shape::SquareRing)}},
            {QStringLiteral("epsilon"), {waiting, lookName(colors::MapWaiting, Shape::SquareRing)}},
            {QStringLiteral("zeta"), {waiting}},
            {QStringLiteral("off"), {}},
        };
        for (const auto &[id, looks] : wanted) {
            const MapHit row = rowOf(searchPic(), id);
            QVERIFY2(!row.area.isEmpty(), qPrintable(id));
            QCOMPARE(looksIn(searchPic(), row), looks);
        }
        QString lies = maptest::legendLies(searchPic(), paneOf(searchPic()));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        int checked = 0;
        QString wrong = maptest::pixelsLie(searchPic(), &checked);
        QVERIFY2(wrong.isEmpty() && checked >= 3, qPrintable(wrong));
        QStringList legend;
        for (const LegendEntry &e : paneOf(searchPic())->legend()) legend << e.text;
        QCOMPARE(legend, (QStringList{QStringLiteral("waiting"), QStringLiteral("results"), QStringLiteral("nothing found"), QStringLiteral("failed"),
                                      QStringLiteral("stopped")}));
        // without a stopped step there is no "stopped"
        NetworkMap plain = m;
        plain.runs.first().steps.removeAt(4);
        plain.runs.first().steps.removeAt(3);
        show(plain);
        lies = maptest::legendLies(searchPic(), paneOf(searchPic()));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));

        // the day: answered a full field, failed its upper half, not asked a line
        show(m);
        const MapHit alpha = rowOf(dayPic(), QStringLiteral("alpha")), gamma = rowOf(dayPic(), QStringLiteral("gamma"));
        QCOMPARE(looksIn(dayPic(), alpha).count(lookName(colors::MapGood, Shape::Square)), 3);
        QCOMPARE(looksIn(dayPic(), gamma).count(lookName(colors::MapBad, Shape::Square)), 2);
        lies = maptest::legendLies(dayPic(), paneOf(dayPic()));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
        wrong = maptest::pixelsLie(dayPic(), &checked);
        QVERIFY2(wrong.isEmpty() && checked > 0, qPrintable(wrong));

        // the results: the bar of alpha has 30 of 40 only here, the colours in that share
        const MapHit bar = rowOf(resultsPic(), QStringLiteral("alpha"));
        const int only = pixelsOf(resultsPic(), bar.area, QColor(maptest::probeColors().value(QString(colors::MapGood))));
        const int elsewhere = pixelsOf(resultsPic(), bar.area, QColor(maptest::probeColors().value(QString(colors::MapKnown))));
        QVERIFY2(elsewhere > 0 && qAbs(only - 3 * elsewhere) <= only / 10 + 30, qPrintable(QStringLiteral("%1 and %2").arg(QString::number(only), QString::number(elsewhere))));
        maptest::clearProbeColors(m_app.core->settings());
    }

    // [maps-3] before OctoMX counted the day has nothing: half an hour counted, so only the newest field has marks
    void theDayBeginsWhenOctoMXCounted()
    {
        maptest::FixedClock wall(kNow);                // [maps-3] the maps of this suite are of kNow: the day moves on with the clock
        NetworkMap m = everyKind();
        wm::Figures f = *m.detail.get<wm::Figures>();
        f.countsSince = kNow - 10 * kMin;
        m.detail = f;
        show(m);
        const MapHit alpha = rowOf(dayPic(), QStringLiteral("alpha"));
        const QList<MapHit> marks = maptest::marks(dayPic());
        QVERIFY(!marks.isEmpty());
        for (const MapHit &h : marks) QVERIFY2(h.area.left() > alpha.area.right() - alpha.area.width() / 8, qPrintable(maptest::lookName(h.look)));
        QVERIFY(paneOf(dayPic())->caption().startsWith(QLatin1String("The last day, counted since")));
        show(everyKind());
        QCOMPARE(paneOf(dayPic())->caption(), QStringLiteral("The last day"));
    }

    // [maps-3] D2, B: the day on the screen ends with the field of now(), not with the map's newest field. Hours without an
    // event bring no new map: the caption agrees with the day as drawn (counted since a time only while that time is in
    // it), and both move on with the tick, not while paused
    void theDayCaptionFollowsTheShiftedDay()
    {
        maptest::FixedClock wall(kNow);
        // OctoMX counts since the third field of the map's day
        show(mapOf({index(QStringLiteral("alpha"), wm::State::Answers, 300, "11", "..")}, {}, kNow - 45 * wm::kFieldMs));
        const QString counted = QStringLiteral("The last day, counted since");
        QVERIFY(paneOf(dayPic())->caption().startsWith(counted));
        // the right end of the newest answers, and the width of a field
        const auto newest = [this] {
            std::pair<double, double> rightAndWidth{0, 0};
            for (const MapHit &h : maptest::marks(dayPic()))
                if (h.look == Look{colors::MapGood, Shape::Square} && h.area.right() > rightAndWidth.first) rightAndWidth = {h.area.right(), h.area.width()};
            return rightAndWidth;
        };
        const auto [before, field] = newest();
        QVERIFY(field > 0);
        // four fields later the day on the screen begins after the start of the counting: it is counted all through
        const QString lie = maptest::clockLies(tab(), kNow, kNow + 4 * wm::kFieldMs, [this] { return paneOf(dayPic())->caption(); });
        QVERIFY2(lie.isEmpty(), qPrintable(lie));
        QCOMPARE(paneOf(dayPic())->caption(), QStringLiteral("The last day"));
        // the fields moved with it: the newest answers are four fields further left (the canvas draws when it is read)
        wall.set(kNow + 4 * wm::kFieldMs);
        const double after = newest().first;
        QVERIFY2(qAbs(before - after - 4 * field) <= field, qPrintable(QStringLiteral("%1 -> %2, a field %3").arg(before).arg(after).arg(field)));
    }

    // [maps-3] C3: indexes that do not fit get a line of their own for "and 3 more": no word of the day covers another
    void theWordsOfTheDayKeepApart()
    {
        maptest::FixedClock wall(kNow);
        QList<MapNode> nodes;
        for (int i = 0; i < 40; ++i) nodes << index(QStringLiteral("index%1").arg(i), wm::State::Answers, 300, "1", ".");
        show(mapOf(nodes));
        QStringList texts;
        for (const auto &t : maptest::textPlaces(dayPic())) texts << t.first;
        QVERIFY2(std::any_of(texts.cbegin(), texts.cend(), [](const QString &t) { return t.startsWith(QLatin1String("and ")); }), qPrintable(texts.join(QLatin1String(", "))));
        const QString overlap = maptest::wordsOverlap(dayPic());
        QVERIFY2(overlap.isEmpty(), qPrintable(overlap));
    }

    // [maps-3] the three strokes after the bar of an index that has more stay clear of its number (the demo: "Torrent
    // Library", 100 results and more, the longest bar)
    void theStrokesOfMoreKeepClearOfTheNumber()
    {
        maptest::setProbeColors(m_app.core->settings());
        show(demo());
        QRectF number;
        for (const auto &t : maptest::textPlaces(resultsPic()))
            if (t.first == QLatin1String("100")) number = t.second;
        QVERIFY(!number.isEmpty());
        const QColor elsewhere(maptest::probeColors().value(QString(colors::MapKnown)));
        QCOMPARE(pixelsOf(resultsPic(), number.adjusted(-1, 0, 0, 0), elsewhere), 0);
        QVERIFY(pixelsOf(resultsPic(), QRectF(0, number.top(), number.left() - 1, number.height()), elsewhere) > 0);   // the bar is there
        maptest::clearProbeColors(m_app.core->settings());
    }

    // [maps-3] the tips of the day: two sentences with their plurals, joined by one template
    void theTipOfADay()
    {
        maptest::FixedClock wall(kNow);                // [maps-3] the maps of this suite are of kNow: the day moves on with the clock
        show(everyKind());
        const QString tip = tipOf(dayPic(), QStringLiteral("alpha"));
        QVERIFY2(tip.startsWith(QStringLiteral("ALPHA\nAnswered 4 time")) && tip.contains(QStringLiteral(", failed 0 time")), qPrintable(tip));
        QVERIFY2(tipOf(dayPic(), QStringLiteral("gamma")).contains(QStringLiteral("Fails: timed out")), qPrintable(tipOf(dayPic(), QStringLiteral("gamma"))));
    }

    void clicksGoBothWays()
    {
        MapCanvas *c = dayPic();
        const MapHit hit = rowOf(c, demo().nodes.at(2).id);
        QTest::mouseClick(c, Qt::LeftButton, {}, c->contentsRect().topLeft() + hit.area.center().toPoint());
        QCOMPARE(tab()->list()->selectedSourceRows().size(), 1);
        QCOMPARE(tab()->model()->rowAt(tab()->list()->selectedSourceRows().first()).id, hit.id);
        for (MapCanvas *x : canvases()) QCOMPARE(x->selected(), hit.id);
        tab()->selectNode(QStringLiteral("my-index"));
        for (MapCanvas *x : canvases()) QCOMPARE(x->selected(), QStringLiteral("my-index"));
    }

    void theMenuAndTheButtons()
    {
        auto button = [this](const char *n) { return tab()->findChild<QPushButton *>(QLatin1String(n)); };
        const auto menu = [this](const char *id) {
            uib::closeMenus();
            uib::armMenu();
            tab()->showNodeMenu(QLatin1String(id), page()->mapToGlobal(QPoint(50, 50)));
            return uib::waitMenu("the menu of an index");
        };
        // built in: no Remove. It works, so there is nothing to try
        QMenu *m = menu("open-shelf");
        QVERIFY(m);
        QVERIFY(!uib::menuAction(m, QStringLiteral("Remove"))->isEnabled());
        QVERIFY(!uib::menuAction(m, QStringLiteral("Try Now"))->isEnabled());
        QVERIFY(uib::menuAction(m, QStringLiteral("Switch Off"))->isEnabled());
        QVERIFY(!button("btnSrvRemove_web")->isEnabled());
        // installed by the user, and it fails
        m = menu("my-index");
        QVERIFY(m);
        QVERIFY(uib::menuAction(m, QStringLiteral("Remove"))->isEnabled());
        QVERIFY(button("btnSrvRemove_web")->isEnabled());
        QAction *now = uib::menuAction(m, QStringLiteral("Try Now"));
        QVERIFY(now->isEnabled() && !now->toolTip().isEmpty());
        now->trigger();                            // the demo's index answers at once
        uib::closeMenus();
        QTRY_VERIFY(!cell(QStringLiteral("my-index"), "State").startsWith(QLatin1String("Fails")));
        // Switch Off and Switch On say so in the list at once
        tab()->selectNode(QStringLiteral("free-swarm"));
        button("btnSrvDisconnect_web")->click();
        QTRY_COMPARE(cell(QStringLiteral("free-swarm"), "State"), QStringLiteral("Switched off"));
        QVERIFY(!button("btnSrvDisconnect_web")->isEnabled());
        button("btnSrvConnect_web")->click();
        QTRY_COMPARE(cell(QStringLiteral("free-swarm"), "State"), QStringLiteral("Ready"));
    }

    // [maps-3] the ages on the one clock: the wall clock, the moment Pause was pressed while the tab is paused (list, tips)
    void theAgesStandStillWithPause()
    {
        maptest::FixedClock wall(kNow);
        show(everyKind());
        QCOMPARE(cell(QStringLiteral("alpha"), "Last Answer"), maptest::agoWords(240));
        QCOMPARE(cell(QStringLiteral("gamma"), "Next Try"), QStringLiteral("in 12 min"));
        QVERIFY(tipOf(searchPic(), QStringLiteral("alpha")).contains(QStringLiteral("Done after 9.00 s")));
        wall.set(kNow + 2 * kMin);
        QCOMPARE(cell(QStringLiteral("alpha"), "Last Answer"), maptest::agoWords(360));
        QCOMPARE(cell(QStringLiteral("gamma"), "Next Try"), QStringLiteral("in 10 min"));
        auto *pause = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_web"));
        QVERIFY(pause && !pause->isHidden());
        searchPic()->hits();
        const int before = searchPic()->draws();
        pause->click();                                                                    // the moment of Pause
        QVERIFY(tab()->isPaused());
        searchPic()->hits();
        QCOMPARE(searchPic()->draws(), before + 1);                                        // the picture of the same instant
        wall.set(kNow + 20 * kMin);
        QCOMPARE(cell(QStringLiteral("alpha"), "Last Answer"), maptest::agoWords(360));   // paused: still the moment of Pause
        QCOMPARE(cell(QStringLiteral("gamma"), "Next Try"), QStringLiteral("in 10 min"));
        const int draws = searchPic()->draws();
        emit m_app.core->network()->networkMapChanged(mapIdOf(Net::Web));
        searchPic()->hits();
        QCOMPARE(searchPic()->draws(), draws);
        QVERIFY(!rowOf(searchPic(), QStringLiteral("alpha")).area.isEmpty());
        pause->click();
        QVERIFY(rowOf(searchPic(), QStringLiteral("alpha")).area.isEmpty());          // the core's map again
    }

    // [maps-3] the chart of the last day without any index says why, in the words of the Settings
    void anEmptyDaySaysWhy()
    {
        tab()->showMap(NetworkMap{}, {});
        QCOMPARE(dayPic()->message(), QStringLiteral("No search indexes enabled"));
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Web)), {});
        QCOMPARE(dayPic()->message(), QString());
    }

    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(tab(), mapIdOf(Net::Web), m_app.core->network());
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
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Web)), m_app.core->network()->mapHistory(mapIdOf(Net::Web)));   // the demo core's data
        const QString lies = maptest::numericSortLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Web)), m_app.core->network()->mapHistory(mapIdOf(Net::Web)));   // the demo core's data
        const QString lies = maptest::labelsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Web)), m_app.core->network()->mapHistory(mapIdOf(Net::Web)));   // the demo core's data
        const QString lies = maptest::numbersFitLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Web)), m_app.core->network()->mapHistory(mapIdOf(Net::Web)));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), tab(), {QStringLiteral("Ready"), QStringLiteral("Switched off"), QStringLiteral("Fails: ")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Web)), m_app.core->network()->mapHistory(mapIdOf(Net::Web)));   // the demo core's data
        const QString lies = maptest::longNumbersLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Web)), m_app.core->network()->mapHistory(mapIdOf(Net::Web)));   // the demo core's data
        const QString lies = maptest::textsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-2 the Forget of the search history takes the words of the searches off the tab, paused or not, on
    // the screen or not (maptest::forgetLies, on the runs of the demo core)
    void forgetInOneForm()
    {
        QStringList words;
        const NetworkMap demoMap = m_app.core->network()->networkMap(mapIdOf(Net::Web));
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
        const NetworkMap m = s->networkMap(mapIdOf(Net::Web));
        tab()->showMap(m, s->mapHistory(mapIdOf(Net::Web)));
        const QString lies = maptest::hiddenLies(page(), tab(), maptest::addressesOf(m));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    void hiddenAddresses()
    {
        auto shown = [this] {
            QStringList texts{tab()->stateText()};
            for (int r = 0; r < tab()->model()->rowCount(); ++r)
                for (int c = 0; c < tab()->model()->columnCount(); ++c) texts << tab()->model()->index(r, c).data().toString();
            for (MapCanvas *c : canvases())
                for (const MapHit &h : c->hits()) texts << h.tipText();
            return texts.filter(QStringLiteral(".example"));
        };
        QVERIFY(!shown().isEmpty());
        page()->setAddressesHidden(true);
        const QStringList left = shown();
        page()->setAddressesHidden(false);
        QVERIFY2(left.isEmpty(), qPrintable(left.join(QLatin1Char('\n'))));
        QVERIFY(cell(QStringLiteral("open-shelf"), "Address").contains(QLatin1String(".example")));
    }

    // [maps-3] the view's hints stay under the frame's sentence and come back when it goes
    void theHintUnderTheFrame()
    {
        maptest::FixedClock wall(kNow);                // [maps-3] the maps of this suite are of kNow: the day moves on with the clock
        NetworkView *v = tab()->view();
        show(mapOf({index(QStringLiteral("a"), wm::State::Answers, 300, "1")}));
        QVERIFY(searchPic()->hint().contains(QLatin1String("Search for something")));
        QCOMPARE(resultsPic()->hint(), QStringLiteral("No search yet"));
        QVERIFY(dayPic()->hint().isEmpty() && !dayPic()->hits().isEmpty());
        QVERIFY(v->headerWords(v->map()).isEmpty());
        v->showFrame(QStringLiteral("Web is switched off."));
        for (MapCanvas *c : canvases()) QCOMPARE(c->message(), QStringLiteral("Web is switched off."));
        QVERIFY(searchPic()->hint().contains(QLatin1String("Search for something")));
        v->showFrame(QString());
        QVERIFY(searchPic()->message().contains(QLatin1String("Search for something")));
        // a search that found nothing, and one that is not done
        NetworkMap m = everyKind();
        for (MapStep &s : m.runs.first().steps) s.results = 0;
        show(m);
        QCOMPARE(resultsPic()->hint(), QStringLiteral("No index found anything"));
        QVERIFY(rowIds(resultsPic()).isEmpty());
        m.runs.first().ended = 0;
        show(m);
        QCOMPARE(resultsPic()->hint(), QStringLiteral("No results yet"));
        show(everyKind());
        for (MapCanvas *c : canvases()) QVERIFY(c->message().isEmpty() && c->hint().isEmpty());
    }

    // a search under way, one cut off, an index that is gone
    void searchesThatAreNotDone()
    {
        maptest::FixedClock wall(kNow);               // the bar of a search that runs ends at now()
        NetworkMap m = everyKind();
        MapRun &r = m.runs.first();
        r.ended = 0;
        r.steps[0] = with(r.steps[0], [](wm::Step &d) {
            d.state = St::Waiting;
            d.ended = 0;
        });
        r.steps[1].node = QStringLiteral("gone");
        r.steps[1] = with(r.steps[1], [](wm::Step &d) { d.name = QStringLiteral("Gone Index"); });
        show(m);
        QVERIFY(tipOf(searchPic(), QStringLiteral("alpha")).contains(QLatin1String("40 results so far")));
        QVERIFY(tipOf(searchPic(), QStringLiteral("epsilon")).contains(QLatin1String("no answer in time")));
        QVERIFY(tipOf(searchPic(), QStringLiteral("delta")).contains(QLatin1String("3 results, then stopped")));
        QVERIFY(tipOf(searchPic(), QString()).contains(QLatin1String("Gone Index")));      // no row to select
        QCOMPARE(paneOf(searchPic())->caption(), QStringLiteral("Search \"free film\": when each index answered"));
        // [maps-3] the axis ends at the moment shown: alpha runs up to it (60 s), epsilon ended after 20 s, all in the picture
        const QRectF all(QPointF(0, 0), QSizeF(searchPic()->contentsRect().size()));
        const MapHit alpha = rowOf(searchPic(), QStringLiteral("alpha")), epsilon = rowOf(searchPic(), QStringLiteral("epsilon"));
        double alphaEnd = 0, epsilonEnd = 0;
        for (const MapHit &h : searchPic()->hits()) {
            QVERIFY(maptest::inside(all, h));
            if (h.look.colorKey.isEmpty()) continue;
            if (alpha.area.contains(h.area.center())) alphaEnd = qMax(alphaEnd, h.area.right());
            if (epsilon.area.contains(h.area.center())) epsilonEnd = qMax(epsilonEnd, h.area.right());
        }
        QVERIFY2(epsilonEnd > 0 && alphaEnd > epsilonEnd, qPrintable(QStringLiteral("%1 and %2").arg(alphaEnd).arg(epsilonEnd)));
    }

    // [maps-2] the words of a failed index come from the kind of its failure (webmap::Fail)
    void theWordsOfAFailure()
    {
        maptest::FixedClock wall(kNow);                // [maps-3] the maps of this suite are of kNow: the day moves on with the clock
        const QList<std::pair<wm::Fail, QString>> kinds{{wm::Fail::Unreachable, QStringLiteral("not reachable")},
                                                         {wm::Fail::Protected, QStringLiteral("bot protection")},
                                                         {wm::Fail::Refused, QStringLiteral("refused")},
                                                         {wm::Fail::SlowDown, QStringLiteral("too many requests")},
                                                         {wm::Fail::Broken, QStringLiteral("failed")},
                                                         {wm::Fail::None, QStringLiteral("failed")}};
        for (const auto &[kind, words] : kinds) {
            NetworkMap m = everyKind();
            MapStep &c = m.runs.first().steps[2];
            QCOMPARE(c.node, QStringLiteral("gamma"));
            c = with(c, [k = kind](wm::Step &d) { d.fail = k; });
            show(m);
            QCOMPARE(tipOf(searchPic(), QStringLiteral("gamma")).section(QLatin1Char('\n'), 0, 0), QStringLiteral("GAMMA: ") + words);
        }
    }

    // [maps-618] a request the plugin refuses for its side (a definition that mixes this computer or its network with the
    // internet, http_index_provider.cpp sidesText): the row's State and its tip say the core's sentence, with the index's
    // id as a value; in the user's language when the catalogue has the sentence (else in English), "Fails: %1" around it
    void theRefusalOfASideInTheUsersLanguage()
    {
        maptest::FixedClock wall(kNow);
        struct Back {
            ~Back()
            {
                translation::setLanguage(QStringLiteral("en"));
                coretext::clearCache();
            }
        } back;
        const char *sentence = "%1: an index cannot mix addresses of this computer or its network with addresses on the internet";
        MapNode n = failing(index(QStringLiteral("two-sides"), wm::State::Fails), "", kNow + 5 * kMin);
        n = with(n, [&](wm::Node &d) { d.why = MapReason{MX_TT("%1: an index cannot mix addresses of this computer or its network with addresses on the internet").user(QStringLiteral("two-sides"))}; });
        const NetworkMap m = mapOf({n});
        show(m);
        QCOMPARE(cell(QStringLiteral("two-sides"), "State"),
                 QStringLiteral("Fails: two-sides: an index cannot mix addresses of this computer or its network with addresses on the internet"));
        QVERIFY(translation::setLanguage(QStringLiteral("de")));
        coretext::clearCache();
        show(mapOf({}));
        show(m);
        const QString fails = QCoreApplication::translate("NetworkMaps", "Fails: %1");
        QVERIFY2(fails != QLatin1String("Fails: %1"), "no German catalogue");
        QCOMPARE(cell(QStringLiteral("two-sides"), "State"), fails.arg(QCoreApplication::translate("CoreText", sentence).arg(QStringLiteral("two-sides"))));
    }

    // [maps-3] M5: the same map again draws nothing; a changed one draws; redraw() (Hide Addresses) draws again
    void anUnchangedMapIsNotDrawnAgain()
    {
        maptest::FixedClock wall(kNow);                // [maps-3] the maps of this suite are of kNow: the day moves on with the clock
        NetworkMap m = everyKind();
        show(m);
        for (MapCanvas *c : canvases()) c->hits();
        const int s = searchPic()->draws(), r = resultsPic()->draws(), d = dayPic()->draws();
        m.taken += 1000;
        tab()->showMap(m, {});
        for (MapCanvas *c : canvases()) c->hits();
        QCOMPARE(searchPic()->draws(), s);
        QCOMPARE(resultsPic()->draws(), r);
        QCOMPARE(dayPic()->draws(), d);
        m.nodes.first() = with(m.nodes.first(), [](wm::Node &d) { d.lastGoodAnswer += 1; });
        tab()->showMap(m, {});
        searchPic()->hits();
        QCOMPARE(searchPic()->draws(), s + 1);
        tab()->redraw();
        searchPic()->hits();
        QCOMPARE(searchPic()->draws(), s + 2);
    }

    // [maps-3] the panes are named by the one scheme and the splitters keep their sizes as saveState()
    void namesAndSplitters()
    {
        auto *across = tab()->findChild<QSplitter *>(QStringLiteral("mapPanes_web"));
        auto *right = tab()->findChild<QSplitter *>(QStringLiteral("mapPanesRight_web"));
        QVERIFY(across && right && across->isVisible());
        QCOMPARE(paneOf(searchPic())->parentWidget(), across);
        QCOMPARE(paneOf(dayPic())->parentWidget(), right);
        const QString key = keys::ui::splitterKey(QStringLiteral("mapPanesRight_web"));
        const QList<int> sizes = right->sizes();
        right->setSizes({sizes.at(0) + sizes.at(1) - S(60), S(60)});
        emit right->splitterMoved(S(60), 1);
        QCOMPARE(m_app.core->settings()->value(key).toByteArray(), right->saveState());
        right->setSizes(sizes);
        m_app.core->settings()->resetToDefaults(key);
    }

    // as many indexes as a map has: what does not fit is left out (and said), nothing leaves its box
    void manyIndexes()
    {
        maptest::FixedClock wall(kNow);                // [maps-3] the maps of this suite are of kNow: the day moves on with the clock
        NetworkMap m = everyKind();
        const MapNode node = m.nodes.first();
        const MapStep first = m.runs.first().steps.first();
        for (int i = int(m.nodes.size()); i < kMapMaxNodes; ++i) {
            MapNode n = node;
            n.id = QStringLiteral("many%1").arg(i);
            m.nodes << n;
            if (i >= kMapMaxSteps) continue;
            MapStep s = first;
            s.node = n.id;
            m.runs.first().steps << s;
        }
        show(m);
        QElapsedTimer t;
        t.start();
        for (MapCanvas *c : canvases()) c->hits();
        qInfo("%d indexes drawn in %lld ms", kMapMaxNodes, t.elapsed());
        QVERIFY(t.elapsed() < 5000);                                       // only a hang: the time is printed above
        QVERIFY(rowIds(dayPic()).size() < 100);
        QVERIFY(rowIds(searchPic()).size() < 100);
        for (MapCanvas *c : canvases())
            for (const MapHit &h : c->hits()) QVERIFY(maptest::inside(QRectF(QPointF(0, 0), QSizeF(c->contentsRect().size())), h));
    }

    // [maps-618] a picture that leaves rows out says how many: the rows drawn and the number of "and N more" add up to
    // all of them, in the search, the day and the results
    // [maps-618] B4 the demo's status says what its list shows: the indexes that are on, and those of them that answer
    void theDemoStatusFitsItsList()
    {
        int on = 0, answer = 0;
        const QList<ServerEntry> all = m_app.core->network()->servers(Net::Web);
        for (const ServerEntry &e : all) {
            on += e.state != ConnState::Disconnected;
            answer += e.state == ConnState::Connected;
        }
        QVERIFY(all.size() >= 9 && on > answer && answer > 0);
        QString status;
        for (const NetworkStatus &st : m_app.core->network()->networks())
            if (st.net == Net::Web) status = coreText(st.statusText);
        QCOMPARE(status, QStringLiteral("%1 of %2 indexes responding").arg(answer).arg(on));
        QVERIFY2(tab()->stateText().startsWith(status), qPrintable(tab()->stateText()));
    }

    void theMoreCountAddsUp()
    {
        maptest::FixedClock wall(kNow);
        NetworkMap m = everyKind();
        const MapNode node = m.nodes.first();
        const MapStep first = m.runs.first().steps.first();
        for (int i = 0; i < 40; ++i) {
            MapNode n = node;
            n.id = QStringLiteral("many%1").arg(i);
            m.nodes << n;
            MapStep s = first;
            s.node = n.id;
            m.runs.first().steps << s;
        }
        show(m);
        const auto said = [](MapCanvas *c) {
            for (const auto &t : maptest::textPlaces(c))
                if (t.first.startsWith(QLatin1String("and "))) return t.first.section(QLatin1Char(' '), 1, 1).toInt();
            return 0;
        };
        const auto drawn = [](MapCanvas *c) {
            QSet<QString> ids;
            for (const MapHit &h : c->hits())
                if (!h.id.isEmpty()) ids << h.id;
            return int(ids.size());
        };
        int withResults = 0;
        for (const MapStep &s : m.runs.first().steps) withResults += s.results > 0 ? 1 : 0;
        const QList<QPair<MapCanvas *, int>> all{{searchPic(), int(m.runs.first().steps.size())}, {dayPic(), int(m.nodes.size())}, {resultsPic(), withResults}};
        for (const auto &[c, want] : all) {
            QVERIFY2(said(c) > 0, qPrintable(c->objectName()));
            QVERIFY2(drawn(c) + said(c) == want, qPrintable(QStringLiteral("%1: %2 drawn, %3 said, %4 in all").arg(c->objectName()).arg(drawn(c)).arg(said(c)).arg(want)));
        }
    }

    void removeAsksFirst()
    {
        tab()->selectNode(QStringLiteral("my-index"));
        // the box is modal: a timer of its event loop answers it as soon as it is there (no time guessed)
        bool asked = false;
        QTimer watch;
        watch.setInterval(0);
        connect(&watch, &QTimer::timeout, this, [&] {
            if (QWidget *w = QApplication::activeModalWidget()) {
                asked = true;
                watch.stop();
                QTest::keyClick(w, Qt::Key_Escape);
            }
        });
        watch.start();
        tab()->findChild<QPushButton *>(QStringLiteral("btnSrvRemove_web"))->click();
        watch.stop();
        QVERIFY(asked);
        bool there = false;
        for (const ServerEntry &e : m_app.core->network()->servers(Net::Web)) there |= e.id == QLatin1String("my-index");
        QVERIFY(there);                            // Cancel: it stays
    }

    void everyScaleAndTheme()
    {
        m_app.stop();
        for (const double scale : {1.0, 1.25, 1.5, 2.0}) {
            // [mac-617] not a scale the program uses on this screen (maptest::scaleNotUsedHere)
            if (const QString why = maptest::scaleNotUsedHere(scale); !why.isEmpty()) {
                qInfo("%s", qPrintable(why));
                continue;
            }
            setUiScale(scale);
            installClassicLook(qApp);
            open();
            for (const char *theme : {"classic", "modern-light"}) {
                m_app.core->settings()->setValue(QString(keys::ui::Theme), QString::fromLatin1(theme));
                QTRY_COMPARE(themes::Manager::instance()->appliedId(), QString::fromLatin1(theme));
                for (const QSize size : {QSize(800, 600), QSize(1024, 689)}) {
                    m_app.mw->resize(S(size.width()), S(size.height()));
                    QTest::qWait(20);
                    for (MapCanvas *c : canvases()) {
                        const QString where = QStringLiteral("%1 at %2, %3 px").arg(c->objectName(), QString::number(scale), QString::number(size.width()));
                        QVERIFY2(!c->hits().isEmpty(), qPrintable(where));
                        for (const MapHit &h : c->hits())
                            QVERIFY2(maptest::inside(QRectF(QPointF(0, 0), QSizeF(c->contentsRect().size())), h), qPrintable(where + QLatin1Char(' ') + h.id));
                    }
                    for (MapPane *p : tab()->findChildren<MapPane *>())
                        QVERIFY2(p->legendFits(), qPrintable(QStringLiteral("%1 at %2, %3 px").arg(p->caption(), QString::number(scale), QString::number(size.width()))));
                    int checked = 0;
                    const QString wrong = maptest::pixelsLie(searchPic(), &checked);
                    QVERIFY2(wrong.isEmpty() && checked > 0, qPrintable(QLatin1String(theme) + QLatin1String(": ") + wrong));
                }
            }
            if (scale != 1.25) {                   // [kadfit-618] the low windows (maptest::lowWindowLies), at 100, 150 and 200 %
                const QString low = maptest::lowWindowLies(m_app.mw, tab());
                QVERIFY2(low.isEmpty(), qPrintable(low));
            }
            m_app.stop();
        }
        setUiScale(1.0);
        installClassicLook(qApp);
        open();
    }
};

int main(int argc, char **argv)
{
    preApplicationSetup();
    QApplication app(argc, argv);
    installClassicLook(&app);
    TstMapWeb t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_web.moc"
