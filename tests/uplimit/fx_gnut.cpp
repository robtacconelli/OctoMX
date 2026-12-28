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

bool internetSegmentsWork()
{
#ifdef Q_OS_WIN
    return false;
#else
    // [upwin-617] MX_UPLIMIT_UNTOLD: as under Wine (Windows code on Linux sockets, TCP_MAXSEG refused: WSAENOPROTOOPT):
    // the loopback's own segments, and the system's buffers grow to megabytes in front of a downloader that reads slowly
    static const bool asWine = qEnvironmentVariableIsSet("MX_UPLIMIT_UNTOLD");
    return !asWine;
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
    bool head = false;
    QByteArray hdr, request;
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
    // early: [ed2kslots-617] r2 a slow one's small receive buffer from the connection's first segment on (set after the
    // connection, a window opened at the loopback's 64 KiB segments first never opened again for a reader that took less),
    // and segments of an internet line (1400 bytes: on the loopback's 64 KiB its window opened again once in 16 KiB, and
    // a trickle of 1 KiB/s moved nothing for 20 s at a time)
    bool open(quint16 uploaderPort, const QByteArray &sha1, qint64 size, const DownOpts &o, bool early = false)
    {
        port = uploaderPort;
        slowBps = o.slowBps;
        stopReadAfterMs = o.stopReadAfterMs;
        request = "GET /uri-res/N2R?urn:sha1:" + mx::hash::toBase32(sha1).toLatin1() + " HTTP/1.1\r\nHost: 127.0.0.1\r\nUser-Agent: limit-test/1.0\r\n"
                  "Range: bytes=0-" + QByteArray::number(size - 1) + "\r\n\r\n";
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
                allowance = qMin(allowance + slowBps / 20, slowBps / 10);
                take();
            });
            slowTick.start(50);
        }
        if (stopReadAfterMs >= 0) {   // 128 KiB: above the loopback's segment size, the window opens again when read
            sock.setReadBufferSize(4096);
            sock.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 131072);
            connect(&phase, &QTimer::timeout, this, [this] { paused = since.isValid() && since.elapsed() >= stopReadAfterMs; });
            phase.start(20);
        }
        sock.connectToHost(QHostAddress::LocalHost, port);
        if (!sock.waitForConnected(5000)) return false;
        if (slowBps > 0) sock.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 16384);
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
        if (slowBps > 0 && head) {
            const qint64 n = qMin<qint64>(allowance, sock.bytesAvailable());
            if (n <= 0) return;
            b = sock.read(n);
            allowance -= n;
        } else {
            b = sock.readAll();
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
        if (!downs.back()->open(p->listenPort(), f.hashes.sha1, size, o, stallWindowMs > 0)) return nullptr;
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
