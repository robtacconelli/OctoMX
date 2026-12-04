// SPDX-License-Identifier: GPL-3.0-or-later
#include "ed3k_share.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QSaveFile>

#include "ed3k_words.h"
#include "mx/upload_slots.h"
#include "mxhash/blake3.h"

namespace mx::ed3k {

namespace {
constexpr qint64 kSec = 1000, kMin = 60 * kSec, kHour = 60 * kMin;
constexpr int kMaxQueue = 100;                                 // peers that wait here at the same time
constexpr int kMaxOutstanding = 16;
} // namespace

// ---------------------------------------------------------------- the trees of shared files
ShareIndex::ShareIndex(LibraryAccess *lib, const QString &dir, QObject *parent)
    : QObject(parent), m_lib(lib), m_dir(dir), m_stop(std::make_shared<std::atomic_bool>(false))
{
    m_pool.setMaxThreadCount(2);
    QDir().mkpath(QDir(m_dir).filePath(QStringLiteral("trees")));
    QFile f(QDir(m_dir).filePath(QStringLiteral("roots.txt")));
    if (!f.open(QIODevice::ReadOnly)) return;
    while (!f.atEnd()) {
        const QList<QByteArray> w = f.readLine(512).trimmed().split(' ');
        if (w.size() == 2 && w[1].size() == 64) m_roots.insert(w[0], QByteArray::fromHex(w[1]));
    }
}

ShareIndex::~ShareIndex()
{
    *m_stop = true;
    m_pool.clear();
    m_pool.waitForDone();
}

// the same content has the same key, wherever the file is
QByteArray ShareIndex::keyOf(const SharedFile &f)
{
    const QByteArray h = !f.hashes.sha1.isEmpty() ? f.hashes.sha1 : f.hashes.ed2k;
    return h.isEmpty() ? QByteArray() : QByteArray::number(f.size) + '-' + h.toHex();
}

QString ShareIndex::treeFile(const QByteArray &root) const
{
    return QDir(m_dir).filePath(QStringLiteral("trees/") + QString::fromLatin1(root.toHex()));
}

void ShareIndex::setFiles(const QList<SharedFile> &files)
{
    m_files.clear();
    m_queue.clear();
    for (const SharedFile &f : files) {
        const QByteArray key = keyOf(f);
        if (key.isEmpty() || f.size <= 0) continue;            // not hashed by the library yet
        const QByteArray root = m_roots.value(key);
        if (root.isEmpty() || (f.size > kBlock && !QFile::exists(treeFile(root)))) m_queue << f;
        else m_files.insert(root, {root, f});
    }
    next();
    emit changed();
}

const SharedRoot *ShareIndex::find(const QByteArray &root) const
{
    const auto it = m_files.constFind(root);
    return it == m_files.constEnd() ? nullptr : &*it;
}

void ShareIndex::next()
{
    if (m_busy || m_queue.isEmpty() || !m_lib) return;
    m_busy = true;
    const SharedFile f = m_queue.takeFirst();
    const QPointer<ShareIndex> self(this);
    m_pool.start([self, f, lib = m_lib, stop = m_stop] {
        hash::Blake3 all;
        QByteArray values;
        bool ok = true;
        for (qint64 at = 0; at < f.size && ok; at += kBlock) {
            const qint64 n = qMin(kBlock, f.size - at);
            const QByteArray d = *stop ? QByteArray() : lib->read(f.hashes, at, n);
            ok = d.size() == n;
            all.add(d);
            if (ok && f.size > kBlock) values += hash::Blake3::subtreeCv(d, quint64(at / 1024));
        }
        const QByteArray root = ok ? all.finish() : QByteArray();
        if (*stop) return;
        QMetaObject::invokeMethod(qApp, [self, f, root, values] {
            if (!self) return;
            self->m_busy = false;
            if (!root.isEmpty()) {
                bool saved = values.isEmpty();
                if (!saved) {
                    QSaveFile t(self->treeFile(root));
                    saved = t.open(QIODevice::WriteOnly) && t.write(values) == values.size() && t.commit();
                }
                if (saved) {
                    self->m_roots.insert(keyOf(f), root);
                    QFile r(QDir(self->m_dir).filePath(QStringLiteral("roots.txt")));
                    if (r.open(QIODevice::Append)) r.write(keyOf(f) + ' ' + root.toHex() + '\n');
                    self->m_files.insert(root, {root, f});
                    emit self->changed();
                }
            }
            self->next();
        });
    });
}

std::shared_ptr<HashTree> ShareIndex::tree(const QByteArray &root)
{
    if (const auto t = m_trees.value(root)) return t;
    const SharedRoot *s = find(root);
    if (!s || s->file.size <= kBlock) return {};
    QFile f(treeFile(root));
    if (!f.open(QIODevice::ReadOnly)) return {};
    auto t = std::make_shared<HashTree>(f.readAll());
    if (t->blocks() != blockCount(s->file.size) || t->root() != root) return {};
    if (m_trees.size() >= 16) m_trees.clear();
    m_trees.insert(root, t);
    return t;
}

void ShareIndex::forget(const QByteArray &root)
{
    m_files.remove(root);
    m_trees.remove(root);
    QFile::remove(treeFile(root));                             // hashed again when the library lists it again
    emit changed();
}

// ---------------------------------------------------------------- publishing
Publisher::Publisher(Node *n, ShareIndex *s, QObject *parent) : QObject(parent), m_node(n), m_share(s)
{
    connect(&m_timer, &QTimer::timeout, this, &Publisher::tick);
    connect(s, &ShareIndex::changed, this, &Publisher::filesChanged);
    connect(n, &Node::addressChanged, this, &Publisher::addressChanged);
}

void Publisher::filesChanged()
{
    QHash<QByteArray, Item> had;
    for (const Item &i : std::as_const(m_sources)) had.insert(i.target, i);
    for (const Item &i : std::as_const(m_words)) had.insert(i.target, i);
    m_sources.clear();
    m_words.clear();
    QHash<QString, int> words;
    for (const SharedRoot &f : m_share->files()) {
        Item i = had.value(fileTarget(f.root));
        i.target = fileTarget(f.root);
        i.root = f.root;
        m_sources << i;
        const QStringList l = publishKeywords(f.file.name);
        for (const QString &w : l) ++words[w];
    }
    for (auto it = words.cbegin(); it != words.cend(); ++it) {
        Item i = had.value(keywordTarget(it.key()));
        const bool grown = !i.word.isEmpty() && i.root != QByteArray::number(it.value());
        i.target = keywordTarget(it.key());
        i.word = it.key();
        i.root = QByteArray::number(it.value());               // the number of files under this word
        if (grown) i.due = qMin(i.due, Node::now() + kMin);
        m_words << i;
    }
    std::sort(m_sources.begin(), m_sources.end(), [](const Item &a, const Item &b) { return a.target < b.target; });
    if (RecordStore *own = m_node->kad()->records()) {         // an index node finds its own files too
        const qint64 t = QDateTime::currentSecsSinceEpoch();
        const Endpoint self = m_node->ownEndpoint();
        if (self.isValid()) {
            PeerRec p = m_node->ownAddr().rec();
            for (const Item &i : std::as_const(m_sources)) own->putSource(i.target, m_node->id(), p, {}, self, t);
            for (const Item &i : std::as_const(m_words)) {
                const auto l = signedFor(i.word, i.target);
                for (const SignedMsg &s : l) own->putKeyword(i.target, 0, s, m_node->quic()->identity().publicKey(), self, t);
            }
        }
    }
}

void Publisher::addressChanged()
{
    // every source record names our address: store them again, at once the first time, then at most
    // every 10 minutes, doubling up to 4 hours
    const qint64 t = Node::now();
    if (m_lastRestore && t - m_lastRestore > 4 * kHour) m_restoreWait = 0;
    const qint64 at = qMax(t, m_lastRestore + m_restoreWait);
    m_restoreWait = qBound(10 * kMin, m_restoreWait * 2, 4 * kHour);
    m_lastRestore = at;
    for (Item &i : m_sources) i.due = qMin(i.due, at);
}

QList<SignedMsg> Publisher::signedFor(const QString &word, const QByteArray &target) const
{
    QList<SignedMsg> l;
    for (const SharedRoot &f : m_share->files()) {
        if (l.size() >= 256) break;
        if (!publishKeywords(f.file.name).contains(word)) continue;
        RecordMsg r;
        r.expires = quint64(QDateTime::currentSecsSinceEpoch() + 24 * 3600);
        r.file.emplace();
        r.file->root = f.root;
        r.file->size = quint64(f.file.size);
        r.file->name = f.file.name;
        r.file->ed2k = f.file.hashes.ed2k;                     // computed by the library over the complete file
        r.file->sources = 1;
        r.file->duration = f.file.durationSec > 0 ? quint32(f.file.durationSec) : 0;
        r.file->bitrate = f.file.bitrateKbps > 0 ? quint32(f.file.bitrateKbps) : 0;
        SignedMsg s;
        s.body = r.encode();
        s.sigs = {{1, m_node->quic()->identity().sign(signedInput(Kind::Keyword, target, s.body))}};
        if (r.file->name.toUtf8().size() <= 255 && signedSize(s) <= 1024) l << s;
    }
    return l;
}

void Publisher::tick()
{
    if (m_busy || !m_node->kad()->canStore()) return;
    const qint64 t = Node::now();
    const auto first = [t](const QList<Item> &l) {
        int best = -1;
        for (int i = 0; i < l.size(); ++i)
            if (l[i].due <= t && (best < 0 || l[i].due < l[best].due)) best = i;
        return best;
    };
    const int s = m_node->sourceReachable() ? first(m_sources) : -1, w = first(m_words);
    if (s >= 0 && (w < 0 || m_sources[s].due <= m_words[w].due)) storeSource(s);
    else if (w >= 0) storeKeyword(w);
}

void Publisher::storeSource(int i)
{
    m_busy = true;
    const QByteArray target = m_sources[i].target;
    KadRequestMsg op;
    op.target = target;
    op.kind = int(Kind::Source);
    op.store.emplace();
    op.store->source = m_node->ownAddr().rec();
    const SharedRoot *f = m_share->find(m_sources[i].root);
    if (f && f->file.name.toUtf8().size() <= 255) op.store->fileNames << f->file.name;
    const auto done = [this](const QByteArray &t, bool ok) {
        for (Item &x : m_sources) {
            if (x.target != t) continue;
            x.due = Node::now() + (ok ? 4 * kHour - 10 * kMin : 10 * kMin);
            x.out = x.out || ok;
        }
        m_published = 0;
        for (const Item &x : std::as_const(m_sources)) m_published += x.out;
    };
    m_node->kad()->lookup(op, {}, [this, op, target, done](const Kad::Result &r) {
        m_busy = false;
        done(target, r.stored > 0);
        // the files whose place is close to this one go along with it, in one request to every node
        QList<Contact> to = r.closest;
        const auto index = m_node->kad()->indexNodes();
        QByteArray furthest;
        for (const Contact &c : r.closest)
            furthest = qMax(furthest, distance(routingId(c.id, c.ep, m_node->named()), target));
        KadRequestMsg more = op;
        more.want = 0;
        more.store->also.clear();
        for (const Contact &c : index)
            if (!to.contains(c)) to << c;
        const bool onlyIndex = r.closest.isEmpty();
        const qint64 soon = Node::now() + 2 * kHour;
        while (more.store->fileNames.size() < 1) more.store->fileNames << QString();
        for (const Item &x : std::as_const(m_sources)) {
            if (x.target == target || x.due > soon || more.store->also.size() >= 256 * 16) continue;
            if (!onlyIndex && !(distance(x.target, target) < furthest)) continue;
            more.store->also += x.target;
            const SharedRoot *g = m_share->find(x.root);
            more.store->fileNames << (g && g->file.name.toUtf8().size() <= 255 ? g->file.name : QString());
        }
        if (more.store->also.isEmpty()) return;
        const auto counts = std::make_shared<QHash<QByteArray, int>>();
        const int need = qMin<int>(4, int(to.size()));
        for (const Contact &c : std::as_const(to)) {
            QuicConn *conn = m_node->connectionTo(c.id);
            if (!conn) continue;
            m_node->request(conn, Msg::KadRequest, more.encode(), 10000,
                            [counts, need, done, also = more.store->also](int type, const QByteArray &b) {
                KadAnswerMsg a;
                if (type != int(Msg::KadAnswer) || !a.parse(b) || !a.responsible) return;
                for (qsizetype k = 0; k < also.size() / 16; ++k) {
                    const QByteArray t = also.mid(k * 16, 16);
                    if ((a.results.isEmpty() || a.results.value(k + 1, 0) == quint64(Stored)) && ++(*counts)[t] == need) done(t, true);
                }
            });
        }
    });
}

void Publisher::storeKeyword(int i)
{
    const QByteArray target = m_words[i].target;
    KadRequestMsg op;
    op.target = target;
    op.kind = int(Kind::Keyword);
    op.store.emplace();
    op.store->files = signedFor(m_words[i].word, target);
    if (op.store->files.isEmpty()) {
        m_words[i].due = Node::now() + 20 * kHour;
        return;
    }
    m_busy = true;
    m_node->kad()->lookup(op, {}, [this, target](const Kad::Result &r) {
        m_busy = false;
        for (Item &x : m_words)
            if (x.target == target) x.due = Node::now() + (r.anyResponsible ? 20 * kHour : 10 * kMin);
    });
}

// ---------------------------------------------------------------- uploads
Uploads::Uploads(Node *n, ShareIndex *s, const PluginContext &ctx, QObject *parent) : QObject(parent), m_node(n), m_share(s), m_ctx(ctx)
{
    connect(&m_timer, &QTimer::timeout, this, &Uploads::tick);
    m_timer.start(1000);
    if (ctx.uploadSlots) connect(ctx.uploadSlots, &UploadSlots::slotsFreed, this, &Uploads::promote);
}

Uploads::~Uploads() { stopAll(); }

Uploads::Up *Uploads::of(const QByteArray &peer)
{
    const auto it = m_ups.find(peer);
    return it == m_ups.end() ? nullptr : &*it;
}

int Uploads::active() const
{
    int n = 0;
    for (const Up &u : m_ups) n += u.slot;
    return n;
}

int Uploads::waiting() const { return int(m_ups.size()) - active(); }

int Uploads::rank(const Up &u) const
{
    int r = 1;
    for (const Up &o : m_ups) r += !o.slot && (o.queued < u.queued || (o.queued == u.queued && o.id < u.id));
    return u.slot ? 0 : r;
}

void Uploads::accept(Exchange *x, QuicConn *c, const QByteArray &body)
{
    FileRequestMsg m;
    if (!m.parse(body) || m.root.size() != 32) return x->error(Err::Malformed);
    if (!m_share->find(m.root)) return x->error(Err::NotFound);
    const QByteArray peer = c->peerId();
    Up *u = of(peer);
    if (!u) {
        if (m_ups.size() >= kMaxQueue) return x->error(Err::Busy, 1800);
        Up n;
        n.id = QStringLiteral("ed3k-%1").arg(m_next++);
        n.peer = peer;
        n.queued = m_places.contains(peer) ? m_places.take(peer) : Node::now();
        u = &*m_ups.insert(peer, n);
    } else if (u->x && u->x->stream()) {                       // another file: the new stream replaces the old one
        QObject::disconnect(u->x->stream(), nullptr, this, nullptr);
        u->x->stream()->leave();
    }
    u->x = x;
    u->c = c;
    u->root = m.root;
    u->want.clear();
    u->block.clear();
    u->at = 0;
    u->reading = false;
    u->mustAnswer = u->pinged = false;
    u->lastWant = u->lastPing = Node::now();
    connect(x->stream(), &QuicStream::readyRead, this, [this, peer] { message(peer); });
    connect(x->stream(), &QuicStream::drained, this, [this, peer] { pump(peer); });
    connect(x->stream(), &QuicStream::failed, this, [this, peer] { drop(peer, QStringLiteral("Connection closed")); });
    status(u, true, m.brief);
    promote();
    if ((u = of(peer))) message(peer);
}

void Uploads::status(Up *u, bool full, bool brief)
{
    const SharedRoot *f = m_share->find(u->root);
    if (!u->x || !f) return;
    FileStatusMsg s;
    if (full) {
        s.size = quint64(f->file.size);
        s.have = QByteArray();                                 // missing bits are 1: the complete file
        if (!brief) {
            s.name = f->file.name.left(200);
            s.ed2k = f->file.hashes.ed2k;
        }
    }
    s.rank = quint32(rank(*u));
    s.recheck = 0;                                             // who waits here stays connected
    u->x->send(Msg::FileStatus, s.encode());
    report(*u);
}

void Uploads::message(const QByteArray &peer)
{
    Up *u = of(peer);
    while (u && u->x && u->x->stream()) {
        QuicStream *q = u->x->stream();
        u->x->reader.feed(q->readAll());
        int type = 0;
        QByteArray body;
        const auto r = u->x->reader.next(&type, &body);
        if (r == FrameReader::NeedMore) {
            if (q->atEnd()) drop(peer, QStringLiteral("Finished"));
            return;
        }
        const auto refuse = [&](Err e) {
            u->x->error(e);
            m_places.insert(peer, u->queued);
            drop(peer, QStringLiteral("Protocol error"));
        };
        if (r != FrameReader::Frame) return refuse(Err::Malformed);
        const SharedRoot *f = m_share->find(u->root);
        if (!f) return refuse(Err::NotFound);
        const qint64 size = f->file.size;
        switch (Msg(type)) {
        case Msg::FileRequest: {
            FileRequestMsg m;
            if (!m.parse(body)) return refuse(Err::Malformed);
            u->mustAnswer = u->pinged = false;
            if (m.wantSources) u->x->send(Msg::FileStatus, FileStatusMsg().encode());
            break;
        }
        case Msg::BlockRequest: {
            BlockRequestMsg m;
            if (u->mustAnswer) break;                          // crossed the message that took the slot
            if (!m.parse(body)) return refuse(Err::Malformed);
            if (!u->slot || u->want.size() + (u->block.isEmpty() ? 0 : 1) + m.offset.size() > kMaxOutstanding) return refuse(Err::Denied);
            for (int i = 0; i < m.offset.size(); ++i) {
                const quint64 off = m.offset[i];
                const QPair<quint64, quint32> w(off, quint32(m.length[i]));
                if (off % quint64(kBlock) || off >= quint64(size) || m.length[i] != quint64(blockLength(size, qint64(off) / kBlock))
                    || u->want.contains(w))
                    return refuse(Err::Malformed);
                u->want << w;
            }
            u->lastWant = Node::now();
            pump(peer);
            break;
        }
        case Msg::HashRequest: {
            HashRequestMsg m;
            const qint64 n = blockCount(size);
            if (!m.parse(body) || n <= 1 || m.count == 0 || m.count > 32000 || m.first > quint64(n) || m.count > quint64(n) - m.first)
                return refuse(Err::Malformed);
            qint64 &sent = m_valuesSent[peer + u->root];
            const auto t = m_share->tree(u->root);
            if (!t || sent + m.count > 2 * n) {
                ErrorMsg e;
                e.code = t ? Err::Busy : Err::NotFound;
                u->x->send(Msg::Error, e.encode());            // does not close the stream
                break;
            }
            sent += m.count;
            HashAnswerMsg a;
            a.cvs = t->values(qint64(m.first), m.count);
            a.proof = t->proof(qint64(m.first), m.count);
            u->x->send(Msg::HashAnswer, a.encode());
            break;
        }
        case Msg::BadBlock: {
            BlockMsg m;                                        // the same first field: the offset
            if (!m.parse(body) || m.offset % quint64(kBlock) || m.offset >= quint64(size) || ++m_badReports[peer] > 16) break;
            const qint64 i = qint64(m.offset) / kBlock;
            const QByteArray d = m_share->library()->read(f->file.hashes, qint64(m.offset), blockLength(size, i));
            const auto t = m_share->tree(u->root);
            if (!verifyBlock(u->root, size, i, d, t ? t->values(i, 1) : QByteArray())) {
                const QByteArray root = u->root;
                refuse(Err::NotFound);
                m_share->forget(root);                         // our copy changed
                return;
            }
            break;
        }
        case Msg::Error:
            return drop(peer, QStringLiteral("Finished"));
        default:
            return refuse(Err::Unsupported);
        }
        u = of(peer);
    }
}

void Uploads::pump(const QByteArray &peer)
{
    Up *u = of(peer);
    if (!u || !u->x || !u->x->stream()) return;
    QuicStream *q = u->x->stream();
    while (q->pending() < 128 * 1024) {
        if (u->block.isEmpty()) {
            if (u->want.isEmpty() || u->reading) return;
            const SharedRoot *f = m_share->find(u->root);
            if (!f) return drop(peer, QStringLiteral("No longer shared"));
            // the disk is read away from the main thread; the block comes back as it is sent
            const auto w = u->want.takeFirst();
            u->reading = true;
            const QPointer<Uploads> self(this);
            const QPointer<Exchange> x = u->x;
            m_share->pool()->start([self, x, peer, w, lib = m_share->library(), h = f->file.hashes] {
                const QByteArray d = lib->read(h, qint64(w.first), w.second);
                QMetaObject::invokeMethod(qApp, [self, x, peer, w, d] {
                    Up *u = self ? self->of(peer) : nullptr;
                    if (!u || !x || u->x != x) return;
                    u->reading = false;
                    if (d.size() != qsizetype(w.second)) {
                        x->error(Err::NotFound);
                        return self->drop(peer, QStringLiteral("The file cannot be read"));
                    }
                    BlockMsg b;
                    b.offset = w.first;
                    b.size = w.second;
                    x->send(Msg::Block, b.encode());
                    u->block = d;
                    u->at = 0;
                    self->pump(peer);
                });
            });
            return;
        }
        const qint64 n = qMin<qint64>(32 * 1024, u->block.size() - u->at);
        RateLimiter *l = m_ctx.limiter;
        const bool free = l && u->c && l->exempt(u->c->remote().address());
        const qint64 may = !l || free ? n : l->acquireFor(RateLimiter::Up, Net::Ed3k, n);
        if (may <= 0) {
            QTimer::singleShot(50, this, [this, peer] { pump(peer); });
            return;
        }
        if (l && free) l->accountExempt(RateLimiter::Up, Net::Ed3k, may, may);
        else if (l) l->accountTraffic(RateLimiter::Up, Net::Ed3k, may, may);
        emit fileBytes(may);
        q->write(u->block.mid(u->at, may));
        u->at += may;
        u->slotBytes += may;
        u->total += may;
        u->lastWant = Node::now();
        if (u->at == u->block.size()) u->block.clear();
    }
}

void Uploads::promote()
{
    for (;;) {
        Up *best = nullptr;
        int waitingNow = 0;
        for (Up &u : m_ups) {
            if (u.slot || u.mustAnswer || !u.x) continue;
            ++waitingNow;
            if (!best || u.queued < best->queued) best = &u;
        }
        UploadSlots *s = m_ctx.uploadSlots;
        if (s) s->setWaiting(Net::Ed3k, waitingNow, 5000);
        if (!best || (s ? !s->acquire(Net::Ed3k, best->id) : active() >= 4)) return;
        best->slot = true;
        best->slotSince = best->lastWant = Node::now();
        best->slotBytes = 0;
        status(best, false, true);
    }
}

void Uploads::takeSlot(Up *u, const QByteArray &)
{
    u->slot = false;
    u->mustAnswer = true;
    u->want.clear();
    u->queued = Node::now();                                   // to the end of the queue
    if (m_ctx.uploadSlots) m_ctx.uploadSlots->release(u->id);
    status(u, false, true);
}

void Uploads::drop(const QByteArray &peer, const QString &text)
{
    Up *p = of(peer);
    if (!p) return;
    const Up u = *p;
    m_ups.remove(peer);
    if (u.x && u.x->stream()) {
        QObject::disconnect(u.x->stream(), nullptr, this, nullptr);
        u.x->stream()->leave();
    }
    if (u.slot && m_ctx.uploadSlots) m_ctx.uploadSlots->release(u.id);
    report(u, text);
    emit finished(u.id);
    promote();
}

void Uploads::cancel(const QString &id)
{
    for (const Up &u : std::as_const(m_ups)) {
        if (u.id != id) continue;
        const QByteArray peer = u.peer;
        if (u.x) u.x->error(Err::Denied);
        drop(peer, QStringLiteral("Cancelled"));
        return;
    }
}

void Uploads::stopAll()
{
    const auto peers = m_ups.keys();
    for (const QByteArray &p : peers) drop(p, QStringLiteral("Stopped"));
}

void Uploads::tick()
{
    const qint64 t = Node::now();
    if (t - m_day > 24 * kHour) {
        m_day = t;
        m_valuesSent.clear();
        m_badReports.clear();
    }
    m_places.removeIf([t](const auto &it) { return t - it.value() > 24 * kHour; });
    const int queue = waiting();
    const auto peers = m_ups.keys();
    for (const QByteArray &p : peers) {
        Up *u = of(p);
        if (!u) continue;
        if (u->markAt) u->rate = int((u->total - u->mark) * 1000 / qMax<qint64>(1, t - u->markAt));
        u->mark = u->total;
        u->markAt = t;
        if (!u->x || !u->x->stream()) {
            drop(p, QStringLiteral("Connection closed"));
            continue;
        }
        if (u->pinged && t - u->lastPing > 30 * kSec) {
            drop(p, QStringLiteral("Timed out"));
            continue;
        }
        const bool idle = u->want.isEmpty() && u->block.isEmpty() && !u->reading;
        if (u->slot) {
            const qint64 held = t - u->slotSince;
            const bool turnOver = queue > 0 && ((u->slotBytes >= 16 * 1024 * 1024 && held >= kMin) || held >= kHour);
            if (turnOver || (idle && t - u->lastWant > 30 * kSec)) takeSlot(u, {});
        } else if (t - u->lastPing > 30 * kMin) {
            FileStatusMsg s;
            s.ping = true;
            s.rank = quint32(rank(*u));
            u->x->send(Msg::FileStatus, s.encode());
            u->pinged = true;
            u->lastPing = t;
        }
        report(*u);
    }
    promote();
}

void Uploads::report(const Up &u, const QString &endText)
{
    const SharedRoot *f = m_share->find(u.root);
    TransferInfo t;
    t.id = u.id;
    t.isUpload = true;
    if (f) {
        t.name = f->file.name;
        t.savePath = f->file.path;
        t.size = f->file.size;
        t.hashes = f->file.hashes;
    }
    t.done = u.total;
    t.rateUpBps = u.slot ? u.rate : 0;
    const int r = rank(u);
    t.state = !endText.isEmpty() ? TransferState::Completed : u.slot ? TransferState::Transferring : TransferState::Queued;
    t.statusText = !endText.isEmpty() ? endText : u.slot ? QStringLiteral("Uploading") : QStringLiteral("Queued (position %1 of %2)").arg(r).arg(waiting());
    t.queuePosition = u.slot || !endText.isEmpty() ? 0 : r;
    t.networks = {Net::Ed3k};
    t.peer.net = Net::Ed3k;
    t.peer.id = QString::fromLatin1(u.peer.toHex());
    const Node::Session *s = u.c ? m_node->session(u.c) : nullptr;
    t.peer.name = s && !s->hello.nick.isEmpty() ? s->hello.nick : t.peer.id.left(12);
    if (u.c) t.peer.address = u.c->remote().toString();
    TransferSource src;
    src.net = Net::Ed3k;
    src.user = t.peer;
    src.statusText = t.statusText;
    src.bytes = u.total;
    src.rateBps = t.rateUpBps;
    src.connection = QStringLiteral("ed3k");
    src.client = s ? s->hello.agent : QString();
    t.sources = {src};
    t.sourcesTotal = 1;
    t.sourcesActive = u.slot ? 1 : 0;
    t.added = QDateTime::currentDateTime().addMSecs(-(Node::now() - u.queued));
    emit changed(t);
}

} // namespace mx::ed3k
