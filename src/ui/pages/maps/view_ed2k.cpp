// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "eD2k" of the Networks page (docs/designs/network-maps/ed2k.md): the servers by answer time and users,
// the user's files on the server we are logged in to, and what each server brought for the last search.
// [maps-3] On the common base (network_view.h): panes, splitters, sentences, the clock and the colours come from there;
// what is left here is what only eD2k has.
#include "ui/pages/maps/network_view.h"

#include <QtCore/QDateTime>
#include <QtCore/QLocale>
#include <QtGui/QPainter>

#include <algorithm>
#include <climits>
#include <cmath>

#include "mx/maps/ed2k_map.h"
#include "mx/settings_keys.h"
#include "mx/typed_text.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/draw.h"
#include "ui/kit/format.h"
#include "ui/kit/plain_text.h"
#include "ui/kit/scale.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/networks/network_tab.h"

namespace mx::ui {

namespace {
namespace em = ed2kmap;
namespace colors = keys::colors;
using mapdraw::Look;
using mapdraw::Shape;

// claims of servers: more than this is drawn as this (the tool tip has the number)
constexpr qint64 kMostUsers = 10'000'000, kMostFiles = 1'000'000'000;
constexpr int kMostLabels = 60;      // labels that are tried: the largest servers

// [maps-2] the parts of eD2k (mx/maps/ed2k_map.h); a node or step without one reads as "not told"
const em::Node &serverOf(const MapNode &n) { return partOf<em::Node>(n.detail); }
const em::Step &stepOf(const MapStep &s) { return partOf<em::Step>(s.detail); }
em::ServerState stateOf(const MapNode &n) { return serverOf(n).state; }
bool lowId(const MapNode &n) { return serverOf(n).lowId; }
bool tcpOf(const MapStep &s) { return stepOf(s).overTcp; }

// a server's name on the map and in its tool tip: by the rule of eD2k that the list and the tree use (row_names.cpp: a
// server without a name is called by its address; under Hide Addresses no address, host or URL in a name)
QString named(const MapNode &n) { return ServerModel::nodeName(Net::ED2K, n); }

// ------------------------------------------------------------------------------------- states and words
// a server: filled while it answers, a square when it does not, an outline while it was not asked
Look lookOf(em::ServerState state)
{
    switch (state) {
    case em::ServerState::LoggedIn:
    case em::ServerState::Answers: return {colors::MapGood, Shape::Full};
    case em::ServerState::Connecting: return {colors::MapWaiting, Shape::Full};
    case em::ServerState::NoAnswer: return {colors::MapBad, Shape::Square};
    case em::ServerState::NotAsked: break;
    }
    return {colors::MapIdle, Shape::Ring};
}

// the second ring around the server we are logged in to: yellow when others cannot reach us through it (a LowID)
Look idRingOf(bool low) { return low ? Look{colors::MapWaiting, Shape::Ring} : Look{colors::MapGood, Shape::Ring}; }

// a bar of what a server brought: the one we are logged in to was asked over TCP, the others over UDP
Look transportOf(bool tcp) { return tcp ? Look{colors::MapGood, Shape::Square} : Look{colors::MapKnown, Shape::Square}; }

// the squares of the user's files
enum class Offer { Offered, Waiting, NotPossible };
Look lookOf(Offer o)
{
    switch (o) {
    case Offer::Offered: return {colors::MapGood, Shape::Square};
    case Offer::Waiting: return {colors::MapWaiting, Shape::Square};
    case Offer::NotPossible: break;
    }
    return {colors::MapIdle, Shape::Square};
}

QString transportWords(bool tcp) { return tcp ? MapWords::tr("logged in (TCP)") : MapWords::tr("asked over UDP"); }

QString canText(const NetRow &r)
{
    const em::Node &d = serverOf(r.node);
    QStringList l;
    //: what an eD2k server can do: connections that are scrambled against filtering
    if (d.obfuscation) l << MapWords::tr("obfuscation");
    if (d.largeFiles) l << MapWords::tr("over 4 GB");
    if (d.compression) l << MapWords::tr("compression");
    return words::listOf(l);
}

// ------------------------------------------------------------------------------------------------ the view
class Ed2kView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    using NetworkView::NetworkView;

    QList<RowColumn> columns() const override;
    QWidget *createPanes(QWidget *parent) override;
    void showMap(const NetworkMap &map, const MapHistory &) override;
    QString headerWords(const NetworkMap &map) const override;

private:
    // the scales of the servers' picture (paintServers): answer time across, users up, both logarithmic
    struct ServerScale {
        QRect plot;
        QRectF in;                             // the plot less half the largest dot: every dot stays inside
        double xLo = 0, xHi = 1, yLo = 0, yHi = 1;
        int fast = 20, slow = 500;             // ms at the left and right end
        int axisW = 0, columnW = 0, silentAt = 0, unmeasuredAt = 0, columnsAt = 0;
        bool silent = false, unmeasured = false;
        double most = 0, least = 0;            // the largest and the smallest dot
        qint64 mostFiles = 1;
        double x(int ms) const { return in.left() + (std::log10(double(qMax(1, ms))) - xLo) / (xHi - xLo) * in.width(); }
        double y(qint64 users) const { return in.bottom() - (std::log10(double(qMin(users, kMostUsers))) - yLo) / (yHi - yLo) * in.height(); }
    };
    // one row of what the last search found (paintFound)
    struct FoundRow {
        MapStep step;
        QString name, words;
        bool tcp = false, dim = false;
    };

    QString stateWords(const MapNode &n) const;
    QString stateText(const NetRow &r) const;
    QString nodeTip(const MapNode &n) const;
    QString foundTip(const FoundRow &w, bool ended) const;
    QString filesText(bool everything) const;
    const em::Figures &figures() const { return partOf<em::Figures>(map().detail); }
    void showLegend();

    void paintServers(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    bool serverScale(const QRect &r, const QFontMetrics &fm, ServerScale &s) const;
    void drawServerAxes(QPainter &p, const QRect &r, const ServerScale &s) const;
    void drawServers(QPainter &p, const QRect &r, const ServerScale &s, QList<MapHit> &hits) const;

    void paintFiles(QPainter &p, const QRect &r, QList<MapHit> &hits) const;

    QList<FoundRow> foundRows(const MapRun &run) const;
    void paintFound(QPainter &p, const QRect &r, QList<MapHit> &hits) const;

    MapCanvas *m_servers = nullptr, *m_files = nullptr, *m_found = nullptr;
    MapPane *m_serversPane = nullptr, *m_foundPane = nullptr;
};

// ------------------------------------------------------------------------------------------ the list

QString Ed2kView::stateWords(const MapNode &n) const
{
    const em::Node &d = serverOf(n);
    switch (d.state) {
    case em::ServerState::LoggedIn: {
        const qint64 s = mapclock::ageSeconds(now(), d.loggedInSince);
        const bool low = lowId(n);
        if (s < 60) return low ? tr("Logged in, LowID") : tr("Logged in, HighID");
        //: the eD2k server we are logged in to. %1: a time, "3 h 12 min"
        return (low ? tr("Logged in for %1, LowID") : tr("Logged in for %1, HighID")).arg(durationText(d.loggedInSince));
    }
    case em::ServerState::Connecting: return tr("Connecting...");
    case em::ServerState::Answers:
        //: Networks page, eD2k: the state of a server that is not ours and answers our questions ("it answers"); not a count
        return tr("Answers", "state of a server");
    case em::ServerState::NoAnswer: return coreText(MX_TT("No answer"));
    case em::ServerState::NotAsked: break;
    }
    return tr("Not asked yet");
}

// what went wrong at the last login and the server's own words stay where the list always had them
QString Ed2kView::stateText(const NetRow &r) const
{
    if (!r.hasNode) return r.hasServer ? ServerModel::serverStatusText(r.server) : QString();
    const QString words = stateWords(r.node);
    if (!r.hasServer || stateOf(r.node) == em::ServerState::LoggedIn || stateOf(r.node) == em::ServerState::Connecting) return words;
    const QString more = ServerModel::serverStatusText(r.server);
    return more.isEmpty() ? words : words::colon(words, more);
}

QList<RowColumn> Ed2kView::columns() const
{
    // [maps-3] a row that has a server keeps the list's state colours (as released) while it is logged in or connecting; a
    // server only of the map (no row of the list behind it) has the colour of its state. [maps-618] B2 so has a server
    // of the list that is not logged in: one that answers is in the map's colour of "answers", not in the red of a
    // server that is down
    const ColumnList::Color rowColor = [](const NetRow &r) {
        if (!r.hasNode || (r.hasServer && (r.server.state == ConnState::Connected || r.server.state == ConnState::Connecting))) return QColor();
        return lookOf(stateOf(r.node)).color();
    };
    RowColumn name = columns::name(140);   // ServerModel::rowName: the rule of eD2k (row_names.cpp)
    RowColumn state = columns::state(200);
    state.text = [this](const NetRow &r) { return stateText(r); };
    QList<RowColumn> l{name, columns::address(130), state};
    for (RowColumn &c : l) c.color = rowColor;

    ColumnList more(rowColor);
    const auto pingOf = [](const NetRow &r) { return qint64(r.hasNode ? serverOf(r.node).statusAnswerMs : r.server.pingMs); };
    more.add(tr("Ping"), 50, [pingOf](const NetRow &r) { return pingOf(r) < 0 ? QString() : words::ms(pingOf(r)); })
        .right()
        .sortBy([pingOf](const NetRow &r) { return QVariant(pingOf(r)); });
    const auto count = [](qint64 (*of)(const NetRow &)) { return [of](const NetRow &r) { return of(r) < 0 ? QString() : fmt::number(of(r)); }; };
    const auto sortOf = [](qint64 (*of)(const NetRow &)) { return [of](const NetRow &r) { return QVariant(of(r)); }; };
    qint64 (*users)(const NetRow &) = [](const NetRow &r) { return r.hasNode ? serverOf(r.node).users : r.server.users; };
    qint64 (*files)(const NetRow &) = [](const NetRow &r) { return r.hasNode ? serverOf(r.node).files : r.server.files; };
    more.add(tr("Users"), 65, count(users)).right().sortBy(sortOf(users));
    more.add(tr("Files"), 80, count(files)).right().sortBy(sortOf(files));
    more.add(tr("Last Answer"), 80, [this](const NetRow &r) { return r.hasNode ? ageText(serverOf(r.node).lastStatusAnswer) : QString(); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(r.hasNode ? serverOf(r.node).lastStatusAnswer : qint64(0)); });
    //: a column: what the server can do ("obfuscation, over 4 GB")
    more.add(tr("Features"), 150, &canText);
    return l + more.list();
}

// ----------------------------------------------------------------------------------------- the panes

QWidget *Ed2kView::createPanes(QWidget *parent)
{
    QSplitter *across = addSplitter(Qt::Horizontal, parent, QStringLiteral("panes"), {620, 380});
    m_servers = addCanvas(QStringLiteral("servers"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { paintServers(p, r, h); });
    m_serversPane = addPane(across, m_servers, tr("Servers by answer time and users (size = files)"));
    QSplitter *right = addSplitter(Qt::Vertical, across, QStringLiteral("panesRight"), {120, 180});
    m_files = addCanvas(QStringLiteral("files"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { paintFiles(p, r, h); }, NoRows);
    addPane(right, m_files, tr("Your files on this server"))
        ->setLegend({legendEntry(lookOf(Offer::Offered), tr("offered")), legendEntry(lookOf(Offer::Waiting), words::waiting()),
                     legendEntry(lookOf(Offer::NotPossible), tr("not possible"))});
    m_found = addCanvas(QStringLiteral("found"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { paintFound(p, r, h); });
    m_foundPane = addPane(right, m_found, tr("Found for the last search"));
    m_foundPane->setLegend({legendEntry(transportOf(true), transportWords(true)), legendEntry(transportOf(false), transportWords(false))});
    showMap({}, {});
    return across;
}

// the legend of the servers: the ring of the server we are logged in to as it is drawn, "waiting" only while one is
void Ed2kView::showLegend()
{
    bool low = false, connecting = false;
    for (const MapNode &n : map().nodes) {
        if (stateOf(n) == em::ServerState::LoggedIn) low = lowId(n);
        connecting = connecting || stateOf(n) == em::ServerState::Connecting;
    }
    QList<LegendEntry> l{legendEntry(idRingOf(low), tr("logged in")), legendEntry(lookOf(em::ServerState::Answers), tr("answers"))};
    if (connecting) l << legendEntry(lookOf(em::ServerState::Connecting), words::waiting());
    l << legendEntry(lookOf(em::ServerState::NoAnswer), words::noAnswer()) << legendEntry(lookOf(em::ServerState::NotAsked), tr("not asked yet"));
    m_serversPane->setLegend(l);
}

void Ed2kView::showMap(const NetworkMap &map, const MapHistory &)
{
    const MapRun run = map.runs.value(0);
    if (map.runs.isEmpty()) {
        m_foundPane->setCaption(tr("Found for the last search"));
    } else {
        //: eD2k map, above the bars. %1: the words of the user's last search
        m_foundPane->setCaption(tr("Found for \"%1\"").arg(run.subject));
    }
    showLegend();
    const em::Figures &f = figures();
    const qint64 all = qint64(f.offered) + f.waiting + f.overLimit + f.tooLarge;
    setHint(m_servers, map.nodes.isEmpty() ? tr("The list of servers is empty.") : QString());
    setHint(m_files, !f.loggedIn ? tr("Not logged in to a server: your files are offered after the login.")
                     : all == 0                       ? tr("You share no files that eD2k could offer.")
                                                      : QString());
    setHint(m_found, map.runs.isEmpty() ? words::searchHint()
                     : run.steps.isEmpty() ? (run.ended ? tr("No server was asked.") : tr("Waiting for a server..."))
                                           : QString());
}

QString Ed2kView::headerWords(const NetworkMap &map) const
{
    int answer = 0;
    bool low = false;
    for (const MapNode &n : map.nodes) {
        answer += stateOf(n) == em::ServerState::Answers || stateOf(n) == em::ServerState::LoggedIn;
        low |= lowId(n);
    }
    QStringList l;
    if (low) l << tr("others cannot reach you directly");
    const int all = int(map.nodes.size()) + map.nodesLeftOut;
    //: after the state of eD2k. %1: servers that answer, %n: all servers of the list
    if (all) l << tr("%1 of %n server(s) answer", nullptr, all).arg(fmt::number(answer));
    if (map.nodesLeftOut) l << words::shownOf(map.nodes.size(), all);
    return words::listOf(l);
}

// --------------------------------------------------------------------- 1: answer time across, users up

// made when the mouse rests on a server (MapHit::makeTip), from a copy of it
QString Ed2kView::nodeTip(const MapNode &n) const
{
    QStringList l;
    const QString name = named(n), address = shownAddress(n.address);
    l << (name == address ? name : words::comma(name, address));
    const ServerModel *model = tab()->model();
    const QModelIndex at = model->indexOf(n.id);
    const NetRow *row = at.isValid() ? &model->rows().at(at.row()) : nullptr;
    l << (row && row->hasServer ? stateText(NetRow{n.id, true, true, row->server, n}) : stateWords(n));
    const em::Node &d = serverOf(n);
    //: a server's tool tip; the time is that of its answer to our question over UDP. %2: "9 min 12 s ago"
    if (d.statusAnswerMs >= 0) l << tr("Answer time: %1 ms, measured %2").arg(fmt::number(d.statusAnswerMs), ageText(d.lastStatusAnswer));
    else l << tr("Answer time: not measured");
    const qint64 users = d.users, low = d.lowIdUsers, soft = d.softFiles, hard = d.hardFiles;
    // [maps-3] two counted nouns: each its own plural
    const auto said = [](qint64 v) { return v < 0 ? QStringLiteral("?") : fmt::number(v); };
    if (users >= 0 || d.files >= 0)
        //: numbers a server claims about itself. %1: a number, or "?" when it does not say
        l << words::comma(tr("It says it has %1 user(s)", nullptr, words::plural(users)).arg(said(users)), tr("%1 file(s)", nullptr, words::plural(d.files)).arg(said(d.files)));
    if (low >= 0) l << tr("Users with a LowID: %1").arg(fmt::number(low));
    if (soft > 0 || hard > 0) l << tr("Most files of one user: %1").arg(fmt::number(soft > 0 && hard > 0 ? qMin(soft, hard) : qMax(soft, hard)));
    if (d.failedLogins > 0) l << tr("Failed logins in a row: %1").arg(fmt::number(d.failedLogins));
    if (!d.version.isEmpty()) l << tr("Version: %1").arg(withoutAddressesInProgram(d.version, {n.address}));   // the server's words
    if (d.fake) l << tr("It looks like one of the known fake servers.");
    return l.join(QLatin1Char('\n'));
}

void Ed2kView::paintServers(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    ServerScale s;
    if (!serverScale(r, QFontMetrics(p.font()), s)) return;
    drawServerAxes(p, r, s);
    drawServers(p, r, s, hits);
}

bool Ed2kView::serverScale(const QRect &r, const QFontMetrics &fm, ServerScale &s) const
{
    qint64 mostUsers = 1000, leastUsers = 1000;
    for (const MapNode &n : map().nodes) {
        const em::Node &d = serverOf(n);
        if (d.users > 0) {
            mostUsers = qMax(mostUsers, qMin(d.users, kMostUsers));
            leastUsers = qMin(leastUsers, d.users);
        }
        s.mostFiles = qMax(s.mostFiles, qMin(d.files, kMostFiles));
        if (d.statusAnswerMs >= 0) {
            s.slow = qMax(s.slow, d.statusAnswerMs);
            s.fast = qMin(s.fast, qMax(1, d.statusAnswerMs));
        } else {
            (d.state == em::ServerState::NoAnswer ? s.silent : s.unmeasured) = true;
        }
    }
    const auto decade = [](double v, bool up) { const double l = std::log10(v); return up ? std::ceil(l - 1e-9) : std::floor(l + 1e-9); };
    s.yLo = decade(double(leastUsers), false);
    s.yHi = qMax(s.yLo + 1, decade(double(mostUsers), true));
    s.xLo = std::log10(double(s.fast));
    s.xHi = std::log10(double(s.slow));
    // the servers without an answer time stand in columns at the right: those that do not answer, those not measured
    s.columnW = qMin(r.width() / 5, qMax(fm.horizontalAdvance(words::noAnswer()), fm.horizontalAdvance(tr("not measured"))) + S(16));
    s.columnsAt = r.right() - (int(s.silent) + int(s.unmeasured)) * s.columnW;
    s.silentAt = s.columnsAt;
    s.unmeasuredAt = s.columnsAt + (s.silent ? s.columnW : 0);
    s.axisW = fm.horizontalAdvance(fmt::number(qint64(std::pow(10, s.yHi)))) + S(8);
    s.plot = QRect(QPoint(r.left() + s.axisW, r.top() + fm.height() + S(4)), QPoint(s.columnsAt - S(4), r.bottom() - fm.height() - S(4)));
    if (s.plot.width() < S(30) || s.plot.height() < S(20)) return false;
    s.most = qBound(double(S(8)), s.plot.height() / 6.0, double(S(44)));
    s.least = S(6);
    s.in = QRectF(s.plot).adjusted(s.most / 2, s.most / 2, -s.most / 2, -s.most / 2);
    return true;
}

void Ed2kView::drawServerAxes(QPainter &p, const QRect &r, const ServerScale &s) const
{
    const QFontMetrics fm(p.font());
    const QColor grid = mapdraw::gridColor(), text = color(colors::GraphText);
    mapdraw::Spacer up(fm.height() + S(4), true);
    for (int e = int(s.yLo); e <= int(s.yHi); ++e) {
        const qint64 users = qint64(std::pow(10, e) + 0.5);
        const double y = s.y(users);
        if (!up.fits(y, 0)) continue;
        p.setPen(QPen(grid, uiLine()));
        p.drawLine(QPointF(s.plot.left(), y), QPointF(s.plot.right(), y));
        p.setPen(text);
        draw::text(&p, QRect(r.left(), int(y) - fm.height() / 2, s.axisW - S(4), fm.height()), Qt::AlignRight, fmt::number(users));
    }
    const int underY = s.plot.bottom() + S(2);
    double lastX = -1e9;
    for (int mag = 1; mag <= 1000000; mag *= 10) {
        for (int k : {1, 2, 5}) {
            const int ms = mag * k;
            if (ms < s.fast || ms > s.slow) continue;
            const QString label = words::ms(ms);
            const int w = fm.horizontalAdvance(label) + S(2);
            const double x = s.x(ms);
            if (x - w / 2.0 < lastX + S(6) || x + w / 2.0 > s.columnsAt) continue;
            lastX = x + w / 2.0;
            p.setPen(QPen(grid, uiLine()));
            p.drawLine(QPointF(x, s.plot.top()), QPointF(x, s.plot.bottom()));
            p.setPen(text);
            draw::text(&p, QRect(int(x) - w / 2, underY, w, fm.height()), Qt::AlignHCenter, label);
        }
    }
    p.setPen(text);
    //: the upward axis of the servers' picture
    draw::text(&p, QRect(r.left() + S(4), r.top() + S(1), r.width() / 2, fm.height()), Qt::AlignLeft, tr("users"));
    const auto column = [&](int x, const QString &words, const QColor &c) {
        p.setPen(QPen(grid, uiLine(), Qt::DotLine));
        p.drawLine(x, r.top() + S(4), x, r.bottom() - S(4));
        p.setPen(c);
        draw::text(&p, QRect(x + S(2), underY, s.columnW - S(4), fm.height()), Qt::AlignHCenter, fmt::elide(words, fm, s.columnW - S(4)));
    };
    if (s.silent) column(s.silentAt, words::noAnswer(), lookOf(em::ServerState::NoAnswer).color());
    if (s.unmeasured) column(s.unmeasuredAt, tr("not measured"), lookOf(em::ServerState::NotAsked).color());
}

void Ed2kView::drawServers(QPainter &p, const QRect &r, const ServerScale &s, QList<MapHit> &hits) const
{
    const QFontMetrics fm(p.font());
    // the largest first: a small dot stays visible on a large one
    QList<const MapNode *> nodes;
    nodes.reserve(map().nodes.size());
    for (const MapNode &n : map().nodes) nodes << &n;
    std::stable_sort(nodes.begin(), nodes.end(), [](const MapNode *a, const MapNode *b) { return serverOf(*a).files > serverOf(*b).files; });
    mapdraw::Labels labels(&p, r.adjusted(s.axisW, S(1), -S(1), -fm.height() - S(4)));
    struct Drawn { const MapNode *n; QRectF area; };
    QList<Drawn> drawn;
    drawn.reserve(nodes.size());
    for (const MapNode *n : std::as_const(nodes)) {
        const em::Node &d = serverOf(*n);
        const qint64 users = d.users;
        double x;
        if (d.statusAnswerMs >= 0) {
            x = s.x(d.statusAnswerMs);
        } else {
            // beside each other in their column: the place comes from the id, so it stays
            const double share = mapdraw::angleOf({}, n->id) / (2 * M_PI);
            const int at = d.state == em::ServerState::NoAnswer ? s.silentAt : s.unmeasuredAt;
            x = at + s.columnW / 2.0 + (share - 0.5) * qMax(0.0, s.columnW - s.most);
        }
        const QPointF at(x, users > 0 ? s.y(users) : s.in.bottom() + s.most / 2 - s.least / 2);   // users not known: on the ground
        const double size = mapdraw::sizeOf(d.files, s.mostFiles, s.least, s.most);
        QRectF a;
        if (d.state == em::ServerState::LoggedIn) a = mapdraw::mark(&p, hits, at, size + S(6), idRingOf(d.lowId));
        const QRectF dot = mapdraw::node(&p, hits, n->id, at, size, lookOf(d.state), [this, node = *n] { return nodeTip(node); });
        a = a.isNull() ? dot : a;
        labels.block(a);
        drawn << Drawn{n, a};
    }
    std::stable_partition(drawn.begin(), drawn.end(), [](const Drawn &d) { return stateOf(*d.n) == em::ServerState::LoggedIn; });
    const QColor text = color(colors::GraphText);
    for (int i = 0; i < qMin(int(drawn.size()), kMostLabels); ++i) {
        const MapNode &n = *drawn.at(i).n;
        const em::ServerState state = stateOf(n);
        labels.put(drawn.at(i).area, fmt::elide(named(n), fm, S(130)), state == em::ServerState::LoggedIn ? lookOf(state).color() : text);
    }
}

// ---------------------------------------------------------------------------- 2: the files on our server

QString Ed2kView::filesText(bool everything) const
{
    const em::Figures &f = figures();
    const qint64 offered = f.offered, waiting = f.waiting, over = f.overLimit, large = f.tooLarge;
    QStringList l;
    //: the user's shared files on the eD2k server
    l << tr("%1 offered").arg(fmt::number(offered));
    if (waiting > 0) {
        const qint64 per = qMax<qint64>(1, f.perPacket);
        const qint64 packets = (waiting + per - 1) / per;
        const int minutes = int(qMax<qint64>(1, packets * f.packetEveryMs / 60000));
        //: %1: files, %n: the minutes until the last of them is offered
        l << tr("%1 waiting (all offered in about %n minute(s))", nullptr, minutes).arg(fmt::number(waiting));
        if (everything) {
            //: %1: files
            QString packets = tr("One packet a minute with at most %1 file(s)", nullptr, words::plural(f.perPacket)).arg(fmt::number(f.perPacket));
            // [maps-3] the time of the next packet only when the plugin knows it (0: not told)
            if (f.nextPacket > 0)
                //: %1: a time of day
                packets = words::comma(packets, tr("the next at %1").arg(fmt::timeOfDay(f.nextPacket)));
            l << packets;
        }
    }
    if (over > 0) l << tr("%1 over the server's limit of %2 file(s)", nullptr, words::plural(f.limit)).arg(fmt::number(over), fmt::number(f.limit));
    if (large > 0) l << tr("%1 too large for this server").arg(fmt::number(large));
    if (everything && f.callbacks > 0)
        //: with a LowID the server passes on that somebody wants a file
        l << tr("Asked by the server to connect to somebody: %1 time(s) in this session", nullptr, words::plural(f.callbacks)).arg(fmt::number(f.callbacks));
    return l.join(everything ? QStringLiteral("\n") : QStringLiteral(", "));
}

void Ed2kView::paintFiles(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const QFontMetrics fm(p.font());
    const em::Figures &f = figures();
    const qint64 counts[] = {f.offered, f.waiting, qint64(f.overLimit) + f.tooLarge};
    const Offer kinds[] = {Offer::Offered, Offer::Waiting, Offer::NotPossible};
    const qint64 all = counts[0] + counts[1] + counts[2];
    if (all <= 0) return;
    const QRect in = r.adjusted(S(6), S(5), -S(6), -S(3));
    const int pitch = S(11), cell = S(9);
    const int across = qMax(1, in.width() / pitch);
    // the words under the squares: as many lines as they need, but the squares keep two rows
    const QString words = filesText(false);
    const auto linesFor = [&](qint64 each) {
        //: %1: a number. Under the squares that stand for the user's files
        return each > 1 ? QStringList{words, tr("One square = %1 file(s)", nullptr, int(qMin<qint64>(each, INT_MAX))).arg(fmt::number(each))}.join(QLatin1Char('\n')) : words;
    };
    const auto heightOf = [&](const QString &t) { return fm.boundingRect(QRect(0, 0, in.width(), 10000), Qt::TextWordWrap, t).height(); };
    qint64 each = 1;
    QString under = linesFor(1);
    int rows = qMax(1, (in.height() - heightOf(under) - S(4)) / pitch);
    // three squares are spare: a small group still gets one of its own
    for (int guard = 0; guard < 40 && (all + each - 1) / each + (each > 1 ? 3 : 0) > qint64(rows) * across; ++guard) {
        each = mapdraw::niceMax(each + 1);
        under = linesFor(each);
        rows = qMax(1, (in.height() - heightOf(under) - S(4)) / pitch);
    }
    int at = 0;
    for (int k = 0; k < 3; ++k) {
        const qint64 squares = counts[k] > 0 ? qMax<qint64>(1, (counts[k] + each / 2) / each) : 0;
        for (qint64 i = 0; i < squares && at < rows * across; ++i, ++at)
            mapdraw::cell(&p, hits, QRectF(in.left() + at % across * pitch, in.top() + at / across * pitch, cell, cell), lookOf(kinds[k]));
    }
    p.setPen(color(colors::GraphText));
    const int top = in.top() + ((at + across - 1) / across) * pitch + S(3);
    p.drawText(QRect(in.left(), top, in.width(), qMax(0, in.bottom() - top + 1)), Qt::AlignLeft | Qt::AlignBottom | Qt::TextWordWrap, under);
    hits << MapHit{QString(), QRectF(r), QString(), [this] { return filesText(true); }};
}

// ------------------------------------------------------------------- 3: what each server brought

// ours first, then who brought most, then the silent ones, those not asked last
QList<Ed2kView::FoundRow> Ed2kView::foundRows(const MapRun &run) const
{
    QHash<QString, const MapNode *> byId;
    byId.reserve(map().nodes.size());
    for (const MapNode &n : map().nodes) byId.insert(n.id, &n);
    QList<MapStep> steps = run.steps;
    const auto rank = [](const MapStep &s) {
        const em::StepState state = stepOf(s).state;
        return tcpOf(s) ? 0 : state == em::StepState::NotAsked ? 4 : state == em::StepState::Asked ? 3 : state == em::StepState::Nothing ? 2 : 1;
    };
    std::stable_sort(steps.begin(), steps.end(), [&](const MapStep &a, const MapStep &b) { return rank(a) != rank(b) ? rank(a) < rank(b) : a.results > b.results; });
    QList<FoundRow> rows;
    rows.reserve(steps.size());
    for (const MapStep &s : std::as_const(steps)) {
        FoundRow w;
        w.step = s;
        const MapNode *n = byId.value(s.node);
        w.name = n ? named(*n) : shownAddress(s.node);
        w.tcp = tcpOf(s);
        const em::Step &k = stepOf(s);
        w.dim = k.state != em::StepState::Answered;
        switch (k.state) {
        //: a server and the user's last search
        case em::StepState::NotAsked: w.words = run.ended ? tr("not asked") : tr("its turn comes"); break;
        case em::StepState::Asked: w.words = run.ended ? tr("nothing or no answer") : tr("asked"); break;
        case em::StepState::Nothing: w.words = tr("nothing found"); break;
        case em::StepState::Answered:
            //: Networks page, the last search: a Rats peer or an eD2k server brought only results that others had brought already
            w.words = s.results == 0 ? tr("nothing new")
                      //: an eD2k server and the user's last search. %1: "200 results"; the server has more than it sent
                      : k.more ? tr("%1, it has more").arg(coreText(typedNoun(s.results, QStringLiteral("result"))))
                               : fmt::number(s.results);
        }
        rows << w;
    }
    return rows;
}

// made when the mouse rests on a row
QString Ed2kView::foundTip(const FoundRow &w, bool ended) const
{
    const MapStep &s = w.step;
    const em::Step &k = stepOf(s);
    QStringList more{words::comma(w.name, transportWords(w.tcp))};
    switch (k.state) {
    case em::StepState::NotAsked:
        more << (ended ? tr("Not asked: the search was full or ended before its turn") : tr("Not asked yet: one server a second"));
        break;
    case em::StepState::Asked:
        //: a server that has nothing for a search over UDP does not say so
        more << (!ended ? tr("Asked, no answer yet") : w.tcp ? coreText(MX_TT("No answer")) : tr("Nothing found or no answer: over UDP a server that has nothing may stay silent"));
        break;
    case em::StepState::Nothing: more << tr("It answered that it has nothing"); break;
    case em::StepState::Answered:
        //: %1: a number of results of one server
        more << words::comma(tr("It sent %1 result(s)", nullptr, words::plural(k.sent)).arg(fmt::number(k.sent)),
                             //: %1: how many of the results of one server no server had sent before
                             tr("%1 of them no server had sent before", nullptr, s.results).arg(fmt::number(s.results)));
        if (k.more) more << tr("It has more than was asked for");
    }
    return more.join(QLatin1Char('\n'));
}

void Ed2kView::paintFound(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    if (map().runs.isEmpty()) return;
    const MapRun &run = map().runs.first();
    const QFontMetrics fm(p.font());
    const QList<FoundRow> rows = foundRows(run);
    int nameW = 0, numberW = 0;
    qint64 most = 1;
    for (const FoundRow &w : rows) {
        nameW = qMax(nameW, fm.horizontalAdvance(w.name));
        // the words stand behind the bar; the longest bar ends where the longest number still fits
        if (w.step.results > 0) numberW = qMax(numberW, fm.horizontalAdvance(w.words));
        most = qMax<qint64>(most, w.step.results);
    }
    const QRect in = r.adjusted(S(4), S(3), -S(4), -S(2));
    const int least = fm.height();
    const int room = qMax(1, in.height() / least);
    int shown = int(rows.size());
    if (shown > room) shown = qMax(1, room - 1);   // the last line says how many are left out
    const int pitch = qBound(least, in.height() / (shown + (shown < rows.size() ? 1 : 0)), least + S(4));
    nameW = qMin(nameW, in.width() * 2 / 5);
    const int left = in.left() + nameW + S(6);
    const int span = qMax(S(10), in.right() - left - numberW - S(6));
    const QColor text = color(colors::GraphText), dim = color(colors::MapIdle);
    const bool ended = run.ended;
    for (int i = 0; i < shown; ++i) {
        const FoundRow &w = rows.at(i);
        const QRect line(in.left(), in.top() + i * pitch, in.width(), pitch);
        const Look look = transportOf(w.tcp);
        p.setPen(w.dim ? dim : w.tcp ? look.color() : text);
        draw::text(&p, QRect(line.left(), line.top(), nameW, pitch), Qt::AlignRight, fmt::elide(w.name, fm, nameW));
        int x = left;
        const mapdraw::TipFn tip = [this, w, ended] { return foundTip(w, ended); };
        if (w.step.results > 0) {
            const int len = qMax(uiLine(), int(double(w.step.results) / most * span));
            mapdraw::cell(&p, hits, QRectF(left, line.top() + S(2), len, qMax(S(3), pitch - S(5))), look, w.step.node, tip);
            x += len + S(4);
        }
        p.setPen(w.dim ? dim : text);
        draw::text(&p, QRect(x, line.top(), qMax(0, in.right() - x), pitch), Qt::AlignLeft, fmt::elide(w.words, fm, qMax(0, in.right() - x)));
        hits << MapHit{w.step.node, QRectF(line), QString(), tip};
    }
    if (shown < rows.size() && room > 1) {
        p.setPen(dim);
        draw::text(&p, QRect(in.left(), in.top() + shown * pitch, in.width(), pitch), Qt::AlignLeft,
                   tr("and %n more server(s)", nullptr, int(rows.size()) - shown));
    }
}

} // namespace

NetworkView *createEd2kView(NetworkTab *tab)
{
    return new Ed2kView(tab);
}

} // namespace mx::ui
