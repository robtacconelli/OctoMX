// SPDX-License-Identifier: GPL-3.0-or-later
// Soulseek: [maps-1] the map of the network (mx/maps/soulseek_map.h, docs/designs/network-maps/soulseek.md): the server,
// our place in the search tree, the connections to users, who answered the user's last searches. Everything is read from
// memory: nothing is sent, nobody is asked. The searches of others are counted, their words are not looked at here.
#include "slsk_plugin_impl.h"
#include "slsk_source.h"
#include "slsk_upload.h"

#include "mx/maps/soulseek_map.h"

#include <QtCore/QDateTime>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QTcpSocket>

namespace mx::slsk {

using namespace mx::slskmap;   // (in the plugin's own functions some of its names hide those: map:: there)
namespace map = mx::slskmap;

namespace {
QString addressText(const QHostAddress &ip, quint16 port)
{
    bool v4 = false;
    const quint32 a = ip.toIPv4Address(&v4);
    if (ip.isNull() || (v4 && a == 0)) return QString();
    return QStringLiteral("%1:%2").arg(v4 ? QHostAddress(a).toString() : ip.toString(), QString::number(port));
}

// [maps-3] M2: the link's note comes with the socket, typed (PeerLink::LinkNote), no longer as a property of the socket
mx::MapNode fileNode(const QTcpSocket *s, const PeerLink::LinkNote &link, const QString &user, Purpose purpose, const QString &file)
{
    mx::MapNode n;
    n.id = link.id;
    n.name = mapText(user);
    n.address = addressText(s->peerAddress(), s->peerPort());
    map::Node d;
    d.kind = Kind::Connection;
    d.purpose = purpose;
    d.inbound = link.inbound;
    d.since = link.since;
    d.throughServer = link.throughServer;
    d.file = mapText(file);
    n.detail = d;
    return n;
}

QString linkId(quint64 number) { return QStringLiteral("link-%1").arg(number); }
}

// ---------------------------------------------------------------- connections
quint64 PeerLink::s_number = 0;

void PeerLink::nowReady()
{
    m_ready = true;
    m_openedAt = QDateTime::currentMSecsSinceEpoch();
}

PeerLink::LinkNote PeerLink::mapNote() const
{
    return {linkId(m_number), !m_out, m_openedAt, throughServer()};
}

bool SlskSource::mapNode(mx::MapNode *n) const
{
    if (!m_file) return false;
    *n = fileNode(m_file, m_fileNote, m_user, Purpose::FileIn, baseName(m_path));
    return true;
}

QList<mx::MapNode> UploadQueue::mapNodes(QSet<QString> *users) const
{
    QList<mx::MapNode> l;
    for (const UpPtr &u : m_ups) {
        users->insert(u->user);
        if (u->sock) l << fileNode(u->sock, u->note, u->user, Purpose::FileOut, baseName(u->path));
    }
    return l;
}

mx::MapNode SoulseekPlugin::mapNode(const PeerLink *l, const QSet<QString> &partners) const
{
    mx::MapNode n;
    n.id = linkId(l->number());
    n.name = mapText(l->user());
    if (l->isReady() || !l->isOut())
        n.address = addressText(QHostAddress(l->peerIp()), l->socket() ? l->socket()->peerPort() : quint16(0));
    map::Node d;
    d.kind = l == m_parent.data() ? Kind::Parent : Kind::Connection;
    d.inbound = !l->isOut();
    d.since = l->openedAt();
    d.throughServer = l->throughServer();
    d.obfuscated = l->isObfuscated();
    // (whom we called for the search tree, the server named with the address)
    d.claimed = !l->trusted && !l->isOut() && !l->user().isEmpty();
    if (l == m_parent.data()) {
        d.purpose = Purpose::Searches;
        d.level = qMax(0, m_level - 1);
        n.detail = d;
        return n;
    }
    // [maps-3] L12: the candidates are looked up by their link; the key is only compared, so no const_cast is needed
    for (auto it = m_candidates.cbegin(); it != m_candidates.cend(); ++it)
        if (it.key() == l && it->level >= 0) d.level = it->level;
    d.purpose = !l->isReady() ? Purpose::Opening
              : l->type() == 'D' ? Purpose::Candidate
              : l->type() == 'F' ? Purpose::FileStarting
              : l->answered ? Purpose::AnsweredYou
              : l->brief ? Purpose::YourAnswer
              : partners.contains(l->user()) ? Purpose::AboutFiles : Purpose::Messages;
    n.detail = d;
    return n;
}

// ---------------------------------------------------------------- the map
mx::NetworkMap SoulseekPlugin::networkMap() const
{
    mx::NetworkMap m;                        // (`taken` and `id` are the hub's: L17)
    const bool in = m_login == LoggedIn;
    const auto entries = servers();
    for (const mx::ServerEntry &e : entries) {
        mx::MapNode n;
        n.id = mapText(e.id);                // [maps-3] the user's setting, only trimmed there: a text from outside here
        n.address = mapText(e.address);
        map::Node d;
        d.kind = Kind::Server;
        d.since = in ? m_mapLoginAt : 0;     // 0: not logged in
        n.detail = d;
        m.nodes << n;
    }
    const auto add = [&m](const mx::MapNode &n) {
        if (m.nodes.size() < mx::kMapMaxNodes) m.nodes << n;
        else ++m.nodesLeftOut;
    };
    Figures f;
    if (m_parent && !m_parent->isClosed()) {
        add(mapNode(m_parent, {}));
        if (m_level >= 2 && !m_root.isEmpty() && m_root != m_parent->user()) {
            mx::MapNode n;
            n.id = QStringLiteral("top-of-branch");
            n.name = mapText(m_root);
            map::Node d;
            d.kind = Kind::BranchTop;
            n.detail = d;
            add(n);
        }
        f.level = m_level;
    }
    QSet<QString> partners;
    const QList<mx::MapNode> ups = m_uploads->mapNodes(&partners);
    for (const SlskSource *s : m_sources) {
        partners.insert(s->user());
        mx::MapNode n;
        if (s->mapNode(&n)) add(n);
    }
    for (const mx::MapNode &n : ups) add(n);
    for (const PeerLink *l : m_links)
        if (l != m_parent && !l->isClosed()) add(mapNode(l, partners));

    // [maps-3] states and times, nothing worked out from the clock: whether the server sends the searches now is the
    // view's (slskmap::fromServer() at its now()), so two reads with nothing in between are the same map
    f.searchSource = !in || !m_wantSearches ? map::SearchSource::NotAsked : m_parent ? map::SearchSource::FromParent : map::SearchSource::Nobody;
    if (in) {
        f.serverSearchAt = m_mapServerSearchAt;
        f.userName = mapText(m_user);
        if (m_countsTrace.sentAt >= m_mapLoginAt && m_countsTrace.times > 0) {
            f.folders = int(m_countsTrace.folders);
            f.files = int(m_countsTrace.files);
        }
        f.reached = m_lastIncoming >= 0 && !m_hidden && m_port != 0;
    }
    m.detail = f;
    m.runs = m_mapRuns.runs();               // nothingFits and notRead are in each run's detail
    return m;
}

QList<mx::MapCounter> SoulseekPlugin::mapCounters() const
{
    return {mx::mapCounter(Counter::Passed, m_mapPassed, false), mx::mapCounter(Counter::Matched, qint64(m_answerStats.matched), false)};
}

// ---------------------------------------------------------------- the user's last searches
void MapFits::answered(const mx::MapSteps &steps, const QString &user, int fits)
{
    if (!steps.knows(user)) return;          // past MapSteps::kMaxNodes: counted no more
    if (fits > 0) {
        m_fits.insert(user);
        m_nothing.remove(user);
    } else if (!m_fits.contains(user)) {
        m_nothing.insert(user);
    }
}

void MapFits::clear()
{
    m_nothing.clear();
    m_fits.clear();
}

// [maps-3] On MapRunLog, one clock (the wall clock for every time of a run), a user counted once however many answers
// it sends from however many addresses; a search the history forgot is no longer written to (it has no run).
void SoulseekPlugin::mapSearchSent(Search *s)
{
    if (s->q.background) return;   // a wish of a running download: the user did not search
    if (s->mapForgotten) return;   // [maps-618] review C: asked before the history was cleared, sent only now
    s->mapRun = QStringLiteral("search-%1").arg(s->number);
    m_mapRuns.start(s->mapRun, (s->q.text + QLatin1Char(' ') + s->q.text2).simplified(), QDateTime::currentMSecsSinceEpoch()).detail = map::Run{};
}

void SoulseekPlugin::mapSearchEnded(Search *s)
{
    if (!s->mapRun.isEmpty()) m_mapRuns.end(s->mapRun, QDateTime::currentMSecsSinceEpoch());
}

void SoulseekPlugin::mapAnswer(Search *s, const QString &user, const SearchResponse &a, int fits)
{
    mx::MapRun *r = s->mapRun.isEmpty() ? nullptr : m_mapRuns.run(s->mapRun);
    if (!r) return;                          // made by the program, or forgotten
    mx::MapSteps *steps = m_mapRuns.steps(s->mapRun);
    const QString name = mapText(user);
    mx::MapStep *t = steps->answer(name, QDateTime::currentMSecsSinceEpoch());
    if (fits > 0) r->results += fits;
    s->mapFits.answered(*steps, name, fits);
    r->detail.edit<map::Run>().nothingFits = s->mapFits.nothingFits();
    if (!t) return;                          // left out: counted all the same
    t->results += qMax(0, fits);             // the same name from another address: the same user
    if (!t->detail.isEmpty()) return;        // what it said first stays
    map::Step d;
    d.queue = a.slotFree ? Queue::FreeSlot : a.queue >= quint32(kLongQueue) ? Queue::Long : Queue::Short;
    d.bytesPerSecond = qint64(a.speed);
    d.waiting = int(qMin(a.queue, 1000000u));
    t->detail = d;
}

void SoulseekPlugin::mapNotRead(Search *s)
{
    if (mx::MapRun *r = s->mapRun.isEmpty() ? nullptr : m_mapRuns.run(s->mapRun)) ++r->detail.edit<map::Run>().notRead;
}

// [maps-3] a search running now is no longer written either (it has no run); its users are dropped with it.
// [maps-618] review C: every search asked so far is marked, also one that still waits for its turn (SearchPace) and is
// sent only afterwards: none of them comes into the map again. The searches go on; their results reach the Search page.
// A search asked after this is a new one and is shown. The later calls for a marked search (an answer, one not read, its
// end) find no run: the runs are gone, a run's id (search-N) is never used again, and a marked search gets no new run.
void SoulseekPlugin::forgetMapRuns()
{
    m_mapRuns.forget();
    for (const auto &s : std::as_const(m_searches)) {
        s->mapForgotten = true;
        s->mapFits.clear();                  // (only memory: nothing reads it for a marked search)
    }
}

// ---------------------------------------------------------------- the searches of others
void SoulseekPlugin::mapSearchOfOther(const QString &user)
{
    if (user == m_user) return;   // our own one comes back to us, too
    ++m_mapPassed;
    if (!m_parent) m_mapServerSearchAt = QDateTime::currentMSecsSinceEpoch();
}

} // namespace mx::slsk
