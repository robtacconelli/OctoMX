// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The tab "Http" of the Networks page (docs/designs/network-maps/http.md), shared by the plugin, the demo core
// and the view.
//
// [maps-2] HTTP has no picture; its map has a node for every web server downloads use now or used in this session, with
// the numbers. The view builds the words of a row from them; nothing reads numbers back out of a text. The rows of the
// tab are these nodes; HttpPlugin::servers() has none.
//   MapNode::id   "host:port", never more of an address: a link can hold a password or a key (ServerEntry::id too).
//                 [maps-3] A host so long that "host:port" is over kMapTextMax: the host is cut and "~" and 8 hex digits
//                 of a hash of the whole key go before ":port", so that the id stays unique and keeps its port
//   MapNode::name the host, with the port when it is not the usual one; a host too long is cut, the port stays
#pragma once

#include "mx/map_detail.h"
#include "mx/maps/map_reason.h"

namespace mx::httpmap {

enum class Use : quint8 {
    NotUsed = 0,       // no download uses it now
    PassedOn,          // a download went on with another server
    Ready,
    Connecting,
    Transferring,
    Busy,              // it said "busy": asked again at busyUntil
    Retrying,          // the last request failed (lastError); asked again
};

struct Node {                                  // MapNode::detail
    Use       use = Use::NotUsed;
    int       open = 0;                        // connections open now, of all downloads
    int       allowed = 0;                     // http/maxConnectionsPerServer
    int       errors = 0;                      // requests that failed in this session, of all downloads
    bool      noRanges = false;                // it sends whole files only
    bool      refusesMore = false;             // it allows no more connections
    qint64    busyUntil = 0;                   // Busy: when it is asked again (wall clock; the view counts the seconds)
    MapReason lastError;                       // Retrying, and Not used after a failure; plain text (mapText)
    int       waiting = 0;                     // requests that wait for the user's own limit (open == allowed)
    MX_MAP_FIELDS(Node, use, open, allowed, errors, noRanges, refusesMore, busyUntil, lastError, waiting)
};

} // namespace mx::httpmap
