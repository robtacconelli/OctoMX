// SPDX-License-Identifier: GPL-3.0-or-later
// [limit-616] Gnutella: the plugin as uploader, downloaders that ask for the whole file in one HTTP request
#include "uplimit_fixture.h"

#include "gnut_plugin_impl.h"
#include "mx/upload_stall.h"
#include "mxhash/encoding.h"
#include "../gnutella/test_support.h"

#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QTimer>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QTest>

#include <vector>

#ifdef Q_OS_WIN
#include <winsock2.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <cerrno>
#endif

namespace uplimit {

qint64 kernelUnread(qintptr fd)
{
    if (fd < 0) return 0;
#ifdef Q_OS_WIN
    u_long n = 0;
    return ioctlsocket(SOCKET(fd), FIONREAD, &n) == 0 ? qint64(n) : 0;
#else
    int n = 0;
    return ::ioctl(int(fd), FIONREAD, &n) == 0 ? qint64(n) : 0;
#endif
}

QString socketFacts(qintptr fd)
{
    if (fd < 0) return QStringLiteral("no socket");
    int rcv = -1, snd = -1;
#ifdef Q_OS_WIN
    int len = int(sizeof rcv);
    ::getsockopt(SOCKET(fd), SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char *>(&rcv), &len);
    len = int(sizeof snd);
    ::getsockopt(SOCKET(fd), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<char *>(&snd), &len);
    return QStringLiteral("rcvbuf %1, sndbuf %2").arg(rcv).arg(snd);
#else
    int mss = -1;
    socklen_t len = sizeof mss;
    ::getsockopt(int(fd), IPPROTO_TCP, TCP_MAXSEG, &mss, &len);
    len = sizeof rcv;
    ::getsockopt(int(fd), SOL_SOCKET, SO_RCVBUF, &rcv, &len);
    len = sizeof snd;
    ::getsockopt(int(fd), SOL_SOCKET, SO_SNDBUF, &snd, &len);
    return QStringLiteral("mss %1, rcvbuf %2, sndbuf %3").arg(mss).arg(rcv).arg(snd);
#endif
}

qint64 systemNread(qintptr fd)
{
#if defined(Q_OS_MACOS) && defined(SO_NREAD)
    int n = 0;
    socklen_t len = sizeof n;
    return fd >= 0 && ::getsockopt(int(fd), SOL_SOCKET, SO_NREAD, &n, &len) == 0 ? qint64(n) : -1;
#else
    Q_UNUSED(fd)
    return -1;
#endif
}

// [mac-617] ------------------------------------------------------------------ one look at a download's connection
namespace {
int intOption(qintptr fd, int level, int name)
{
    if (fd < 0) return -1;
    int v = -1;
#ifdef Q_OS_WIN
    int len = int(sizeof v);
    return ::getsockopt(SOCKET(fd), level, name, reinterpret_cast<char *>(&v), &len) == 0 ? v : -1;
#else
    socklen_t len = sizeof v;
    return ::getsockopt(int(fd), level, name, &v, &len) == 0 ? v : -1;
#endif
}

int segmentSize(qintptr fd)
{
#ifdef Q_OS_WIN
    Q_UNUSED(fd)
    return -1;
#else
    return intOption(fd, IPPROTO_TCP, TCP_MAXSEG);
#endif
}

// macOS: the send window, segment size and send buffer bytes, or the receive window, of a connection (-1 elsewhere)
void connectionInfo(qintptr fd, qint64 *sndWnd, qint64 *maxSeg, qint64 *sndBytes, qint64 *rcvWnd)
{
#if defined(Q_OS_MACOS) && defined(TCP_CONNECTION_INFO)
    tcp_connection_info i{};
    socklen_t len = sizeof i;
    if (fd >= 0 && ::getsockopt(int(fd), IPPROTO_TCP, TCP_CONNECTION_INFO, &i, &len) == 0) {
        if (sndWnd) *sndWnd = qint64(i.tcpi_snd_wnd);
        if (maxSeg) *maxSeg = qint64(i.tcpi_maxseg);
        if (sndBytes) *sndBytes = qint64(i.tcpi_snd_sbbytes);
        if (rcvWnd) *rcvWnd = qint64(i.tcpi_rcv_wnd);
    }
#else
    Q_UNUSED(fd) Q_UNUSED(sndWnd) Q_UNUSED(maxSeg) Q_UNUSED(sndBytes) Q_UNUSED(rcvWnd)
#endif
}
} // namespace

QAbstractSocket *Side::uploaderSocket(Down *d)
{
    QObject *root = uploaderRoot();
    QAbstractSocket *r = d ? d->readerSocket() : nullptr;
    if (!root || !r || r->state() != QAbstractSocket::ConnectedState) return nullptr;
    for (QTcpSocket *x : root->findChildren<QTcpSocket *>())
        if (x->state() == QAbstractSocket::ConnectedState && x->localPort() == r->peerPort() && x->peerPort() == r->localPort()) return x;
    return nullptr;
}

WireSample sampleWire(Side *side, Down *d, qint64 at)
{
    WireSample w;
    w.at = at;
    if (QAbstractSocket *up = side->uploaderSocket(d)) {
        w.backlog = up->bytesToWrite();
        w.told = mx::systemUnsent(up);
        connectionInfo(up->socketDescriptor(), &w.sndWnd, &w.sndMss, &w.sndBytes, nullptr);
    }
    side->uploaderCounts(d, &w.handed, &w.taken);
    w.read = d->wireRead() >= 0 ? d->wireRead() : d->got();
    if (QAbstractSocket *r = d->readerSocket(); r && r->state() == QAbstractSocket::ConnectedState) {
        const qintptr fd = r->socketDescriptor();
        w.avail = r->bytesAvailable();
        w.kernel = kernelUnread(fd);
        w.nread = systemNread(fd);
        w.rcvbuf = intOption(fd, SOL_SOCKET, SO_RCVBUF);
        w.mss = segmentSize(fd);
        connectionInfo(fd, nullptr, nullptr, nullptr, &w.rcvWnd);
    }
    return w;
}

WireWatch::WireWatch(Side *side, Down *d, int ms, const QElapsedTimer *clock) : m_side(side), m_down(d), m_clock(clock)
{
    m_own.start();
    m_tick.setTimerType(Qt::PreciseTimer);
    connect(&m_tick, &QTimer::timeout, this, [this] {
        samples.append(sampleWire(m_side, m_down, m_clock ? m_clock->elapsed() : m_own.elapsed()));
    });
    m_tick.start(ms);
}

QString WireWatch::summary() const
{
    qint64 rcvbuf = -1, kernel = -1, mss = -1, rcvWnd = -1, sndWnd = -1, worst = 0, worstAt = -1, lasting = 0, lastingAt = -1;
    QList<std::pair<qint64, qint64>> offs;   // (at, taken - what reached the downloader)
    for (const WireSample &w : samples) {
        rcvbuf = qMax(rcvbuf, w.rcvbuf);
        kernel = qMax(kernel, w.kernel);
        rcvWnd = qMax(rcvWnd, w.rcvWnd);
        sndWnd = qMax(sndWnd, w.sndWnd);
        if (w.mss > 0) mss = w.mss;
        // what the uploader counts as taken against what reached the downloader (read, Qt's buffer, the system's queue)
        if (w.taken >= 0 && w.avail >= 0 && w.kernel >= 0) offs.append({w.at, w.taken - (w.read + w.avail + w.kernel)});
    }
    for (int i = 0; i < offs.size(); ++i) {
        if (i == 0 || qAbs(offs.at(i).second) > qAbs(worst)) {
            worst = offs.at(i).second;
            worstAt = offs.at(i).first;
        }
        // a difference that lasts three samples in a row (one that is gone at the next sample is data the downloader
        // has and has not acknowledged yet: a delayed ACK), the smallest of the three
        if (i + 2 < offs.size()) {
            const qint64 a = offs.at(i).second, b = offs.at(i + 1).second, c = offs.at(i + 2).second;
            if ((a > 0) == (b > 0) && (b > 0) == (c > 0)) {
                const qint64 least = qAbs(a) < qAbs(b) ? (qAbs(a) < qAbs(c) ? a : c) : (qAbs(b) < qAbs(c) ? b : c);
                if (qAbs(least) > qAbs(lasting)) {
                    lasting = least;
                    lastingAt = offs.at(i).first;
                }
            }
        }
    }
    const qint64 segment = mss > 0 ? mss : 16384, bound = 2 * segment + 4096;
    const QString verdict = offs.isEmpty() ? QStringLiteral("taken not known here")
                            : qAbs(lasting) <= bound ? QStringLiteral("the product's measure of taken is right (no difference above two "
                                                                      "segments lasted three samples)")
                            : lasting < 0 ? QStringLiteral("taken short for three samples and more: the system's figure (SO_NWRITE / "
                                                           "SIOCOUTQ) was too high, a PRODUCT finding")
                                          : QStringLiteral("taken above what reached the downloader for three samples and more: the "
                                                           "system's figure was too low, a PRODUCT finding");
    return QStringLiteral("%1 samples; the downloader's receive buffer (SO_RCVBUF) at most %2, its receive queue (FIONREAD) at most %3, "
                          "TCP_MAXSEG read back %4 (its set after the connection: %5), receive window at most %6, the uploader's send "
                          "window at most %7; taken against what reached the downloader (%8 samples): at worst %9 bytes at %10 s, "
                          "lasting %11 bytes at %12 s: %13")
        .arg(samples.size()).arg(rcvbuf).arg(kernel).arg(mss)
        .arg(m_down->segmentsErrno < 0 ? QStringLiteral("not tried") : m_down->segmentsErrno == 0 ? QStringLiteral("taken")
                                                                      : QStringLiteral("errno %1").arg(m_down->segmentsErrno))
        .arg(rcvWnd).arg(sndWnd).arg(offs.size()).arg(worst).arg(double(worstAt) / 1000, 0, 'f', 1)
        .arg(lasting).arg(double(lastingAt) / 1000, 0, 'f', 1).arg(verdict);
}

void WireWatch::print(const char *tag) const
{
    qInfo("%s wire (at: handed/Qt's buffer/told/taken/send window|read/Qt's buffer/FIONREAD/SO_RCVBUF/TCP_MAXSEG/receive window):", tag);
    QStringList l;
    for (const WireSample &w : samples) {
        l << QStringLiteral("%1:%2/%3/%4/%5/%6|%7/%8/%9/%10/%11/%12")
                 .arg(double(w.at) / 1000, 0, 'f', 2).arg(w.handed).arg(w.backlog).arg(w.told).arg(w.taken).arg(w.sndWnd)
                 .arg(w.read).arg(w.avail).arg(w.kernel).arg(w.rcvbuf).arg(w.mss).arg(w.rcvWnd);
        if (l.size() == 6) {
            qInfo("%s wire: %s", tag, qPrintable(l.join(QLatin1Char(' '))));
            l.clear();
        }
    }
    if (!l.isEmpty()) qInfo("%s wire: %s", tag, qPrintable(l.join(QLatin1Char(' '))));
}

int internetSegmentsConnected(QAbstractSocket &s)
{
#ifdef Q_OS_MACOS
    if (qEnvironmentVariableIsSet("MX_UPLIMIT_UNTOLD") || s.socketDescriptor() < 0) return -1;
    const int mss = 1400;
    return ::setsockopt(int(s.socketDescriptor()), IPPROTO_TCP, TCP_MAXSEG, &mss, sizeof mss) == 0 ? 0 : errno;
#else
    Q_UNUSED(s)
    return -1;
#endif
}

void receiveBufferForAccepted(qintptr listeningFd, int bytes)
{
#ifdef Q_OS_MACOS
    if (listeningFd >= 0) ::setsockopt(int(listeningFd), SOL_SOCKET, SO_RCVBUF, &bytes, sizeof bytes);
#else
    Q_UNUSED(listeningFd)
    Q_UNUSED(bytes)
#endif
}

QString loopbackTooCoarse()
{
#ifdef Q_OS_MACOS
    // [mac-617] the segments of both ends of a loopback connection nobody set: lo0's MTU less the headers (16332 with
    // macOS's 16384, 1448 with 1500, the workflow's set-up). A set on the reader's end changes only what it sends (macOS
    // takes TCP_MAXSEG only after the connection), so the uploader keeps the loopback's segment; one above the reader's
    // window (16 KiB) is not sent until the window reaches a whole segment or the persist timer (5 s) runs out: the
    // reader then gets a window every 5 s, not its rate (Mac run 7: 5.5 KiB/s for 15). Measured once
    static const QString why = [] {
        QTcpServer srv;
        QTcpSocket rx;
        if (!srv.listen(QHostAddress::LocalHost)) return QString();
        rx.connectToHost(srv.serverAddress(), srv.serverPort());
        if (!rx.waitForConnected(5000) || !srv.waitForNewConnection(5000)) return QString();
        QTcpSocket *tx = srv.nextPendingConnection();
        const int connecting = segmentSize(rx.socketDescriptor()), accepting = tx ? segmentSize(tx->socketDescriptor()) : -1;
        qInfo("UPLIMIT loopback segments: the connecting end %d, the accepting end %d bytes (1448 with lo0's MTU at 1500)", connecting, accepting);
        delete tx;
        if (connecting <= 1500 && accepting <= 1500) return QString();
        return QStringLiteral("the loopback's segments are %1 and %2 bytes, above the slow readers' window of 16 KiB: macOS sends "
                              "such a reader a window every 5 s (persist timer), not its rate; lo0's MTU was not set to 1500 "
                              "(the workflow's Test machine set-up)").arg(connecting).arg(accepting);
    }();
    return why;
#else
    return QString();
#endif
}

bool internetSegmentsWork()
{
#ifdef Q_OS_WIN
    return false;
#else
    // [upwin-617] MX_UPLIMIT_UNTOLD: as under Wine (Windows code on Linux sockets, TCP_MAXSEG refused: WSAENOPROTOOPT):
    // the loopback's own segments, and the system's buffers grow to megabytes in front of a downloader that reads slowly
    static const bool asWine = qEnvironmentVariableIsSet("MX_UPLIMIT_UNTOLD");
#ifdef Q_OS_MACOS
    // [mac-617] only when the set after the connection (internetSegmentsConnected) is taken: asked once, on a connection
    // of its own, and read back; and only when the uploader's end has internet segments too (loopbackTooCoarse)
    static const bool taken = [] {
        if (asWine) return false;
        QTcpServer srv;
        QTcpSocket rx;
        if (!srv.listen(QHostAddress::LocalHost)) return false;
        rx.connectToHost(srv.serverAddress(), srv.serverPort());
        if (!rx.waitForConnected(5000) || !srv.waitForNewConnection(5000)) return false;
        if (internetSegmentsConnected(rx) != 0) return false;
        int mss = -1;
        socklen_t len = sizeof mss;
        const bool ok = ::getsockopt(int(rx.socketDescriptor()), IPPROTO_TCP, TCP_MAXSEG, &mss, &len) == 0 && mss > 1000 && mss <= 1400;
        qInfo("UPLIMIT internet segments after the connection: TCP_MAXSEG read back %d (%s)", mss, ok ? "taken" : "not taken");
        return ok;
    }();
    return taken && loopbackTooCoarse().isEmpty();
#else
    return !asWine;
#endif
#endif
}

void internetSegments(QAbstractSocket &s)
{
#ifndef Q_OS_WIN
    if (!internetSegmentsWork()) return;
    const int mss = 1400;
    ::setsockopt(int(s.socketDescriptor()), IPPROTO_TCP, TCP_MAXSEG, &mss, sizeof mss);
#else
    Q_UNUSED(s)
#endif
}

qint64 systemHoldsForAStoppedReader(int receiveBuffer)
{
    QTcpServer srv;
    if (!srv.listen(QHostAddress::LocalHost)) return -1;
    QTcpSocket rx;
    rx.setReadBufferSize(4096);   // as the fakes' readers: Qt reads no more for it, the system holds the rest
    rx.bind(QHostAddress::LocalHost, 0);
    rx.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, receiveBuffer);
    internetSegments(rx);
    rx.connectToHost(srv.serverAddress(), srv.serverPort());
    if (!rx.waitForConnected(5000) || !srv.waitForNewConnection(5000)) return -1;
    internetSegmentsConnected(rx);   // [mac-617]
    QTcpSocket *tx = srv.nextPendingConnection();
    // [upwin-617] written as the uploaders write (packets of some KiB, our socket buffer kept small): a stream socket of
    // Windows takes one send() whole while its buffer has any room (Wine queues the rest of a short write as Windows
    // would), so one write of megabytes would go to the system whole and measure nothing of its buffer
    const qint64 total = 32 * 1024 * 1024, piece = 16 * 1024;
    qint64 written = 0, last = -1;
    QElapsedTimer still;
    still.start();
    for (QElapsedTimer t; !t.isValid() || t.elapsed() < 15000;) {
        if (!t.isValid()) t.start();
        while (written < total && tx->bytesToWrite() < 4 * piece) written += tx->write(QByteArray(piece, 'x'));
        QTest::qWait(50);
        if (written - tx->bytesToWrite() != last) {
            last = written - tx->bytesToWrite();
            still.restart();
        } else if (still.elapsed() >= 1000) {
            break;
        }
    }
    const qint64 reached = rx.bytesAvailable() + kernelUnread(rx.socketDescriptor());
    const qint64 held = written - tx->bytesToWrite() - reached;
    delete tx;
    return qMax<qint64>(0, held);
}

void learnWhetherSystemTells()
{
    QTcpServer srv;
    if (!srv.listen(QHostAddress::LocalHost)) return;
    QTcpSocket rx;
    rx.connectToHost(srv.serverAddress(), srv.serverPort());
    if (!rx.waitForConnected(5000) || !srv.waitForNewConnection(5000)) return;
    std::unique_ptr<QTcpSocket> tx(srv.nextPendingConnection());
    mx::systemUnsent(tx.get());
}

namespace {

class HttpDown : public QObject, public Down {
public:
    QTcpSocket sock;
    qint64 received = 0, slowBps = 0, allowance = 0;
    QElapsedTimer slowClock;   // [mac-618] since the last tick of slowTick
    bool head = false;
    QByteArray hdr, request;
    QByteArray nextRequest;   // [stall-618] r2 DownOpts::firstFileBytes: asked once all of the first answer came
    qint64 firstLeft = 0, firstBps = 0;   //    its bytes still to come, the rate it is read at
    QTimer slowTick;
    // [ed2kslots-617] r2 the answers it had (a 503 "Queued" is asked again after its Retry-After, on the same
    // connection, as the programs poll), the last status, whether the uploader closed the connection, and the ms after
    // its first data at which it stops reading (its connection stays open, its socket's buffers fill)
    int status = 0, queuedAnswers = 0;
    bool closedByPeer = false, paused = false;
    qint64 stopReadAfterMs = -1;
    QElapsedTimer since;
    QTimer phase, poll;
    quint16 port = 0;
    qint64 got() override { return received; }
    qint64 unread() override { return sock.bytesAvailable() + kernelUnread(sock.socketDescriptor()); }
    QAbstractSocket *readerSocket() override { return &sock; }   // [mac-617]
    // early: [ed2kslots-617] r2 a slow one's small receive buffer from the connection's first segment on (set after the
    // connection, a window opened at the loopback's 64 KiB segments first never opened again for a reader that took less),
    // and segments of an internet line (1400 bytes: on the loopback's 64 KiB its window opened again once in 16 KiB, and
    // a trickle of 1 KiB/s moved nothing for 20 s at a time)
    static QByteArray get(const QByteArray &sha1, qint64 bytes)
    {
        return "GET /uri-res/N2R?urn:sha1:" + mx::hash::toBase32(sha1).toLatin1() + " HTTP/1.1\r\nHost: 127.0.0.1\r\nUser-Agent: limit-test/1.0\r\n"
               "Range: bytes=0-" + QByteArray::number(bytes - 1) + "\r\n\r\n";
    }
    bool open(quint16 uploaderPort, const QByteArray &sha1, qint64 size, const DownOpts &o, bool early = false, const QByteArray &nextSha1 = {})
    {
        port = uploaderPort;
        slowBps = o.slowBps;
        stopReadAfterMs = o.stopReadAfterMs;
        request = get(sha1, o.firstFileBytes > 0 ? o.firstFileBytes : size);
        if (o.firstFileBytes > 0 && !nextSha1.isEmpty()) {   // [stall-618] r2
            firstLeft = o.firstFileBytes;
            firstBps = o.firstFileBps;
            nextRequest = get(nextSha1, size);
        }
        if (o.exempt && !sock.bind(exemptAddress(), 0)) return false;
        if (early && slowBps > 0 && !o.exempt) {
            if (!sock.bind(QHostAddress::LocalHost, 0)) return false;
            sock.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 16384);
            internetSegments(sock);
        }
        connect(&sock, &QTcpSocket::readyRead, this, &HttpDown::take);
        connect(&sock, &QTcpSocket::disconnected, this, [this] { closedByPeer = true; });
        poll.setSingleShot(true);
        connect(&poll, &QTimer::timeout, this, [this] { if (sock.state() == QAbstractSocket::ConnectedState) sock.write(request); });
        if (slowBps > 0) {
            sock.setReadBufferSize(4096);
            connect(&slowTick, &QTimer::timeout, this, [this] {
                const qint64 bps = firstLeft > 0 ? firstBps : slowBps;   // [stall-618] r2
                // [mac-618] by the time since the last tick, as fx_ed2k.cpp since [mac-617] (was bps / 20 a tick): on the arm64
                // Mac runner a reader of 3 KiB/s read 2.0 to 2.1
                allowance = qMin(allowance + bps * slowClock.restart() / 1000, bps / 10);
                take();
            });
            slowTick.setTimerType(Qt::PreciseTimer);
            slowClock.start();
            slowTick.start(50);
        }
        if (stopReadAfterMs >= 0) {   // 128 KiB: above the loopback's segment size, the window opens again when read
            sock.setReadBufferSize(4096);
            // [mac-617] bound first: Qt has no socket before, and the size set then never reached the system
            if (!o.exempt && sock.state() == QAbstractSocket::UnconnectedState && !sock.bind(QHostAddress::LocalHost, 0)) return false;
            sock.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 131072);
            connect(&phase, &QTimer::timeout, this, [this] { paused = since.isValid() && since.elapsed() >= stopReadAfterMs; });
            phase.start(20);
        }
        sock.connectToHost(QHostAddress::LocalHost, port);
        if (!sock.waitForConnected(5000)) return false;
        if (slowBps > 0) sock.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 16384);
        if (slowBps > 0 || stopReadAfterMs >= 0) segmentsErrno = internetSegmentsConnected(sock);   // [mac-617] before its request
        sock.write(request);
        return true;
    }
    // [ed2kslots-617] r2 a new connection and the same request (it reads all now); the status of the answer
    int askAgain()
    {
        sock.abort();
        phase.stop();
        paused = false;
        stopReadAfterMs = -1;
        sock.setReadBufferSize(0);
        head = false;
        hdr.clear();
        status = 0;
        closedByPeer = false;
        sock.connectToHost(QHostAddress::LocalHost, port);
        if (!sock.waitForConnected(5000)) return -1;
        sock.write(request);
        return QTest::qWaitFor([&] { return status != 0; }, 5000) ? status : -1;
    }
    void take()
    {
        if (paused) return;
        QByteArray b;
        if (slowBps > 0 && head && (firstLeft <= 0 || firstBps > 0)) {
            const qint64 n = qMin<qint64>(allowance, sock.bytesAvailable());
            if (n <= 0) return;
            b = sock.read(n);
            allowance -= n;
        } else {
            b = sock.readAll();
        }
        if (head && firstLeft > 0) {   // [stall-618] r2 the first file: all of it, then the next on this connection
            received += b.size();
            firstLeft -= b.size();
            if (firstLeft <= 0) {
                head = false;
                firstLeft = 0;
                request = nextRequest;
                sock.write(request);
            }
            return;
        }
        if (head) { received += b.size(); return; }
        hdr += b;
        const int e = int(hdr.indexOf("\r\n\r\n"));
        if (e < 0) return;
        status = hdr.mid(9, 3).toInt();   // "HTTP/1.1 503 ..."
        if (status == 503) {   // queued: no body; asked again after Retry-After
            ++queuedAnswers;
            int retry = 1;
            for (const QByteArray &l : hdr.left(e).split('\n'))
                if (l.toLower().startsWith("retry-after:")) retry = qMax(1, l.mid(12).trimmed().toInt());
            hdr.remove(0, e + 4);
            poll.start(retry * 1000);
            return;
        }
        head = true;
        if (!since.isValid()) since.start();
        received += hdr.size() - e - 4;
        hdr.clear();
    }
};

class GnutSide : public Side {
public:
    ~GnutSide() override
    {
        downs.clear();
        if (p) {
            p->stop();
            delete p;
        }
    }
    const char *name() const override { return "Gnutella"; }
    mx::Settings *settings() override { return &s; }
    bool start(mx::RateLimiter *lim, const QString &dir, int nSlots) override
    {
        s.setValue(QStringLiteral("gnutella/enabled"), true);
        s.setValue(QStringLiteral("gnutella/port"), 0);
        s.setValue(QStringLiteral("gnutella/bootstrapHosts"), QStringList{QStringLiteral("127.0.0.1:1")});
        s.setValue(QStringLiteral("gnutella/autoBootstrap"), false);
        s.setValue(QStringLiteral("gnutella/uploadSlots"), nSlots);
        s.setValue(QStringLiteral("connection/firewalled"), QStringLiteral("open"));
        size = (stallWindowMs > 0 ? 16 : 48) * 1024 * 1024;   // [ed2kslots-617] r2 six files in the stall rows
        const QString path = dir + QStringLiteral("/share/g.bin");
        if (!gnuttest::writeFile(path, gnuttest::makeTestData(size, 41))) return false;
        file = lib.addFile(path);
        files = {file};
        // [ed2kslots-617] r2 the rows of the stall rule: a file of its own for each download. Gnutella's queue knows a
        // download by its address and file, and the test's downloads all come from 127.0.0.1
        for (int i = 1; stallWindowMs > 0 && i < 6; ++i) {
            const QString more = dir + QStringLiteral("/share/g%1.bin").arg(i);
            if (!gnuttest::writeFile(more, gnuttest::makeTestData(size, 41 + i))) return false;
            files << lib.addFile(more);
        }
        p = new mx::gnut::GnutellaPlugin;
        mx::PluginContext ctx = gnuttest::makeContext(&s, &lib, lim, dir + QStringLiteral("/profile"));
        if (pool) {   // [limit-616] r2 the shared slots
            s.setValue(QStringLiteral("gnutella/uploadSlots"), 0);
            ctx.uploadSlots = pool;
        }
        p->init(ctx);
        if (stallWindowMs > 0) {   // [ed2kslots-617] r2
            p->timing.stallMs = stallWindowMs;
            p->timing.stallHoldMs = stallHoldMs;
            s.setValue(QStringLiteral("gnutella/uploadQueuePollSec"), 1);   // queued downloads ask again every second
        }
        clock.start();
        QObject::connect(p, &mx::NetworkPlugin::logMessage, p, [this](const QString &t) {
            log.append({qint64(clock.elapsed()), t});
            if (onLog) onLog(t);
        });
        p->start();
        p->setSharedFiles(files);
        return QTest::qWaitFor([&] { return p->listenPort() != 0; }, 5000);
    }
    void stallTimes(qint64 windowMs, qint64 holdMs) override
    {
        stallWindowMs = windowMs;
        stallHoldMs = holdMs;
    }
    int askAgain(Down *d) override
    {
        for (const auto &x : downs) if (x.get() == d) return x->askAgain();
        return -1;
    }
    QObject *uploaderRoot() override { return p; }   // [mac-617]
    QList<std::pair<qint64, qint64>> linkBooking() override   // [ed2kslots-617] r3
    {
        QList<std::pair<qint64, qint64>> l;
        for (const mx::gnut::UploadSession *u : p->findChildren<mx::gnut::UploadSession *>())
            if (u->transferring()) l.append({u->stallWatch().sampledMs(), u->stallWatch().linkTotalMs()});
        return l;
    }
    Down *add(const DownOpts &o) override
    {
        downs.push_back(std::make_unique<HttpDown>());
        const mx::SharedFile &f = files.at(qsizetype(downs.size() - 1) % files.size());
        // [stall-618] r2 DownOpts::firstFileBytes: the next file is the last one (no other download of the row asks it)
        if (!downs.back()->open(p->listenPort(), f.hashes.sha1, size, o, stallWindowMs > 0, files.constLast().hashes.sha1)) return nullptr;
        return downs.back().get();
    }

    gnuttest::MemSettings s;
    gnuttest::FileLibrary lib;
    mx::gnut::GnutellaPlugin *p = nullptr;
    mx::SharedFile file;
    QList<mx::SharedFile> files;
    qint64 size = 0;
    std::vector<std::unique_ptr<HttpDown>> downs;
    QElapsedTimer clock;
    qint64 stallWindowMs = 0, stallHoldMs = 0;
};

} // namespace

std::unique_ptr<Side> makeGnutella() { return std::make_unique<GnutSide>(); }

} // namespace uplimit
