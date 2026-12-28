// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/map_hub.h"

#include "core/log.h"

#include <QtCore/QDateTime>

namespace mx {

MapHub::MapHub(QObject *parent) : QObject(parent)
{
    m_running.start();
    m_stopwatch = [this] { return m_running.elapsed(); };
    m_tick.setInterval(1000);
    connect(&m_tick, &QTimer::timeout, this, &MapHub::tick);
    m_counters.setInterval(10000);
    connect(&m_counters, &QTimer::timeout, this, [this] { noteCounters(QDateTime::currentMSecsSinceEpoch()); });
}

void MapHub::addSource(MapId m, const Source &s)
{
    if (!m_sources.contains(m)) m_order << m;
    State &st = m_sources[m];
    st.source = s;
    st.last.id = m;
    if (!m_counters.isActive()) m_counters.start();
}

void MapHub::watch(const QSet<MapId> &maps)
{
    m_wanted = maps;
    if (m_watching) return;                    // from a slot of changed() while a watch reads: the loop below does it
    m_watching = true;
    QSet<MapId> done;
    do {
        done = m_wanted;
        applyWatch(done);
    } while (m_wanted != done);
    m_watching = false;
}

void MapHub::applyWatch(const QSet<MapId> &maps)
{
    QSet<MapId> want;
    for (MapId m : maps)
        if (m_sources.contains(m)) want.insert(m);
    if (want == m_watched) return;
    const QSet<MapId> before = m_watched;
    m_watched = want;
    for (MapId m : before) {
        if (want.contains(m)) continue;
        State &s = m_sources[m];
        if (s.source.setWatched) s.source.setWatched(false);
        // nothing of a map is kept while nobody looks; quietly, as nobody shows it now
        s.last = NetworkMap();
        s.last.id = m;
    }
    for (MapId m : std::as_const(want)) {
        if (before.contains(m)) continue;
        State &s = m_sources[m];
        s.skip = 0;
        s.slow = false;                        // every watch starts at once a second
        if (s.source.setWatched) s.source.setWatched(true);
        read(m, s);
    }
    if (m_watched.isEmpty()) m_tick.stop();
    else if (!m_tick.isActive()) m_tick.start();
}

NetworkMap MapHub::map(MapId m) const
{
    const auto it = m_sources.constFind(m);
    return it == m_sources.constEnd() ? NetworkMap() : it->last;
}

void MapHub::readNow(MapId m)
{
    if (m_watched.contains(m)) read(m, m_sources[m]);
}

void MapHub::forget()
{
    for (const MapId m : std::as_const(m_order)) {   // a slot of changed() may watch other maps meanwhile
        State &s = m_sources[m];
        if (s.last.runs.isEmpty()) continue;
        NetworkMap fresh = s.last;
        fresh.runs.clear();
        setLast(m, s, std::move(fresh));
    }
}

void MapHub::tick()
{
    const QSet<MapId> now = m_watched;   // a slot of changed() may change it
    for (MapId m : now) {
        if (!m_watched.contains(m)) continue;  // no longer watched: nothing of it is read or kept
        State &s = m_sources[m];
        if (s.slow && ++s.skip < kSlowEvery) continue;
        s.skip = 0;
        read(m, s);
    }
}

void MapHub::read(MapId m, State &s)
{
    NetworkMap fresh;
    if (s.source.running && s.source.running()) {
        const qint64 start = m_stopwatch();
        fresh = s.source.read();
        const qint64 ms = m_stopwatch() - start;
        if (ms > kSlowMs && !s.slow) {
            s.slow = true;
            qCInfo(lcNet).noquote() << "the map of" << mapName(m) << "takes" << QString::number(ms) << "ms: read every"
                                    << QString::number(kSlowEvery) << "seconds";
        } else if (ms <= kSlowMs && s.slow) {   // fast again: read every second again
            s.slow = false;
            qCInfo(lcNet).noquote() << "the map of" << mapName(m) << "takes" << QString::number(ms) << "ms: read every second";
        }
    }
    if (clampToLimits(fresh) && !s.cutLogged) {   // the limits hold for every plugin; one that needs the cut is told once
        s.cutLogged = true;
        qCInfo(lcNet).noquote() << "the map of" << mapName(m) << "was cut to the limits of a map";
    }
    fresh.taken = QDateTime::currentMSecsSinceEpoch();
    setLast(m, s, std::move(fresh));
}

void MapHub::setLast(MapId m, State &s, NetworkMap fresh)
{
    fresh.id = m;
    const bool differs = fresh != s.last;
    s.last = std::move(fresh);
    if (differs) emit changed(m);
}

void MapHub::noteCounters(qint64 now)
{
    const int step = m_counters.interval();
    QList<MapId> grown;                        // watched maps whose history got a value
    for (auto it = m_sources.begin(); it != m_sources.end(); ++it) {
        State &s = it.value();
        const bool on = s.source.running && s.source.running();
        QList<MapCounter> list = on && s.source.counters ? s.source.counters() : QList<MapCounter>();
        if (list.size() > kMapMaxCounters) list.resize(kMapMaxCounters);
        if (!on) s.sums.clear();
        if (s.length == 0 && list.isEmpty()) continue;   // nothing was ever counted
        if (s.length == 0) s.from = now;
        // one value per step of the clock. Steps the program missed (asleep, busy) are -1, and the first
        // sum after them starts again at 0 instead of a spike. A clock set back: the values stay, the newest is of now
        if (s.length > 0 && now < s.from + qint64(s.length - 1) * step + step / 2) s.from = now - qint64(s.length) * step;
        const qint64 due = (now - s.from + step / 2) / step;
        if (due > s.length) {
            const qint64 missed = qMin<qint64>(due - s.length, kHistory);
            s.length += int(missed);
            if (due > s.length) s.from = now - qint64(s.length) * step;   // more than an hour away: the last hour only
            for (QList<qint64> &v : s.series)
                while (v.size() < s.length) v << -1;
            s.sums.clear();
        }
        for (const MapCounter &c : std::as_const(list)) {
            if (c.key == 0) continue;                    // no Counter of its network: nothing to show it by
            QList<qint64> &v = s.series[c.key];
            while (v.size() < s.length) v << -1;         // a counter that is new now
            if (c.level) {
                v << c.value;
            } else {
                const auto last = s.sums.constFind(c.key);
                v << (last == s.sums.constEnd() ? 0 : qMax<qint64>(0, c.value - last.value()));
                s.sums[c.key] = c.value;
            }
        }
        ++s.length;
        for (QList<qint64> &v : s.series)
            if (v.size() < s.length) v << -1;            // the network is off, or says nothing of this one
        if (s.length > kHistory) {
            const int over = s.length - kHistory;
            for (QList<qint64> &v : s.series) v.remove(0, over);
            s.length = kHistory;
            s.from += qint64(over) * step;
        }
        dropOldSeries(s, list);
        if (m_watched.contains(it.key())) grown << it.key();
    }
    for (const MapId m : std::as_const(grown)) emit historyChanged(m);
}

// at most kMapMaxCounters series of a network, also when it names other counters at another time (OctoMX hidden or
// open): a series with no value left in the hour goes, and over the limit those not named now go, the one silent the
// longest first
void MapHub::dropOldSeries(State &s, const QList<MapCounter> &now)
{
    QSet<int> named;
    for (const MapCounter &c : now) named.insert(c.key);
    const auto silentFor = [](const QList<qint64> &v) {
        qsizetype n = 0;
        while (n < v.size() && v.at(v.size() - 1 - n) < 0) ++n;
        return n;
    };
    for (auto it = s.series.begin(); it != s.series.end();) {
        if (!named.contains(it.key()) && silentFor(it.value()) == it.value().size()) it = s.series.erase(it);
        else ++it;
    }
    while (s.series.size() > kMapMaxCounters) {
        auto oldest = s.series.end();
        for (auto it = s.series.begin(); it != s.series.end(); ++it)
            if (!named.contains(it.key()) && (oldest == s.series.end() || silentFor(it.value()) > silentFor(oldest.value())))
                oldest = it;
        s.sums.remove(oldest.key());                   // `now` names at most kMapMaxCounters: one is not named
        s.series.erase(oldest);
    }
}

MapHistory MapHub::history(MapId m) const
{
    MapHistory h;
    const auto it = m_sources.constFind(m);
    if (it == m_sources.constEnd()) return h;
    h.stepMs = m_counters.interval();
    h.series = it->series;
    return h;
}

} // namespace mx
