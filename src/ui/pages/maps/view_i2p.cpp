// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "I2P" of the Networks page (docs/designs/network-maps/i2p.md): the tunnels of the router and the
// routers it knows over the last hour, and the addresses inside I2P this program uses. No other router is named: the
// router of OctoMX does not tell which ones it uses.
// [maps-3] On the common base (network_view.h): the panes, the splitter, the sentences and the colours come from there.
#include "ui/pages/maps/network_view.h"

#include <QtCore/QDateTime>

#include <algorithm>
#include <climits>

#include "mx/maps/i2p_map.h"
#include "mx/settings_keys.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/colors.h"
#include "ui/kit/core_text.h"
#include "ui/kit/format.h"
#include "ui/pages/maps/map_canvas.h"
#include "ui/pages/maps/map_draw.h"
#include "ui/pages/maps/map_pane.h"
#include "ui/pages/maps/map_words.h"

namespace mx::ui {

namespace {
namespace colors = keys::colors;
using C = i2pmap::Counter;

// ------------------------------------------------------------------------------------ the parts of the map
// [maps-618] The typed parts of mx/maps/i2p_map.h. A node without its part is neither a contact nor a tracker
const i2pmap::Node &i2pOf(const MapNode &n) { return partOf<i2pmap::Node>(n.detail); }
bool isContact(const MapNode &n) { return i2pOf(n).kind == i2pmap::Kind::Contact; }
// the router's figures; all -1 (not told) on a map without them
const i2pmap::Figures &figuresOf(const NetworkMap &m) { return partOf<i2pmap::Figures>(m.detail); }

// the lines of the charts: a counter of the router and its colour
struct Line {
    C counter;
    QLatin1StringView colorKey;
};
// to you, from you, passed on for others: the order of the legend
const QList<Line> &tunnelLines()
{
    static const QList<Line> l{{C::TunnelsIn, colors::MapGood}, {C::TunnelsOut, colors::MapYou}, {C::Transit, colors::MapThey}};
    return l;
}
Line routerLine() { return {C::Routers, colors::MapKnown}; }

// an address inside I2P is 52 letters long: the first 8 (Copy Address gives all). A name stays as it is
QString shortAddress(const QString &a)
{
    return a.endsWith(QLatin1String(".b32.i2p")) && a.size() > 20 ? a.left(8) + QStringLiteral("...") : a;
}

// a line needs two values
bool hasLine(const MapHistory &h, C counter)
{
    const QList<qint64> v = h.of(counter);
    return std::count_if(v.begin(), v.end(), [](qint64 x) { return x >= 0; }) > 1;
}

// a figure in words: a number, or "?" when the router did not tell it
QString figureText(qint64 v) { return v >= 0 ? fmt::number(v) : QStringLiteral("?"); }

QString tunnelTip(qint64 in, qint64 out, qint64 transit, qint64 passed)
{
    //: I2P tab, the tool tip of the chart of tunnels: how many there are now, the first of three parts. %1: a number, or "?" when the router does not tell it
    const QString toYou = MapWords::tr("Now: %1 tunnel(s) to you", nullptr, words::plural(in)).arg(figureText(in));
    //: I2P tab, the tool tip of the chart of tunnels, the second part: the tunnels from you. %1: a number, or "?"
    const QString fromYou = MapWords::tr("%1 from you", nullptr, words::plural(out)).arg(figureText(out));
    //: I2P tab, the tool tip of the chart of tunnels, the third part: the tunnels of others through your router. %1: a number, or "?"
    const QString forOthers = MapWords::tr("%1 passed on for others", nullptr, words::plural(transit)).arg(figureText(transit));
    QStringList l{words::listOf({toYou, fromYou, forOthers}),
                  MapWords::tr("A tunnel is a way through several other routers. Those the router keeps for itself are counted too."),
                  MapWords::tr("Passed on is the traffic of others through your router. That is normal in I2P: it is encrypted, and nobody can read it here.")};
    if (passed >= 0) l << MapWords::tr("Passed on since the router started: %1").arg(fmt::size(passed));
    return l.join(QLatin1Char('\n'));
}

QString routerTip(qint64 routers)
{
    //: I2P tab, the tool tip of the chart of known routers. %n: how many the router knows now
    QStringList l{routers >= 0 ? MapWords::tr("Now: %n router(s)", nullptr, int(qMin<qint64>(routers, INT_MAX)))
                               //: I2P tab, the tool tip of the chart of known routers while the router told none. %1: "?"
                               : MapWords::tr("Now: %1 routers").arg(figureText(routers))};
    l << MapWords::tr("The other computers of the I2P network your router has heard of. It needs some to build tunnels; above some hundreds more of them make nothing better.");
    return l.join(QLatin1Char('\n'));
}

class I2pView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    using NetworkView::NetworkView;

    QList<RowColumn> columns() const override
    {
        ColumnList l([](const NetRow &r) { return isContact(r.node) ? color(colors::ServerConnected) : QColor(); });   // a list state
        l.add(tr("Address"), 170, [](const NetRow &r) { return shownAddress(shortAddress(r.node.address)); });
        l.add(tr("Kind"), 130, [](const NetRow &r) { return isContact(r.node) ? tr("OctoMX user") : tr("Tracker"); });
        l.add(tr("Direction"), 90, [](const NetRow &r) {
            return !isContact(r.node) ? QString() : i2pOf(r.node).inbound ? tr("Incoming") : tr("Outgoing");
        });
        l.add(tr("State"), 260, [](const NetRow &r) {
             if (!isContact(r.node)) return tr("Named in Settings, for torrents over I2P");
             const qint64 since = i2pOf(r.node).linkedSince;
             //: I2P tab: a user of the OctoMX network linked over I2P. %1: date and time
             return since > 0 ? tr("Linked since %1").arg(fmt::dateTime(QDateTime::fromMSecsSinceEpoch(since))) : tr("Linked");
         })
            .sortBy([](const NetRow &r) { return QVariant(i2pOf(r.node).linkedSince); })
            .fill();
        return l.list();
    }

    QWidget *createPanes(QWidget *parent) override
    {
        QSplitter *split = addSplitter(Qt::Horizontal, parent, QStringLiteral("panes"), {600, 400});
        m_tunnels = addCanvas(QStringLiteral("tunnels"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) {
            QList<mapdraw::Series> s;
            for (const Line &l : tunnelLines()) s << mapdraw::series(l.counter, QString(l.colorKey));
            mapdraw::history(&p, r, history(), s);
            const i2pmap::Router &f = figuresOf(map()).router;
            hits << MapHit{QString(), QRectF(r), QString(), [in = f.tunnelsIn, out = f.tunnelsOut, transit = f.transit,
                                                            passed = f.passedBytes] { return tunnelTip(in, out, transit, passed); }};
        }, NoRows);
        m_tunnels->setDescribedByTips(true);   // [maps-618] F-14 the numbers for a screen reader
        addPane(split, m_tunnels, tr("Tunnels, last hour"))
            ->setLegend({{QString(tunnelLines().at(0).colorKey), tr("to you")}, {QString(tunnelLines().at(1).colorKey), tr("from you")},
                         {QString(tunnelLines().at(2).colorKey), tr("passed on for others")}});
        m_routers = addCanvas(QStringLiteral("routers"), [this](QPainter &p, const QRect &r, QList<MapHit> &hits) {
            mapdraw::history(&p, r, history(), {mapdraw::series(routerLine().counter, QString(routerLine().colorKey))});
            hits << MapHit{QString(), QRectF(r), QString(), [routers = figuresOf(map()).router.routers] { return routerTip(routers); }};
        }, NoRows);
        m_routers->setDescribedByTips(true);
        addPane(split, m_routers, tr("Known routers, last hour"));
        return split;
    }

    // the hints from the map alone: while I2P is off, the frame's sentence covers them
    void showMap(const NetworkMap &map, const MapHistory &history) override
    {
        const bool own = figuresOf(map).ownRouter;
        //: I2P tab, in place of the charts when the user's own router is used: it does not tell OctoMX these numbers
        const QString none = own ? tr("You use your own I2P router: it does not tell OctoMX these numbers, its own pages show them.")
                                 : tr("The charts fill while the I2P router runs.");
        setHint(m_tunnels, own || !(hasLine(history, C::TunnelsIn) || hasLine(history, C::TunnelsOut)) ? none : QString());
        setHint(m_routers, own || !hasLine(history, C::Routers) ? none : QString());
    }

    QString headerWords(const NetworkMap &map) const override
    {
        QStringList l;
        const i2pmap::Router &f = figuresOf(map).router;
        if (f.routers >= 0)
            l << tr("routers known: %1").arg(fmt::number(f.routers));
        if (f.reach == i2pmap::Reach::Firewalled) l << coreText(QStringLiteral("firewalled"));
        else if (f.reach == i2pmap::Reach::Proxy) l << tr("through a proxy");
        const qint64 down = f.downBytesPerSecond, up = f.upBytesPerSecond;
        if (down >= 0 && up >= 0)
            //: I2P tab, the traffic of the router: "9.2 KB/s in, 8.1 KB/s out"
            l << tr("%1 in, %2 out").arg(fmt::rateLong(down), fmt::rateLong(up));
        return words::listOf(l);
    }

private:
    MapCanvas *m_tunnels = nullptr, *m_routers = nullptr;
};
} // namespace

NetworkView *createI2pView(NetworkTab *tab) { return new I2pView(tab); }

} // namespace mx::ui
