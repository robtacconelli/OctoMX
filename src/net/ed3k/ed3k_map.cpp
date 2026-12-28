// SPDX-License-Identifier: GPL-3.0-or-later
// [maps-1] The map of ed3k (mx/maps/ed3k_map.h). Everything here reads what the node, its table, the publisher and the
// transfers hold in memory: no packet, no lookup, no file.
#include <QtCore/QDateTime>

#include <algorithm>

#include "ed3k_plugin_impl.h"
#include "mx/maps/ed3k_map.h"

namespace mx::ed3k {

// [maps-1] Kad::tableRows() stays here for now (ed3k_kad.cpp is reworked in another branch); the counts of the publisher
// are in ed3k_share.cpp. [maps-3] "check due" is the table's own rule, checkDue(): of an entry whose last check did not
// fail, from the time it names on. The map holds that time, not whether it has come, so that it does not change by the
// clock alone (mx/network_map.h)
QList<Kad::TableRow> Kad::tableRows() const
{
    const QByteArray own = m_routing.isEmpty() ? ownRouting() : m_routing;
    QList<TableRow> l;
    l.reserve(m_table.size());
    for (const Entry &e : m_table)
        l << TableRow{e.c, distance(own, routing(e.c)).left(8), e.fails, e.checked, e.verified + 3600 * Node::second() + e.spread};   // 60 * minute()
    return l;
}

NetworkMap Ed3kPlugin::networkMap() const
{
    namespace em = ed3kmap;
    NetworkMap map;
    if (!m_started) return map;
    Kad *kad = m_node->kad();
    // the node counts on a clock of its own. The difference is kept while it holds, or every time would move by a
    // millisecond now and then and the map would never be the same twice; it jumps after a sleep or when the clock is set
    if (const qint64 offset = QDateTime::currentMSecsSinceEpoch() - Node::now(); qAbs(offset - m_wallOffset) > 2000) m_wallOffset = offset;
    const auto wall = [this](qint64 t) { return t > 0 ? t + m_wallOffset : 0; };

    // the files, by node. [maps-3] The names of the downloads once, not a pass over them per file and upload
    QHash<QByteArray, QString> wanted;
    for (const Wanted &w : m_wanted)
        if (!w.name.isEmpty() && !wanted.contains(w.root)) wanted.insert(w.root, w.name);
    const auto nameOf = [this, &wanted](const QByteArray &root) {
        if (const auto w = wanted.constFind(root); w != wanted.cend()) return mapText(*w);
        const SharedRoot *f = m_share->find(root);
        return f ? mapText(f->file.name) : QString();
    };
    struct Files { QStringList takes, waits; };
    QHash<QByteArray, Files> down;
    for (const std::weak_ptr<FileValues> &w : m_values) {
        const std::shared_ptr<FileValues> f = w.lock();
        if (!f || f->sources.isEmpty()) continue;
        const QString name = nameOf(f->root);
        for (const Ed3kSource *s : std::as_const(f->sources)) {
            if (s->state() == RangeSource::Idle || s->state() == RangeSource::Failed || s->state() == RangeSource::Closed) continue;
            Files &of = down[s->peerId()];
            QStringList &l = s->hasSlot() ? of.takes : of.waits;
            if (l.size() < em::kMaxFiles) l << name;
        }
    }
    const QHash<QByteArray, Uploads::Peer> up = m_uploads->peers();

    // the open connections, one node for each peer; its roles from every connection to it
    QHash<QByteArray, const Node::Session *> open;
    QHash<QByteArray, em::Node> roles;
    const QHash<QuicConn *, Node::Session> &sessions = m_node->sessionMap();
    for (const Node::Session &s : sessions) {
        if (!s.conn || !s.conn->isReady() || !s.helloDone) continue;
        const QByteArray id = s.conn->peerId();
        em::Node &r = roles[id];
        r.relay = r.relay || s.relayForUs;
        r.leaf = r.leaf || s.leafOfOurs;
        r.indexNode = r.indexNode || (s.hello.caps & CapIndex);
        r.router = r.router || ((s.hello.caps & CapRouter) && s.hello.nat == 1);
        const Node::Session *&used = open[id];
        used = used ? m_node->session(m_node->connectionTo(id)) : &s;   // two to one peer: the one that is used
        if (!used) used = &s;
    }
    QHash<QByteArray, Kad::TableRow> table;
    const QList<Kad::TableRow> rows = kad->tableRows();
    for (const Kad::TableRow &r : rows) table.insert(r.c.id, r);

    const auto addTable = [&](em::Node *d, MapNode *n, const Kad::TableRow &r) {
        d->table = r.fails ? em::TableState::CheckFailed : em::TableState::Checked;
        if (!r.fails) d->checkDueAt = wall(r.dueAt);
        d->lastCheck = wall(r.checked);
        n->place = r.place;
    };
    // the first of its roles in this order
    const auto kindOf = [](const em::Node &d) {
        return d.relay ? em::Kind::Relay : d.indexNode ? em::Kind::IndexNode : d.user ? em::Kind::User : d.leaf ? em::Kind::Leaf : d.router ? em::Kind::Router : em::Kind::Other;
    };
    struct Ranked { int rank; qint64 since; MapNode n; };
    QList<Ranked> ranked;
    ranked.reserve(open.size() + rows.size());
    for (auto it = open.cbegin(); it != open.cend(); ++it) {
        const Node::Session &s = **it;
        MapNode n;
        n.id = QString::fromLatin1(it.key().toHex());
        n.name = mapText(s.hello.agent);
        n.address = s.conn->remote().toString();
        em::Node d = roles.value(it.key());
        if (!s.helper.isEmpty()) d.introducedBy = QString::fromLatin1(s.helper.toHex());
        d.open = true;
        d.inbound = !s.conn->weDialled();
        d.openSince = wall(s.since);
        d.rttMs = s.answerMs;
        if (const auto f = down.constFind(it.key()); f != down.cend()) {
            d.user = true;
            d.downloads = f->takes;
            d.waitsFor = f->waits;
        }
        if (const auto u = up.constFind(it.key()); u != up.cend()) {
            d.user = true;
            (u->slot ? d.upload : d.uploadWaits) = nameOf(u->root);
        }
        d.kind = kindOf(d);
        if (const auto t = table.constFind(it.key()); t != table.cend()) addTable(&d, &n, *t);
        n.detail = d;
        // by kind, the oldest first; connections without a role after the contacts that are not connected
        ranked << Ranked{d.kind == em::Kind::Other ? int(em::Kind::Other) + 1 : int(d.kind), d.openSince, n};
    }
    for (const Kad::TableRow &r : rows) {
        if (open.contains(r.c.id)) continue;
        MapNode n;
        n.id = QString::fromLatin1(r.c.id.toHex());
        n.address = r.c.ep.toString();
        em::Node d;
        d.router = true;
        d.kind = em::Kind::Router;
        addTable(&d, &n, r);
        n.detail = d;
        ranked << Ranked{int(em::Kind::Other), 0, n};
    }
    // Of a very long list the end is left out: connections without a role, before them the contacts that are not
    // connected
    std::sort(ranked.begin(), ranked.end(), [](const Ranked &a, const Ranked &b) {
        return a.rank != b.rank ? a.rank < b.rank : a.since != b.since ? a.since < b.since : a.n.id < b.n.id;
    });
    map.nodesLeftOut = qMax(0, int(ranked.size()) - kMapMaxNodes);
    map.nodes.reserve(qMin<qsizetype>(ranked.size(), kMapMaxNodes));
    for (Ranked &r : ranked) {
        if (map.nodes.size() >= kMapMaxNodes) break;
        map.nodes << std::move(r.n);
    }

    em::Figures f;
    const Node::Nat nat = m_node->nat();
    f.reach = nat == Node::NatOpen ? em::Reach::Open : nat == Node::NatUnknown ? em::Reach::Unknown
            : nat == Node::NatSymmetric || m_node->testsWithoutProbe() > 0 ? em::Reach::Closed : em::Reach::NotConfirmed;
    f.reachable = m_node->sourceReachable();
    f.ownId = QString::fromLatin1(m_node->id().toHex());
    const Endpoint own = m_node->ownEndpoint();
    if (own.isValid()) f.ownAddress = own.toString();
    f.canStore = kad->canStore();
    f.filesRead = int(m_share->files().size());
    f.filesWaiting = m_share->waiting();
    const Publisher::Counts places = m_publish->sourceCounts(), words = m_publish->wordCounts();
    f.placesDone = places.done;
    f.placesWaiting = places.waiting;
    f.placesFailed = places.failed;
    f.wordsDone = words.done;
    f.wordsWaiting = words.waiting;
    f.wordsFailed = words.failed;
    f.wordsFull = words.full;
    f.serves = m_node->options().indexNode || m_node->actsAsRouter();
    if (f.serves) {
        f.records = kad->records() ? kad->records()->records() : 0;
        f.relayed = m_node->relayedLeaves();
        f.relaySlots = m_node->relayCapacity();
    }
    map.detail = f;
    return map;
}

// [maps-3] what others asked of this node, as the sum since the start: the history of the hub has it by minute (a count
// of the last minute in the map would change by the clock alone)
QList<MapCounter> Ed3kPlugin::mapCounters() const
{
    if (!m_started) return {};
    return {mapCounter(ed3kmap::Counter::Answers, qint64(qMin<quint64>(m_node->kad()->requestsAnswered(), quint64(INT64_MAX))), false)};
}

} // namespace mx::ed3k
