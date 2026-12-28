// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] Demo core: the tab "Http" of the Networks page. All data is invented: names of the domains for documentation
// (example.org, example.net, example.com), an address of the ranges for documentation (demo_util.h). One row for each
// state the plugin reports (src/net/http/http_map.cpp).
// [maps-3] The rows are the nodes of the map, as the plugin has them (mx/maps/http_map.h).
#include "mock/maps/demo_maps.h"
#include "mock/maps/demo_util.h"
#include "mx/maps/http_map.h"
#include "mx/network_map.h"

namespace mx::mock {

namespace {
using namespace mx::httpmap;

MapNode server(const QString &host, int port, Use use, int open, int errors, const TypedText &lastError = {})
{
    MapNode n;
    n.id = n.address = host + QLatin1Char(':') + QString::number(port);
    n.name = port == 443 ? host : n.id;
    Node d;
    d.use = use;
    d.open = open;
    d.allowed = 4;
    d.errors = errors;
    d.lastError = MapReason{lastError};
    n.detail = d;
    return n;
}
template<typename F> MapNode with(MapNode n, F change)
{
    Node d = *n.detail.get<Node>();
    change(d);
    n.detail = d;
    return n;
}

NetworkMap httpDemoMap(qint64 now)
{
    NetworkMap m;
    const auto host = [](const char *name) { return QString::fromLatin1(name); };
    m.nodes = {
        server(host("mirror.example.org"), 443, Use::Transferring, 2, 0),
        with(server(host("mirror.example.net"), 443, Use::Transferring, 4, 0), [](Node &d) { d.waiting = 3; }),   // the user's own limit
        with(server(host("films.example.org"), 443, Use::Transferring, 1, 2), [](Node &d) { d.refusesMore = true; }),
        with(server(host("old.example.com"), 443, Use::Transferring, 1, 0), [](Node &d) { d.noRanges = true; }),
        with(server(host("files.example.com"), 443, Use::Busy, 0, 0), [now](Node &d) { d.busyUntil = now + 28000; }),
        server(demo::docHost(0), 8080, Use::Retrying, 0, 3, MX_TT("Connection timed out")),
        server(host("archive.example.org"), 443, Use::NotUsed, 0, 1, MX_TT("File not found (HTTP 404)")),
        // [maps-618] a redirect from the internet to this computer or its network, refused (http_util.cpp)
        server(host("links.example.com"), 443, Use::NotUsed, 0, 1, MX_TT("Redirected from the internet to this computer or its network: refused")),
        server(host("download.example.net"), 443, Use::PassedOn, 0, 0),
        server(host("music.example.org"), 443, Use::NotUsed, 0, 1),
    };
    return m;
}
} // namespace

DemoNetwork demoHttp()
{
    DemoNetwork d;
    d.map = httpDemoMap;
    return d;
}

} // namespace mx::mock
