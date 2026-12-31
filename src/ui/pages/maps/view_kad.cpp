// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Kad" of the Networks page (docs/designs/network-maps/kad.md): the routing table with one column per
// zone, the lookups of this node, and the path of one of them. The list of the tab has the contacts.
// [maps-3] On the common base (network_view.h): panes, splitters, sentences, the lookup list, Copy ID and the colours
// come from there; what is left here is what only Kad has.
#include "ui/pages/maps/network_view.h"

#include <QtCore/QDateTime>
#include <QtCore/QHash>
#include <QtCore/QLocale>
#include <QtCore/QtEndian>
#include <QtGui/QPainter>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QMenu>

#include <algorithm>
#include <cmath>

#include "mx/maps/kad_map.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/draw.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/maps/run_list_model.h"
#include "ui/pages/networks/network_tab.h"

namespace mx::ui {

namespace {
namespace km = mx::kadmap;
namespace colors = keys::colors;
using mapdraw::Look;
using mapdraw::Shape;

// the parts of Kad (mx/maps/kad_map.h); null: none, or a node without them
const km::Node *kadOf(const MapNode &n) { return n.detail.get<km::Node>(); }
const km::Node *kadOf(const NetRow &r) { return r.hasNode ? kadOf(r.node) : nullptr; }
km::Age ageOf(const MapNode &n) { return partOf<km::Node>(n.detail).age; }
// [maps-3] asked more than kSilentMs ago and no answer: Silent (mx/maps/kad_map.h). now is NetworkView::now(), frozen at
// Pause; the tick draws the path again when the time comes (drawWithClock)
km::StepState stateOf(const MapStep &s, qint64 now)
{
    const km::StepState state = partOf<km::Step>(s.detail).state;
    return state == km::StepState::Asked && now - s.asked > km::kSilentMs ? km::StepState::Silent : state;
}
km::RunKind kindOf(const MapRun &r) { return partOf<km::Run>(r.detail).kind; }
// [maps-618] a search of the user whose lookup has not started (mx/maps/kad_map.h): no path, nothing asked yet
bool isWaiting(const MapRun &r) { return partOf<km::Run>(r.detail).waiting; }
bool answers(km::Age a) { return a == km::Age::Over2Hours || a == km::Age::Over1Hour || a == km::Age::Under1Hour; }

// ------------------------------------------------------------------------------------- states and words
// a contact of the routing table: filled the longer it answers, an outline while it is not known to answer
Look lookOf(km::Age age)
{
    switch (age) {
    case km::Age::Over2Hours: return {colors::MapGood, Shape::Square};
    case km::Age::Over1Hour: return {colors::MapKnown, Shape::Square};
    case km::Age::Under1Hour: return {colors::MapWaiting, Shape::Square};
    case km::Age::NoAnswer: return {colors::MapBad, Shape::Ring};
    case km::Age::NotChecked:
    case km::Age::None: break;
    }
    return {colors::MapIdle, Shape::SquareRing};
}

// a node of a lookup's path
Look lookOf(km::StepState state)
{
    switch (state) {
    case km::StepState::GaveResults: return {colors::MapFound, Shape::Square};
    case km::StepState::Answered: return {colors::MapGood, Shape::Full};
    case km::StepState::Asked: return {colors::MapWaiting, Shape::Ring};
    case km::StepState::Silent: return {colors::MapBad, Shape::SquareRing};
    case km::StepState::HeardOf:
    case km::StepState::None: break;
    }
    return {colors::MapIdle, Shape::Ring};
}

QString contactWord(km::Age age)
{
    switch (age) {
    //: Networks page, Kad, a contact of the routing table: how long it is known and answers
    case km::Age::Over2Hours: return MapWords::tr("over 2 h");
    //: Networks page, Kad, a contact of the routing table: how long it is known and answers
    case km::Age::Over1Hour: return MapWords::tr("over 1 h");
    //: Networks page, Kad, a contact of the routing table: how long it is known and answers
    case km::Age::Under1Hour: return MapWords::tr("under 1 h");
    //: Networks page, Kad: a contact others named; it was not asked yet whether it is there
    case km::Age::NotChecked: return MapWords::tr("not checked");
    case km::Age::NoAnswer:
    case km::Age::None: break;
    }
    return words::noAnswer();
}

bool publishes(km::RunKind kind) { return kind == km::RunKind::PublishFile || kind == km::RunKind::PublishWord; }
bool looksAround(km::RunKind kind)
{
    return kind == km::RunKind::LookAround || kind == km::RunKind::LookAroundSelf || kind == km::RunKind::FirewallTest;
}

QString kindWord(km::RunKind kind)
{
    switch (kind) {
    case km::RunKind::Search:
        //: Networks page, Kad, the kind of a lookup: it searches files by a word. Said like its neighbours "Find sources" and "Publish file"
        return MapWords::tr("Search");
    case km::RunKind::FindSources:
    case km::RunKind::FindSource: return MapWords::tr("Find sources");
    case km::RunKind::PublishFile: return MapWords::tr("Publish file");
    case km::RunKind::PublishWord: return MapWords::tr("Publish word");
    case km::RunKind::FindBuddy: return MapWords::tr("Find buddy");
    case km::RunKind::FirewallTest: return MapWords::tr("Firewall test");
    case km::RunKind::LookAround:
    case km::RunKind::LookAroundSelf:
    case km::RunKind::None: break;
    }
    //: Networks page, Kad: a lookup that only finds new contacts
    return MapWords::tr("Look around");
}

QString subjectOf(const MapRun &r)
{
    if (kindOf(r) == km::RunKind::LookAroundSelf) return MapWords::tr("your own ID");
    if (kindOf(r) == km::RunKind::LookAround) return MapWords::tr("a random ID");
    return r.subject;
}

quint32 firstBits(const QByteArray &place) { return place.size() < 4 ? 0 : qFromBigEndian<quint32>(place.constData()); }

// the bits shared with the target, with the part between two of them: nodes at the same bit do not hide each other
double heightOf(const QByteArray &place)
{
    if (place.size() < 8) return 0;
    const quint64 v = qFromBigEndian<quint64>(place.constData());
    return v ? 64.0 - std::log2(double(v)) : 64.0;
}

QString clock(qint64 ms) { return fmt::timeOfDay(ms); }   // [maps-618] one format of the time on the maps
QString sharedText(const QByteArray &place, bool own)
{
    const int n = mapdraw::sharedBits(place);
    return own ? MapWords::tr("%n bit(s) shared with your ID", nullptr, n) : MapWords::tr("%n bit(s) shared with the target", nullptr, n);
}
QString versionText(int version) { return version > 0 ? QStringLiteral("v%1").arg(version) : QString(); }
// "198.51.100.7:4672, Kad v9" ("Kad v9" is the protocol's name, not words); without a known version the address alone
QString addressAndVersion(const QString &address, int version)
{
    return version > 0 ? words::comma(address, QStringLiteral("Kad %1").arg(versionText(version))) : address;
}
QString shortId(const km::Node &k) { return shownAddress(k.idHex.left(8).toUpper()); }

// ---------------------------------------------------------------------------------------------- tool tips
// made when the mouse rests on a contact (MapHit::makeTip), from a copy of it
QString contactTip(const MapNode &n)
{
    const km::Node *d = kadOf(n);
    if (!d) return shownAddress(n.address);
    const km::Node &k = *d;
    QStringList l;
    l << addressAndVersion(shownAddress(n.address), k.version);
    //: Networks page, Kad, the tool tip of a contact. %1: its ID (8 hex digits); %2: "12 bits shared with your ID"
    l << MapWords::tr("ID %1, %2").arg(shortId(k), sharedText(n.place, true));
    l << (answers(k.age) ? MapWords::tr("Known and answering for %1").arg(contactWord(k.age))
          : k.age == km::Age::NotChecked ? MapWords::tr("Not checked yet whether it is there") : MapWords::tr("Asked whether it is there, no answer yet"));
    if (k.lastHello > 0) l << MapWords::tr("Last answer: %1").arg(fmt::dateTime(QDateTime::fromMSecsSinceEpoch(k.lastHello)));
    if (!k.verified) l << MapWords::tr("Its address is not proven, so lookups do not start with it");
    return l.join(QLatin1Char('\n'));
}

constexpr int kRoom = 10;                      // contacts a zone can have
// [maps-3] the writer folds the leaves under one prefix of kZoneLevels bits into one zone (mx/maps/kad_map.h): it can hold
// more than kRoom contacts
bool folded(const km::Zone &z) { return z.level >= km::kZoneLevels; }

QString zoneTip(const km::Zone &z)
{
    QString head;
    if (folded(z))
        //: Networks page, Kad, the tool tip of the deepest zones of the routing table, shown as one. %1: the bit they begin at; %n: their contacts
        head = MapWords::tr("Zones at bit %1 and deeper: %n contact(s)", nullptr, z.count()).arg(QString::number(z.level));
    else
        //: Networks page, Kad, the tool tip of a zone of the routing table. %1: its bit; %2: its contacts; %n: room for so many
        head = MapWords::tr("Zone at bit %1: %2 of %n contact(s)", nullptr, kRoom).arg(QString::number(z.level), QString::number(z.count()));
    QStringList tip{head};
    if (const int old = z.contacts[int(km::Age::Over2Hours)]) tip << MapWords::tr("%n of them known for over 2 hours", nullptr, old);
    //: Networks page, Kad, the tool tip of a zone of the routing table. %1: a time of day ("14:05")
    if (z.nextLookup) tip << MapWords::tr("Next lookup of a random ID in it: not before %1").arg(clock(z.nextLookup));
    return tip.join(QLatin1Char('\n'));
}

QString stepTip(const MapStep &s, km::RunKind kind, qint64 now)
{
    const km::Step &k = partOf<km::Step>(s.detail);
    QStringList tip{addressAndVersion(shownAddress(s.node), k.version), sharedText(s.place, false)};
    tip << (s.from.isEmpty() ? MapWords::tr("From your own routing table") : MapWords::tr("Named by %1").arg(shownAddress(s.from)));
    tip << (s.answered ? MapWords::tr("Answered in %1 ms").arg(fmt::number(s.answered - s.asked))
            : stateOf(s, now) == km::StepState::Silent ? MapWords::tr("Asked, no answer") : s.asked ? MapWords::tr("Asked, no answer yet") : MapWords::tr("Not asked"));
    const bool gave = s.results > 0, reached = k.reached > 0;
    if (publishes(kind)) {
        if (gave) tip << MapWords::tr("Stored it");
        else if (reached) tip << MapWords::tr("Got it to store, did not confirm");
    } else if (kind == km::RunKind::FindBuddy) {
        if (gave) tip << MapWords::tr("Offered itself as a buddy");
        else if (reached) tip << MapWords::tr("Asked to be a buddy, no offer");
    } else if (gave) {
        tip << MapWords::tr("%n result(s)", nullptr, s.results);
    } else if (reached) {
        tip << MapWords::tr("Asked for results, gave none");
    }
    return tip.join(QLatin1Char('\n'));
}

// ------------------------------------------------------------------------------------------------ the view
class KadView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    using NetworkView::NetworkView;

    QList<RowColumn> columns() const override;
    QWidget *createPanes(QWidget *parent) override;
    void showMap(const NetworkMap &map, const MapHistory &) override;
    QString headerWords(const NetworkMap &map) const override;
    void extendMenu(QMenu *menu, const QList<NetRow> &rows) override;

private:
    // where the routing table goes in its canvas (paintTable)
    struct TableLayout {
        int left = 0, bottom = 0, top = 0, pitch = 0, cell = 0, tall = 0;
        int rows = 0;                          // [kadfit-618] the rows drawn: kRoom, fewer only in a canvas too low for them
        bool words = true;                     // [kadfit-618] the line of words under the table
        bool squeezed = false;                 // [kadfit-618] less room than the table had before 6.18 (a low canvas)
        double wide = 0;
        int columnX(int i) const { return left + int(i * wide) + (int(wide) - cell) / 2; }
    };
    // the scales of the path of a lookup (paintPath)
    struct PathScale {
        QRect plot;
        qint64 lastMs = 1000;                  // across: time from the start of the lookup
        double mostBits = 8;                   // up: bits shared with the target
        int pad = 0;                           // [maps-3] across, at both ends: a dot at 0 s stays right of the axis's numbers
        QPointF at(qint64 ms, double bits) const
        {
            return {plot.left() + pad + double(ms) / lastMs * (plot.width() - 1 - 2 * pad), plot.bottom() - bits / mostBits * (plot.height() - 1)};
        }
    };

    const MapRun *shownRun() const;
    void showRun();
    RunListModel *makeRunModel();
    static QString stateWord(const MapRun &r);

    void paintTable(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    TableLayout tableLayout(const QRect &r, const QFontMetrics &fm) const;
    void drawTableFrame(QPainter &p, const QRect &r, const TableLayout &t) const;
    void drawZones(QPainter &p, const TableLayout &t, QList<MapHit> &hits) const;
    void drawTree(QPainter &p, const QRect &r, const TableLayout &t) const;

    void paintPath(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void drawPathAxes(QPainter &p, const QRect &r, const PathScale &s) const;
    void drawReach(QPainter &p, const MapRun &run, const PathScale &s, int reach) const;
    void drawSteps(QPainter &p, const MapRun &run, const PathScale &s, QList<MapHit> &hits) const;

    QList<km::Zone> m_zones;                   // the closest first
    QList<QList<int>> m_inZone;                // per zone: indexes in map().nodes
    MapCanvas *m_table = nullptr, *m_path = nullptr;
    MapPane *m_tablePane = nullptr, *m_runsPane = nullptr, *m_pathPane = nullptr;
    MxListView *m_runs = nullptr;
    RunListModel *m_runModel = nullptr;
    QString m_chosen;                          // the lookup the user clicked; empty: the newest one that says most
};

QList<RowColumn> KadView::columns() const
{
    ColumnList l([](const NetRow &r) { return r.hasNode ? color(colors::ListText) : QColor(); });
    // a row's ID is its name on Kad (row_names.cpp, the rule the tree uses); a bootstrap node has none here (Kind says
    // what it is, Address where)
    l.add(tr("ID"), 90, [](const NetRow &r) { return r.hasServer && r.server.isStatic && !kadOf(r) ? QString() : ServerModel::rowName(r); });
    l.add(tr("Kind"), 100, [](const NetRow &r) {
        //: Networks page, Kad: the kind of a row, a node of the routing table
        return r.hasServer && r.server.isStatic ? coreText(QStringLiteral("Bootstrap node")) : r.hasNode ? tr("Contact") : QString();
    });
    l.add(tr("Bits"), 44, [](const NetRow &r) { return r.hasNode ? fmt::number(mapdraw::sharedBits(r.node.place)) : QString(); })
        .right()
        .sortBy([](const NetRow &r) { return r.hasNode ? heightOf(r.node.place) : -1.0; });
    l.add(tr("Address"), 150, &ServerModel::rowAddress);
    l.add(tr("Version"), 56, [](const NetRow &r) { return kadOf(r) ? versionText(kadOf(r)->version) : QString(); }).sortBy([](const NetRow &r) {
        return QVariant(kadOf(r) ? kadOf(r)->version : -1);   // v10 after v9, not after v1
    });
    // [maps-618] a row without a contact (a bootstrap node) has no age: blank, its state is no answer to "known for"
    l.add(tr("Known For"), 110, [](const NetRow &r) { return r.hasNode ? contactWord(ageOf(r.node)) : QString(); })
        .sortBy([](const NetRow &r) { return r.hasNode ? int(ageOf(r.node)) : km::kAges; })
        .colorBy([](const NetRow &r) { return r.hasNode ? lookOf(ageOf(r.node)).color() : QColor(); });
    const auto time = [](qint64 km::Node::*at) {
        return [at](const NetRow &r) { return kadOf(r) && kadOf(r)->*at > 0 ? fmt::dateTime(QDateTime::fromMSecsSinceEpoch(kadOf(r)->*at)) : QString(); };
    };
    const auto timeSort = [](qint64 km::Node::*at) { return [at](const NetRow &r) { return QVariant(kadOf(r) ? kadOf(r)->*at : qint64(0)); }; };
    //: Networks page, Kad, a column: when a contact came into the routing table
    l.add(tr("Since"), 120, time(&km::Node::inTableSince)).sortBy(timeSort(&km::Node::inTableSince));
    l.add(tr("Last Answer"), 130, time(&km::Node::lastHello)).sortBy(timeSort(&km::Node::lastHello)).fill();
    return l.list();
}

// the State column of the lookups
QString KadView::stateWord(const MapRun &r)
{
    if (r.ended) return tr("ended");
    //: Networks page, Kad, the state of a lookup (beside "running" and "ended"): a search of the user that has not
    //: started yet, because a lookup of the same word runs or 64 lookups run
    if (isWaiting(r)) return tr("waiting");
    return tr("running");
}

RunListModel *KadView::makeRunModel()
{
    // [maps-618] a waiting search has asked nobody yet: its numbers are empty, not 0 (no "0 answers" that reads as a failure)
    const auto number = [](int MapRun::*n) { return [n](const MapRun &r) { return isWaiting(r) ? QString() : fmt::number(r.*n); }; };
    auto *m = new RunListModel({
        {tr("Kind"), [](const MapRun &r) { return kindWord(kindOf(r)); }},
        //: Networks page, Kad, a column: what a lookup looks for (a word, a file)
        {tr("For"), &subjectOf},
        //: Networks page, Kad, a column: how many nodes a lookup asked
        {tr("Asked"), number(&MapRun::asked), true},
        //: Networks page, Kad, a column: how many nodes answered a lookup
        {tr("Answers"), number(&MapRun::answered), true},
        {tr("Results"), [](const MapRun &r) { return r.results < 0 || isWaiting(r) ? QString() : fmt::number(r.results); }, true},
        //: Networks page, Kad: the state of a lookup
        {tr("State"), [](const MapRun &r) { return stateWord(r); }},
    }, this);
    m->setRowColor([](const MapRun &r) {
        return r.ended ? color(colors::ListText) : isWaiting(r) ? color(colors::MapWaiting) : color(colors::MapGood);
    });
    return m;
}

QWidget *KadView::createPanes(QWidget *parent)
{
    QSplitter *across = addSplitter(Qt::Horizontal, parent, QStringLiteral("panes"), {500, 520});
    QSplitter *left = addSplitter(Qt::Vertical, across, QStringLiteral("panesLeft"), {170, 112});

    m_table = addCanvas(QStringLiteral("table"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintTable(p, r, hits); });
    m_tablePane = addPane(left, m_table);
    // the words of the list's "Known for" (short: the legend has room for five at 800 px)
    QList<LegendEntry> ages;
    for (const km::Age a : {km::Age::Over2Hours, km::Age::Over1Hour, km::Age::Under1Hour, km::Age::NotChecked, km::Age::NoAnswer}) ages << legendEntry(lookOf(a), contactWord(a));
    m_tablePane->setLegend(ages);

    m_runs = new MxListView;
    m_runs->setObjectName(partName(QStringLiteral("lookups")));
    m_runs->setSortingEnabled(false);
    m_runs->setSelectionMode(QAbstractItemView::SingleSelection);
    m_runModel = makeRunModel();
    m_runs->setModel(m_runModel);
    m_runs->setDefaultColumnWidths({84, 116, 44, 58, 50, 50});
    m_runs->setFillColumns({1});
    m_runs->setStateKey(core()->settings(), m_runs->objectName());
    m_runsPane = addPane(left, m_runs);
    connect(m_runs->selectionModel(), &QItemSelectionModel::selectionChanged, this, [this] {
        const QModelIndexList l = m_runs->selectedSourceRows();
        m_chosen = l.isEmpty() ? QString() : m_runModel->idAt(l.first());
        showRun();
        m_path->refresh();
    });

    m_path = addCanvas(QStringLiteral("path"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintPath(p, r, hits); });
    m_pathPane = addPane(across, m_path);
    drawWithClock(m_path);                     // a step asked 10 s ago without an answer is silent
    showMap({}, {});
    return across;
}

void KadView::showMap(const NetworkMap &map, const MapHistory &)
{
    const km::Figures *f = map.detail.get<km::Figures>();
    m_zones = f ? f->zones : QList<km::Zone>();
    m_inZone = QList<QList<int>>(m_zones.size());
    for (int i = 0; i < map.nodes.size() && !m_zones.isEmpty(); ++i) {
        // the zones cover every distance: the last one that does not begin behind the contact has it
        const quint32 at = firstBits(map.nodes.at(i).place);
        const auto next = std::upper_bound(m_zones.cbegin(), m_zones.cend(), at, [](quint32 v, const km::Zone &z) { return v < z.prefix; });
        m_inZone[qMax<qsizetype>(0, next - m_zones.cbegin() - 1)] << i;
    }
    for (QList<int> &l : m_inZone)
        std::stable_sort(l.begin(), l.end(), [&](int a, int b) { return ageOf(map.nodes.at(a)) < ageOf(map.nodes.at(b)); });
    m_tablePane->setCaption(tr("Routing table: %n zone(s), one column each", nullptr, int(m_zones.size())));
    //: Networks page, Kad, over the list of lookups. %n: how many run now
    m_runsPane->setCaption(tr("Lookups of this computer (%n running)", nullptr, f ? f->lookups : 0));
    setHint(m_table, m_zones.isEmpty() ? tr("No contacts yet.") : QString());
    // [maps-618] a waiting search the user chose becomes its lookup when that starts: a run of another id with the same
    // target. The choice follows it (one search, not two)
    QString follow;
    if (const int row = m_runModel->rowOf(m_chosen); row >= 0 && isWaiting(m_runModel->runs().at(row))) {
        const MapRun &was = m_runModel->runs().at(row);
        const auto has = [&map](const QString &id) { return std::any_of(map.runs.cbegin(), map.runs.cend(), [&id](const MapRun &r) { return r.id == id; }); };
        if (!has(was.id))
            for (const MapRun &r : map.runs)
                if (!isWaiting(r) && r.target == was.target && m_runModel->rowOf(r.id) < 0) {
                    follow = r.id;
                    break;
                }
    }
    m_runModel->setRuns(map.runs);
    if (!follow.isEmpty()) {
        m_chosen = follow;
        const QModelIndex vi = m_runs->mapFromSource(m_runModel->index(m_runModel->rowOf(follow), 0));
        m_runs->selectionModel()->setCurrentIndex(vi, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    }
    showRun();
}

// what the user clicked, else the newest search with a path, else the newest lookup with one
const MapRun *KadView::shownRun() const
{
    const MapRun *best = nullptr;
    for (const MapRun &r : map().runs) {
        if (r.id == m_chosen) return &r;
        if (r.steps.isEmpty()) continue;
        if (!best || (kindOf(*best) != km::RunKind::Search && kindOf(r) == km::RunKind::Search)) best = &r;
    }
    return best;
}

// the caption, legend and hint of the path for the lookup it shows
void KadView::showRun()
{
    const MapRun *r = shownRun();
    const km::RunKind kind = r ? kindOf(*r) : km::RunKind::None;
    const QString what = !r ? QString() : kind == km::RunKind::Search ? QStringLiteral("\"%1\"").arg(subjectOf(*r)) : subjectOf(*r);
    m_pathPane->setCaption(!r ? tr("The path of a lookup")
                           //: Networks page, Kad, over a picture. %1: the kind ("Search")
                           : what.isEmpty() ? tr("%1: bits shared with the target, over time").arg(kindWord(kind))
                                            //: Networks page, Kad, over a picture. %1: the kind ("Search"); %2: what it looks for
                                            : tr("%1 %2: bits shared with the target, over time").arg(kindWord(kind), what));
    QList<LegendEntry> legend{legendEntry(lookOf(km::StepState::Answered), tr("answered"))};
    if (!r || !looksAround(kind)) {
        //: Networks page, Kad, the legend of a lookup: nodes that gave results / that stored our entry
        const QString gave = r && publishes(kind) ? tr("stored it") : r && kind == km::RunKind::FindBuddy ? tr("made an offer") : tr("gave results");
        legend << legendEntry(lookOf(km::StepState::GaveResults), gave);
    }
    legend << legendEntry(lookOf(km::StepState::Asked), words::waiting()) << legendEntry(lookOf(km::StepState::Silent), words::noAnswer())
           //: Networks page, Kad, the legend of a lookup: a node another one named, which was not asked
           << legendEntry(lookOf(km::StepState::HeardOf), tr("only named"));
    m_pathPane->setLegend(legend);
    setHint(m_path, !r ? words::searchHint()
                    //: Networks page, Kad, in place of the path of a search that has not started yet
                    : isWaiting(*r) ? tr("This search waits for its turn: a lookup of the same word runs, or 64 lookups run at once. Its path begins when its lookup starts.")
                    : r->steps.isEmpty() ? tr("The path of this lookup was not recorded: it began before this page was opened.") : QString());
}

QString KadView::headerWords(const NetworkMap &map) const
{
    QStringList l;
    const km::Figures *f = map.detail.get<km::Figures>();
    const qint64 users = f ? f->users : 0, stored = f ? f->stored : 0;
    //: Networks page, Kad: an estimate. %1: a number
    if (users > 0) l << tr("about %1 users").arg(fmt::number(users));
    //: Networks page, Kad: what this computer keeps for the others of the network. %1: a number
    if (stored > 0) l << tr("stores %1 entries").arg(fmt::number(stored));
    //: Networks page, Kad: some contacts are not in the list. %1: how many are; %n: how many there are
    if (map.nodesLeftOut > 0)
        l << tr("%1 of %n contact(s) listed", nullptr, int(map.nodes.size()) + map.nodesLeftOut).arg(fmt::number(map.nodes.size()));
    return words::listOf(l);
}

void KadView::extendMenu(QMenu *menu, const QList<NetRow> &rows)
{
    addCopyId(menu, rows, [](const NetRow &r) { return kadOf(r) ? kadOf(r)->idHex.toUpper() : QString(); });
}

// ---------------------------------------------------------------------------------- the routing table
// Above, the tree: each line down is one more bit shared with our ID, the way to our own zone is marked. Below, the
// contacts of each zone, one on the other, the longest known at the bottom.
void KadView::paintTable(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    if (m_zones.isEmpty()) return;             // the hint says it
    const TableLayout t = tableLayout(r, QFontMetrics(p.font()));
    if (t.rows < 1) return;                    // [kadfit-618] lower than a line: no room for a picture
    drawTableFrame(p, r, t);
    drawZones(p, t, hits);
    drawTree(p, r, t);
}

KadView::TableLayout KadView::tableLayout(const QRect &r, const QFontMetrics &fm) const
{
    TableLayout t;
    const int n = int(m_zones.size()), line = uiLine();
    t.left = r.left() + S(6) + fm.horizontalAdvance(QStringLiteral("00")) + S(4);
    t.wide = double(r.right() - S(4) - t.left) / n;
    const int foot = fm.height() + S(2);
    t.pitch = qMax(2 * line, qMin(qMin(int(t.wide), S(11)), (r.height() - foot - S(6)) * 3 / 5 / kRoom));
    // [kadfit-618] in a canvas too low for that (a window under about 480 px of the design high) nothing goes above the
    // canvas, as in the other maps the picture takes the room there is: the pitch it has room for, down to a cell of one
    // line over a gap of one pixel; then without the line of words under it; then only the rows it has room for, from
    // the bottom, under a "...". Lower than a line of text: no picture
    const int least = line + 1, top = r.top();
    t.words = r.bottom() - foot - top >= kRoom * least;
    t.bottom = r.bottom() - (t.words ? foot : line);
    const int wanted = t.pitch;
    t.pitch = qMax(least, qMin(t.pitch, (t.bottom - top) / kRoom));
    t.rows = r.height() < fm.height() ? 0 : qMin(kRoom, (t.bottom - top) / t.pitch);
    t.cell = qMax(line, qMin(int(t.wide), S(11)) - line);
    t.tall = t.pitch - qMin(line, t.pitch - line);      // a gap of one line, or of what is left below two lines
    t.top = t.bottom - t.rows * t.pitch;
    t.squeezed = t.pitch < wanted || !t.words || t.rows < kRoom;
    return t;
}

// the numbers at the left, the words under it, the lines of a full and a half full zone
void KadView::drawTableFrame(QPainter &p, const QRect &r, const TableLayout &t) const
{
    const QFontMetrics fm(p.font());
    const QColor text = color(colors::GraphText);
    p.setPen(text);
    // [kadfit-618] the numbers inside the canvas; in a squeezed table the "0" only where it does not meet the upper one,
    // and over fewer rows than kRoom the upper one is a "...": the column goes on above
    const int numbersWide = t.left - S(4) - r.left();
    const QRect upper(r.left(), qBound(r.top(), t.top - fm.height() / 2 + S(2), r.bottom() + 1 - fm.height()), numbersWide, fm.height());
    const QRect lower(r.left(), qMin(t.bottom - fm.height() + S(2), r.bottom() + 1 - fm.height()), numbersWide, fm.height());
    draw::text(&p, upper, Qt::AlignRight, t.rows < kRoom ? QStringLiteral("...") : QString::number(kRoom));
    if (!t.squeezed || !lower.intersects(upper)) draw::text(&p, lower, Qt::AlignRight, QStringLiteral("0"));
    if (t.words) {
        //: Networks page, Kad, under the routing table: its left end (the arrow points to the left)
        const QString nearEnd = tr("< nearest to your ID");
        //: Networks page, Kad, under the routing table: its right end (the arrow points to the right)
        const QString farEnd = tr("the far half of the network >");
        const QRect under(t.left, t.bottom + S(1), r.right() - S(4) - t.left, fm.height());
        p.setPen(color(colors::MapYou));
        draw::text(&p, under, Qt::AlignLeft, fmt::elide(nearEnd, fm, under.width()));
        p.setPen(text);
        if (fm.horizontalAdvance(nearEnd) + S(20) + fm.horizontalAdvance(farEnd) <= under.width()) draw::text(&p, under, Qt::AlignRight, farEnd);
    }
    p.setPen(QPen(mapdraw::gridColor(), uiLine()));   // a full zone reaches the upper line
    for (const int have : {0, kRoom / 2, kRoom})
        if (have <= t.rows) p.drawLine(t.left, t.bottom - have * t.pitch, r.right() - S(4), t.bottom - have * t.pitch);
}

// each zone a column: its contacts from the bottom, each a row of the list; over the limit of the map only their looks
void KadView::drawZones(QPainter &p, const TableLayout &t, QList<MapHit> &hits) const
{
    const QList<MapNode> &nodes = map().nodes;
    for (int i = 0; i < m_zones.size(); ++i) {
        const km::Zone &z = m_zones.at(i);
        hits << MapHit{QString(), QRectF(t.left + i * t.wide, t.top, t.wide, t.bottom - t.top), QString(), [z] { return zoneTip(z); }, {}};
        const int x = t.columnX(i);
        int k = 0;
        const auto place = [&] { return QRectF(x, t.bottom - (++k) * t.pitch, t.cell, t.tall); };
        // the zone's own numbers are complete; contacts beyond the limit of the map have a dot and no row
        // [maps-3] a folded zone can have more than kRoom: the column shows kRoom, the zone's tool tip the number
        const QList<int> &in = m_inZone.at(i);
        if (in.size() == z.count()) {
            for (const int at : in) {
                if (k >= t.rows) break;
                const MapNode &n = nodes.at(at);
                mapdraw::cell(&p, hits, place(), lookOf(ageOf(n)), n.id, [n] { return contactTip(n); });
            }
        } else {
            for (int age = 0; age < km::kAges; ++age)
                for (int c = 0; c < z.contacts[age] && k < t.rows; ++c) mapdraw::cell(&p, hits, place(), lookOf(km::Age(age)));
        }
    }
}

// the tree, when there is room for it: the branch with our own ID in the colour of "you"
void KadView::drawTree(QPainter &p, const QRect &r, const TableLayout &t) const
{
    const QFontMetrics fm(p.font());
    const int treeTop = r.top() + S(6), treeBottom = t.top - S(5);
    if (treeBottom - treeTop < S(24)) return;
    int deepest = 1;
    for (const km::Zone &z : m_zones) deepest = qMax(deepest, z.level);
    const auto levelY = [&](int level) { return treeTop + (treeBottom - treeTop) * level / deepest; };
    const int step = mapdraw::labelStep(deepest, treeBottom - treeTop, fm.height());
    p.setPen(color(colors::GraphText));
    for (int l = 0; l <= deepest; l += step)
        draw::text(&p, QRect(r.left(), levelY(l) - fm.height() / 2, t.left - S(4) - r.left(), fm.height()), Qt::AlignRight, QString::number(l));
    const QPen other(color(colors::MapIdle), uiLine()), ownPen(color(colors::MapYou), uiLine());
    // the middle of the zones [from, to), which share `level` bits; the branch that has our own ID is drawn last
    const std::function<int(int, int, int)> branch = [&](int from, int to, int level) -> int {
        if (to - from == 1 && m_zones.at(from).level <= level) return t.columnX(from) + t.cell / 2;
        if (level >= 32) return t.columnX(from) + t.cell / 2;
        int mid = from;
        while (mid < to && !(m_zones.at(mid).prefix >> (31 - level) & 1)) ++mid;
        if (mid == from || mid == to) return branch(from, to, level + 1);   // never in a real table
        const int right = branch(mid, to, level + 1), leftX = branch(from, mid, level + 1), x = (leftX + right) / 2;
        const int y = levelY(level), y1 = levelY(level + 1);
        p.setPen(other);
        p.drawLine(x, y, right, y);
        p.drawLine(right, y, right, y1);
        p.setPen(from == 0 ? ownPen : other);
        p.drawLine(leftX, y, x, y);
        p.drawLine(leftX, y, leftX, y1);
        return x;
    };
    branch(0, int(m_zones.size()), 0);
}

// ------------------------------------------------------------------------------- the path of a lookup
// Across: time; up: bits shared with the target. A node stands where it answered (else where it was asked, else where it
// was named), with a line from the node that named it.
qint64 whenOf(const MapStep &s, const MapRun &run) { return qMax<qint64>(0, (s.answered ? s.answered : s.asked ? s.asked : s.heardOf) - run.started); }

void KadView::paintPath(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const MapRun *run = shownRun();
    if (!run || isWaiting(*run)) return;   // [maps-618] nothing asked yet: the hint says why
    const QFontMetrics fm(p.font());
    const km::RunKind kind = kindOf(*run);
    const km::Figures *f = map().detail.get<km::Figures>();
    const int reach = f && !looksAround(kind) ? f->reachBits : 0;
    PathScale s;
    if (reach > 0) s.mostBits = qMax<double>(s.mostBits, reach + 2);
    for (const MapStep &step : run->steps) {
        s.lastMs = qMax(s.lastMs, whenOf(step, *run));
        s.mostBits = qMax(s.mostBits, std::ceil(heightOf(step.place)) + 1);
    }
    const int left = r.left() + S(6) + fm.horizontalAdvance(QStringLiteral("00")) + S(6);
    s.plot = QRect(left, r.top() + S(8), r.right() - S(12) - left, r.height() - S(8) - fm.height() - S(6));
    if (s.plot.width() < S(20) || s.plot.height() < S(16)) return;
    s.pad = S(4);                              // half the largest dot (S(7)), and a little
    drawPathAxes(p, r, s);
    if (reach > 0) drawReach(p, *run, s, reach);
    drawSteps(p, *run, s, hits);
    if (run->stepsLeftOut > 0) {
        p.setPen(color(colors::GraphText));
        draw::text(&p, QRect(s.plot.left(), s.plot.top(), s.plot.width(), fm.height()), Qt::AlignLeft, tr("%n more node(s) not shown", nullptr, run->stepsLeftOut));
    }
}

void KadView::drawPathAxes(QPainter &p, const QRect &r, const PathScale &s) const
{
    const QFontMetrics fm(p.font());
    const QColor text = color(colors::GraphText);
    const int step = mapdraw::labelStep(s.mostBits, s.plot.height(), fm.height() + S(4));
    for (int b = 0; b <= s.mostBits; b += step) {
        const int y = int(s.at(0, b).y());
        p.setPen(QPen(mapdraw::gridColor(), uiLine()));
        p.drawLine(s.plot.left(), y, s.plot.right(), y);
        p.setPen(text);
        draw::text(&p, QRect(r.left(), y - fm.height() / 2, s.plot.left() - S(6) - r.left(), fm.height()), Qt::AlignRight, QString::number(b));
    }
    const qint64 every = mapdraw::timeStepMs(s.lastMs, s.plot.width(), S(50));
    p.setPen(text);
    for (qint64 ms = 0; ms <= s.lastMs; ms += every) {
        const QString label = mapdraw::secondsLabel(ms, every);
        const int w = fm.horizontalAdvance(label) + S(2);
        draw::text(&p, QRect(qBound(r.left(), int(s.at(ms, 0).x()) - w / 2, r.right() - w), s.plot.bottom() + S(4), w, fm.height()), Qt::AlignHCenter, label);
    }
}

// the dashed line from where on a node is close enough, with its words under it where the fewest dots are
void KadView::drawReach(QPainter &p, const MapRun &run, const PathScale &s, int reach) const
{
    const QFontMetrics fm(p.font());
    const km::RunKind kind = kindOf(run);
    const int y = int(s.at(0, reach).y());
    p.setPen(QPen(color(colors::GraphText), uiLine(), Qt::DashLine));
    p.drawLine(s.plot.left(), y, s.plot.right(), y);
    const QString words = publishes(kind) ? tr("above: close enough to store it")
                        : kind == km::RunKind::FindBuddy ? tr("above: close enough to be asked") : tr("above: close enough to be asked for results");
    const QString shown = fmt::elide(words, fm, s.plot.width());
    const int w = qMin(s.plot.width(), fm.horizontalAdvance(shown) + S(2));
    QRect best;
    int fewest = -1;
    for (int k = 4; k >= 0; --k) {
        const QRect a(s.plot.left() + (s.plot.width() - w) * k / 4, y + S(1), w, fm.height());
        const QRectF around = QRectF(a).adjusted(-S(4), -S(4), S(4), S(4));
        const int dots = int(std::count_if(run.steps.cbegin(), run.steps.cend(),
                                           [&](const MapStep &st) { return around.contains(s.at(whenOf(st, run), heightOf(st.place))); }));
        if (fewest < 0 || dots < fewest) {
            fewest = dots;
            best = a;
        }
    }
    p.setPen(color(colors::GraphText));
    draw::text(&p, best, Qt::AlignRight, shown);
}

// the lines, then the dots: what says most on top
void KadView::drawSteps(QPainter &p, const MapRun &run, const PathScale &s, QList<MapHit> &hits) const
{
    QHash<QString, int> first;
    for (int i = 0; i < run.steps.size(); ++i)
        if (!first.contains(run.steps.at(i).node)) first.insert(run.steps.at(i).node, i);
    const auto pointOf = [&](const MapStep &st) { return s.at(whenOf(st, run), heightOf(st.place)); };
    for (const MapStep &st : run.steps) {
        const int by = st.from.isEmpty() ? -1 : first.value(st.from, -1);
        if (by >= 0) mapdraw::line(&p, hits, pointOf(run.steps.at(by)), pointOf(st), lookOf(stateOf(st, now())), Qt::SolidLine, 0.55);
    }
    const km::RunKind kind = kindOf(run);
    for (const km::StepState state : {km::StepState::HeardOf, km::StepState::Silent, km::StepState::Asked, km::StepState::Answered,
                                      km::StepState::GaveResults}) {
        for (const MapStep &st : run.steps) {
            if (!st.detail.get<km::Step>() || stateOf(st, now()) != state) continue;
            mapdraw::node(&p, hits, st.node, pointOf(st), S(state == km::StepState::HeardOf ? 5 : 7), lookOf(state), [st, kind, at = now()] { return stepTip(st, kind, at); });
        }
    }
}
} // namespace

NetworkView *createKadView(NetworkTab *tab)
{
    return new KadView(tab);
}

} // namespace mx::ui
