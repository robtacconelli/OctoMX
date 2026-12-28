// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of the Kad tab (mx/maps/kad_map.h, docs/designs/network-maps/kad.md): the routing table and the
// lookups, read from memory. Nothing here sends a packet.
#include "kad_node.h"
#include "kad_plugin.h"
#include "kad_trace.h"

#include "mx/maps/kad_map.h"

#include <QtCore/QSet>
#include <QtCore/QtEndian>
#include <algorithm>

namespace mx::ed2k::kad {

namespace km = mx::kadmap;

static km::RunKind kindOf(LookupType t)
{
    switch (t) {
    case LookupType::Node: return km::RunKind::LookAround;
    case LookupType::NodeComplete: return km::RunKind::LookAroundSelf;
    case LookupType::File: return km::RunKind::FindSources;
    case LookupType::Keyword: return km::RunKind::Search;
    case LookupType::StoreFile: return km::RunKind::PublishFile;
    case LookupType::StoreKeyword: return km::RunKind::PublishWord;
    case LookupType::FindBuddy: return km::RunKind::FindBuddy;
    case LookupType::FindSource: return km::RunKind::FindSource;
    case LookupType::NodeFwCheckUdp: return km::RunKind::FirewallTest;
    }
    return km::RunKind::None;
}

// Contact::type: 0 = over 2 hours ... 4 = no answer
static km::Age ageOf(int type) { return km::Age(1 + qBound(0, type, int(km::Age::NoAnswer) - 1)); }

static QString addressOf(quint32 ip, quint16 port)   // as servers() writes it: one row
{
    return QStringLiteral("%1:%2").arg(kadIpToString(ip), QString::number(port));
}

static QByteArray placeOf(const KadId &distance)
{
    QByteArray b(8, Qt::Uninitialized);
    qToBigEndian(distance.chunk(0), b.data());
    qToBigEndian(distance.chunk(1), b.data() + 4);
    return b;
}

// ---------------------------------------------------------------- the path of a lookup
// [maps-2] on the shared record of a run (mx/map_run_log.h): a node counts once, also when it is left out
mx::MapStep *LookupTrace::step(const KadId &id)
{
    const auto it = m_node.constFind(id);
    return it == m_node.cend() ? nullptr : m_steps.step(it.value());
}

QString LookupTrace::nodeOf(const KadPeer &p)
{
    const QString node = addressOf(p.ip, p.udpPort);
    // [maps-3] review: as many IDs as the steps tell nodes apart (a lookup's candidates have no bound of their own:
    // each answer of a node asked may name new ones); one after them is no step either (MapSteps::kMaxNodes)
    if (m_node.size() < mx::MapSteps::kMaxNodes || m_node.contains(p.id)) m_node.insert(p.id, node);
    return node;
}

void LookupTrace::describe(mx::MapStep *s, const KadPeer &p) const
{
    if (!s || !s->detail.isEmpty()) return;
    s->place = placeOf(p.id ^ m_target);
    km::Step d;
    d.version = p.version;
    s->detail = d;
}

void LookupTrace::heard(const KadPeer &p, const KadId &from)
{
    describe(m_steps.heard(nodeOf(p), m_now(), m_node.value(from)), p);
}

void LookupTrace::asked(const KadPeer &p)
{
    describe(m_steps.ask(nodeOf(p), m_now()), p);
}

void LookupTrace::answered(const KadId &id)
{
    const auto it = m_node.constFind(id);
    if (it != m_node.cend()) m_steps.answer(it.value(), m_now());
}

void LookupTrace::reached(const KadId &id)
{
    if (mx::MapStep *s = step(id)) {
        km::Step &d = s->detail.edit<km::Step>();
        if (!d.reached) d.reached = m_now();
    }
}

void LookupTrace::addResults(const KadId &id, int n)
{
    if (n <= 0) return;
    m_results += n;
    if (mx::MapStep *s = step(id)) s->results += n;
}

QList<mx::MapStep> LookupTrace::steps(bool over) const
{
    // [maps-3] nothing by the clock: a node asked while the lookup runs stays Asked, the view says Silent after kSilentMs
    QList<mx::MapStep> out = m_steps.steps();
    for (mx::MapStep &s : out)
        s.detail.edit<km::Step>().state = s.results > 0 ? km::StepState::GaveResults : s.answered ? km::StepState::Answered
                                        : !s.asked ? km::StepState::HeardOf : over ? km::StepState::Silent : km::StepState::Asked;
    return out;
}

// ---------------------------------------------------------------- the lookups of the node
// [maps-3] by the start, then by the number of the lookup (a search that waits has none)
static bool newest(const mx::MapRun &a, const mx::MapRun &b)
{
    return a.started != b.started ? a.started > b.started : a.id.toUInt() > b.id.toUInt();
}

void KadNode::traceStart(Lookup *l)
{
    // the lookup's own clock: whole seconds of the wall clock at its start, then the monotonic one
    const qint64 base = m_host->kadNowSecs() * 1000 - m_host->kadNowMs();
    l->startedMs = base + m_host->kadNowMs();
    if (l->type() != LookupType::Keyword && !m_mapWatched) return;   // the user's searches always
    l->trace = std::make_unique<LookupTrace>(l->target(), [h = m_host, base] { return base + h->kadNowMs(); });
}

void KadNode::traceQuery(Lookup *l)
{
    const auto q = m_queries.constFind(l->queryId);
    if (q == m_queries.cend() || !q->mapForgotten) return;
    l->trace.reset();
    m_mapForgotten.insert(l->id());
}

mx::MapRun KadNode::mapRun(const Lookup &l, qint64 ended) const
{
    mx::MapRun r;
    r.id = QString::number(l.id());
    r.detail = km::Run{kindOf(l.type())};
    r.subject = mx::mapText(l.name);
    r.target = l.target().toHash();
    r.started = l.startedMs;
    r.ended = ended;
    // [maps-3] the counts are of nodes on every kind (mx/network_map.h): a node once in asked, once in answered. A
    // request held back or not sent asked nobody. Without a path every node it asked is left out of the steps (those it
    // only heard of are not counted)
    r.asked = l.nodesAsked();
    r.answered = l.nodesAnswered();
    r.stepsLeftOut = r.asked;
    r.results = -1;
    switch (l.type()) {
    case LookupType::Node:
    case LookupType::NodeFwCheckUdp:
    case LookupType::NodeComplete: break;
    case LookupType::FindBuddy:   // its answers() are the nodes asked; offers are only counted by a trace
        if (l.trace) r.results = l.trace->results();
        break;
    default: r.results = l.answers();
    }
    if (l.trace) {   // [maps-2] with a path the counts are those of its steps
        r.steps = l.trace->steps(ended > 0);
        r.asked = l.trace->asked();
        r.answered = l.trace->answered();
        r.stepsLeftOut = l.trace->leftOut();
    }
    return r;
}

void KadNode::traceEnd(const Lookup &l)
{
    m_mapForgotten.remove(l.id());
    if (!l.trace) return;
    const bool user = l.type() == LookupType::Keyword;
    QList<mx::MapRun> &runs = user ? m_mapUserRuns : m_mapOwnRuns;
    // [maps-3] on the clock of its steps (not whole seconds of the wall clock): no step comes after the end
    runs.prepend(mapRun(l, qMax(l.startedMs + 1, l.trace->now())));
    std::sort(runs.begin(), runs.end(), newest);   // several end in one tick, in no order: the oldest goes
    while (runs.size() > (user ? mx::kMapUserRuns : mx::kMapOwnRuns)) runs.removeLast();
}

void KadNode::traceStop()
{
    for (const Lookup *l : std::as_const(m_lookups)) traceEnd(*l);
    m_mapOwnRuns.clear();
}

void KadNode::traceBuddyOffer(quint32 ip, quint16 port)
{
    for (Lookup *l : std::as_const(m_lookups))
        if (l->type() == LookupType::FindBuddy && l->trace)
            if (const KadPeer *p = l->triedPeerByIp(ip, port)) l->trace->addResults(p->id, 1);
}

void KadNode::setMapWatched(bool on)
{
    m_mapWatched = on;
    if (on) return;
    m_mapOwnRuns.clear();
    for (Lookup *l : std::as_const(m_lookups)) if (l->type() != LookupType::Keyword) l->trace.reset();
}

// [maps-3] the user's searches that run or wait go on, but are not shown any more: the user asked that their words be
// forgotten. A search the user starts afterwards is a new query and is shown at once (waiting while a lookup of the
// same word runs)
void KadNode::forgetMapRuns()
{
    m_mapUserRuns.clear();
    m_mapForgotten.clear();
    for (Query &q : m_queries) q.mapForgotten = true;
    for (Lookup *l : std::as_const(m_lookups)) {
        if (l->type() != LookupType::Keyword) continue;
        l->trace.reset();
        m_mapForgotten.insert(l->id());
    }
}

// ---------------------------------------------------------------- the map
mx::NetworkMap KadNode::networkMap() const
{
    mx::NetworkMap map;
    if (!m_running || !m_routing) return map;
    // the contacts, the closest first
    QList<const Contact *> all = m_routing->all();
    std::sort(all.begin(), all.end(), [](const Contact *a, const Contact *b) { return a->distance < b->distance; });
    map.nodes.reserve(qMin<qsizetype>(all.size(), mx::kMapMaxNodes));
    QSet<QString> ids;
    for (const Contact *c : std::as_const(all)) {
        if (map.nodes.size() >= mx::kMapMaxNodes) { ++map.nodesLeftOut; continue; }
        mx::MapNode n;
        n.id = n.address = addressOf(c->ip, c->udpPort);
        if (ids.contains(n.id)) { ++map.nodesLeftOut; continue; }   // two IDs at one address: the closer one (only with kad/allowSameIp)
        ids.insert(n.id);
        n.place = placeOf(c->distance);
        km::Node d;
        d.age = ageOf(c->type);
        d.idHex = c->id.toHex();
        d.version = c->version;
        d.verified = c->ipVerified;
        d.inTableSince = c->created * 1000;
        d.lastHello = c->heard * 1000;
        n.detail = d;
        map.nodes.append(n);
    }
    // the zones: counted from the whole table. [maps-3] A leaf deeper than km::kZoneLevels is counted in the zone of its
    // first 32 bits (those leaves follow each other: the zones still cover every distance once)
    km::Figures f;
    bool deep = false;   // the last zone holds leaves deeper than kZoneLevels
    for (const RoutingTable::ZoneInfo &i : m_routing->zones()) {
        const qint64 next = i.nextLookup * 1000;
        if (i.level > km::kZoneLevels && deep && f.zones.last().prefix == i.prefix) {
            km::Zone &z = f.zones.last();
            if (next && (!z.nextLookup || next < z.nextLookup)) z.nextLookup = next;
            for (const Contact *c : i.contacts) ++z.contacts[int(ageOf(c->type))];
            continue;
        }
        km::Zone z;
        z.level = qMin(i.level, km::kZoneLevels);
        z.prefix = i.prefix;
        z.nextLookup = next;
        for (const Contact *c : i.contacts) ++z.contacts[int(ageOf(c->type))];
        f.zones.append(z);
        deep = i.level > km::kZoneLevels;
    }
    // the lookups: those that run, the newest first, then those that ended. [maps-3] Only the runs that are kept are
    // built: a run copies its steps (up to kMapMaxSteps), and up to 64 lookups run
    QList<const Lookup *> user, own;
    for (const Lookup *l : std::as_const(m_lookups))
        if (!m_mapForgotten.contains(l->id())) (l->type() == LookupType::Keyword ? user : own).append(l);
    // [maps-3] the user's searches whose lookup waits (its word is looked up already, or 64 lookups run): a run without
    // steps from the moment the user started it, the newest first
    QList<mx::MapRun> waiting;
    for (const auto &p : std::as_const(m_pendingKeywordLookups)) {
        const auto q = m_queries.constFind(p.first);
        if (q == m_queries.cend() || q->mapForgotten) continue;
        mx::MapRun r;
        r.id = QStringLiteral("q%1:%2").arg(QString::number(p.first), QString::fromLatin1(p.second.target.toHash().toHex()));
        r.detail = km::Run{km::RunKind::Search, true};
        r.subject = mx::mapText(p.second.keyword);
        r.target = p.second.target.toHash();
        r.started = q->startedMs;
        waiting << r;
    }
    std::stable_sort(waiting.begin(), waiting.end(), newest);
    const auto take = [&](QList<const Lookup *> &running, const QList<mx::MapRun> &ended, int max) {
        std::sort(running.begin(), running.end(), [](const Lookup *a, const Lookup *b) { return a->id() > b->id(); });
        for (const Lookup *l : std::as_const(running)) {
            if (--max < 0) return;
            map.runs.append(mapRun(*l, 0));
        }
        map.runs += ended.mid(0, qMax(0, max));
    };
    map.runs += waiting.mid(0, mx::kMapUserRuns);
    take(user, m_mapUserRuns, mx::kMapUserRuns - int(qMin<qsizetype>(waiting.size(), mx::kMapUserRuns)));
    take(own, m_mapOwnRuns, mx::kMapOwnRuns);
    std::sort(map.runs.begin(), map.runs.end(), newest);

    const quint32 tolerance = m_cfg.searchTolerance;
    f.users = connected() ? estimatedUsers() : 0u;
    f.stored = m_index.keywordEntries() + m_index.sourceEntries();
    f.lookups = int(m_lookups.size());
    f.reachBits = tolerance <= 1 ? 32 : int(qCountLeadingZeroBits(tolerance - 1));
    map.detail = f;
    return map;
}

void KadPlugin::setMapWatched(bool on)
{
    m_mapWatched = on;   // the node is made at the first start
    if (m_node) m_node->setMapWatched(on);
}

mx::NetworkMap KadPlugin::networkMap() const { return m_started && m_node ? m_node->networkMap() : mx::NetworkMap(); }

void KadPlugin::forgetMapRuns()
{
    if (m_node) m_node->forgetMapRuns();
}

} // namespace mx::ed2k::kad
