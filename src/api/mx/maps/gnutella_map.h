// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of Gnutella (docs/designs/network-maps/gnutella.md). Shared by the plugin
// (src/net/gnutella/gnut_map.cpp), the demo core and the view.
//
// MapNode: a link to an ultrapeer there is now, those being set up too; name = its program. A link that closes is gone
// at once. Ultrapeers we only remember are a number (Figures::known) and rows of NetworkPlugin::servers().
// MapRun: one of the user's last searches (MapRunLog). MapStep: one user who answered; node = the user's servent ID (or
// the address when an answer has none), from = the ultrapeer that brought the answer by the shortest way, answered = when
// the first answer came, results = files that match the search. asked = the ultrapeers we sent the search to, each once
// (they are nodes of the map, not steps: the users behind them are not asked by us); answered = the users who answered,
// each once; stepsLeftOut = users who answered and are no step. Past MapSteps::kMaxNodes users of one search nothing more
// is told apart, and answered and stepsLeftOut mean "at least" (a flood of made-up IDs costs no memory). What others
// search for is only counted.
// [maps-618] review C: asked and answered count two different kinds, ultrapeers and users: a user may answer through an
// ultrapeer that passed the search on from another, so answered may be larger than asked. No view shows "answered of
// asked" or a share of the two. The view reads asked only to say whether any ultrapeer has the search yet.
// [maps-3] Written by gnut_map.cpp and demo_gnutella.cpp, read by view_gnutella.cpp.
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QString>

#include "mx/map_detail.h"

namespace mx::gnutmap {

enum class Link : quint8 { None = 0, Connecting, Greeting, Linked };   // Greeting: the socket is open, the handshake runs
enum class Table : quint8 { NotSent = 0, Current, Old };              // our search table (QRP) at this ultrapeer

struct Node {                                  // MapNode::detail
    Link   link = Link::None;
    bool   tls = false;
    qint64 linkedSince = 0;
    int    pingMs = -1;
    qint64 bytesIn = 0, bytesOut = 0;          // as sent on the wire
    qint64 messagesIn = 0, messagesOut = 0;
    bool   deflate = false;                    // compressed in at least one direction
    Table  table = Table::NotSent;
    bool   noQueries = false;                  // it asked us to send it no searches (hops flow 0)
    bool   pushProxy = false;                  // it passes requests on to us while we are firewalled
    int    found = 0;                          // users of the newest search whose shortest way came through it (of its steps)
    MX_MAP_FIELDS(Node, link, tls, linkedSince, pingMs, bytesIn, bytesOut, messagesIn, messagesOut, deflate, table,
                  noQueries, pushProxy, found)
};

enum class Answer : quint8 { None = 0, Direct, Firewalled, Busy };   // busy comes first (firewalled says the rest)

// the hops of an answer are written by others: more than this counts as this
inline constexpr int kFarthest = 7;

struct Step {                                  // MapStep::detail
    Answer  answer = Answer::None;
    int     hops = 0;                          // 0..kFarthest: how many passed the answer on; 0 = the ultrapeer's own
    QString program;
    QString address;                           // what the answer says; empty = none that can be reached
    bool    firewalled = false;
    MX_MAP_FIELDS(Step, answer, hops, program, address, firewalled)
};

inline constexpr int kCells = 1024;

struct Figures {                               // NetworkMap::detail
    int        tableSlots = 0, tableSlotsUsed = 0;   // of the search table ("slots" is a word of Qt's moc)
    QByteArray cells;                          // kCells bytes: used slots of each part of the table
    int        files = 0;                      // shared on Gnutella
    int        known = 0;                      // ultrapeers remembered, the linked ones too
    int        wanted = 0;                     // links the settings ask for
    bool       firewalled = false;             // we ourselves
    MX_MAP_FIELDS(Figures, tableSlots, tableSlotsUsed, cells, files, known, wanted, firewalled)
};

// MapCounter::key: messages of all links by kind since the start, two directions of six kinds
enum class Counter : quint8 {
    None = 0,
    QueryIn, QueryOut, HitIn, HitOut, PushIn, PushOut, PingIn, PingOut, TableIn, TableOut, OtherIn, OtherOut,
};

// the kinds of messages, and their counters both ways
enum class Message : quint8 { Query = 0, Hit, Push, Ping, Table, Other };   // Ping: ping and pong; Other: vendor, bye, unknown
inline constexpr int kMessageKinds = 6;
inline constexpr Counter kCounterIn[kMessageKinds] = {Counter::QueryIn, Counter::HitIn, Counter::PushIn, Counter::PingIn, Counter::TableIn, Counter::OtherIn};
inline constexpr Counter kCounterOut[kMessageKinds] = {Counter::QueryOut, Counter::HitOut, Counter::PushOut, Counter::PingOut, Counter::TableOut, Counter::OtherOut};

} // namespace mx::gnutmap
