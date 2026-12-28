// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] What a map on the Networks page is made of (docs/designs/network-maps/shared-design.md).
//
// [maps-2] The common part is here: nodes, runs with their steps, the limits, the clock. What only one network has is a
// plain struct of its own in mx/maps/<network>_map.h (Node, Step, Run, Figures), carried in the `detail` of the part it
// belongs to and read back only under its own type (mx/map_detail.h).
//
// Rules:
// * Read from memory only: no packet, no lookup, no file.
// * One clock: every time is a point in time of the wall clock, ms since 1970 (QDateTime::currentMSecsSinceEpoch),
//   0 = not known. A length of time is named ...Ms and is never a point in time. An age would change every second and
//   make every map a changed one; a view works out "3 min ago" as now - time (NetworkView::now(), ageText()). A plugin
//   that counts on a monotonic clock notes the wall time when a thing happens, or converts with one offset kept while
//   the program runs, so that a map in which nothing happened is equal to the one before.
// * Pause: while a tab is paused, every age on it stands still. Its "now" is the moment Pause was pressed, on every
//   tab the same; live, it is the wall clock (not `taken`: a map that did not change is not read again by the tab).
// * Words of others are plain text of at most kMapTextMax characters (mapText()). What others search for is counted,
//   never stored.
// * At most the limits below. A plugin builds no more; MapHub cuts every map to them all the same (clampToLimits).
#pragma once

#include <QtCore/QByteArray>
#include <QtCore/QList>
#include <QtCore/QMap>
#include <QtCore/QString>

#include "mx/map_detail.h"
#include "mx/map_limits.h"
#include "mx/types.h"

namespace mx {

// ---------------------------------------------------------------------------------------------------- which map
// A network's map has the number of its Net; I2P, a service of OctoMX and no Net, has one of its own. A map that
// nobody made is of no network.
enum class MapId : int {
    None = 0,
    // 1 to int(LastNet): the map of that network (mapIdOf)
    I2p = 100,
};
constexpr MapId mapIdOf(Net n) { return MapId(int(n)); }   // Net::Unknown: MapId::None
constexpr Net netOf(MapId m) { return int(m) >= 1 && int(m) <= int(LastNet) ? Net(int(m)) : Net::Unknown; }
QString mapName(MapId m);                                   // for the log: "Kad", "I2P"; empty for None

// the limits and mapText(): mx/map_limits.h

// --------------------------------------------------------------------------------------------------- the parts
struct MapNode {                 // one dot of the picture and one row of the list
    QString    id;               // unique in this map while the node is there; ServerEntry::id where there is one
    QString    name;             // from outside: through mapText(); empty = none
    QString    address;          // what "Hide Addresses" hides; empty = not known
    QByteArray place;            // the first 8 bytes of its ID or of its distance, for pictures ordered by ID; empty = none
    MapDetail  detail;           // <network>map::Node

    MX_MAP_FIELDS(MapNode, id, name, address, place, detail)
};

struct MapStep {                 // one node a run asked or heard of
    QString    node;             // MapNode::id, or what the network's Step says
    QString    from;             // the node that named it or brought its answer; empty = our own table, or not known
    qint64     heardOf = 0;      // when the run learnt of it
    qint64     asked = 0;        // when the request went to it; 0 = not asked
    qint64     answered = 0;     // when its first answer came; 0 = none
    int        results = 0;      // what it brought for the run (the network's header says what counts)
    QByteArray place;            // the first 8 bytes of its distance from the target; empty = none
    MapDetail  detail;           // <network>map::Step

    MX_MAP_FIELDS(MapStep, node, from, heardOf, asked, answered, results, place, detail)
};

// One search or lookup. The counts are of nodes, the same on every network: asked = nodes the request went to,
// answered = nodes that answered at least once, stepsLeftOut = nodes of the run that are not among the steps (over
// kMapMaxSteps, or not recorded); each counts the nodes left out too.
struct MapRun {
    QString    id;
    QString    subject;          // the user's own search words or file name, through mapText()
    QByteArray target;           // the ID or hash looked for; empty = none
    qint64     started = 0;
    qint64     ended = 0;        // 0 = runs
    int        asked = 0;
    int        answered = 0;
    int        results = 0;      // of the whole run; -1 = this kind has none, or they are not known
    QList<MapStep> steps;
    int        stepsLeftOut = 0;
    MapDetail  detail;           // <network>map::Run

    MX_MAP_FIELDS(MapRun, id, subject, target, started, ended, asked, answered, results, steps, stepsLeftOut, detail)
};

struct NetworkMap {
    MapId   id = MapId::None;    // set by MapHub
    qint64  taken = 0;           // when MapHub read it (wall clock). Not compared: a map read again is no other map
    QList<MapNode> nodes;
    int     nodesLeftOut = 0;
    QList<MapRun>  runs;         // the newest first
    MapDetail      detail;       // <network>map::Figures; empty: the network does not run

    auto fields() const { return std::tie(id, nodes, nodesLeftOut, runs, detail); }
    static constexpr auto mapFieldPointers()
    {
        return std::make_tuple(&NetworkMap::id, &NetworkMap::nodes, &NetworkMap::nodesLeftOut, &NetworkMap::runs, &NetworkMap::detail);
    }
    friend bool operator==(const NetworkMap &a, const NetworkMap &b) { return sameFields<NetworkMap, 1>(a, b); }   // 1: taken
    friend bool operator!=(const NetworkMap &a, const NetworkMap &b) { return !(a == b); }
};

// Cuts a map to the limits: nodes, runs, steps, then every text, byte array and list of the common part and of every
// typed part (mx/map_detail.h). What is cut from nodes and steps is counted in nodesLeftOut and stepsLeftOut, runs over
// kMapMaxRuns go (the oldest). Changes nothing, and copies nothing, when the map is within them. Returns whether it
// cut something.
bool clampToLimits(NetworkMap &map);

// ------------------------------------------------------------------------------------------------ the counters
// A network names its counters with an enum class Counter of its header (None = 0); MapHub keeps the last hour of each
// (at most kMapMaxCounters of a network).
struct MapCounter {
    qint64 value = 0;            // level: the height now; else the sum since the start (the history has the difference)
    bool level = false;
    int    key = 0;              // int(<network>map::Counter); 0 = none
};
template<class E>
MapCounter mapCounter(E key, qint64 value, bool level)
{
    static_assert(std::is_enum_v<E>, "a counter is named by the Counter of its network");
    MapCounter c;
    c.key = int(key);
    c.value = value;
    c.level = level;
    return c;
}
struct MapHistory {
    int    stepMs = 10000;       // between two values; a step the program missed (asleep, busy) has -1
    QMap<int, QList<qint64>> series;   // by MapCounter::key, the oldest first, all of one length; -1 = the network was off
    template<class E>
    QList<qint64> of(E key) const
    {
        static_assert(std::is_enum_v<E>, "a counter is named by the Counter of its network");
        return series.value(int(key));
    }
};

} // namespace mx
