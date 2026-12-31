// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Soulseek" of the Networks page (docs/designs/network-maps/soulseek.md): who answered the last search,
// our place in the search tree, the searches of others, and the list of the connections to users.
// On Soulseek a user's name is the ID others reach him by: "Hide Addresses" hides the names wherever this view shows one
// (the list, the pictures, their labels and tool tips, "You (name)"), as it hides addresses. The names of files are no
// IDs and stay.
// [maps-3] On the common base (network_view.h): panes, splitters, sentences, the clock of "Open for" and the colours come
// from there; what is left here is what only Soulseek has.
#include "ui/pages/maps/network_view.h"

#include <QtCore/QRegularExpression>
#include <QtGui/QPainter>

#include <algorithm>
#include <climits>
#include <cmath>

#include "mx/maps/soulseek_map.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/draw.h"
#include "ui/kit/format.h"
#include "ui/kit/scale.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/networks/network_tab.h"

namespace mx::ui {

namespace {
namespace sm = mx::slskmap;
namespace colors = keys::colors;
using mapdraw::Look;
using mapdraw::Shape;

// ------------------------------------------------------------------------------------- states and words
// the queue of a user who answered
Look lookOf(sm::Queue q)
{
    switch (q) {
    case sm::Queue::Short: return {colors::MapWaiting, Shape::Ring};
    case sm::Queue::Long: return {colors::MapBad, Shape::Square};
    case sm::Queue::None:
    case sm::Queue::FreeSlot: break;
    }
    return {colors::MapGood, Shape::Full};
}

// [maps-3] the network's own parts of the map (mx/maps/soulseek_map.h); what has none reads as "none"
const sm::Node &slskOf(const MapNode &n) { return partOf<sm::Node>(n.detail); }
const sm::Step &slskOf(const MapStep &s) { return partOf<sm::Step>(s.detail); }
const sm::Run &slskOf(const MapRun &r) { return partOf<sm::Run>(r.detail); }
const sm::Figures &figuresOf(const NetworkMap &m) { return partOf<sm::Figures>(m.detail); }
sm::Kind kindOf(const MapNode &n) { return slskOf(n).kind; }
sm::Purpose purposeOf(const MapNode &n) { return slskOf(n).purpose; }
sm::Queue queueOf(const MapStep &s) { return slskOf(s).queue == sm::Queue::None ? sm::Queue::FreeSlot : slskOf(s).queue; }
// a user whose answer had no file that fits is counted (Run::nothingFits), not drawn
bool drawn(const MapStep &s) { return s.results > 0; }

QString queueWord(sm::Queue q)
{
    switch (q) {
    case sm::Queue::Short: return MapWords::tr("short queue");
    //: Networks page, Soulseek, the legend of who answered: a long queue. %1: a number of users
    case sm::Queue::Long: return MapWords::tr("%1 or more waiting", nullptr, sm::kLongQueue).arg(sm::kLongQueue);
    case sm::Queue::None:
    case sm::Queue::FreeSlot: break;
    }
    return MapWords::tr("free slot");
}

// a dot of the picture of the search tree
enum class Tree { Parent, Top, NotKnown, Server };
Look lookOf(Tree t)
{
    switch (t) {
    case Tree::Top: return {colors::MapKnown, Shape::Ring};
    case Tree::NotKnown: return {colors::MapIdle, Shape::SquareRing};
    case Tree::Server: return {colors::MapGood, Shape::Square};
    case Tree::Parent: break;
    }
    return {colors::MapGood, Shape::Full};
}
const Look kYou{colors::MapYou, Shape::Full};
const Look kLinked{colors::MapGood, Shape::Line}, kNotLinked{colors::MapIdle, Shape::Line};   // the lines of the tree
const Look kPassed{colors::MapKnown, Shape::Square}, kMatched{colors::MapGood, Shape::Square};   // the searches of others

QString filesText(qint64 n) { return MapWords::tr("%1 file(s)", nullptr, int(n)).arg(fmt::number(n)); }

// a name of a user: its ID on Soulseek, so it is hidden with the addresses (row_names.cpp, the rule the tree uses)
QString shownUser(const MapNode &n) { return ServerModel::nodeName(Net::Soulseek, n); }
QString shownUser(const QString &name)
{
    MapNode n;
    n.name = name;
    return shownUser(n);
}

QString axisRate(qint64 v)                   // "10 KB/s", not "10.0 KB/s"
{
    static const QRegularExpression zeros(QStringLiteral("[.,]0+(?!\\d)"));
    return fmt::rate(v).remove(zeros);
}

constexpr double kSlowest = 10.0 * 1024, kFastest = 100.0 * 1024 * 1024;   // the speed axis of the answers
constexpr int kNamed = 8;                    // users with a free slot whose name the picture writes
} // namespace

class SoulseekView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    using NetworkView::NetworkView;

    QList<RowColumn> columns() const override;
    QWidget *createPanes(QWidget *parent) override;
    void showMap(const NetworkMap &map, const MapHistory &history) override;
    QString headerWords(const NetworkMap &map) const override;

private:
    // the picture of the answers: up the speed a user reports (a log axis), across the time of its answer
    struct SpeedPlot {
        QRect plot;
        int axisW = 0, untoldY = 0;          // the line of those who report no speed
        int seconds = 25;                    // the end of the time axis
        double yOf(double speed) const
        {
            const double share = (std::log(qBound(kSlowest, speed, kFastest)) - std::log(kSlowest)) / (std::log(kFastest) - std::log(kSlowest));
            return plot.bottom() - share * (plot.height() - 1);
        }
        double xOf(double sec) const { return plot.left() + qBound(0.0, sec / seconds, 1.0) * (plot.width() - 1); }
    };
    // the picture of the search tree: one row per level from the top of our branch down to us
    struct TreeRow {
        int level;                           // -1: several levels left out
        const MapNode *node;                 // null: not known, or we (the last row)
    };
    struct TreeLayout {
        QRect area;
        int level = 0;                       // ours
        QList<TreeRow> rows;
        int pitch = 0, y0 = 0, x = 0, levelW = 0, serverX = 0, nameX = 0, nameW = 0;
        int unknownFrom = -1, unknownTo = -1;
        bool leftOut = false;
        bool cut = false;                    // [kadfit-618] rows from the top left out (a low canvas): the first one says "..."
        QPointF srv;
        QPointF at(int i) const { return QPointF(x, y0 + i * pitch); }
        QPointF me() const { return at(int(rows.size()) - 1); }
    };
    struct TreeNodes {
        const MapNode *server = nullptr, *parent = nullptr, *top = nullptr;
        int candidates = 0;
    };

    sm::SearchSource source() const { return figuresOf(map()).searchSource; }
    static QString userOf(const NetRow &r) { return ServerModel::rowName(r); }
    static QString kindText(const NetRow &r);
    static QString openedText(const NetRow &r);
    static QString purposeText(const NetRow &r);
    static QColor rowColor(const NetRow &r);
    QString openFor(const NetRow &r) const { return r.hasNode && slskOf(r.node).since > 0 ? durationText(slskOf(r.node).since) : QString(); }
    QString nodeTip(const MapNode &n) const;
    QString youText() const;
    //: Networks page, Soulseek: the server in the picture of the search tree
    static QString serverWord() { return tr("server"); }
    static QString levelWord(int level) { return tr("level %1").arg(level); }
    QString youTip(int level, bool parent) const;
    static QString answerTip(const MapStep &s, qint64 started);

    void drawAnswers(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    int drawAnswerWords(QPainter &p, const QRect &r, const MapRun &run, QList<MapHit> &hits) const;
    void drawSpeedAxis(QPainter &p, const QRect &r, const SpeedPlot &s) const;
    void drawTimeAxis(QPainter &p, const QRect &r, const SpeedPlot &s) const;
    void drawAnswerDots(QPainter &p, const MapRun &run, const SpeedPlot &s, QList<MapHit> &hits) const;

    void drawTree(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    TreeNodes treeNodes() const;
    QString treeWords(const TreeNodes &t) const;
    TreeLayout treeLayout(const QRect &r, const TreeNodes &t, int wordsH) const;
    void drawTreeLines(QPainter &p, const TreeLayout &l, const TreeNodes &t, QList<MapHit> &hits) const;
    void drawTreeRows(QPainter &p, const QRect &r, const TreeLayout &l, const TreeNodes &t, QList<MapHit> &hits) const;
    void drawServer(QPainter &p, const QRect &r, const TreeLayout &l, const MapNode &server, QList<MapHit> &hits) const;

    void drawSearches(QPainter &p, const QRect &r, QList<MapHit> &hits) const;

    QHash<QString, QString> m_rowOf;         // user -> the row of a connection
    MapPane *m_answersPane = nullptr;
    MapCanvas *m_answers = nullptr, *m_tree = nullptr, *m_searches = nullptr;
};

// ------------------------------------------------------------------------------------------------ the list
QString SoulseekView::kindText(const NetRow &r)
{
    if (r.hasServer || kindOf(r.node) == sm::Kind::Server) return tr("Server");
    if (kindOf(r.node) == sm::Kind::Parent || kindOf(r.node) == sm::Kind::BranchTop) return tr("Search tree");
    switch (purposeOf(r.node)) {
    case sm::Purpose::Candidate: return tr("Search tree");
    case sm::Purpose::FileStarting: case sm::Purpose::FileIn: case sm::Purpose::FileOut: return tr("File");
    default: return tr("Messages");
    }
}

QString SoulseekView::openedText(const NetRow &r)
{
    if (!r.hasNode || kindOf(r.node) == sm::Kind::Server || kindOf(r.node) == sm::Kind::BranchTop) return QString();
    const bool server = slskOf(r.node).throughServer;
    const QString who = slskOf(r.node).inbound ? words::theyCalled() : words::youCalled();
    //: Networks page, Soulseek: how a connection was opened: the server passed the wish on ("they called, through the server")
    return server ? words::comma(who, tr("through the server")) : who;
}

QString SoulseekView::purposeText(const NetRow &r)
{
    if (r.hasServer) return r.server.state == ConnState::Connected ? tr("your login and your searches") : ServerModel::serverStatusText(r.server);
    const MapNode &n = r.node;
    const sm::Node &d = slskOf(n);
    if (d.kind == sm::Kind::BranchTop) return tr("the top of your branch, not connected to you");
    QString t;
    switch (d.purpose) {
    case sm::Purpose::Opening: t = tr("being opened"); break;
    case sm::Purpose::Searches: t = tr("brings you the searches of others, level %1").arg(qMax(0, d.level)); break;
    case sm::Purpose::Candidate: t = d.level >= 0 ? tr("may bring you the searches of others, level %1").arg(d.level) : tr("may bring you the searches of others"); break;
    case sm::Purpose::FileStarting: t = tr("a file is about to start"); break;
    case sm::Purpose::FileIn: t = tr("sends you %1").arg(d.file); break;
    case sm::Purpose::FileOut: t = tr("gets %1 from you").arg(d.file); break;
    case sm::Purpose::AnsweredYou: t = tr("answered your search"); break;
    case sm::Purpose::YourAnswer: t = tr("gets your answer to a search"); break;
    case sm::Purpose::AboutFiles: t = tr("messages about files you exchange"); break;
    default: t = tr("messages"); break;
    }
    //: Networks page, Soulseek. %1: what a connection is for ("answered your search"). The user's name is only claimed
    return d.claimed ? tr("%1, name not checked").arg(t) : t;
}

// a connection in the colour of what it does: a working one, one being set up, the top of the branch
QColor SoulseekView::rowColor(const NetRow &r)
{
    if (r.hasServer) return QColor();        // by its state
    if (kindOf(r.node) == sm::Kind::BranchTop) return lookOf(Tree::Top).color();
    switch (purposeOf(r.node)) {
    case sm::Purpose::Searches: case sm::Purpose::FileIn: case sm::Purpose::FileOut: return color(colors::MapGood);
    case sm::Purpose::Opening: case sm::Purpose::Candidate: case sm::Purpose::FileStarting: return color(colors::MapWaiting);
    default: return QColor();
    }
}

QList<RowColumn> SoulseekView::columns() const
{
    ColumnList l(&SoulseekView::rowColor);
    l.add(tr("User"), 104, &SoulseekView::userOf);
    l.add(tr("Kind"), 72, &SoulseekView::kindText);
    l.add(columns::address(134).title, 134, &ServerModel::rowAddress);
    l.add(tr("Opened"), 156, &SoulseekView::openedText);
    l.add(tr("Obfuscated"), 68, [](const NetRow &r) { return r.hasNode && slskOf(r.node).obfuscated ? tr("yes") : QString(); });
    l.add(tr("What For"), 220, &SoulseekView::purposeText).fill();
    // how long a connection is open: on the view's clock, so it stands still while the tab is paused
    l.add(tr("Open For"), 76, [this](const NetRow &r) { return openFor(r); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(r.hasNode && slskOf(r.node).since > 0 ? -slskOf(r.node).since : qint64(1)); });
    return l.list();
}

QString SoulseekView::headerWords(const NetworkMap &map) const
{
    QStringList l;
    const sm::Figures &f = figuresOf(map);
    //: Networks page, Soulseek. %1: "187 files"; %n: folders. What the server was told
    if (f.files >= 0) l << tr("%1 in %n folder(s) told to the server", nullptr, qMax(0, f.folders)).arg(filesText(f.files));
    if (f.reached) l << tr("others can reach you");
    return words::listOf(l);
}

// ------------------------------------------------------------------------------------------------ the panes
QWidget *SoulseekView::createPanes(QWidget *parent)
{
    QSplitter *all = addSplitter(Qt::Horizontal, parent, QStringLiteral("panes"), {600, 400});
    m_answers = addCanvas(QStringLiteral("answers"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { drawAnswers(p, r, h); });
    m_answersPane = addPane(all, m_answers, tr("Who answered your last search"));
    QList<LegendEntry> queues;
    for (const sm::Queue q : {sm::Queue::FreeSlot, sm::Queue::Short, sm::Queue::Long}) queues << legendEntry(lookOf(q), queueWord(q));
    m_answersPane->setLegend(queues);

    QSplitter *side = addSplitter(Qt::Vertical, all, QStringLiteral("panesRight"), {170, 120});
    m_tree = addCanvas(QStringLiteral("tree"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { drawTree(p, r, h); });
    drawWithClock(m_tree);                   // the server counts as the sender for a minute after a search (sm::fromServer)
    addPane(side, m_tree, tr("Your place in the search tree"))
        ->setLegend({legendEntry(lookOf(Tree::Parent), tr("connected")), legendEntry(lookOf(Tree::Top), tr("known by name"))});
    m_searches = addCanvas(QStringLiteral("searches"), [this](QPainter &p, const QRect &r, QList<MapHit> &h) { drawSearches(p, r, h); }, NoRows);
    m_searches->setDescribedByTips(true);   // [maps-618] F-14 the numbers for a screen reader
    addPane(side, m_searches, tr("Searches of others per second"))->setLegend({legendEntry(kPassed, tr("passed to you")), legendEntry(kMatched, tr("you had files"))});
    return all;
}

void SoulseekView::showMap(const NetworkMap &map, const MapHistory &history)
{
    m_rowOf.clear();
    for (const MapNode &n : map.nodes)
        if ((kindOf(n) == sm::Kind::Connection || kindOf(n) == sm::Kind::Parent) && !n.name.isEmpty() && !m_rowOf.contains(n.name)) m_rowOf.insert(n.name, n.id);
    if (map.runs.isEmpty()) {
        m_answersPane->setCaption(tr("Who answered your last search"));
    } else {
        //: Networks page, the caption of a picture. %1: the user's search words. A larger dot: more files
        m_answersPane->setCaption(tr("Who answered \"%1\" (size: files that fit)").arg(fmt::elide(map.runs.first().subject, m_answersPane->fontMetrics(), S(170))));
    }
    // from the map alone; the network's own state (switched off) is the frame's sentence
    setHint(m_answers, map.runs.isEmpty() ? words::searchHint() : QString());
    setHint(m_tree, !figuresOf(map).userName.isEmpty() ? QString() : coreText(QStringLiteral("Not logged in to Soulseek")));
    setHint(m_searches, history.series.isEmpty() ? words::firstNumbers() : QString());
}

// ------------------------------------------------------------------------------------------------- tool tips
// made when the mouse rests on a dot (MapHit::makeTip), from copies; "Open for" reads the clock then

QString SoulseekView::nodeTip(const MapNode &n) const
{
    NetRow r;
    r.net = Net::Soulseek;
    r.id = n.id;
    r.hasNode = true;
    r.node = n;
    QStringList l{shownUser(n), purposeText(r)};
    if (!n.address.isEmpty()) l << shownAddress(n.address);
    const QString how = openedText(r), open = openFor(r);
    if (!how.isEmpty()) l << how;
    //: a connection. %1: "22 min"
    if (!open.isEmpty()) l << tr("Open for %1").arg(open);
    return l.join(QLatin1Char('\n'));
}

QString SoulseekView::youText() const
{
    const QString &user = figuresOf(map()).userName;
    //: Networks page, the user's own place in a picture. %1: the user's name on the network
    return hideAddresses() || user.isEmpty() ? words::you() : tr("You (%1)").arg(user);
}

QString SoulseekView::youTip(int level, bool parent) const
{
    QStringList tip{youText()};
    if (parent) tip << tr("Level %1 of the search tree. You pass nothing on: nobody is below you").arg(level);
    const QString shares = headerWords(map());
    if (!shares.isEmpty()) tip << shares;
    return tip.join(QLatin1Char('\n'));
}

QString SoulseekView::answerTip(const MapStep &s, qint64 started)
{
    const qint64 speed = slskOf(s).bytesPerSecond;
    QStringList tip{shownUser(s.node)};
    //: Networks page, Soulseek: a user who answered a search. %1: seconds, "2.3"
    tip << tr("Answered after %1 s").arg(mapclock::secondsNumber(qMax<qint64>(0, s.answered - started), 1));
    tip << tr("Files that fit: %1").arg(fmt::number(s.results));
    //: ... %1: "1.25 MB/s": what the other program reports, not a measurement
    tip << (speed > 0 ? tr("Says its speed is %1").arg(fmt::rate(speed)) : tr("Does not say its speed"));
    tip << (queueOf(s) == sm::Queue::FreeSlot ? tr("Says it has a free slot") : tr("Says no slot is free, waiting: %1").arg(fmt::number(slskOf(s).waiting)));
    return tip.join(QLatin1Char('\n'));
}

// ------------------------------------------------------------------------------------- who answered
void SoulseekView::drawAnswers(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    if (map().runs.isEmpty()) return;        // the hint says it
    const MapRun &run = map().runs.first();
    const QFontMetrics fm(p.font());
    const int line = fm.height();
    const int y = drawAnswerWords(p, r, run, hits);
    SpeedPlot s;
    //: Networks page, Soulseek: beside the line of the users whose program reports no speed
    s.axisW = fm.horizontalAdvance(tr("not told"));
    for (qint64 v = qint64(kSlowest); v <= qint64(kFastest); v *= 10) s.axisW = qMax(s.axisW, fm.horizontalAdvance(axisRate(v)));
    s.axisW += S(8);
    const int lane = qMax(line, S(18));
    s.plot = QRect(r.left() + s.axisW, y + S(10), r.width() - s.axisW - S(14), r.bottom() - y - S(10) - line - S(4) - lane);
    if (s.plot.width() < S(40) || s.plot.height() < S(30)) return;
    s.untoldY = s.plot.bottom() + lane - S(4);
    qint64 last = 0;
    for (const MapStep &st : run.steps)
        if (drawn(st)) last = qMax(last, st.answered - run.started);
    s.seconds = last <= 25000 ? 25 : 100;
    drawSpeedAxis(p, r, s);
    drawTimeAxis(p, r, s);
    drawAnswerDots(p, run, s, hits);
}

// in words, above the picture: how many answered, and that later ones were left out; returns where the picture begins
int SoulseekView::drawAnswerWords(QPainter &p, const QRect &r, const MapRun &run, QList<MapHit> &hits) const
{
    const QFontMetrics fm(p.font());
    const int line = fm.height(), room = r.width() - S(8);
    //: Networks page, Soulseek: users who answered a search, and how many files of theirs fit
    QString sum = tr("Users who answered: %1, files that fit: %2").arg(fmt::number(run.answered), fmt::number(run.results));
    const int nothing = slskOf(run).nothingFits;
    //: ... %1: users whose answer had no file that fits
    const QString none = tr("users with no file that fits: %1").arg(fmt::number(nothing));
    if (nothing > 0) sum = words::comma(sum, none);
    int y = r.top() + S(2);
    p.setPen(color(colors::GraphText));
    draw::text(&p, QRect(r.left() + S(4), y, room, line), Qt::AlignLeft, fmt::elide(sum, fm, room));
    hits << MapHit{QString(), QRectF(r.left() + S(4), y, qMin(room, fm.horizontalAdvance(sum)), line), sum};
    y += line;
    // users over the steps, and answers not read at all because the list of results was full
    const int notShown = run.stepsLeftOut + slskOf(run).notRead;
    if (notShown > 0) {
        //: ... the list of results was full, so later answers were not read
        const QString cut = tr("You see who came first. Later answers that are not in the picture: %1").arg(fmt::number(notShown));
        p.setPen(color(colors::MapWaiting));
        draw::text(&p, QRect(r.left() + S(4), y, room, line), Qt::AlignLeft, fmt::elide(cut, fm, room));
        hits << MapHit{QString(), QRectF(r.left() + S(4), y, qMin(room, fm.horizontalAdvance(cut)), line), cut};
        y += line;
    }
    return y;
}

// up: the speed they report, in decades; those who report none stand on a line of their own
void SoulseekView::drawSpeedAxis(QPainter &p, const QRect &r, const SpeedPlot &s) const
{
    const QFontMetrics fm(p.font());
    const int line = fm.height();
    const QColor text = color(colors::GraphText), grid = mapdraw::gridColor();
    mapdraw::Spacer labels(line, true);
    for (qint64 v = qint64(kSlowest); v <= qint64(kFastest); v *= 10) {
        const int at = int(s.yOf(double(v)));
        p.setPen(QPen(grid, uiLine()));
        p.drawLine(s.plot.left(), at, s.plot.right(), at);
        if (!labels.fits(at, 0)) continue;
        p.setPen(text);
        draw::text(&p, QRect(r.left(), at - line / 2, s.axisW - S(4), line), Qt::AlignRight, axisRate(v));
    }
    p.setPen(QPen(grid, uiLine(), Qt::DotLine));
    p.drawLine(s.plot.left(), s.untoldY, s.plot.right(), s.untoldY);
    p.setPen(color(colors::MapIdle));
    draw::text(&p, QRect(r.left(), s.untoldY - line / 2, s.axisW - S(4), line), Qt::AlignRight, tr("not told"));
}

// across: seconds since the server got the search, on the axis of every map (mapdraw::timeStepMs, secondsLabel)
void SoulseekView::drawTimeAxis(QPainter &p, const QRect &r, const SpeedPlot &s) const
{
    const QFontMetrics fm(p.font());
    const int line = fm.height();
    const qint64 lastMs = qint64(s.seconds) * 1000, every = mapdraw::timeStepMs(lastMs, s.plot.width(), S(50), 1000);
    mapdraw::Spacer spacer(S(6));
    p.setPen(color(colors::GraphText));
    for (qint64 ms = 0; ms <= lastMs; ms += every) {
        const QString t = mapdraw::secondsLabel(ms, every);
        const int w = fm.horizontalAdvance(t) + S(2), at = qBound(r.left(), int(s.xOf(ms / 1000.0)) - w / 2, r.right() - w);
        if (!spacer.fits(at, w)) continue;
        draw::text(&p, QRect(at, r.bottom() - line, w, line), Qt::AlignHCenter, t);
    }
}

// the dots, the large ones first so that they cover none; the names of the first users with a free slot
void SoulseekView::drawAnswerDots(QPainter &p, const MapRun &run, const SpeedPlot &s, QList<MapHit> &hits) const
{
    const QFontMetrics fm(p.font());
    const int lane = qMax(fm.height(), S(18));
    int most = 1;
    for (const MapStep &st : run.steps) most = qMax(most, st.results);
    QList<const MapStep *> steps;
    for (const MapStep &st : run.steps)
        if (drawn(st)) steps << &st;
    std::stable_sort(steps.begin(), steps.end(), [](const MapStep *a, const MapStep *b) { return a->results > b->results; });
    mapdraw::Labels labels(&p, s.plot.adjusted(0, -S(8), S(8), lane));
    QList<QPair<QRectF, QString>> named;
    for (const MapStep *st : std::as_const(steps)) {
        const qint64 speed = slskOf(*st).bytesPerSecond;
        const QPointF at(s.xOf(qMax<qint64>(0, st->answered - run.started) / 1000.0), speed > 0 ? s.yOf(double(speed)) : s.untoldY);
        const double size = mapdraw::sizeOf(st->results, most, S(6), S(17));
        const Look look = lookOf(queueOf(*st));
        // a ring of the background around it: where dots touch, each keeps its edge
        mapdraw::dot(&p, at, size + 2 * uiLine(), color(colors::GraphBackground), look.shape == Shape::Square ? Shape::Square : Shape::Full);
        const QRectF area = mapdraw::node(&p, hits, m_rowOf.value(st->node), at, size, look, [step = *st, started = run.started] { return answerTip(step, started); });
        labels.block(area);
        if (queueOf(*st) == sm::Queue::FreeSlot && named.size() < kNamed) named << qMakePair(area, st->node);
    }
    if (hideAddresses()) return;             // a name is an ID
    for (const auto &n : std::as_const(named)) labels.put(n.first, fmt::elide(n.second, fm, S(120)), color(colors::GraphText));
}

// ------------------------------------------------------------------------------------- the search tree
// From the top of our branch down to us: the levels between are not known (only how many); the server at the right
void SoulseekView::drawTree(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const TreeNodes t = treeNodes();
    const QFontMetrics fm(p.font());
    const QString words = treeWords(t);
    const QRect wordsArea = words.isEmpty() ? QRect() : fm.boundingRect(QRect(0, 0, r.width() - S(12), r.height()), Qt::TextWordWrap | Qt::AlignLeft, words);
    const TreeLayout l = treeLayout(r, t, words.isEmpty() ? 0 : wordsArea.height() + S(4));
    if (l.rows.isEmpty()) return;            // [kadfit-618] lower than a line: no room for a picture
    if (!words.isEmpty()) {
        const QRect at(r.left() + S(6), l.area.bottom() + S(4), r.width() - S(12), wordsArea.height() + S(2));
        p.setPen(color(colors::GraphText));
        p.drawText(at, Qt::TextWordWrap | Qt::AlignLeft, words);
        hits << MapHit{QString(), QRectF(at.left(), at.top(), at.width(), wordsArea.height()), words};
    }
    drawTreeLines(p, l, t, hits);
    drawTreeRows(p, r, l, t, hits);
    if (t.server) drawServer(p, r, l, *t.server, hits);
}

SoulseekView::TreeNodes SoulseekView::treeNodes() const
{
    TreeNodes t;
    for (const MapNode &n : map().nodes) {
        if (kindOf(n) == sm::Kind::Server) t.server = &n;
        else if (kindOf(n) == sm::Kind::Parent) t.parent = &n;
        else if (kindOf(n) == sm::Kind::BranchTop) t.top = &n;
        else if (purposeOf(n) == sm::Purpose::Candidate) ++t.candidates;
    }
    return t;
}

// under the picture, without a parent: where the searches of others come from
QString SoulseekView::treeWords(const TreeNodes &t) const
{
    if (t.parent) return QString();
    QStringList words;
    //: Networks page, Soulseek, under the picture of the search tree
    if (source() == sm::SearchSource::NotAsked) words << tr("You share no files, so the searches of others are not asked for.");
    // [maps-3] now(): frozen at Pause; the tick draws the tree again when the minute is over (drawWithClock)
    else if (sm::fromServer(figuresOf(map()), now())) words << tr("You have no parent now: the server sends you the searches of others itself.");
    else words << tr("You have no parent now, and no searches of others reach you: nobody finds your files by a search.");
    //: Networks page, Soulseek, a second line under the picture of the search tree. %n: a number of users
    if (t.candidates > 0) words << tr("%n possible parent(s) being tried.", nullptr, t.candidates);
    return words.join(QLatin1Char('\n'));
}

// the rows: the top, those between (as many as fit, the rest left out), our parent, we; where each goes
SoulseekView::TreeLayout SoulseekView::treeLayout(const QRect &r, const TreeNodes &t, int wordsH) const
{
    const QFontMetrics fm(m_tree->font());
    const int line = fm.height();
    TreeLayout l;
    l.level = t.parent ? qMax(1, figuresOf(map()).level) : 0;
    l.serverX = r.right() - qMax(fm.horizontalAdvance(serverWord()) / 2 + S(8), S(30));
    l.area = QRect(r.left(), r.top() + S(4), r.width(), r.height() - S(8) - wordsH);
    if (t.parent) {
        const int fits = qMax(3, l.area.height() / qMax(line, S(14)));
        const int first = t.top || l.level < 2 ? 1 : 0;   // the first level nobody told us of
        if (t.top) l.rows << TreeRow{0, t.top};
        const int unknown = qMax(0, l.level - 1 - first), shown = qMin(unknown, qMax(1, fits - 2 - int(l.rows.size())));
        l.leftOut = shown < unknown;
        if (unknown > 0) {
            l.unknownFrom = first;
            l.unknownTo = l.level - 2;
        }
        for (int i = 0; i < shown; ++i) l.rows << TreeRow{l.leftOut ? -1 : first + i, nullptr};
        l.rows << TreeRow{l.level - 1, t.parent};
    }
    l.rows << TreeRow{l.level, nullptr};
    const auto place = [&] {
        l.pitch = qMin(S(30), l.area.height() / int(qMax<qsizetype>(1, l.rows.size())));
        l.y0 = l.area.top() + (l.area.height() - l.pitch * int(l.rows.size())) / 2 + l.pitch / 2;
    };
    place();
    // [kadfit-618] a canvas too low for the line of each row (a low window, 6.17 drew the upper ones outside): the rows
    // from the top go, as in the Kad table, and the first one left says "..." instead of its level; lower than one line
    // no row. Where the rows fit (also over each other) nothing changes
    const auto spills = [&] {
        return l.y0 - line / 2 < r.top() || l.y0 + (int(l.rows.size()) - 1) * l.pitch - line / 2 + line > r.bottom() + 1;
    };
    while (!l.rows.isEmpty() && spills()) {
        l.rows.removeFirst();
        l.cut = true;
        place();
    }
    l.levelW = t.parent ? fm.horizontalAdvance(levelWord(l.level)) + S(10) : 0;
    l.x = t.parent ? r.left() + S(4) + l.levelW + S(16) : r.left() + qMax(S(40), r.width() / 4);
    l.srv = QPointF(l.serverX, t.parent ? l.area.top() + l.area.height() * 2 / 5 : l.me().y());
    l.nameX = l.x + S(12);
    l.nameW = qMax(0, l.serverX - S(22) - l.nameX);
    return l;
}

// the lines first: the server to us (and dashed to the top of each branch), the branch down to us, ours to the parent
void SoulseekView::drawTreeLines(QPainter &p, const TreeLayout &l, const TreeNodes &t, QList<MapHit> &hits) const
{
    if (t.server) {
        mapdraw::line(&p, hits, l.srv, l.me(), kLinked, Qt::SolidLine, 1.0, qMax(1, S(1)));
        if (t.parent && !l.cut) mapdraw::line(&p, hits, l.srv, l.at(0), kNotLinked, Qt::DashLine);   // the server gives the searches to the top of each branch
    }
    for (int i = 0; i + 1 < l.rows.size(); ++i) {
        if (i + 2 == l.rows.size()) mapdraw::line(&p, hits, l.at(i), l.at(i + 1), kLinked, Qt::SolidLine, 1.0, S(2));
        else mapdraw::line(&p, hits, l.at(i), l.at(i + 1), kNotLinked, Qt::DashLine);
    }
}

// a row of the tree: its level at the left, its dot, its name
void SoulseekView::drawTreeRows(QPainter &p, const QRect &r, const TreeLayout &l, const TreeNodes &t, QList<MapHit> &hits) const
{
    const QFontMetrics fm(p.font());
    const int line = fm.height();
    const QColor text = color(colors::GraphText), gray = color(colors::MapIdle);
    const double big = S(11);
    const auto name = [&](int i, const QString &words, const QColor &c) {
        const QString shown = fmt::elide(words, fm, l.nameW);
        const QRect a(l.nameX, int(l.at(i).y()) - line / 2, fm.horizontalAdvance(shown) + S(2), line);
        p.fillRect(a, color(colors::GraphBackground));   // a line may pass behind it
        p.setPen(c);
        draw::text(&p, a, Qt::AlignLeft, shown);
        hits << MapHit{QString(), QRectF(a), words};      // in full when it was cut
    };
    int unknownRow = -1, unknownRows = 0;
    for (int i = 0; i < l.rows.size(); ++i) {
        const TreeRow &w = l.rows.at(i);
        if (t.parent && (w.level >= 0 || (l.cut && i == 0))) {
            p.setPen(gray);
            draw::text(&p, QRect(r.left() + S(4), int(l.at(i).y()) - line / 2, l.levelW, line), Qt::AlignLeft, l.cut && i == 0 ? QStringLiteral("...") : levelWord(w.level));
        }
        if (i + 1 == l.rows.size()) {
            mapdraw::node(&p, hits, QString(), l.me(), big, kYou, [this, level = l.level, parent = t.parent != nullptr] { return youTip(level, parent); });
            name(i, youText(), kYou.color());
        } else if (w.node) {
            const MapNode n = *w.node;
            mapdraw::node(&p, hits, n.id, l.at(i), big, lookOf(w.node == t.parent ? Tree::Parent : Tree::Top), [this, n] { return nodeTip(n); });
            name(i, shownUser(n), text);
        } else {
            mapdraw::node(&p, hits, QString(), l.at(i), S(7), lookOf(Tree::NotKnown), [] { return tr("Between the top and your parent: not known to OctoMX"); });
            if (unknownRow < 0) unknownRow = i;
            ++unknownRows;
        }
    }
    if (unknownRows > 0)
        name(unknownRow + (unknownRows - 1) / 2,
             l.leftOut ? tr("levels %1 to %2: not known to OctoMX").arg(QString::number(l.unknownFrom), QString::number(l.unknownTo)) : tr("not known to OctoMX"), gray);
}

// the server, with its word under it
void SoulseekView::drawServer(QPainter &p, const QRect &r, const TreeLayout &l, const MapNode &server, QList<MapHit> &hits) const
{
    const QFontMetrics fm(p.font());
    const QRectF a = mapdraw::node(&p, hits, server.id, l.srv, S(15), lookOf(Tree::Server), [this, server] {
        QStringList tip{shownAddress(server.address), tr("your login and your searches")};
        NetRow row;
        row.hasNode = true;
        row.node = server;
        const QString open = openFor(row);
        if (!open.isEmpty()) tip << tr("Open for %1").arg(open);
        return tip.join(QLatin1Char('\n'));
    });
    p.setPen(color(colors::GraphText));
    const int w = fm.horizontalAdvance(serverWord()) + S(4);
    const QRect under(l.serverX - w / 2, int(a.bottom()) + S(2), w, fm.height());
    if (under.bottom() <= r.bottom()) draw::text(&p, under, Qt::AlignHCenter, serverWord());   // [kadfit-618] inside, or not at all
}

// ------------------------------------------------------------------------------------- the searches of others
// Each value of the history is the sum of one step (10 s): times 1000 / stepMs it is per second (Series::scale)
void SoulseekView::drawSearches(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const double perSecond = 1000.0 / qMax(1, history().stepMs);
    mapdraw::history(&p, r, history(), {mapdraw::series(sm::Counter::Passed, kPassed.colorKey, perSecond), mapdraw::series(sm::Counter::Matched, kMatched.colorKey, perSecond)});
    // the last hour: a step the network was off (-1) adds nothing (mapdraw::sumOf)
    const int hour = qMax(1, 3600000 / qMax(1, history().stepMs));
    const qint64 passed = mapdraw::sumOf(history().of(sm::Counter::Passed), hour).sum,
                 matched = mapdraw::sumOf(history().of(sm::Counter::Matched), hour).sum;
    hits << MapHit{QString(), QRectF(r), QString(), [passed, matched] {
                       //: Networks page, Soulseek: numbers of the chart "Searches of others per second"
                       return QStringList{tr("Searches of others in the last hour: %1").arg(fmt::number(passed)), tr("You had files for: %1").arg(fmt::number(matched))}
                           .join(QLatin1Char('\n'));
                   }};
}

NetworkView *createSoulseekView(NetworkTab *tab)
{
    return new SoulseekView(tab);
}

} // namespace mx::ui
