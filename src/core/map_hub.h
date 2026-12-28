// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] Reads the networks' maps for the Networks page (docs/designs/network-maps/shared-design.md).
//
// * A map is read only while somebody watches it, once a second; changed() only when something changed. A network whose
//   read takes longer than kSlowMs is read every 5 seconds until a read is fast again. Every map is cut to the limits
//   of mx/network_map.h here (clampToLimits), whatever the plugin built.
// * A map nobody watches is not kept: map() is empty for it. forget() (the user cleared the search history) drops the
//   runs of the maps it keeps, with changed() for each; a map nobody watches has none. The tabs hold maps of their own
//   (a paused or hidden one is not read again): NetworkManager::forgetMapRuns says mapRunsForgotten() after the plugins
//   and this forgot, every time, and they drop the runs of theirs.
// * The counters of every running network are noted every 10 seconds for the last hour, so a chart is full when it
//   opens; historyChanged() tells it of a watched map at each new value; at most kMapMaxCounters series of a network (also when it names others at another time), a step the program
//   missed is -1, a counter with no key is not kept.
// Everything runs on the main thread and in memory: nothing is written to the disk, the log gets no content of a map.
#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QObject>
#include <QtCore/QSet>
#include <QtCore/QTimer>

#include <functional>

#include "mx/network_map.h"

namespace mx {

class MapHub : public QObject {
    Q_OBJECT
public:
    // A read is a plugin's copy of its own data from memory: a few ms at most. The hub's own work on a map (the cut to
    // the limits and the comparison, about 2 ms at the limits) keeps to the single digit; this is the trip wire for a
    // plugin that does more, set well above that so that a busy machine never trips a healthy one. Tripped, the map is
    // read every 5th second until one read is fast again: a sick plugin costs one read in five
    static constexpr int kSlowMs = 20;
    static constexpr int kSlowEvery = 5;       // reads of a slow network: every 5th tick
    static constexpr int kHistory = 360;       // values of 10 seconds: one hour

    // where one map comes from (a plugin, or I2P)
    struct Source {
        std::function<bool()> running;
        std::function<void(bool)> setWatched;
        std::function<NetworkMap()> read;
        std::function<QList<MapCounter>()> counters;
    };

    explicit MapHub(QObject *parent = nullptr);
    void addSource(MapId m, const Source &s);
    QList<MapId> maps() const { return m_order; }
    // instead of those named before (NetworkService::watchMaps has one caller, the Networks page). A map watched now is
    // read at once; changed() comes when it differs from the empty map kept while nobody watched
    void watch(const QSet<MapId> &maps);
    QSet<MapId> watched() const { return m_watched; }
    NetworkMap map(MapId m) const;             // as last read; empty while not watched
    MapHistory history(MapId m) const;
    void readNow(MapId m);                     // a plugin whose map comes later (NetworkPlugin::mapReady)
    void forget();                             // the search history was cleared: no kept map has runs any more
    bool ticking() const { return m_tick.isActive(); }   // for tests: the timer runs only while something is watched
    // the clock that times a read (ms, monotonic): a test gives one of its own, so that a read is slow only when it says
    void setStopwatch(std::function<qint64()> ms) { m_stopwatch = std::move(ms); }

    void tick();                               // once a second while something is watched (tests call it)
    void noteCounters(qint64 now);             // every 10 seconds (tests call it)

signals:
    void changed(mx::MapId m);                 // a watched map differs from the last one
    void historyChanged(mx::MapId m);          // the history of a watched map got a value (every 10 s)

private:
    struct State {
        Source source;
        NetworkMap last;
        bool slow = false;
        int skip = 0;
        qint64 from = 0;                       // history
        QMap<int, QList<qint64>> series;
        QHash<int, qint64> sums;               // the last sum of a counter that is no level
        int length = 0;
        bool cutLogged = false;                // the log said that this map needed the cut to the limits
    };
    void read(MapId m, State &s);
    void applyWatch(const QSet<MapId> &maps);
    static void dropOldSeries(State &s, const QList<MapCounter> &now);
    void setLast(MapId m, State &s, NetworkMap fresh);
    QHash<MapId, State> m_sources;
    QList<MapId> m_order;
    QSet<MapId> m_watched;
    QSet<MapId> m_wanted;                      // the newest watch(), also one from a slot while a watch reads
    bool m_watching = false;
    QTimer m_tick, m_counters;
    QElapsedTimer m_running;
    std::function<qint64()> m_stopwatch;
};

} // namespace mx
