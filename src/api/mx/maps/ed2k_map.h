// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of eD2k (docs/designs/network-maps/ed2k.md). Filled by src/net/ed2k/ed2k_map.cpp, drawn by
// src/ui/pages/maps/view_ed2k.cpp.
//
// MapNode: a server of the list; id = address = ServerInfo::id ("ip:port", or "host:port" with a host name, which is a
// plain one: an address or a DNS name, refused otherwise where a server enters the list), name = its name (mapText). Of
// two entries of one id the first is the node and the other is counted in nodesLeftOut.
// MapRun: one search of the user (mx/map_run_log.h: the last kMapUserRuns, the counts of nodes). MapStep: a server it
// asked or meant to ask, once however it was asked; node = the server's id, results = the rows it brought that no other
// had before it (their sum is the run's results). heardOf: when the server became part of the search.
#pragma once

#include <QtCore/QString>

#include "mx/map_detail.h"

namespace mx::ed2kmap {

enum class ServerState : quint8 {
    NotAsked = 0,      // no status request was answered or given up in this session
    LoggedIn,          // the server we are logged in to (its answer time may still be unknown: -1)
    Connecting,
    Answers,           // answered a status request in this session
    NoAnswer,          // did not answer it (asked at least twice)
};

// The server's own words: -1 = it did not say
struct Node {                                  // MapNode::detail
    ServerState state = ServerState::NotAsked;
    qint64  loggedInSince = 0;                 // only of the server we are logged in to
    qint64  lastStatusAnswer = 0;              // its last answer to our UDP status request (whole seconds)
    int     statusAnswerMs = -1;               // how long that answer took
    qint64  files = -1;
    qint64  users = -1, lowIdUsers = -1;
    qint64  softFiles = -1, hardFiles = -1;    // the most files of one user
    QString version;
    int     failedLogins = 0;                  // in a row
    bool    obfuscation = false, largeFiles = false;
    bool    compression = false;               // known only of the server we are logged in to
    bool    fake = false;                      // looks like one of the known fake servers
    bool    lowId = false;                     // only of the server we are logged in to
    MX_MAP_FIELDS(Node, state, loggedInSince, lastStatusAnswer, statusAnswerMs, files, users, lowIdUsers, softFiles,
                  hardFiles, version, failedLogins, obfuscation, largeFiles, compression, fake, lowId)
};

enum class StepState : quint8 {
    NotAsked = 0,      // its turn has not come; when the run has ended: it was not asked
    Asked,             // no answer so far; over UDP a server that has nothing may not answer at all
    Answered,
    Nothing,           // it answered that it has nothing
};

struct Step {                                  // MapStep::detail
    StepState state = StepState::NotAsked;
    bool overTcp = false;                      // the server we were logged in to (also when it was asked over UDP before)
    int  sent = 0;                             // rows it sent, those another server had sent before included
    bool more = false;                         // it has more than we asked for
    MX_MAP_FIELDS(Step, state, overTcp, sent, more)
};

// the user's files on the server we are logged in to
struct Figures {                               // NetworkMap::detail; empty: the network does not run
    bool   loggedIn = false;                   // the numbers below are of a server only when true
    int    offered = 0, waiting = 0;
    int    overLimit = 0;                      // more than the server takes of one user (limit)
    int    tooLarge = 0;                       // over 4 GB on a server that cannot, or over the limit of eD2k
    int    limit = 0;                          // 0 = none
    int    perPacket = 0;
    qint64 packetEveryMs = 0;
    qint64 nextPacket = 0;                     // only while files are waiting
    int    callbacks = 0;                      // LowID users' callback requests of this session
    MX_MAP_FIELDS(Figures, loggedIn, offered, waiting, overLimit, tooLarge, limit, perPacket, packetEveryMs, nextPacket,
                  callbacks)
};

// MapCounter::key
enum class Counter : quint8 {
    None = 0,
    Offered,           // level: files offered now
    Callbacks,         // LowID users' callback requests
    Results,           // of all searches
};

} // namespace mx::ed2kmap
