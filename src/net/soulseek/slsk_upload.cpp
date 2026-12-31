// SPDX-License-Identifier: GPL-3.0-or-later
#include "slsk_upload.h"
#include "slsk_plugin_impl.h"

#include "mx/settings_keys.h"
#include "mx/ui_text.h"

#include <QtCore/QRandomGenerator>
#include <QtCore/QtEndian>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QTcpSocket>

#include <algorithm>

namespace mx::slsk {

namespace {
constexpr int kMaxQueue = 500, kMaxPerUser = 100, kMaxPerHost = 150;
constexpr qint64 kWriteHigh = 256 * 1024;
constexpr int kMaxFails = 3;
}

UploadQueue::UploadQueue(SoulseekPlugin *plugin) : m_p(plugin)
{
    m_clock.start();
    m_soon.setSingleShot(true);
    connect(&m_soon, &QTimer::timeout, this, &UploadQueue::promote);
    m_retry.setSingleShot(true);
    m_retry.setTimerType(Qt::PreciseTimer);
    m_retry.setInterval(25);
    connect(&m_retry, &QTimer::timeout, this, &UploadQueue::retry);
}

UploadQueue::~UploadQueue()
{
    for (const UpPtr &u : std::as_const(m_ups)) {
        release(u);
        if (u->sock) u->sock->disconnect(this);
    }
}

int UploadQueue::slotTotal() const
{
    const mx::PluginContext &c = m_p->ctx();
    if (c.uploadSlots) return c.uploadSlots->total();
    return c.settings ? qBound(0, c.settings->i(keys::transfers::MaxUploads), 100) : 4;
}

int UploadQueue::queued() const
{
    int n = 0;
    for (const UpPtr &u : m_ups) if (u->stage == Waiting) ++n;
    return n;
}

// [share-gnut] an upload whose last byte has gone out holds no slot while it waits for the downloader to close
int UploadQueue::running() const
{
    int n = 0;
    for (const UpPtr &u : m_ups) if (u->stage != Waiting && u->stage != Ending) ++n;
    return n;
}

bool UploadQueue::slotFree() const
{
    const mx::PluginContext &c = m_p->ctx();
    return queued() == 0 && (c.uploadSlots ? c.uploadSlots->used() : running()) < slotTotal();
}

QList<mx::TransferInfo> UploadQueue::rows() const
{
    QList<mx::TransferInfo> l;
    for (const UpPtr &u : m_ups) l << u->info;
    return l;
}

bool UploadQueue::knows(const QString &user) const
{
    for (const UpPtr &u : m_ups) if (u->user == user) return true;
    return false;
}

bool UploadQueue::busyWith(const QString &user) const
{
    for (const UpPtr &u : m_ups) if (u->user == user && u->stage != Waiting) return true;
    return false;
}

UploadQueue::UpPtr UploadQueue::byId(const QString &id) const
{
    for (const UpPtr &u : m_ups) if (u->id == id) return u;
    return nullptr;
}

// ---------------------------------------------------------------- requests
bool UploadQueue::request(PeerLink *l, const QByteArray &rawPath, bool legacy)
{
    const QString user = l->user(), path = decodeText(rawPath);
    auto no = [&](const QString &why) {
        if (!legacy) m_p->reply(l, peer::UploadDenied, Writer().str(rawPath).str(why).d);
        return false;
    };
    for (const UpPtr &u : std::as_const(m_ups)) if (u->user == user && u->path == path) return true;   // asked again: keeps its place
    const ShareIndex::Entry *e = m_p->shares().find(path);
    if (!e || m_p->isIgnored(user)) return no(QStringLiteral("File not shared."));
    QList<QPair<qint64, qint64>> have;   // a file still downloading is not offered here: it would end in the middle
    if (!m_p->ctx().library || m_p->ctx().library->partialRanges(e->file.hashes, &have)) return no(QStringLiteral("File not shared."));
    int mine = 0, host = 0;
    for (const UpPtr &u : std::as_const(m_ups)) {
        if (u->user == user) ++mine;
        if (u->ip == l->peerIp()) ++host;
    }
    if (mine >= kMaxPerUser || host >= kMaxPerHost || (m_ups.size() >= kMaxQueue && !makePlace(mine))) return no(QStringLiteral("Too many files"));
    auto u = std::make_shared<Up>();
    u->id = QStringLiteral("slsk-up-%1").arg(m_next++);
    u->user = user;
    u->path = path;
    u->rawPath = rawPath;
    u->file = e->file;
    u->ip = l->peerIp();
    u->since = m_clock.elapsed();
    mx::TransferInfo &t = u->info;
    t.id = u->id;
    t.isUpload = true;
    t.name = baseName(path);
    t.size = e->file.size;
    t.hashes = e->file.hashes;
    t.networks = {mx::Net::Soulseek};
    t.added = QDateTime::currentDateTime();
    t.peer.net = mx::Net::Soulseek;
    t.peer.id = t.peer.name = user;
    mx::TransferSource ts;
    ts.net = mx::Net::Soulseek;
    ts.user = t.peer;
    ts.client = QStringLiteral("Soulseek");
    t.sources = {ts};
    m_ups << u;
    sortQueue();
    promoteSoon();
    return true;
}

// The queue is full: the user with the most files in it gives a place to somebody who has fewer.
bool UploadQueue::makePlace(int mine)
{
    QHash<QString, int> files;
    for (const UpPtr &u : std::as_const(m_ups)) if (u->stage == Waiting && u->priority <= 0 && !u->forced) ++files[u->user];
    const auto most = std::max_element(files.cbegin(), files.cend());
    if (most == files.cend() || *most <= mine + 1) return false;
    for (qsizetype i = m_ups.size() - 1; i >= 0; --i) {
        const UpPtr u = m_ups.at(i);
        if (u->user != most.key() || u->stage != Waiting || u->priority > 0 || u->forced) continue;
        tellDenied(u, QStringLiteral("Too many files"));
        end(u, mx::TransferState::Cancelled, MX_TT("The queue is full: the place went to a user with fewer files"));
        return true;
    }
    return false;
}

int UploadQueue::place(const QString &user, const QString &path) const
{
    int n = 0;
    for (const UpPtr &u : m_ups) {
        if (u->stage != Waiting) continue;
        ++n;
        if (u->user == user && u->path == path) return n;
    }
    return 0;
}

void UploadQueue::sortQueue()
{
    std::stable_sort(m_ups.begin(), m_ups.end(), [](const UpPtr &a, const UpPtr &b) { return a->priority > b->priority; });
}

// ---------------------------------------------------------------- slots
void UploadQueue::promote()
{
    if (m_promoting || !m_p->loggedIn()) return;
    m_promoting = true;
    mx::UploadSlots *pool = m_p->ctx().uploadSlots;
    const qint64 now = m_clock.elapsed();
    const int perUser = m_p->ctx().settings ? qBound(1, m_p->ctx().settings->i(keys::transfers::MaxUploadsPerUser), 100) : 1;
    for (int guard = 0; guard < 100; ++guard) {
        // the first in the queue whose user has the fewest running uploads
        UpPtr best;
        int bestRunning = 0, waiting = 0, fresh = 0;
        for (const UpPtr &u : std::as_const(m_ups)) {
            if (u->stage != Waiting || (u->notBefore > now && !u->forced)) continue;
            int run = 0;
            for (const UpPtr &o : std::as_const(m_ups)) if (o->stage != Waiting && o->stage != Ending && o->user == u->user) ++run;
            if (u->forced) { best = u; bestRunning = -1; break; }
            if (run >= perUser) continue;
            ++waiting;
            if (!mx::slowRecently(u->slowAtMs, now)) ++fresh;   // [ed2kslots-617] r2
            if (!best || (u->priority == best->priority && run < bestRunning)) { best = u; bestRunning = run; }
        }
        if (pool) pool->setWaiting(mx::Net::Soulseek, waiting, 5000, fresh);
        if (!best) break;
        const bool forced = best->forced;
        if (pool) {
            if (!forced && (slotTotal() <= 0 || pool->available(mx::Net::Soulseek) <= 0)) break;
            if (!pool->acquire(mx::Net::Soulseek, best->id, forced)) break;
        } else if (!forced && running() >= slotTotal()) {
            break;
        }
        best->slot = true;
        if (!forced) m_stallFreed.taken();   // [ed2kslots-617] r2
        best->forced = false;
        begin(best);
    }
    m_promoting = false;
}

void UploadQueue::release(const UpPtr &u)
{
    if (!u->slot) return;
    u->slot = false;
    if (m_p->ctx().uploadSlots) m_p->ctx().uploadSlots->release(u->id);
}

void UploadQueue::begin(const UpPtr &u)
{
    u->stage = Asking;
    u->asked = false;
    u->since = m_clock.elapsed();
    do { u->token = QRandomGenerator::system()->generate(); } while (u->token == 0);
    u->info.queuePosition = 0;
    report(u, mx::TransferState::Connecting, MX_TT("Connecting..."));
    m_p->withPeer(u->user, 'P', this, [this, u](PeerLink *l, const QString &why) {
        if (u->stage != Asking) return;
        if (!l) return putBack(u, MX_TT("User unavailable: %1").ours(why));
        l->send(peer::TransferRequest, Writer().u32(1).u32(u->token).str(u->rawPath).u64(quint64(u->file.size)).d);
        u->asked = true;
        u->since = m_clock.elapsed();
    });
}

void UploadQueue::answered(const QString &user, quint32 token, bool yes, const QString &why)
{
    for (const UpPtr &u : std::as_const(m_ups)) {
        if (u->stage != Asking || u->user != user || u->token != token) continue;
        const UpPtr keep = u;
        if (yes) return dial(keep);
        if (why == QLatin1String("Complete")) return end(keep, mx::TransferState::Completed, MX_TT("Finished (the user has it already)"));
        return end(keep, mx::TransferState::Cancelled, MX_TT("The user does not want it now"));
    }
}

void UploadQueue::dial(const UpPtr &u)
{
    u->stage = Dialling;
    u->since = m_clock.elapsed();
    m_p->withPeer(u->user, 'F', this, [this, u](PeerLink *l, const QString &why) {
        if (u->stage != Dialling) { if (l) l->close(); return; }
        if (!l) return putBack(u, MX_TT("User unavailable: %1").ours(why));
        QByteArray got;
        QTcpSocket *s = l->takeSocket(&got, &u->note);
        if (!s) return putBack(u, MX_TT("User unavailable"));
        s->setParent(this);
        u->sock = s;
        u->stage = Sending;
        u->since = m_clock.elapsed();
        u->offsetBytes = got;
        connect(s, &QTcpSocket::readyRead, this, [this, u] { onData(u); });
        connect(s, &QTcpSocket::bytesWritten, this, [this, u](qint64) { if (!u->throttled) pump(u); });
        connect(s, &QTcpSocket::disconnected, this, [this, u] { socketEnded(u); });
        s->write(Writer().u32(u->token).d);
        onData(u);
    });
}

// The downloader tells from which byte on; everything after that is not expected and not read.
void UploadQueue::onData(const UpPtr &u)
{
    if (!u->sock || u->stage != Sending || u->sending) return;
    u->offsetBytes += u->sock->read(8 - qMin<qsizetype>(8, u->offsetBytes.size()));
    if (u->offsetBytes.size() < 8) return;
    const quint64 off = qFromLittleEndian<quint64>(u->offsetBytes.constData());
    if (off > quint64(u->file.size)) return end(u, mx::TransferState::Error, MX_TT("The user asked for a place behind the end of the file"));
    u->sending = true;
    u->slow.reset(u->taken.taken(u->sent, u->sock->bytesToWrite() + mx::systemUnsent(u->sock)));   // [ed2kslots-617] r2; [stall-618]
    u->pos = u->start = qint64(off);
    u->startedAt = u->rateAt = m_clock.elapsed();
    u->shown.reset();   // [upspeed-618]
    m_p->noteUploadStarted(u->file, u->start);   // [share-gnut]
    report(u, mx::TransferState::Transferring, MX_TT("Uploading"));
    pump(u);
}

void UploadQueue::pump(const UpPtr &u)
{
    if (!u->sock || u->stage != Sending || !u->sending) return;
    mx::RateLimiter *lim = m_p->ctx().limiter;
    const bool exempt = lim && lim->exempt(u->sock->peerAddress());
    while (u->pos < u->file.size && u->sock->bytesToWrite() < kWriteHigh) {
        qint64 want = qMin<qint64>(64 * 1024, u->file.size - u->pos);
        const qint64 asked = want;
        if (lim && !exempt && u->throttled) return;   // [slots-615] only the one retry asks while the limit holds it back
        if (lim && !exempt) want = lim->acquireFlow(mx::RateLimiter::Up, mx::Net::Soulseek, u.get(), want);   // [limit-616] per upload
        if (want <= 0) return throttle(u);
        const QByteArray d = m_p->ctx().library ? m_p->ctx().library->read(u->file.hashes, u->pos, want) : QByteArray();
        if (d.isEmpty()) {
            tellDenied(u, QStringLiteral("File read error."));
            return end(u, mx::TransferState::Error, MX_TT("Read error"));
        }
        u->sock->write(d);
        if (lim && exempt) lim->accountExempt(mx::RateLimiter::Up, mx::Net::Soulseek, d.size(), d.size());
        else if (lim) lim->accountTraffic(mx::RateLimiter::Up, mx::Net::Soulseek, d.size(), d.size());
        u->pos += d.size();
        u->sent += d.size();
        m_p->noteUploadBytes(u->file, d.size());   // [share-gnut]
        u->rateBytes += d.size();
        u->since = m_clock.elapsed();
        if (want < asked && u->pos < u->file.size) return throttle(u);
    }
    if (u->pos >= u->file.size && u->sock->bytesToWrite() == 0) {
        u->stage = Ending;   // the downloader closes the connection when it has everything
        u->since = m_clock.elapsed();
        // [share-gnut] nothing is left to send: the slot is the next one's now, not after the close (up to 60 s)
        release(u);
        promoteSoon();
    }
}

void UploadQueue::throttle(const UpPtr &u)
{
    u->throttled = true;
    if (!m_retry.isActive()) m_retry.start();
}

void UploadQueue::retry()
{
    QList<UpPtr> held;
    for (const UpPtr &u : std::as_const(m_ups))
        if (u->throttled) held << u;
    for (const UpPtr &u : std::as_const(held)) u->throttled = false;   // held back again at its turn: throttled again
    if (held.isEmpty()) return;
    std::sort(held.begin(), held.end(), [](const UpPtr &a, const UpPtr &b) { return quintptr(a.get()) < quintptr(b.get()); });
    qsizetype first = 0;
    while (first < held.size() && quintptr(held[first].get()) <= m_lastFirst) ++first;
    if (first == held.size()) first = 0;
    m_lastFirst = quintptr(held[first].get());
    for (qsizetype i = 0; i < held.size(); ++i) pump(held[(first + i) % held.size()]);   // (one that ended: pump() returns)
}

void UploadQueue::socketEnded(const UpPtr &u)
{
    if (u->stage != Sending && u->stage != Ending) return;
    const qint64 left = u->sock ? u->sock->bytesToWrite() : 0;
    const bool whole = u->stage == Ending;   // everything had left when the downloader closed it
    if (whole) {
        const qint64 ms = qMax<qint64>(1, m_clock.elapsed() - u->startedAt);
        // the server's speed figure of this account, as every program reports it
        if (u->sent > (1 << 20)) m_p->sendServer(srv::SendUploadSpeed, Writer().u32(quint32(qMin<qint64>(u->sent * 1000 / ms, 0x7fffffff))).d);
        return end(u, mx::TransferState::Completed, MX_TT("Finished"));
    }
    u->sent = qMax<qint64>(0, u->sent - left);
    if (PeerLink *l = m_p->existingPeer(u->user)) l->send(peer::UploadFailed, Writer().str(u->rawPath).d);
    end(u, mx::TransferState::Error, MX_TT("Connection closed"));
}

// ---------------------------------------------------------------- ends
void UploadQueue::putBack(const UpPtr &u, const mx::TypedText &why)
{
    release(u);
    if (++u->fails >= kMaxFails) return end(u, mx::TransferState::Error, why);
    if (QTcpSocket *s = u->sock) {   // [share-gnut] a file connection on which the offset never came
        u->sock = nullptr;
        s->disconnect(this);
        s->abort();
        s->deleteLater();
    }
    u->throttled = false;
    u->sending = false;
    u->offsetBytes.clear();
    u->asked = false;
    u->stage = Waiting;
    u->shownRank = -1;
    u->notBefore = m_clock.elapsed() + 60000;
    promoteSoon();
}

// [ed2kslots-617] r2 mx/upload_stall.h: the downloader took too little of what waited for it (in our socket's buffer or
// the system's), and a queued download could have the slot
bool UploadQueue::stalled(const UpPtr &u, qint64 now)
{
    const qint64 left = u->sock ? u->sock->bytesToWrite() + mx::systemUnsent(u->sock) : 0;
    const bool link = onLink(u, now, left);
    if (!u->stall.sample(now, u->taken.taken(u->sent, left), u->pos < u->file.size || link, link, m_p->timing.slotStallMs)) return false;
    return slotWanted(u, now);
}

// [ed2kslots-617] r3 more waits for it than may be in flight: mx::inFlightAllowance, the one rule of every network (before:
// a fixed 32 KiB)
bool UploadQueue::onLink(const UpPtr &u, qint64 now, qint64 left)
{
    mx::RateLimiter *lim = m_p->ctx().limiter;
    const qint64 share = lim && u->sock && !lim->exempt(u->sock->peerAddress()) ? lim->flowShareBps(mx::RateLimiter::Up, mx::Net::Soulseek, u.get()) : 0;
    return left > mx::inFlightAllowance(share, u->takenRate.sample(now, u->taken.taken(u->sent, left)));
}

QList<std::pair<qint64, qint64>> UploadQueue::linkBooking() const
{
    QList<std::pair<qint64, qint64>> l;
    for (const UpPtr &u : m_ups)
        if (u->stage == Sending && u->sending) l.append({u->stall.sampledMs(), u->stall.linkTotalMs()});
    return l;
}

// queued files of other users that may start now (as promote() picks), or with the shared slots downloads of another
// network that wait; in *fresh those of them the slow rule did not give back lately. Not one of the same user: it would
// wait behind the same slow line
int UploadQueue::queuedWanting(const UpPtr &u, qint64 now, int *fresh)
{
    const int perUser = m_p->ctx().settings ? qBound(1, m_p->ctx().settings->i(keys::transfers::MaxUploadsPerUser), 100) : 1;
    int waiting = 0;
    *fresh = 0;
    for (const UpPtr &o : std::as_const(m_ups)) {
        if (o->stage != Waiting || o->user == u->user || (o->notBefore > now && !o->forced)) continue;
        int run = 0;
        for (const UpPtr &x : std::as_const(m_ups)) if (x->stage != Waiting && x->stage != Ending && x->user == o->user) ++run;
        if (!o->forced && run >= perUser) continue;
        ++waiting;
        if (!mx::slowRecently(o->slowAtMs, now)) ++*fresh;
    }
    if (mx::UploadSlots *pool = m_p->ctx().uploadSlots)
        for (int n = 0; n <= int(mx::LastNet); ++n)
            if (mx::Net(n) != mx::Net::Soulseek) {
                waiting += pool->waiting(mx::Net(n));
                *fresh += pool->freshWaiting(mx::Net(n));
            }
    return waiting;
}

// one could have the slot, and not one a slot given back a moment ago waits for already
bool UploadQueue::slotWanted(const UpPtr &u, qint64 now)
{
    int fresh = 0;
    return queuedWanting(u, now, &fresh) > m_stallFreed.pending(now, 5000);
}

// [ed2kslots-617] r2 the slow rule (mx/upload_stall.h): under a tenth of its part of the limit over the window, mostly for
// the link (not a peer the limit does not hold: no part), one slot a minute, one of those that could have it not given
// back so lately
bool UploadQueue::slow(const UpPtr &u, qint64 now)
{
    mx::RateLimiter *lim = m_p->ctx().limiter;
    const qint64 left = u->sock ? u->sock->bytesToWrite() + mx::systemUnsent(u->sock) : 0;
    const qint64 part = lim && u->sock && !lim->exempt(u->sock->peerAddress()) ? lim->evenPartBps(mx::RateLimiter::Up) : 0;
    if (!u->slow.sample(now, u->taken.taken(u->sent, left), part, onLink(u, now, left), mx::slowTimes().windowMs)) return false;
    if (!m_slowGap.due(now)) return false;
    int fresh = 0;
    const int waiting = queuedWanting(u, now, &fresh);
    return fresh > 0 && waiting > m_stallFreed.pending(now, 5000);
}

// Back to the end of the queue (its priority's part of it), no slot before its hold. The downloader is told the upload
// failed (as when the file connection ends early: the programs then ask for the file again, and it keeps the place it
// has), the file connection is closed with what waits in it; when its turn comes it is asked again whether the file may
// come and names the byte it has got to
void UploadQueue::stallBack(const UpPtr &u, qint64 now, bool slowRule)
{
    const qint64 left = u->sock ? u->sock->bytesToWrite() + mx::systemUnsent(u->sock) : 0;
    // [ed2kslots-617] r2 the slow rule: no strike, its fixed hold (a longer one of a stall stays)
    const qint64 hold = slowRule ? qMax(mx::slowTimes().holdMs, u->notBefore - now) : u->strikes.next(now, m_p->timing.slotStallHoldMs);
    if (slowRule) {
        u->slowAtMs = now;
        m_slowGap.released(now);
    }
    m_stallFreed.freed(now);
    // what waits in the buffers goes with the connection (below): it never left. Off the row's count and off the traffic
    // counted for Soulseek (not given back to the limit: it was charged when written)
    const qint64 dropped = qMin(left, u->sent);
    if (dropped > 0)
        if (mx::RateLimiter *lim = m_p->ctx().limiter) lim->unaccount(mx::RateLimiter::Up, mx::Net::Soulseek, dropped, dropped);
    if (slowRule) m_p->noteUploadSlow(u->slow.takenBps(), u->slow.partBps(), u->slow.spanMs(), hold);
    else m_p->noteUploadStalled(u->file, u->stall.takenInWindow(u->taken.taken(u->sent, left)), u->stall.windowMs(now), hold);
    release(u);
    if (PeerLink *l = m_p->existingPeer(u->user)) l->send(peer::UploadFailed, Writer().str(u->rawPath).d);
    if (QTcpSocket *s = u->sock) {
        u->sock = nullptr;
        s->disconnect(this);
        s->abort();
        s->deleteLater();
    }
    u->sent -= dropped;
    u->stall.reset();
    u->throttled = false;
    u->sending = false;
    u->offsetBytes.clear();
    u->asked = false;
    u->stage = Waiting;
    u->shownRank = -1;
    u->rate = 0;
    u->shown.reset();   // [upspeed-618]
    u->notBefore = now + hold;
    m_ups.removeOne(u);
    m_ups << u;
    sortQueue();
    promoteSoon();
}

void UploadQueue::end(const UpPtr &u, mx::TransferState st, const mx::TypedText &text)
{
    if (!m_ups.removeOne(u)) return;
    u->stage = Ending;
    u->throttled = false;
    release(u);
    if (QTcpSocket *s = u->sock) {
        u->sock = nullptr;
        s->disconnect(this);
        if (s->state() == QAbstractSocket::ConnectedState) s->disconnectFromHost();
        s->deleteLater();
    }
    u->info.completed = QDateTime::currentDateTime();
    u->rate = 0;
    u->shown.reset();   // [upspeed-618]
    if (u->sending)   // [share-gnut] one line for every upload that sent bytes, no user and no name in it
        m_p->noteUploadEnded(u->file, st == mx::TransferState::Completed, text.english(), u->sent, m_clock.elapsed() - u->startedAt);
    report(u, st, text);
    m_p->reportUploadFinished(u->id);
    promoteSoon();
}

void UploadQueue::tellDenied(const UpPtr &u, const QString &why)
{
    if (PeerLink *l = m_p->existingPeer(u->user)) l->send(peer::UploadDenied, Writer().str(u->rawPath).str(why).d);
}

void UploadQueue::cancel(const QString &id)
{
    if (const UpPtr u = byId(id)) {
        // told in any case: who hears nothing asks again, and the file would be back in the queue
        m_p->withPeer(u->user, 'P', this, [path = u->rawPath](PeerLink *l, const QString &) {
            if (l) l->send(peer::UploadDenied, Writer().str(path).str(QStringLiteral("Cancelled")).d);
        });
        end(u, mx::TransferState::Cancelled, MX_TT("Cancelled"));
    }
}

bool UploadQueue::startNow(const QString &id)
{
    const UpPtr u = byId(id);
    if (!u) return false;
    if (u->stage == Waiting) {
        u->forced = true;
        promote();
    }
    return true;
}

bool UploadQueue::setPriority(const QString &id, int priority)
{
    const UpPtr u = byId(id);
    if (!u) return false;
    u->priority = qBound(-1, priority, 1);
    sortQueue();
    return true;
}

void UploadQueue::dropRefused()
{
    const auto ups = m_ups;
    for (const UpPtr &u : ups) {
        // the file on the disk counts, not the name it has for the others: that can change with a new folder
        const ShareIndex::Entry *e = m_p->shares().findFile(u->file.path);
        if (e && e->file.size == u->file.size && !m_p->isIgnored(u->user) && !m_p->goneNow(u->file.path)) continue;
        tellDenied(u, QStringLiteral("File not shared."));
        // [net-611] still shared, only its folder is switched off for Soulseek
        mx::LibraryAccess *lib = m_p->ctx().library;
        end(u, mx::TransferState::Error, lib && lib->offHere(u->file.hashes) ? MX_TT("Stopped: its folder is switched off for this network")
                                                                             : MX_TT("Stopped: the file is no longer shared"));
    }
}

QPair<int, int> UploadQueue::serverLost()
{
    int going = 0;
    for (const UpPtr &u : std::as_const(m_ups)) {
        if (u->stage == Sending || u->stage == Ending) { ++going; continue; }
        if (u->stage == Waiting) continue;
        release(u);          // asked or dialled over links that close now: asked again after the login
        u->stage = Waiting;
        u->asked = false;
        u->shownRank = -1;
        u->notBefore = 0;
    }
    if (m_p->ctx().uploadSlots) m_p->ctx().uploadSlots->setWaiting(mx::Net::Soulseek, 0, 1000);   // none is started while away
    return {going, queued()};
}

void UploadQueue::wentOffline()
{
    const auto ups = m_ups;
    for (const UpPtr &u : ups) end(u, mx::TransferState::Error, MX_TT("Not logged in to Soulseek"));
    if (m_p->ctx().uploadSlots) m_p->ctx().uploadSlots->setWaiting(mx::Net::Soulseek, 0, 1000);
}

void UploadQueue::tick()
{
    const qint64 now = m_clock.elapsed();
    const auto ups = m_ups;
    for (const UpPtr &u : ups) {
        if (!m_ups.contains(u)) continue;
        // [share-gnut] a slot that moves nothing is given back: the answer to "may the file come?" and the
        // downloader's first 8 bytes on the file connection come at once from a program that still wants the
        // file (timing.slotAnswerMs). Connecting is bounded by timing.peerTimeoutMs. [ed2kslots-617] r2 A downloader
        // that takes too little of what waits for it goes back to the queue when a queued download could have the slot
        // (stalled(); before, one that took no byte for a minute lost its slot also with nobody waiting, and one that
        // took a few bytes now and then kept it)
        const auto &t = m_p->timing;
        if (u->stage == Asking && now - u->since > (u->asked ? t.slotAnswerMs : 60000)) putBack(u, MX_TT("The user did not answer"));
        else if (u->stage == Dialling && now - u->since > 60000) putBack(u, MX_TT("The user did not answer"));
        else if (u->stage == Sending && !u->sending && now - u->since > t.slotAnswerMs) putBack(u, MX_TT("The user did not answer"));
        else if (u->stage == Ending && now - u->since > 60000) end(u, mx::TransferState::Completed, MX_TT("Finished"));
        else if (u->stage == Sending && u->sending && stalled(u, now)) stallBack(u, now, false);
        else if (u->stage == Sending && u->sending && slow(u, now)) stallBack(u, now, true);   // [ed2kslots-617] r2
        else if (u->stage == Sending && u->sending) {
            if (now > u->rateAt) u->rate = int(u->rateBytes * 1000 / (now - u->rateAt));
            // [upspeed-618] the Speed column: all written to the file connection less what waits in our socket and, as far
            // as the system tells, in its queue, over about 5 s; a meter of its own beside the rules' (u->taken)
            if (u->sock) u->shown.sample(now, u->sent, u->sock->bytesToWrite() + mx::systemUnsent(u->sock), quintptr(u->sock.data()));
            u->rateAt = now;
            u->rateBytes = 0;
            report(u, mx::TransferState::Transferring, MX_TT("Uploading"));
        }
    }
    promote();
    reportQueue();   // once a second: every place behind a removed one changes
}

// ---------------------------------------------------------------- rows
void UploadQueue::report(const UpPtr &u, mx::TransferState st, const mx::TypedText &text)
{
    mx::TransferInfo &t = u->info;
    t.state = st;
    t.statusText = text;
    t.done = u->sent;
    t.rateUpBps = u->rate;
    t.shownUpBps = st == mx::TransferState::Transferring && u->sending ? u->shown.rowBps() : 0;   // [upspeed-618]
    t.priority = u->priority;
    if (!t.sources.isEmpty()) {
        t.sources[0].bytes = u->sent;
        t.sources[0].rateBps = u->rate;
        t.sources[0].statusText = text;
    }
    m_p->reportUpload(t);
}

void UploadQueue::reportQueue()
{
    const int total = queued();
    int n = 0;
    const auto ups = m_ups;
    for (const UpPtr &u : ups) {
        if (u->stage != Waiting) continue;
        ++n;
        if (u->shownRank == n) continue;
        u->shownRank = n;
        u->info.queuePosition = n;
        report(u, mx::TransferState::Queued, MX_TT("Queued (%1 of %2)").num(n).num(total));
    }
}

} // namespace mx::slsk
