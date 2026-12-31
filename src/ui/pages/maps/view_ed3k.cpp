// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Ed3k" of the Networks page (docs/designs/network-maps/ed3k.md): the open connections by what they are
// for, the routing table, how far the user's files are published, and the list of the connections.
// [maps-3] On the common base (network_view.h): panes, splitters, sentences, the clock, Copy ID and the colours come from
// there; what is left here is what only ed3k has.
#include "ui/pages/maps/network_view.h"

#include <QtCore/QHash>
#include <QtGui/QPainter>
#include <QtWidgets/QMenu>

#include <algorithm>
#include <cmath>
#include <limits>

#include "mx/maps/ed3k_map.h"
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
namespace colors = keys::colors;
namespace m = ed3kmap;
using mapdraw::Look;
using mapdraw::Shape;

constexpr int kBucket = 10;          // contacts of one distance the table keeps (Protocol.md 10.2)
// the room a new dot looks for among the others is measured as if the picture were 660 x 340 px (its units are -1 to 1
// from the middle): two small dots 16 px apart, a large one (relay, index node) 40 px from any other
constexpr double kHalfWide = 330, kHalfHigh = 170, kRoomSmall = 16, kRoomLarge = 40;

// [maps-2] the parts of ed3k (mx/maps/ed3k_map.h); a node without one reads as "not told" (partOf)
const m::Node &ed3kOf(const MapNode &n) { return partOf<m::Node>(n.detail); }
m::Kind kindOf(const MapNode &n) { return ed3kOf(n).kind; }
m::TableState tableOf(const MapNode &n) { return ed3kOf(n).table; }
// [maps-3] what the plugin wrote, and check due from checkDueAt on (mx/maps/ed3k_map.h): now is NetworkView::now(),
// frozen at Pause; the tick draws the table again when the time comes (drawWithClock)
m::TableState tableOf(const MapNode &n, qint64 now)
{
    const m::Node &d = ed3kOf(n);
    return d.table == m::TableState::Checked && d.checkDueAt > 0 && now >= d.checkDueAt ? m::TableState::CheckDue : d.table;
}
// [maps-3] the requests of others answered in the last minute: the last steps of the counter's history that make a
// minute; a step the program missed (-1) adds nothing (mapdraw::sumOf)
qint64 answersLastMinute(const MapHistory &h)
{
    return mapdraw::sumOf(h.of(m::Counter::Answers), qMax(1, 60000 / qMax(1, h.stepMs))).sum;
}
bool isOpen(const MapNode &n) { return ed3kOf(n).open; }
bool isOpen(const NetRow &r) { return r.hasNode && isOpen(r.node); }
bool isMain(m::Kind kind) { return kind == m::Kind::Relay || kind == m::Kind::IndexNode; }

// ------------------------------------------------------------------------------------- states and words
// a connection by what it is for; a user the relay only introduced is an outline
Look lookOf(m::Kind kind, bool introduced = false)
{
    switch (kind) {
    case m::Kind::Router: return {colors::MapKnown, Shape::Square};
    case m::Kind::Relay: return {colors::MapRelayed, Shape::Square};
    case m::Kind::IndexNode: return {colors::MapTarget, Shape::Square};
    case m::Kind::User: return {colors::MapGood, introduced ? Shape::Ring : Shape::Full};
    case m::Kind::Leaf: return {colors::MapThey, Shape::SquareRing};
    case m::Kind::None:
    case m::Kind::Other: break;
    }
    return {colors::MapIdle, Shape::Full};
}
bool introduced(const MapNode &n) { return kindOf(n) == m::Kind::User && !ed3kOf(n).introducedBy.isEmpty(); }
Look lookOf(const MapNode &n) { return lookOf(kindOf(n), introduced(n)); }
Look lineOf(m::Kind kind) { return {lookOf(kind).colorKey, Shape::Line}; }

// a contact of the routing table
Look slotOf(m::TableState state)
{
    switch (state) {
    case m::TableState::Checked: return {colors::MapGood, Shape::Square};
    case m::TableState::CheckDue: return {colors::MapWaiting, Shape::SquareRing};
    case m::TableState::NotInTable:
    case m::TableState::CheckFailed: break;
    }
    return {colors::MapBad, Shape::Full};
}

// a part of a bar of the user's files
enum class Part { Done, Waiting, Failed, NoRoom };
Look lookOf(Part p)
{
    switch (p) {
    case Part::Done: return {colors::MapGood, Shape::Square};
    case Part::Waiting: return {colors::MapWaiting, Shape::Square};
    case Part::Failed: return {colors::MapBad, Shape::Square};
    case Part::NoRoom: break;
    }
    return {colors::MapBusy, Shape::Square};
}

QString kindText(m::Kind kind)
{
    switch (kind) {
    case m::Kind::Relay: return MapWords::tr("Relay");
    case m::Kind::IndexNode: return MapWords::tr("Index node");
    case m::Kind::User: return MapWords::tr("User");
    case m::Kind::Leaf: return MapWords::tr("Relayed user");
    case m::Kind::Router: return MapWords::tr("Node");
    case m::Kind::None:
    case m::Kind::Other: break;
    }
    return MapWords::tr("Visitor");
}
// the same words in the legend of the table and in the tool tip of a contact
QString slotText(m::TableState state)
{
    switch (state) {
    case m::TableState::Checked:
        //: Networks page, ed3k, a contact of the routing table: it answered its last check
        return MapWords::tr("checked");
    case m::TableState::CheckDue:
        //: Networks page, ed3k, a contact of the routing table: it is time to check it again
        return MapWords::tr("check due");
    default:
        break;
    }
    //: Networks page, ed3k, a contact of the routing table: its last check failed
    return MapWords::tr("check failed");
}
QString pingText(int ms) { return ms < 0 ? QString() : words::ms(ms); }

// ------------------------------------------------------------------------------------------------ the view
class Ed3kView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    using NetworkView::NetworkView;

    QList<RowColumn> columns() const override;
    bool nodeHasRow(const MapNode &n) const override { return isOpen(n); }
    QWidget *createPanes(QWidget *parent) override;
    void showMap(const NetworkMap &map, const MapHistory &) override;
    QString headerWords(const NetworkMap &map) const override;
    void extendMenu(QMenu *menu, const QList<NetRow> &rows) override
    {
        addCopyId(menu, rows, [](const NetRow &r) { return r.id; });
    }

private:
    // Nodes above, relays at the left, index nodes at the right, users below. Where a node goes comes from its id; it
    // stays there while it is connected and is what it is. In units of the picture: -1 to 1 from its middle
    struct Spot { m::Kind kind = m::Kind::None; QPointF at; };
    // one bar of the user's files (paintFiles)
    struct FilesRow { QString label, why; QList<QPair<Part, int>> parts; };

    const m::Figures &figures() const { return figuresOf(map()); }
    static const m::Figures &figuresOf(const NetworkMap &map) { return partOf<m::Figures>(map.detail); }
    int tableSize() const;
    QString openFor(const MapNode &n) const { return ed3kOf(n).openSince > 0 ? durationText(ed3kOf(n).openSince) : QString(); }
    QString introducedBy(const MapNode &n) const;
    QString whatFor(const NetRow &r) const { return isOpen(r) ? whatFor(r.node) : tr("added by you, not connected"); }
    QString whatFor(const MapNode &n) const;
    QString tipOf(const MapNode &n) const;
    QString tipOfYou() const;
    void placeNodes();
    static QPointF candidate(const MapNode &n, int salt);
    void showLinksLegend();
    QString partWords(Part p, int n) const;
    QList<FilesRow> filesRows() const;

    void paintLinks(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void paintTable(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void paintFiles(QPainter &p, const QRect &r, QList<MapHit> &hits) const;

    MapCanvas *m_links = nullptr, *m_table = nullptr, *m_files = nullptr;
    MapPane *m_linksPane = nullptr;
    QList<int> m_open;                         // the nodes with a connection, by their place in map()
    QHash<QString, int> m_relayNo;
    QHash<QString, Spot> m_spots;
};

// ------------------------------------------------------------------------------------------ the list

QList<RowColumn> Ed3kView::columns() const
{
    ColumnList l([](const NetRow &r) { return isOpen(r) ? lookOf(r.node).color() : QColor(); });
    l.add(tr("ID"), 92, &ServerModel::rowName);   // a node's ID is its name on ed3k (row_names.cpp, the rule the tree uses)
    // the program a node names in its hello: a text of the other side
    l.add(tr("Program"), 110, [](const NetRow &r) { return withoutAddressesInProgram(r.node.name, {r.node.address}); });
    l.add(tr("Address"), 142, &ServerModel::rowAddress);
    l.add(tr("Role"), 82, [](const NetRow &r) { return isOpen(r) ? kindText(kindOf(r.node)) : tr("Added node"); });
    l.add(tr("What For"), 260, [this](const NetRow &r) { return whatFor(r); }).fill();
    const auto rttOf = [](const NetRow &r) { return r.hasNode ? ed3kOf(r.node).rttMs : -1; };
    l.add(tr("Ping"), 58, [rttOf](const NetRow &r) { return pingText(rttOf(r)); })
        .right()
        .sortBy([rttOf](const NetRow &r) { return QVariant(rttOf(r) < 0 ? std::numeric_limits<int>::max() : rttOf(r)); });
    l.add(tr("Open For"), 78, [this](const NetRow &r) { return isOpen(r) ? openFor(r.node) : QString(); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(isOpen(r) ? -ed3kOf(r.node).openSince : std::numeric_limits<qint64>::min()); });
    return l.list();
}

// ----------------------------------------------------------------------------------------- the panes

QWidget *Ed3kView::createPanes(QWidget *parent)
{
    QSplitter *across = addSplitter(Qt::Horizontal, parent, QStringLiteral("panes"), {600, 400});
    m_links = addCanvas(QStringLiteral("links"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { paintLinks(p, r, h); });
    m_linksPane = addPane(across, m_links, tr("Open connections by what they are for"));
    QSplitter *right = addSplitter(Qt::Vertical, across, QStringLiteral("panesRight"), {150, 150});
    m_table = addCanvas(QStringLiteral("table"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { paintTable(p, r, h); });
    addPane(right, m_table, tr("Routing table, by bits shared"))
        ->setLegend({legendEntry(slotOf(m::TableState::Checked), slotText(m::TableState::Checked)),
                     legendEntry(slotOf(m::TableState::CheckDue), slotText(m::TableState::CheckDue)),
                     legendEntry(slotOf(m::TableState::CheckFailed), slotText(m::TableState::CheckFailed))});
    drawWithClock(m_table);                    // check due follows from the clock
    m_files = addCanvas(QStringLiteral("files"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { paintFiles(p, r, h); }, NoRows);
    addPane(right, m_files, tr("Your files on the network"))
        ->setLegend({legendEntry(lookOf(Part::Done), tr("done")), legendEntry(lookOf(Part::Waiting), words::waiting()),
                     legendEntry(lookOf(Part::Failed), tr("failed")), legendEntry(lookOf(Part::NoRoom), tr("no room"))});
    showMap({}, {});
    return across;
}

void Ed3kView::showMap(const NetworkMap &map, const MapHistory &)
{
    m_open.clear();
    m_relayNo.clear();
    for (int i = 0; i < map.nodes.size(); ++i)
        if (nodeHasRow(map.nodes.at(i))) m_open << i;
    // "relay 1" is the one that has held a place longest (the map has them in this order)
    for (const int i : std::as_const(m_open))
        if (kindOf(map.nodes.at(i)) == m::Kind::Relay) m_relayNo.insert(map.nodes.at(i).id, int(m_relayNo.size()) + 1);
    placeNodes();
    const QString caption = tr("Open connections by what they are for");
    m_linksPane->setCaption(map.nodesLeftOut == 0 ? caption : words::paren(caption, words::shownOf(map.nodes.size(), map.nodes.size() + map.nodesLeftOut)));
    showLinksLegend();
    // from the data alone: the frame's sentence ("ed3k is switched off.") covers these while it has one
    const bool running = map.detail.get<m::Figures>();
    const m::Figures &f = figuresOf(map);
    setHint(m_links, running ? QString() : tr("Not connected"));
    setHint(m_table, !running ? tr("Not connected") : tableSize() ? QString() : words::noNodeYet());
    setHint(m_files, !running ? tr("Not connected")
                     : f.filesRead + f.filesWaiting > 0 || f.serves ? QString()
                                                                    : tr("You share no files on ed3k."));
}

QString Ed3kView::headerWords(const NetworkMap &map) const
{
    const m::Figures &f = figuresOf(map);
    if (f.reach == m::Reach::Unknown) return {};
    if (f.reach == m::Reach::Open) return tr("others can reach you");
    int relays = 0;
    for (const MapNode &n : map.nodes) relays += kindOf(n) == m::Kind::Relay;
    if (relays) return tr("reached through %n relay(s)", nullptr, relays);
    return f.reachable ? tr("no relay yet") : tr("others cannot reach you");
}

int Ed3kView::tableSize() const
{
    return int(std::count_if(map().nodes.cbegin(), map().nodes.cend(), [](const MapNode &n) { return tableOf(n) != m::TableState::NotInTable; }));
}

// ------------------------------------------------------------------------------------------ words

QString Ed3kView::introducedBy(const MapNode &n) const
{
    const QString &via = ed3kOf(n).introducedBy;
    if (via.isEmpty()) return {};
    const int no = m_relayNo.value(via);
    return no ? tr("introduced by relay %1").arg(no) : tr("introduced by a relay of its own");
}

QString Ed3kView::whatFor(const MapNode &n) const
{
    const m::Node &d = ed3kOf(n);
    const auto file = [](const QString &name) { return name.isEmpty() ? tr("a file") : name; };
    QStringList l;
    if (d.relay) l << tr("holds a place for you");
    if (d.indexNode) l << tr("for searches and your records");
    //: ed3k, the list of connections. %1: file names
    for (const QString &f : d.downloads) l << tr("you download %1").arg(file(f));
    for (const QString &f : d.waitsFor) l << tr("you wait for %1").arg(file(f));
    if (!d.upload.isEmpty()) l << tr("downloads %1 from you").arg(file(d.upload));
    if (!d.uploadWaits.isEmpty()) l << tr("waits for %1").arg(file(d.uploadWaits));
    if (d.leaf) l << tr("you hold a place for it");
    // [maps-618] who opened the link in the words of every tab ("they called", "you called")
    if (l.isEmpty()) l << (d.router ? tr("for lookups") : d.inbound ? words::theyCalled() : tr("asked for nodes"));
    if (const QString by = introducedBy(n); !by.isEmpty()) l << by;
    return words::listOf(l);
}

// made when the mouse rests on a node (MapHit::makeTip), from a copy of it
QString Ed3kView::tipOf(const MapNode &n) const
{
    QStringList l;
    // the first line of the tool tip of a node: what it is ("Relay") and the program it runs
    const m::Node &d = ed3kOf(n);
    const QString program = withoutAddressesInProgram(n.name, {n.address});
    l << (program.isEmpty() ? kindText(d.kind) : words::colon(kindText(d.kind), program));
    l << tr("ID: %1").arg(shownAddress(n.id));
    if (!n.address.isEmpty()) l << tr("Address: %1").arg(shownAddress(n.address));
    if (isOpen(n)) {
        l << whatFor(n);
        //: Networks page, a map: how long a connection has been open. %1: "4 min 12 s"
        l << words::comma(tr("Open for %1").arg(openFor(n)), d.inbound ? words::theyCalled() : words::youCalled());   // [maps-618] one voice
        if (d.rttMs >= 0) l << tr("Answers in %1").arg(pingText(d.rttMs));
    }
    if (d.table != m::TableState::NotInTable) {
        QString table = words::comma(tr("Routing table: %n bit(s) shared", nullptr, mapdraw::sharedBits(n.place)), slotText(tableOf(n, now())));
        //: Networks page, ed3k, the tool tip of a contact of the routing table. %1: "12 min ago"
        if (d.lastCheck > 0) table = words::comma(table, tr("last check %1").arg(ageText(d.lastCheck)));
        l << table;
    }
    return l.join(QLatin1Char('\n'));
}

QString Ed3kView::tipOfYou() const
{
    QStringList l{words::you()};
    const m::Figures &f = figures();
    l << tr("ID: %1").arg(shownAddress(f.ownId));
    if (!f.ownAddress.isEmpty()) l << tr("Address: %1").arg(shownAddress(f.ownAddress));
    switch (f.reach) {
    case m::Reach::Open: l << tr("Others can reach you."); break;
    case m::Reach::Closed: l << tr("Your router lets nobody in. Others reach you through the relays."); break;
    case m::Reach::NotConfirmed: l << tr("Nobody has come in from outside yet. Until then others reach you through the relays."); break;
    case m::Reach::Unknown: l << tr("Whether others can reach you is not known yet."); break;
    }
    return l.join(QLatin1Char('\n'));
}

// ------------------------------------------------------------------------------------ connections

void Ed3kView::placeNodes()
{
    QHash<QString, Spot> spots;
    QList<int> fresh;
    for (const int i : std::as_const(m_open)) {
        const MapNode &n = map().nodes.at(i);
        const auto old = m_spots.constFind(n.id);
        if (old != m_spots.cend() && old->kind == kindOf(n)) spots.insert(n.id, *old);
        else fresh << i;
    }
    const bool roomy = m_open.size() <= 150;                 // among more, dots meet anyway
    for (const int i : std::as_const(fresh)) {
        const MapNode &n = map().nodes.at(i);
        Spot best{kindOf(n), {}};
        double bestFree = -1;
        for (int salt = 0; salt < (roomy ? 16 : 1); ++salt) {
            const QPointF at = candidate(n, salt);
            double free = 1e9;
            if (roomy)
                for (const Spot &s : std::as_const(spots)) {
                    const bool big = isMain(s.kind) || isMain(kindOf(n));
                    const double dx = (s.at.x() - at.x()) * kHalfWide, dy = (s.at.y() - at.y()) * kHalfHigh;
                    free = qMin(free, std::hypot(dx, dy) / (big ? kRoomLarge : kRoomSmall));
                }
            if (free <= bestFree) continue;
            bestFree = free;
            best.at = at;
            if (free >= 1) break;
        }
        spots.insert(n.id, best);
    }
    m_spots = spots;
}

QPointF Ed3kView::candidate(const MapNode &n, int salt)
{
    // degrees from the right, against the clock; the distance from the middle
    double from = 25, to = 155, near = 0.55, far = 0.98;
    switch (kindOf(n)) {
    case m::Kind::Router: break;
    case m::Kind::Relay: from = 172, to = 212, near = 0.62, far = 0.86; break;
    case m::Kind::IndexNode: from = -20, to = 14, near = 0.62, far = 0.86; break;
    default: from = 224, to = 332, near = 0.5, far = 0.96; break;
    }
    const QString seed = n.id + QLatin1Char('#') + QString::number(salt);
    const double a = (from + (to - from) * mapdraw::angleOf({}, seed) / (2 * M_PI)) * M_PI / 180;
    const double d = near + (far - near) * mapdraw::angleOf({}, seed + QLatin1Char('r')) / (2 * M_PI);
    return {std::cos(a) * d, -std::sin(a) * d};
}

void Ed3kView::showLinksLegend()
{
    bool leaf = false, other = false, byRelay = false;
    for (const int i : std::as_const(m_open)) {
        const MapNode &n = map().nodes.at(i);
        leaf = leaf || kindOf(n) == m::Kind::Leaf;
        other = other || kindOf(n) == m::Kind::Other;
        byRelay = byRelay || introduced(n);
    }
    QList<LegendEntry> l{legendEntry(lookOf(m::Kind::Router), tr("node")), legendEntry(lookOf(m::Kind::Relay), tr("relay for you")),
                         legendEntry(lookOf(m::Kind::IndexNode), tr("index node")), legendEntry(lookOf(m::Kind::User), tr("file transfer"))};
    // the dotted line: the relay only brought both sides together, the file does not go through it
    if (byRelay) l << legendEntry(lookOf(m::Kind::User, true), tr("introduced by a relay"));
    if (leaf) l << legendEntry(lookOf(m::Kind::Leaf), tr("you are its relay"));
    if (other) l << legendEntry(lookOf(m::Kind::Other), tr("visitor"));
    m_linksPane->setLegend(l);
}

void Ed3kView::paintLinks(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const QPointF mid = QRectF(r).center();
    const double rx = r.width() / 2.0 - S(14), ry = r.height() / 2.0 - S(14);
    if (rx < S(30) || ry < S(24)) return;
    const auto at = [&](const QString &id) {
        const QPointF u = m_spots.value(id).at;
        return QPointF(mid.x() + u.x() * rx, mid.y() + u.y() * ry);
    };
    const bool many = m_open.size() > 300;
    QList<QLineF> lines;   // [maps-618] B7 the lines of the nodes that get a label: you, the relays, the index nodes
    for (const int i : std::as_const(m_open)) {
        const MapNode &n = map().nodes.at(i);
        const m::Kind kind = kindOf(n);
        const QString &via = ed3kOf(n).introducedBy;
        const bool byRelay = kind == m::Kind::User && m_relayNo.contains(via);
        mapdraw::line(&p, hits, byRelay ? at(via) : mid, at(n.id), lineOf(kind), byRelay ? Qt::DotLine : Qt::SolidLine, 0.6,
                 isMain(kind) ? S(2) : uiLine());
        if (!many || isMain(kind)) lines << QLineF(byRelay ? at(via) : mid, at(n.id));
    }
    const m::Reach reach = figures().reach;
    const bool shut = reach == m::Reach::Closed || reach == m::Reach::NotConfirmed;
    const QRectF ring(mid.x() - S(40), mid.y() - S(24), S(80), S(48));
    const QColor shutColor = color(reach == m::Reach::Closed ? colors::MapBad : colors::MapWaiting);
    if (shut) {
        p.save();
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(shutColor, uiLine(), Qt::DashLine));
        p.drawEllipse(ring);
        p.restore();
    }
    mapdraw::Labels labels(&p, r.adjusted(S(2), S(2), -S(2), -S(2)));
    for (const QLineF &l : std::as_const(lines)) labels.line(l);
    QList<QPair<QRectF, const MapNode *>> named;
    for (const int i : std::as_const(m_open)) {
        const MapNode &n = map().nodes.at(i);
        const bool main = isMain(kindOf(n));
        const QRectF a = mapdraw::node(&p, hits, n.id, at(n.id), main ? S(14) : many ? S(4) : S(8), lookOf(n), [this, n] { return tipOf(n); });
        labels.block(a);
        if (main) named << qMakePair(a, &n);
    }
    const QRectF you = mapdraw::mark(&p, hits, mid, S(13), Look{colors::MapYou, Shape::Full});
    hits << MapHit{QString(), you, QString(), [this] { return tipOfYou(); }};
    const QColor text = color(colors::GraphText);
    labels.block(you);
    labels.put(you, figures().serves ? words::you() : tr("You (leaf)"), text);
    if (shut) labels.put(ring, reach == m::Reach::Closed ? tr("your router lets nobody in") : tr("nobody has come in from outside yet"), shutColor);
    for (const auto &x : std::as_const(named))
        labels.put(x.first, kindOf(*x.second) == m::Kind::Relay ? tr("relay %1").arg(m_relayNo.value(x.second->id)) : tr("index node"), text);
}

// ---------------------------------------------------------------------------------- routing table

void Ed3kView::paintTable(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    QMap<int, QList<const MapNode *>> buckets;
    for (const MapNode &n : map().nodes)
        if (tableOf(n) != m::TableState::NotInTable) buckets[mapdraw::sharedBits(n.place)] << &n;
    const QFontMetrics fm(p.font());
    const int columns = qMax(14, buckets.isEmpty() ? 0 : buckets.lastKey() + 1);
    const int left = r.left() + S(8) + fm.horizontalAdvance(QString::number(kBucket));
    int bottom = r.bottom() - S(3) - fm.height();
    // [maps-618] F-13 the titles of the axes: across, the bits shared, is in the caption of the pane ("Routing table, by
    // bits shared"); up, the nodes of one distance, gets a line at the top where the picture has room for it (8 lines)
    const bool titled = r.height() >= 8 * fm.height();
    const int top = r.top() + (titled ? fm.height() + S(2) : 0);
    const double w = double(r.right() - S(6) - left) / columns;
    double h = double(bottom - top - S(6)) / kBucket;
    // [kadfit-618] r2: a canvas too low for ten rows of 2 px (150 % on a laptop) shows nothing no more: the line of numbers
    // under the columns goes first, then rows of a line and a pixel from the bottom under a "..." (as the Kad table)
    int rows = kBucket;
    const bool numbers = h >= 2;
    if (!numbers) {
        bottom = r.bottom() - S(1);
        h = double(bottom - top - S(6)) / kBucket;
    }
    if (h < 2) {
        h = uiLine() + 1;
        rows = int((bottom - top - S(6)) / h);
    }
    if (w < 2 || rows < 1 || r.height() < fm.height()) return;
    if (titled) {
        p.setPen(color(colors::GraphText));
        //: Networks page, ed3k, the routing table: the title of the axis up (how many nodes of one distance)
        draw::text(&p, QRect(r.left() + S(4), r.top() + S(1), r.width() - S(8), fm.height()), Qt::AlignLeft, tr("nodes"));
    }
    const double gapX = w >= S(6) ? S(2) : 0, gapUp = h >= S(5) ? S(2) : uiLine();
    const double gapY = numbers ? gapUp : qMin(gapUp, qMax(1.0, h - uiLine()));   // [kadfit-618] a cell of a line at the least
    const QColor text = color(colors::GraphText), grid = mapdraw::gridColor();
    p.setPen(text);
    const auto number = [&](int n, const QRect &at, int align) { draw::text(&p, at, align, QString::number(n)); };
    const QRect upper(r.left(), qBound(r.top(), int(bottom - rows * h), r.bottom() + 1 - fm.height()), left - r.left() - S(4), int(qMax<double>(h, fm.height())));
    const QRect lower(r.left(), int(bottom - qMax<double>(h, fm.height())), left - r.left() - S(4), int(qMax<double>(h, fm.height())));
    if (rows < kBucket) draw::text(&p, upper, Qt::AlignRight, QStringLiteral("..."));
    else number(kBucket, QRect(r.left(), int(bottom - kBucket * h), left - r.left() - S(4), int(qMax<double>(h, fm.height()))), Qt::AlignRight);
    if (rows == kBucket || !lower.intersects(upper)) number(1, lower, Qt::AlignRight);
    const int every = qMax(1, int(std::ceil((fm.horizontalAdvance(QStringLiteral("00")) + S(3)) / w)));
    for (int c = 0; c < columns; ++c) {
        if (c % every == 0 && numbers) {
            p.setPen(text);
            number(c, QRect(int(left + c * w - w), bottom + S(1), int(3 * w), fm.height()), Qt::AlignHCenter);
        }
        QList<const MapNode *> l = buckets.value(c);
        std::sort(l.begin(), l.end(), [at = now()](const MapNode *a, const MapNode *b) { return tableOf(*a, at) != tableOf(*b, at) ? tableOf(*a, at) < tableOf(*b, at) : a->id < b->id; });
        // [maps-3] the picture has room for kBucket a distance; the plugin keeps no more, and if it did, the cell at the
        // top says how many more there are
        const int beyond = int(l.size()) - rows;
        for (int k = 0; k < rows; ++k) {
            const QRectF cell(left + c * w + gapX / 2, bottom - (k + 1) * h + gapY / 2, w - gapX, h - gapY);
            if (k >= l.size()) {
                p.setBrush(Qt::NoBrush);
                p.setPen(QPen(grid, uiLine()));
                p.drawRect(cell.toRect());
                continue;
            }
            const MapNode &n = *l.at(k);
            const int more = k == rows - 1 ? qMax(0, beyond) : 0;
            // only open connections have a row
            mapdraw::cell(&p, hits, cell, slotOf(tableOf(n, now())), nodeHasRow(n) ? n.id : QString(), [this, n = n, more] {
                //: Networks page, ed3k, the routing table: contacts of one distance the picture has no room for
                return more > 0 ? QStringList{tipOf(n), tr("%n more at this distance, not shown", nullptr, more)}.join(QLatin1Char('\n')) : tipOf(n);
            });
        }
    }
}

// ------------------------------------------------------------------------------------------ files

QString Ed3kView::partWords(Part part, int n) const
{
    // [maps-3] the plural by the count, the number in the form of the page (fmt::number)
    const QString number = fmt::number(n);
    //: Networks page, ed3k, the bars of the user's files: how many places or words. %1: a number
    switch (part) {
    case Part::Done: return tr("%1 done", nullptr, n).arg(number);
    case Part::Waiting: return tr("%1 waiting", nullptr, n).arg(number);
    case Part::Failed: return tr("%1 failed", nullptr, n).arg(number);
    case Part::NoRoom: break;
    }
    return tr("%1 no room", nullptr, n).arg(number);
}

QList<Ed3kView::FilesRow> Ed3kView::filesRows() const
{
    const m::Figures &f = figures();
    if (f.filesRead + f.filesWaiting <= 0) return {};
    const QString few = f.canStore ? QString() : tr("too few nodes are known yet");
    // [maps-618] files read for their hash; the source records of this computer published; the words of the names published
    return {FilesRow{tr("Files hashed"), {}, {{Part::Done, f.filesRead}, {Part::Waiting, f.filesWaiting}}},
            FilesRow{tr("Sources published"), f.reachable ? few : tr("others cannot reach you"),
                     {{Part::Done, f.placesDone}, {Part::Waiting, f.placesWaiting}, {Part::Failed, f.placesFailed}}},
            FilesRow{tr("Name words published"), few,
                     {{Part::Done, f.wordsDone}, {Part::Waiting, f.wordsWaiting}, {Part::Failed, f.wordsFailed}, {Part::NoRoom, f.wordsFull}}}};
}

void Ed3kView::paintFiles(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const QList<FilesRow> rows = filesRows();
    QList<QPair<QString, QString>> work;
    const m::Figures &f = figures();
    if (f.serves)
        work = {{tr("Records kept for others"), fmt::number(f.records)},
                {tr("Users relayed"), tr("%1 of %2").arg(fmt::number(f.relayed), fmt::number(f.relaySlots))},
                //: Networks page, ed3k: requests of other nodes this one answered, routing ones too
                {tr("Requests answered in the last minute"), fmt::number(answersLastMinute(history()))}};
    const QFontMetrics fm(p.font());
    const int text = fm.height(), barLeast = S(6);
    int y = r.top() + S(4);
    const int room = r.height() - S(8) - int(work.size()) * text;
    const int pitch = rows.isEmpty() ? 0 : qMin(S(40), room / int(rows.size()));
    const bool words = pitch >= barLeast + text + S(4);      // the numbers under the bar; the tool tip has them always
    int labelW = 0;
    for (const FilesRow &row : rows) labelW = qMax(labelW, fm.horizontalAdvance(row.label));
    labelW = qMin(labelW, r.width() * 2 / 5);
    const int left = r.left() + S(6) + labelW + S(6), width = r.right() - S(6) - left;
    for (const FilesRow &row : rows) {
        if (pitch < barLeast + S(2) || width < S(20)) break;
        int sum = 0;
        QStringList said;
        for (const auto &x : row.parts) {
            sum += x.second;
            if (x.second > 0) said << partWords(x.first, x.second);
        }
        const QString line = row.why.isEmpty() || said.isEmpty() ? words::listOf(said) : words::colon(words::listOf(said), row.why);
        const int barH = words ? qMin(S(13), pitch - text - S(4)) : qMin(S(13), pitch - S(2));
        const int lineH = qMax(barH, text);
        p.setPen(color(colors::GraphText));
        draw::text(&p, QRect(r.left() + S(6), y + (barH - lineH) / 2, labelW, lineH), Qt::AlignRight, fmt::elide(row.label, fm, labelW));
        int x = left;
        qint64 upTo = 0;
        for (const auto &part : row.parts) {
            if (part.second <= 0) continue;
            upTo += part.second;
            const int end = left + int(upTo * width / qMax(1, sum));
            // one word that failed among thousands is still seen
            mapdraw::cell(&p, hits, QRectF(qMin(x, left + width - S(2)), y, qMax(S(2), end - x), barH), lookOf(part.first));
            x = qMax(end, x);
        }
        if (words) {
            p.setPen(color(colors::MapIdle));
            draw::text(&p, QRect(left, y + barH + S(1), width, text), Qt::AlignLeft, fmt::elide(line, fm, width));
        }
        hits << MapHit{QString(), QRectF(r.left(), y, r.width(), pitch), QStringList{row.label, line}.join(QLatin1Char('\n'))};
        y += pitch;
    }
    p.setPen(color(colors::GraphText));
    for (const auto &w : std::as_const(work)) {
        if (y + text > r.bottom()) break;
        draw::text(&p, QRect(r.left() + S(6), y, r.width() - S(12), text), Qt::AlignLeft, w.first);
        draw::text(&p, QRect(r.left() + S(6), y, r.width() - S(12), text), Qt::AlignRight, w.second);
        y += text;
    }
}

} // namespace

NetworkView *createEd3kView(NetworkTab *tab) { return new Ed3kView(tab); }

} // namespace mx::ui
