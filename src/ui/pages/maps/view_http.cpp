// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Http" of the Networks page (docs/designs/network-maps/http.md): no picture, a list of the web servers
// downloads use now or used in this session. It answers whether a server limits a download or the user's own setting.
// [maps-3] The rows are the nodes of the map (mx/maps/http_map.h): the words of a row are built here from its
// numbers, nothing is read back out of a text. The map is read while the tab is on the screen, as every other one.
#include <QtCore/QCoreApplication>

#include "mx/maps/http_map.h"
#include "mx/settings_keys.h"
#include "mx/typed_text.h"
#include "mx/ui_text.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/core_text.h"
#include "ui/kit/format.h"
#include "ui/pages/maps/map_columns.h"
#include "ui/pages/maps/map_look.h"
#include "ui/pages/maps/map_words.h"
#include "ui/pages/maps/network_view.h"

namespace mx::ui {

namespace {
namespace hm = mx::httpmap;
namespace colors = keys::colors;

const hm::Node &httpOf(const NetRow &r) { return partOf<hm::Node>(r.node.detail); }   // a row without a node: defaults

QLatin1StringView lookOf(const hm::Node &d)
{
    switch (d.use) {
    case hm::Use::Transferring:
    case hm::Use::Ready: return colors::MapGood;
    case hm::Use::Connecting:
    case hm::Use::Busy:
    case hm::Use::Retrying: return colors::MapWaiting;
    case hm::Use::PassedOn:
    case hm::Use::NotUsed: break;
    }
    return d.lastError.isNull() ? colors::MapIdle : colors::MapBad;
}

class HttpView : public NetworkView {
    Q_DECLARE_TR_FUNCTIONS(NetworkMaps)
public:
    using NetworkView::NetworkView;

    QList<RowColumn> columns() const override
    {
        // used now, being asked, failed; a server nobody uses now is no fault: gray, not the red of one whose last request
        // failed
        ColumnList l([](const NetRow &r) { return mapdraw::Look{lookOf(httpOf(r))}.color(); });
        l.add(tr("Server"), 220, &ServerModel::rowName);   // the host is the address (row_names.cpp)
        l.add(tr("Connections"), 90, [](const NetRow &r) {
             const hm::Node &d = httpOf(r);
             //: Networks page, HTTP: connections open to a web server, of the most the settings allow: "3 of 4"
             return tr("%1 of %2").arg(fmt::number(d.open), fmt::number(d.allowed));
         }).right().sortBy([](const NetRow &r) { return QVariant(httpOf(r).open); });
        l.add(tr("Errors"), 60, [](const NetRow &r) { return httpOf(r).errors > 0 ? fmt::number(httpOf(r).errors) : QString(); }).right().sortBy([](const NetRow &r) {
            return QVariant(httpOf(r).errors);
        });
        l.add(tr("State"), 380, [this](const NetRow &r) { return stateText(r); }).fill();
        return l.list();
    }

private:
    // what a server does now, and who holds a download back: the user's own limit, or the server. [maps-3] The seconds of
    // "retry in" from busyUntil and now (NetworkView::now(), frozen at Pause): the list is drawn again every second.
    // The words of the transfers' sources are the core's (the Transfers page shows the same, through coreText()); the
    // others are this list's own. The reason of a failure is the core's: under Hide Addresses the values of others in
    // it (a host, the words of Qt or of the server) are hidden first, so the words of the program around them are
    // still translated
    QString stateText(const NetRow &r) const
    {
        const hm::Node &d = httpOf(r);
        const QString why = coreText(withoutOthersValues(d.lastError.text));
        QStringList parts;
        switch (d.use) {
        case hm::Use::Transferring: parts << coreText(d.noRanges ? MX_TT("Transferring (no range support)") : MX_TT("Transferring")); break;
        case hm::Use::Busy: parts << coreText(MX_TT("Server busy, retry in %1 s").num(int(qMax<qint64>(0, (d.busyUntil - now() + 999) / 1000)))); break;
        case hm::Use::Retrying:
            //: Networks page, HTTP, State: after the reason a request to this server failed ("Connection timed out, trying again")
            parts << why << tr("trying again");
            break;
        case hm::Use::Connecting: parts << coreText(MX_TT("Connecting...")); break;
        case hm::Use::Ready: parts << coreText(d.noRanges ? MX_TT("Ready (no range support)") : MX_TT("Ready")); break;
        case hm::Use::PassedOn:
            //: Networks page, HTTP, State: this server sent the download on to another one (a redirect)
            parts << tr("Passed on to another server");
            break;
        case hm::Use::NotUsed:
            //: Networks page, HTTP, State: no download uses this server now, and its last request did not fail
            parts << (d.lastError.isNull() ? tr("Not used now") : why);
            break;
        }
        //: Networks page, HTTP, State: requests to this server held back by the user's own limit of connections per server
        if (d.waiting > 0) parts << tr("%n requests wait for a free connection (your limit per server)", nullptr, d.waiting);
        //: Networks page, HTTP, State: the server refused another connection (it allows no more from you)
        if (d.refusesMore) parts << tr("the server allows no more connections");
        return words::listOf(parts);
    }
};
} // namespace

NetworkView *createHttpView(NetworkTab *tab)
{
    return new HttpView(tab);
}

} // namespace mx::ui
