// SPDX-License-Identifier: GPL-3.0-or-later
// [6.17] What a row of a network is called on the Networks page: the name of a server, node, peer or index, and how it
// reads while Hide Addresses is on. ONE function per network decides it (row_names.cpp); the tree of Protocol Networks,
// the name column of the network's view (Name, ID, Program, User, Server: what names a row there), its map labels and
// tool tips, and the window Server Messages all ask ServerModel::rowName() / nodeName(), which come here. No caller has
// a rule of its own.
//
// Under Hide Addresses no address, host, port or ID shows. Each network says which kind of text a name is (address
// _privacy.h): a name its owner chose (an eD2k server, an index, an OctoMX user) goes through withoutAddressesInName; a
// program (a Gnutella vendor, a rats peer's program) through withoutAddressesInProgram; a name that IS an address or an
// ID (a Kad contact "Kad 1a2b3c4d", an ed3k node's ID, an HTTP host, a Soulseek user, a BitTorrent node's ID, a name of
// ours that names a peer by its ID: "OctoMX peer 1a2b3c4d") is hidden whole.
#pragma once

#include <QtCore/QString>

#include "mx/network_map.h"
#include "mx/types.h"

namespace mx::ui {

struct NetRow;

namespace rownames {
QString of(const NetRow &r);                              // by the row's network (NetRow::net)
QString ofNode(mx::Net n, const mx::MapNode &node);       // a node of the network's map that has no row at hand
}

} // namespace mx::ui
