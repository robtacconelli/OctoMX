// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of eD2k for the Networks page (docs/designs/network-maps/ed2k.md), read from memory.
#include "ed2k_map.h"

#include "ed2k_core.h"
#include "ed2k_opcodes.h"
#include "ed2k_plugin_impl.h"
#include "ed2k_server.h"

#include "mx/maps/ed2k_map.h"

#include <QtCore/QDateTime>
#include <QtCore/QSet>

#include <climits>

namespace mx::ed2k {

using namespace mx::ed2kmap;

// ---------------------------------------------------------------- who was asked
namespace {
qint64 wallNow() { return QDateTime::currentMSecsSinceEpoch(); }
// a step gets its part when the search first meets the server
mx::MapStep *described(mx::MapStep *s)
{
    if (s && s->detail.isEmpty()) s->detail = Step{};
    return s;
}
} // namespace

mx::MapSteps *SearchRecorder::running(quint32 queryId, mx::MapRun **run)
{
    const QString id = QString::number(queryId);
    mx::MapRun *r = m_log.run(id);
    if (!r || r->ended) return nullptr;
    if (run) *run = r;
    return m_log.steps(id);
}

void SearchRecorder::begin(quint32 queryId, const QString &words, const QStringList &udp, bool background)
{
    if (background) return;
    const qint64 at = wallNow();
    m_log.start(QString::number(queryId), words, at);
    mx::MapSteps *steps = m_log.steps(QString::number(queryId));
    for (const QString &s : udp) described(steps->heard(s, at));
}

void SearchRecorder::asked(quint32 queryId, const QString &server, bool tcp)
{
    mx::MapSteps *steps = running(queryId);
    mx::MapStep *s = steps ? described(steps->ask(server, wallNow())) : nullptr;
    if (!s) return;
    Step &d = s->detail.edit<Step>();
    if (d.state == StepState::NotAsked) d.state = StepState::Asked;
    d.overTcp = d.overTcp || tcp;
}

void SearchRecorder::answered(quint32 queryId, const QString &server, bool tcp, int sent, int fresh)
{
    m_results += fresh;
    mx::MapRun *r = nullptr;
    mx::MapSteps *steps = running(queryId, &r);
    if (!steps) return;
    r->results += fresh;
    // one that was not asked for this search: a late answer to the one before. Its rows are this search's all the same,
    // as emitHits() gives them to the search that runs (handleUdp): the step says what the results say
    mx::MapStep *s = described(steps->answer(server, wallNow()));
    if (!s) return;
    s->results += fresh;
    Step &d = s->detail.edit<Step>();
    d.overTcp = d.overTcp || tcp;
    d.sent += sent;
    d.state = d.sent > 0 ? StepState::Answered : StepState::Nothing;
}

void SearchRecorder::more(quint32 queryId, const QString &server)
{
    mx::MapSteps *steps = running(queryId);
    if (mx::MapStep *s = steps ? steps->step(server) : nullptr) s->detail.edit<Step>().more = true;
}

void SearchRecorder::done(quint32 queryId) { m_log.end(QString::number(queryId), wallNow()); }

// ---------------------------------------------------------------- the map
// Not const: refreshOfferPlan() brings the cache of the offer plan up to date first (nothing to do when nothing changed),
// as offerState() does for the Shared Files page. Ed2kPlugin::networkMap() is const and calls it through the core
void ServerManager::fillMap(mx::NetworkMap *m)
{
    const ServerConnection *c = current();
    const auto told = [](quint32 v) { return v ? qint64(v) : qint64(-1); };   // ServerInfo has 0 for "not said"
    QSet<QString> ids;
    for (const ServerInfo &s : std::as_const(m_servers)) {
        const QString id = s.id();
        const bool here = m_current && m_current->id() == id;
        // [maps-3] review M2/M3: a host name is a plain one (refused where a server enters the list, usableHostName), so
        // the node's id is the row's. Two entries of one id: the first is the node, the other is counted as left out
        if (ids.contains(id) || m->nodes.size() >= mx::kMapMaxNodes - (c && !here ? 1 : 0)) {   // room is kept for the one we are logged in to
            ++m->nodesLeftOut;
            continue;
        }
        ids.insert(id);
        mx::MapNode n;
        n.id = id;
        n.address = s.address();
        n.name = mx::mapText(s.name);
        Node d;
        d.state = s.pingedThisSession ? (s.ping ? ServerState::Answers : ServerState::NoAnswer) : ServerState::NotAsked;
        // a value of an earlier session, or of the list the server came from, is no answer of this session
        if (s.pingedThisSession && s.ping) {
            d.statusAnswerMs = int(qMin<quint32>(s.ping, 3600000));
            d.lastStatusAnswer = qint64(s.lastPingTime) * 1000;
        }
        if (here) d.state = c ? ServerState::LoggedIn : ServerState::Connecting;
        for (const auto &a : m_attempts) if (a && a->id() == id) d.state = ServerState::Connecting;
        d.files = told(s.files);
        d.users = told(s.users);
        d.lowIdUsers = told(s.lowIdUsers);
        d.softFiles = told(s.softFiles);
        d.hardFiles = told(s.hardFiles);
        d.failedLogins = int(qMin<quint32>(s.failCount, INT_MAX));
        d.version = mx::mapText(s.version);
        d.fake = isKnownBadServer(s);
        d.obfuscation = s.obfuscationTcpPort || (s.udpFlags & SRV_UDPFLG_TCPOBFUSCATION);
        d.largeFiles = s.udpFlags & SRV_UDPFLG_LARGEFILES;
        if (here && c) {
            d.loggedInSince = m_loginAtMs;
            d.lowId = c->lowId();
            d.obfuscation = d.obfuscation || (c->tcpFlags() & SRV_TCPFLG_TCPOBFUSCATION);
            d.largeFiles = d.largeFiles || (c->tcpFlags() & SRV_TCPFLG_LARGEFILES);
            d.compression = c->tcpFlags() & SRV_TCPFLG_COMPRESSION;
        }
        n.detail = d;
        m->nodes.append(n);
    }
    m->runs = m_recorder.runs();
    Figures f;
    f.callbacks = m_callbackRequests;
    if (c) {
        refreshOfferPlan();   // nothing to do when nothing changed
        f.loggedIn = true;
        f.offered = offeredCount();
        f.waiting = m_planWaiting;
        f.overLimit = m_planOver;
        f.tooLarge = m_planTooLarge + m_overNetworkLimit;
        f.limit = m_planKey.cap;
        f.perPacket = filesPerOffer(m_planKey.cap);
        f.packetEveryMs = s_offerEveryMs;
        // a point in time that stays the same until the packet is out (pumpOffers: 2 s after the login, then one a minute)
        if (m_planWaiting) f.nextPacket = m_lastOfferMs ? m_lastOfferAtMs + s_offerEveryMs : m_loginAtMs + 2000;
    }
    m->detail = f;
}

mx::NetworkMap Ed2kPlugin::networkMap() const
{
    mx::NetworkMap m;
    if (m_core->servers()) m_core->servers()->fillMap(&m);
    return m;
}

QList<mx::MapCounter> Ed2kPlugin::mapCounters() const
{
    const ServerManager *sm = m_core->servers();
    if (!sm) return {};
    return {mx::mapCounter(Counter::Offered, sm->offeredCount(), true),
            mx::mapCounter(Counter::Callbacks, sm->callbackRequests(), false),
            mx::mapCounter(Counter::Results, sm->recorder().results(), false)};
}

void Ed2kPlugin::forgetMapRuns() { if (m_core->servers()) m_core->servers()->recorder().forget(); }

} // namespace mx::ed2k
