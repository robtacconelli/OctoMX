// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Rats" of the Networks page (docs/designs/network-maps/rats.md): the linked peers by the time to their
// first result, what each one brought for the newest search, and the columns of the list.
// [maps-3] On the common base (network_view.h): panes, the splitter, sentences, the clock of "Connected", Copy ID and the
// colours come from there.
#include "ui/pages/maps/network_view.h"

#include <QtCore/QSet>
#include <QtGui/QPainter>
#include <QtWidgets/QMenu>

#include <algorithm>
#include <cmath>
#include <limits>

#include "mx/maps/rats_map.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/draw.h"
#include "ui/kit/format.h"
#include "ui/kit/scale.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/networks/network_tab.h"

namespace mx::ui {

namespace {

using mapdraw::Look;
using mapdraw::Shape;
namespace colors = keys::colors;

// what a peer did for the newest search
Look lookOf(ratsmap::Answer answer)
{
    switch (answer) {
    case ratsmap::Answer::GaveResults: return {colors::MapGood, Shape::Full};
    case ratsmap::Answer::NothingNew: return {colors::MapKnown, Shape::SquareRing};
    case ratsmap::Answer::Waiting: return {colors::MapWaiting, Shape::Ring};
    case ratsmap::Answer::GaveNothing: return {colors::MapIdle, Shape::Ring};
    case ratsmap::Answer::NotAsked: break;
    }
    return {colors::MapIdle, Shape::SquareRing};
}

// the parts of Rats (mx/maps/rats_map.h); a node or step without them reads as "not told"
const ratsmap::Node &ratsOf(const MapNode &n) { return partOf<ratsmap::Node>(n.detail); }
const ratsmap::Step &ratsOf(const MapStep &s) { return partOf<ratsmap::Step>(s.detail); }
const ratsmap::Figures &ratsOf(const NetworkMap &m) { return partOf<ratsmap::Figures>(m.detail); }

// the line from you to a peer: who opened it, or that it goes through another user
Look linkLook(ratsmap::Link link, bool inbound)
{
    return {link == ratsmap::Link::Relay ? colors::MapRelayed : inbound ? colors::MapThey : colors::MapIdle, Shape::Line};
}
Look linkLook(const MapNode &n) { return linkLook(ratsOf(n).link, ratsOf(n).inbound); }
const Look kYou{colors::MapYou, Shape::Full};

QString shortId(const QString &id, int length) { return shownAddress(id.left(length)); }

// how far out a time lies: 0 = you, 1 = the edge. Doubling the time is always the same way; fixed, so that a peer does
// not move because another one is slower
constexpr double kNearestMs = 125, kSlowestMs = 8000;
double distanceOf(int ms)
{
    const double steps = std::log2(qBound(kNearestMs, double(ms), kSlowestMs) / kNearestMs);
    return 0.16 + 0.68 * steps / std::log2(kSlowestMs / kNearestMs);
}
constexpr int kRingsMs[] = {250, 500, 1000, 2000, 4000};

} // namespace

class RatsView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    using NetworkView::NetworkView;

    QList<RowColumn> columns() const override;
    QWidget *createPanes(QWidget *parent) override;
    void showMap(const NetworkMap &map, const MapHistory &history) override;
    QString headerWords(const NetworkMap &map) const override;
    void extendMenu(QMenu *menu, const QList<NetRow> &rows) override;

private:
    static QString openedWords(const MapNode &n) { return ratsOf(n).inbound ? words::theyCalled() : words::youCalled(); }
    static QString linkWords(ratsmap::Link link)
    {
        switch (link) {
        case ratsmap::Link::Relay: return words::relayed();
        case ratsmap::Link::Tcp: return QStringLiteral("TCP");
        case ratsmap::Link::Udp: return QStringLiteral("UDP");
        case ratsmap::Link::Unknown: break;
        }
        return QString();
    }
    static QString addressWords(const MapNode &n)
    {
        return n.address.isEmpty() && ratsOf(n).link == ratsmap::Link::Relay ? words::throughAnotherUser() : shownAddress(n.address);
    }
    static QString stateWords(ratsmap::Answer answer);
    static QString resultWords(ratsmap::Answer answer, int fresh, int repeated, int over);
    static QString lastSearchWords(const MapNode &n)
    {
        const ratsmap::Node &d = ratsOf(n);
        return resultWords(d.newest, d.fresh, d.repeated, d.overLimit);
    }
    static QString nodeTip(const MapNode &n);
    static QString youTip(const NetworkMap &map);

    // the picture of the peers, step by step (drawPeers)
    struct Dot {
        MapNode node;
        QPointF at;
        double size;
        QRectF area() const { return {at.x() - size / 2, at.y() - size / 2, size, size}; }
    };
    struct Rings {
        QPointF you;
        double rx = 0, ry = 0, largest = 0;
        QPointF at(double angle, double distance) const { return you + QPointF(std::cos(angle) * rx * distance, std::sin(angle) * ry * distance); }
    };
    void drawPeers(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void drawRings(QPainter &p, const Rings &g) const;
    QList<Dot> placeDots(const Rings &g, double smallest) const;
    void drawRingTimes(QPainter &p, const Rings &g, const QRectF &you, const QList<Dot> &dots, mapdraw::Labels &labels) const;
    void drawAnswers(QPainter &p, const QRect &r, QList<MapHit> &hits) const;

    MapCanvas *m_peers = nullptr, *m_answers = nullptr;
    MapPane *m_peersPane = nullptr, *m_answersPane = nullptr;
};

// ------------------------------------------------------------------------------------------- words

QString RatsView::stateWords(ratsmap::Answer answer)
{
    switch (answer) {
    //: Networks page, Rats: what a peer did for the last search
    case ratsmap::Answer::GaveResults: return tr("gave results");
    //: Networks page, the last search: a Rats peer or an eD2k server brought only results that others had brought already
    case ratsmap::Answer::NothingNew: return tr("nothing new");
    //: Networks page, Rats: a peer was asked, no result came until now
    case ratsmap::Answer::Waiting: return tr("nothing yet");
    //: Networks page, Rats: the search is over and this peer sent no result
    case ratsmap::Answer::GaveNothing: return tr("gave nothing");
    case ratsmap::Answer::NotAsked: break;
    }
    //: Networks page, Rats: a peer that got no search yet
    return tr("not asked");
}

QString RatsView::resultWords(ratsmap::Answer answer, int fresh, int repeated, int over)
{
    if (answer != ratsmap::Answer::GaveResults && answer != ratsmap::Answer::NothingNew) return stateWords(answer);
    // [maps-3] each count its own plural
    //: Networks page, Rats: torrents a peer brought that another peer had brought already. %1: a number
    const QString again = tr("%1 repeated", nullptr, repeated).arg(fmt::number(repeated));
    const QString brought = words::comma(answer == ratsmap::Answer::NothingNew
                                             //: Networks page, the last search: a Rats peer or an eD2k server brought only results that others had brought already
                                             ? tr("nothing new")
                                             //: Networks page, Rats: torrents a peer brought that nobody had brought before. %1: a number
                                             : tr("%1 new", nullptr, fresh).arg(fmt::number(fresh)),
                                         again);
    //: Networks page, Rats: results left out because the search had its maximum. %1: a number
    return over > 0 ? words::comma(brought, tr("%1 above the maximum", nullptr, over).arg(fmt::number(over))) : brought;
}

QString RatsView::nodeTip(const MapNode &n)
{
    QStringList l{shortId(n.id, 12)};
    if (const QString program = ServerModel::nodeName(Net::Rats, n); !program.isEmpty()) l << program;
    const QString address = addressWords(n);
    if (!address.isEmpty()) l << address;
    const ratsmap::Node &d = ratsOf(n);
    l << (d.link == ratsmap::Link::Unknown ? openedWords(n) : words::comma(openedWords(n), linkWords(d.link)));
    if (d.torrents >= 0)
        l << (d.files >= 0 ? tr("Says it has: torrents %1, files %2").arg(fmt::number(d.torrents), fmt::number(d.files))
                           : tr("Says it has: torrents %1").arg(fmt::number(d.torrents)));
    else
        l << tr("Has not said how many torrents it has");
    l << tr("Last search: %1").arg(lastSearchWords(n));
    if (d.firstResultMs >= 0)
        l << tr("Time to the first result: %1 (average of the last searches it answered; its own search is part of it)").arg(words::ms(d.firstResultMs));
    if (d.newest == ratsmap::Answer::GaveNothing || d.newest == ratsmap::Answer::Waiting)
        l << tr("A peer without results sends nothing, so slow and empty look the same.");
    return l.join(QLatin1Char('\n'));
}

QString RatsView::youTip(const NetworkMap &map)
{
    QStringList l{words::you()};
    const ratsmap::Figures &f = ratsOf(map);
    const QString links = fmt::number(map.nodes.size() + map.nodesLeftOut);
    l << (f.maxLinks > 0 ? tr("Linked peers: %1 (others are let in up to %2)").arg(links, fmt::number(f.maxLinks)) : tr("Linked peers: %1").arg(links));
    if (f.dhtNodes >= 0) l << tr("DHT nodes: %1").arg(fmt::number(f.dhtNodes));
    if (f.reach != ratsmap::Reach::NotKnown)
        l << (f.reach == ratsmap::Reach::Reachable ? tr("Others can reach you: a peer opened its link to you.") : tr("Nobody has opened a link to you so far."));
    // [maps-618] why other peers get no results from this computer (the plugin searches, it keeps no index for others)
    l << tr("OctoMX searches the indexes of other peers and offers none of its own, so other peers find nothing on this computer.");
    return l.join(QLatin1Char('\n'));
}

QString RatsView::headerWords(const NetworkMap &map) const
{
    QStringList l;
    if (ratsOf(map).dhtNodes >= 0) l << tr("DHT nodes: %1").arg(fmt::number(ratsOf(map).dhtNodes));
    //: Networks page, Rats, in the line of the network's state: OctoMX searches others and has no index they could search
    l << tr("you offer no index");
    return words::listOf(l);
}

// -------------------------------------------------------------------------------------------- list

QList<RowColumn> RatsView::columns() const
{
    // a row in the colour of what its peer did for the newest search
    ColumnList l([](const NetRow &r) { return r.hasNode ? lookOf(ratsOf(r.node).newest).color() : QColor(); });
    l.add(tr("Peer"), 80, [](const NetRow &r) { return shortId(r.id, 12); }).sortBy([](const NetRow &r) { return QVariant(r.id); });
    // the program is a rats peer's name (row_names.cpp, the rule the tree uses); a peer named by its ID has none here
    // (Peer has the ID)
    l.add(tr("Program"), 102, [](const NetRow &r) { return !r.hasNode && r.server.ownName ? QString() : ServerModel::rowName(r); });
    l.add(tr("Address"), 118, [](const NetRow &r) { return r.hasNode ? addressWords(r.node) : ServerModel::rowAddress(r); });
    l.add(tr("Opened"), 64, [](const NetRow &r) { return r.hasNode ? openedWords(r.node) : QString(); });
    l.add(tr("Link"), 46, [](const NetRow &r) { return r.hasNode ? linkWords(ratsOf(r.node).link) : QString(); });
    l.add(tr("Torrents"), 58, [](const NetRow &r) { return r.hasNode && ratsOf(r.node).torrents >= 0 ? fmt::number(ratsOf(r.node).torrents) : QString(); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(ratsOf(r.node).torrents); });
    l.add(tr("Files"), 64, [](const NetRow &r) { return ratsOf(r.node).files >= 0 ? fmt::number(ratsOf(r.node).files) : QString(); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(ratsOf(r.node).files); });
    //: Networks page, Rats: a column: the time from a search to the first result of this peer
    l.add(tr("First Result"), 70, [](const NetRow &r) { const int ms = ratsOf(r.node).firstResultMs; return ms >= 0 ? words::ms(ms) : QString(); })
        .right()
        .sortBy([](const NetRow &r) { const int ms = ratsOf(r.node).firstResultMs; return QVariant(ms >= 0 ? ms : std::numeric_limits<int>::max()); });
    l.add(tr("Last Search"), 150, [](const NetRow &r) { return r.hasNode ? lastSearchWords(r.node) : QString(); })
        .sortBy([](const NetRow &r) {
            const ratsmap::Node &d = ratsOf(r.node);
            return QVariant(d.fresh > 0 || d.repeated > 0 ? d.fresh * Q_INT64_C(1000000) + d.repeated : qint64(-int(d.newest) - 1));
        })
        .fill();
    // how long the link is open: on the view's clock, so it stands still while the tab is paused
    //: Networks page, Rats, a column: how long the link to this peer has been open ("4 min 12 s")
    l.add(tr("Linked For"), 66, [this](const NetRow &r) { return durationText(ratsOf(r.node).linkedSince); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(-ratsOf(r.node).linkedSince); });
    return l.list();
}

void RatsView::extendMenu(QMenu *menu, const QList<NetRow> &rows)
{
    addCopyId(menu, rows, [](const NetRow &r) { return r.id; });
}

// ------------------------------------------------------------------------------------------- panes

QWidget *RatsView::createPanes(QWidget *parent)
{
    QSplitter *split = addSplitter(Qt::Horizontal, parent, QStringLiteral("panes"), {670, 330});
    m_peers = addCanvas(QStringLiteral("peers"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { drawPeers(p, r, hits); });
    m_answers = addCanvas(QStringLiteral("answers"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { drawAnswers(p, r, hits); });
    m_peersPane = addPane(split, m_peers, tr("Peers by time to the first result (size = torrents)"));
    m_answersPane = addPane(split, m_answers, tr("Results per peer"));
    split->setStretchFactor(0, 2);
    split->setStretchFactor(1, 1);
    return split;
}

void RatsView::showMap(const NetworkMap &map, const MapHistory &)
{
    const bool searched = !map.runs.isEmpty();
    const bool running = searched && map.runs.first().ended == 0;
    // peers without a result: only one of these three words fits at a time
    const ratsmap::Answer silent = !searched ? ratsmap::Answer::NotAsked : running ? ratsmap::Answer::Waiting : ratsmap::Answer::GaveNothing;
    // [maps-3] and every other state a peer is drawn in (peers that came after the search are "not asked"): the
    // legend names every look of the picture
    QSet<ratsmap::Answer> drawn;
    for (const MapNode &n : map.nodes) drawn << ratsOf(n).newest;
    QList<LegendEntry> legend;
    for (const ratsmap::Answer answer : {ratsmap::Answer::GaveResults, ratsmap::Answer::NothingNew, ratsmap::Answer::Waiting, ratsmap::Answer::GaveNothing,
                                         ratsmap::Answer::NotAsked})
        if (answer == silent || answer == ratsmap::Answer::GaveResults || answer == ratsmap::Answer::NothingNew || drawn.contains(answer))
            legend << legendEntry(lookOf(answer), stateWords(answer));
    legend << legendEntry(linkLook(ratsmap::Link::Tcp, true), words::theyCalled()) << legendEntry(linkLook(ratsmap::Link::Relay, false), words::relayed());
    m_peersPane->setLegend(legend);
    if (searched) {
        const MapRun &run = map.runs.first();
        int repeated = 0;
        for (const MapStep &s : run.steps) repeated += ratsOf(s).repeated;
        //: Networks page, Rats: %1: the words the user searched for
        m_answersPane->setCaption(tr("Results for \"%1\"").arg(run.subject));
        //: Networks page, Rats: the legend of a chart: %1 torrents nobody had brought before
        m_answersPane->setLegend({{QString(colors::MapGood), tr("new: %1").arg(fmt::number(run.results))},
                                  //: Networks page, Rats: the legend of a chart: %1 torrents another peer had brought already
                                  {QString(colors::MapKnown), tr("repeated: %1").arg(fmt::number(repeated))}});
    } else {
        m_answersPane->setCaption(tr("Results per peer"));
        m_answersPane->setLegend({});
    }
    setHint(m_peers, map.nodes.isEmpty() ? tr("No peer is linked yet.") : QString());
    setHint(m_answers, !searched                         ? words::searchHint()
                       : map.runs.first().steps.isEmpty() ? tr("No peer was linked during the last search.")
                                                          : QString());
}

// ------------------------------------------------------------------------------------------- the peers
// you in the middle, each peer on its own angle, the slower the further out; without a time, and after a search that
// brought nothing from it, on the edge
void RatsView::drawPeers(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    Rings g;
    g.largest = qBound(double(S(12)), qMin(r.width(), r.height()) / 7.0, double(S(38)));
    g.you = QRectF(r).center();
    g.rx = r.width() / 2.0 - g.largest / 2 - S(6);
    g.ry = r.height() / 2.0 - g.largest / 2 - S(4);
    if (g.rx < S(20) || g.ry < S(12)) return;
    drawRings(p, g);
    const QList<Dot> dots = placeDots(g, S(7));
    for (const Dot &d : dots) {
        const bool relayed = ratsOf(d.node).link == ratsmap::Link::Relay;
        // [maps-3] relayed: dashed, as on the OctoMX tab (one look for one meaning)
        mapdraw::line(&p, hits, g.you, d.at, linkLook(d.node), relayed ? Qt::DashLine : Qt::SolidLine);
    }
    mapdraw::Labels labels(&p, r);
    for (const Dot &d : dots) {
        const Look look = lookOf(ratsOf(d.node).newest);
        if (look.shape != Shape::Full)   // no line shows through a ring
            mapdraw::dot(&p, d.at, d.size, color(colors::GraphBackground), look.shape == Shape::Ring ? Shape::Full : Shape::Square);
        const MapNode n = d.node;
        labels.block(mapdraw::node(&p, hits, n.id, d.at, d.size, look, [n] { return nodeTip(n); }));
    }
    const NetworkMap shown = map();
    const QRectF me = mapdraw::node(&p, hits, QString(), g.you, S(11), kYou, [shown] { return youTip(shown); });
    labels.block(me);
    labels.put(me, words::you(), kYou.color());
    drawRingTimes(p, g, me, dots, labels);
    if (hideAddresses()) return;   // [maps-3] a dot named "hidden" says nothing: no names then (as Soulseek)
    for (const Dot &d : dots) labels.put(d.area(), shortId(d.node.id, 6), color(colors::GraphText));
}

// a dotted ring at each time, a full one at the edge
void RatsView::drawRings(QPainter &p, const Rings &g) const
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(mapdraw::gridColor(), uiLine(), Qt::DotLine));
    for (const int ms : kRingsMs) p.drawEllipse(g.you, g.rx * distanceOf(ms), g.ry * distanceOf(ms));
    p.setPen(QPen(mapdraw::gridColor(), uiLine()));
    p.drawEllipse(g.you, g.rx, g.ry);
    p.restore();
}

// where each peer goes and how large it is, the largest first, so that a small one is never hidden behind it
QList<RatsView::Dot> RatsView::placeDots(const Rings &g, double smallest) const
{
    // one unit for all dots: a wild claim is no larger than the largest dot, and does not make the others tiny
    // (counted in thousands: most peers know some thousand torrents at least, and the logarithm needs the room)
    constexpr qint64 kThousand = 1000, kMany = 10000000 / kThousand;
    QList<Dot> dots;
    for (const MapNode &n : map().nodes) {
        const ratsmap::Node &k = ratsOf(n);
        const bool edge = k.firstResultMs < 0 || k.newest == ratsmap::Answer::GaveNothing;
        dots << Dot{n, g.at(mapdraw::angleOf(n.place, n.id), edge ? 1.0 : distanceOf(k.firstResultMs)), mapdraw::sizeOf(k.torrents / kThousand, kMany, smallest, g.largest)};
    }
    std::stable_sort(dots.begin(), dots.end(), [](const Dot &a, const Dot &b) { return a.size > b.size; });
    return dots;
}

// the times, downwards from the middle, as many as have room
void RatsView::drawRingTimes(QPainter &p, const Rings &g, const QRectF &you, const QList<Dot> &dots, mapdraw::Labels &labels) const
{
    const QFontMetrics fm(p.font());
    double last = g.you.y() + you.height() / 2 + fm.height();
    for (const int ms : kRingsMs) {
        const double y = g.you.y() + g.ry * distanceOf(ms);
        if (y - fm.height() / 2.0 < last) continue;
        const QString text = ms < 1000 ? words::ms(ms) : words::seconds(fmt::number(ms / 1000));
        const QRectF spot(g.you.x() - fm.horizontalAdvance(text) / 2.0, y - fm.height() / 2.0, fm.horizontalAdvance(text) + S(2), fm.height());
        if (std::any_of(dots.cbegin(), dots.cend(), [&](const Dot &d) { return d.area().intersects(spot); })) continue;
        p.fillRect(spot, color(colors::GraphBackground));
        p.setPen(color(colors::MapIdle));
        draw::text(&p, spot.toAlignedRect(), Qt::AlignHCenter, text);
        labels.block(spot);
        last = spot.bottom();
    }
}

// --------------------------------------------------------------------------------------- the answers
void RatsView::drawAnswers(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    if (map().runs.isEmpty()) return;
    const MapRun &run = map().runs.first();
    QList<const MapStep *> steps;
    for (const MapStep &s : run.steps) steps << &s;
    std::stable_sort(steps.begin(), steps.end(), [](const MapStep *a, const MapStep *b) {
        const int ra = ratsOf(*a).repeated, rb = ratsOf(*b).repeated;
        return a->results != b->results ? a->results > b->results : ra != rb ? ra > rb : a->answered > 0 && b->answered == 0;
    });
    QList<mapdraw::Bar> rows;
    for (const MapStep *s : std::as_const(steps)) {
        mapdraw::Bar b;
        b.id = s->node;
        b.label = shortId(s->node, 6);
        const ratsmap::Step &k = ratsOf(*s);
        b.values = {s->results, k.repeated};
        b.colorKeys = {QString(colors::MapGood), QString(colors::MapKnown)};
        b.openEnd = k.overLimit > 0;
        b.makeTip = [step = *s] {
            const ratsmap::Step &k = ratsOf(step);
            QStringList tip{shortId(step.node, 12), resultWords(k.answer, step.results, k.repeated, k.overLimit)};
            if (step.answered > 0) tip << tr("First result after %1").arg(words::ms(step.answered - step.asked));
            return tip.join(QLatin1Char('\n'));
        };
        rows << b;
    }
    mapdraw::bars(&p, r, rows, false, &hits);
}

NetworkView *createRatsView(NetworkTab *tab)
{
    return new RatsView(tab);
}

} // namespace mx::ui
