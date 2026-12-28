// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the web search indexes (docs/designs/network-maps/web.md). Shared by the plugin
// (src/net/web/web_map.cpp), the demo core and the view.
//
// MapNode: one index; id = ServerEntry::id, name = its name, address = its address (a link).
// MapRun: one search of the user; it has a step for every index there is, also for those that were not asked.
// MapStep: node = the index; heardOf = the search gave the query to the index (OctoMX pauses between two requests to one
// index); asked = the request left, 0 = not yet or not asked at all; answered = the first answer with rows was read
// (an index that found nothing: its end); results = its results that fit the search, each counted once.
// [maps-2] The run's counts are those of MapSteps (mx/map_run_log.h): asked = indexes the request went to, answered =
// indexes that answered (also with nothing), stepsLeftOut = indexes over kMapMaxSteps.
#pragma once

#include <QtCore/QString>

#include <array>

#include "mx/map_detail.h"
#include "mx/maps/map_reason.h"

namespace mx::webmap {

enum class State : quint8 {
    NotChecked = 0,    // on, no answer yet
    Answers,
    Fails,             // its last request failed: it waits, a probe asks it again
    Off,               // switched off by the user or by its definition
};

// the kind of a failure of a step (web_map.cpp maps mx::web::FailKind to it)
enum class Fail : quint8 { None = 0, Unreachable, Protected, Refused, SlowDown, Broken };

// The last day: 48 fields of 30 minutes. Fields begin at the full half hours since 1970, so all indexes have the same.
// [maps-3] The day of a map ends with the field of the newest answer or failure of any index (or of the start, when
// there is none): a map in which nothing happened is the one before, however late. The view moves it on to its now.
inline constexpr int kFields = 48;
inline constexpr qint64 kFieldMs = 30 * 60 * 1000;
inline qint64 fieldOf(qint64 ms) { return ms / kFieldMs; }
using Day = std::array<quint8, kFields>;      // a number (at most 255) per field, the oldest first

struct Node {                                  // MapNode::detail
    State     state = State::NotChecked;
    qint64    lastGoodAnswer = 0;
    int       lastAnswerMs = -1;               // how long the whole last answer took; -1 while it fails
    int       lastCount = -1;                  // rows of its last answer; -1 = none yet
    Day       answered{}, failed{};
    // Fails only:
    qint64    nextTry = 0;                     // not asked before
    MapReason why;                             // the last failure, bounded as every text of a map (mapText)
    MX_MAP_FIELDS(Node, state, lastGoodAnswer, lastAnswerMs, lastCount, answered, failed, nextTry, why)
};

enum class StepState : quint8 {
    Waiting = 0,       // no end yet
    Found,
    Nothing,           // it answered, nothing fits the search
    Failed,
    NotAsked,          // notAsked says why
    Stopped,           // the search or the index was stopped before the end
    OutOfTime,         // the search ended without it
};
enum class NotAsked : quint8 { None = 0, SwitchedOff, WaitsAfterFailure, WrongKind };   // why an index was not asked

struct Step {                                  // MapStep::detail
    StepState state = StepState::Waiting;
    QString   name;                            // the index may be gone when the run is looked at
    qint64    ended = 0;                       // when it was done, failed or was stopped
    NotAsked  notAsked = NotAsked::None;
    qint64    nextTry = 0;                     // WaitsAfterFailure
    MapReason why;                             // Failed; bounded as every text of a map (mapText)
    Fail      fail = Fail::None;               // Failed
    // [maps-618] the three numbers add up one way: results (MapStep::results) = onlyHere + those also from other
    // indexes (results - onlyHere). A result is compared by its torrent's hash, or without one by its link
    // (HitMerger::keyFor()). noHash counts the results without a hash among all of them, in either part: a subset of
    // results, not of onlyHere
    int       onlyHere = 0;                    // results no other index had
    int       noHash = 0;                      // results without a torrent hash (compared by their link)
    bool      more = false;                    // the index had more than the search took
    MX_MAP_FIELDS(Step, state, name, ended, notAsked, nextTry, why, fail, onlyHere, noHash, more)
};

struct Figures {                               // NetworkMap::detail
    qint64 dayFrom = 0;                        // where the first of the kFields fields begins (the day ends as above)
    qint64 countsSince = 0;                    // nothing was counted before (OctoMX started)
    MX_MAP_FIELDS(Figures, dayFrom, countsSince)
};

} // namespace mx::webmap
