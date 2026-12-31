// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab of the OctoMX network with the demo core (docs/designs/network-maps/octomx.md): picture and list belong
// together, the entries of a user, the rooms, hidden addresses, Pause, what stands there without a map, every scale and
// theme, and a picture of 2 000 users.
// [maps-3] On the common base: the look of every user and every line (marks and pixels), the legend against the picture,
// the rates over the history with its gaps, the ages on the one clock that Pause stops, an unchanged map that is not
// drawn again, the requests that leave the view (OctomxRequests), the names of the panes (tests/ui/map_test_util.h).
// Every map of a test is made by the builders at the top: the one place that knows the fields of the model.
#include <QtCore/QCryptographicHash>
#include <QtCore/QRegularExpression>
#include <QtCore/QScopeGuard>
#include <QtCore/QTemporaryDir>
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMenu>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>

#include <algorithm>
#include <cmath>

#include "map_tab_checks.h"
#include "map_test_util.h"
#include "mock/maps/demo_util.h"
#include "uib_helpers.h"
#include "mx/maps/octomx_map.h"
#include "mx/settings_keys.h"
#include "ui/dialogs/browse_window.h"
#include "ui/dialogs/user_windows.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/format.h"
#include "ui/kit/list_view.h"
#include "ui/kit/scale.h"
#include "ui/kit/selection_menu.h"
#include "ui/kit/theme.h"
#include "ui/kit/theme_manager.h"
#include "ui/kit/translation.h"
#include "ui/models/network_tree_model.h"
#include "ui/models/server_model.h"
#include "ui/pages/chat_page.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/network_view.h"
#include "ui/pages/maps/view_octomx.h"
#include "ui/pages/networks/network_tab.h"
#include "ui/pages/networks_page.h"

using namespace mx;
using namespace mx::ui;
namespace om = mx::octomxmap;
using mapdraw::Look;
using mapdraw::Shape;
namespace colors = mx::keys::colors;

namespace {
// ------------------------------------------------------------------------------------- the builders of maps
constexpr qint64 kNow = 1'800'000'000'000;

QByteArray hashOf(const QString &s) { return QCryptographicHash::hash(s.toUtf8(), QCryptographicHash::Sha256); }
// [maps-2] the part of a node (mx/maps/octomx_map.h); a node without one reads as a Node of nothing
const om::Node &oct(const MapNode &n)
{
    static const om::Node none;
    const om::Node *d = n.detail.get<om::Node>();
    return d ? *d : none;
}
template<typename F> MapNode with(MapNode n, F change)
{
    om::Node d = oct(n);
    change(d);
    n.detail = d;
    return n;
}
// a user known through others
MapNode knownUser(const QString &name, qint64 files = 10)
{
    MapNode n;
    om::Node d;
    n.id = QStringLiteral("user:") + QString::fromLatin1(hashOf(name).toHex());
    d.kind = om::Kind::User;
    n.name = name;
    d.files = files;
    n.place = hashOf(name).left(8);
    d.userId = QString::fromLatin1(hashOf(name).toHex());
    n.detail = d;
    return n;
}
// a user linked to this computer: transport "tcp", "udp" or "relay"
MapNode linkedUser(const QString &name, const char *transport, bool inbound, qint64 files = 10)
{
    MapNode n = knownUser(name, files);
    n.id = QString::fromLatin1(hashOf(QStringLiteral("node ") + name).toHex());
    const om::Link link = qstrcmp(transport, "relay") == 0 ? om::Link::Relay : qstrcmp(transport, "udp") == 0 ? om::Link::Udp : om::Link::Tcp;
    if (link != om::Link::Relay) n.address = mx::mock::demo::docAddress(hashOf(name).at(0) & 0x7f, 6699);
    return with(n, [&](om::Node &d) {
        d.link = link;
        d.inbound = inbound;
    });
}
// a link whose hello has not come
MapNode connecting(const QString &seed)
{
    MapNode n;
    om::Node d;
    n.id = QString::fromLatin1(hashOf(seed).toHex());
    d.kind = om::Kind::Connecting;
    d.link = om::Link::Tcp;
    d.inbound = true;
    n.address = mx::mock::demo::docAddress(600, 50931);
    n.place = hashOf(seed).left(8);
    n.detail = d;
    return n;
}
MapNode hot(MapNode n) { return with(n, [](om::Node &d) { d.hotlist = true; }); }
MapNode ignored(MapNode n) { return with(n, [](om::Node &d) { d.ignored = true; }); }
MapNode timed(MapNode n, qint64 since, qint64 heard, qint64 online)
{
    return with(n, [&](om::Node &d) {
        d.linkedSince = since;
        d.lastHeard = heard;
        d.onlineSince = online;
    });
}
MapNode room(const QString &name, int users, bool joined)
{
    MapNode n;
    om::Node d;
    n.id = om::roomNodeId(name);   // [maps-618] as the writer makes it: the id exactly, as safe text
    d.kind = om::Kind::Room;
    d.joined = joined;
    n.name = name;
    d.users = users;
    n.detail = d;
    return n;
}
NetworkMap mapOf(const QList<MapNode> &nodes, bool hidden = false, int leftOut = 0)
{
    NetworkMap m;
    m.id = mapIdOf(Net::Overlay);
    m.taken = kNow;
    om::Figures f;
    f.you = QStringLiteral("me_00000");
    f.files = 3;
    f.hidden = hidden;
    m.detail = f;
    m.nodes = nodes;
    m.nodesLeftOut = leftOut;
    return m;
}
// the figures and the map's own facts the tests read
bool isRoom(const MapNode &n) { return oct(n).kind == om::Kind::Room; }
bool isKnown(const MapNode &n) { return oct(n).kind == om::Kind::User && oct(n).link == om::Link::None; }
bool isLinkOf(const MapNode &n) { return oct(n).link != om::Link::None; }
bool joinedRoom(const MapNode &n) { return oct(n).joined; }
// a history of one counter: `values` steps of 10 s
void setCounter(MapHistory &h, om::Message kind, bool sent, bool hidden, const QList<qint64> &values) { h.series.insert(int(om::counterOf(kind, sent, hidden)), values); }
} // namespace

class TstMapOctomx : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    uib::App m_app;
    int m_profile = 0;

    NetworksPage *page() const { return qobject_cast<NetworksPage *>(m_app.mw->page(QStringLiteral("networks"))); }
    NetworkTab *tab() const { return page()->tab(Net::Overlay); }
    MapCanvas *canvas(const char *name) const { return tab()->findChild<MapCanvas *>(QLatin1String(name)); }
    MapCanvas *users() const { return canvas("mapUsers_octomx"); }
    MapCanvas *messages() const { return canvas("mapMessages_octomx"); }
    MapCanvas *rooms() const { return canvas("mapRooms_octomx"); }
    static MapPane *paneOf(QWidget *content) { return qobject_cast<MapPane *>(content->parentWidget()); }
    NetworkMap demo() const { return m_app.core->network()->networkMap(mapIdOf(Net::Overlay)); }
    MapHistory demoHistory() const { return m_app.core->network()->mapHistory(mapIdOf(Net::Overlay)); }
    void showDemo() const { tab()->showMap(demo(), demoHistory()); }
    void open()
    {
        m_app.start(m_dir.filePath(QString::number(++m_profile)));
        m_app.mw->showPage(QStringLiteral("networks"));
        QVERIFY(page()->selectSubTab(QStringLiteral("octomx")));
        QVERIFY(users() && messages() && rooms());
    }
    static const MapNode *find(const NetworkMap &m, const QString &name)
    {
        for (const MapNode &n : m.nodes)
            if (n.name == name) return &n;
        return nullptr;
    }
    // a dot's mark, or a bar's row (bars note no look)
    static MapHit hitOf(MapCanvas *c, const QString &id)
    {
        if (const MapHit *h = maptest::markOf(c, id)) return *h;
        for (const MapHit &h : c->hits())
            if (h.id == id) return h;
        return {};
    }
    QString cell(const QString &id, const char *title) const
    {
        const ServerModel *m = tab()->model();
        for (int c = 0; c < m->columnCount(); ++c)
            if (m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString() == QLatin1String(title))
                return m->indexOf(id).siblingAtColumn(c).data().toString();
        return QStringLiteral("no such column");
    }
    // how many pixels of the middle line of a bar row have this colour (probe colours: each key its own)
    static int pixelsOf(MapCanvas *c, const MapHit &row, const QColor &want)
    {
        const QImage im = c->picture().toImage();
        const qreal ratio = c->picture().devicePixelRatio();
        int n = 0;
        for (qreal y = row.area.top() + 1; y < row.area.bottom() - 1; y += 1) {
            int here = 0;
            for (qreal x = row.area.left(); x < row.area.right(); x += 1)
                here += im.pixelColor((QPointF(x, y) * ratio).toPoint()) == want ? 1 : 0;
            n = qMax(n, here);
        }
        return n;
    }
    static NetworkMap bigMap(int n)
    {
        QList<MapNode> nodes;
        for (int i = 0; i < n; ++i) {
            const QString name = QStringLiteral("somebody_%1").arg(QString::number(i).rightJustified(5, QLatin1Char('0')));
            MapNode u = i < 50 ? linkedUser(name, "tcp", i % 2 == 0) : knownUser(name);
            u = with(u, [i](om::Node &d) { d.files = i == 0 ? Q_INT64_C(9000000000000000000) : i; });   // a wild claim
            nodes << u;
        }
        return mapOf(nodes);
    }
    // the look every user must have, written here and not taken from the view
    static Look wantedLook(const MapNode &n)
    {
        if (oct(n).hotlist) return {colors::MapBusy, Shape::Full};
        if (oct(n).kind == om::Kind::User && oct(n).link != om::Link::None) return {colors::MapGood, Shape::Full};
        if (oct(n).kind == om::Kind::Connecting) return {colors::MapWaiting, Shape::SquareRing};
        return {colors::MapKnown, Shape::Ring};
    }
    static QLatin1StringView wantedLine(const MapNode &n)
    {
        return oct(n).link == om::Link::Relay ? colors::MapRelayed : oct(n).inbound ? colors::MapThey : colors::MapIdle;
    }

private slots:
    void init() { open(); }
    void cleanup() { m_app.stop(); }

    void everyUserIsADotAndARow()
    {
        const NetworkMap m = demo();
        QVERIFY(m.nodes.size() > 40);
        int people = 0;
        for (const MapNode &n : m.nodes) {
            const bool row = tab()->model()->indexOf(n.id).isValid();
            QCOMPARE(row, !isRoom(n));
            if (isRoom(n)) continue;
            ++people;
            const MapHit h = hitOf(users(), n.id);
            QCOMPARE(h.id, n.id);
            QVERIFY(QRectF(QPointF(0, 0), QSizeF(users()->contentsRect().size())).contains(h.area));
            QVERIFY2(n.name.isEmpty() || h.tipText().startsWith(n.name), qPrintable(h.tipText()));
        }
        QCOMPARE(maptest::nodes(users()).size(), people);
        // inside the line only links, outside it only the others
        const QRectF r(QPointF(0, 0), QSizeF(users()->contentsRect().size()));
        for (const MapNode &n : m.nodes) {
            if (isRoom(n)) continue;
            const QPointF at = hitOf(users(), n.id).area.center() - r.center();
            const double far = std::hypot(at.x() / (r.width() * 0.29), at.y() / (r.height() * 0.37));
            QVERIFY2(isKnown(n) ? far > 1.0 : far < 1.0, qPrintable(n.name));
        }
        // the bootstrap peer that is not linked is a row and no dot
        const QString boot = QStringLiteral("198.51.100.240:6699");
        QVERIFY(tab()->model()->indexOf(boot).isValid());
        QVERIFY(!maptest::markOf(users(), boot));
        QCOMPARE(cell(boot, "State"), QStringLiteral("Not connected"));
    }

    void whatTheListSays()
    {
        const NetworkMap m = demo();
        const MapNode *in = find(m, QStringLiteral("marmotwanderer_20391")), *out = find(m, QStringLiteral("mapleleaf_12018")),
                      *relay = find(m, QStringLiteral("driftwood_59762")), *known = find(m, QStringLiteral("helping_holly_88120"));
        QVERIFY(in && out && relay && known);
        QCOMPARE(cell(in->id, "Opened"), QStringLiteral("they called"));
        QCOMPARE(cell(in->id, "List"), QStringLiteral("Hotlist"));
        QCOMPARE(cell(in->id, "Link"), QStringLiteral("TCP"));
        QCOMPARE(cell(in->id, "State"), QStringLiteral("Linked"));
        QCOMPARE(cell(out->id, "Opened"), QStringLiteral("you called"));
        QCOMPARE(cell(out->id, "Link"), QStringLiteral("UDP"));
        QCOMPARE(cell(out->id, "Files"), fmt::number(1584));
        QCOMPARE(cell(relay->id, "Link"), QStringLiteral("relayed"));
        QCOMPARE(cell(relay->id, "Address"), QStringLiteral("through another user"));
        QCOMPARE(cell(known->id, "State"), QStringLiteral("Through others"));
        QCOMPARE(cell(known->id, "Opened"), QString());
        QCOMPARE(cell(known->id, "Files"), QStringLiteral("412"));
        QVERIFY(hitOf(users(), known->id).tipText().contains(QStringLiteral("as the user says")));
        const MapNode *fresh = nullptr;
        for (const MapNode &n : m.nodes)
            if (oct(n).kind == om::Kind::Connecting) fresh = &n;
        QVERIFY(fresh);
        QCOMPARE(cell(fresh->id, "State"), QStringLiteral("Connecting..."));
    }

    // [maps-2] a link over a transport the map has no name for (om::Link::Other): no words for it, and the tip has the
    // address alone, without empty brackets
    void aLinkOfAnotherKind()
    {
        MapNode n = with(linkedUser(QStringLiteral("elsewhere"), "tcp", true), [](om::Node &d) { d.link = om::Link::Other; });
        tab()->showMap(mapOf({n}), {});
        QCOMPARE(cell(n.id, "Link"), QString());
        QCOMPARE(cell(n.id, "State"), QStringLiteral("Linked"));
        const QString tip = hitOf(users(), n.id).tipText();
        QVERIFY2(tip.contains(QStringLiteral("Address: ") + n.address + QLatin1Char('\n')) && !tip.contains(QStringLiteral("()")), qPrintable(tip));
    }

    // [maps-3] the header: how many links others opened, one sentence with its plural
    void theHeader()
    {
        tab()->showMap(mapOf({linkedUser(QStringLiteral("a"), "tcp", true)}), {});
        // the English plural forms (translations/octomx_en.ts, loaded by every program of the interface, also here)
        const QString one = tab()->view()->headerWords(mapOf({linkedUser(QStringLiteral("a"), "tcp", true)}));
        QCOMPARE(one, QStringLiteral("1 of 1 link opened by others"));
        const NetworkMap three = mapOf({linkedUser(QStringLiteral("a"), "tcp", true), linkedUser(QStringLiteral("b"), "udp", false),
                                        linkedUser(QStringLiteral("c"), "relay", false), knownUser(QStringLiteral("d"))});
        tab()->showMap(three, {});
        const QString words = tab()->view()->headerWords(three);
        QCOMPARE(words, QStringLiteral("1 of 3 links opened by others"));
        QVERIFY2(tab()->stateText().endsWith(QStringLiteral(", ") + words), qPrintable(tab()->stateText()));
        QVERIFY(tab()->view()->headerWords(mapOf({})).isEmpty());
    }

    // [maps-3] every user has the look of its state or of its list, every line the look of who opened the link; "You" is
    // in the middle; the legend names what is drawn and nothing else; the pixels have those colours
    void eachUserHasTheLookOfItsState()
    {
        maptest::setProbeColors(m_app.core->settings());
        const NetworkMap built = mapOf({linkedUser(QStringLiteral("out"), "udp", false), linkedUser(QStringLiteral("in"), "tcp", true),
                                        linkedUser(QStringLiteral("relayed"), "relay", false), connecting(QStringLiteral("new one")),
                                        hot(knownUser(QStringLiteral("hot known"))), hot(linkedUser(QStringLiteral("hot linked"), "tcp", false)),
                                        ignored(linkedUser(QStringLiteral("ignored"), "udp", true)), knownUser(QStringLiteral("known")),
                                        room(QStringLiteral("lobby"), 12, true), room(QStringLiteral("music"), 40, false)});
        for (const NetworkMap &m : {demo(), built, mapOf({linkedUser(QStringLiteral("only"), "udp", false)})}) {
            tab()->showMap(m, {});
            QSet<QString> lines;
            for (const MapNode &n : m.nodes) {
                if (isRoom(n)) continue;
                const MapHit *h = maptest::markOf(users(), n.id);
                QVERIFY2(h, qPrintable(n.name + QLatin1String(" is not drawn")));
                QVERIFY2(h->look == wantedLook(n), qPrintable(n.name + QLatin1String(": ") + maptest::lookName(h->look)));
                if (isLinkOf(n)) lines << QString(wantedLine(n));
            }
            QSet<QString> drawnLines, centre;
            for (const MapHit &h : maptest::marks(users())) {
                if (h.look.shape == Shape::Line) drawnLines << QString(h.look.colorKey);
                else if (h.id.isEmpty()) centre << maptest::lookName(h.look);
            }
            QCOMPARE(drawnLines, lines);
            QCOMPARE(centre, QSet<QString>{QStringLiteral("colors/mapYou Full")});
            // your own calls are the quiet lines, "You" needs no word
            const QString lies = maptest::legendLies(users(), paneOf(users()), {}, {QStringLiteral("colors/mapYou Full"), QStringLiteral("colors/mapIdle Line")});
            QVERIFY2(lies.isEmpty(), qPrintable(lies));
            int checked = 0;
            const QString wrong = maptest::pixelsLie(users(), &checked);
            QVERIFY2(wrong.isEmpty() && checked > 0, qPrintable(wrong));
        }
        // the demo has every look: the legend has its words for them
        showDemo();
        QStringList words;
        for (const LegendEntry &e : paneOf(users())->legend()) words << e.text;
        QCOMPARE(words, (QStringList{QStringLiteral("linked"), QStringLiteral("through others"), QStringLiteral("waiting"), QStringLiteral("Hotlist"),
                                     QStringLiteral("they called"), QStringLiteral("relayed")}));
        // the rooms: those you are in in mapGood, the others in mapKnown
        const NetworkMap shownMap = demo();
        for (const MapNode &n : shownMap.nodes) {
            if (!isRoom(n) || hitOf(rooms(), n.id).id.isEmpty()) continue;
            const MapHit row = hitOf(rooms(), n.id);
            const QColor want = QColor(maptest::probeColors().value(QString(joinedRoom(n) ? colors::MapGood : colors::MapKnown)));
            const QColor other = QColor(maptest::probeColors().value(QString(joinedRoom(n) ? colors::MapKnown : colors::MapGood)));
            QVERIFY2(pixelsOf(rooms(), row, want) > 0 && pixelsOf(rooms(), row, other) == 0, qPrintable(n.name));
        }
        maptest::clearProbeColors(m_app.core->settings());
    }

    void pictureAndListBelongTogether()
    {
        const QString id = find(demo(), QStringLiteral("pixelcat_00030"))->id;
        const QPointF at = hitOf(users(), id).area.center() + QPointF(users()->contentsRect().topLeft());
        const int draws = users()->draws();
        QTest::mouseClick(users(), Qt::LeftButton, {}, at.toPoint());
        QCOMPARE(tab()->list()->selectedSourceRows().size(), 1);
        QCOMPARE(tab()->model()->rowAt(tab()->list()->selectedSourceRows().first()).id, id);
        const QString other = find(demo(), QStringLiteral("helping_holly_88120"))->id;
        tab()->list()->selectRow(tab()->list()->mapFromSource(tab()->model()->indexOf(other)));
        QCOMPARE(users()->selected(), other);
        users()->grab();
        QCOMPARE(users()->draws(), draws);
    }

    void theEntriesOfAUser()
    {
        const NetworkMap m = demo();
        auto entry = [](QMenu *menu, const char *text) -> QAction * {
            for (QAction *a : menu->actions())
                if (a->text().remove(QLatin1Char('&')) == QLatin1String(text)) return a;
            return nullptr;
        };
        auto menuOf = [&](const QString &id) {
            uib::armMenu();
            tab()->showNodeMenu(id, m_app.mw->mapToGlobal(QPoint(50, 50)));
            return uib::waitMenu("octomx");
        };
        const MapNode *link = find(m, QStringLiteral("mapleleaf_12018"));
        QMenu *menu = menuOf(link->id);
        QVERIFY(menu);
        for (const char *t : {"Browse", "Send Message", "Whois", "Add To Hotlist", "Ignore", "Disconnect"})
            QVERIFY2(entry(menu, t) && entry(menu, t)->isEnabled(), t);
        QVERIFY(!entry(menu, "Connect")->isEnabled());       // linked already
        for (QAction *a : menu->actions())                    // every entry says what it acts on (kit/selection_menu.h)
            QVERIFY2(a->isSeparator() || a->property(selmenu::kTargets).isValid() || a->property(selmenu::kOneRow).isValid() || a->property(selmenu::kNotRows).isValid(), qPrintable(a->text()));
        const int before = m_app.core->users()->hotlist().size();
        entry(menu, "Add To Hotlist")->trigger();
        QCOMPARE(m_app.core->users()->hotlist().size(), before + 1);
        entry(menu, "Ignore")->trigger();
        QVERIFY(std::any_of(m_app.core->users()->ignored().cbegin(), m_app.core->users()->ignored().cend(), [&](const UserRef &u) { return u.name == link->name; }));
        menu->close();
        QTRY_VERIFY(!uib::openMenu());
        // a user known through others: no link to close. A bootstrap peer: Connect, and nothing of a user
        menu = menuOf(find(m, QStringLiteral("helping_holly_88120"))->id);
        QVERIFY(menu && entry(menu, "Browse")->isEnabled() && !entry(menu, "Disconnect")->isEnabled());
        menu->close();
        QTRY_VERIFY(!uib::openMenu());
        menu = menuOf(QStringLiteral("198.51.100.240:6699"));
        QVERIFY(menu && entry(menu, "Connect")->isEnabled() && entry(menu, "Remove")->isEnabled());
        for (const char *t : {"Browse", "Send Message", "Whois", "Add To Hotlist", "Ignore"}) QVERIFY2(!entry(menu, t)->isEnabled(), t);
        menu->close();
        QTRY_VERIFY(!uib::openMenu());
        // several rows: what works on one is gray, the rest acts on all of them
        tab()->list()->selectAll();
        uib::armMenu();
        tab()->showMenu(tab()->list()->mapFromSource(tab()->model()->indexOf(link->id)), m_app.mw->mapToGlobal(QPoint(50, 50)));
        menu = uib::waitMenu("octomx, all rows");
        QVERIFY(menu && !entry(menu, "Browse")->isEnabled() && entry(menu, "Add To Hotlist")->isEnabled());
        QVERIFY(entry(menu, "Add To Hotlist")->property(selmenu::kTargets).toStringList().size() > 40);
        menu->close();
        QTRY_VERIFY(!uib::openMenu());
    }

    // [maps-3] Browse, Send Message and Whois leave the view as requests, with the user of the row, and the window opens
    // them (NetworksPage::connectRequests()): one window of each kind for that user, nothing else
    void theWindowsOfAUserAreRequests()
    {
        const NetworkMap m = demo();
        OctomxRequests *r = octomxRequests(tab()->view());
        QVERIFY(r);
        QVERIFY(!octomxRequests(page()->tab(Net::Kad)->view()));
        QSignalSpy browse(r, &OctomxRequests::browse), message(r, &OctomxRequests::message), whois(r, &OctomxRequests::whois), room(r, &OctomxRequests::enterRoom);
        const MapNode *link = find(m, QStringLiteral("mapleleaf_12018"));
        uib::armMenu();
        tab()->showNodeMenu(link->id, m_app.mw->mapToGlobal(QPoint(50, 50)));
        QMenu *menu = uib::waitMenu("octomx");
        QVERIFY(menu);
        QStringList triggered;
        for (QAction *a : menu->actions())
            if (const QString t = a->text().remove(QLatin1Char('&')); t == QLatin1String("Browse") || t == QLatin1String("Send Message") || t == QLatin1String("Whois")) {
                QVERIFY2(a->isEnabled(), qPrintable(t));
                a->trigger();
                triggered << t;
            }
        menu->close();
        QTRY_VERIFY(!uib::openMenu());
        QCOMPARE(triggered.size(), 3);
        QCOMPARE(browse.size(), 1);
        QCOMPARE(message.size(), 1);
        QCOMPARE(whois.size(), 1);
        const UserRef u = browse.first().first().value<UserRef>();
        QCOMPARE(u.net, Net::Overlay);
        QCOMPARE(u.name, link->name);
        QCOMPARE(u.id, oct(*link).userId);
        QCOMPARE(u.address, link->address);
        // the window opened each one for that user (its slots, not the view: the view knows no window)
        const auto opened = [&](auto *w) { return w && w->user().key() == u.key() && w->isVisible(); };
        QTRY_VERIFY(opened(m_app.mw->findChild<BrowseWindow *>()));
        QTRY_VERIFY(opened(m_app.mw->findChild<WhoisWindow *>()));
        QTRY_VERIFY(opened(m_app.mw->findChild<PrivateMessageWindow *>()));
        QCOMPARE(m_app.mw->findChildren<BrowseWindow *>().size(), 1);
        QCOMPARE(m_app.mw->findChildren<WhoisWindow *>().size(), 1);
        QCOMPARE(m_app.mw->findChildren<PrivateMessageWindow *>().size(), 1);
        for (QWidget *w : {static_cast<QWidget *>(m_app.mw->findChild<BrowseWindow *>()), static_cast<QWidget *>(m_app.mw->findChild<WhoisWindow *>()),
                           static_cast<QWidget *>(m_app.mw->findChild<PrivateMessageWindow *>())})
            w->close();
        // a double click on a room
        const MapNode *one = nullptr;
        for (const MapNode &n : m.nodes)
            if (isRoom(n) && !joinedRoom(n) && !hitOf(rooms(), n.id).id.isEmpty()) one = &n;
        QVERIFY(one);
        const int joined = m_app.core->chat()->joinedRooms().size();
        QTest::mouseDClick(rooms(), Qt::LeftButton, {}, (hitOf(rooms(), one->id).area.center() + QPointF(rooms()->contentsRect().topLeft())).toPoint());
        QCOMPARE(room.size(), 1);
        QCOMPARE(room.first().at(0).toString(), om::roomIdOf(*one));   // [maps-618] the id, exactly
        QCOMPARE(room.first().at(1).toString(), one->name);
        QCOMPARE(room.first().at(2).toBool(), false);
        QTRY_COMPARE(m_app.core->chat()->joinedRooms().size(), joined + 1);   // the window joined it (ChatPage::join())
    }

    // a double click on a room: the window joins it, or shows the Chat page when you are in it
    void roomsAreJoinedByADoubleClick()
    {
        const NetworkMap m = demo();
        QVERIFY(!rooms()->hits().isEmpty());
        const MapNode *one = nullptr;
        for (const MapHit &h : rooms()->hits())
            for (const MapNode &n : m.nodes)
                if (!one && n.id == h.id && isRoom(n) && !joinedRoom(n)) one = &n;
        QVERIFY(one);
        QVERIFY(hitOf(rooms(), one->id).tipText().contains(QStringLiteral("Double click")));
        const int joined = m_app.core->chat()->joinedRooms().size();
        const QPoint at = (hitOf(rooms(), one->id).area.center() + QPointF(rooms()->contentsRect().topLeft())).toPoint();
        QTest::mouseClick(rooms(), Qt::LeftButton, {}, at);
        QVERIFY(tab()->list()->selectedSourceRows().isEmpty());        // a room is no row
        QTest::mouseDClick(rooms(), Qt::LeftButton, {}, at);
        QCOMPARE(m_app.core->chat()->joinedRooms().size(), joined + 1);
        QVERIFY(m_app.core->chat()->joinedRooms().last().name.startsWith(one->name));
        QVERIFY(m_app.mw->page(QStringLiteral("chat")) && !m_app.mw->page(QStringLiteral("chat"))->isVisible());   // the map stays
        // a room you are in is shown on the Chat page
        const MapNode *in = nullptr;
        for (const MapNode &n : m.nodes)
            if (isRoom(n) && joinedRoom(n) && !hitOf(rooms(), n.id).id.isEmpty()) in = &n;
        QVERIFY(in);
        QTest::mouseDClick(rooms(), Qt::LeftButton, {}, (hitOf(rooms(), in->id).area.center() + QPointF(rooms()->contentsRect().topLeft())).toPoint());
        auto *chat = qobject_cast<ChatPage *>(m_app.mw->page(QStringLiteral("chat")));
        QVERIFY(chat && chat->isVisible() && chat->currentRoom());
        QVERIFY(chat->currentRoom()->room().name.startsWith(in->name));   // the demo adds "_<hash>"
    }

    // [maps-618] a double click joins the room by its id exactly: an id with a direction mark (U+200E) and an emoji of
    // two UTF-16 units reaches the chat byte for byte, and the Chat page's "Joining" line shows the room's name with no
    // invisible character
    void aRoomIsJoinedByItsExactId()
    {
        const QString id = QStringLiteral("Caf\u00e9\u200e Night ") + QString::fromUcs4(U"\U0001F319") + QStringLiteral("#3");
        MapNode r = room(id, 12, false);
        r.name = mapText(id);
        QVERIFY(r.id.startsWith(QLatin1String("room:~")));   // not plain ASCII: the safe form
        QCOMPARE(om::roomIdOf(r), id);
        tab()->showMap(mapOf({r}), {});
        const MapHit h = hitOf(rooms(), r.id);
        QVERIFY(!h.id.isEmpty());
        OctomxRequests *req = octomxRequests(tab()->view());
        QSignalSpy asked(req, &OctomxRequests::enterRoom);
        auto *chat = qobject_cast<ChatPage *>(m_app.mw->page(QStringLiteral("chat")));
        QVERIFY(chat);
        QStringList said;
        const QMetaObject::Connection c = connect(chat, &ChatPage::statusChanged, this, [&] { said << chat->statusFields(); });
        QTest::mouseDClick(rooms(), Qt::LeftButton, {}, (h.area.center() + QPointF(rooms()->contentsRect().topLeft())).toPoint());
        disconnect(c);
        QCOMPARE(asked.size(), 1);
        QCOMPARE(asked.first().at(0).toString().toUtf8(), id.toUtf8());
        // the demo core names a new room "<id>_0A1B2C3D4E5F": the id it was asked for is the room's, byte for byte
        const QList<ChatRoomInfo> in = m_app.core->chat()->joinedRooms();
        QVERIFY(!in.isEmpty());
        QCOMPARE(in.last().id.toUtf8(), (id + QStringLiteral("_0A1B2C3D4E5F")).toUtf8());
        QString joining;
        for (const QString &s : std::as_const(said))
            if (s.startsWith(QLatin1String("Joining "))) joining = s;
        QCOMPARE(joining, QStringLiteral("Joining Caf\u00e9 Night ") + QString::fromUcs4(U"\U0001F319") + QStringLiteral("#3..."));
        for (const QChar ch : joining)
            QVERIFY2(ch.category() != QChar::Other_Format && ch.category() != QChar::Other_Control, qPrintable(QString::number(ch.unicode(), 16)));
    }

    // [maps-3] the rates: 30 steps of 10 seconds are the last 5 minutes, a gap (the network was off) is no time
    void messagesPerMinute()
    {
        QCOMPARE(maptest::marks(messages()).size(), 0);
        QCOMPARE(messages()->hits().size(), om::kMessages);
        for (const MapHit &h : messages()->hits()) {
            QVERIFY(h.id.isEmpty());
            QVERIFY2(h.tipText().contains(QStringLiteral("Last 5 minutes:")) && h.tipText().contains(QStringLiteral("Last hour:")), qPrintable(h.tipText()));
        }
        // Presence: 1 a step, and the last 10 steps are gaps; Room list: 1 a step without gaps. Both are 6 a minute
        MapHistory h;
        QList<qint64> gaps(360, 1);
        for (int i = 350; i < 360; ++i) gaps[i] = -1;
        setCounter(h, om::Message::Presence, false, false, gaps);
        setCounter(h, om::Message::RoomList, false, false, QList<qint64>(360, 1));
        // Searches: 3 a step in the first half of the last 5 minutes, none in the second: 9 a minute over the 5 minutes
        QList<qint64> early(360, 0);
        for (int i = 330; i < 345; ++i) early[i] = 3;
        setCounter(h, om::Message::Searches, false, false, early);
        setCounter(h, om::Message::Presence, false, true, QList<qint64>(360, 7));   // the hidden identity's
        maptest::setProbeColors(m_app.core->settings());
        tab()->showMap(mapOf({}), h);
        const QList<MapHit> rows = messages()->hits();
        QVERIFY2(rows.at(0).tipText().contains(QStringLiteral("Last 5 minutes: 20 received, 0 sent")), qPrintable(rows.at(0).tipText()));
        QVERIFY(rows.at(0).tipText().contains(QStringLiteral("Last hour: 350 received, 0 sent")));
        QVERIFY(rows.at(1).tipText().contains(QStringLiteral("Last 5 minutes: 30 received, 0 sent")));
        const QColor received(maptest::probeColors().value(QString(colors::MapKnown)));
        const int presence = pixelsOf(messages(), messages()->hits().at(0), received), roomList = pixelsOf(messages(), messages()->hits().at(1), received);
        QVERIFY2(presence > 10 && qAbs(presence - roomList) <= 1, qPrintable(QStringLiteral("%1 and %2 px").arg(presence).arg(roomList)));
        const int searches = pixelsOf(messages(), messages()->hits().at(3), received);
        QVERIFY2(qAbs(2 * searches - 3 * roomList) <= 6,   // one pixel of rounding each
                 qPrintable(QStringLiteral("%1 and %2 px").arg(searches).arg(roomList)));
        maptest::clearProbeColors(m_app.core->settings());
        // hidden over I2P: no searches, no hash links, and only its own numbers
        tab()->showMap(mapOf({}, true), h);
        QCOMPARE(messages()->hits().size(), 4);
        QVERIFY(messages()->hits().first().tipText().contains(QStringLiteral("Last 5 minutes: 210 received")));
        for (const MapHit &x : messages()->hits()) QVERIFY(!x.tipText().startsWith(QStringLiteral("Searches")) && !x.tipText().startsWith(QStringLiteral("Hash links")));
    }

    // [maps-3] a picture without anything to draw says why in one sentence, and the sentence goes when data comes
    void emptyPicturesSayWhy()
    {
        tab()->showMap(NetworkMap{}, {});
        QCOMPARE(rooms()->message(), QStringLiteral("No chat room is known yet."));
        QCOMPARE(messages()->message(), QStringLiteral("The first numbers come a few seconds after the start."));
        tab()->showMap(demo(), demoHistory());
        QCOMPARE(rooms()->message(), QString());
        QCOMPARE(messages()->message(), QString());
    }

    // [maps-3] Pause in the form every tab shares (maptest::pauseLies)
    void pauseInOneForm()
    {
        const QString lies = maptest::pauseLies(tab(), mapIdOf(Net::Overlay), m_app.core->network());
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
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Overlay)), m_app.core->network()->mapHistory(mapIdOf(Net::Overlay)));   // the demo core's data
        const QString lies = maptest::numericSortLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] the pictures write the names of the nodes whole where there is room (maptest::labelsCutLies)
    void namesAreWrittenWhole()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Overlay)), m_app.core->network()->mapHistory(mapIdOf(Net::Overlay)));   // the demo core's data
        const QString lies = maptest::labelsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] F-13 every number is whole in its column, left of the scroll bar (maptest::numbersFitLies)
    void numbersFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Overlay)), m_app.core->network()->mapHistory(mapIdOf(Net::Overlay)));   // the demo core's data
        const QString lies = maptest::numbersFitLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B1 the program's own words (this computer's label, words of states and kinds) stay under Hide Addresses
    // (maptest::ownWordsLies, on the demo core's data)
    void ownWordsStayUnderHide()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Overlay)), m_app.core->network()->mapHistory(mapIdOf(Net::Overlay)));   // the demo core's data
        const QString lies = maptest::ownWordsLies(page(), tab(), {QStringLiteral("You"), QStringLiteral("you called"), QStringLiteral("they called"), QStringLiteral("relayed")});
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B3 every count on the tab in the page's number form (maptest::longNumbersLies)
    void countsInThePageForm()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Overlay)), m_app.core->network()->mapHistory(mapIdOf(Net::Overlay)));   // the demo core's data
        const QString lies = maptest::longNumbersLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [maps-618] B7 the numbers of the messages stay in a small window (the pane at 800x600 and a little larger): each
    // bar's number is written, on one line with its twin when the bars are thin, and no two words overlap
    // (maptest::barNumbersLies)
    void messageNumbersStayInASmallWindow()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Overlay)), m_app.core->network()->mapHistory(mapIdOf(Net::Overlay)));   // the demo core's data
        for (const int h : {S(100), S(115), S(130), S(170)}) {
            const QString lies = maptest::barNumbersLies(messages(), QSize(S(270), h), 2 * om::kMessages);
            QVERIFY2(lies.isEmpty(), qPrintable(lies));
        }
    }

    // [maps-618] B5 no text column cuts its texts while another has room to spare (maptest::textsCutLies)
    void textsFitTheirColumns()
    {
        tab()->showMap(m_app.core->network()->networkMap(mapIdOf(Net::Overlay)), m_app.core->network()->mapHistory(mapIdOf(Net::Overlay)));   // the demo core's data
        const QString lies = maptest::textsCutLies(tab());
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    // [webtext2-618] the bootstrap peer the user added (a row named by a text of ours, as OverlayPlugin::servers() names it)
    // in the language shown, with the real Italian catalogue: translated in the list of the tab and in the tree of Protocol
    // Networks; under Hide Addresses its name stays (it holds no ID and no address), its address does not. A peer named
    // by a text of ours with its ID in it ("OctoMX peer 1a2b3c4d") is hidden whole, as before
    void bootstrapRowInTheLanguageShown()
    {
        const QString boot = QStringLiteral("198.51.100.240:6699");
        const ServerModel *m = tab()->model();
        int nameCol = -1, addressCol = -1;
        for (int c = 0; c < m->columnCount(); ++c) {
            const QString title = m->headerData(c, Qt::Horizontal, Qt::DisplayRole).toString();
            if (title == QLatin1String("Name")) nameCol = c;
            if (title == QLatin1String("Address")) addressCol = c;
        }
        QVERIFY(nameCol >= 0 && addressCol >= 0);
        const QModelIndex row = m->indexOf(boot);
        QVERIFY(row.isValid());
        QCOMPARE(row.siblingAtColumn(nameCol).data().toString(), QStringLiteral("Bootstrap peer"));
        auto restore = qScopeGuard([this] {
            m_app.core->settings()->setValue(keys::ui::NetworkMapHideAddresses, false);
            translation::setLanguage(QStringLiteral("en"));
        });
        QVERIFY(translation::setLanguage(QStringLiteral("it")));
        NetRow peer;
        peer.net = Net::Overlay;
        peer.id = QStringLiteral("5eed5eed5eed");
        peer.hasServer = true;
        peer.server.net = Net::Overlay;
        peer.server.id = peer.id;
        peer.server.address = QStringLiteral("203.0.113.201:50931");
        peer.server.name = QStringLiteral("OctoMX peer 5eed5eed");
        peer.server.ownName = true;   // as the plugin names a peer without a user
        for (const bool hide : {false, true}) {
            m_app.core->settings()->setValue(keys::ui::NetworkMapHideAddresses, hide);
            QCOMPARE(hideAddresses(), hide);
            const NetRow r = m->rowAt(m->indexOf(boot));
            const QString name = row.siblingAtColumn(nameCol).data().toString();
            const QString address = row.siblingAtColumn(addressCol).data().toString();
            const QString tree = NetworkTreeModel::serverRowText(r);
            qInfo().noquote() << "hide" << hide << "| name:" << name << "| address:" << address << "| tree:" << tree
                              << "| peer:" << ServerModel::rowName(peer);
            QCOMPARE(name, QStringLiteral("Peer iniziale"));
            QCOMPARE(address, hide ? QStringLiteral("nascosto") : boot);
            QVERIFY2(tree.startsWith(QStringLiteral("[Peer iniziale]  %1  ").arg(hide ? QStringLiteral("nascosto") : boot)), qPrintable(tree));
            QCOMPARE(tree.contains(QLatin1String("198.51.100.240")), !hide);
            if (hide) QCOMPARE(ServerModel::rowName(peer), QStringLiteral("nascosto"));
            else QVERIFY2(ServerModel::rowName(peer).contains(QLatin1String("5eed5eed")), qPrintable(ServerModel::rowName(peer)));
        }
    }

    // [maps-3] Hide Addresses in all four places, on the demo map of the core (maptest::hiddenLies)
    void hiddenInAllFourPlaces()
    {
        NetworkService *s = m_app.core->network();
        const NetworkMap m = s->networkMap(mapIdOf(Net::Overlay));
        tab()->showMap(m, s->mapHistory(mapIdOf(Net::Overlay)));
        const QString lies = maptest::hiddenLies(page(), tab(), maptest::addressesOf(m));
        QVERIFY2(lies.isEmpty(), qPrintable(lies));
    }

    void hiddenAddresses()
    {
        const QRegularExpression address(QStringLiteral("\\d+\\.\\d+\\.\\d+\\.\\d+|:\\d{4,5}|[0-9a-f]{16}"));
        auto shown = [&] {
            QStringList l{tab()->stateText()};
            for (MapCanvas *c : {users(), messages(), rooms()})
                for (const MapHit &h : c->hits()) l << h.tipText();
            const ServerModel *m = tab()->model();
            for (int r = 0; r < m->rowCount(); ++r)
                for (int c = 0; c < m->columnCount(); ++c) l << m->index(r, c).data().toString();
            return l.filter(address);
        };
        QVERIFY(!shown().isEmpty());
        page()->setAddressesHidden(true);
        const QStringList left = shown();
        page()->setAddressesHidden(false);
        QVERIFY2(left.isEmpty(), qPrintable(left.join(QLatin1Char('\n'))));
        QVERIFY(!shown().isEmpty());
    }

    // [maps-3] the ages on the one clock: the wall clock, the moment Pause was pressed while the tab is paused (list, tips)
    void theAgesStandStillWithPause()
    {
        maptest::FixedClock wall(kNow);
        const MapNode a = timed(linkedUser(QStringLiteral("aged"), "tcp", true), kNow - 125'000, kNow - 4'000, kNow - 3'600'000);
        tab()->showMap(mapOf({a}), {});
        QCOMPARE(cell(a.id, "Last Heard"), maptest::agoWords(4));
        QCOMPARE(cell(a.id, "Online For"), fmt::etaText(3600));
        QVERIFY(hitOf(users(), a.id).tipText().contains(QStringLiteral("Link up for: ") + fmt::etaText(125)));
        wall.set(kNow + 60'000);
        QCOMPARE(cell(a.id, "Last Heard"), maptest::agoWords(64));   // the list asks again at every tick
        QVERIFY(hitOf(users(), a.id).tipText().contains(QStringLiteral("Link up for: ") + fmt::etaText(185)));
        auto *pause = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_octomx"));
        QVERIFY(pause && !pause->isHidden());
        users()->hits();
        const int before = users()->draws();
        pause->click();                                                                   // the moment of Pause
        QVERIFY(tab()->isPaused());
        users()->hits();
        QCOMPARE(users()->draws(), before + 1);                                           // the picture of the same instant
        wall.set(kNow + 600'000);
        QCOMPARE(cell(a.id, "Last Heard"), maptest::agoWords(64));   // paused: still the moment of Pause
        QCOMPARE(cell(a.id, "Online For"), fmt::etaText(3660));                                       // the user's own clock, on ours
        QVERIFY(hitOf(users(), a.id).tipText().contains(QStringLiteral("Link up for: ") + fmt::etaText(185)));
        // and the picture stays the one on the screen, whatever the core has now
        const int draws = users()->draws();
        emit m_app.core->network()->networkMapChanged(mapIdOf(Net::Overlay));
        users()->hits();
        QCOMPARE(users()->draws(), draws);
        QVERIFY(maptest::markOf(users(), a.id));
        pause->click();
        QVERIFY(tab()->view()->ageTickRunning());
        QVERIFY(!maptest::markOf(users(), a.id));                                         // the core's map again
    }

    // [maps-3] the frame's sentence covers the pictures; the view has no sentence of its own, so nothing stays behind it
    void withoutAMap()
    {
        m_app.core->network()->setEnabled(Net::Overlay, false);
        emit m_app.core->network()->networkMapChanged(mapIdOf(Net::Overlay));
        for (MapCanvas *c : {users(), messages(), rooms()}) QCOMPARE(c->message(), QStringLiteral("OctoMX is switched off."));
        m_app.core->network()->setEnabled(Net::Overlay, true);
        tab()->view()->showFrame(QString());
        for (MapCanvas *c : {users(), messages(), rooms()}) QVERIFY(c->message().isEmpty() && c->hint().isEmpty());
        // running and alone: you, and the words of the picture
        tab()->showMap(mapOf({}), {});
        QVERIFY(users()->message().isEmpty());
        QCOMPARE(maptest::marks(users()).size(), 1);
        QCOMPARE(maptest::marks(users()).first().tipText(), QStringLiteral("You: me_00000\nFiles you share here: 3"));
        tab()->showMap(mapOf({}, true), {});
        QCOMPARE(maptest::marks(users()).first().tipText(), QStringLiteral("You: me_00000\nHidden: this network runs only over I2P"));
    }

    // [maps-3] M5: the same map again draws nothing; a changed one draws; redraw() (Hide Addresses) draws again
    void anUnchangedMapIsNotDrawnAgain()
    {
        NetworkMap m = demo();
        const MapHistory h = demoHistory();
        tab()->showMap(m, h);
        for (MapCanvas *c : {users(), messages(), rooms()}) c->hits();
        const int u = users()->draws(), msg = messages()->draws(), r = rooms()->draws();
        m.taken += 1000;
        tab()->showMap(m, h);
        for (MapCanvas *c : {users(), messages(), rooms()}) c->hits();
        QCOMPARE(users()->draws(), u);
        QCOMPARE(messages()->draws(), msg);
        QCOMPARE(rooms()->draws(), r);
        QCOMPARE(tab()->view()->map().taken, m.taken);
        m.nodes.first() = with(m.nodes.first(), [](om::Node &d) { d.lastHeard += 1; });
        tab()->showMap(m, h);
        users()->hits();
        QCOMPARE(users()->draws(), u + 1);
        tab()->redraw();
        users()->hits();
        QCOMPARE(users()->draws(), u + 2);
    }

    // [maps-3] the panes are named by the one scheme and the splitters keep their sizes as saveState()
    void namesAndSplitters()
    {
        auto *across = tab()->findChild<QSplitter *>(QStringLiteral("mapPanes_octomx"));
        auto *right = tab()->findChild<QSplitter *>(QStringLiteral("mapPanesRight_octomx"));
        QVERIFY(across && right && across->isVisible());
        QCOMPARE(paneOf(users())->parentWidget(), across);
        QCOMPARE(paneOf(rooms())->parentWidget(), right);
        const QString key = keys::ui::splitterKey(QStringLiteral("mapPanesRight_octomx"));
        const QList<int> sizes = right->sizes();
        right->setSizes({sizes.at(0) + sizes.at(1) - S(60), S(60)});
        emit right->splitterMoved(S(60), 1);
        QCOMPARE(m_app.core->settings()->value(key).toByteArray(), right->saveState());
        right->setSizes(sizes);
        m_app.core->settings()->resetToDefaults(key);
    }

    // [maps-review] octomx.md: "The picture has the 40 largest rooms and all joined ones". A joined room with few users,
    // among 40 larger ones (what the writer hands over), must have its bar in the picture of the rooms
    void reviewJoinedRoomIsInThePicture()
    {
        QList<MapNode> nodes{linkedUser(QStringLiteral("a"), "tcp", true)};
        for (int i = 0; i < 40; ++i) nodes << room(QStringLiteral("big%1").arg(i), 500 - i, false);
        nodes << room(QStringLiteral("mine"), 3, true);
        tab()->showMap(mapOf(nodes), {});
        bool found = false;
        for (const MapHit &h : rooms()->hits()) found = found || h.id == QStringLiteral("room:mine");
        QVERIFY2(found, "the joined room has no bar");
    }

    // [maps-review] Pause, then Hide Addresses: the frozen picture's words, tips and the list hide the addresses too
    void reviewHideWhilePaused()
    {
        showDemo();
        const NetworkMap m = demo();
        auto *b = tab()->findChild<QPushButton *>(QStringLiteral("btnMapPause_octomx"));
        QVERIFY(b);
        b->click();
        QVERIFY(tab()->isPaused());
        const QString lie = maptest::hiddenLies(page(), tab(), maptest::addressesOf(m));
        b->click();
        QVERIFY2(lie.isEmpty(), qPrintable(lie));
    }

    void twoThousandUsers()
    {
        const NetworkMap m = bigMap(kMapMaxNodes);
        tab()->showMap(m, {});
        QElapsedTimer t;
        t.start();
        QCOMPARE(maptest::nodes(users()).size(), kMapMaxNodes);
        qInfo("2 000 users drawn in %lld ms", t.elapsed());
        QVERIFY(t.elapsed() < 2000);              // only a hang: the time is printed above (measured, not judged)
        double largest = 0;
        for (const MapHit &h : maptest::nodes(users())) largest = qMax(largest, h.area.width());
        QVERIFY(largest <= S(16) + 1);
        // a dot stays where it is when others come and go
        const QRectF was = hitOf(users(), m.nodes.at(700).id).area;
        tab()->showMap(mapOf({m.nodes.at(0), m.nodes.at(700), m.nodes.at(900)}), {});
        QCOMPARE(hitOf(users(), m.nodes.at(700).id).area.center(), was.center());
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
            m_app.mw->resize(S(1024), S(689));
            QTest::qWait(20);
            for (const char *theme : {"classic", "classic-light", "modern-dark", "modern-light"}) {
                m_app.core->settings()->setValue(QString(keys::ui::Theme), QString::fromLatin1(theme));
                QTRY_COMPARE(themes::Manager::instance()->appliedId(), QString::fromLatin1(theme));
                for (MapPane *p : tab()->findChildren<MapPane *>()) {
                    QVERIFY2(p->legendFits(), qPrintable(QStringLiteral("%1 at %2: %3").arg(p->caption()).arg(scale).arg(p->width())));
                    QVERIFY(!p->grab().isNull());
                }
                for (MapCanvas *c : {users(), messages(), rooms()}) {
                    QVERIFY(c->message().isEmpty() && !c->hits().isEmpty());
                    for (const MapHit &h : c->hits()) QVERIFY(maptest::inside(QRectF(QPointF(0, 0), QSizeF(c->contentsRect().size())), h));
                }
                int checked = 0;                                       // drawn in the colours of this theme
                const QString wrong = maptest::pixelsLie(users(), &checked);
                QVERIFY2(wrong.isEmpty() && checked > 0, qPrintable(QLatin1String(theme) + QLatin1String(": ") + wrong));
            }
            // the smallest window: the panes give way, nothing leaves its box
            m_app.mw->resize(S(800), S(600));
            QTest::qWait(20);
            for (MapPane *p : tab()->findChildren<MapPane *>())
                QVERIFY2(p->legendFits(), qPrintable(QStringLiteral("%1 at %2, 800 wide: %3").arg(p->caption()).arg(scale).arg(p->width())));
            if (scale != 1.25) {                                       // [kadfit-618] the low windows (maptest::lowWindowLies), at 100, 150 and 200 %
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
    TstMapOctomx t;
    return QTest::qExec(&t, argc, argv);
}
#include "tst_map_octomx.moc"
