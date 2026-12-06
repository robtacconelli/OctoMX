// SPDX-License-Identifier: GPL-3.0-or-later
#include "ed3k_kad.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDateTime>
#include <QtCore/QFile>
#include <QtCore/QRandomGenerator>
#include <QtCore/QSaveFile>

#include "ed3k_words.h"

namespace mx::ed3k {

namespace {
constexpr int kBucket = 10, kAlpha = 3, kPerAnswer = 16;
constexpr qint64 kMin = 60 * 1000;
qint64 nowSec() { return QDateTime::currentSecsSinceEpoch(); }
qint64 minute() { return 60 * Node::second(); }             // the waits of 10.2 (shorter in tests)

int commonBits(QByteArrayView a, QByteArrayView b)
{
    for (int i = 0; i < int(qMin(a.size(), b.size())); ++i)
        if (const quint8 x = quint8(a[i] ^ b[i])) return i * 8 + int(qCountLeadingZeroBits(x));
    return 128;
}
} // namespace

// ---------------------------------------------------------------- diversity
bool Diversity::fits(const Endpoint &e) const
{
    if (m_named && isPrivate(e)) return true;
    for (int g = 0; g < 3; ++g)
        if (m_n.value(char('0' + g) + groupKey(e, Group(g)), 0) >= m_max[g]) return false;
    return true;
}

void Diversity::add(const Endpoint &e)
{
    for (int g = 0; g < 3; ++g) ++m_n[char('0' + g) + groupKey(e, Group(g))];
}

// ---------------------------------------------------------------- records of an index node
void RecordStore::count(const QByteArray &host, const QByteArray &site, int d)
{
    int &n = m_perHost[host];
    n += d;
    if (n <= 0) m_perHost.remove(host);
    int &m = m_perSite[site];
    m += d;
    if (m <= 0) m_perSite.remove(site);
    m_records += d;
}

StoreResult RecordStore::putSource(const QByteArray &target, const QByteArray &id, const PeerRec &p, const QString &name,
                                   const Endpoint &from, qint64 t)
{
    Source s;
    s.p = p;
    s.p.id = id;
    s.name = name;
    s.host = groupKey(from, Group::Host);
    s.site = groupKey(from, Group::Site);
    s.expires = t + 5 * 3600;
    const bool exempt = m_named && isPrivate(from);
    const auto at = m_sources.constFind(target);
    const bool known = at != m_sources.constEnd() && at->contains(id);
    if (!known) {
        int host = 0, site = 0;
        if (at != m_sources.constEnd())
            for (const Source &o : *at) { host += o.host == s.host; site += o.site == s.site; }
        if (!exempt && (host >= 8 || site >= 32 || overBound(s.host, s.site))) return Rejected;
        if (at != m_sources.constEnd() && at->size() >= 10000) return Full;
        if (m_records >= maxRecords) return BusyResult;
    } else {
        const Source &old = at->value(id);
        count(old.host, old.site, -1);
    }
    count(s.host, s.site, 1);
    m_sources[target].insert(id, s);
    return Stored;
}

StoreResult RecordStore::putKeyword(const QByteArray &target, int level, const SignedMsg &s, const QByteArray &key,
                                    const Endpoint &from, qint64 t)
{
    Entry e;
    if (!keywordRecordValid(s, target, level, key, t, true, &e.rec)) return Rejected;
    e.s = s;
    e.s.key = 0;
    e.key = key;
    e.host = groupKey(from, Group::Host);
    e.site = groupKey(from, Group::Site);
    e.stored = t;
    const bool exempt = m_named && isPrivate(from);
    auto &files = m_files[target];
    const QByteArray root = e.rec.file->root;
    QList<Entry> held = files.value(root);
    int at = -1;
    for (int i = 0; i < held.size() && at < 0; ++i)
        if (held[i].key == key) at = i;
    if (at >= 0 && held[at].rec.expires >= e.rec.expires) return Older;
    for (int i = 0; i < held.size() && at < 0 && !exempt; ++i)
        if (held[i].site == e.site) at = i;
    if (at < 0 || held[at].key != key) {
        int mine = 0, site = 0;
        for (const QList<Entry> &l : std::as_const(files))
            for (const Entry &o : l) { mine += o.key == key; site += o.site == e.site; }
        if (mine >= 1000 || (!exempt && (site >= 2000 || overBound(e.host, e.site)))) return Rejected;
    }
    if (held.isEmpty() && files.size() >= 100000) return Full;
    if (held.isEmpty() && m_records >= maxRecords) return BusyResult;
    if (at < 0 && held.size() >= 3) {
        at = 0;                                                // the one stored longest ago goes
        for (int i = 1; i < held.size(); ++i)
            if (held[i].stored < held[at].stored) at = i;
    }
    if (at >= 0) {
        count(held[at].host, held[at].site, -1);
        held[at] = e;
    } else {
        held << e;
    }
    count(e.host, e.site, 1);
    files.insert(root, held);
    return Stored;
}

void RecordStore::findSources(const QByteArray &target, quint32 offset, KadAnswerMsg *a, qint64 t) const
{
    const auto at = m_sources.constFind(target);
    if (at == m_sources.constEnd()) return;
    QList<QByteArray> ids = at->keys();
    std::sort(ids.begin(), ids.end());
    quint32 i = 0;
    for (const QByteArray &id : std::as_const(ids)) {
        const Source &s = *at->constFind(id);
        if (s.expires <= t || i++ < offset) continue;
        if (a->sources.size() >= 100) { a->more = true; break; }
        a->sources << s.p;
        a->fileNames << s.name;
    }
}

void RecordStore::findFiles(const QByteArray &target, const QueryMsg &q, KadAnswerMsg *a, qint64 t) const
{
    const auto at = m_files.constFind(target);
    if (at == m_files.constEnd()) return;
    QList<QByteArray> roots = at->keys();
    std::sort(roots.begin(), roots.end());
    quint32 i = 0;
    for (const QByteArray &root : std::as_const(roots)) {
        const QList<Entry> l = at->value(root);
        for (const Entry &e : l) {
            const FileInfo &f = *e.rec.file;
            if (qint64(e.rec.expires) <= t || f.size < q.minSize || (q.maxSize && f.size > q.maxSize) || f.sources < q.minSources
                || f.duration < q.minDuration || f.bitrate < q.minBitrate)
                continue;
            const NameWords w = nameWords(f.name);
            bool ok = (q.ext.isEmpty() && q.exts.isEmpty()) || w.ext == q.ext || (!w.ext.isEmpty() && q.exts.contains(w.ext));
            ok = ok && (q.codec.isEmpty() || normaliseName(f.codec) == q.codec);
            for (const QString &x : q.all) ok = ok && w.words.contains(x);
            for (const QString &x : q.none) ok = ok && !w.words.contains(x);
            if (!ok || i++ < q.offset) continue;
            if (a->files.size() >= 100) { a->more = true; return; }
            SignedMsg s = e.s;
            int k = int(a->keys.indexOf(e.key));
            if (k < 0) { k = int(a->keys.size()); a->keys << e.key; }
            s.key = quint32(k);
            a->files << s;
        }
    }
}

void RecordStore::expire(qint64 t)
{
    for (auto it = m_sources.begin(); it != m_sources.end();) {
        for (auto s = it->begin(); s != it->end();) {
            if (s->expires <= t) { count(s->host, s->site, -1); s = it->erase(s); } else ++s;
        }
        it = it->isEmpty() ? m_sources.erase(it) : std::next(it);
    }
    for (auto it = m_files.begin(); it != m_files.end();) {
        for (auto f = it->begin(); f != it->end();) {
            f->removeIf([&](const Entry &e) {
                if (qint64(e.rec.expires) > t) return false;
                count(e.host, e.site, -1);
                return true;
            });
            f = f->isEmpty() ? it->erase(f) : std::next(f);
        }
        it = it->isEmpty() ? m_files.erase(it) : std::next(it);
    }
}

int RecordStore::files() const
{
    QSet<QByteArray> roots;
    for (const auto &t : m_files)
        for (auto it = t.keyBegin(); it != t.keyEnd(); ++it) roots.insert(*it);
    return int(roots.size());
}

int RecordStore::sources() const
{
    int n = 0;
    for (const auto &t : m_sources) n += int(t.size());
    return n;
}

// ---------------------------------------------------------------- the table
Kad::Kad(Node *n) : QObject(n), m_node(n)
{
    if (n->options().indexNode) m_store = std::make_unique<RecordStore>(!n->options().network.isEmpty());
    connect(&m_timer, &QTimer::timeout, this, &Kad::maintain);
}

Kad::~Kad() = default;

void Kad::start()
{
    m_running = true;
    if (!m_file.isEmpty()) {
        QFile f(m_file);
        if (f.open(QIODevice::ReadOnly)) {
            const QByteArray head = f.read(8);
            QList<Contact> l;
            if (head == "ed3kctc\1") parseContacts(f.read(200 * 22), false, &l, 200);
            for (const Contact &c : std::as_const(l)) addSeed(c, false);
        }
    }
    m_nextSave = Node::now() + 60 * kMin;
    m_quietFrom = m_lastTick = Node::now();
    m_timer.start(2000);
}

void Kad::stop()
{
    if (!m_running) return;
    m_running = false;
    m_timer.stop();
    save();
}

void Kad::save() const
{
    if (m_file.isEmpty() || m_table.isEmpty()) return;         // an empty table tells nothing new
    QList<Contact> l;
    for (const Entry &e : m_table)
        if (l.size() < 200) l << e.c;
    QSaveFile f(m_file);
    if (f.open(QIODevice::WriteOnly)) {
        f.write("ed3kctc\1" + packContacts(l, false));
        f.commit();
    }
}

void Kad::addSeed(const Contact &c, bool keep)
{
    if (c.id.size() != 16 || !acceptable(c.ep, m_node->named()) || c.id == m_node->id()) return;
    if (keep && !m_kept.contains(c)) m_kept << c;
    if (!m_seeds.contains(c) && m_seeds.size() < 1000) m_seeds << c;
    m_nextSeeds = 0;
}

void Kad::removeSeed(const QByteArray &id)
{
    m_kept.removeIf([&](const Contact &c) { return c.id == id; });
    m_seeds.removeIf([&](const Contact &c) { return c.id == id; });
}

bool Kad::readNodeList(const QByteArray &data, const QString &network, QList<Contact> *nodes)
{
    if (!data.startsWith("ed3knod\1") || data.size() > 32 * 1024) return false;
    QByteArray body, key, n4, tag;
    quint64 created = 0;
    SignedMsg s;                                               // field 3 is the same list of signatures
    PbReader r(QByteArrayView(data).sliced(8));
    while (r.next()) {
        if (r.isBytes() && r.field() == 1) body = r.bytes();
        else if (r.isBytes() && r.field() == 2) key = r.bytes();
    }
    if (!r.ok() || !s.parse(QByteArrayView(data).sliced(8))) return false;
    QByteArray sig;
    int ed = 0;
    for (const SignatureMsg &x : std::as_const(s.sigs)) {
        if (x.alg == 0) return false;                          // alg 0 makes it invalid (10.7)
        if (x.alg == 1) { sig = x.sig; ++ed; }
    }
    if (ed != 1 || !verifyStrict(key, "ed3k v1 nodes" + body, sig)) return false;
    PbReader b(body);
    while (b.next()) {
        if (b.field() == 1 && b.isNum()) created = b.num();
        else if (b.field() == 2 && b.isBytes()) n4 = b.bytes();
        else if (b.field() == 3 && b.isBytes() && b.bytes().size() % 34) return false;   // nodes6: n x 34 B
        else if (b.field() == 5 && b.isBytes()) tag = b.bytes();
    }
    const QByteArray net = netIdOf(network);
    return b.ok() && created <= quint64(nowSec() + 3600) && tag == (net.isEmpty() ? QByteArray() : H("ed3k v1 nodes net", net, 16))
           && parseContacts(n4, false, nodes, 200);
}

int Kad::importNodeList(const QByteArray &data)
{
    QList<Contact> l;
    if (!readNodeList(data, m_node->options().network, &l)) return -1;
    std::shuffle(l.begin(), l.end(), *QRandomGenerator::global());
    Diversity d(1, 2, 8, m_node->named());
    int n = 0;
    for (const Contact &c : std::as_const(l)) {
        if (n >= 50 || !acceptable(c.ep, m_node->named()) || c.ep == m_node->adopted() || !d.take(c.ep)) continue;
        addSeed(c, false);
        ++n;
    }
    return n;
}

int Kad::contacts() const { return int(m_table.size()); }

QList<Contact> Kad::indexNodes() const
{
    QList<Contact> l;
    const auto conns = m_node->findChildren<QuicConn *>();
    for (QuicConn *c : conns) {
        const Node::Session *s = m_node->session(c);
        if (s && s->helloDone && (s->hello.caps & CapIndex) && c->isReady()) {
            const Contact x{c->peerId(), c->remote()};
            bool have = false;
            for (const Contact &o : std::as_const(l)) have = have || o.id == x.id;
            if (!have) l << x;
        }
    }
    return l;
}

bool Kad::canStore() const { return m_table.size() >= m_node->options().storeNeedsContacts || !indexNodes().isEmpty(); }

QByteArray Kad::ownRouting() const
{
    // before an endpoint is adopted: the one the first router we dialled saw (10.2 "First lookups")
    Endpoint e = m_node->ownEndpoint();
    if (!e.isValid()) e = m_firstObserved;
    return e.isValid() ? routingId(m_node->id(), e, m_node->named()) : m_node->id();
}

void Kad::insert(const Contact &c, bool dialledIn)
{
    for (Entry &e : m_table) {
        if (e.c.id == c.id && e.c.ep == c.ep) { e.verified = Node::now(); return; }
    }
    m_table.removeIf([&](const Entry &e) { return e.c.id == c.id; });           // it moved
    const QByteArray host = groupKey(c.ep, Group::Host);
    if (m_removedHosts.value(host, 0) > Node::now() && m_removedIds.value(host) != c.id) return;
    const QByteArray own = ownRouting();
    const int bucket = commonBits(own, routing(c));
    Diversity table(1, 10, 20, m_node->named()), inBucket(1, 2, 4, m_node->named());
    int n = 0, passive = 0;
    for (const Entry &e : std::as_const(m_table)) {
        table.add(e.c.ep);
        if (commonBits(own, routing(e.c)) != bucket) continue;
        inBucket.add(e.c.ep);
        ++n;
        passive += e.dialledIn;
    }
    if (n >= kBucket || (dialledIn && passive >= kBucket / 2) || !table.fits(c.ep) || !inBucket.fits(c.ep)) return;
    Entry e;
    e.c = c;
    e.dialledIn = dialledIn;
    e.verified = Node::now();
    m_table << e;
    emit changed();
}

void Kad::remove(int i, bool reseed)
{
    const Entry e = m_table.takeAt(i);
    const QByteArray host = groupKey(e.c.ep, Group::Host);
    m_removedHosts.insert(host, Node::now() + 60 * kMin);
    m_removedIds.insert(host, e.c.id);
    if (reseed && m_seeds.size() < 1000) m_seeds << e.c;                                  // asked again when the table is empty
    emit changed();
}

// 10.2: dropped after two failed attempts in a row, the second 5 min after the first; failures before then
// count as the first. While offline nothing counts; a second failure with no sign of a working network since
// the first is held, and drops the contact only once there is one.
void Kad::failed(const Contact &c)
{
    if (m_offline) return;
    m_failedSites.insert(groupKey(c.ep, Group::Site));
    const qint64 t = Node::now();
    for (int i = 0; i < m_table.size(); ++i) {
        Entry &e = m_table[i];
        if (e.c.id != c.id) continue;
        if (e.fails && t - e.failedAt < 5 * minute()) return;                   // several lookups failed at once: one failure
        if (!e.fails) {
            e.fails = 1;
            e.failedAt = t;
            return;
        }
        if (m_heard <= e.failedAt) {
            e.held = true;
            return;
        }
        return remove(i);
    }
}

// only a KadAnswer counting no failed attempt resets the count; a connection alone does not (10.2)
void Kad::worked(const QByteArray &id)
{
    for (Entry &e : m_table)
        if (e.c.id == id) { e.fails = 0; e.held = false; e.verified = Node::now(); }
}

int Kad::failures(const QByteArray &id) const
{
    for (const Entry &e : m_table)
        if (e.c.id == id) return e.fails;
    return -1;
}

void Kad::ageForTests(qint64 ms)
{
    for (Entry &e : m_table) e.verified -= ms;
}

void Kad::heard()
{
    m_heard = Node::now();
    m_failedSites.clear();
    if (!m_offline) return;
    m_offline = false;                                         // back: every bucket and contact is looked at soon
    refreshSoon();
    m_node->localSignal();
}

void Kad::refreshSoon()
{
    const qint64 t = Node::now();
    const qint64 n = qMax<qint64>(1, m_table.size());
    for (int i = 0; i < m_table.size(); ++i) m_table[i].verified = qMin(m_table[i].verified, t - 60 * minute() + i * 5 * minute() / n);
    m_nextSelf = 0;
    m_selfLookups = 0;
}

QList<Contact> Kad::closest(const QByteArray &target, int n) const
{
    QList<QPair<QByteArray, Contact>> l;
    for (const Entry &e : m_table) l << qMakePair(distance(routing(e.c), target), e.c);
    std::sort(l.begin(), l.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    QList<Contact> out;
    for (const auto &x : std::as_const(l))
        if (out.size() < n) out << x.second;
    return out;
}

void Kad::onSession(QuicConn *c, const HelloMsg &h)
{
    const bool router = (h.caps & CapRouter) && h.nat == 1;
    if (router && acceptable(c->remote(), m_node->named()) && c->remote().v4())
        insert({c->peerId(), c->remote()}, !c->weDialled());
    else
        for (int i = int(m_table.size()) - 1; i >= 0; --i)
            if (m_table[i].c.id == c->peerId()) remove(i, false);  // remembered like any removal (ip-diversity 2)
    if (router && c->weDialled() && !m_firstObserved.isValid()) {
        const Endpoint seen = Endpoint::fromWire(h.observed);
        if (acceptable(seen, m_node->named()) && seen.v4()) m_firstObserved = seen;
    }
    emit changed();
}

void Kad::ownAddressChanged() { m_nextSelf = 0; }

QList<PeerAddr> Kad::probersFor(const QByteArray &asker, int n) const
{
    QList<Contact> l;
    for (const Entry &e : m_table)
        if (e.c.id != asker && !m_node->connectionTo(e.c.id)) l << e.c;
    std::shuffle(l.begin(), l.end(), *QRandomGenerator::global());
    QList<PeerAddr> out;
    for (int i = 0; i < l.size() && i < n; ++i) {
        PeerAddr p;
        p.id = l[i].id;
        p.ep = l[i].ep;
        out << p;
    }
    return out;
}

void Kad::firstContact()
{
    // a few at a time, at random; who answers with a Hello enters the table by itself
    QList<Contact> l = m_seeds;
    std::shuffle(l.begin(), l.end(), *QRandomGenerator::global());
    for (int i = 0; i < l.size() && i < 10; ++i) {
        PeerAddr p;
        p.id = l[i].id;
        p.ep = l[i].ep;
        m_node->reach(p, [this, c = l[i]](QuicConn *conn) {
            if (!conn && !m_offline) m_failedSites.insert(groupKey(c.ep, Group::Site));   // an attempt that failed (10.2)
            if (conn || m_kept.contains(c) || m_offline) return;   // offline: it says nothing of the node
            m_seeds.removeAll(c);                              // a listed node that does not answer is dropped
        });
    }
}

void Kad::maintain()
{
    const qint64 t = Node::now();
    // resume from sleep: the timer fired more than 2 min late. The silence starts again, the failures before say
    // nothing of the network now, and every bucket and contact is looked at soon (10.2)
    if (m_lastTick && t - m_lastTick - m_timer.interval() > 2 * minute()) {
        m_quietFrom = t;
        m_failedSites.clear();
        refreshSoon();
        m_node->localSignal();
    }
    m_lastTick = t;
    // own network down: 2 min without a connection or datagram while attempts at 4 sites failed
    const qint64 quiet = qMax(m_heard, m_quietFrom);
    if (!m_offline && quiet && t - quiet >= 2 * minute() && m_failedSites.size() >= 4) {
        m_offline = true;
        for (Entry &e : m_table)
            if (e.fails && e.failedAt >= m_heard) { e.fails = 0; e.held = false; }   // void
    }
    for (int i = int(m_table.size()) - 1; i >= 0; --i)
        if (m_table[i].held && m_heard > m_table[i].failedAt) remove(i);
    if (m_passive) return;
    if (m_store && t / 60000 != (t - 2000) / 60000) m_store->expire(nowSec());
    if (t > m_nextSave) { save(); m_nextSave = t + 60 * kMin; }
    const bool linked = !m_table.isEmpty() || !indexNodes().isEmpty();
    if (!linked) m_nextSeeds = qMin(m_nextSeeds, t + kMin);
    if (t >= m_nextSeeds && (m_table.size() < kBucket && !m_seeds.isEmpty())) {
        m_nextSeeds = t + (linked ? 30 * kMin : kMin);
        firstContact();
    }
    for (const Contact &c : std::as_const(m_kept)) {           // the user's own nodes stay connected when they keep an index
        PeerAddr p;
        p.id = c.id;
        p.ep = c.ep;
        if (QuicConn *conn = m_node->connectionTo(c.id)) {
            const Node::Session *s = m_node->session(conn);
            if (s && (s->hello.caps & CapIndex)) m_node->touch(conn);
        }
    }
    if (!m_table.isEmpty() && t >= m_nextSelf) {
        // ourselves, and places further and further away, so every part of the table is filled
        QByteArray target = ownRouting();
        const int bit = m_selfLookups % 8;
        if (bit) target[0] = char(quint8(target[0]) ^ (0x80 >> (bit - 1)));
        m_nextSelf = t + (++m_selfLookups < 4 ? 5000 : 15 * kMin);
        KadRequestMsg op;
        op.target = target;
        lookup(op, {}, {});
    }
    for (Entry &e : m_table) {                                 // one old contact at a time is asked again, with a request
        if (t - e.verified < 60 * minute() || (e.fails && t - e.failedAt < 5 * minute())) continue;
        e.verified = t - 55 * minute();
        PeerAddr p;
        p.id = e.c.id;
        p.ep = e.c.ep;
        const QPointer<Kad> self(this);
        m_node->reach(p, [self, c = e.c](QuicConn *conn) {
            if (!self) return;
            if (!conn) return self->failed(c);
            KadRequestMsg op;
            op.target = self->ownRouting();
            op.want = 1;
            ++self->m_refreshes;
            self->m_node->request(conn, Msg::KadRequest, op.encode(), 5000, [self, c](int type, const QByteArray &b) {
                KadAnswerMsg a;
                if (!self) return;
                if (type == int(Msg::KadAnswer) && a.parse(b)) self->worked(c.id);
                else if (type != int(Msg::Error)) self->failed(c);           // an Error neither counts nor resets
            });
        });
        break;
    }
}

void Kad::lookup(const KadRequestMsg &op, const Each &each, const Done &done) { new Lookup(this, op, each, done); }

// ---------------------------------------------------------------- answering
void Kad::answer(Exchange *x, QuicConn *c, const KadRequestMsg &m)
{
    if (m.search && m.store) return x->error(Err::Malformed);
    KadAnswerMsg a;
    auto &rate = m_requests[groupKey(c->remote(), Group::Host)];
    rate << Node::now();
    rate.removeIf([](qint64 t) { return Node::now() - t > kMin; });
    if (m_requests.size() > 5000) m_requests.clear();
    if (rate.size() > 600) return x->error(Err::Busy, 60);
    ++m_answered;

    // contacts closer to the target than we are, as the asker judges it
    Endpoint own = m_node->adopted();
    if (!own.isValid())
        if (const Node::Session *s = m_node->session(c)) own = Endpoint::fromWire(s->hello.observed);
    if ((m.want & 1) && acceptable(own, m_node->named())) {
        const QByteArray mine = distance(routingId(m_node->id(), own, m_node->named()), m.target);
        QList<Contact> l;
        const auto near = closest(m.target, 64);
        for (const Contact &n : near)
            if (l.size() < kPerAnswer && n.id != c->peerId() && distance(routing(n), m.target) < mine) l << n;
        a.nodes4 = packContacts(l, false);
    }
    const bool known = m.kind == int(Kind::Source) || m.kind == int(Kind::Keyword);
    if (!m_store || !known || m.level > 15) return x->send(Msg::KadAnswer, a.encode(), true);
    a.responsible = true;
    const qint64 t = nowSec();
    if (m.search) {
        if (m.kind == int(Kind::Source)) m_store->findSources(m.target, m.search->offset, &a, t);
        else m_store->findFiles(m.target, *m.search, &a, t);
    } else if (m.store && m.kind == int(Kind::Source)) {
        const StoreMsg &s = *m.store;
        if (!s.source || s.also.size() % 16 || s.fileNames.size() > 1 + s.also.size() / 16) return x->error(Err::Malformed);
        for (const QString &n : s.fileNames)
            if (n.toUtf8().size() > 255) return x->error(Err::Malformed);
        PeerRec p = *s.source;
        bool bad = !p.id.isEmpty() || p.relays4.size() > 44 || p.relays6.size() > 68;
        QList<Contact> relays;
        parseContacts(p.relays4, false, &relays);
        parseContacts(p.relays6, true, &relays);
        for (const Contact &r : std::as_const(relays)) bad = bad || !acceptable(r.ep, m_node->named());
        bad = bad || (!p.ep6.isEmpty() && !acceptable(Endpoint::fromWire(p.ep6), m_node->named()));
        p.ep4 = c->remote().v4() ? c->remote().wire() : p.ep4;         // bound to the connection
        for (qsizetype i = -1; i < s.also.size() / 16; ++i) {
            const QByteArray target = i < 0 ? m.target : s.also.mid(i * 16, 16);
            a.results << quint64(bad || i >= 256 ? Rejected
                                                 : m_store->putSource(target, c->peerId(), p, s.fileNames.value(i + 1), c->remote(), t));
        }
    } else if (m.store) {
        if (m.store->files.isEmpty()) return x->error(Err::Malformed);
        if (!m.store->signer.isEmpty() && m.store->signer.size() != 32) return x->error(Err::Malformed);
        const QByteArray key = m.store->signer.isEmpty() ? c->peerKey() : m.store->signer;
        for (int i = 0; i < m.store->files.size(); ++i)
            a.results << quint64(i >= 256 ? Rejected : m_store->putKeyword(m.target, int(m.level), m.store->files[i], key, c->remote(), t));
    }
    x->send(Msg::KadAnswer, a.encode(), true);
}

// ---------------------------------------------------------------- the lookup
Lookup::Lookup(Kad *k, const KadRequestMsg &op, const Kad::Each &each, const Kad::Done &done)
    : QObject(k), m_kad(k), m_node(k->m_node), m_op(op), m_each(each), m_done(done), m_r(op.store ? 8 : 4), m_m(op.store ? 9 : 5)
{
    m_op.want = 1;
    const auto index = m_op.kind ? k->indexNodes() : QList<Contact>();
    if (!index.isEmpty()) add(index[0], true);                 // the one logged in to, asked beside the walk (11)
    const auto near = k->closest(op.target, 20);
    for (const Contact &c : near) add(c);
    QTimer::singleShot(60000, this, &Lookup::finish);
    QTimer::singleShot(0, this, &Lookup::step);
}

void Lookup::add(const Contact &c, bool index)
{
    if (c.id.size() != 16 || c.id == m_node->id() || !acceptable(c.ep, m_node->named()) || m_c.size() > 1000) return;
    for (const Cand &o : std::as_const(m_c))
        if (o.c.id == c.id) return;
    Cand n;
    n.c = c;
    n.index = index;
    n.dist = distance(m_kad->routing(c), m_op.target);
    m_c << n;
}

// the R closest that answered, within the limits per host, site and block
QList<int> Lookup::closestSet() const
{
    QList<int> order, out;
    for (int i = 0; i < m_c.size(); ++i)
        if (m_c[i].state == Answered && !m_c[i].index) order << i;
    std::sort(order.begin(), order.end(), [this](int a, int b) { return m_c[a].dist < m_c[b].dist; });
    Diversity d(1, 2, m_r / 2, m_node->named());
    for (int i : std::as_const(order))
        if (out.size() < m_r && d.take(m_c[i].c.ep)) out << i;
    return out;
}

int Lookup::nextAllowed(const QList<int> &set, bool onlyCloser) const
{
    int best = -1;
    for (int i = 0; i < m_c.size(); ++i) {
        const Cand &c = m_c[i];
        if (c.state != New || c.index || (best >= 0 && m_c[best].dist < c.dist)) continue;
        if (onlyCloser && set.size() >= m_r && !(c.dist < m_c[set.last()].dist)) continue;
        Diversity d(1, 2, m_r / 2, m_node->named());
        for (int s : set)
            if (m_c[s].dist < c.dist) d.add(m_c[s].c.ep);
        for (const Cand &o : m_c)
            if (o.state == Asked && !o.index && o.dist < c.dist) d.add(o.c.ep);
        if (d.fits(c.c.ep)) best = i;
    }
    return best;
}

void Lookup::step()
{
    if (m_over) return;
    for (int i = 0; i < m_c.size(); ++i)
        if (m_c[i].index && m_c[i].state == New) ask(i);
    int walking = 0, answers = 0;
    for (const Cand &c : std::as_const(m_c)) {
        walking += c.state == Asked && !c.index;
        answers += c.state == Answered && !c.index;
    }
    while (walking < kAlpha) {
        const QList<int> set = closestSet();
        int n = nextAllowed(set, true);
        // the set is complete: one more node at a time until enough have answered
        if (n < 0 && set.size() >= m_r && answers < m_m && walking == 0) n = nextAllowed(set, false);
        if (n < 0) break;
        ask(n);
        ++walking;
    }
    if (m_pending == 0) finish();
}

void Lookup::ask(int i)
{
    m_c[i].state = Asked;
    ++m_pending;
    PeerAddr p;
    p.id = m_c[i].c.id;
    p.ep = m_c[i].c.ep;
    const QPointer<Lookup> self(this);
    const auto over = std::make_shared<bool>(false);
    const auto end = [self, over, i](int type, const QByteArray &body, QuicConn *c) {
        if (!self || *over) return;
        *over = true;
        self->answered(i, type, body, c);
    };
    QTimer::singleShot(5000, this, [end] { end(-1, {}, nullptr); });
    m_node->reach(p, [self, end, over](QuicConn *c) {
        if (!self || *over) return;
        if (!c) return end(-1, {}, nullptr);
        self->m_node->request(c, Msg::KadRequest, self->m_op.encode(), 5000,
                              [end, conn = QPointer<QuicConn>(c)](int type, const QByteArray &body) { end(type, body, conn); });
    }, 5000);
}

void Lookup::answered(int i, int type, const QByteArray &body, QuicConn *conn)
{
    --m_pending;
    if (m_over) return;
    Cand &c = m_c[i];
    KadAnswerMsg a;
    QList<Contact> nodes;
    const bool good = type == int(Msg::KadAnswer) && conn && a.parse(body) && parseContacts(a.nodes4, false, &nodes)
                      && nodes.size() <= kPerAnswer;
    if (!good) {
        c.state = Failed;
        if (type != int(Msg::Error)) m_kad->failed(c.c);
        return step();
    }
    m_kad->worked(c.c.id);
    c.state = Answered;
    c.responsible = a.responsible;
    const QByteArray from = c.dist, host = groupKey(c.c.ep, Group::Host);
    const Endpoint ep = c.c.ep;
    const bool index = c.index;
    if (a.responsible && m_op.store) {
        c.results = a.results;
        c.stored = a.results.isEmpty() || a.results.contains(quint64(Stored)) || a.results.contains(quint64(Older));
        c.judged = a.results.isEmpty();
        for (quint64 v : std::as_const(a.results)) c.judged = c.judged || (v != quint64(BusyResult) && v != quint64(Declined));
    }
    const QPointer<Lookup> self(this);
    if (a.responsible && m_each) {
        m_each(a, conn);
        if (!self || m_over) return;
    }
    Diversity d(1, 2, 4, m_node->named());                     // of one answer; none of the answerer's own host
    for (const Contact &n : std::as_const(nodes)) {            // an index node's contacts no different
        if (!n.ep.isValid() || !(distance(m_kad->routing(n), m_op.target) < from)) continue;
        if (!(m_node->named() && isPrivate(n.ep)) && groupKey(n.ep, Group::Host) == host) continue;
        if (d.take(n.ep)) add(n);
    }
    Q_UNUSED(ep)
    Q_UNUSED(index)
    step();
}

void Lookup::finish()
{
    if (m_over) return;
    m_over = true;
    Kad::Result r;
    const auto set = closestSet();
    for (int i : set) r.closest << m_c[i].c;
    for (int i = 0; i < m_c.size(); ++i) {
        const Cand &c = m_c[i];
        if (c.state != Answered || !c.responsible || !(c.index || set.contains(i))) continue;
        r.anyResponsible = true;
        ++(c.stored ? r.stored : r.refused);
        r.judged += c.judged;
    }
    deleteLater();
    if (m_done) m_done(r);
}

} // namespace mx::ed3k
