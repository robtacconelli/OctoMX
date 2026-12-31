// SPDX-License-Identifier: GPL-3.0-or-later
#include "ed2k_connection.h"
#include "ed2k_io.h"
#include "ed2k_util.h"

#include "mx/net_policy.h"
#include "mx/plugin.h"
#include "mx/ui_text.h"
#include "mx/upload_stall.h"

#include <QtNetwork/QHostAddress>

#include <algorithm>

namespace mx::ed2k {

static constexpr qint64 kMaxDataQueue = 3 * 1024 * 1024;
static constexpr qint64 kMaxSocketBacklog = 256 * 1024;
// [ed2kslots-617] under the upload limit no more than a quarter of a second of the upload's part of the limit waits in
// our socket's own buffer (Qt's, above the system's), from this up to kMaxSocketBacklog: the system's send buffer
// keeps the line busy, ours only holds what the peer has not taken. With 256 KiB there a peer that stops reading held
// 260 KiB (the "unsent" of the upload line) charged to the limit, and all of it came at once when it read again
static constexpr qint64 kLimitedBacklog = 64 * 1024;

Ed2kConnection::Ed2kConnection(QObject *parent) : QObject(parent)
{
    m_sock = new QTcpSocket(this);
    init();
}

Ed2kConnection::Ed2kConnection(QTcpSocket *accepted, QObject *parent) : QObject(parent)
{
    m_sock = accepted;
    m_sock->setParent(this);
    m_incoming = true;
    m_state = Open;
    m_peerIpCached = ipFromHostOrder(m_sock->peerAddress().toIPv4Address());
    m_peerPort = m_sock->peerPort();
    init();
    m_activity.start();
    m_received.start();   // [kad-616] r4
}

Ed2kConnection::~Ed2kConnection()
{
    if (m_sock) {
        m_sock->disconnect(this);
        m_sock->abort();
    }
}

void Ed2kConnection::init()
{
    m_sock->setReadBufferSize(256 * 1024);
    m_sock->setSocketOption(QAbstractSocket::KeepAliveOption, 1);
    // [wine-2] while the read retry waits for the limiter, the retry reads, not every readyRead: a read of
    // the few bytes refilled meanwhile made room in the full read buffer, the socket took that much more
    // from the system and said readyRead again (thousands of tiny reads a second)
    connect(m_sock, &QTcpSocket::readyRead, this, [this] { if (!m_readRetry.isActive()) onReadyRead(); });
    connect(m_sock, &QTcpSocket::bytesWritten, this, &Ed2kConnection::onBytesWritten);
    connect(m_sock, &QTcpSocket::errorOccurred, this, &Ed2kConnection::onSocketError);
    connect(m_sock, &QTcpSocket::disconnected, this, [this] {
        if (!readTail()) return;
        finish(MX_TR("connection closed by peer"));
    });
    connect(m_sock, &QTcpSocket::connected, this, [this] {
        m_state = Open;
        m_activity.start();
        m_received.start();   // [kad-616] r4
        // through a proxy the socket may not know the address (a server by host name): keep ours
        if (const quint32 ip = ipFromHostOrder(m_sock->peerAddress().toIPv4Address())) m_peerIpCached = ip;
        flushCryptOutput();
        emit connected();
    });
    m_tick.setInterval(2000);
    connect(&m_tick, &QTimer::timeout, this, &Ed2kConnection::onTick);
    m_tick.start();
    m_pumpRetry.setSingleShot(true);
    m_pumpRetry.setInterval(40);
    connect(&m_pumpRetry, &QTimer::timeout, this, &Ed2kConnection::pump);
    m_readRetry.setSingleShot(true);
    m_readRetry.setInterval(50);
    connect(&m_readRetry, &QTimer::timeout, this, &Ed2kConnection::onReadyRead);
}

void Ed2kConnection::setMaxPacket(quint32 maxPacket) { m_parser = PacketParser(maxPacket, maxPacket * 2); }

void Ed2kConnection::useClientObfuscation(const QByteArray &target) { m_crypt.startClient(target, 128); }
void Ed2kConnection::useServerObfuscation() { m_crypt.startServer(); }
void Ed2kConnection::useIncomingDetection(const QByteArray &ourHash, bool require)
{
    m_crypt.startIncoming(ourHash, require, 128);
}

namespace {
bool g_foldLoopback = false;   // [iss-14] tests only, set before any connection
}

void Ed2kConnection::foldLoopbackForTests(bool on) { g_foldLoopback = on; }

void Ed2kConnection::connectTo(quint32 ip, quint16 port)
{
    m_state = Connecting;
    m_peerIpCached = ip;
    m_peerPort = port;
    m_connectClock.start();
    QString why;   // [net-2] through the proxy or bound to the chosen adapter, else not at all
    if (!mx::netpolicy::prepareTcp(m_sock, m_policy, &why)) { finish(MX_TR("not connected: %1").arg(programText(why))); return; }
    if (!mx::netpolicy::allowedTcp(m_policy, QHostAddress(ipToHostOrder(ip)).toString())) {   // [iss-11] tests: this computer only
        finish(MX_TR("not connected: not this computer (MX_LOOPBACK_ONLY)"));
        return;
    }
    const QHostAddress to(ipToHostOrder(ip));
    m_sock->connectToHost(g_foldLoopback && to.isLoopback() ? QHostAddress(QHostAddress::LocalHost) : to, port);
}

void Ed2kConnection::connectToHost(const QString &host, quint16 port)
{
    m_state = Connecting;
    m_peerPort = port;
    m_connectClock.start();
    QString why;
    if (!mx::netpolicy::prepareTcp(m_sock, m_policy, &why)) { finish(MX_TR("not connected: %1").arg(programText(why))); return; }
    if (!mx::netpolicy::allowedTcp(m_policy, host)) {   // [iss-11] tests: this computer only, no name looked up
        finish(MX_TR("not connected: not this computer (MX_LOOPBACK_ONLY)"));
        return;
    }
    // a SOCKS5 proxy that resolves names gets the name (no lookup here)
    m_sock->connectToHost(host, port, QIODevice::ReadWrite, QAbstractSocket::IPv4Protocol);
}

quint32 Ed2kConnection::peerIp() const { return m_peerIpCached; }
QString Ed2kConnection::peerAddress() const { return QStringLiteral("%1:%2").arg(ipToString(m_peerIpCached)).arg(m_peerPort); }

void Ed2kConnection::flushCryptOutput()
{
    if (!m_sock || m_sock->state() != QAbstractSocket::ConnectedState) return;
    if (m_crypt.hasOutput()) {
        const QByteArray o = m_crypt.takeOutput();
        m_bytesOut += o.size();
        noteControl(o.size());
        m_sock->write(o);
    }
    meterOut(0);
}

void Ed2kConnection::meterOut(qint64 payloadBytes)
{
    mx::RateLimiter *m = m_meter ? m_meter : m_limiter;
    const qint64 wire = m_bytesOut - m_bytesOutMetered;
    m_bytesOutMetered = m_bytesOut;
    if (!m || (wire <= 0 && payloadBytes <= 0)) return;
    // [bw-1] LAN peer; [bw-2] the server connection (no limiter, only a meter): search, not a transfer
    if (exemptPeer() || !m_limiter) m->accountExempt(mx::RateLimiter::Up, mx::Net::ED2K, wire, payloadBytes);
    else m->accountTraffic(mx::RateLimiter::Up, mx::Net::ED2K, wire, payloadBytes);
}

bool Ed2kConnection::exemptPeer() const
{
    // [bw-1] LAN peers are exempt from the limits unless bandwidth/limitLan (asked each time: the
    // setting applies at once)
    mx::RateLimiter *m = m_meter ? m_meter : m_limiter;
    return m && m_sock && m_state == Open && m->exempt(m_sock->peerAddress());
}

void Ed2kConnection::writeWire(const QByteArray &plain, qint64 payloadBytes)
{
    if (m_state == Closed) return;
    const QByteArray w = m_crypt.send(plain);
    if (m_sock->state() == QAbstractSocket::ConnectedState) {
        flushCryptOutput();
        if (!w.isEmpty()) {
            m_bytesOut += w.size();
            if (payloadBytes <= 0) noteControl(w.size());
            m_sock->write(w);
        }
    } else if (!w.isEmpty()) {
        // not connected yet and not obfuscating: hold in crypt-less pending by writing later
        // (QTcpSocket buffers writes issued while connecting)
        m_bytesOut += w.size();
        if (payloadBytes <= 0) noteControl(w.size());
        m_sock->write(w);
    }
    meterOut(payloadBytes);
}

void Ed2kConnection::sendPacket(quint8 proto, quint8 opcode, const QByteArray &payload, bool allowPacked)
{
    if (m_state == Closed) return;
    sendRaw(allowPacked ? encodePacketMaybePacked(proto, opcode, payload) : encodePacket(proto, opcode, payload));
}

void Ed2kConnection::sendRaw(const QByteArray &framed)
{
    if (m_state == Closed) return;
    if (m_sock->bytesToWrite() > 4 * 1024 * 1024) { close(MX_TR("send buffer overflow")); return; }
    writeWire(framed);
}

void Ed2kConnection::queueData(const QByteArray &framed, qint64 payloadBytes)
{
    if (m_state == Closed) return;
    if (m_dataQueued + framed.size() > kMaxDataQueue) { close(MX_TR("data queue overflow")); return; }
    m_dataQ.enqueue({framed, payloadBytes});
    m_dataQueued += framed.size();
    pump();
}

void Ed2kConnection::clearDataQueue()
{
    m_dataQ.clear();
    m_dataQueued = 0;
}

qint64 Ed2kConnection::systemUnsent() const
{
    // [ed2kslots-617] the bytes in the system's send queue (not sent, or sent and not acknowledged): as much as the
    // system tells (mx::systemUnsent: on Windows those not acknowledged only, nothing before Windows 10 1703)
    const qint64 told = mx::systemUnsent(m_sock);
    if (!mx::systemTellsNothing()) return told;
    // [upwin-617] where it tells nothing: once all the peer asked for was handed to the system, all handed since its
    // last request, until it asks again. A downloader asks again once blocks it asked for arrived (eMule as the second
    // of three ends, aMule as each ends, aMule among themselves once all ended, one at a time near a file's end), never
    // before one ended: while any of what it asked is still ours to send (to read, queued here, in our socket buffer)
    // nothing waits for it, however long a block takes at its part of the limit. Before, all the system took counted
    // as taken: its buffers took the 3 blocks a client had asked for (540 KiB; under Wine, Linux's grow to megabytes),
    // nothing waited, and neither the stall rule nor the slow rule saw a client that stopped reading or read 1.5 KiB/s
    if (m_moreAsked || !m_dataQ.isEmpty() || socketBacklog() > 0) return told;
    return qMax(told, m_bytesOut - m_receiptOut);
}

void Ed2kConnection::requestReceived()
{
    m_receiptOut = m_bytesOut - socketBacklog();
}

qint64 Ed2kConnection::unsentKnown() const
{
    return socketBacklog() + mx::systemUnsent(m_sock);
}

void Ed2kConnection::noteControl(qint64 bytes)
{
    if (bytes <= 0) return;
    m_controlOut += bytes;
    if (!m_controlRuns.isEmpty() && m_controlRuns.last().end == m_bytesOut - bytes) {   // right after the one before
        m_controlRuns.last().end = m_bytesOut;
        m_controlRuns.last().bytes += bytes;
        return;
    }
    // a peer that takes nothing while we send it requests: the two oldest become one (its bytes counted as further on
    // than they are, by what came between them), the list stays small
    if (m_controlRuns.size() >= 256) {
        m_controlRuns[1].bytes += m_controlRuns.at(0).bytes;
        m_controlRuns.removeFirst();
    }
    m_controlRuns.append({m_bytesOut, bytes});
}

qint64 Ed2kConnection::dataUnsentKnown() const
{
    const qint64 unsent = unsentKnown();
    const qint64 taken = m_bytesOut - unsent;   // where on the wire the peer has taken to
    while (!m_controlRuns.isEmpty() && m_controlRuns.constFirst().end <= taken) m_controlRuns.removeFirst();
    qint64 control = 0;   // of the other packets, what is still in front of the peer
    for (const ControlRun &r : std::as_const(m_controlRuns)) control += qMin(r.bytes, r.end - taken);
    return qMax<qint64>(0, unsent - control);
}

qint64 Ed2kConnection::bytesTaken() const
{
    // [upwin-617] as far as the system tells (unsentKnown()): where it tells nothing, what a peer owes a request for
    // waits for it (unsentBytes(): the stall rule's data that waits) and still counts as taken, so that the measure
    // never goes back. Taken back at each request, it started the slow rule's window again every time: a peer slower
    // than its part that asked more often than the window was never judged. [stall-618] The highest figure so far
    // (mx::TakenMeter): on Windows the system tells only what is in flight, and written less that goes back by up to a
    // window every round trip
    return m_taken.taken(m_bytesOut, unsentKnown());
}

qint64 Ed2kConnection::unsentBytes() const
{
    return socketBacklog() + systemUnsent();
}

qint64 Ed2kConnection::flowShare() const
{
    return m_limiter && !exemptPeer() ? m_limiter->flowShareBps(mx::RateLimiter::Up, mx::Net::ED2K, this) : 0;
}

// [ed2kslots-617] r2 what may wait for the peer in the system's queue while it takes all it gets: sent and not
// acknowledged yet, its part of the limit (or with no limit what it took in the last second) times the round trip.
// Half a second of that, at least mx::kStallInFlight: with 32 KiB a healthy upload at 300 KiB/s on a round trip of 200
// to 600 ms (60 to 180 KiB unacknowledged) was booked to the socket in the upload line
qint64 Ed2kConnection::inFlightAllowance() const
{
    return mx::inFlightAllowance(flowShare(), m_takenBps);   // [ed2kslots-617] r3 the one rule of every network
}

void Ed2kConnection::refreshUpWait()
{
    // [ed2kslots-617] r2 what the peer took in the last second (inFlightAllowance())
    const qint64 taken = bytesTaken();
    if (m_takenClock.isValid()) {
        const qint64 ms = m_takenClock.restart();
        // [ed2kslots-617] r3 after a gap of the clock (mx::sampleGap): not known
        if (ms > mx::kSampleGapMs) m_takenBps = 0;
        else if (ms > 0) m_takenBps = qMax<qint64>(0, taken - m_takenLast) * 1000 / ms;
    } else {
        m_takenClock.start();
    }
    m_takenLast = taken;
    // [ed2kslots-617] r3 the wait so far booked now, once a second while it uploads: a gap of the clock (the computer
    // slept, the program stood still) lies between two of these and is booked to nothing (bookUpWait())
    bookUpWait();
    // [ed2kslots-617] nothing of ours queued but what was sent still waits for the peer: the peer, not a request of it.
    // Asked once a second (UploadManager::tick): the system's queue empties without telling
    if (m_state != Open || !m_dataQ.isEmpty()) return;
    const bool waiting = unsentBytes() > inFlightAllowance();
    if (m_upWait == UpWait::Data && waiting) upWait(UpWait::Socket);
    else if (m_upWait == UpWait::Socket && !waiting) upWait(UpWait::Data);
}

void Ed2kConnection::pump()
{
    if (m_state != Open || !m_crypt.ready()) return;
    // [ed2kslots-617] our socket buffer reached its cap: nothing more until the peer took what waits in it. Before, a
    // packet was added whenever 10 KiB had gone (a peer that reads 1 KiB/s asked the limiter every 10 s, was refused
    // while the others took the tokens, and was counted as wanting its part of the limit for 300 ms after each refusal:
    // the "part 300" of a slot that moved 5 KiB/s); now it asks again for a batch, and takes it
    if (m_socketFull) {
        if (m_sock->bytesToWrite() > 0) {
            if (!m_dataQ.isEmpty()) upWait(UpWait::Socket);
            return;
        }
        m_socketFull = false;
    }
    const int limit = m_limiter && !exemptPeer() ? m_limiter->limitBps(mx::RateLimiter::Up) : 0;
    // [ed2kslots-617] r2 the system's send buffer is left to the system (its autotuning): set, it was capped at
    // net.core.wmem_max on Linux (212992 by default) and no longer grown, and one upload on a round trip of 200 ms
    // stayed at 1 to 2 MiB/s, also after the limit was gone. A peer that stops reading has at most the blocks it asked
    // for outstanding (eMule: 3 of 180 KiB), and a system does not grow the buffer before a peer at zero window
    const qint64 cap = limit > 0 ? qBound<qint64>(kLimitedBacklog, flowShare() / 4, kMaxSocketBacklog) : kMaxSocketBacklog;
    // [i69b-618] held back by the limit while more than the client takes at once still waits for it (Qt's buffer, the
    // system's queue): it waits for its client, not for the limit. A client that takes 15 to 50 KiB/s has its socket
    // refilled in batches, and the limit's refusals of each batch were booked as waits for the limit (31 to 67 % in
    // the upload lines of a loopback replay of issue 69 on 6.17, where its client read all the while)
    const auto heldWait = [this] { return unsentBytes() > inFlightAllowance() ? UpWait::Socket : UpWait::Limit; };
    while (!m_dataQ.isEmpty()) {
        if (m_sock->bytesToWrite() >= cap) {
            m_socketFull = true;
            break;
        }
        const qint64 need = m_dataQ.head().first.size();
        if (m_limiter && m_upCredit < need && !exemptPeer()) {
            // [slots-615] while the limit holds the data back only the pacer's retry asks again: a write done, a packet
            // read or more data queued asked at once, in the same order every time, before the others' retries
            if (m_upHeld) { upWait(heldWait()); break; }
            // [limit-616] per upload: the limit is shared among the uploads, not the networks
            m_upCredit += m_limiter->acquireFlow(mx::RateLimiter::Up, mx::Net::ED2K, this, need - m_upCredit);
            if (m_upCredit < need) {
                upWait(heldWait());
                if (m_pacer) {   // [slots-615] the plugin's one retry, in turns with the other held connections
                    m_upHeld = true;
                    m_pacer->hold(this);
                } else if (!m_pumpRetry.isActive()) {
                    m_pumpRetry.start();   // limiter is empty: try again shortly
                }
                break;
            }
        }
        auto item = m_dataQ.dequeue();
        m_dataQueued -= item.first.size();
        if (m_limiter) m_upCredit = qMax<qint64>(0, m_upCredit - need);
        writeWire(item.first, item.second);   // [glue-3] accounted (wire + payload) in writeWire
        m_activity.restart();
        emit dataSent(item.second);
        if (m_state == Closed) return;
    }
    // [ed2kslots-617] what the data waits for now. Before, a socket that filled up after the limit had held the data
    // back stayed booked to the limit (the credit short of the next packet, or still held for the pacer's retry) as long
    // as it stayed full: every slot of the #69 log that moved 0 to 50 KiB in 10 s with 260 KiB unsent read "waited for
    // the limit 100 %, the socket 0 %"
    if (m_socketFull) upWait(UpWait::Socket);
    else if (m_dataQ.isEmpty()) upWait(unsentBytes() > inFlightAllowance() ? UpWait::Socket : UpWait::Data);
}

void Ed2kConnection::pumpHeld()
{
    m_upHeld = false;
    pump();
}

void Ed2kConnection::upWait(UpWait w)
{
    if (w == m_upWait) return;
    bookUpWait();
    m_upWait = w;
}

// [ed2kslots-617] r3 the time since the last booking goes to what the data waited for, unless it is a gap of the clock
// (over mx::kSampleGapMs: the uploads book once a second, refreshUpWait()): nothing is known of a gap, and booked to the
// socket it read as a client that took nothing for minutes after the computer slept
void Ed2kConnection::bookUpWait()
{
    if (!m_upWaitSince.isValid()) {
        m_upWaitSince.start();
        return;
    }
    const qint64 ms = m_upWaitSince.restart();
    if (ms > mx::kSampleGapMs) return;
    if (m_upWait == UpWait::Limit) m_upWaits.limitMs += ms;
    else if (m_upWait == UpWait::Socket) m_upWaits.socketMs += ms;
    else if (m_upWait == UpWait::Data) m_upWaits.dataMs += ms;
}

Ed2kConnection::UpWaits Ed2kConnection::upWaits() const
{
    UpWaits w = m_upWaits;
    qint64 ms = m_upWaitSince.isValid() ? m_upWaitSince.elapsed() : 0;   // the wait going on now, so far
    if (ms > mx::kSampleGapMs) ms = 0;   // [ed2kslots-617] r3 a gap (bookUpWait())
    if (m_upWait == UpWait::Limit) w.limitMs += ms;
    else if (m_upWait == UpWait::Socket) w.socketMs += ms;
    else if (m_upWait == UpWait::Data) w.dataMs += ms;
    return w;
}

UploadPacer::UploadPacer(QObject *parent) : QObject(parent)
{
    m_retry.setSingleShot(true);
    m_retry.setTimerType(Qt::PreciseTimer);
    m_retry.setInterval(40);
    connect(&m_retry, &QTimer::timeout, this, &UploadPacer::retry);
}

void UploadPacer::hold(Ed2kConnection *c)
{
    if (!m_held.contains(c)) m_held << c;
    if (!m_retry.isActive()) m_retry.start();
}

void UploadPacer::retry()
{
    QList<QPointer<Ed2kConnection>> held;
    for (const QPointer<Ed2kConnection> &c : std::as_const(m_held))
        if (c) held << c;
    m_held.clear();   // who is held back again at its turn holds again (and starts the next retry)
    if (held.isEmpty()) return;
    std::sort(held.begin(), held.end(), [](const QPointer<Ed2kConnection> &a, const QPointer<Ed2kConnection> &b) {
        return quintptr(a.data()) < quintptr(b.data());
    });
    qsizetype first = 0;
    while (first < held.size() && quintptr(held[first].data()) <= m_lastFirst) ++first;
    if (first == held.size()) first = 0;
    m_lastFirst = quintptr(held[first].data());
    for (qsizetype i = 0; i < held.size(); ++i)
        if (const QPointer<Ed2kConnection> &c = held[(first + i) % held.size()]) c->pumpHeld();
}

void Ed2kConnection::onBytesWritten(qint64)
{
    if (!m_dataQ.isEmpty()) pump();
    else if (m_sock->bytesToWrite() == 0) m_socketFull = false;   // [ed2kslots-617]
}

void Ed2kConnection::onReadyRead()
{
    if (m_state == Closed || !m_sock) return;
    QPointer<Ed2kConnection> self(this);
    qint64 avail = m_sock->bytesAvailable();
    if (avail <= 0) return;
    qint64 grant = avail;
    const bool exempt = exemptPeer();   // [bw-1]
    if (m_limiter && !exempt && !m_readTail) {
        grant = m_limiter->acquireFor(mx::RateLimiter::Down, mx::Net::ED2K, avail);
        if (grant <= 0) { m_readRetry.start(); return; }
    }
    const QByteArray raw = m_sock->read(grant);
    mx::RateLimiter *meter = m_meter ? m_meter : m_limiter;   // [glue-3] wire bytes; payload below
    if (meter && (exempt || !m_limiter)) meter->accountExempt(mx::RateLimiter::Down, mx::Net::ED2K, raw.size(), 0);   // [bw-2] server: exempt
    else if (meter) meter->accountTraffic(mx::RateLimiter::Down, mx::Net::ED2K, raw.size(), 0);
    m_bytesIn += raw.size();
    m_activity.restart();
    m_received.restart();   // [kad-616] r4
    const QByteArray plain = m_crypt.receive(raw);
    if (m_crypt.failed()) { close(MX_TR("obfuscation: %1").arg(programText(m_crypt.error()))); return; }
    flushCryptOutput();
    if (!m_dataQ.isEmpty()) pump();
    if (!plain.isEmpty()) m_parser.feed(plain);
    Packet p;
    while (self && m_state != Closed && m_parser.next(&p)) {
        if (meter) {   // [glue-3] file data part of what was accounted above (header: hash + offsets)
            qint64 head = -1;
            if (p.proto == 0xE3 && p.opcode == 0x46) head = 24;          // OP_SENDINGPART
            else if (p.proto == 0xC5 && p.opcode == 0xA2) head = 32;     // OP_SENDINGPART_I64
            else if (p.proto == 0xC5 && p.opcode == 0x40) head = 24;     // OP_COMPRESSEDPART
            else if (p.proto == 0xC5 && p.opcode == 0xA1) head = 28;     // OP_COMPRESSEDPART_I64
            if (head >= 0 && p.payload.size() > head && m_limiter)
                meter->accountTraffic(mx::RateLimiter::Down, mx::Net::ED2K, 0, p.payload.size() - head);
        }
        emit packetReceived(p);
    }
    if (!self || m_state == Closed) return;
    if (m_parser.error()) { close(MX_TR("protocol error: %1").arg(programText(m_parser.errorString()))); return; }
    if (m_sock->bytesAvailable() > 0) m_readRetry.start();
}

void Ed2kConnection::onSocketError()
{
    if (m_state == Closed) return;
    if (!readTail()) return;
    finish(m_sock->errorString());
}

bool Ed2kConnection::readTail()
{
    // [wine-2] what the peer sent before it closed is already here (a limited read leaves it in the
    // socket's buffer): it is read and handled before the connection is finished, at once, since it has
    // come over the wire already; false when a handler closed or deleted us meanwhile
    if (m_state != Open || !m_sock || m_sock->bytesAvailable() <= 0) return m_state != Closed;
    QPointer<Ed2kConnection> self(this);
    m_readTail = true;
    onReadyRead();
    if (!self) return false;
    m_readTail = false;
    return m_state != Closed;
}

void Ed2kConnection::onTick()
{
    if (m_state == Connecting && m_connectClock.isValid() && m_connectClock.elapsed() > m_connectTimeoutMs) {
        close(MX_TR("connect timeout"));
        return;
    }
    if (m_state == Open && m_idleTimeoutMs > 0 && m_activity.isValid() && m_activity.elapsed() > m_idleTimeoutMs) {
        close(MX_TR("idle timeout"));
        return;
    }
    if (m_state == Open && !m_dataQ.isEmpty()) pump();
}

void Ed2kConnection::close(const QString &reason)
{
    if (m_state == Closed) return;
    finish(reason, /*graceful=*/true);
}

void Ed2kConnection::finish(const QString &reason, bool graceful)
{
    if (m_state == Closed) return;
    m_state = Closed;
    m_tick.stop();
    m_readRetry.stop();
    m_pumpRetry.stop();
    clearDataQueue();
    if (m_sock) {
        m_sock->disconnect(this);
        if (graceful && m_sock->state() == QAbstractSocket::ConnectedState) {
            // let already written control packets (e.g. OP_OUTOFPARTREQS) drain; the socket is
            // detached so it can outlive us for a few seconds
            QTcpSocket *s = m_sock;
            m_sock = nullptr;
            s->setParent(nullptr);
            connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
            QTimer::singleShot(5000, s, [s] { s->abort(); s->deleteLater(); });
            s->disconnectFromHost();
        } else {
            m_sock->abort();
        }
    }
    if (!m_closeEmitted) {
        m_closeEmitted = true;
        // queued so that handlers may safely delete us
        QMetaObject::invokeMethod(this, [this, reason] { emit closed(reason); }, Qt::QueuedConnection);
    }
}

} // namespace mx::ed2k
