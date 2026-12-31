// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/models/row_names.h"

#include "mx/map_limits.h"
#include "mx/maps/bittorrent_map.h"
#include "mx/maps/kad_map.h"
#include "ui/kit/address_privacy.h"
#include "ui/kit/core_text.h"
#include "ui/models/server_model.h"
#include "ui/pages/maps/map_words.h"

namespace mx::ui::rownames {

namespace {
// a server's name as its owner chose it, without any address. A name of ours (ownName) is translated and stays
QString chosen(const ServerEntry &e)
{
    return e.ownName ? coreText(e.name) : withoutAddressesInName(mapText(e.name), {e.address});
}
QString chosen(const MapNode &n) { return withoutAddressesInName(n.name, {n.address}); }
// a name of ours that names a peer by its ID ("OctoMX peer 1a2b3c4d"): hidden whole, as the ID
QString ownWithId(const ServerEntry &e) { return shownAddress(coreText(e.name)); }

// OctoMX: a user's name is the user's own; a peer without one is named by its ID; a bootstrap peer the user added (a
// static row) by a name of ours that holds no ID ("Bootstrap peer"): translated, and it stays under Hide (as Kad's)
QString octomx(const NetRow &r)
{
    if (!r.hasServer) return chosen(r.node);
    if (r.server.isStatic) return chosen(r.server);
    return r.server.ownName && !r.server.name.isEmpty() ? ownWithId(r.server) : chosen(r.server);
}

// BitTorrent: a bootstrap router or tracker by its name (its host: hidden with the host of its URL); a DHT node by its ID
QString bittorrent(const NetRow &r)
{
    if (r.hasServer) return chosen(r.server);
    return shownAddress(QString::fromLatin1(partOf<btmap::Node>(r.node.detail).nodeId.toHex()).toUpper());
}

// eD2k: a server without a name of its own is called by its address
QString ed2k(const QString &name, const QString &address)
{
    return name.isEmpty() || name == address ? shownAddress(address) : withoutAddressesInName(mapText(name), {address});
}
QString ed2k(const NetRow &r) { return r.hasServer ? ed2k(r.server.name, r.server.address) : ed2k(r.node.name, r.node.address); }

// Kad: a contact by its ID (the node's, or the name "Kad 1a2b3c4d" the plugin gives it), a bootstrap node by its name
QString kad(const NetRow &r)
{
    if (const kadmap::Node *k = r.hasNode ? r.node.detail.get<kadmap::Node>() : nullptr) return shownAddress(k->idHex.left(8).toUpper());
    if (r.hasServer && r.server.isStatic) return chosen(r.server);
    return shownAddress(r.hasServer ? mapText(r.server.name) : r.node.name);
}

// Gnutella: the program (vendor) an ultrapeer said, as the plugin names its row; a remembered one by its host name
// (hidden as an address, as a host the user added), or by its address while it has said none. A row is named by its
// server when it has one (the tree has no map node)
QString gnutella(const NetRow &r)
{
    if (!r.hasServer) return withoutAddressesInProgram(r.node.name, {r.node.address});
    const ServerEntry &e = r.server;
    if (e.name == e.address) return shownAddress(e.address);
    return e.isStatic ? shownAddress(mapText(e.name)) : withoutAddressesInProgram(mapText(e.name), {e.address});
}

// Soulseek: a user's name is the user's ID on the network; the server by its name
QString soulseek(const NetRow &r)
{
    if (r.hasServer) return chosen(r.server);
    return r.node.name.isEmpty() ? MapWords::tr("not known yet") : shownAddress(r.node.name);
}

// ed3k: a node by its ID (the first 12 of its 32 hex digits)
QString ed3k(const NetRow &r) { return shownAddress(r.id.left(12)); }

// rats: a peer's program; a peer that said none is named by its ID (a name of ours: "rats peer 1a2b3c4d"). A row is
// named by its server when it has one (the tree has no map node)
QString rats(const NetRow &r)
{
    if (!r.hasServer) return withoutAddressesInProgram(r.node.name, {r.node.address});
    if (r.server.ownName) return ownWithId(r.server);
    return withoutAddressesInProgram(mapText(r.server.name), {r.server.address});
}

// HTTP: a server is its host, which is its address
QString http(const NetRow &r) { return shownAddress(r.hasServer ? mapText(r.server.name) : r.node.name); }
} // namespace

QString of(const NetRow &r)
{
    const Net n = r.net != Net::Unknown ? r.net : r.server.net;
    QString name;
    switch (n) {
    case Net::Overlay: name = octomx(r); break;
    case Net::BitTorrent: name = bittorrent(r); break;
    case Net::ED2K: name = ed2k(r); break;
    case Net::Kad: name = kad(r); break;
    case Net::Gnutella: name = gnutella(r); break;
    case Net::Soulseek: name = soulseek(r); break;
    case Net::Ed3k: name = ed3k(r); break;
    case Net::Rats: name = rats(r); break;
    case Net::Http: name = http(r); break;
    default: name = r.hasServer ? chosen(r.server) : chosen(r.node); break;   // Web (an index by its name), I2P
    }
    // as 6.16: a server without a name by its network's
    return name.isEmpty() && r.hasServer ? netName(n) : name;
}

QString ofNode(Net n, const MapNode &node)
{
    NetRow r;
    r.net = n;
    r.id = node.id;
    r.hasNode = true;
    r.node = node;
    return of(r);
}

} // namespace mx::ui::rownames
