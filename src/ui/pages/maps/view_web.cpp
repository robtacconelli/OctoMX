// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Web" of the Networks page (docs/designs/network-maps/web.md): when each index answered the last
// search, what only it had, how it did in the last day, and the list of the indexes.
// [maps-3] On the common base (network_view.h): panes, splitters, sentences, the clock of the ages and the colours come
// from there.
#include "ui/pages/maps/network_view.h"

#include <QtCore/QDateTime>
#include <QtCore/QLocale>
#include <QtCore/QSet>
#include <QtGui/QPainter>
#include <QtWidgets/QMenu>

#include <algorithm>
#include <climits>

#include "mx/maps/web_map.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "mx/typed_text.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/draw.h"
#include "ui/kit/format.h"
#include "ui/kit/scale.h"
#include "ui/kit/selection_menu.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_clock.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/networks/network_tab.h"

namespace mx::ui {

namespace {
namespace wm = mx::webmap;
namespace colors = keys::colors;
using mapdraw::Look;
using mapdraw::Shape;

using St = wm::StepState;

// the parts of the map (mx/maps/web_map.h); a part that is not there reads as "not told" (partOf)
const wm::Node &webOf(const MapNode &n) { return partOf<wm::Node>(n.detail); }
const wm::Step &webOf(const MapStep &s) { return partOf<wm::Step>(s.detail); }
const wm::Figures &figuresOf(const NetworkMap &m) { return partOf<wm::Figures>(m.detail); }

// the last search: how each index did
Look lookOf(St s)
{
    switch (s) {
    case St::Found: return {colors::MapGood, Shape::Square};          // the bar from its first rows to its end
    case St::Nothing: return {colors::MapKnown, Shape::Ring};
    case St::Failed: return {colors::MapBad, Shape::Full};
    case St::Stopped:
    case St::OutOfTime: return {colors::MapWaiting, Shape::SquareRing};
    case St::Waiting:
    case St::NotAsked: break;
    }
    return {colors::MapWaiting, Shape::Square};                          // the thin line while it was asked and said nothing
}
// the results: only this index had them, or another one too
const Look kOnlyHere{colors::MapGood, Shape::Square}, kElsewhere{colors::MapKnown, Shape::Square};
// the last day: a field it answered, failed, or was not asked in
const Look kDayAnswered{colors::MapGood, Shape::Square}, kDayFailed{colors::MapBad, Shape::Square}, kDayNotAsked{colors::MapIdle, Shape::Line};   // [maps-3] drawn as a line: the legend shows a line

QString resultsText(int n) { return coreText(typedNoun(n, QStringLiteral("result"))); }
} // namespace

class WebView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    using NetworkView::NetworkView;

    QList<RowColumn> columns() const override;
    QWidget *createPanes(QWidget *parent) override;
    void showMap(const NetworkMap &map, const MapHistory &history) override;
    QString headerWords(const NetworkMap &map) const override;
    void extendMenu(QMenu *menu, const QList<NetRow> &rows) override;

private:
    enum RowState { NoAnswerYet, Answers, Fails, Off, NetworkOff };
    static RowState stateOf(const NetRow &r);
    static QString stateText(const NetRow &r);
    QString nextTryText(qint64 when) const;
    void clockMoved() override { showDayCaption(); }
    // [maps-3] the map's day ends with its newest field, the chart with the field of now(): moved on by the fields between
    // (an index that is not asked for hours brings no new map). Where the day on the screen begins, and from which of
    // its fields on OctoMX counted
    struct ShownDay {
        qint64 late = 0, from = 0;
        int first = 0;
    };
    ShownDay shownDay() const;
    void showDayCaption();

    const MapRun *run() const { return map().runs.isEmpty() ? nullptr : &map().runs.first(); }
    QString rowOf(const QString &index) const { return m_nodes.contains(index) ? index : QString(); }   // a step's row, if it has one
    static QString nameOf(const MapStep &s);
    static QString failText(const MapStep &s);         // the short words of the picture
    static QString endText(const MapStep &s);
    QString stepTip(const MapRun &r, const MapStep &s) const;
    QString dayTip(const MapNode &n, int answered, int failed) const;

    // the picture of the last search, step by step (paintSearch)
    struct SearchLayout {
        QList<const MapStep *> steps;    // those asked first, each group in the order of the list
        int shown = 0, pitch = 0, labelW = 0, left = 0, right = 0, bottom = 0;
        bool axis = true, room = true;   // [kadfit-618] the time axis; a line of room at all
        qint64 started = 0, last = 0;
        double most = 0;
        double xOf(qint64 at) const { return left + qBound(0.0, double(at - started) / most, 1.0) * (right - left); }
    };
    SearchLayout searchLayout(const MapRun &run, const QRect &r, const QFontMetrics &fm) const;
    void paintSearchAxis(QPainter &p, const QRect &r, const SearchLayout &g, const QFontMetrics &fm) const;
    void paintStep(QPainter &p, QList<MapHit> &hits, const QRect &row, const SearchLayout &g, const MapStep &s, const QFontMetrics &fm) const;
    void paintSearch(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void paintResults(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void paintDay(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void paintMore(QPainter &p, const QRect &where, int align, qint64 more) const;
    // [kadfit-618] the rows of a list picture (the last search, the day) in a canvas `height` high
    struct ListRows {
        int shown = 0, pitch = 0, axisH = 0;
        bool room = true;                // a line of room at all
    };
    static ListRows listRows(int all, int height, const QFontMetrics &fm, int most);

    QSet<QString> m_nodes;                              // the ids of the map's nodes (a step of a removed index has none)
    MapPane *m_searchPane = nullptr, *m_resultsPane = nullptr, *m_dayPane = nullptr;
    MapCanvas *m_search = nullptr, *m_results = nullptr, *m_day = nullptr;
};

// --------------------------------------------------------------------------------------------- list

WebView::RowState WebView::stateOf(const NetRow &r)
{
    // servers() says at once what a click changed, the map up to a second later
    if (r.hasServer && r.server.state == ConnState::Disconnected)
        return r.hasNode ? Off : NetworkOff;            // without a map the network is off, and so is every row
    if (!r.hasNode)
        return r.server.state == ConnState::Connected ? Answers : r.server.state == ConnState::Error ? Fails : NoAnswerYet;
    switch (webOf(r.node).state) {
    case wm::State::Answers: return Answers;
    case wm::State::Fails: return !r.hasServer || r.server.state == ConnState::Error ? Fails : NoAnswerYet;
    default: return NoAnswerYet;
    }
}

QString WebView::stateText(const NetRow &r)
{
    switch (stateOf(r)) {
    case Answers: return tr("Ready");
    case Fails: {
        const TypedText why = webOf(r.node).why.text;
        //: Networks page, the Web tab: a web search index that does not work, and the reason is not known
        return why.isEmpty() ? tr("Fails")
                             //: Networks page, the Web tab: a web search index that does not work. %1: why ("HTTP 403, refused by the site")
                             : tr("Fails: %1").arg(coreText(withoutOthersValues(why)));   // [6.17] a network error can name the host
    }
    case Off:
        // [localidx-618] review: an index of the user's own network that waits for the user's yes says why, with the words
        // of its row (the plugin's texts)
        if (r.hasServer && r.server.localAsk != LocalAsk::None)
            return words::paren(tr("Switched off"), coreText(r.server.localAskRefused ? MX_TT("not allowed by you") : MX_TT("waits for your answer")));
        return tr("Switched off");
    case NetworkOff: return tr("Not used");
    case NoAnswerYet: break;
    }
    //: a web search index that is on and was not asked since OctoMX started
    return tr("No answer yet");
}

QString WebView::nextTryText(qint64 when) const
{
    const qint64 ms = when - now(), s = ms / 1000;
    //: Networks page, the Web tab: an index that failed is asked again now (its time has come)
    return ms <= 0 ? tr("now")
           //: Networks page, the Web tab: when an index that failed is asked again. %1: a number of minutes
           : s < 3600 ? tr("in %1 min").arg(fmt::number((ms + 59999) / 60000))
                      //: Networks page, the Web tab: when an index that failed is asked again. %1: a time such as "3 h 12 min"
                      : tr("in %1").arg(fmt::etaText(int(qMin<qint64>(s, 1000000000))));
}

QList<RowColumn> WebView::columns() const
{
    // an index that is switched off is gray, not red like one that fails (the list's own colours else)
    ColumnList l([](const NetRow &r) {
        const RowState s = stateOf(r);
        return s == Off || s == NetworkOff ? Look{colors::MapIdle, Shape::Full}.color() : QColor();
    });
    auto ms = [](const NetRow &r) -> qint64 { return stateOf(r) == Answers ? webOf(r.node).lastAnswerMs : -1; };
    // [maps-618] the results of the last answer, beside its time: blank for an index that fails now, as its time is
    auto count = [](const NetRow &r) -> qint64 { return r.hasNode && stateOf(r) == Answers ? webOf(r.node).lastCount : -1; };
    auto next = [](const NetRow &r) -> qint64 { return stateOf(r) == Fails ? webOf(r.node).nextTry : 0; };
    //: a column: how long the last answer of a web search index took
    l.add(tr("Answer Time"), 76, [ms](const NetRow &r) { return ms(r) < 0 ? QString() : words::ms(ms(r)); }).right().sortBy([ms](const NetRow &r) { return QVariant(ms(r)); });
    l.add(tr("Results"), 60, [count](const NetRow &r) { return count(r) < 0 ? QString() : fmt::number(count(r)); }).right().sortBy([count](const NetRow &r) {
        return QVariant(count(r));
    });
    //: a column: when a web search index answered last. On the view's clock: it stands still while the tab is paused
    l.add(tr("Last Answer"), 100, [this](const NetRow &r) { return ageText(webOf(r.node).lastGoodAnswer); }).right().sortBy([](const NetRow &r) {
        return QVariant(webOf(r.node).lastGoodAnswer);
    });
    //: a column: when a web search index that failed is asked again
    l.add(tr("Next Try"), 90, [this, next](const NetRow &r) { return next(r) <= 0 ? QString() : nextTryText(next(r)); }).right().sortBy([next](const NetRow &r) {
        return QVariant(next(r));
    });
    QList<RowColumn> list = l.list();
    RowColumn name = columns::name(130), address = columns::address(170), state = columns::state(200);
    name.color = address.color = state.color = list.first().color;
    state.text = &WebView::stateText;
    list = QList<RowColumn>{name, address, state} + list;
    return list;
}

void WebView::extendMenu(QMenu *menu, const QList<NetRow> &rows)
{
    QStringList ids;
    for (const NetRow &r : rows)
        if (r.hasServer && stateOf(r) == Fails) ids << r.id;
    //: menu of a web search index that fails: ask it again without waiting
    QAction *a = menu->addAction(tr("Try Now"), this, [this, ids] {
        for (const QString &id : ids) core()->network()->connectServer(Net::Web, id);   // it is on: the plugin only asks it
    });
    a->setToolTip(tr("Ask the index again now, instead of waiting for the next try"));
    a->setEnabled(!ids.isEmpty());
    selmenu::targets(a, ids);
}

QString WebView::headerWords(const NetworkMap &map) const
{
    if (map.runs.isEmpty() || map.runs.first().asked == 0)
        return {};
    const MapRun &r = map.runs.first();
    int only = 0;
    for (const MapStep &s : r.steps)
        only += webOf(s).onlyHere;
    //: Networks page, the web search indexes, in the header after the state (short: it fits at 800 px). %1: "257 results", %2: how many of them came from one index only
    return tr("last search: %1, %2 from one index only", nullptr, only).arg(resultsText(r.results), fmt::number(only));
}

// -------------------------------------------------------------------------------------------- panes

QWidget *WebView::createPanes(QWidget *parent)
{
    QSplitter *across = addSplitter(Qt::Horizontal, parent, QStringLiteral("panes"), {600, 400});
    m_search = addCanvas(QStringLiteral("search"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { paintSearch(p, r, h); });
    m_results = addCanvas(QStringLiteral("results"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { paintResults(p, r, h); });
    m_day = addCanvas(QStringLiteral("day"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { paintDay(p, r, h); });
    m_searchPane = addPane(across, m_search, tr("The last search"));
    QSplitter *right = addSplitter(Qt::Vertical, across, QStringLiteral("panesRight"), {100, 200});
    m_resultsPane = addPane(right, m_results, tr("Results"));
    m_resultsPane->setLegend({legendEntry(kOnlyHere, tr("only here")), legendEntry(kElsewhere, tr("also elsewhere"))});
    m_dayPane = addPane(right, m_day, tr("The last day"));
    m_dayPane->setLegend({legendEntry(kDayAnswered, tr("answered")), legendEntry(kDayFailed, tr("failed")), legendEntry(kDayNotAsked, tr("not asked"))});
    drawWithClock(m_day);                      // the day moves on with the clock
    drawWithClock(m_search);                   // a search that runs reaches up to now()
    return across;
}

void WebView::showMap(const NetworkMap &map, const MapHistory &)
{
    m_nodes.clear();
    for (const MapNode &n : map.nodes) m_nodes.insert(n.id);
    const MapRun *r = run();
    bool anyResults = false, stopped = false;
    if (r)
        for (const MapStep &s : r->steps) {
            anyResults = anyResults || s.results > 0;
            stopped = stopped || webOf(s).state == St::Stopped || webOf(s).state == St::OutOfTime;
        }
    setHint(m_search, r ? QString() : tr("Search for something: the map shows when each index answers."));
    setHint(m_day, map.nodes.isEmpty() ? coreText(QStringLiteral("No search indexes enabled")) : QString());   // the Settings' words
    setHint(m_results, !r ? tr("No search yet") : anyResults ? QString() : r->ended == 0 ? tr("No results yet") : tr("No index found anything"));
    //: Networks page. %1: the user's search words
    m_searchPane->setCaption(r ? tr("Search \"%1\": when each index answered").arg(r->subject) : tr("The last search"));
    // the legend: every look of the picture; "stopped" only when a step was stopped
    QList<LegendEntry> legend{legendEntry(lookOf(St::Waiting), words::waiting()), legendEntry(lookOf(St::Found), tr("results")),
                              legendEntry(lookOf(St::Nothing), tr("nothing found")), legendEntry(lookOf(St::Failed), tr("failed"))};
    if (stopped) legend << legendEntry(lookOf(St::Stopped), tr("stopped"));
    m_searchPane->setLegend(legend);
    showDayCaption();
}

WebView::ShownDay WebView::shownDay() const
{
    const wm::Figures &f = figuresOf(map());
    ShownDay d;
    d.late = qBound(qint64(0), wm::fieldOf(now()) - wm::fieldOf(f.dayFrom) - (wm::kFields - 1), qint64(wm::kFields));
    d.from = f.dayFrom + d.late * wm::kFieldMs;
    d.first = int(qBound(qint64(0), wm::fieldOf(f.countsSince) - wm::fieldOf(d.from), qint64(wm::kFields - 1)));
    return d;
}

// nothing is kept on the disk: after a start the day is not full yet. The day as the chart shows it (shownDay)
void WebView::showDayCaption()
{
    const qint64 since = figuresOf(map()).countsSince;
    m_dayPane->setCaption(since > shownDay().from
                              //: how a web search index did in the last day. %1: a time of the day ("18:02")
                              ? tr("The last day, counted since %1").arg(fmt::timeOfDay(since))
                              : tr("The last day"));
}

QString WebView::nameOf(const MapStep &s)
{
    // through mapText() by the plugin; an index's name by the rule of Web (row_names.cpp), its id when it has none
    MapNode n;
    n.id = s.node;
    n.name = webOf(s).name.isEmpty() ? s.node : webOf(s).name;
    return ServerModel::nodeName(Net::Web, n);
}

QString WebView::failText(const MapStep &s)
{
    switch (webOf(s).fail) {
    case wm::Fail::Unreachable: return tr("not reachable");
    case wm::Fail::Protected: return tr("bot protection");
    case wm::Fail::Refused: return tr("refused");
    case wm::Fail::SlowDown: return tr("too many requests");
    case wm::Fail::Broken:
    case wm::Fail::None: break;
    }
    return tr("failed");
}

QString WebView::endText(const MapStep &s)
{
    const wm::Step &d = webOf(s);
    switch (d.state) {
    //: a web search index. %1: "100 results"; the index had more than OctoMX took
    case St::Found: return d.more ? tr("%1, it has more").arg(resultsText(s.results)) : resultsText(s.results);
    case St::Nothing: return tr("nothing found");
    case St::Failed: return failText(s);
    //: a web search index. %1: "40 results"; then the search was stopped
    case St::Stopped: return s.results > 0 ? tr("%1, then stopped").arg(resultsText(s.results)) : tr("stopped");
    //: a web search index. %1: "40 results"; then the time of the search was over
    case St::OutOfTime: return s.results > 0 ? tr("%1, then out of time").arg(resultsText(s.results)) : tr("no answer in time");
    case St::NotAsked:
        switch (d.notAsked) {
        case wm::NotAsked::SwitchedOff: return tr("not asked: switched off");
        case wm::NotAsked::WaitsAfterFailure: return tr("not asked: it failed before");
        case wm::NotAsked::WrongKind:
        case wm::NotAsked::None: break;
        }
        return tr("not asked: not for this kind of file");
    case St::Waiting: break;
    }
    //: a web search index that is not done yet. %1: "40 results"
    return s.results > 0 ? tr("%1 so far").arg(resultsText(s.results)) : words::waiting();
}

QString WebView::stepTip(const MapRun &r, const MapStep &s) const
{
    QStringList l{words::colon(nameOf(s), endText(s))};
    const wm::Step &d = webOf(s);
    const qint64 ended = d.ended;
    if (d.state == St::NotAsked) {
        if (d.nextTry > now()) l << tr("Next try: %1").arg(nextTryText(d.nextTry));
        return l.join(QLatin1Char('\n'));
    }
    if (s.asked > 0) l << tr("Asked after %1").arg(mapclock::secondsText(s.asked - r.started, 2));
    if (d.state == St::Found && s.answered > 0) l << tr("First results after %1").arg(mapclock::secondsText(s.answered - r.started, 2));
    if (ended > 0) l << tr("Done after %1").arg(mapclock::secondsText(ended - r.started, 2));
    if (!d.why.text.isEmpty()) l << coreText(withoutOthersValues(d.why.text));
    if (d.state == St::Found) l << tr("The time is that of whole answers, page after page. It is not a ping.");
    return l.join(QLatin1Char('\n'));
}

// ------------------------------------------------------------------------------------ the last search
// one line per index: those that were asked first, each group in the order of the list

WebView::SearchLayout WebView::searchLayout(const MapRun &run, const QRect &r, const QFontMetrics &fm) const
{
    SearchLayout g;
    for (const bool asked : {true, false})
        for (const MapStep &s : run.steps)
            if ((webOf(s).state != St::NotAsked) == asked) g.steps << &s;
    const ListRows rows = listRows(int(g.steps.size()), r.height(), fm, S(32));
    const int axisH = rows.axisH;
    g.axis = axisH > 0;
    g.room = rows.room;
    g.shown = rows.shown;
    g.pitch = rows.pitch;
    int wordsW = 0;
    for (int i = 0; i < g.shown; ++i) {
        g.labelW = qMax(g.labelW, fm.horizontalAdvance(nameOf(*g.steps.at(i))));
        if (webOf(*g.steps.at(i)).state != St::NotAsked) wordsW = qMax(wordsW, fm.horizontalAdvance(endText(*g.steps.at(i))));
    }
    g.labelW = qMin(g.labelW, r.width() * 3 / 10);
    wordsW = qMin(wordsW, r.width() * 3 / 10);
    g.left = r.left() + S(4) + g.labelW + S(8);
    g.right = qMax(g.left + S(20), r.right() - wordsW - S(12));
    g.bottom = r.bottom() - axisH;
    g.started = run.started;
    g.last = run.ended > 0 ? run.ended : now();   // a search that runs: up to the moment shown (the one clock)
    g.most = double(qMax<qint64>(100, g.last - run.started));
    return g;
}

// the time axis: a line and a label about every 60 px
void WebView::paintSearchAxis(QPainter &p, const QRect &r, const SearchLayout &g, const QFontMetrics &fm) const
{
    const qint64 step = mapdraw::timeStepMs(qint64(g.most), g.right - g.left, S(60), 100);
    mapdraw::Spacer spacer(S(6));
    for (qint64 t = 0; t <= qint64(g.most); t += step) {
        const int x = int(g.xOf(g.started + t));
        p.setPen(QPen(mapdraw::gridColor(), uiLine()));
        p.drawLine(x, r.top() + S(3), x, g.bottom);
        const QString text = mapdraw::secondsLabel(t, step);
        const int w = fm.horizontalAdvance(text) + S(2);
        if (!spacer.fits(x - w / 2.0, w)) continue;
        p.setPen(color(colors::GraphText));
        draw::text(&p, QRect(x - w / 2, g.bottom + S(2), w, fm.height()), Qt::AlignHCenter, text);
    }
}

// one index: its name, the thin line while it was asked, the bar of its results, the mark of its end, its words
void WebView::paintStep(QPainter &p, QList<MapHit> &hits, const QRect &row, const SearchLayout &g, const MapStep &s, const QFontMetrics &fm) const
{
    const wm::Step &d = webOf(s);
    const bool asked = d.state != St::NotAsked;
    p.setPen(asked ? color(colors::GraphText) : color(colors::MapIdle));
    draw::text(&p, QRect(row.left() + S(4), row.top(), g.labelW, g.pitch), Qt::AlignRight, fmt::elide(nameOf(s), fm, g.labelW));
    const MapRun shownRun = *run();
    hits << MapHit{rowOf(s.node), QRectF(row).adjusted(S(2), 0, -S(2), 0), QString(), [this, shownRun, s] { return stepTip(shownRun, s); }};
    if (!asked) {
        const int w = row.right() - g.left - S(4);
        draw::text(&p, QRect(g.left + S(4), row.top(), w, g.pitch), Qt::AlignLeft, fmt::elide(endText(s), fm, w));
        return;
    }
    const qint64 end = d.ended > 0 ? d.ended : g.last;
    const bool rows = s.results > 0 && s.answered > 0;
    const double y = row.center().y() + 0.5, from = g.xOf(s.asked > 0 ? s.asked : s.heardOf), to = g.xOf(end);
    const double answered = rows ? g.xOf(s.answered) : to;
    if (answered > from) mapdraw::cell(&p, hits, QRectF(from, y - S(1), answered - from, S(3)), lookOf(St::Waiting));
    double x = to;
    if (rows) {
        const double h = qBound(S(5), g.pitch - S(6), S(14));
        const QRectF bar(answered, y - h / 2, qMax(double(S(3)), to - answered), h);
        mapdraw::cell(&p, hits, bar, lookOf(St::Found));
        x = bar.right();
    }
    const double size = qMin(g.pitch - S(3), S(9));
    if (d.state == St::Nothing || d.state == St::Failed || d.state == St::Stopped || d.state == St::OutOfTime)
        x = mapdraw::mark(&p, hits, QPointF(to, y), size, lookOf(d.state)).right();
    p.setPen(d.state == St::Failed ? lookOf(St::Failed).color() : color(colors::GraphText));
    const int tx = int(x) + S(6), w = row.right() - tx - S(2);
    draw::text(&p, QRect(tx, row.top(), w, g.pitch), Qt::AlignLeft, fmt::elide(endText(s), fm, w));
}

void WebView::paintSearch(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const MapRun *run = this->run();
    if (!run || run->steps.isEmpty())
        return;
    const QFontMetrics fm(p.font());
    const SearchLayout g = searchLayout(*run, r, fm);
    if (!g.room) return;
    if (g.axis) paintSearchAxis(p, r, g, fm);
    for (int i = 0; i < g.shown; ++i)
        paintStep(p, hits, QRect(r.left(), r.top() + S(3) + i * g.pitch, r.width(), g.pitch), g, *g.steps.at(i), fm);
    if (g.shown < g.steps.size())
        paintMore(p, QRect(r.left() + S(4), r.top() + S(3) + g.shown * g.pitch, r.width() - S(8), g.pitch), Qt::AlignLeft, g.steps.size() - g.shown);
}

// [maps-3] rows that do not fit leave a line of their own for "and 3 more", not the axis's words, and at least one row is
// shown. [kadfit-618] Where that leaves the canvas (a low window) as the bars of the maps (mapdraw::bars): the rows before
// the axis's words, as many as fit with the line of the others (none but that line, if need be); lower than a line
// nothing. Where it fits nothing changes
WebView::ListRows WebView::listRows(int all, int height, const QFontMetrics &fm, int most)
{
    ListRows l;
    l.axisH = fm.height() + S(4);
    const int room = qMax(1, (height - l.axisH - S(4)) / fm.height());
    l.shown = all <= room ? all : qMax(1, room - 1);
    int lines = l.shown < all ? l.shown + 1 : l.shown;
    l.pitch = qBound(fm.height(), (height - l.axisH - S(4)) / lines, most);
    if (S(3) + lines * l.pitch <= height) return l;
    if ((height - l.axisH - S(4)) / fm.height() < qMin(all, 2)) l.axisH = 0;
    const int fit = (height - l.axisH - S(4)) / fm.height();
    l.room = fit > 0;
    l.shown = all <= fit ? all : qMax(0, fit - 1);
    lines = l.shown < all ? l.shown + 1 : l.shown;
    l.pitch = qBound(fm.height(), (height - l.axisH - S(4)) / qMax(1, lines), most);
    return l;
}

// a picture with too little room for every row
void WebView::paintMore(QPainter &p, const QRect &where, int align, qint64 more) const
{
    p.setPen(color(colors::MapIdle));
    //: a picture with too little room for every row. %n: how many are left out
    draw::text(&p, where, align, tr("and %n more", nullptr, int(qMin<qint64>(more, INT_MAX))));
}

// ------------------------------------------------------------------------------------------ the results

void WebView::paintResults(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    QList<mapdraw::Bar> bars;
    if (const MapRun *run = this->run())
        for (const MapStep &s : run->steps) {
            if (s.results <= 0) continue;
            const int only = webOf(s).onlyHere, noHash = webOf(s).noHash;
            const bool more = webOf(s).more;
            mapdraw::Bar b{nameOf(s), rowOf(s.node), QString(), {only, s.results - only}, {QString(kOnlyHere.colorKey), QString(kElsewhere.colorKey)}, more};
            b.makeTip = [name = nameOf(s), results = s.results, only, noHash, more] {
                //: Networks page, Web, the tool tip of an index's results. %1: a number of results
                QStringList tip{words::colon(name, resultsText(results)),
                                words::comma(tr("%1 only here", nullptr, only).arg(fmt::number(only)), tr("%1 also from other indexes", nullptr, results - only).arg(fmt::number(results - only)))};
                // [maps-618] a part of all its results, in either of the two counts above (web_map.h: Step::noHash)
                if (noHash > 0)
                    //: Networks page, Web, the tool tip of an index's results, after "48 only here, 6 also from other
                    //: indexes": some of all these results have no torrent hash, and OctoMX compares them by their web
                    //: address alone. %1: their number
                    tip << tr("%1 of them without a hash: compared by their link alone", nullptr, noHash).arg(fmt::number(qMin(noHash, results)));
                if (more) tip << tr("The index has more than OctoMX took");
                return tip.join(QLatin1Char('\n'));
            };
            bars << b;
        }
    mapdraw::bars(&p, r, bars, false, &hits);
}

// ---------------------------------------------------------------------------------------- the last day
// one row per index, one field per half hour. Answered is a full field, failed the upper half, not asked a line: the
// three differ without their colours too. Before OctoMX counted there is nothing at all. The indexes that are on come
// first: with the built-in ones switched off, the rows would else go to those that have nothing to show

QString WebView::dayTip(const MapNode &n, int answered, int failed) const
{
    QStringList tip{ServerModel::nodeName(Net::Web, n), words::comma(tr("Answered %n time(s)", nullptr, answered), tr("failed %n time(s) in the last day", nullptr, failed))};
    if (const wm::Node &d = webOf(n); d.state == wm::State::Fails && !d.why.text.isEmpty()) tip << tr("Fails: %1").arg(coreText(withoutOthersValues(d.why.text)));
    tip << tr("OctoMX also asks each index now and then by itself, to see whether it answers");
    return tip.join(QLatin1Char('\n'));
}

void WebView::paintDay(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    QList<const MapNode *> nodes;
    for (const bool on : {true, false})
        for (const MapNode &n : map().nodes)
            if ((webOf(n).state != wm::State::Off) == on) nodes << &n;
    if (nodes.isEmpty())
        return;
    const QFontMetrics fm(p.font());
    const int all = int(nodes.size());
    const ListRows rows = listRows(all, r.height(), fm, S(27));   // as the last search
    if (!rows.room) return;
    const int axisH = rows.axisH, shown = rows.shown, pitch = rows.pitch;
    int labelW = 0;
    for (int i = 0; i < shown; ++i) labelW = qMax(labelW, fm.horizontalAdvance(ServerModel::nodeName(Net::Web, *nodes.at(i))));
    labelW = qMin(labelW, r.width() * 2 / 5);
    const int left = r.left() + S(4) + labelW + S(8), width = r.right() - S(8) - left;
    if (width < wm::kFields)
        return;
    const ShownDay day = shownDay();
    const qint64 late = day.late;
    const int first = day.first;
    auto xOf = [&](int field) { return left + field * width / wm::kFields; };
    for (int i = 0; i < shown; ++i) {
        const MapNode &n = *nodes.at(i);
        const QRect row(r.left(), r.top() + S(3) + i * pitch, r.width(), pitch);
        const wm::Node &d = webOf(n);
        p.setPen(d.state == wm::State::Off ? color(colors::MapIdle) : color(colors::GraphText));
        draw::text(&p, QRect(r.left() + S(4), row.top(), labelW, pitch), Qt::AlignRight, fmt::elide(ServerModel::nodeName(Net::Web, n), fm, labelW));
        const int h = qBound(S(6), pitch - S(4), S(14)), top = row.top() + (pitch - h) / 2;
        int goods = 0, bads = 0;
        for (int f = first; f < wm::kFields; ++f) {
            const int g = f + late < wm::kFields ? d.answered.at(f + late) : 0, b = f + late < wm::kFields ? d.failed.at(f + late) : 0;
            goods += g;
            bads += b;
            const QRectF field(xOf(f), top, qMax(1, xOf(f + 1) - xOf(f) - uiLine()), h);
            if (g == 0 && b == 0) {
                mapdraw::line(&p, hits, QPointF(field.left(), top + h / 2), QPointF(field.right(), top + h / 2), kDayNotAsked);
                continue;
            }
            if (g > 0) mapdraw::cell(&p, hits, field, kDayAnswered);
            if (b > 0) mapdraw::cell(&p, hits, QRectF(field.left(), top, field.width(), h / 2), kDayFailed);
        }
        hits << MapHit{n.id, QRectF(row).adjusted(S(2), 0, -S(2), 0), QString(), [this, n, goods, bads] { return dayTip(n, goods, bads); }};
    }
    const QRect under(left, r.bottom() - axisH + S(2), width, fm.height());
    p.setPen(color(colors::GraphText));
    if (axisH > 0) {
        //: a chart of the last day: its left end
        draw::text(&p, under, Qt::AlignLeft, tr("24 h ago"));
        draw::text(&p, under, Qt::AlignRight, words::chartNow());
    }
    if (shown < all) paintMore(p, QRect(r.left() + S(4), r.top() + S(3) + shown * pitch, r.width() - S(8), pitch), Qt::AlignLeft, all - shown);
}

NetworkView *createWebView(NetworkTab *tab)
{
    return new WebView(tab);
}

} // namespace mx::ui
