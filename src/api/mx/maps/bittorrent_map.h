// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the BitTorrent DHT (docs/designs/network-maps/bittorrent.md). Shared by the plugin, the demo core
// and the view.
// [maps-618] The typed parts (mx/map_detail.h): the plugin's worker thread makes them and posts the map to the plugin's
// thread; a part is never changed after that, so the map crosses as one copy (reference counts only).
//
// libtorrent runs one DHT node, with an ID and a routing table of its own, for each address it listens on: usually one for
// IPv4 and one for IPv6, more on a computer with several connections. Each is a "table" here.
//
// MapNode: a node of a table. id = its address as ServerEntry::id writes it ("ip:port"), so a node the user added by its
// IP address is one row with it; place = the first 8 bytes of its ID xor the own ID of its table.
// MapRun: one lookup that runs now. started = when the map saw it first; target = the ID or info hash looked for;
// subject = the torrent's name when it is one of ours. [maps-618] libtorrent tells only totals of a lookup
// (dht_lookup, from traversal_algorithm::status()), and they are counts of nodes: each node is asked once, then waits,
// answers (once) or times out (once). So asked = waiting + answered + timeouts, answered = nodes that answered, and no
// node is a step: stepsLeftOut = asked. A node libtorrent drops unanswered when a lookup holds more than 100 is in none
// of the three (asked is then a little low, never high). results = -1: a lookup does not say what it found.
// [maps-618] review C: asked and stepsLeftOut are written for the common meaning of MapRun (and so that a map equals a
// map); the view shows waiting, answered, timeouts and left (Run) and reads neither: a lookup has no steps, so no
// "shown N of M" belongs to it. subject is empty for a torrent without a row in Transfers: such a lookup shows its target.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QString>

#include "mx/map_detail.h"

namespace mx::btmap {

struct Node {                                  // MapNode::detail
    QString    table;                          // Table::key of its table
    QByteArray nodeId;                         // 20 bytes
    qint64     seenSince = 0;                  // when the map saw it first (libtorrent does not say how long it is known)
    MX_MAP_FIELDS(Node, table, nodeId, seenSince)
};

enum class RunKind : quint8 {
    None = 0,
    Refresh,           // looks for nodes near the own ID
    FindPeers,         // looks for the peers of a torrent; when it ends, it announces us there (libtorrent does not tell them apart)
    OtherLookup,
};

struct Run {                                   // MapRun::detail
    RunKind kind = RunKind::None;
    QString table;                             // Table::key
    int     waiting = 0;                       // asked, no answer yet
    int     timeouts = 0;                      // no answer in time
    int     left = 0;                          // nodes it knows and did not ask
    MX_MAP_FIELDS(Run, kind, table, waiting, timeouts, left)
};

struct Table {
    QString    key;                            // its listen address, "ip:port"
    bool       ipv6 = false;
    QByteArray ownId;                          // 20 bytes
    QList<int> inUse;                          // nodes per bucket; bucket = bits shared with the own ID
    QList<int> spare;                          // replacements per bucket
    int        lookups = 0;                    // running, also those left out of the runs
    MX_MAP_FIELDS(Table, key, ipv6, ownId, inUse, spare, lookups)
};

struct Figures {                               // NetworkMap::detail; empty: no DHT runs
    QList<Table> tables;                       // the IPv4 ones first
    qint64       storedTorrents = 0;           // torrents of others this computer keeps peers of
    MX_MAP_FIELDS(Figures, tables, storedTorrents)
};

// MapCounter::key. There is no "find node" sent: libtorrent asks for nodes with "find peers" messages too
enum class Counter : quint8 {
    None = 0,
    Nodes,             // level, all tables
    Stored,            // level
    FindNodeIn, FindPeersIn, AnnounceIn, PingIn,
    FindPeersOut, AnnounceOut, PingOut,
};

// how many nodes a bucket holds: the first four (0 to 3 bits shared with the own ID) are larger
// (libtorrent's dht_extended_routing_table, which OctoMX leaves on)
inline int bucketRoom(int bucket)
{
    return bucket == 0 ? 128 : bucket == 1 ? 64 : bucket == 2 ? 32 : bucket == 3 ? 16 : 8;
}

} // namespace mx::btmap
