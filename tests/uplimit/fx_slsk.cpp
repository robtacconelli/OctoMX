// SPDX-License-Identifier: GPL-3.0-or-later
// [limit-616] Soulseek: the plugin as uploader (logged in at the fake server of tests/soulseek), downloaders that say
// only what a Soulseek program says (as Taker of tests/soulseek/tst_soulseek_share.cpp)
#include "uplimit_fixture.h"

#include "../soulseek/soulseek_node.h"
#include "slsk_upload.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QTimer>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

#include <vector>

using namespace slsktest;
namespace k = mx::keys;

namespace uplimit {
namespace {

const QString kName = QStringLiteral("Big Buck Bunny 720p.mkv");

// logged in at the fake server (no connection of its own there), it connects to the uploader, queues the file and
// takes the file connection the uploader makes to its port
class Taker : public Down {
public:
    struct In {
        FrameReader r;
        QByteArray raw;
        char type = 0;
    };
    QString name;
    QTcpSocket p;
    QTcpServer fl;
    QHash<QTcpSocket *, In> in;
    QList<QTcpSocket *> accepted;
    QPointer<QTcpSocket> f;
    bool tokenRead = false, ok = false;
    qint64 size = 0, received = 0, slowBps = 0, allowance = 0;
    QTimer slowTick;
    QElapsedTimer slowClock;   // [mac-618] since the last tick of slowTick
    // [ed2kslots-617] r2 the ms after its first data at which it stops reading the file connection (it stays open)
    qint64 stopReadAfterMs = -1;
    QElapsedTimer since;
    QTimer phase;
    bool paused = false;

    Taker(const QString &who, FakeServer &srv, quint16 uploaderPort, qint64 slow, qint64 stopAfter = -1)
        : name(who), slowBps(slow), stopReadAfterMs(stopAfter)
    {
        if (!fl.listen(QHostAddress::LocalHost, 0)) return;
        // [mac-617] macOS: the receive buffer of its file connection from the first segment on (set on the accepted
        // socket, as below, macOS grew it to hundreds of KiB); nothing elsewhere
        if (slowBps > 0 || stopReadAfterMs >= 0) receiveBufferForAccepted(fl.socketDescriptor(), slowBps > 0 ? 16384 : 131072);
        FakeServer::User u;
        u.port = fl.serverPort();
        srv.users.insert(name, u);
        QObject::connect(&fl, &QTcpServer::newConnection, &fl, [this] {
            while (QTcpSocket *s = fl.nextPendingConnection()) {
                accepted << s;
                in.insert(s, In());
                QObject::connect(s, &QTcpSocket::readyRead, s, [this, s] { incoming(s); });
            }
        });
        in.insert(&p, In());
        in[&p].type = 'P';
        p.connectToHost(QHostAddress::LocalHost, uploaderPort);
        ok = p.waitForConnected(3000);
        QObject::connect(&p, &QTcpSocket::readyRead, &p, [this] { incoming(&p); });
        p.write(frame8(1, Writer().str(name).str(QByteArray("P")).u32(0).d));
    }
    ~Taker() override { qDeleteAll(accepted); }
    qint64 got() override { return received; }
    qint64 unread() override { return f ? f->bytesAvailable() + kernelUnread(f->socketDescriptor()) : -1; }
    QAbstractSocket *readerSocket() override { return f.data(); }   // [mac-617]
    void queue(const QString &path) { p.write(frame32(peer::QueueUpload, Writer().str(path).d)); }
    void messages(QTcpSocket *s, In &x)
    {
        QByteArray m;
        while (x.r.next(4, [](quint32) { return qint64(1) << 20; }, &m) == FrameReader::Frame) {
            Reader r(m);
            if (r.u32() != peer::TransferRequest) continue;
            r.u32();   // direction: upload
            const quint32 t = r.u32();
            r.str();
            size = qint64(r.u64());
            s->write(frame32(peer::TransferResponse, Writer().u32(t).u8(1).d));
        }
    }
    void incoming(QTcpSocket *s)
    {
        In &x = in[s];
        if (x.type == 'P') {
            x.r.feed(s->readAll());
            return messages(s, x);
        }
        if (x.type == 0) {
            x.r.feed(s->readAll());
            QByteArray m;
            if (x.r.next(1, [](quint32) { return qint64(4096); }, &m) != FrameReader::Frame) return;
            Reader h(m);
            h.u8();
            h.str();
            { const QByteArray ty = h.bytes(16); x.type = ty.isEmpty() ? char(1) : ty.at(0); }
            if (x.type == 'P') return messages(s, x);
            if (f) return;   // one file connection at a time here
            f = s;
            x.raw = x.r.takeRest();
        } else if (paused && s == f) {
            return;
        } else if (slowBps > 0 && tokenRead) {
            const qint64 n = qMin<qint64>(allowance, s->bytesAvailable());
            if (n > 0) { x.raw += s->read(n); allowance -= n; }
        } else {
            x.raw += s->readAll();
        }
        if (!tokenRead) {
            if (x.raw.size() < 4) return;
            x.raw.remove(0, 4);   // the token of the transfer
            tokenRead = true;
            // [mac-617] its buffers and (macOS) segments in place before the offset goes out (was after it): no file data
            // comes before
            if (stopReadAfterMs >= 0) {   // 128 KiB: above the loopback's segment size
                s->setReadBufferSize(4096);
                s->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 131072);
            }
            if (slowBps > 0) {
                s->setReadBufferSize(4096);
                s->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 16384);
            }
            if (slowBps > 0 || stopReadAfterMs >= 0) segmentsErrno = internetSegmentsConnected(*s);
            s->write(QByteArray(8, '\0'));   // from the start
            since.start();
            if (stopReadAfterMs >= 0) {
                QObject::connect(&phase, &QTimer::timeout, s, [this] { paused = since.elapsed() >= stopReadAfterMs; });
                phase.start(20);
            }
            if (slowBps > 0) {
                QObject::connect(&slowTick, &QTimer::timeout, s, [this, s] {
                    allowance = qMin(allowance + slowBps * slowClock.restart() / 1000, slowBps / 10);   // [mac-618] by the clock, as fx_ed2k.cpp
                    incoming(s);
                });
                slowTick.setTimerType(Qt::PreciseTimer);
                slowClock.start();
                slowTick.start(50);
            }
        }
        received += x.raw.size();
        x.raw.clear();
        if (size > 0 && received >= size) s->disconnectFromHost();
    }
};

class SlskSide : public Side {
public:
    ~SlskSide() override
    {
        takers.clear();
        if (plugin) plugin->stop();
        plugin.reset();
    }
    const char *name() const override { return "Soulseek"; }
    mx::Settings *settings() override { return &s; }
    bool start(mx::RateLimiter *lim, const QString &d, int nSlots) override
    {
        if (!srv.start()) return false;
        dir = d;
        const QString user = QStringLiteral("uploader");
        s.setValue(k::soulseek::UserName, user);
        s.setValue(k::soulseek::Password, QStringLiteral("pass-one"));
        s.setValue(k::soulseek::Server, srv.address());
        s.setValue(k::soulseek::Confirmed, mx::soulseekAccountMark(user, QStringLiteral("pass-one"), srv.address()));
        s.setValue(k::transfers::MaxUploads, nSlots);
        s.setValue(k::transfers::MaxUploadsPerUser, 2);
        plugin = std::make_unique<SoulseekPlugin>();
        plugin->timing.reconnectBaseMs = 300;
        plugin->timing.queueFirstAskMs = 200;
        plugin->timing.queueAskMs = 1500;
        plugin->timing.requeueMs = 300;
        if (stallWindowMs > 0) {   // [ed2kslots-617] r2
            plugin->timing.slotStallMs = stallWindowMs;
            plugin->timing.slotStallHoldMs = stallHoldMs;
        }
        clock.start();
        QObject::connect(plugin.get(), &mx::NetworkPlugin::logMessage, plugin.get(), [this](const QString &t) {
            log.append({qint64(clock.elapsed()), t});
            if (onLog) onLog(t);
        });
        plugin->init(gnuttest::makeContext(&s, &lib, lim, dir));
        const QString file = dir + QStringLiteral("/share/Films/") + kName;
        QDir().mkpath(QFileInfo(file).path());
        if (!gnuttest::writeFile(file, gnuttest::makeTestData(48 * 1024 * 1024, 9))) return false;
        lib.addFile(file);
        plugin->setSharedFiles(lib.sharedFiles());
        plugin->start();
        return QTest::qWaitFor([&] { return plugin->loggedIn(); }, 8000);
    }
    Down *add(const DownOpts &o) override
    {
        if (o.exempt) return nullptr;   // not here
        takers.push_back(std::make_unique<Taker>(QStringLiteral("taker%1").arg(takers.size()), srv, plugin->port(), o.slowBps, o.stopReadAfterMs));
        if (!takers.back()->ok) return nullptr;
        takers.back()->queue(QStringLiteral("OctoMX\\Films\\") + kName);
        return takers.back().get();
    }
    void stallTimes(qint64 windowMs, qint64 holdMs) override
    {
        stallWindowMs = windowMs;
        stallHoldMs = holdMs;
    }
    // [ed2kslots-617] r2 it asks for the file again (QueueUpload, as the programs do when told the upload failed): 1 when
    // its file waits in the uploader's queue (asked again, it keeps its place)
    QList<std::pair<qint64, qint64>> linkBooking() override { return plugin->uploads()->linkBooking(); }   // [ed2kslots-617] r3
    QObject *uploaderRoot() override { return plugin.get(); }   // [mac-617]
    int askAgain(Down *d) override
    {
        for (const auto &t : takers) {
            if (t.get() != d) continue;
            t->queue(QStringLiteral("OctoMX\\Films\\") + kName);
            QTest::qWait(500);
            for (const mx::TransferInfo &r : plugin->uploads()->rows())
                if (r.peer.id == t->name) return r.state == mx::TransferState::Queued ? 1 : 0;
            return 0;
        }
        return -1;
    }

    FakeServer srv;
    gnuttest::MemSettings s;
    gnuttest::FileLibrary lib;
    std::unique_ptr<SoulseekPlugin> plugin;
    QString dir;
    std::vector<std::unique_ptr<Taker>> takers;
    QElapsedTimer clock;
    qint64 stallWindowMs = 0, stallHoldMs = 0;
};

} // namespace

std::unique_ptr<Side> makeSoulseek() { return std::make_unique<SlskSide>(); }

} // namespace uplimit
