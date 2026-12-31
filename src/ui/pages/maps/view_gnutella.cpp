// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Gnutella" of the Networks page (docs/designs/network-maps/gnutella.md): who answered the last search,
// in rings by hops behind the ultrapeers; messages of the last minute by kind; the search table the ultrapeers hold.
// [maps-3] On the common base (network_view.h): panes, splitters, sentences, the clock of "Connected for" and the colours
// come from there; what is left here is what only Gnutella has.
#include "ui/pages/maps/network_view.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtGui/QPainter>
#include <QtWidgets/QWidget>

#include <algorithm>
#include <climits>
#include <cmath>

#include "mx/maps/gnutella_map.h"
#include "mx/settings_keys.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/draw.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/networks/network_tab.h"

namespace mx::ui {

namespace {
namespace gm = mx::gnutmap;
namespace colors = keys::colors;
using mapdraw::Look;
using mapdraw::Shape;

constexpr double kInner = 0.27;              // the ring of the ultrapeers, as a part of the way to the edge

QString usersText(qint64 n) { return MapWords::tr("%1 user(s)", nullptr, int(n)).arg(fmt::number(n)); }
QString filesText(qint64 n) { return MapWords::tr("%1 file(s)", nullptr, int(n)).arg(fmt::number(n)); }

// "Quillnet/2.4 (2024-03-01; Linux)" without what is in brackets
QString shortProgram(const QString &name) { return name.section(QStringLiteral(" ("), 0, 0).trimmed(); }

// the program of a row, which is its name on Gnutella: by the rule of Gnutella the tree uses too (row_names.cpp: a
// vendor string as a program, a remembered ultrapeer by its host, hidden as an address). An ultrapeer that has said no
// program is named by its address, which has its own column here: none in this one
QString programOf(const NetRow &r) { return r.hasServer && r.server.name == r.server.address ? QString() : ServerModel::rowName(r); }
QString programOfNode(const MapNode &n) { return ServerModel::nodeName(Net::Gnutella, n); }

// [maps-3] the network's own parts of the map (mx/maps/gnutella_map.h); what has none reads as "none"
const gm::Node &gnutOf(const MapNode &n) { return partOf<gm::Node>(n.detail); }
const gm::Step &gnutOf(const MapStep &s) { return partOf<gm::Step>(s.detail); }
const gm::Figures &figuresOf(const NetworkMap &m) { return partOf<gm::Figures>(m.detail); }

gm::Link linkOf(const MapNode &n) { return gnutOf(n).link; }
bool linked(const MapNode &n) { return linkOf(n) == gm::Link::Linked; }
gm::Answer answerOf(const MapStep &s) { return gnutOf(s).answer; }
int hopsOf(const MapStep &s) { return gnutOf(s).hops; }

// ------------------------------------------------------------------------------------- states and words
// a user who answered the search
Look lookOf(gm::Answer a)
{
    switch (a) {
    case gm::Answer::Firewalled: return {colors::MapWaiting, Shape::Ring};
    case gm::Answer::Busy: return {colors::MapBusy, Shape::SquareRing};
    case gm::Answer::None:
    case gm::Answer::Direct: break;
    }
    return {colors::MapGood, Shape::Full};
}

QString answerWord(gm::Answer a)
{
    switch (a) {
    case gm::Answer::Firewalled: return MapWords::tr("firewalled");
    //: Gnutella: a user without a free upload slot
    case gm::Answer::Busy: return MapWords::tr("busy");
    case gm::Answer::None:
    case gm::Answer::Direct: break;
    }
    //: Gnutella: a user others can connect to
    return MapWords::tr("direct");
}

// an ultrapeer of the picture: linked, being connected, or gone since it brought answers
enum class Up { Linked, Connecting, Gone };
Look lookOf(Up u)
{
    switch (u) {
    case Up::Connecting: return {colors::MapWaiting, Shape::SquareRing};
    case Up::Gone: return {colors::MapIdle, Shape::SquareRing};
    case Up::Linked: break;
    }
    return {colors::MapThey, Shape::Square};
}
// the line from you to it
Look lineOf(Up u) { return {u == Up::Linked ? colors::MapThey : colors::MapWaiting, Shape::Line}; }

QString upWord(Up u)
{
    switch (u) {
    case Up::Connecting: return MapWords::tr("Connecting...");
    case Up::Gone: return MapWords::tr("no longer connected");
    case Up::Linked: break;
    }
    return MapWords::tr("ultrapeer");
}

const Look kYou{colors::MapYou, Shape::Full};
const Look kReceived{colors::MapKnown, Shape::Square}, kSent{colors::MapYou, Shape::Square};
const Look kUsed{colors::MapThey, Shape::Square};   // a slot of the search table that is used

QString tableText(gm::Table table)
{
    switch (table) {
    //: Gnutella, the search table at an ultrapeer: it has the table as it is now
    case gm::Table::Current: return MapWords::tr("sent");
    //: Gnutella, the search table at an ultrapeer: the shared files changed since it was sent
    case gm::Table::Old: return MapWords::tr("old, sent again soon");
    //: Gnutella, the search table at an ultrapeer
    case gm::Table::NotSent: return MapWords::tr("not sent");
    }
    return QString();
}
gm::Table tableOf(const MapNode &n) { return gnutOf(n).table; }

QString linkText(const MapNode &n)
{
    QStringList l;
    if (gnutOf(n).tls) l << QStringLiteral("TLS");
    if (gnutOf(n).deflate) l << QStringLiteral("deflate");
    return words::listOf(l);
}

QString hopsText(int hops) { return hops >= gm::kFarthest ? MapWords::tr("%1 or more").arg(gm::kFarthest) : fmt::number(hops); }

// ------------------------------------------------------------------------------------------------ the view
class GnutellaView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    using NetworkView::NetworkView;
    QList<RowColumn> columns() const override;
    QWidget *createPanes(QWidget *parent) override;
    void showMap(const NetworkMap &map, const MapHistory &history) override;
    QString headerWords(const NetworkMap &map) const override;

private:
    // an ultrapeer in the picture; not here: it brought answers of the search and is no longer linked
    struct Ultrapeer {
        QString id;
        MapNode node;
        bool here = false;
        int found = 0;                       // users of the search it brought
        QList<int> ownAnswers;               // files of its own answers to the search (hops 0)
        Up state() const { return !here ? Up::Gone : linked(node) ? Up::Linked : Up::Connecting; }
    };
    // where things go in the picture of the answers (paintAnswers)
    struct Rings {
        QRectF area;
        QPointF mid;
        int farthest = 3;                    // hops of the outer ring
        qint64 most = 1;                     // the most files of one user
        double way(int hops) const { return kInner + (1.0 - kInner) * hops / farthest; }
        QPointF at(double angle, double part) const
        {
            return mid + QPointF(std::cos(angle) * part * area.width() / 2, std::sin(angle) * part * area.height() / 2);
        }
    };
    struct Spot {
        MapStep step;
        QPointF at;
    };

    const MapRun *run() const { return map().runs.isEmpty() ? nullptr : &map().runs.first(); }
    QList<Ultrapeer> ultrapeers() const;
    void placeUltrapeers();
    QString nodeState(const MapNode &n) const;
    QString upTip(const Ultrapeer &u) const;
    static QString answerTip(const MapStep &s, qint64 started);
    QString youTip() const;
    QString statusLine() const;

    void paintAnswers(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void drawRings(QPainter &p, const Rings &g) const;
    void drawHops(QPainter &p, const Rings &g, mapdraw::Labels &labels) const;
    QList<Spot> drawAnswerLines(QPainter &p, const Rings &g, QList<MapHit> &hits) const;
    void drawUltrapeerLines(QPainter &p, const Rings &g, QList<MapHit> &hits) const;
    void drawUltrapeers(QPainter &p, const Rings &g, const QRectF &you, QList<MapHit> &hits, mapdraw::Labels &labels) const;
    void drawStatusLine(QPainter &p, const QRect &r, const QString &line, QList<MapHit> &hits) const;
    void paintMessages(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void paintTable(QPainter &p, const QRect &r, QList<MapHit> &hits) const;

    QList<Ultrapeer> m_ultrapeers;           // of the map on the screen (showMap)
    QHash<QString, double> m_angles;         // of the ultrapeers in the picture: kept while they are in it
    MapPane *m_answersPane = nullptr;
    MapCanvas *m_answers = nullptr, *m_messages = nullptr, *m_table = nullptr;
};

// ------------------------------------------------------------------------------------------------------ the list

QString GnutellaView::nodeState(const MapNode &n) const
{
    if (linkOf(n) == gm::Link::Connecting) return tr("Connecting...");
    //: Networks, a Gnutella ultrapeer: the connection is open, the two programs introduce themselves
    if (linkOf(n) == gm::Link::Greeting) return tr("Connected, waiting for its answer");
    // how long: on the view's clock, so it stands still while the tab is paused
    const QString open = durationText(gnutOf(n).linkedSince);
    //: Networks page, the state of a Gnutella ultrapeer: the connection is open (since when is not known)
    const QString s = open.isEmpty() ? tr("Connected")
                                     //: Networks page, the state of a Gnutella ultrapeer: the connection is open. %1: "2 h 14 min"
                                     : tr("Connected for %1").arg(open);
    if (!gnutOf(n).noQueries) return s;
    //: added to the state of a Gnutella ultrapeer, after "Connected for 2 h 14 min, "
    const QString noSearches = tr("takes no searches now");
    return words::comma(s, noSearches);
}

QList<RowColumn> GnutellaView::columns() const
{
    // a number of a linked ultrapeer (-1: none, the cell is empty)
    using Field = qint64 (*)(const gm::Node &);
    const auto number = [](Field f) {
        return [f](const NetRow &r) { return r.hasNode && linked(r.node) ? f(gnutOf(r.node)) : qint64(-1); };
    };
    const auto bytes = [number](Field f) {
        return [value = number(f)](const NetRow &r) { const qint64 v = value(r); return v < 0 ? QString() : fmt::size(v); };
    };
    const auto sortBy = [number](Field f) { return [value = number(f)](const NetRow &r) { return QVariant(value(r)); }; };
    const Field bytesIn = [](const gm::Node &d) { return d.bytesIn; };
    const Field bytesOut = [](const gm::Node &d) { return d.bytesOut; };
    const Field found = [](const gm::Node &d) { return qint64(d.found); };

    QList<RowColumn> all{columns::address(130)};
    ColumnList l;
    l.add(tr("Program"), 130, &programOf);
    l.add(columns::state(170).title, 170, [this](const NetRow &r) { return r.hasNode ? nodeState(r.node) : ServerModel::serverStatusText(r.server); }).fill();
    l.add(tr("Ping"), 50, [](const NetRow &r) { return r.hasNode && gnutOf(r.node).pingMs >= 0 ? words::ms(gnutOf(r.node).pingMs) : QString(); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(r.hasNode ? gnutOf(r.node).pingMs : -1); });
    l.add(tr("Received"), 62, bytes(bytesIn)).right().sortBy(sortBy(bytesIn));
    l.add(tr("Sent"), 62, bytes(bytesOut)).right().sortBy(sortBy(bytesOut));
    //: Networks, column of the Gnutella ultrapeers: how the connection is made ("TLS, deflate")
    l.add(tr("Link"), 70, [](const NetRow &r) { return r.hasNode ? linkText(r.node) : QString(); });
    //: Networks, column of the Gnutella ultrapeers: whether it has our search table (QRP)
    l.add(tr("Search Table"), 80, [](const NetRow &r) { return r.hasNode && linked(r.node) ? tableText(tableOf(r.node)) : QString(); });
    //: Networks, column of the Gnutella ultrapeers: users who answered the last search through it
    l.add(tr("Users Found"), 74, [value = number(found)](const NetRow &r) { const qint64 v = value(r); return v < 0 ? QString() : fmt::number(v); })
        .right()
        .sortBy(sortBy(found));
    return all + l.list();
}

QString GnutellaView::headerWords(const NetworkMap &map) const
{
    // (no figures: the network does not run)
    if (!map.detail.get<gm::Figures>()) return QString();
    //: Networks, the header of the Gnutella tab, after "Connected to 3 ultrapeers, ": how many others it remembers
    return tr("%1 known", nullptr, figuresOf(map).known).arg(fmt::number(figuresOf(map).known));
}

// ----------------------------------------------------------------------------------------------------- the panes

QWidget *GnutellaView::createPanes(QWidget *parent)
{
    QSplitter *all = addSplitter(Qt::Horizontal, parent, QStringLiteral("panes"), {640, 340});
    m_answers = addCanvas(QStringLiteral("answers"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintAnswers(p, r, hits); });
    m_answersPane = addPane(all, m_answers, tr("Who answered your last search"));
    // every look of the picture, an ultrapeer being connected or gone too: they come and go often, and a legend that
    // changed with them would make the picture jump
    QList<LegendEntry> legend{legendEntry(lookOf(Up::Linked), upWord(Up::Linked))};
    for (const gm::Answer a : {gm::Answer::Direct, gm::Answer::Firewalled, gm::Answer::Busy}) legend << legendEntry(lookOf(a), answerWord(a));
    for (const Up u : {Up::Connecting, Up::Gone}) legend << legendEntry(lookOf(u), upWord(u));
    m_answersPane->setLegend(legend);
    QSplitter *right = addSplitter(Qt::Vertical, all, QStringLiteral("panesRight"), {150, 130});
    m_messages = addCanvas(QStringLiteral("messages"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintMessages(p, r, hits); }, NoRows);
    m_messages->setDescribedByTips(true);   // [maps-618] F-14 the numbers for a screen reader
    addPane(right, m_messages, tr("Messages in the last minute"))
        ->setLegend({legendEntry(kReceived, tr("received")), legendEntry(kSent, tr("sent", "messages"))});
    m_table = addCanvas(QStringLiteral("table"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintTable(p, r, hits); }, NoRows);
    //: Gnutella: the part of the search table that is used
    addPane(right, m_table, tr("Search table for the ultrapeers"))->setLegend({legendEntry(kUsed, tr("used"))});
    all->setStretchFactor(0, 2);
    all->setStretchFactor(1, 1);
    return all;
}

void GnutellaView::showMap(const NetworkMap &map, const MapHistory &history)
{
    m_ultrapeers = ultrapeers();
    placeUltrapeers();
    QString caption = tr("Who answered your last search");
    if (const MapRun *r = run()) {
        // the words were made one line of at most kMapTextMax by the plugin (mapText); here they get the room of a caption
        const QString subject = fmt::elide(r->subject, m_answersPane->fontMetrics(), S(170));
        //: Networks, the Gnutella tab. %1: the words of the user's search, %2: "74 users"
        caption = tr("Who answered \"%1\": %2").arg(subject, usersText(r->answered));
        if (r->stepsLeftOut > 0) caption = words::comma(caption, words::shownOf(r->steps.size(), r->steps.size() + r->stepsLeftOut));
    }
    m_answersPane->setCaption(caption);
    // a picture of what the map has; the network's own state (switched off) is the frame's sentence

    setHint(m_answers, map.nodes.isEmpty() && !run() ? tr("No ultrapeer is connected yet.") : QString());
    setHint(m_messages, history.series.isEmpty() ? words::firstNumbers() : QString());
    // [maps-3] an empty table: nothing is shared, or the shared files are not in it yet (it is made after they are read)
    const gm::Figures &f = figuresOf(map);
    setHint(m_table, f.tableSlotsUsed > 0 ? QString()
                     : f.files == 0       ? tr("The search table is empty: no file is shared here, so the ultrapeers pass no searches on to you.")
                                          //: Networks page, Gnutella: files are shared, the table that tells the ultrapeers about them is not made yet
                                          : tr("The search table is not made yet: your shared files come into it once they are read."));
}

// the linked ones and those being connected, then those that brought an answer and are gone
QList<GnutellaView::Ultrapeer> GnutellaView::ultrapeers() const
{
    QHash<QString, int> found;
    QHash<QString, QList<int>> own;
    QStringList order;
    if (const MapRun *r = run())
        for (const MapStep &s : r->steps) {
            if (++found[s.from] == 1) order << s.from;
            if (hopsOf(s) == 0) own[s.from] << s.results;
        }
    QList<Ultrapeer> l;
    QSet<QString> here;
    for (const MapNode &n : map().nodes) {
        l << Ultrapeer{n.id, n, true, found.value(n.id), own.value(n.id)};
        here.insert(n.id);
    }
    for (const QString &id : std::as_const(order))
        if (!here.contains(id)) l << Ultrapeer{id, MapNode(), false, found.value(id), own.value(id)};
    return l;
}

// An ultrapeer gets its angle from its id. When another one is too near, the next free place; it keeps that as long as it
// is in the picture, whoever comes or goes.
void GnutellaView::placeUltrapeers()
{
    constexpr double kTurn = 2 * M_PI;
    QHash<QString, double> kept;
    for (const Ultrapeer &u : std::as_const(m_ultrapeers))
        if (const auto it = m_angles.constFind(u.id); it != m_angles.constEnd()) kept.insert(u.id, *it);
    const double apart = qMin(1.2, kTurn / qMax(1, int(m_ultrapeers.size())) * 0.6);
    const auto isFree = [&](double a) {
        for (const double b : std::as_const(kept)) {
            const double d = std::abs(std::remainder(a - b, kTurn));
            if (d < apart) return false;
        }
        return true;
    };
    for (const Ultrapeer &u : std::as_const(m_ultrapeers)) {
        if (kept.contains(u.id)) continue;
        const double wish = mapdraw::angleOf({}, u.id);
        double at = wish;
        for (int i = 0; i < 72 && !isFree(at); ++i) at = std::fmod(wish + (i + 1) * kTurn / 72, kTurn);
        kept.insert(u.id, at);
    }
    m_angles = kept;
}

// ------------------------------------------------------------------------------------------------- tool tips
// made when the mouse rests on a dot (MapHit::makeTip), from copies

QString GnutellaView::upTip(const Ultrapeer &u) const
{
    QStringList l;
    const QString address = shownAddress(u.id);
    if (!u.here) {
        l << address << tr("Ultrapeer, no longer connected");
    } else {
        const MapNode &n = u.node;
        if (const QString program = programOfNode(n); !program.isEmpty()) l << program;
        l << address << nodeState(n);
        const QString how = linkText(n);
        if (!how.isEmpty()) l << how;
        const gm::Node &d = gnutOf(n);
        if (d.pingMs >= 0) l << tr("Ping: %1").arg(words::ms(d.pingMs));
        if (linked(n)) {
            l << tr("Received %1, sent %2").arg(fmt::size(d.bytesIn), fmt::size(d.bytesOut));
            l << tr("Messages received: %1, sent: %2").arg(fmt::number(d.messagesIn), fmt::number(d.messagesOut));
            l << tr("Search table: %1").arg(tableText(d.table));
            if (d.pushProxy) l << tr("Passes requests on to you (push proxy)");
        }
    }
    if (u.found > 0) l << tr("Users found through it: %1").arg(fmt::number(u.found));
    for (const int files : u.ownAnswers)
        //: Gnutella: the ultrapeer has matching files too. %1: "3 files"
        l << tr("It answered the search itself: %1").arg(filesText(files));
    return l.join(QLatin1Char('\n'));
}

QString GnutellaView::answerTip(const MapStep &s, qint64 started)
{
    QStringList l;
    const gm::Step &d = gnutOf(s);
    if (!d.program.isEmpty()) l << withoutAddressesInProgram(d.program, {d.address});   // the program an answer names
    //: the address a Gnutella user's answer names; %1: "192.0.2.18:6346"
    if (!d.address.isEmpty()) l << tr("Says it is at %1").arg(shownAddress(d.address));
    if (d.firewalled) l << answerWord(gm::Answer::Firewalled);
    if (answerOf(s) == gm::Answer::Busy) l << answerWord(gm::Answer::Busy);
    l << tr("Matching files: %1").arg(fmt::number(s.results));
    //: Gnutella: how far the user is behind the ultrapeer %2. %1: a number, or "7 or more"
    l << tr("Hops: %1, through %2").arg(hopsText(hopsOf(s)), shownAddress(s.from));
    if (started > 0 && s.answered >= started) l << tr("Answered after %1 s").arg(mapclock::secondsNumber(s.answered - started, 0));
    return l.join(QLatin1Char('\n'));
}

QString GnutellaView::youTip() const
{
    QStringList mine{tr("You: a leaf of the ultrapeers around you")};
    if (figuresOf(map()).firewalled) mine << answerWord(gm::Answer::Firewalled);
    return mine.join(QLatin1Char('\n'));
}

// the line under the picture of the answers while there are none to draw (the ultrapeers are drawn all the same)
QString GnutellaView::statusLine() const
{
    const MapRun *search = run();
    if (!search) return words::searchHint();
    if (!search->steps.isEmpty()) return QString();
    if (search->ended) return tr("Nobody answered this search.");
    if (search->asked == 0) return tr("No ultrapeer has this search yet.");
    // [maps-618] asked counts ultrapeers and answered counts users: so never "answered of asked"
    //: Networks page, Gnutella, under the picture of a search no user has answered yet. %n: the ultrapeers it went to
    return tr("Sent to %n ultrapeer(s), waiting for answers", nullptr, search->asked);
}

// ------------------------------------------------------------------------------------- who answered
// You in the middle, the ultrapeers on the inner ring, each user who answered on the ring of its hops, on the side of
// the ultrapeer that brought the answer: from an ultrapeer to its users only the length of the way is known
void GnutellaView::paintAnswers(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const QFontMetrics fm(p.font());
    const QString line = statusLine();
    const int lineH = line.isEmpty() ? 0 : fm.height() + S(4);
    Rings g;
    // [maps-3] the words "hops: 5" sit on the bottom of the outer ring, half below it: the margin keeps them inside
    const int below = qMax(S(8), fm.height() / 2 + S(2));
    g.area = QRectF(r).adjusted(S(12), S(8), -S(12), -below - lineH);
    if (g.area.width() < S(30) || g.area.height() < S(20)) return;
    g.mid = g.area.center();
    if (const MapRun *search = run())
        for (const MapStep &s : search->steps) {
            g.farthest = qMax(g.farthest, hopsOf(s));
            g.most = qMax<qint64>(g.most, s.results);
        }
    mapdraw::Labels labels(&p, r);
    drawRings(p, g);
    const QList<Spot> spots = drawAnswerLines(p, g, hits);
    drawUltrapeerLines(p, g, hits);
    drawHops(p, g, labels);
    for (const Spot &s : spots)   // the labels drawn after them keep them free
        labels.block(mapdraw::node(&p, hits, QString(), s.at, mapdraw::sizeOf(s.step.results, g.most, S(5), S(12)), lookOf(answerOf(s.step)),
                                   [step = s.step, started = run()->started] { return answerTip(step, started); }));
    const QRectF me = mapdraw::node(&p, hits, QString(), g.mid, S(12), kYou, [this] { return youTip(); });
    labels.block(me);
    drawUltrapeers(p, g, me, hits, labels);
    if (!line.isEmpty()) drawStatusLine(p, r, line, hits);
}

// the rings: the inner one of the ultrapeers, a dotted one for each number of hops
void GnutellaView::drawRings(QPainter &p, const Rings &g) const
{
    const QColor grid = mapdraw::gridColor(), faint = color(colors::MapIdle);
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setBrush(Qt::NoBrush);
    for (int h = 0; h <= g.farthest; ++h) {
        p.setPen(QPen(h == 0 ? faint : grid, uiLine(), h == 0 ? Qt::SolidLine : Qt::DotLine));
        p.drawEllipse(g.mid, g.way(h) * g.area.width() / 2, g.way(h) * g.area.height() / 2);
    }
    p.restore();
}

// the number of hops of each ring at its bottom, over the lines that cross it
void GnutellaView::drawHops(QPainter &p, const Rings &g, mapdraw::Labels &labels) const
{
    const QFontMetrics fm(p.font());
    p.setPen(color(colors::MapIdle));
    for (int h = 1; h <= g.farthest; ++h) {
        //: Gnutella, a ring of the picture: users that many hops behind the ultrapeers
        const QString t = tr("hops: %1").arg(h == gm::kFarthest ? hopsText(h) : QString::number(h));
        const QPointF c = g.at(M_PI / 2, g.way(h));
        const QRectF a(c.x() - fm.horizontalAdvance(t) / 2.0 - S(2), c.y() - fm.height() / 2.0, fm.horizontalAdvance(t) + S(4), fm.height());
        p.fillRect(a, color(colors::GraphBackground));
        draw::text(&p, a.toAlignedRect(), Qt::AlignHCenter, t);
        labels.block(a);
    }
}

// the dotted lines from an ultrapeer to the users it brought; returns where each user goes
QList<GnutellaView::Spot> GnutellaView::drawAnswerLines(QPainter &p, const Rings &g, QList<MapHit> &hits) const
{
    QList<Spot> spots;
    const MapRun *search = run();
    if (!search) return spots;
    const int wanted = qBound(2, figuresOf(map()).wanted > 0 ? figuresOf(map()).wanted : 3, 10);
    const double spread = qMin(2.4, 2 * M_PI / wanted * 0.95);
    for (const MapStep &s : search->steps) {
        const int hops = hopsOf(s);
        if (hops == 0) continue;             // the ultrapeer's own answer: in its tool tip
        const double base = m_angles.value(s.from);
        const double part = mapdraw::angleOf({}, s.node) / (2 * M_PI) - 0.5;
        spots << Spot{s, g.at(base + part * spread, g.way(hops))};
        mapdraw::line(&p, hits, g.at(base, kInner), spots.last().at, lookOf(answerOf(s)), Qt::DotLine, 90.0 / 255);
    }
    return spots;
}

// from you to each ultrapeer: a full line to a linked one, dashed while it is being connected
void GnutellaView::drawUltrapeerLines(QPainter &p, const Rings &g, QList<MapHit> &hits) const
{
    for (const Ultrapeer &u : m_ultrapeers) {
        if (!u.here) continue;
        const QPointF to = g.at(m_angles.value(u.id), kInner);
        if (u.state() == Up::Linked) mapdraw::line(&p, hits, g.mid, to, lineOf(Up::Linked), Qt::SolidLine, 1.0, S(2));
        else mapdraw::line(&p, hits, g.mid, to, lineOf(Up::Connecting), Qt::DashLine);
    }
}

// the ultrapeers on the inner ring, and the labels: you first, then who brought the most, those without a link last
void GnutellaView::drawUltrapeers(QPainter &p, const Rings &g, const QRectF &you, QList<MapHit> &hits, mapdraw::Labels &labels) const
{
    QList<Ultrapeer> byFound = m_ultrapeers;
    std::stable_sort(byFound.begin(), byFound.end(), [](const Ultrapeer &a, const Ultrapeer &b) {
        return a.state() != b.state() ? int(a.state()) < int(b.state()) : a.found > b.found;
    });
    QList<QRectF> squares;
    for (const Ultrapeer &u : std::as_const(byFound)) {
        const QRectF a = mapdraw::node(&p, hits, u.id, g.at(m_angles.value(u.id), kInner), S(11), lookOf(u.state()), [this, u] { return upTip(u); });
        labels.block(a);
        squares << a;
        // [maps-618] B7 the line from you to it: no label of you or of it lies on it where there is another place
        if (u.here) labels.line(QLineF(g.mid, g.at(m_angles.value(u.id), kInner)));
    }
    //: Gnutella, the middle of the picture
    labels.put(you, tr("You (leaf)"), kYou.color());
    const QColor text = color(colors::GraphText), faint = color(colors::MapIdle);
    for (int i = 0; i < byFound.size(); ++i) {
        const Ultrapeer &u = byFound.at(i);
        QString t;
        if (u.state() != Up::Linked) {
            t = upWord(u.state());
        } else {
            t = shortProgram(programOfNode(u.node));
            if (t.isEmpty()) t = shownAddress(u.node.address);
            if (gnutOf(u.node).pingMs >= 0) t = words::comma(t, words::ms(gnutOf(u.node).pingMs));
        }
        labels.put(squares.at(i), t, u.here ? text : faint);
    }
}

// a line of words under the picture (the picture stays: the ultrapeers are drawn); in full when the mouse rests on it
void GnutellaView::drawStatusLine(QPainter &p, const QRect &r, const QString &line, QList<MapHit> &hits) const
{
    const QFontMetrics fm(p.font());
    const int h = fm.height() + S(4);
    p.setPen(color(colors::GraphText));
    const QRect at(r.left() + S(6), r.bottom() - h, r.width() - S(12), h);
    draw::text(&p, at, Qt::AlignHCenter, fmt::elide(line, fm, at.width()));
    hits << MapHit{QString(), QRectF(at), line};
}

// ------------------------------------------------------------------------------------------ the messages
void GnutellaView::paintMessages(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const struct { QString label, what; } kinds[gm::kMessageKinds] = {
        {tr("Queries"), tr("Queries: searches. Those received are from others, those sent are yours.")},
        {tr("Query hits"), tr("Query hits: answers to searches. Those sent name files you share.")},
        {tr("Push"), tr("Push: a user who cannot reach the other side asks it to connect instead.")},
        {tr("Ping, pong"), tr("Ping and pong: is the other side there, and which ultrapeers does it know.")},
        {tr("Search table"), tr("Search table: tells the ultrapeers which searches your files may match.")},
        {tr("Other"), tr("Other: messages about the connection itself.")},
    };
    const int minute = qMax(1, 60000 / qMax(1, history().stepMs));
    QList<mapdraw::Bar> rows;
    for (int k = 0; k < gm::kMessageKinds; ++k) {
        const QList<qint64> in = history().of(gm::kCounterIn[k]), out = history().of(gm::kCounterOut[k]);
        mapdraw::Bar b;
        b.label = kinds[k].label;
        // a step the network was off (-1) adds nothing (mapdraw::sumOf)
        b.values = {mapdraw::sumOf(in, minute).sum, mapdraw::sumOf(out, minute).sum};
        b.colorKeys = {QString(kReceived.colorKey), QString(kSent.colorKey)};
        b.makeTip = [what = kinds[k].what, minute, in, out] {
            return QStringList{what,
                               tr("In the last minute: %1 received, %2 sent")
                                   .arg(fmt::number(mapdraw::sumOf(in, minute).sum), fmt::number(mapdraw::sumOf(out, minute).sum)),
                               tr("In the last hour: %1 received, %2 sent")
                                   .arg(fmt::number(mapdraw::sumOf(in, 60 * minute).sum), fmt::number(mapdraw::sumOf(out, 60 * minute).sum))}
                .join(QLatin1Char('\n'));
        };
        rows << b;
    }
    mapdraw::bars(&p, r, rows, true, &hits);
}

// ------------------------------------------------------------------------------------- the search table
// One square per part of the table, the brighter the more of its slots are used; under it, in words
void GnutellaView::paintTable(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const QFontMetrics fm(p.font());
    const gm::Figures &f = figuresOf(map());
    const QByteArray &cells = f.cells;
    const qint64 slots_ = f.tableSlots, used = f.tableSlotsUsed;
    int linkedCount = 0, current = 0;
    for (const MapNode &n : map().nodes) {
        if (!linked(n)) continue;
        ++linkedCount;
        if (tableOf(n) == gm::Table::Current) ++current;
    }
    //: Gnutella, the search table: %1 of %2 slots; %3: "187 files"
    const QStringList lines{tr("%1 of %2 slot(s) used (%3)", nullptr, int(qMin<qint64>(slots_, INT_MAX))).arg(fmt::number(used), fmt::number(slots_), filesText(f.files)),
                            linkedCount == 0 ? tr("No ultrapeer is connected yet.")
                                             //: Gnutella: how many of the connected ultrapeers have the search table as it is now
                                             : tr("Ultrapeers that have it: %1 of %2").arg(fmt::number(current), fmt::number(linkedCount))};
    // [kadfit-618] in a canvas too low for both lines (a low window) the first one, or none: nothing above the canvas;
    // the tip has them all. Where they fit nothing changes
    int written = int(lines.size());
    while (written > 0 && r.bottom() - (written * fm.height() + S(4)) + S(2) < r.top()) --written;
    const int textH = written * fm.height() + S(4);
    const QRect grid = r.adjusted(S(5), S(5), -S(5), -textH - S(2));
    if (!cells.isEmpty() && grid.width() > 0 && grid.height() > 0) {
        int columns = 16;
        double best = 0;
        for (int c = 16; c <= cells.size(); c *= 2) {
            const double size = qMin(double(grid.width()) / c, double(grid.height()) / (double(cells.size()) / c));
            if (size > best) {
                best = size;
                columns = c;
            }
        }
        const int lineCount = (int(cells.size()) + columns - 1) / columns;
        const double w = double(grid.width()) / columns, h = double(grid.height()) / lineCount;
        int fullest = 1;
        for (const char c : cells) fullest = qMax(fullest, int(quint8(c)));
        const int gap = qMin(w, h) >= S(3) ? uiLine() : 0;
        for (int i = 0; i < cells.size(); ++i) {
            const int n = quint8(cells.at(i));
            const int x = grid.left() + int(i % columns * w), y = grid.top() + int(i / columns * h);
            const int x2 = grid.left() + int((i % columns + 1) * w), y2 = grid.top() + int((i / columns + 1) * h);
            QColor c = n ? kUsed.color() : mapdraw::gridColor();
            c.setAlpha(n ? 110 + 145 * n / fullest : 110);
            p.fillRect(QRect(x, y, qMax(1, x2 - x - gap), qMax(1, y2 - y - gap)), c);
        }
    }
    p.setPen(color(colors::GraphText));
    int y = r.bottom() - textH + S(2);
    for (const QString &t : lines.first(written)) {
        draw::text(&p, QRect(r.left() + S(5), y, r.width() - S(10), fm.height()), Qt::AlignLeft, fmt::elide(t, fm, r.width() - S(10)));
        y += fm.height();
    }
    const qint64 perCell = cells.isEmpty() ? 0 : slots_ / cells.size();
    hits << MapHit{QString(), QRectF(r), QString(), [lines, perCell] {
                       QStringList tip = lines;
                       if (perCell > 0) tip << tr("One square is %1 slot(s); the brighter, the more of them are used.", nullptr, int(qMin<qint64>(perCell, INT_MAX))).arg(fmt::number(perCell));
                       tip << tr("Every word of a shared file's name fills a slot. An ultrapeer passes a search on to you only when all its words are in the table.");
                       return tip.join(QLatin1Char('\n'));
                   }};
}
} // namespace

NetworkView *createGnutellaView(NetworkTab *tab)
{
    return new GnutellaView(tab);
}

} // namespace mx::ui
