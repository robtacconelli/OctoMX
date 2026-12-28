// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of Soulseek (docs/designs/network-maps/soulseek.md). Shared by the plugin, the demo core and the view.
//
// MapNode: the server (its id is ServerEntry::id), the connections to users (name = the user), and the top of our branch
// of the search tree when it is not our parent (only its name is known).
// MapRun: one of the user's last searches; started = when the server got it. MapStep: one user who answered; node = the
// user's name (no node of the map: most connections of an answer end soon), answered = the time, results = the files
// that fit, 0 for a user whose answer had none (the picture leaves those out; Run::nothingFits counts them). A user is a
// step once, whatever it sends (MapRunLog): answered and stepsLeftOut count users. Speed and queue are what the other
// program says, not a measurement.
// [maps-3] Written by slsk_map.cpp and demo_soulseek.cpp, read by view_soulseek.cpp.
#pragma once

#include <QtCore/QString>

#include "mx/map_detail.h"

namespace mx::slskmap {

enum class Kind : quint8 {
    None = 0,
    Server,
    Parent,            // the connection that brings the searches of others
    BranchTop,         // known by name only
    Connection,
};

// what a connection is for
enum class Purpose : quint8 {
    None = 0,          // the server, the top of the branch
    Opening,           // not connected yet, or it has not said yet who it is
    Searches,          // the parent
    Candidate,         // a possible parent
    FileStarting,      // a file connection before the file
    FileIn,            // brings a file
    FileOut,           // takes a file
    AnsweredYou,       // the last thing it brought was an answer to a search of the user
    YourAnswer,        // made for an answer of ours to a search
    AboutFiles,        // messages with a user files are exchanged with
    Messages,          // anything else
};

struct Node {                                  // MapNode::detail
    Kind    kind = Kind::None;
    Purpose purpose = Purpose::None;
    bool    inbound = false;
    qint64  since = 0;                         // the server: logged in since (0: not logged in); a connection: ready since
    bool    throughServer = false;             // the server passed the wish for this connection on
    bool    obfuscated = false;
    bool    claimed = false;                   // the name is what the other side says, not checked
    QString file;                              // FileIn and FileOut
    int     level = -1;                        // of the parent, or what a candidate says; -1 = not known
    MX_MAP_FIELDS(Node, kind, purpose, inbound, since, throughServer, obfuscated, claimed, file, level)
};

enum class Queue : quint8 { None = 0, FreeSlot, Short, Long };   // of the user who answered
inline constexpr int kLongQueue = 20;          // this many waiting are a long queue

struct Step {                                  // MapStep::detail
    Queue  queue = Queue::None;
    qint64 bytesPerSecond = 0;                 // 0 = not told
    int    waiting = 0;
    MX_MAP_FIELDS(Step, queue, bytesPerSecond, waiting)
};

struct Run {                                   // MapRun::detail
    int nothingFits = 0;                       // users whose answer had no file that fits (steps with no results)
    int notRead = 0;                           // answers not read at all: the list of results was full (no user known)
    MX_MAP_FIELDS(Run, nothingFits, notRead)
};

// where the searches of others come from now
enum class SearchSource : quint8 {
    NotAsked = 0,      // nothing is shared (or not logged in): they are of no use here
    Nobody,            // asked for, no parent: only the server may send them (fromServer() says whether it does now)
    FromParent,
};

struct Figures {                               // NetworkMap::detail
    QString      userName;                     // ours, while logged in
    SearchSource searchSource = SearchSource::NotAsked;
    qint64       serverSearchAt = 0;           // [maps-3] the newest search of somebody the server sent itself (wall
                                               // clock); 0 = none since the start. A time, not a state: the map stays
                                               // the same while nothing happens
    int          level = -1;                   // ours in the tree; -1: no parent
    int          folders = -1, files = -1;     // what the server was told we share; -1: nothing yet
    bool         reached = false;              // a user connected to our port since the start
    MX_MAP_FIELDS(Figures, userName, searchSource, serverSearchAt, level, folders, files, reached)
};

// without a parent the server counts as the sender of the searches of others this long after one of them
inline constexpr qint64 kFromServerMs = 60000;
// [maps-618] review C: a time of the server's search this far after `now` still counts (the writer and the view read the
// wall clock at slightly different moments); further in the future it does not: the wall clock was set back
inline constexpr qint64 kFromServerSlackMs = 5000;
// the server sends the searches of others now (now: NetworkView::now(), frozen at Pause)
inline bool fromServer(const Figures &f, qint64 now)
{
    const qint64 age = now - f.serverSearchAt;
    return f.searchSource == SearchSource::Nobody && f.serverSearchAt > 0 && age > -kFromServerSlackMs && age < kFromServerMs;
}

// MapCounter::key
enum class Counter : quint8 {
    None = 0,
    Passed,            // searches of others that came in
    Matched,           // of them, those with files of ours in the answer
};

} // namespace mx::slskmap
