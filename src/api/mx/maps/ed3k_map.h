// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of ed3k (docs/designs/network-maps/ed3k.md). Shared by the plugin (src/net/ed3k/ed3k_map.cpp), the
// demo core and the view.
//
// MapNode: a peer with an open connection, a contact of the routing table, or both. id = its node ID in hex, as in
// NetworkPlugin::servers(); name = its program; place = the distance from the own routing ID (table nodes only).
#pragma once

#include <QtCore/QString>
#include <QtCore/QStringList>

#include "mx/map_detail.h"

namespace mx::ed3kmap {

// the first of its roles in this order; Other: connected, and none of them
enum class Kind : quint8 { None = 0, Relay, IndexNode, User, Leaf, Router, Other };

// how it is in the routing table. [maps-3] The plugin writes Checked or CheckFailed; a view says CheckDue for a Checked
// one from checkDueAt on (the map does not change by the clock alone)
enum class TableState : quint8 { NotInTable = 0, Checked, CheckDue, CheckFailed };

inline constexpr int kMaxFiles = 5;            // file names of one kind a node lists

struct Node {                                  // MapNode::detail
    Kind       kind = Kind::None;
    bool       relay = false;                  // holds a place for this computer, so that others can reach it
    bool       indexNode = false;              // keeps the records of every file
    bool       user = false;                   // a file transfer, running or waiting
    bool       leaf = false;                   // this computer holds a place for it
    bool       router = false;                 // takes part in the lookups of others
    TableState table = TableState::NotInTable;
    qint64     lastCheck = 0;                  // of the routing table
    qint64     checkDueAt = 0;                 // the table checks it again from then on; 0: not in it, or its check failed
    bool       open = false;                   // a connection is open; the next three are of it
    bool       inbound = false;
    qint64     openSince = 0;
    int        rttMs = -1;
    QString    introducedBy;                   // the node ID of the relay that introduced both sides; they talk directly
    // file names (own downloads and shares), at most kMaxFiles of a kind; empty: not known
    QStringList downloads;                     // this computer takes them from it now
    QStringList waitsFor;                      // this computer waits for them there
    QString    upload;                         // it takes this file from here now
    QString    uploadWaits;                    // it waits here for this file
    MX_MAP_FIELDS(Node, kind, relay, indexNode, user, leaf, router, table, lastCheck, checkDueAt, open, inbound, openSince, rttMs,
                  introducedBy, downloads, waitsFor, upload, uploadWaits)
};

enum class Reach : quint8 {
    Unknown = 0,       // too few nodes have said what they see of this computer
    Open,
    NotConfirmed,      // no test has shown it either way yet
    Closed,
};

struct Figures {                               // NetworkMap::detail; empty: the network does not run
    Reach   reach = Reach::Unknown;
    bool    reachable = false;                 // open or through relays; false: no source record goes out
    QString ownId;                             // hex
    QString ownAddress;                        // as others see it; empty: not known
    bool    canStore = false;                  // enough nodes are known to publish
    int     filesRead = 0, filesWaiting = 0;
    int     placesDone = 0, placesWaiting = 0, placesFailed = 0;   // this computer's source records
    int     wordsDone = 0, wordsWaiting = 0, wordsFailed = 0;      // the words of the names, one for every 256 files with it
    int     wordsFull = 0;                     // no node had room
    bool    serves = false;                    // works for others (a router that is reachable, or an index node); then:
    int     records = 0, relayed = 0, relaySlots = 0;
    MX_MAP_FIELDS(Figures, reach, reachable, ownId, ownAddress, canStore, filesRead, filesWaiting, placesDone,
                  placesWaiting, placesFailed, wordsDone, wordsWaiting, wordsFailed, wordsFull, serves, records, relayed,
                  relaySlots)
};

// [maps-3] the counters (NetworkPlugin::mapCounters): the requests of others this node answered, routing ones too, as
// the sum since the start (the answers of the last minute are the last six steps of its history)
enum class Counter : quint8 { None = 0, Answers };

} // namespace mx::ed3kmap
