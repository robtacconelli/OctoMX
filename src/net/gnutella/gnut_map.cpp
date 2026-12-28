// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The network map of Gnutella (docs/designs/network-maps/gnutella.md). Read from memory: no packet, no file.
#include "gnut_map.h"
#include "gnut_plugin_impl.h"


namespace mx::gnut {

using namespace mx::gnutmap;

int MessageCounts::kindOf(quint8 type)
{
    switch (type) {
    case MsgQuery: return int(gnutmap::Message::Query);
    case MsgQueryHit: return int(gnutmap::Message::Hit);
    case MsgPush: return int(gnutmap::Message::Push);
    case MsgPing:
    case MsgPong: return int(gnutmap::Message::Ping);
    case MsgQrp: return int(gnutmap::Message::Table);
    default: return int(gnutmap::Message::Other);   // vendor messages, bye, unknown ones
    }
}

QByteArray mapCells(const QBitArray &present, int nslots)
{
    QByteArray cells(kCells, '\0');
    const qint64 n = qBound(0, nslots, int(present.size()));
    for (int c = 0; c < kCells; ++c) {
        int used = 0;
        for (qint64 s = c * n / kCells, end = (c + 1) * n / kCells; s < end; ++s) used += present.testBit(int(s)) ? 1 : 0;
        cells[c] = char(quint8(qMin(used, 255)));
    }
    return cells;
}

// ------------------------------------------------------------------------------------------------ who answered

void MapSearches::started(quint32 id, const QString &words, qint64 now)
{
    m_log.start(QString::number(id), words.simplified(), now);
    for (auto it = m_ultrapeers.begin(); it != m_ultrapeers.end();)   // of the runs that went (at most kMapUserRuns stay)
        it = m_log.run(it.key()) ? std::next(it) : m_ultrapeers.erase(it);
    m_ultrapeers.remove(QString::number(id));
}

void MapSearches::asked(quint32 id, int ultrapeers)
{
    const QString key = QString::number(id);
    if (m_log.run(key)) m_ultrapeers[key] = qMax(0, ultrapeers);   // forgotten or gone: not again
}

void MapSearches::clear()
{
    m_log.forget();
    m_ultrapeers.clear();
}

QList<mx::MapRun> MapSearches::runs() const
{
    QList<mx::MapRun> l = m_log.runs();
    for (mx::MapRun &r : l) r.asked = m_ultrapeers.value(r.id);
    return l;
}

void MapSearches::ended(quint32 id, qint64 now) { m_log.end(QString::number(id), now); }

void MapSearches::answered(quint32 id, const Answer &a, qint64 now)
{
    mx::MapSteps *steps = m_log.steps(QString::number(id));
    if (!steps) return;                      // the history was cleared, or five newer searches came
    const int hops = qBound(0, a.hops, kFarthest);
    const bool known = steps->knows(a.user);
    steps->heard(a.user, now, a.from);
    mx::MapStep *s = steps->answer(a.user, now);
    if (!s) return;                          // left out: counted all the same
    gnutmap::Step &d = s->detail.edit<gnutmap::Step>();
    if (!known || hops < d.hops) {
        d.hops = hops;
        s->from = a.from;
    }
    d.answer = a.busy ? gnutmap::Answer::Busy : a.firewalled ? gnutmap::Answer::Firewalled : gnutmap::Answer::Direct;
    d.firewalled = a.firewalled;
    d.program = mx::mapText(a.program);
    d.address = a.address;
}

void MapSearches::addResults(quint32 id, const QString &user, int files)
{
    mx::MapRun *r = m_log.run(QString::number(id));
    if (!r || files <= 0) return;
    r->results += files;
    if (mx::MapStep *s = m_log.steps(QString::number(id))->step(user)) s->results += files;
}

// ------------------------------------------------------------------------------------------------- the plugin

QList<mx::MapCounter> GnutellaPlugin::mapCounters() const
{
    QList<mx::MapCounter> l;
    for (int k = 0; k < gnutmap::kMessageKinds; ++k) {
        l << mx::mapCounter(gnutmap::kCounterIn[k], m_messageCounts->in[k], false);
        l << mx::mapCounter(gnutmap::kCounterOut[k], m_messageCounts->out[k], false);
    }
    return l;
}

mx::NetworkMap GnutellaPlugin::networkMap() const
{
    mx::NetworkMap map;
    map.runs = m_mapSearches.runs();
    // found: the users whose shortest way came through it, of the steps of the newest search (L9: the header says so)
    QHash<QString, int> found;
    if (!map.runs.isEmpty())
        for (const mx::MapStep &s : std::as_const(map.runs.first().steps)) ++found[s.from];

    for (const UltrapeerConnection *c : m_conns) {
        if (c->state() == UltrapeerConnection::Closed) continue;
        if (map.nodes.size() >= mx::kMapMaxNodes) {   // (the settings allow a few dozen links)
            ++map.nodesLeftOut;
            continue;
        }
        const bool linked = c->state() == UltrapeerConnection::Connected;
        mx::MapNode n;
        n.id = c->id();                      // as in servers()
        n.name = mx::mapText(c->vendor());
        n.address = c->id();
        gnutmap::Node d;
        d.link = linked ? Link::Linked : c->state() == UltrapeerConnection::Handshaking ? Link::Greeting : Link::Connecting;
        d.tls = c->encrypted();
        d.linkedSince = c->linkedAt();
        d.pingMs = c->pingMs();
        d.bytesIn = c->bytesIn();
        d.bytesOut = c->bytesOut();
        d.messagesIn = c->messagesIn();
        d.messagesOut = c->messagesOut();
        d.deflate = c->compressedIn() || c->compressedOut();
        d.table = !c->qrpSentAt ? Table::NotSent : c->qrpSentGeneration == m_qrpGeneration ? Table::Current : Table::Old;
        d.noQueries = c->hopsFlow() == 0;
        d.pushProxy = c->pushProxyAddr.isValid();
        d.found = found.value(n.id);
        n.detail = d;
        map.nodes << n;
    }

    if (m_mapCells.isEmpty() || m_mapCellsOf != m_qrpGeneration) {
        m_mapCells = mapCells(m_qrp.present(), m_qrp.nslots());
        m_mapCellsOf = m_qrpGeneration;
    }
    gnutmap::Figures f;
    f.tableSlots = m_qrp.nslots();
    f.tableSlotsUsed = m_qrp.filled();
    f.cells = m_mapCells;
    f.files = int(m_shared.size());
    f.known = m_hosts.size();
    f.wanted = maxUltrapeers();
    f.firewalled = firewalled();
    map.detail = f;
    return map;
}

} // namespace mx::gnut
