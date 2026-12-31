// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "OctoMX" of the Networks page (docs/designs/network-maps/octomx.md): who is online and to whom this
// computer is linked, messages per minute by kind, the chat rooms, and the list of users.
// [maps-3] On the common base (network_view.h): panes, splitters, the clock of the ages, the colours and the sums over
// the history come from there. What it asks of the window (a user's windows, a room) goes out as OctomxRequests.
// User names stay on the screen with Hide Addresses, in the list, the picture and the tool tips: the classic pages show
// names, and Hide Addresses hides addresses and IDs (ui/kit/address_privacy.h). Not a gap to close.
// [maps-618] F-14 nothing is for the mouse only: a room of the picture (double click) is opened with the keyboard on the
// Chat page, which lists every room; a user's windows open from the list below with the keyboard (its menu); the numbers
// of the two charts are their accessible descriptions (MapCanvas::setDescribedByTips).
#include "ui/pages/maps/view_octomx.h"

#include <QtCore/QSet>
#include <QtGui/QPainter>
#include <QtWidgets/QMenu>

#include <algorithm>
#include <cmath>

#include "mx/maps/octomx_map.h"
#include "mx/services.h"
#include "mx/settings_keys.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/draw.h"
#include "ui/kit/format.h"
#include "ui/kit/scale.h"
#include "ui/kit/selection_menu.h"
#include "ui/pages/chat_page.h"   // ChatRoomView::tr: the menu of a user, in the chat room's released words
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/networks/network_tab.h"

namespace mx::ui {

namespace om = mx::octomxmap;

namespace {
using mapdraw::Look;
using mapdraw::Shape;
namespace colors = keys::colors;

constexpr int kNamesOfOthers = 100;     // with more users known through others, only those of the Hotlist get a name
constexpr int kRateSteps = 30;          // "per minute" is the mean of the last 5 minutes: 30 steps of 10 seconds
// the dotted line between the links and the users known through others, as a share of the picture's width and height
constexpr double kLineAcross = 0.29, kLineDown = 0.37;

// the parts of the map (mx/maps/octomx_map.h); a part that is not there reads as "not told"
const om::Node &octOf(const MapNode &n) { return partOf<om::Node>(n.detail); }
const om::Figures &figuresOf(const NetworkMap &m) { return partOf<om::Figures>(m.detail); }
bool isUser(const MapNode &n) { return octOf(n).kind == om::Kind::User; }
bool isRoom(const MapNode &n) { return octOf(n).kind == om::Kind::Room; }
bool isConnecting(const MapNode &n) { return octOf(n).kind == om::Kind::Connecting; }
bool isLinked(const MapNode &n) { return isUser(n) && octOf(n).link != om::Link::None; }   // a user with a link to you
bool isKnown(const MapNode &n) { return isUser(n) && octOf(n).link == om::Link::None; }    // known through others
bool isLink(const MapNode &n) { return isLinked(n) || isConnecting(n); }
bool isRelayed(const MapNode &n) { return octOf(n).link == om::Link::Relay; }
bool isHot(const MapNode &n) { return octOf(n).hotlist; }
bool isIgnored(const MapNode &n) { return octOf(n).ignored; }

// a user's dot: the state, or the Hotlist (whether a user is linked the place says as well: inside the dotted line or
// outside it). An ignored user has the look of its state: the list and the tool tip say that it is ignored
Look lookOf(const MapNode &n)
{
    if (isHot(n)) return {colors::MapBusy, Shape::Full};
    if (isLinked(n)) return {colors::MapGood, Shape::Full};
    if (isConnecting(n)) return {colors::MapWaiting, Shape::SquareRing};
    return {colors::MapKnown, Shape::Ring};
}
// the line from you to a link: who opened it, or that it goes through another user. Your own calls are the quiet
// lines and need no word of the legend (as on Rats)
Look linkLook(const MapNode &n) { return {isRelayed(n) ? colors::MapRelayed : octOf(n).inbound ? colors::MapThey : colors::MapIdle, Shape::Line}; }
const Look kYou{colors::MapYou, Shape::Full};
// the bars
const QLatin1StringView kReceived = colors::MapKnown, kSent = colors::MapYou, kRoomIn = colors::MapGood, kRoomOther = colors::MapKnown;

UserRef userOf(const NetRow &r)
{
    UserRef u;
    if (!r.hasNode || !isUser(r.node)) return u;
    u.net = Net::Overlay;
    u.id = octOf(r.node).userId;
    u.name = r.node.name;
    if (!r.node.address.endsWith(QLatin1String(".i2p"))) u.address = r.node.address;
    return u;
}

// per minute over the last 5 minutes (a gap, while the network was off, is no time: mapdraw::sumOf). One that comes less
// than once a minute is shown as 1, so that it differs from none at all; the tool tip has the numbers
qint64 perMinute(const MapHistory &h, om::Counter counter)
{
    const mapdraw::Sum s = mapdraw::sumOf(h.of(counter), kRateSteps);
    return s.sum <= 0 ? 0 : qMax<qint64>(1, qRound64(s.perMinute(h.stepMs)));
}
} // namespace

class OctomxView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    explicit OctomxView(NetworkTab *tab) : NetworkView(tab), m_requests(new OctomxRequests(this))
    {
        m_requests->setObjectName(QStringLiteral("octomxRequests"));
    }
    QList<RowColumn> columns() const override;
    QWidget *createPanes(QWidget *parent) override;
    void showMap(const NetworkMap &map, const MapHistory &history) override;
    bool nodeHasRow(const MapNode &n) const override { return !isRoom(n); }
    QString headerWords(const NetworkMap &map) const override;
    void extendMenu(QMenu *menu, const QList<NetRow> &rows) override;

private:
    enum class Wish { Browse, Message, Whois };
    void ask(Wish wish, const UserRef &u);
    void openRoom(const QString &id);

    static QString stateWords(const MapNode &n);
    static QString addressWords(const MapNode &n) { return isRelayed(n) ? words::throughAnotherUser() : shownAddress(n.address); }
    static QString openedWords(const MapNode &n) { return !isLink(n) ? QString() : octOf(n).inbound ? words::theyCalled() : words::youCalled(); }
    static QString linkWords(const MapNode &n);
    static QString lookWords(const Look &look, const MapNode &n);
    QString tipOf(const MapNode &n) const;
    static QString youTip(const NetworkMap &map);

    // the picture of the users, step by step (paintUsers)
    struct Layout {
        QPointF mid;
        double lineX = 0, lineY = 0, edgeX = 0, edgeY = 0;
        QRectF area;                     // [kadfit-618] the canvas: a dot that would leave it stays at its edge
        qint64 most = 1;                 // the most files of a user: the size of a dot
        double size(const MapNode &n) const { return mapdraw::sizeOf(octOf(n).files, most, S(6), S(16)); }
        QPointF spot(const MapNode &n) const;   // where a user's dot goes
    };
    struct Name {
        QRectF dot;
        QString text;
        QColor color;
        int rank;
        qint64 size;
    };
    void paintUsers(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void paintWords(QPainter &p, const QRect &r, const Layout &g, int links, int known, mapdraw::Labels &labels) const;
    void paintLines(QPainter &p, QList<MapHit> &hits, const Layout &g, const QList<const MapNode *> &links) const;
    void paintMessages(QPainter &p, const QRect &r, QList<MapHit> &hits) const;
    void paintRooms(QPainter &p, const QRect &r, QList<MapHit> &hits) const;

    OctomxRequests *m_requests;
    MapCanvas *m_users = nullptr, *m_messages = nullptr, *m_rooms = nullptr;
    MapPane *m_usersPane = nullptr;
};

OctomxRequests *octomxRequests(NetworkView *view)
{
    return view ? view->findChild<OctomxRequests *>(QStringLiteral("octomxRequests"), Qt::FindDirectChildrenOnly) : nullptr;
}

// ------------------------------------------------------------------------------------------------ words

QString OctomxView::stateWords(const MapNode &n)
{
    if (isLinked(n)) return tr("Linked");
    if (isConnecting(n)) return tr("Connecting: not known yet who it is");
    return tr("Through others");
}

// how a link goes: "TCP", "UDP", "I2P", or through another user; nothing for a link the map has no word for
QString OctomxView::linkWords(const MapNode &n)
{
    switch (octOf(n).link) {
    case om::Link::Tcp: return QStringLiteral("TCP");
    case om::Link::Udp: return QStringLiteral("UDP");
    case om::Link::I2p: return QStringLiteral("I2P");
    case om::Link::Relay: return words::relayed();
    case om::Link::Other:
    case om::Link::None: break;
    }
    return QString();
}

// the word of a look in the legend of the users
QString OctomxView::lookWords(const Look &look, const MapNode &n)
{
    if (look.colorKey == colors::MapBusy) return tr("Hotlist");
    if (isLinked(n)) return tr("linked");
    if (isConnecting(n)) return words::waiting();
    return tr("through others");
}

QString OctomxView::tipOf(const MapNode &n) const
{
    QStringList l;
    const QString name = ServerModel::nodeName(Net::Overlay, n);
    l << (name.isEmpty() ? stateWords(n) : name);
    if (isHot(n)) l << tr("On your Hotlist");
    if (isIgnored(n)) l << tr("You ignore this user");
    const om::Node &d = octOf(n);
    if (isLinked(n)) {
        l << (isRelayed(n) ? tr("Linked to you through another user (relayed)") : d.inbound ? tr("Linked to you: they called your computer")
                                                                                             : tr("Linked to you: your computer called"));
        if (d.linkedSince > 0) l << tr("Link up for: %1").arg(durationText(d.linkedSince));
    } else if (isKnown(n)) {
        l << tr("Online, known through other users. How far away is not known");
    }
    if (!n.address.isEmpty() && !isRelayed(n)) {
        //: Networks page, OctoMX, the tool tip of a user. %1: an address; %2: "TCP", "UDP" or "I2P", how the link goes
        l << (isLink(n) && !linkWords(n).isEmpty() ? tr("Address: %1 (%2)").arg(shownAddress(n.address), linkWords(n)) : tr("Address: %1").arg(shownAddress(n.address)));
    }
    if (isUser(n) && d.files >= 0) l << tr("Shared files, as the user says: %1").arg(fmt::number(d.files));
    if (!d.program.isEmpty()) l << tr("Program: %1").arg(withoutAddressesInProgram(d.program, {n.address}));
    if (!d.line.isEmpty()) l << tr("Connection: %1").arg(withoutAddressesInText(coreText(d.line)));   // the user's words
    if (d.onlineSince > 0) l << tr("Online for, as the user says: %1").arg(durationText(d.onlineSince));
    if (d.lastHeard > 0) l << tr("Last heard: %1").arg(ageText(d.lastHeard));
    return l.join(QLatin1Char('\n'));
}

QString OctomxView::youTip(const NetworkMap &map)
{
    const om::Figures &f = figuresOf(map);
    QStringList tip{f.you.isEmpty() ? words::you() : tr("You: %1").arg(f.you)};
    if (f.hidden) tip << tr("Hidden: this network runs only over I2P");
    else tip << tr("Files you share here: %1").arg(fmt::number(f.files));
    return tip.join(QLatin1Char('\n'));
}

QString OctomxView::headerWords(const NetworkMap &map) const
{
    int links = 0, in = 0;
    for (const MapNode &n : map.nodes)
        if (isLinked(n)) {
            ++links;
            in += octOf(n).inbound ? 1 : 0;
        }
    //: header of the OctoMX tab: how many links other computers opened to this one. %1: those opened by others, %n: all links
    return links > 0 ? tr("%1 of %n link(s) opened by others", nullptr, links).arg(fmt::number(in)) : QString();
}

// ------------------------------------------------------------------------------------------------ list

QList<RowColumn> OctomxView::columns() const
{
    // a row without a node: a bootstrap peer that is not linked, or the map is not read
    const ColumnList::Color rowColor = [](const NetRow &r) { return r.hasNode ? lookOf(r.node).color() : QColor(); };
    ColumnList l(rowColor);
    //: column of the list of users: "Hotlist" or "Ignored"
    l.add(tr("List"), 56, [](const NetRow &r) { return !r.hasNode ? QString() : isIgnored(r.node) ? tr("Ignored") : isHot(r.node) ? tr("Hotlist") : QString(); });
    l.add(tr("State"), 100, [](const NetRow &r) {
        if (r.hasNode) return isConnecting(r.node) ? tr("Connecting...") : stateWords(r.node);
        const QString s = ServerModel::serverStatusText(r.server);
        return s.isEmpty() ? tr("Not connected") : s;
    });
    l.add(tr("Address"), 150, [](const NetRow &r) { return r.hasNode ? addressWords(r.node) : ServerModel::rowAddress(r); }).fill();
    l.add(tr("Opened"), 80, [](const NetRow &r) { return r.hasNode ? openedWords(r.node) : QString(); });
    l.add(tr("Link"), 56, [](const NetRow &r) { return r.hasNode && isLink(r.node) ? linkWords(r.node) : QString(); });
    l.add(tr("Files"), 60, [](const NetRow &r) { return r.hasNode && isUser(r.node) && octOf(r.node).files >= 0 ? fmt::number(octOf(r.node).files) : QString(); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(r.hasNode && isUser(r.node) ? octOf(r.node).files : qint64(-1)); });
    // the ages on the view's clock: they stand still while the tab is paused. Sorted by the time itself: the shortest first
    l.add(tr("Online For"), 84, [this](const NetRow &r) { return durationText(octOf(r.node).onlineSince); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(-octOf(r.node).onlineSince); });
    l.add(tr("Last Heard"), 84, [this](const NetRow &r) { return r.hasNode ? ageText(octOf(r.node).lastHeard) : QString(); })
        .right()
        .sortBy([](const NetRow &r) { return QVariant(r.hasNode ? -octOf(r.node).lastHeard : qint64(0)); });
    QList<RowColumn> list = l.list();
    RowColumn name = columns::name(150);
    name.color = rowColor;
    list.prepend(name);
    return list;
}

// a request leaves the view; while nobody listens (the window has not connected it), the view does it itself
void OctomxView::ask(Wish wish, const UserRef &u)
{
    switch (wish) {   // the Networks page connects them to the window (NetworksPage::connectRequests())
    case Wish::Browse: emit m_requests->browse(u); break;
    case Wish::Message: emit m_requests->message(u); break;
    case Wish::Whois: emit m_requests->whois(u); break;
    }
}

void OctomxView::extendMenu(QMenu *menu, const QList<NetRow> &rows)
{
    QList<UserRef> users;
    QStringList ids;
    bool allIgnored = true;
    for (const NetRow &r : rows) {
        const UserRef u = userOf(r);
        if (!u.isValid()) continue;
        users << u;
        ids << r.id;
        allIgnored = allIgnored && core()->users()->isIgnored(u);
    }
    const UserRef one = users.value(0);
    const int count = int(rows.size()), can = one.isValid() ? core()->users()->userActions(one) : 0;
    menu->addSeparator();
    auto single = [&](const QString &text, int needs, Wish wish) {
        QAction *a = menu->addAction(text, this, [this, one, wish] { ask(wish, one); });
        a->setEnabled(can & needs);
        selmenu::oneRow(a, count);
    };
    single(ChatRoomView::tr("Browse"), UserService::CanBrowseUser, Wish::Browse);
    single(ChatRoomView::tr("Send Message"), UserService::CanMessageUser, Wish::Message);
    single(ChatRoomView::tr("Whois"), UserService::CanWhoisUser, Wish::Whois);
    QAction *hot = menu->addAction(ChatRoomView::tr("Add To Hotlist"), this, [this, users] {
        for (const UserRef &u : users) core()->users()->addToHotlist(u);
    });
    // Unignore when every one of them is ignored, as in a chat room
    const bool off = !users.isEmpty() && allIgnored;
    QAction *ign = menu->addAction(off ? ChatRoomView::tr("Unignore") : ChatRoomView::tr("Ignore"), this, [this, users, off] {
        for (const UserRef &u : users) core()->users()->ignore(u, !off);
    });
    for (QAction *a : {hot, ign}) {
        a->setEnabled(!users.isEmpty());
        selmenu::targets(a, ids);
    }
}

// ------------------------------------------------------------------------------------------------ panes

QWidget *OctomxView::createPanes(QWidget *parent)
{
    QSplitter *across = addSplitter(Qt::Horizontal, parent, QStringLiteral("panes"), {680, 330});
    m_users = addCanvas(QStringLiteral("users"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintUsers(p, r, hits); });
    m_messages = addCanvas(QStringLiteral("messages"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintMessages(p, r, hits); }, NoRows);
    m_messages->setDescribedByTips(true);   // [maps-618] F-14 the numbers for a screen reader
    m_rooms = addCanvas(QStringLiteral("rooms"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) { paintRooms(p, r, hits); }, NoRows);
    m_rooms->setDescribedByTips(true);
    connect(m_rooms, &MapCanvas::activated, this, &OctomxView::openRoom);
    m_usersPane = addPane(across, m_users, tr("Users online (size = shared files)"));
    QSplitter *right = addSplitter(Qt::Vertical, across, QStringLiteral("panesRight"), {150, 150});
    addPane(right, m_messages, tr("Messages per minute"))->setLegend({{QString(kReceived), tr("received")}, {QString(kSent), tr("sent", "messages")}});
    addPane(right, m_rooms, tr("Chat rooms by users"))->setLegend({{QString(kRoomIn), tr("you are in")}, {QString(kRoomOther), tr("others")}});
    return across;
}

void OctomxView::showMap(const NetworkMap &map, const MapHistory &history)
{
    // the legend of the users names every look of the picture, and no other: the states first, then the lines
    QList<LegendEntry> dots, lines;
    QSet<QString> had;
    auto note = [&](QList<LegendEntry> &into, const Look &look, const QString &text) {
        const LegendEntry e = legendEntry(look, text);
        if (!had.contains(e.colorKey + QString::number(int(e.shape)))) into << e;
        had << e.colorKey + QString::number(int(e.shape));
    };
    QList<const MapNode *> users;
    for (const MapNode &n : map.nodes)
        if (!isRoom(n)) users << &n;
    // the order of the legend: linked, through others, connecting, then the lists
    std::stable_sort(users.begin(), users.end(), [](const MapNode *a, const MapNode *b) {
        const auto rank = [](const MapNode &n) { return isHot(n) ? 3 : isLinked(n) ? 0 : isKnown(n) ? 1 : 2; };
        return rank(*a) < rank(*b);
    });
    for (const MapNode *n : std::as_const(users)) {
        note(dots, lookOf(*n), lookWords(lookOf(*n), *n));
        if (isLink(*n) && (octOf(*n).inbound || isRelayed(*n))) note(lines, linkLook(*n), isRelayed(*n) ? words::relayed() : words::theyCalled());
    }
    std::stable_sort(lines.begin(), lines.end(), [](const LegendEntry &a, const LegendEntry &b) { return a.colorKey == colors::MapThey && b.colorKey != colors::MapThey; });
    m_usersPane->setLegend(dots + lines);
    // [maps-3] a picture without anything to draw says why; the network's own state is the frame's sentence
    setHint(m_messages, history.series.isEmpty() ? words::firstNumbers() : QString());
    //: Networks page, OctoMX, in place of the picture of the chat rooms: no room list has come yet
    setHint(m_rooms, users.size() == map.nodes.size() ? tr("No chat room is known yet.") : QString());
}

void OctomxView::openRoom(const QString &id)
{
    for (const MapNode &n : map().nodes) {
        if (!isRoom(n) || n.id != id) continue;
        // the Chat page joins it (it has a limit of rooms), or fronts it when it is open there. The map stays on the screen
        // while a room is being entered: its bar turns green. [maps-618] by its id exactly (a name may be another room's);
        // the name, as a map holds an outside text, is what the Chat page says
        const QString roomId = om::roomIdOf(n);
        const QString shown = mapText(n.name);
        emit m_requests->enterRoom(roomId, shown.isEmpty() ? mapText(roomId) : shown, octOf(n).joined);
        return;
    }
}

// ------------------------------------------------------------------------------------------------ the users
// You in the middle. Inside the dotted line the links, outside it who is known through others: how far away they are is
// not known, so their distance from the line says nothing. Place and distance come from the user's id

// a dot's place: the angle from the first four bytes of the id, the distance from the next four
QPointF OctomxView::Layout::spot(const MapNode &n) const
{
    const double a = mapdraw::angleOf(n.place, n.id);
    const double t = mapdraw::angleOf(n.place, n.id + QLatin1Char('+'), n.place.size() >= 8 ? 32 : 0) / (2 * M_PI);
    const double from = isLink(n) ? 0.45 : 1.14, to = 0.9;
    const double x0 = lineX * from, y0 = lineY * from;
    const double x1 = isLink(n) ? lineX * to : qMax(x0, edgeX), y1 = isLink(n) ? lineY * to : qMax(y0, edgeY);
    const QPointF at = mid + QPointF(std::cos(a) * (x0 + (x1 - x0) * t), std::sin(a) * (y0 + (y1 - y0) * t));
    // [kadfit-618] a low canvas (a low window) has less room up and down than the line and the rings need: a dot that would
    // leave it stays at its edge (6.17 drew it half outside). A dot inside does not move
    const double half = size(n) / 2 + 0.01;              // (and a hair: the edge of a dot stays inside after rounding)
    const QRectF room = area.adjusted(half, half, -half, -half);
    return {qBound(room.left(), at.x(), qMax(room.left(), room.right())), qBound(room.top(), at.y(), qMax(room.top(), room.bottom()))};
}

void OctomxView::paintUsers(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    Layout g;
    g.mid = QRectF(r).center();
    g.lineX = r.width() * kLineAcross;
    g.lineY = r.height() * kLineDown;
    g.edgeX = r.width() / 2.0 - S(12);
    g.edgeY = r.height() / 2.0 - S(12);
    g.area = QRectF(r);

    QList<const MapNode *> links, known;
    qint64 most = 1;
    for (const MapNode &n : map().nodes) {
        if (isRoom(n)) continue;
        (isLink(n) ? links : known) << &n;
        most = qMax(most, octOf(n).files);
    }
    g.most = most;
    mapdraw::Labels labels(&p, r);
    paintWords(p, r, g, int(links.size()), int(known.size()), labels);   // the words of the picture first: no name covers them
    paintLines(p, hits, g, links);

    const NetworkMap shown = map();
    const QRectF you = mapdraw::node(&p, hits, QString(), g.mid, S(12), kYou, [shown] { return youTip(shown); });
    labels.block(you);

    QList<Name> names;
    const bool nameOthers = known.size() <= kNamesOfOthers;
    for (const QList<const MapNode *> *l : {&known, &links})
        for (const MapNode *n : *l) {
            const Look look = lookOf(*n);
            const MapNode node = *n;
            const qint64 files = octOf(*n).files;
            const QRectF d = mapdraw::node(&p, hits, n->id, g.spot(*n), g.size(*n), look, [this, node] { return tipOf(node); });
            labels.block(d);
            if (isHot(*n) || isLink(*n) || nameOthers)
                names << Name{d, ServerModel::nodeName(Net::Overlay, *n), isHot(*n) ? look.color() : isLink(*n) ? color(colors::GraphText) : color(colors::MapIdle), isHot(*n) ? 0 : isLink(*n) ? 1 : 2, files};
        }
    labels.put(you, words::you(), kYou.color());
    std::stable_sort(names.begin(), names.end(), [](const Name &a, const Name &b) { return a.rank != b.rank ? a.rank < b.rank : a.size > b.size; });
    for (const Name &n : std::as_const(names)) labels.put(n.dot, n.text, n.color);
}

// the dotted line and the quiet words of the picture
void OctomxView::paintWords(QPainter &p, const QRect &r, const Layout &g, int links, int known, mapdraw::Labels &labels) const
{
    if (r.height() < S(90)) return;
    const QFontMetrics fm(p.font());
    const QColor quiet = color(colors::MapIdle);
    auto say = [&](const QRect &where, int align, const QString &text) {
        const QString s = fmt::elide(text, fm, where.width());
        const int w = fm.horizontalAdvance(s);
        const QRect a(align == Qt::AlignHCenter ? where.center().x() - w / 2 : where.left(), where.top(), w + S(2), where.height());
        p.fillRect(a, color(colors::GraphBackground));
        p.setPen(quiet);
        draw::text(&p, a, Qt::AlignLeft, s);
        labels.block(a);
    };
    const int th = fm.height();
    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(quiet, uiLine(), Qt::DotLine));
    p.drawEllipse(g.mid, g.lineX, g.lineY);
    p.restore();
    say(QRect(int(g.mid.x() - g.lineX), int(g.mid.y() - g.lineY) - th / 2, int(2 * g.lineX), th), Qt::AlignHCenter, tr("linked to you"));
    if (known > 0) {
        const int leftOut = map().nodesLeftOut;
        say(QRect(r.left() + S(6), r.bottom() - th - S(2), r.width() - S(12), th), Qt::AlignLeft,
            leftOut <= 0 ? tr("outside the line: online, known through other users")
                         //: Networks page, OctoMX, under the picture of the users. %1: "40 of 2,412 shown"
                         : tr("outside the line: online, known through other users (%1)").arg(words::shownOf(links + known, links + known + leftOut)));
    }
    if (links + known == 0) say(QRect(r.left() + S(6), int(g.mid.y()) + S(24), r.width() - S(12), th), Qt::AlignHCenter, tr("no other user yet"));
}

// a line from you to every link; those through another user broken, and last: no other line hides them
void OctomxView::paintLines(QPainter &p, QList<MapHit> &hits, const Layout &g, const QList<const MapNode *> &links) const
{
    for (const bool relayed : {false, true})
        for (const MapNode *n : links)
            if (isRelayed(*n) == relayed) mapdraw::line(&p, hits, g.mid, g.spot(*n), linkLook(*n), relayed ? Qt::DashLine : Qt::SolidLine);
}

// ------------------------------------------------------------------------------------------------ the bars

void OctomxView::paintMessages(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    const QString titles[om::kMessages] = {tr("Presence"), tr("Room list"), tr("Rooms"), tr("Searches"), tr("Relayed"), tr("Hash links")};
    const QString what[om::kMessages] = {
        tr("Every user says about once a minute that they are online"),
        tr("The members of a chat room tell the others that it is there"),
        tr("Chat, and who is in a room; also of rooms you are not in and only pass on"),
        tr("Searches for files, by words or for more sources"),
        tr("Private messages and calls for users without a direct link, passed on by others"),
        tr("Which hashes of different networks belong to the same file"),
    };
    const bool hidden = figuresOf(map()).hidden;
    const MapHistory &h = history();
    QList<mapdraw::Bar> rows;
    for (int k = 0; k < om::kMessages; ++k) {
        const om::Message m = om::Message(k);
        if (!om::speaksOf(m, hidden)) continue;
        const om::Counter in = om::counterOf(m, false, hidden), out = om::counterOf(m, true, hidden);
        mapdraw::Bar b;
        b.label = titles[k];
        b.values = {perMinute(h, in), perMinute(h, out)};
        b.colorKeys = QStringList{QString(kReceived), QString(kSent)};
        const QList<qint64> got = h.of(in), sent = h.of(out);
        b.makeTip = [title = titles[k], what = what[k], got, sent] {
            return QStringList{title, what,
                               tr("Last 5 minutes: %1 received, %2 sent").arg(fmt::number(mapdraw::sumOf(got, kRateSteps).sum), fmt::number(mapdraw::sumOf(sent, kRateSteps).sum)),
                               tr("Last hour: %1 received, %2 sent").arg(fmt::number(mapdraw::sumOf(got).sum), fmt::number(mapdraw::sumOf(sent).sum))}
                .join(QLatin1Char('\n'));
        };
        rows << b;
    }
    mapdraw::bars(&p, r, rows, true, &hits);
}

void OctomxView::paintRooms(QPainter &p, const QRect &r, QList<MapHit> &hits) const
{
    QList<const MapNode *> rooms;
    for (const MapNode &n : map().nodes)
        if (isRoom(n)) rooms << &n;
    // [maps-618] F-4: the rooms the user is in first (octomx.md: "the 40 largest rooms and all joined ones"), then by users;
    // what does not fit is counted by bars() ("and 12 more")
    std::stable_sort(rooms.begin(), rooms.end(), [](const MapNode *a, const MapNode *b) {
        return octOf(*a).joined != octOf(*b).joined ? octOf(*a).joined : octOf(*a).users > octOf(*b).users;
    });
    QList<mapdraw::Bar> rows;
    for (const MapNode *n : std::as_const(rooms)) {
        const om::Node &d = octOf(*n);
        const bool in = d.joined;
        mapdraw::Bar b;
        b.label = ServerModel::nodeName(Net::Overlay, *n);   // a room's name, chosen by its owner
        b.id = n->id;
        b.values = {d.users};
        b.colorKeys = QStringList{QString(in ? kRoomIn : kRoomOther)};
        b.makeTip = [name = b.label, topic = withoutAddressesInText(d.topic), users = d.users, in] {
            QStringList tip{name};
            if (!topic.isEmpty()) tip << topic;
            tip << tr("Users: %1. The number can be a few minutes old").arg(fmt::number(users))
                << (in ? tr("You are in this room. Double click: show it") : tr("Double click: enter this room"));
            return tip.join(QLatin1Char('\n'));
        };
        rows << b;
    }
    mapdraw::bars(&p, r, rows, false, &hits);
}

NetworkView *createOctomxView(NetworkTab *tab)
{
    return new OctomxView(tab);
}

} // namespace mx::ui
