// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "BitTorrent" of the Networks page (docs/designs/network-maps/bittorrent.md): the nodes of the DHT by
// their ID, the buckets of the routing table, the lookups that run now and the messages of the last hour. The list has the
// bootstrap routers, what the user added (nodes, and trackers, which are not drawn) and the nodes of the table.
// [maps-3] On the common base (network_view.h): panes, splitters, sentences, the lookup list, Copy ID, the clock and the
// colours come from there; what is left here is what only BitTorrent has: the tables of the DHT (one per address this
// computer listens on, chosen with the buttons over the ring), the ring, the buckets and the messages.
#include "ui/pages/maps/network_view.h"

#include <QtCore/QHash>
#include <QtCore/QSet>
#include <QtCore/QtEndian>
#include <QtGui/QPainter>
#include <QtWidgets/QMenu>

#include <algorithm>
#include <climits>
#include <cmath>

#include "mx/maps/bittorrent_map.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/draw.h"
#include "ui/kit/fit_need.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/widgets.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/maps/run_list_model.h"
#include "ui/pages/networks/network_tab.h"

namespace mx::ui {

namespace {
namespace colors = keys::colors;
using mapdraw::Look;
using mapdraw::Shape;

// ------------------------------------------------------------------------------------ the parts of the map
// [maps-618] The typed parts of mx/maps/bittorrent_map.h. A node or run without its part reads as "not told"
using btmap::RunKind;
using btmap::Table;
const btmap::Node &btOf(const MapNode &n) { return partOf<btmap::Node>(n.detail); }
const btmap::Run &runOf(const MapRun &r) { return partOf<btmap::Run>(r.detail); }
const btmap::Figures *figuresOf(const NetworkMap &m) { return m.detail.get<btmap::Figures>(); }   // null: no DHT runs
QString tableOf(const MapNode &n) { return btOf(n).table; }
QByteArray nodeIdOf(const MapNode &n) { return btOf(n).nodeId; }
qint64 seenSinceOf(const MapNode &n) { return btOf(n).seenSince; }   // when the map saw it first
int nodesOf(const Table &t)
{
    int n = 0;
    for (const int x : t.inUse) n += x;
    return n;
}

constexpr qint64 kOldMs = 15 * 60 * 1000;      // a node the map has seen this long is an old one

// ------------------------------------------------------------------------------------- states and words
enum class Age { Old, New };
Look lookOf(Age a)
{
    return a == Age::Old ? Look{colors::MapGood, Shape::Full} : Look{colors::MapKnown, Shape::Ring};
}
QString ageWord(Age a)
{
    //: Networks page, BitTorrent, the legend of the ring: a node the map has seen for at least 15 minutes
    return a == Age::Old ? MapWords::tr("seen for 15 min")
                         //: Networks page, BitTorrent, the legend of the ring: a node the map has seen for a shorter time
                         : MapWords::tr("newer");
}
// the place of what a lookup looks for
Look targetLook() { return {colors::MapTarget, Shape::SquareRing}; }
Look youLook() { return {colors::MapYou, Shape::Full}; }

// the bars of a bucket
enum class Bucket { InUse, Spare };
Look lookOf(Bucket b) { return b == Bucket::InUse ? Look{colors::MapGood, Shape::Square} : Look{colors::MapKnown, Shape::Square}; }
QString bucketWord(Bucket b)
{
    //: Networks page, BitTorrent, the legend of the buckets: places of the routing table that have a node
    return b == Bucket::InUse ? MapWords::tr("in use")
                              //: Networks page, BitTorrent, the legend of the buckets: nodes kept in case one in use goes
                              : MapWords::tr("spare");
}

// the messages of the DHT, in the order of the legend
struct MessageKind {
    btmap::Counter in, out;          // no "find node" is sent (None): libtorrent asks with "find peers"
    QLatin1StringView colorKey;
};
const QList<MessageKind> &messageKinds()
{
    using C = btmap::Counter;
    static const QList<MessageKind> l{
        {C::FindPeersIn, C::FindPeersOut, colors::MapFound},
        {C::FindNodeIn, C::None, colors::MapKnown},
        {C::AnnounceIn, C::AnnounceOut, colors::MapGood},
        {C::PingIn, C::PingOut, colors::MapIdle},
    };
    return l;
}
QStringList messageWords()
{
    return {MapWords::tr("find peers"), MapWords::tr("find node"), MapWords::tr("announce"), MapWords::tr("ping")};
}

QString kindWord(RunKind kind)
{
    switch (kind) {
    //: Networks page, BitTorrent, the list of DHT lookups: looks for the computers that have a torrent
    case RunKind::FindPeers: return MapWords::tr("Find peers");
    //: Networks page, BitTorrent, the list of DHT lookups: looks for nodes near the own ID
    case RunKind::Refresh: return MapWords::tr("Refresh");
    case RunKind::OtherLookup:
    case RunKind::None: break;
    }
    return MapWords::tr("Other");
}

QString idText(const QByteArray &id) { return shownAddress(QString::fromLatin1(id.toHex()).toUpper()); }
// whether a lookup's subject names one of the user's own torrents. [maps-618] review C: the writer gives the present
// name of a torrent with a Transfers row as the subject, and nothing else (empty: a library seed, a cleared row, a
// lookup of no torrent); so a subject that is not empty is such a name. No typed member says it: this is the one line
bool ownTorrentNamed(const MapRun &r)
{
    return !r.subject.isEmpty();
}
// what a lookup looks for: the name of an own torrent, else the target. Such a lookup comes back after "forget" while the
// transfer runs, because it belongs to the transfer: both are meant, not a fault to fix. [maps-618] review C (the owner's
// decision): under Hide Addresses, which is for a picture to show others, the name of the user's own torrent is a neutral
// word, as its info hash is hidden there
QString whatFor(const MapRun &r)
{
    //: Networks page, BitTorrent, a lookup's subject under Hide Addresses: in place of the name of one of the user's torrents
    if (ownTorrentNamed(r)) return hideAddresses() ? MapWords::tr("your torrent") : r.subject;
    return runOf(r).kind == RunKind::Refresh ? MapWords::tr("nodes near your ID") : idText(r.target);
}
QString sharedText(int bits) { return MapWords::tr("Bits shared with your ID: %1").arg(fmt::number(bits)); }

QByteArray distance8(const QByteArray &a, const QByteArray &b)
{
    QByteArray d(8, '\0');
    for (int i = 0; i < 8 && i < a.size() && i < b.size(); ++i)
        d[i] = char(a.at(i) ^ b.at(i));
    return d;
}

// how close an ID is, as a number that grows with every shared bit: between two whole numbers it is told apart by the
// bits that follow, so a closer node is always drawn closer to the middle
double depthOf(const QByteArray &place)
{
    if (place.size() < 8) return 0;
    const quint64 d = qFromBigEndian<quint64>(place.constData());
    return d == 0 ? 64.0 : 64.0 - std::log2(double(d));
}

// ---------------------------------------------------------------------------------------------- tool tips
QString bucketTip(int bucket, bool last, int inUse, int spare)
{
    const int room = btmap::bucketRoom(bucket);
    //: Networks page, BitTorrent, the tool tip of the last bucket: it holds every node that shares more bits
    QStringList l{last ? MapWords::tr("Bits shared with your ID: %1 or more").arg(fmt::number(bucket)) : sharedText(bucket)};
    //: Networks page, BitTorrent, the tool tip of a bucket. %1: nodes in it; %n: how many it can hold
    l << MapWords::tr("%1 of %n place(s) in use", nullptr, room).arg(fmt::number(inUse));
    l << MapWords::tr("Spare nodes: %1").arg(fmt::number(spare));
    return l.join(QLatin1Char('\n'));
}

// the ring with the buttons of the tables above it; they are there only when there is more than one
class RingBox : public QWidget {
public:
    RingBox(MapPane *pane, QWidget *parent) : QWidget(parent), m_pane(pane) { pane->setParent(this); }
    // one button per text (none for fewer than two); a click calls `picked` with its index
    void setButtons(const QStringList &texts, const QStringList &tips, int checked, const std::function<void(int)> &picked)
    {
        const int want = texts.size() > 1 ? int(texts.size()) : 0;
        while (m_buttons.size() > want) delete m_buttons.takeLast();
        while (m_buttons.size() < want) {
            const int i = int(m_buttons.size());
            auto *b = new PushButton(QString(), this);
            b->setObjectName(QStringLiteral("btnDhtTable_%1").arg(i));
            b->setCheckable(true);
            connect(b, &QPushButton::clicked, this, [this, i] {
                // a copy: the call sets the buttons again, and with them m_picked, while it runs
                if (const std::function<void(int)> picked = m_picked) picked(i);
            });
            m_buttons << b;
            b->show();
        }
        m_picked = picked;
        for (int i = 0; i < want; ++i) {
            m_buttons.at(i)->setText(texts.at(i));
            m_buttons.at(i)->setToolTip(tips.value(i));
            m_buttons.at(i)->setChecked(i == checked);   // the one that is shown stays pressed
        }
        place();
    }
    const QList<PushButton *> &buttons() const { return m_buttons; }

protected:
    void resizeEvent(QResizeEvent *) override { place(); }

private:
    void place()
    {
        int x = S(2), h = 0;
        for (PushButton *b : std::as_const(m_buttons)) {
            const int w = qMax(S(50), buttonNeed(b) + S(8));
            b->setGeometry(x, S(1), w, S(19));
            x += w + S(2);
            h = S(22);
        }
        m_pane->setGeometry(0, h, width(), qMax(0, height() - h));
    }
    MapPane *m_pane;
    QList<PushButton *> m_buttons;
    std::function<void(int)> m_picked;
};

// ------------------------------------------------------------------------------------------------ the view
class BittorrentView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    using NetworkView::NetworkView;

    QList<RowColumn> columns() const override;
    QWidget *createPanes(QWidget *parent) override;
    void showMap(const NetworkMap &map, const MapHistory &history) override;
    void showSelection(const QString &id) override;
    QString headerWords(const NetworkMap &map) const override;
    void extendMenu(QMenu *menu, const QList<NetRow> &rows) override;

private:
    // where the ring is in its canvas (paintRing)
    struct Ring {
        QPointF mid;
        double radius = 0;
        int rings = 16;                        // bits shared, from the outside in
        // the distance from the middle for a depth: most nodes share few bits, so the outer rings get more room
        double at(double depth) const
        {
            constexpr double kInner = 0.94;    // the deepest ring keeps 6 % of the radius, room for "You"
            constexpr double kCurve = 0.65;    // below 1: the outer rings, where most nodes are, are the wider ones
            return radius * (1.0 - kInner * std::pow(qBound(0.0, depth / rings, 1.0), kCurve));
        }
        QPointF spot(const QByteArray &place) const
        {
            // on whole pixels: a node of three pixels between two would be drawn in no pixel in its own colour
            const double a = mapdraw::angleOf(place, QString(), mapdraw::sharedBits(place) + 1), d = at(depthOf(place));
            return {std::round(mid.x() + d * std::sin(a)), std::round(mid.y() - d * std::cos(a))};
        }
    };
    // where the buckets are in their canvas (paintBuckets)
    struct BucketScale {
        QRect plot;
        int axis = 0, count = 8;
        double pitch = 1;
        bool low = false;                // [kadfit-618] r2: a plot that took the line of numbers under it
        int height(int n) const { return int(std::sqrt(qBound(0, n, 128) / 128.0) * plot.height()); }   // 8 beside 128 can still be read
        int x(int i) const { return plot.left() + int(i * pitch); }
    };

    Age ageOf(const MapNode &n) const { return now() - seenSinceOf(n) >= kOldMs ? Age::Old : Age::New; }
    const Table *table() const;               // the one that is shown
    void chooseTable(const QString &key);     // that one, else the one with the most nodes
    void pickTable(const QString &key);       // the user's choice
    void showTable();                         // its buttons, lookups and caption
    QString nodeTip(const MapNode &n) const;

    void paintRing(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void drawRingLines(QPainter &p, const Ring &ring) const;
    void drawNodes(QPainter &p, const Ring &ring, QList<MapHit> &hits) const;
    void drawLookups(QPainter &p, const Ring &ring, QList<MapHit> &hits, mapdraw::Labels &labels) const;

    void paintBuckets(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void drawBucketAxis(QPainter &p, const QRect &r, const BucketScale &s) const;
    void drawBucket(QPainter &p, const QRect &r, const BucketScale &s, int i, QList<MapHit> &hits) const;

    void paintMessages(QPainter &p, const QRect &r, QList<MapHit> &hits) const;

    QList<Table> m_tables;                     // those that have nodes
    QString m_table;                           // Table::key of the one that is shown
    QList<MapRun> m_allRuns;                   // of the map, with their Run
    QList<MapRun> m_runs;                      // of that table, by their numbers
    QHash<QString, int> m_numbers;             // MapRun::id -> its number: kept while the lookup runs
    MapCanvas *m_ring = nullptr, *m_buckets = nullptr, *m_messages = nullptr;
    RingBox *m_box = nullptr;
    MapPane *m_lookupPane = nullptr;
    MxListView *m_lookups = nullptr;
    RunListModel *m_runModel = nullptr;
};

QList<RowColumn> BittorrentView::columns() const
{
    ColumnList l([this](const NetRow &r) { return r.hasServer || !r.hasNode ? QColor() : lookOf(ageOf(r.node)).color(); });
    // [maps-3] a tracker is named by its host (under Hide Addresses the host goes too), a DHT node by its ID: the rule of
    // BitTorrent the tree uses (row_names.cpp)
    l.add(tr("Name or ID"), 170, &ServerModel::rowName);
    l.add(tr("Address"), 160, &ServerModel::rowAddress);
    l.add(tr("Kind"), 120, [](const NetRow &r) {
        if (!r.hasServer) return tr("DHT node");
        if (r.server.address.contains(QLatin1String("://"))) return tr("Tracker");
        //: Networks page, BitTorrent: a DHT node the user added by hand in the settings
        if (r.server.isStatic) return tr("DHT node (added)");
        //: Networks page, BitTorrent: a computer that gives a new DHT node its first addresses
        return tr("Bootstrap router");
    });
    //: Networks page, a column: how many bits at the start of a node's ID are the same as in our own
    l.add(tr("Shared Bits"), 70, [](const NetRow &r) { return r.hasNode ? fmt::number(mapdraw::sharedBits(r.node.place)) : QString(); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(r.hasNode ? depthOf(r.node.place) : -1.0); });
    //: Networks page, a column: for how long the map has seen this node ("4 min 12 s")
    l.add(tr("Seen For"), 80, [this](const NetRow &r) { return r.hasNode ? durationText(seenSinceOf(r.node)) : QString(); })
        .right()
        .sortBy([this](const NetRow &r) { return QVariant(r.hasNode ? mapclock::ageSeconds(now(), seenSinceOf(r.node)) : qint64(-1)); });
    l.add(tr("State"), 190, [](const NetRow &r) {
         //: Networks page, BitTorrent: the state of a node that is in the table of DHT nodes
         return r.hasServer ? ServerModel::serverStatusText(r.server) : tr("In use");
     }).fill();
    return l.list();
}

QWidget *BittorrentView::createPanes(QWidget *parent)
{
    // the ring beside the rest; the rest: buckets and messages over the lookups. The four words of the messages' legend
    // need the wider half
    QSplitter *across = addSplitter(Qt::Horizontal, parent, QStringLiteral("panes"), {300, 700});
    m_ring = addCanvas(QStringLiteral("ring"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintRing(p, r, hits); });
    drawWithClock(m_ring);                     // a node turns old after 15 min in the map (ageOf, now())
    auto *ringPane = new MapPane(tr("DHT nodes by ID (middle = closest to yours)"), m_ring);   // in the box, under its buttons
    ringPane->setLegend({legendEntry(lookOf(Age::Old), ageWord(Age::Old)), legendEntry(lookOf(Age::New), ageWord(Age::New)),
                         //: legend of a picture: the place of what a search in the network looks for
                         legendEntry(targetLook(), tr("lookup"))});
    m_box = new RingBox(ringPane, across);
    m_box->setMinimumSize(SS(120, 60));
    across->addWidget(m_box);

    QSplitter *down = addSplitter(Qt::Vertical, across, QStringLiteral("panesDown"), {260, 140});
    QSplitter *top = addSplitter(Qt::Horizontal, down, QStringLiteral("panesTop"), {315, 385});
    for (QSplitter *s : {across, down, top}) s->setChildrenCollapsible(false);
    m_buckets = addCanvas(QStringLiteral("buckets"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintBuckets(p, r, hits); }, NoRows);
    addPane(top, m_buckets, tr("DHT nodes per bucket (bits shared)"))
        ->setLegend({legendEntry(lookOf(Bucket::InUse), bucketWord(Bucket::InUse)), legendEntry(lookOf(Bucket::Spare), bucketWord(Bucket::Spare))});
    m_messages = addCanvas(QStringLiteral("messages"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintMessages(p, r, hits); }, NoRows);
    m_messages->setDescribedByTips(true);   // [maps-618] F-14 the numbers for a screen reader
    QList<LegendEntry> legend;
    const QStringList names = messageWords();
    for (int i = 0; i < names.size(); ++i) legend << LegendEntry{QString(messageKinds().at(i).colorKey), names.at(i)};
    addPane(top, m_messages, tr("DHT messages, last hour"))->setLegend(legend);

    const auto number = [](int btmap::Run::*n) { return [n](const MapRun &r) { return fmt::number(runOf(r).*n); }; };
    m_runModel = new RunListModel({
        //: Networks page, the list of lookups: the number a lookup has in the picture
        {tr("No."), [this](const MapRun &r) { return fmt::number(m_numbers.value(r.id)); }, true},
        {tr("Kind"), [](const MapRun &r) { return kindWord(runOf(r).kind); }},
        //: Networks page, the list of lookups: what it looks for (a torrent)
        {tr("For"), &whatFor},
        //: Networks page, the list of lookups: nodes that were asked and have not answered yet
        {tr("Waiting"), number(&btmap::Run::waiting), true},
        {tr("Answers"), [](const MapRun &r) { return fmt::number(r.answered); }, true},
        {tr("Timeouts"), number(&btmap::Run::timeouts), true},
        //: Networks page, the list of lookups: nodes that can still be asked
        {tr("Left"), number(&btmap::Run::left), true},
    }, this);
    m_runModel->setRowColor([](const MapRun &r) { return color(ownTorrentNamed(r) ? colors::MapGood : colors::ListText); });   // an own torrent
    m_lookups = new MxListView;
    m_lookups->setObjectName(partName(QStringLiteral("lookups")));
    m_lookups->setSortingEnabled(false);       // by their numbers, as the picture names them
    m_lookups->setModel(m_runModel);
    m_lookups->setDefaultColumnWidths({30, 70, 200, 54, 54, 58, 40});
    m_lookups->setFillColumns({2});
    m_lookups->setStateKey(core()->settings(), m_lookups->objectName());
    m_lookupPane = addPane(down, m_lookups);
    showMap({}, {});
    return across;
}

void BittorrentView::showMap(const NetworkMap &map, const MapHistory &history)
{
    m_tables.clear();
    QList<Table> silent;
    const btmap::Figures *f = figuresOf(map);
    for (const Table &t : f ? f->tables : QList<Table>()) (nodesOf(t) > 0 ? m_tables : silent) << t;
    // an address that no node was ever reached through (a virtual adapter) is not worth a button
    if (m_tables.isEmpty() && !silent.isEmpty()) m_tables << silent.first();
    m_allRuns = map.runs;
    //: Networks page, BitTorrent, on the pictures of the DHT when BitTorrent runs without it (a proxy, I2P only, or
    //: switched off in Settings)
    const QString off = !f ? tr("The DHT is off.") : m_tables.isEmpty() ? words::noNodeYet() : QString();
    setHint(m_ring, off);
    setHint(m_buckets, off);
    setHint(m_messages, history.series.isEmpty() ? words::firstNumbers() : QString());
    chooseTable(m_table);
    showTable();
}

void BittorrentView::showSelection(const QString &id)
{
    for (const MapNode &n : map().nodes)       // a node of the other table: that one is shown
        if (n.id == id) {
            pickTable(tableOf(n));
            break;
        }
    NetworkView::showSelection(id);
}

QString BittorrentView::headerWords(const NetworkMap &map) const
{
    const btmap::Figures *f = figuresOf(map);
    const qint64 n = f ? f->storedTorrents : 0;
    //: Networks page, after the state of BitTorrent: for how many torrents of other people the DHT keeps the list of who
    //: has them on this computer
    return n > 0 ? tr("keeps the peers of %n torrent(s) of others", nullptr, int(qMin<qint64>(n, INT_MAX))) : QString();
}

void BittorrentView::extendMenu(QMenu *menu, const QList<NetRow> &rows)
{
    addCopyId(menu, rows, [](const NetRow &r) { return r.hasNode ? QString::fromLatin1(nodeIdOf(r.node).toHex()) : QString(); });
}

// -------------------------------------------------------------------------------------------- the tables

const Table *BittorrentView::table() const
{
    for (const Table &t : m_tables)
        if (t.key == m_table) return &t;
    return nullptr;
}

void BittorrentView::chooseTable(const QString &key)
{
    QString best;
    int most = -1;
    for (const Table &t : std::as_const(m_tables)) {
        if (t.key == key) {
            m_table = key;
            return;
        }
        if (nodesOf(t) > most) {
            most = nodesOf(t);
            best = t.key;
        }
    }
    m_table = best;
}

void BittorrentView::pickTable(const QString &key)
{
    if (key == m_table) return;
    chooseTable(key);
    showTable();
    m_ring->refresh();                         // the user's choice: no new map comes for it
    m_buckets->refresh();
}

// a lookup keeps its number while it runs: the picture and the list name it by it
void BittorrentView::showTable()
{
    QStringList texts, tips;
    int count[2] = {0, 0}, at[2] = {0, 0}, checked = -1;
    for (const Table &t : std::as_const(m_tables)) ++count[t.ipv6];
    for (const Table &t : std::as_const(m_tables)) {
        QString text = t.ipv6 ? QStringLiteral("IPv6") : QStringLiteral("IPv4");
        ++at[t.ipv6];
        if (count[t.ipv6] > 1) text = words::paren(text, fmt::number(at[t.ipv6]));
        if (t.key == m_table) checked = int(texts.size());
        texts << text;
        tips << tr("Show the DHT nodes known through this computer's address %1").arg(shownAddress(t.key));
    }
    m_box->setButtons(texts, tips, checked, [this](int i) {
        if (i < m_tables.size()) pickTable(m_tables.at(i).key);
        showTable();                           // pressed again: it stays pressed
    });

    m_runs.clear();
    QSet<int> used;
    QHash<QString, int> numbers;
    for (const MapRun &r : std::as_const(m_allRuns)) {
        if (runOf(r).table != m_table) continue;
        m_runs << r;
        if (const int n = m_numbers.value(r.id)) {
            numbers.insert(r.id, n);
            used.insert(n);
        }
    }
    for (const MapRun &r : std::as_const(m_runs)) {
        if (numbers.contains(r.id)) continue;
        int n = 1;
        while (used.contains(n)) ++n;
        used.insert(n);
        numbers.insert(r.id, n);
    }
    m_numbers = numbers;
    std::sort(m_runs.begin(), m_runs.end(), [&](const MapRun &a, const MapRun &b) { return numbers.value(a.id) < numbers.value(b.id); });
    m_runModel->setRuns(m_runs);
    const int running = table() ? table()->lookups : 0, shown = int(m_runs.size());
    m_lookupPane->setCaption(shown < running ? tr("DHT lookups running now (%1 of %2)").arg(fmt::number(shown), fmt::number(running))
                                             : tr("DHT lookups running now (%1)").arg(fmt::number(running)));
}

QString BittorrentView::nodeTip(const MapNode &n) const
{
    return QStringList{tr("Address: %1").arg(shownAddress(n.address)), tr("ID: %1").arg(idText(nodeIdOf(n))), sharedText(mapdraw::sharedBits(n.place)),
                       tr("Seen by this map for: %1").arg(durationText(seenSinceOf(n)))}
        .join(QLatin1Char('\n'));
}

// --------------------------------------------------------------------------------------------- the ring
// The nodes of the shown table by their distance from our own ID: the closer, the nearer the middle ("You"); the angle
// stays the same while a node is there. The squares are the targets of the lookups, with their numbers.
void BittorrentView::paintRing(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const Table *t = table();
    Ring ring;
    ring.radius = qMin(r.width(), r.height()) / 2.0 - S(8);
    if (!t || ring.radius < S(16)) return;
    ring.mid = QRectF(r).center();
    // the scale grows in steps of eight bits, so the nodes stay where they are while the table grows
    ring.rings = qBound(16, (int(t->inUse.size()) + 7) / 8 * 8, 64);
    drawRingLines(p, ring);
    mapdraw::Labels labels(&p, r, false);      // thousands of small nodes are not kept free: the words over them, clear
    const QRectF own = mapdraw::mark(&p, hits, ring.mid, S(8), youLook());
    labels.block(own);
    drawNodes(p, ring, hits);
    drawLookups(p, ring, hits, labels);
    labels.put(own, words::you(), color(colors::GraphText));
    hits << MapHit{QString(), own, tr("You, with the ID %1").arg(idText(t->ownId))};
    // [maps-3] the nodes of this table only: the map's nodes of the table against the table's own count
    int drawn = 0;
    for (const MapNode &n : map().nodes) drawn += tableOf(n) == m_table;
    const int all = qMax(drawn, nodesOf(*t));
    if (drawn < all) {
        p.setPen(color(colors::GraphText));
        draw::text(&p, QRect(r.left() + S(4), r.bottom() - S(16), r.width() - S(8), S(14)), Qt::AlignLeft, words::shownOf(drawn, all));
    }
}

// a circle every so many bits, never closer than 6 px to the one outside it
void BittorrentView::drawRingLines(QPainter &p, const Ring &ring) const
{
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(mapdraw::gridColor(), uiLine()));
    double last = ring.radius + S(100);
    for (int i = 0; i <= ring.rings; ++i) {
        if (last - ring.at(i) < S(6)) continue;
        last = ring.at(i);
        p.drawEllipse(ring.mid, last, last);
    }
    p.restore();
}

// the nodes of the table, each a row of the list: the newer ones on top
void BittorrentView::drawNodes(QPainter &p, const Ring &ring, QList<MapHit> &hits) const
{
    const double size = ring.radius < S(90) ? S(3) : S(4);
    for (const Age age : {Age::Old, Age::New})
        for (const MapNode &n : map().nodes) {
            if (ageOf(n) != age || tableOf(n) != m_table) continue;
            mapdraw::node(&p, hits, n.id, ring.spot(n.place), age == Age::Old ? size : size + S(1), lookOf(age), [this, n] { return nodeTip(n); });
        }
}

// the targets of the lookups, then their numbers beside them (when all squares are known, so no number covers one)
void BittorrentView::drawLookups(QPainter &p, const Ring &ring, QList<MapHit> &hits, mapdraw::Labels &labels) const
{
    const QByteArray own = table()->ownId;
    QList<QRectF> areas;
    for (const MapRun &run : m_runs) {
        const int number = m_numbers.value(run.id);
        const QString kind = kindWord(runOf(run).kind);
        const QRectF a = mapdraw::node(&p, hits, QString(), ring.spot(distance8(run.target, own)), S(9), targetLook(), [number, kind, run] {
            //: Networks page, BitTorrent, the tool tip of a lookup. %1: its number; %2: its kind; %3: what it looks for
            return MapWords::tr("Lookup %1: %2, %3").arg(QString::number(number), kind, whatFor(run));
        });
        labels.block(a);
        areas << a;
    }
    for (int i = 0; i < m_runs.size(); ++i) labels.put(areas.at(i), QString::number(m_numbers.value(m_runs.at(i).id)), targetLook().color());
}

// ------------------------------------------------------------------------------------------ the buckets
// One bucket per number of bits shared with our ID: its places (the outline), the nodes in use and the spare ones.
void BittorrentView::paintBuckets(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const Table *t = table();
    const QFontMetrics fm(p.font());
    BucketScale s;
    s.axis = fm.horizontalAdvance(QStringLiteral("128")) + S(6);
    s.plot = QRect(r.left() + s.axis, r.top() + S(3) + fm.height(), r.width() - s.axis - S(4), r.height() - S(5) - 2 * fm.height());
    // [kadfit-618] r2: a canvas too low for the plot (150 % on a laptop) gives the line of numbers under it to the bars
    // (the tips say which bucket is which) before it shows nothing
    const bool numbers = s.plot.height() >= S(14);
    s.low = !numbers;
    if (!numbers) s.plot.setHeight(s.plot.height() + fm.height());
    if (!t || s.plot.width() < S(30) || s.plot.height() < S(14)) return;
    s.count = qMax(8, int(t->inUse.size()));
    s.pitch = double(s.plot.width()) / s.count;
    drawBucketAxis(p, r, s);
    const int every = qMax(1, int(std::ceil((fm.horizontalAdvance(QStringLiteral("88")) + S(3)) / s.pitch)));
    for (int i = 0; i < s.count; ++i) {
        if (i < t->inUse.size()) drawBucket(p, r, s, i, hits);
        if (i % every || !numbers) continue;
        p.setPen(color(colors::GraphText));
        draw::text(&p, QRect(s.x(i) - S(6), s.plot.bottom() + S(1), s.x(i + 1) - s.x(i) + S(12), fm.height()), Qt::AlignHCenter, QString::number(i));
    }
}

void BittorrentView::drawBucketAxis(QPainter &p, const QRect &r, const BucketScale &s) const
{
    const QFontMetrics fm(p.font());
    mapdraw::Spacer spacer(0);                 // [kadfit-618] in a low plot the numbers that would touch the one above go
    for (const int n : {128, 32, 8}) {
        const int y = s.plot.bottom() + 1 - s.height(n);
        p.fillRect(QRect(s.plot.left(), y, s.plot.width(), uiLine()), mapdraw::gridColor());
        if (s.low && !spacer.fits(y - fm.height() / 2, fm.height())) continue;
        p.setPen(color(colors::GraphText));
        draw::text(&p, QRect(r.left(), y - fm.height() / 2, s.axis - S(4), fm.height()), Qt::AlignRight, QString::number(n));
    }
}

void BittorrentView::drawBucket(QPainter &p, const QRect &r, const BucketScale &s, int i, QList<MapHit> &hits) const
{
    const Table &t = *table();
    const QFontMetrics fm(p.font());
    const int x = s.x(i), next = s.x(i + 1);
    const int w = qMax(3 * uiLine(), next - x - qMax(uiLine(), S(2)));
    const int narrow = qMax(uiLine(), w / 4), wide = w - narrow;
    const int inUse = t.inUse.value(i), spare = t.spare.value(i), room = btmap::bucketRoom(i);
    const QRect place(x, s.plot.bottom() + 1 - s.height(room), wide, s.height(room));
    p.fillRect(place, mapdraw::gridColor());
    p.fillRect(place.adjusted(uiLine(), uiLine(), -uiLine(), 0), color(colors::GraphBackground));
    if (inUse > 0) mapdraw::cell(&p, hits, QRect(x, s.plot.bottom() + 1 - s.height(inUse), wide, s.height(inUse)), lookOf(Bucket::InUse));
    if (spare > 0) mapdraw::cell(&p, hits, QRect(x + wide, s.plot.bottom() + 1 - s.height(spare), narrow, s.height(spare)), lookOf(Bucket::Spare));
    p.setPen(color(colors::GraphText));
    // the two-digit ones stand at different heights: they may be a little wider than their bar
    if (fm.horizontalAdvance(QString::number(inUse)) <= s.pitch + S(2))
        draw::text(&p, QRect(x - S(4), place.top() - fm.height(), next - x + S(8), fm.height()), Qt::AlignHCenter, QString::number(inUse));
    const bool last = i + 1 >= t.inUse.size();
    hits << MapHit{QString(), QRectF(x, r.top(), next - x, r.height()), QString(), [i, last, inUse, spare] { return bucketTip(i, last, inUse, spare); }};
}

// ----------------------------------------------------------------------------------------- the messages
void BittorrentView::paintMessages(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const double perMinute = 60000.0 / qMax(1, history().stepMs);
    QList<mapdraw::Series> in, out;
    for (const MessageKind &k : messageKinds()) {
        in << mapdraw::series(k.in, QString(k.colorKey), perMinute);
        if (k.out != btmap::Counter::None) out << mapdraw::series(k.out, QString(k.colorKey), perMinute);
    }
    const int line = QFontMetrics(p.font()).height();
    const int minute = qMax(1, 60000 / qMax(1, history().stepMs));
    const auto half = [&](const QRect &h, const QString &title, const QList<mapdraw::Series> &s, const QString &tip) {
        p.setPen(color(colors::GraphText));
        // [kadfit-618] the title only where it is inside the canvas (a low window); the chart under it draws itself only
        // where it has room (mapdraw::history), the tip says it all
        const QRect place(h.left() + S(4), h.top() + S(1), h.width() - S(8), line);
        if (place.bottom() <= r.bottom()) draw::text(&p, place, Qt::AlignLeft, title);
        mapdraw::history(&p, h.adjusted(0, line, 0, 0), history(), s);
        // [maps-618] F-14 the numbers of the last minute in the tip, and so in the chart's accessible description
        QStringList l{tip, title};
        for (const mapdraw::Series &x : s)
            for (int k = 0; k < messageKinds().size(); ++k)
                if (int(messageKinds().at(k).in) == x.key || int(messageKinds().at(k).out) == x.key)
                    l << words::colon(messageWords().at(k), fmt::number(mapdraw::sumOf(history().series.value(x.key), minute).sum));
        hits << MapHit{QString(), QRectF(h), l.join(QLatin1Char('\n'))};
    };
    half(QRect(r.left(), r.top(), r.width(), r.height() / 2), tr("received per minute"), in, tr("What other nodes asked this computer"));
    half(QRect(r.left(), r.top() + r.height() / 2, r.width(), r.height() - r.height() / 2), tr("sent per minute"), out,
         tr("What this computer asked other nodes. It asks for nodes with \"find peers\" messages too"));
}
} // namespace

NetworkView *createBittorrentView(NetworkTab *tab)
{
    return new BittorrentView(tab);
}

} // namespace mx::ui
