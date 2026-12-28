// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the Rats network (docs/designs/network-maps/rats.md): who is linked, and who answered the last
// searches, how fast and with what. Read from memory; nothing is sent and nothing is written.
#include "rats_search_plugin.h"

#include "ovl_util.h"

#include "mx/maps/rats_map.h"
#include "mx/profile_clock.h"

namespace mx::ovl {

namespace {
constexpr int kAnswerTimes = 5;   // the searches a peer's time is the average of
constexpr int kMaxCounted = 20000;   // [maps-3] torrents counted of one peer for one search

void judge(MapStep &s, bool ended)
{
    ratsmap::Step &d = s.detail.edit<ratsmap::Step>();
    d.answer = s.results > 0 || d.overLimit > 0 ? ratsmap::Answer::GaveResults
             : d.repeated > 0                   ? ratsmap::Answer::NothingNew
             : ended                            ? ratsmap::Answer::GaveNothing
                                                : ratsmap::Answer::Waiting;
}

ratsmap::Link linkOf(const QString &transport)
{
    return transport == QLatin1String("tcp")   ? ratsmap::Link::Tcp
         : transport == QLatin1String("udp")   ? ratsmap::Link::Udp
         : transport == QLatin1String("relay") ? ratsmap::Link::Relay
                                               : ratsmap::Link::Unknown;
}

// "2.0.31" is what the real program sends; another one says its name too ("OctoMX 6.13")
QString programOf(const QString &version, const QString &agent)
{
    if (version.isEmpty()) return mapText(agent);
    return mapText(version.at(0).isDigit() ? QStringLiteral("Rats Search ") + version : version);
}
} // namespace

// ------------------------------------------------------------------------------ the hooks of a search

RatsSearchPlugin::MapRecord RatsSearchPlugin::mapRecord(quint32 qid)
{
    MapRecord r;
    const auto it = m_mapSearching.find(qid);
    if (it == m_mapSearching.end()) return r;
    r.run = m_mapRuns.run(it->run);
    r.steps = m_mapRuns.steps(it->run);
    if (!r.run || !r.steps || r.run->ended != 0) return MapRecord();   // the user cleared the history while it runs
    r.search = &it.value();
    return r;
}

void RatsSearchPlugin::mapStarted(const ActiveSearch &s)
{
    mapEnded(s.q.id);   // the same search again
    MapSearch m;
    m.run = QStringLiteral("%1-%2").arg(QString::number(s.q.id), QString::number(++m_mapSerial));
    m.clock = s.started;
    m.started = ProfileClock::wallMs() - m.clock.elapsed();   // [maps-3] the one reading of the wall clock in a run
    m_mapRuns.start(m.run, s.text, m.started);
    m_mapSearching.insert(s.q.id, m);
}

void RatsSearchPlugin::mapAsked(const QString &peerId, const ActiveSearch &s)
{
    const MapRecord m = mapRecord(s.q.id);
    if (!m.search) return;
    const qint64 now = m.search->now();
    if (MapStep *step = m.steps->step(peerId)) {
        // asked again: over a new link its time starts again; after a changed route it goes on (the first request may
        // have arrived)
        // [maps-618] on the run's clock both: when the link came is now less its age (connectedMs is of the wall clock)
        const auto p = m_peers.constFind(peerId);
        if (step->answered == 0 && p != m_peers.constEnd() && p->linked.isValid() && now - p->linked.elapsed() > step->asked) step->asked = now;
        return;
    }
    MapStep *step = m.steps->ask(peerId, now);
    if (!step || !step->detail.isEmpty()) return;      // left out (counted all the same), or asked before
    step->detail = ratsmap::Step{ratsmap::Answer::Waiting, 0, 0};
    step->place = QByteArray::fromHex(peerId.left(16).toLatin1());
}

// a result that matched this search, before the search takes it or finds that it has it already
void RatsSearchPlugin::mapAnswer(const QString &peerId, const ActiveSearch &s, const QByteArray &btih)
{
    const MapRecord m = mapRecord(s.q.id);
    if (!m.search) return;
    const qint64 now = m.search->now();
    MapStep *found = m.steps->step(peerId);
    if (!found) {
        if (m.steps->knows(peerId)) m.steps->answer(peerId, now);   // left out: counted, not shown
        return;
    }
    MapStep &step = *found;
    if (step.answered == 0) {
        m.steps->answer(peerId, qMax(step.asked, now));
        const auto p = m_peers.find(peerId);
        if (p != m_peers.end()) {
            p->answerTimes << int(qMin<qint64>(step.answered - step.asked, 3600000));
            if (p->answerTimes.size() > kAnswerTimes) p->answerTimes.removeFirst();
        }
    }
    // every peer is asked twice (names and files) and may bring a torrent for both: counted once, also one the search
    // leaves out ([maps-3]). What is counted of a peer is bounded: past kMaxCounted torrents left out are not counted
    QSet<QByteArray> &counted = m.search->counted[peerId];
    if (counted.contains(btih)) return;
    const bool known = s.seen.contains(btih);
    if (!known && s.emitted + s.pending.size() >= s.q.maxResults) {
        if (counted.size() >= kMaxCounted) return;
        counted.insert(btih);
        ++step.detail.edit<ratsmap::Step>().overLimit;
    } else {
        counted.insert(btih);   // at most what the search took
        if (known) {
            ++step.detail.edit<ratsmap::Step>().repeated;
        } else {
            ++step.results;
            ++m.run->results;
        }
    }
    judge(step, false);
}

void RatsSearchPlugin::mapEnded(quint32 qid)
{
    const MapRecord m = mapRecord(qid);
    if (m.search) {
        m_mapRuns.end(m.search->run, m.search->now());   // [maps-3] the clock of the run
        for (MapStep &s : m.steps->steps()) judge(s, true);
    }
    m_mapSearching.remove(qid);
}

void RatsSearchPlugin::forgetMapRuns()
{
    m_mapRuns.forget();
    m_mapSearching.clear();
}

// ------------------------------------------------------------------------------------------- the map

NetworkMap RatsSearchPlugin::networkMap() const
{
    NetworkMap map;
    if (!m_running || !m_node) return map;
    map.runs = m_mapRuns.runs();
    QHash<QString, const MapStep *> last;
    if (!map.runs.isEmpty())
        for (const MapStep &s : std::as_const(map.runs.first().steps)) last.insert(s.node, &s);

    const QList<RatsPeer> peers = m_node->peers();
    for (const RatsPeer &p : peers) {
        if (map.nodes.size() >= kMapMaxNodes) {
            ++map.nodesLeftOut;
            continue;
        }
        MapNode n;
        n.id = p.id;
        n.address = p.address;
        n.place = QByteArray::fromHex(p.id.left(16).toLatin1());
        ratsmap::Node d;
        d.link = linkOf(p.transport);
        d.inbound = p.inbound;
        const auto it = m_peers.constFind(p.id);
        n.name = programOf(it != m_peers.constEnd() ? it->version : QString(), p.agent);
        if (it != m_peers.constEnd()) {
            d.linkedSince = it->connectedMs;
            d.torrents = qMax<qint64>(-1, it->torrents);
            d.files = qMax<qint64>(-1, it->files);
            if (!it->answerTimes.isEmpty()) {
                qint64 sum = 0;
                for (const int ms : it->answerTimes) sum += ms;
                d.firstResultMs = int(sum / it->answerTimes.size());
            }
        }
        if (const MapStep *s = last.value(p.id)) {
            if (const ratsmap::Step *t = s->detail.get<ratsmap::Step>()) {
                d.newest = t->answer;
                d.repeated = t->repeated;
                d.overLimit = t->overLimit;
            }
            d.fresh = s->results;
        }
        n.detail = d;
        map.nodes << n;
    }
    ratsmap::Figures f;
    if (m_dht && m_node->dhtPort() > 0) f.dhtNodes = m_node->dhtNodes();
    f.maxLinks = qMax(0, m_cfg.maxPeers);
    f.reach = reachOf(peers, m_lastStatus.firewalled);
    map.detail = f;
    return map;
}

ratsmap::Reach RatsSearchPlugin::reachOf(const QList<RatsPeer> &peers, bool firewalled)
{
    for (const RatsPeer &p : peers)
        if (p.inbound && p.transport != QLatin1String("relay")) return ratsmap::Reach::Reachable;
    return firewalled ? ratsmap::Reach::NotReachable : ratsmap::Reach::NotKnown;
}

} // namespace mx::ovl
