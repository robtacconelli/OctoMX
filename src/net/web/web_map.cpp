// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the web search indexes (docs/designs/network-maps/web.md): what the plugin notes of a search, and
// the snapshot the Networks page draws. Reading it sends nothing and asks no index.
// [maps-2] Typed (mx/maps/web_map.h): a webmap::Node per index, a webmap::Step per index of a search, the user's last
// searches in a MapRunLog.
#include "web_map.h"

#include <QtCore/QDateTime>
#include <QtCore/QSet>

#include <algorithm>

#include "hit_builder.h"
#include "mx/profile_clock.h"
#include "web_search_plugin.h"

namespace mx::web {

namespace wm = mx::webmap;

namespace {
qint64 msOf(const QDateTime &t) { return t.isValid() ? t.toMSecsSinceEpoch() : 0; }
qint64 nowMs() { return ProfileClock::wallMs(); }   // [maps-3] the wall clock (tests: one that is a minute later)

wm::Fail failOf(FailKind k)
{
    switch (k) {
    case FailKind::Unreachable: return wm::Fail::Unreachable;
    case FailKind::Protected: return wm::Fail::Protected;
    case FailKind::Refused: return wm::Fail::Refused;
    case FailKind::SlowDown: return wm::Fail::SlowDown;
    case FailKind::Broken: return wm::Fail::Broken;
    case FailKind::None: break;
    }
    return wm::Fail::None;
}

// a reason as a map holds it: the words of an index or of Qt bounded and plain, as every text of a map (mapText); a
// text of the program that is plain already keeps its pieces, so it is shown in the user's language
MapReason reasonOf(const TypedText &why)
{
    const QString english = why.english(), plain = mapText(english);
    return MapReason{plain == english ? why : TypedText::outside(plain)};
}

const wm::Step *stepOf(const MapStep &s) { return s.detail.get<wm::Step>(); }
bool waits(const MapStep &s) { return stepOf(s) && stepOf(s)->state == wm::StepState::Waiting; }
} // namespace

// ---------------------------------------------------------------- the last day
wm::Day DayFields::window(const wm::Day &from, qint64 now) const
{
    const qint64 gone = m_last < 0 ? wm::kFields : wm::fieldOf(now) - m_last;
    if (gone >= wm::kFields) return wm::Day{};
    if (gone <= 0) return from;                // the clock was set back: what was counted stays in the newest field
    wm::Day d{};
    std::copy(from.begin() + gone, from.end(), d.begin());
    return d;
}

void DayFields::note(bool ok, qint64 now)
{
    m_ok = window(m_ok, now);
    m_bad = window(m_bad, now);
    m_last = qMax(m_last, wm::fieldOf(now));
    quint8 &c = (ok ? m_ok : m_bad)[wm::kFields - 1];
    if (c < 255) ++c;
}

// ---------------------------------------------------------------- the results of a search
template<class Steps>
static int countInto(const HitMerger &merger, Steps &&steps)
{
    struct Sum { int all = 0, only = 0, noHash = 0; };
    QHash<QString, Sum> sums;
    for (int i = 0; i < merger.size(); ++i) {
        const SearchHit &h = merger.hit(i);
        QSet<QString> had;
        for (const SearchSource &s : h.sources) had.insert(s.extra.value(kProviderKey).toString());
        for (const QString &id : std::as_const(had)) {
            Sum &s = sums[id];
            ++s.all;
            if (had.size() == 1) ++s.only;
            if (h.hashes.btih.isEmpty()) ++s.noHash;
        }
    }
    for (MapStep &s : steps) {
        const Sum sum = sums.value(s.node);
        if (s.results != sum.all) s.results = sum.all;
        const wm::Step *d = stepOf(s);
        if (d && d->onlyHere == sum.only && d->noHash == sum.noHash) continue;   // nothing copied when nothing changed
        wm::Step &e = s.detail.edit<wm::Step>();
        e.onlyHere = sum.only;
        e.noHash = sum.noHash;
    }
    return int(merger.size());
}
int countResults(const HitMerger &merger, QList<MapStep> &steps) { return countInto(merger, steps); }
int countResults(const HitMerger &merger, MapSteps &steps) { return countInto(merger, steps.steps()); }

// ---------------------------------------------------------------- hooks of the plugin
void WebSearchPlugin::noteSearch(const ActiveSearch *s)
{
    if (s->q.background) return;               // a download looking for sources: not the user's, nobody looks at it
    const QString id = QString::number(s->bq.searchId);
    const qint64 now = nowMs();
    m_mapRuns.start(id, s->bq.text, now);
    MapSteps *steps = m_mapRuns.steps(id);
    for (SearchBackend *b : std::as_const(m_backends)) {
        MapStep *st = steps->heard(b->id(), now);
        if (!st) continue;                     // over kMapMaxSteps: counted in stepsLeftOut
        wm::Step d;
        d.name = mapText(b->displayName());
        if (!s->pending.contains(b)) {
            st->heardOf = 0;                   // the query did not go to it
            d.state = wm::StepState::NotAsked;
            // the same order as in search(): searchable(), then accepts()
            d.notAsked = !b->isEnabled() ? wm::NotAsked::SwitchedOff : !searchable(b) ? wm::NotAsked::WaitsAfterFailure : wm::NotAsked::WrongKind;
            if (d.notAsked == wm::NotAsked::WaitsAfterFailure) d.nextTry = msOf(b->health().backoffUntil);
        }
        st->detail = d;
    }
    if (s->pending.isEmpty()) m_mapRuns.end(id, now);
}

void WebSearchPlugin::noteAsked(SearchBackend *b, quint32 searchId)
{
    if (MapSteps *steps = m_mapRuns.steps(QString::number(searchId)); steps && steps->knows(b->id())) steps->ask(b->id(), nowMs());
}

void WebSearchPlugin::noteRows(SearchBackend *b, quint32 searchId)
{
    if (MapSteps *steps = m_mapRuns.steps(QString::number(searchId)); steps && steps->knows(b->id())) steps->answer(b->id(), nowMs());
}

void WebSearchPlugin::noteMore(SearchBackend *b, quint32 searchId)
{
    if (MapSteps *steps = m_mapRuns.steps(QString::number(searchId)))
        if (MapStep *st = steps->step(b->id())) st->detail.edit<wm::Step>().more = true;
}

void WebSearchPlugin::noteFinished(SearchBackend *b, quint32 searchId, bool ok, const QString &error)
{
    MapSteps *steps = m_mapRuns.steps(QString::number(searchId));
    if (!steps || !steps->knows(b->id())) return;
    const qint64 now = nowMs();
    MapStep *st = steps->step(b->id());
    if (!st) {                                 // left out: counted, not shown
        if (ok) steps->answer(b->id(), now);
        return;
    }
    if (!waits(*st)) return;
    if (!ok) {
        const BackendHealth &h = b->health();
        // the failure the index noted after this request left is this one; else it failed before a request was made
        const bool noted = st->asked > 0 && b->isFailing() && msOf(h.lastAttempt) >= st->asked;
        wm::Step &d = st->detail.edit<wm::Step>();
        d.ended = now;
        d.state = wm::StepState::Failed;
        d.why = reasonOf(noted ? h.lastWhy : TypedText::either(error));
        d.fail = noted ? failOf(h.lastKind) : wm::Fail::Broken;
        return;
    }
    steps->answer(b->id(), now);               // an index that found nothing: its end is its answer
    const ActiveSearch *s = m_searches.value(searchId);
    wm::Step &d = st->detail.edit<wm::Step>();
    d.ended = now;
    d.state = s && s->perBackend.value(b->id()) > 0 ? wm::StepState::Found : wm::StepState::Nothing;
}

// an index that is switched off or removed while searches wait for it
void WebSearchPlugin::noteGone(SearchBackend *b)
{
    const qint64 now = nowMs();
    for (auto it = m_searches.cbegin(); it != m_searches.cend(); ++it)
        if (MapSteps *steps = m_mapRuns.steps(QString::number(it.key())))
            if (MapStep *st = steps->step(b->id()); st && waits(*st)) {
                wm::Step &d = st->detail.edit<wm::Step>();
                d.state = wm::StepState::Stopped;
                d.ended = now;
            }
}

void WebSearchPlugin::noteEnd(quint32 searchId, const ActiveSearch *s, bool outOfTime)
{
    const QString id = QString::number(searchId);
    MapSteps *steps = m_mapRuns.steps(id);
    if (!steps) return;
    m_mapRuns.end(id, nowMs());
    MapRun *run = m_mapRuns.run(id);
    for (MapStep &st : steps->steps())
        if (waits(st)) {
            wm::Step &d = st.detail.edit<wm::Step>();
            d.state = outOfTime ? wm::StepState::OutOfTime : wm::StepState::Stopped;
            d.ended = run->ended;
        }
    run->results = countResults(*s->merger, *steps);
}

// ---------------------------------------------------------------- the snapshot
// [maps-3] reads no clock: the day ends with the newest field noted (mx/maps/web_map.h), so a map in which nothing happened
// is the one before
NetworkMap WebSearchPlugin::networkMap() const
{
    NetworkMap m;
    qint64 newest = wm::fieldOf(m_countsSince);
    for (const SearchBackend *b : std::as_const(m_backends)) newest = qMax(newest, b->day().last());
    const qint64 dayEnd = newest * wm::kFieldMs;   // a time in the newest field
    for (const SearchBackend *b : std::as_const(m_backends)) {
        if (m.nodes.size() >= kMapMaxNodes) { ++m.nodesLeftOut; continue; }
        const BackendHealth &h = b->health();
        MapNode n;
        wm::Node d;
        n.id = mapText(b->id());               // [maps-3] plain already (parseProviderDef()): as every text of a map all the same
        n.name = mapText(b->displayName());
        n.address = mapText(b->address());
        d.state = !b->isEnabled() ? wm::State::Off : b->isFailing() ? wm::State::Fails
                : h.state == BackendState::Ok ? wm::State::Answers : wm::State::NotChecked;
        d.lastGoodAnswer = msOf(h.lastOk);
        if (d.state == wm::State::Answers) d.lastAnswerMs = h.lastLatencyMs;
        d.lastCount = h.lastResultCount;
        d.answered = b->day().answered(dayEnd);
        d.failed = b->day().failed(dayEnd);
        if (d.state == wm::State::Fails) {
            d.why = reasonOf(h.lastWhy);
            d.nextTry = msOf(h.backoffUntil);
        }
        n.detail = d;
        m.nodes << n;
    }
    m.runs = m_mapRuns.runs();
    for (MapRun &r : m.runs)
        if (r.ended == 0)                      // still running: what is there so far
            if (const ActiveSearch *s = m_searches.value(r.id.toUInt())) r.results = countResults(*s->merger, r.steps);
    wm::Figures f;
    f.dayFrom = (newest - wm::kFields + 1) * wm::kFieldMs;
    f.countsSince = m_countsSince;
    m.detail = f;
    return m;
}

} // namespace mx::web
