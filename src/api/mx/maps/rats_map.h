// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the Rats network (docs/designs/network-maps/rats.md). Shared by the plugin
// (net/overlay/rats_map.cpp), the demo core and the view.
//
// MapNode: a linked rats-search peer. id = its peer id (ServerEntry::id), name = its program, place = the first 8 bytes
// of its id. MapRun: one search of the user. MapStep: one peer it was sent to; results = the torrents this peer was the
// first to bring.
// [maps-3] The times of a run are of one clock: its start on the wall clock, everything after it counted from there on
// the monotonic clock of the search, so a wall clock that jumps during a run moves no step out of it.
#pragma once

#include "mx/map_detail.h"

namespace mx::ratsmap {

// What a peer did for a search. A rats-search peer without results sends nothing, so slow, empty and broken look the
// same: there is no "failed"
enum class Answer : quint8 {
    NotAsked = 0,      // linked after the search, or no search yet
    Waiting,           // asked, nothing came yet
    GaveResults,       // at least one torrent nobody had brought before (or one over the search's maximum)
    NothingNew,        // only torrents another peer had brought already
    GaveNothing,       // the search is over and nothing came
};

enum class Link : quint8 { Unknown = 0, Tcp, Udp, Relay };

struct Node {                                  // MapNode::detail
    Answer  newest = Answer::NotAsked;         // what it did for the newest search
    int     fresh = 0;                         // of the newest search: torrents it was the first to bring
    int     repeated = 0;                      // of the newest search: torrents another peer had brought before
    int     overLimit = 0;                     // of the newest search: matching torrents left out (the search had its maximum),
                                               // each once however often the peer sends it
    Link    link = Link::Unknown;
    bool    inbound = false;                   // it opened the link
    qint64  linkedSince = 0;
    qint64  torrents = -1;                     // what it says it has; -1 = not told
    qint64  files = -1;                        // in its torrents, as it says; -1 = not told
    int     firstResultMs = -1;                // from a search to its first result, the average of its last searches; -1 = none
    MX_MAP_FIELDS(Node, newest, fresh, repeated, overLimit, link, inbound, linkedSince, torrents, files, firstResultMs)
};

struct Step {                                  // MapStep::detail
    Answer answer = Answer::NotAsked;
    int    repeated = 0;                       // torrents another peer had brought before
    int    overLimit = 0;                      // matching torrents left out: the search had its maximum (each once)
    MX_MAP_FIELDS(Step, answer, repeated, overLimit)
};

enum class Reach : quint8 { NotKnown = 0, Reachable, NotReachable };   // others opened a link to us

struct Figures {                               // NetworkMap::detail; empty: the network does not run
    int   dhtNodes = -1;                       // -1: the DHT does not run
    int   maxLinks = 0;                        // 0: no limit
    Reach reach = Reach::NotKnown;
    MX_MAP_FIELDS(Figures, dhtNodes, maxLinks, reach)
};

} // namespace mx::ratsmap
