// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of Kad (docs/designs/network-maps/kad.md). Shared by the plugin (src/net/ed2k/kad/kad_map.cpp), the
// demo core and the view (src/ui/pages/maps/view_kad.cpp).
//
// MapNode: one contact of the routing table, the closest first. id = address = "ip:port" as in servers(), place = the
// first 8 bytes of its distance from our own ID. The bootstrap nodes are in servers() only.
// MapRun: one lookup. results = -1: this kind has none, or they are not known. steps is empty for a lookup nobody
// recorded (it started before the map was opened); then stepsLeftOut = asked (the nodes it only heard of are not
// counted). A node of our own table is a step once it is asked. asked and answered count nodes on every kind. A search
// of the user that ran when the user cleared the history is not shown any more; it goes on.
// MapStep: node and from as MapNode::id, place = the first 8 bytes of its distance from the lookup's target,
// results = what it gave the lookup.
#pragma once

#include <QtCore/QList>
#include <QtCore/QString>

#include <array>

#include "mx/map_detail.h"

namespace mx::kadmap {

// the age class of the routing table (Contact::type). A contact that is being checked is one class lower until it
// answers, so a node that never answered goes from NotChecked to NoAnswer.
enum class Age : quint8 { None = 0, Over2Hours, Over1Hour, Under1Hour, NotChecked, NoAnswer };
inline constexpr int kAges = int(Age::NoAnswer) + 1;   // for arrays indexed by int(Age)

enum class RunKind : quint8 {
    None = 0,
    LookAround,        // a random ID, to fill a zone of the table
    LookAroundSelf,    // our own ID
    FindSources,
    Search,            // a word of the user's search
    PublishFile,
    PublishWord,
    FindBuddy,
    FindSource,
    FirewallTest,      // looks for nodes that can test our UDP port
};

// Silent: asked, and no answer until the lookup ended. While it runs a step stays Asked, and a view says "no answer" from
// kSilentMs after `asked` on (Kad has no message for it; the map does not change by the clock alone)
enum class StepState : quint8 { None = 0, HeardOf, Asked, Answered, GaveResults, Silent };
inline constexpr int kSilentMs = 10000;

struct Node {                                  // MapNode::detail
    Age        age = Age::None;
    QString    idHex;                          // its Kad ID, 32 hex digits, the most significant first
    quint8     version = 0;                    // of the Kad protocol
    bool       verified = false;               // its address was proven
    qint64     inTableSince = 0;               // of this start of OctoMX
    qint64     lastHello = 0;                  // the last hello it sent itself; 0 = never
    MX_MAP_FIELDS(Node, age, idHex, version, verified, inTableSince, lastHello)
};

struct Step {                                  // MapStep::detail
    StepState state = StepState::None;
    quint8    version = 0;                     // of the Kad protocol
    qint64    reached = 0;                     // the search or store request itself went to it; 0 = not
    MX_MAP_FIELDS(Step, state, version, reached)
};

struct Run {                                   // MapRun::detail
    RunKind kind = RunKind::None;
    // [maps-3] a search of the user whose lookup has not started: a lookup of the same word runs (Kad looks a word up
    // once at a time), or 64 lookups run. No steps yet, asked 0; it gets its steps (as a run of another id: the number of
    // its lookup) when the lookup starts
    bool    waiting = false;
    MX_MAP_FIELDS(Run, kind, waiting)
};

// a leaf of the routing table: all contacts whose distance from us starts with the first `level` bits of `prefix`.
// Together the zones cover every distance once, so place tells the zone of a contact. level is at most kZoneLevels: a
// table goes deeper only next to our own ID and only with IDs chosen for it (about 10^10 users would be needed), and
// its leaves under one prefix of 32 bits are one zone here, with more than 10 contacts then.
inline constexpr int kZoneLevels = 32;
struct Zone {
    int     level = 0;
    quint32 prefix = 0;
    std::array<int, kAges> contacts{};         // by int(Age)
    qint64  nextLookup = 0;                    // not before; 0 = this zone gets none
    int count() const
    {
        int n = 0;
        for (const int c : contacts) n += c;
        return n;
    }
    MX_MAP_FIELDS(Zone, level, prefix, contacts, nextLookup)
};

struct Figures {                               // NetworkMap::detail
    qint64 users = 0;                          // an estimate; 0 = none yet
    qint64 stored = 0;                         // entries kept here for others
    int    lookups = 0;                        // running now, also those over the limit of runs
    int    reachBits = 0;                      // bits a node must share with a target to be asked for results
    QList<Zone> zones;                         // the closest first; complete also when nodes were left out
    MX_MAP_FIELDS(Figures, users, stored, lookups, reachBits, zones)
};

} // namespace mx::kadmap
