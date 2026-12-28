// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-2] The record of searches and lookups for a map (mx/network_map.h, MapRun), the same on every network.
//
// MapSteps is the path of one run: a step per node, at most kMapMaxSteps of them, and the counts of MapRun with their one
// meaning: asked = nodes the request went to, answered = nodes that answered at least once, leftOut = nodes of the run
// that are no step. A node is a node once, whatever it sends: every count counts it once, those left out too. At most
// kMaxNodes nodes are told apart in one run (a flood of answers costs no more memory); after them nothing more is
// counted, and the counts are "at least".
//
// Nodes are told apart by a 64-bit hash of their text, not by the text: 5,000 nodes of a run cost about 100 KB, whatever
// their names (two names with one hash count as one node: about one run in 10^12 of 5,000 nodes).
//
// MapRunLog keeps the last runs of one kind (the user's searches: kMapUserRuns), the newest first, each with its steps.
// forget() drops them all: the user cleared the search history.
//
// The pointers these return stay valid while what they point into lives: a step while its MapSteps does (a step never
// moves: steps() may change one, not add one), a run and its MapSteps until that run is started again, goes over `keep`
// or is forgotten (other runs coming and going do not move it).
#pragma once

#include <QtCore/QHash>
#include <QtCore/QList>
#include <QtCore/QString>

#include <deque>
#include <list>

#include "mx/network_map.h"

namespace mx {

class MapSteps {
public:
    // the steps in their order, to change a step's results or detail (never its node), not to add one; a QList copy
    template<class Steps>
    class Range {
    public:
        explicit Range(Steps &s) : m_s(&s) {}
        auto begin() const { return m_s->begin(); }
        auto end() const { return m_s->end(); }
        qsizetype size() const { return qsizetype(m_s->size()); }
        bool isEmpty() const { return m_s->empty(); }
        operator QList<MapStep>() const { return QList<MapStep>(m_s->begin(), m_s->end()); }
    private:
        Steps *m_s;
    };

    static constexpr int kMaxNodes = 5000;

    // the run learnt of a node (from: the node that named it); the step, or null when the node is left out
    MapStep *heard(const QString &node, qint64 at, const QString &from = QString());
    // the request went to the node (heard of now if not before); `asked` of the step is the first time
    MapStep *ask(const QString &node, qint64 at);
    // an answer came from the node (heard of now if not before); `answered` of the step is the first time
    MapStep *answer(const QString &node, qint64 at);
    bool knows(const QString &node) const { return m_seen.contains(keyOf(node)); }   // heard of: a step, or left out
    MapStep *step(const QString &node);                // null: not heard of, or left out
    const MapStep *step(const QString &node) const;

    int asked() const { return m_asked; }
    int answered() const { return m_answered; }
    int leftOut() const { return int(m_seen.size() - qsizetype(m_steps.size())); }
    Range<std::deque<MapStep>> steps() { return Range<std::deque<MapStep>>(m_steps); }
    Range<const std::deque<MapStep>> steps() const { return Range<const std::deque<MapStep>>(m_steps); }
    // the steps (a copy) and the three counts into the run
    void writeTo(MapRun &run) const;

private:
    struct Seen {
        int at = -1;                                     // in m_steps; -1: left out
        bool asked = false, answered = false;
    };
    static quint64 keyOf(const QString &node);
    Seen *see(const QString &node, qint64 at, const QString &from);
    QHash<quint64, Seen> m_seen;
    std::deque<MapStep> m_steps;                       // a deque: a step stays where it is while others come
    int m_asked = 0, m_answered = 0;
};

class MapRunLog {
public:
    explicit MapRunLog(int keep = kMapUserRuns) : m_keep(keep) {}

    // a new run, the newest; one of the same id is replaced, the oldest over `keep` goes. The subject through mapText()
    MapRun &start(const QString &id, const QString &subject, qint64 at);
    MapRun *run(const QString &id);                    // null: never started, gone or forgotten
    MapSteps *steps(const QString &id);
    void end(const QString &id, qint64 at);            // `ended` once, at least 1 ms after the start
    void forget() { m_runs.clear(); }
    bool isEmpty() const { return m_runs.empty(); }
    // the runs, the newest first, with their steps and counts (MapSteps::writeTo)
    QList<MapRun> runs() const;

private:
    struct Entry {
        MapRun run;
        MapSteps steps;
    };
    Entry *find(const QString &id);
    std::list<Entry> m_runs;                           // a list: a run stays where it is while others come and go
    int m_keep;
};

} // namespace mx
