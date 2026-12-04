// SPDX-License-Identifier: GPL-3.0-or-later
#include "ed3k_source.h"

#include "ed3k_tree.h"

namespace mx::ed3k {

namespace { constexpr qint64 kAvoid = 4 * 3600 * 1000; }

Ed3kSource::Ed3kSource(Node *n, RateLimiter *limiter, std::shared_ptr<FileValues> f, const PeerAddr &peer, const SearchSource &desc)
    : m_node(n), m_limiter(limiter), m_f(std::move(f)), m_peer(peer), m_desc(desc)
{
    m_again.setSingleShot(true);
    connect(&m_again, &QTimer::timeout, this, &Ed3kSource::readMore);
    connect(&m_watch, &QTimer::timeout, this, [this] {
        const qint64 t = Node::now();
        if (m_rateAt) m_rate = int((m_rate + (m_rateBytes * 1000 / qMax<qint64>(1, t - m_rateAt))) / 2);
        m_rateAt = t;
        m_rateBytes = 0;
        if ((!m_asked.isEmpty() || m_hashFirst >= 0) && t - m_lastBytes > 60000) fail(QStringLiteral("Timed Out"));
    });
}

Ed3kSource::~Ed3kSource() { endStream(); }

void Ed3kSource::setState(State s, const QString &text)
{
    if (s == m_state && text == m_text) return;
    m_state = s;
    m_text = text;
    emit stateChanged();
}

QString Ed3kSource::clientName() const { return m_agent; }

// slow uploaders get one block at a time: every request must show progress within a minute
int Ed3kSource::maxPendingRequests() const { return m_rate > 1024 * 1024 ? 8 : m_rate > 64 * 1024 ? 4 : m_rate > 24 * 1024 ? 2 : 1; }

QList<QPair<qint64, qint64>> Ed3kSource::available() const
{
    QList<QPair<qint64, qint64>> l;
    if (!m_known) return l;
    const qint64 pieces = (m_f->size + kPiece - 1) / kPiece;
    for (qint64 i = 0; i < pieces; ++i) {
        const bool has = i / 8 >= m_have.size() || (quint8(m_have[i / 8]) >> (i % 8) & 1);
        if (!has) continue;
        const qint64 a = i * kPiece, b = qMin(m_f->size, a + kPiece);
        if (!l.isEmpty() && l.last().second == a) l.last().second = b;
        else l << qMakePair(a, b);
    }
    return l;
}

void Ed3kSource::open()
{
    if (m_state != Idle && m_state != Failed && m_state != Closed) return;
    if (!m_node) {
        QTimer::singleShot(0, this, [this] { setState(Failed, QStringLiteral("Network is off")); });
        return;
    }
    const bool avoid = m_f->refused.value(m_peer.id, 0) > Node::now() || m_node->banned(m_peer.id);
    if (avoid || (m_peer.ep.isValid() && !m_node->mayDial(m_peer.ep, m_f->root) && !m_node->connectionTo(m_peer.id))) {
        setState(Connecting, QStringLiteral("Connecting..."));
        QTimer::singleShot(0, this, [this, avoid] {
            setState(Failed, avoid ? QStringLiteral("Not used: it sent wrong data") : QStringLiteral("Not reachable now"));
        });
        return;
    }
    setState(Connecting, QStringLiteral("Connecting..."));
    const QPointer<Ed3kSource> self(this);
    m_node->reach(m_peer, [self](QuicConn *c) {
        if (!self || !self->m_node || self->m_state != Connecting) return;
        if (!c) {
            if (self->m_peer.ep.isValid()) self->m_node->dialFailed(self->m_peer.ep, self->m_f->root);
            return self->setState(Failed, QStringLiteral("Unable to connect"));
        }
        self->startStream(c);
    });
}

void Ed3kSource::startStream(QuicConn *c)
{
    QuicStream *q = c->openStream();
    if (!q) return setState(Failed, QStringLiteral("Connection closed"));
    m_conn = c;
    if (const Node::Session *s = m_node->session(c)) m_agent = s->hello.agent;
    m_x = new Exchange(q, q);
    connect(q, &QuicStream::readyRead, this, &Ed3kSource::readMore);
    connect(q, &QuicStream::failed, this, [this] { fail(QStringLiteral("Connection closed")); });
    FileRequestMsg m;
    m.root = m_f->root;
    m.have = QByteArray();
    const PeerAddr own = m_node->ownAddr();
    if (!own.relays.isEmpty()) m.relays4 = packContacts(own.relays, false);
    m_x->send(Msg::FileRequest, m.encode());
    m_lastBytes = Node::now();
    m_watch.start(2000);
}

void Ed3kSource::readMore()
{
    const QPointer<Ed3kSource> self(this);
    while (m_x && m_x->stream()) {
        QuicStream *q = m_x->stream();
        // the download limit: what may not be taken now stays in the stream, flow control does the rest
        if (q->available() > 0) {
            const qint64 want = qMin<qint64>(q->available(), 64 * 1024);
            const bool free = m_limiter && m_conn && m_limiter->exempt(m_conn->remote().address());
            const qint64 n = !m_limiter || free ? want : m_limiter->acquireFor(RateLimiter::Down, Net::Ed3k, want);
            if (n <= 0) {
                q->pauseReading(true);
                m_again.start(50);
                return;
            }
            q->pauseReading(false);
            const QByteArray d = q->read(n);
            if (m_limiter && free) m_limiter->accountExempt(RateLimiter::Down, Net::Ed3k, d.size(), d.size());
            else if (m_limiter) m_limiter->accountTraffic(RateLimiter::Down, Net::Ed3k, d.size(), d.size());
            emit fileBytes(d.size());
            m_lastBytes = Node::now();
            m_rateBytes += d.size();
            m_x->reader.feed(d);
        }
        for (;;) {
            if (m_in.size) {
                m_inData += m_x->reader.takeRaw(m_in.size - m_inData.size());
                if (m_inData.size() < qsizetype(m_in.size)) break;
                blockComplete();
                if (!self || !m_x) return;
                continue;
            }
            int type = 0;
            QByteArray body;
            const auto r = m_x->reader.next(&type, &body);
            if (r == FrameReader::NeedMore) break;
            if (r != FrameReader::Frame) return fail(QStringLiteral("Protocol error"), true);
            if (!onFrame(type, body) || !self || !m_x) return;
        }
        if (!m_x->stream() || m_x->stream()->available() == 0) {
            if (m_x->stream() && m_x->stream()->atEnd()) fail(m_slot ? QStringLiteral("Connection closed") : QStringLiteral("Queue is full"));
            return;
        }
    }
}

bool Ed3kSource::onFrame(int type, const QByteArray &body)
{
    switch (Msg(type)) {
    case Msg::FileStatus: {
        FileStatusMsg s;
        if (!s.parse(body)) { fail(QStringLiteral("Protocol error"), true); return false; }
        const QPointer<Ed3kSource> self(this);
        onStatus(s);
        return self && m_x;
    }
    case Msg::Block: {
        BlockMsg b;
        const bool ok = b.parse(body) && b.size > 0 && b.size <= kBlock && b.offset % quint64(kBlock) == 0
                        && m_asked.contains(qint64(b.offset) / kBlock) && b.plain == 0      // we ask for blocks as they are
                        && b.size == quint64(blockLength(m_f->size, qint64(b.offset) / kBlock));
        if (!ok) { fail(QStringLiteral("Protocol error"), true); return false; }
        m_in = b;
        m_inData.clear();
        return true;
    }
    case Msg::HashAnswer: {
        HashAnswerMsg a;
        const bool ok = m_hashFirst >= 0 && a.parse(body) && a.cvs.size() == qsizetype(m_hashCount) * 32
                        && verifyValues(m_f->root, m_f->size, m_hashFirst, a.cvs, a.proof);
        if (!ok) { fail(QStringLiteral("Wrong hash values"), true); return false; }
        for (int i = 0; i < m_hashCount; ++i) m_f->cv.insert(m_hashFirst + i, a.cvs.mid(i * 32, 32));
        m_hashFirst = -1;
        askMore();
        return bool(m_x);
    }
    case Msg::Error: {
        ErrorMsg e;
        e.parse(body);
        if (m_hashFirst >= 0 && (e.code == Err::NotFound || e.code == Err::Busy)) {
            m_hashFirst = -1;                        // another source may have the values
            if (++m_hashTries > 3) { fail(QStringLiteral("No hash values")); return false; }
            QTimer::singleShot(5000, this, &Ed3kSource::askMore);
            return true;
        }
        fail(e.code == Err::NotFound ? QStringLiteral("File not shared any more")
             : e.code == Err::Busy   ? QStringLiteral("Queue is full")
                                     : QStringLiteral("Refused"));
        return false;
    }
    default:
        return true;                                 // additions of a later version
    }
}

void Ed3kSource::onStatus(const FileStatusMsg &s)
{
    const QPointer<Ed3kSource> self(this);
    if (!m_known) {
        if (s.size != quint64(m_f->size)) return fail(QStringLiteral("Different size"), true);
        if (s.ed2k.size() == 16) emit ed2kHashSeen(s.ed2k);
        if (!self) return;
    }
    const bool news = !m_known || s.have;
    m_known = true;
    if (s.have) m_have = *s.have;
    if (news) emit availabilityChanged();
    if (!self || !m_x) return;
    if (s.rank) {
        const bool had = m_slot;
        m_slot = *s.rank == 0;
        if (m_slot) {
            setState(m_reqs.isEmpty() ? Ready : Busy, m_reqs.isEmpty() ? QStringLiteral("Ready") : QStringLiteral("Transferring"));
        } else {
            m_asked.clear();                         // void on both sides
            if (had) m_x->send(Msg::FileRequest, FileRequestMsg().encode());
            const auto reqs = m_reqs;
            m_reqs.clear();
            for (const Req &r : reqs) {
                emit requestFinished(r.off, r.len, false, QStringLiteral("Upload slot taken back"));
                if (!self) return;
            }
            setState(Queued, QStringLiteral("Remotely Queued (%1)").arg(*s.rank));
        }
    }
    if (!self || !m_x) return;
    if (s.ping) m_x->send(Msg::FileRequest, FileRequestMsg().encode());
    if (s.have) {                                    // a piece that went away: those blocks are no longer outstanding
        const auto ranges = available();
        m_asked.removeIf([&](qint64 b) {
            for (const auto &r : ranges)
                if (b * kBlock >= r.first && b * kBlock < r.second) return false;
            return true;
        });
    }
    askMore();
}

void Ed3kSource::request(qint64 off, qint64 len)
{
    if (!m_slot || !m_x || len <= 0 || off < 0 || off > m_f->size - len) {
        QTimer::singleShot(0, this, [this, off, len] { emit requestFinished(off, len, false, QStringLiteral("Not ready")); });
        return;
    }
    m_reqs << Req{off, len, 0};
    setState(Busy, QStringLiteral("Transferring"));
    QTimer::singleShot(0, this, [this] {
        const QPointer<Ed3kSource> self(this);
        deliver();                                   // a block that was fetched for the request before
        if (self) askMore();
    });
}

void Ed3kSource::askMore()
{
    if (!m_slot || !m_x || m_reqs.isEmpty()) return;
    const qint64 n = blockCount(m_f->size);
    const auto ranges = available();
    BlockRequestMsg m;
    m.raw = true;                                    // never compressed: the limit and the checks count plain bytes
    for (int k = 0; k < m_reqs.size(); ++k) {
        const Req r = m_reqs[k];
        for (qint64 b = (r.off + r.done) / kBlock; b * kBlock < r.off + r.len; ++b) {
            if (m_asked.contains(b) || m_blocks.contains(b)) continue;
            bool has = false;
            for (const auto &x : ranges) has = has || (b * kBlock >= x.first && b * kBlock < x.second);
            if (!has) {
                m_reqs.removeAt(k);
                emit requestFinished(r.off, r.len, false, rangeNotAvailableError());
                return;                              // the engine asks again as it sees fit
            }
            if (n > 1 && !m_f->cv.contains(b)) {
                if (m_hashFirst < 0) {               // values of the part around this block, 1 GiB of file at once
                    m_hashFirst = b / 4096 * 4096;
                    m_hashCount = int(qMin<qint64>(4096, n - m_hashFirst));
                    HashRequestMsg h;
                    h.first = quint64(m_hashFirst);
                    h.count = quint32(m_hashCount);
                    m_x->send(Msg::HashRequest, h.encode());
                }
                continue;
            }
            if (m_asked.size() >= 16) continue;
            m_asked << b;
            m.offset << quint64(b * kBlock);
            m.length << quint64(blockLength(m_f->size, b));
        }
    }
    if (!m.offset.isEmpty()) {
        if (m_asked.size() == m.offset.size()) m_lastBytes = Node::now();
        m_x->send(Msg::BlockRequest, m.encode());
    }
}

void Ed3kSource::blockComplete()
{
    const qint64 b = qint64(m_in.offset) / kBlock;
    const QByteArray d = m_inData;
    m_in = {};
    m_inData.clear();
    m_asked.removeOne(b);
    if (!verifyBlock(m_f->root, m_f->size, b, d, m_f->cv.value(b))) {
        if (m_f->sizeProven || blockCount(m_f->size) == 1) {
            BlockMsg bad;
            bad.offset = quint64(b * kBlock);
            m_x->send(Msg::BadBlock, bad.encode());
            emit badBlock(m_peer.id);
        } else {
            m_f->cv.clear();                         // the values may belong to a false size
        }
        return fail(QStringLiteral("Sent wrong data"), true);
    }
    m_f->sizeProven = true;
    m_blocks.insert(b, d);
    const QPointer<Ed3kSource> self(this);
    deliver();
    if (self) askMore();
}

void Ed3kSource::deliver()
{
    const QPointer<Ed3kSource> self(this);
    for (int i = 0; i < m_reqs.size();) {
        Req &r = m_reqs[i];
        const qint64 at = r.off + r.done, b = at / kBlock;
        const auto it = m_blocks.constFind(b);
        if (it == m_blocks.constEnd()) { ++i; continue; }
        const QByteArray part = it->mid(at - b * kBlock, r.len - r.done);
        r.done += part.size();
        const Req now = r;
        if (now.done >= now.len) m_reqs.removeAt(i);
        emit data(at, part);
        if (!self) return;
        if (now.done >= now.len) {
            emit requestFinished(now.off, now.len, true, QString());
            if (!self) return;
            i = 0;                                   // the list may have changed meanwhile
        }
    }
    // blocks no request needs any more; two stay, requests may begin inside a block
    for (auto it = m_blocks.begin(); it != m_blocks.end() && m_blocks.size() > 2;) {
        bool needed = false;
        for (const Req &r : std::as_const(m_reqs))
            needed = needed || (it.key() * kBlock < r.off + r.len && (it.key() + 1) * kBlock > r.off + r.done);
        it = needed ? std::next(it) : m_blocks.erase(it);
    }
    if (m_reqs.isEmpty() && m_slot && m_state == Busy) setState(Ready, QStringLiteral("Ready"));
}

void Ed3kSource::cancelRequests()
{
    // no message takes a range back (12.1): what is outstanding still arrives and is kept if it is useful
    m_reqs.clear();
    if (m_slot && m_state == Busy) setState(Ready, QStringLiteral("Ready"));
}

void Ed3kSource::endStream()
{
    m_watch.stop();
    m_again.stop();
    if (m_x && m_x->stream()) {
        QuicStream *q = m_x->stream();
        QObject::disconnect(q, nullptr, this, nullptr);
        q->leave();
    }
    m_x = nullptr;
    m_asked.clear();
    m_in = {};
    m_inData.clear();
    m_hashFirst = -1;
    m_slot = m_known = false;
}

void Ed3kSource::fail(const QString &text, bool avoid)
{
    if (avoid) m_f->refused.insert(m_peer.id, Node::now() + kAvoid);
    endStream();
    const auto reqs = m_reqs;
    m_reqs.clear();
    const QPointer<Ed3kSource> self(this);
    for (const Req &r : reqs) {
        emit requestFinished(r.off, r.len, false, text);
        if (!self) return;
    }
    setState(Failed, text);
}

void Ed3kSource::close()
{
    endStream();
    m_reqs.clear();
    m_blocks.clear();
    m_state = Closed;
}

} // namespace mx::ed3k
