// SPDX-License-Identifier: GPL-3.0-or-later
// [limit-616] eD2k: the plugin as uploader, downloaders that ask as eMule does (three 180 KiB blocks ahead)
#include "uplimit_fixture.h"

#include "ed2k_core.h"
#include "ed2k_io.h"
#include "ed2k_opcodes.h"
#include "ed2k_peer.h"
#include "ed2k_plugin_impl.h"
#include "ed2k_tags.h"
#include "ed2k_upload.h"
#include "ed2k_util.h"
#include "../ed2k/test_support.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QHash>
#include <QtCore/QRandomGenerator>
#include <QtCore/QSet>
#include <QtCore/QTimer>
#include <QtNetwork/QTcpSocket>
#include <QtTest/QTest>

#include <vector>

namespace e = mx::ed2k;

namespace uplimit {
namespace {

// An eMule-family downloader holding an upload slot (eMule 0.50a DownloadClient.cpp SendBlockRequests): three 180 KiB
// blocks ahead, a new one for each one received whole. Optionally a slow reader (its socket's buffers small, at most
// slowBps read a second) or from the exempt address
class SlotPeer : public QObject, public Down {
public:
    QTcpSocket sock;
    QByteArray userHash, fileHash;
    qint64 fileSize = 0, next = 0, received = 0;
    bool accepted = false;
    QList<std::pair<qint64, qint64>> pending;   // asked: block start, bytes still to come
    qint64 slowBps = 0, allowance = 0;
    QTimer slowTick;
    QElapsedTimer slowClock;   // [mac-617] since the last tick of slowTick
    qint64 m_wireRead = 0;     // [mac-617] the bytes it read from its socket (this connection)
    // [ed2kslots-617] stops reading / reads again / stops asking, that many ms after its first data (-1: never)
    qint64 stopReadAfterMs = -1, readAgainAfterMs = -1, stopAskAfterMs = -1;
    qint64 fastAfterMs = -1;   // [ed2kslots-617] r2 slow, then from that many ms after its first data it reads all
    qint64 askEveryMs = -1;    // [ed2kslots-617] r2 one block at a time, asked that often
    qint64 burstBytes = 0, burstEveryMs = -1, burstLeft = 0;   // [i69b-618] DownOpts::burstBytes
    QTimer burstTick;
    QElapsedTimer burstClock;
    DownOpts::Ask habit = DownOpts::Ask::EachBlock;   // [upwin-617]
    qint64 askBytes = 0;          // [rev-upwin]
    QByteArray lastAskPayload;    // [rev-upwin]
    int askBlocks = 0, askedBlocks = 0;   // [upwin-617] r2
    QHash<qint64, qint64> askedEnd;      // [upwin-617] r2 the end of each block asked, by its start (Ask::Padded)
    QTimer reaskTick;             // [rev-upwin]
    QElapsedTimer lastAsk;
    QTimer askTick;
    QElapsedTimer since;   // from its first data
    bool paused = false;
    // [ed2kslots-617] r2 the OP_OUTOFPARTREQS it read, the queue ranks it was told (it waits in the queue), whether the
    // uploader closed its connection, and the uploader's port (askAgain)
    int outOfParts = 0, ranks = 0;
    bool closedByPeer = false;
    quint16 port = 0;

    SlotPeer(char seed, const QByteArray &hash, qint64 size, qint64 start) : fileHash(hash), fileSize(size), next(start)
    {
        userHash = QByteArray(16, seed);
        userHash[5] = 0x0e;    // eMule's mark
        userHash[14] = 0x6f;
        connect(&sock, &QTcpSocket::readyRead, this, &SlotPeer::take);
        connect(&sock, &QTcpSocket::disconnected, this, [this] { closedByPeer = true; });
    }
    qint64 got() override { return received; }
    QAbstractSocket *readerSocket() override { return &sock; }   // [mac-617]
    qint64 wireRead() override { return m_wireRead; }
    // what came and was not read: its socket's buffers and the part packet it read in part (its file bytes are counted)
    qint64 unread() override { return sock.bytesAvailable() + kernelUnread(sock.socketDescriptor()); }
    void send(quint8 proto, quint8 opcode, const QByteArray &payload)
    {
        QByteArray d;
        d.append(char(proto));
        const quint32 len = quint32(payload.size() + 1);
        for (int i = 0; i < 4; ++i) d.append(char((len >> (8 * i)) & 0xff));
        d.append(char(opcode));
        d.append(payload);
        sock.write(d);
    }
    bool open(quint16 uploaderPort, const DownOpts &o)
    {
        port = uploaderPort;
        slowBps = o.slowBps;
        stopReadAfterMs = o.stopReadAfterMs;
        readAgainAfterMs = o.readAgainAfterMs;
        stopAskAfterMs = o.stopAskAfterMs;
        fastAfterMs = o.fastAfterMs;
        askEveryMs = o.askEveryMs;
        habit = o.ask;   // [upwin-617]
        askBytes = o.askBytes;   // [rev-upwin]
        askBlocks = o.askBlocks;   // [upwin-617] r2
        burstBytes = o.burstBytes;   // [i69b-618]
        burstEveryMs = o.burstEveryMs;
        if (o.reaskEveryMs > 0) {   // [rev-upwin]
            QObject::connect(&reaskTick, &QTimer::timeout, this, [this] {
                if (accepted && !lastAskPayload.isEmpty()) send(e::PROT_EDONKEY, e::OP_REQUESTPARTS, lastAskPayload);
            });
            reaskTick.start(int(o.reaskEveryMs));
        }
        if (askEveryMs > 0) {
            QObject::connect(&askTick, &QTimer::timeout, this, [this] { if (accepted) ask(); });
            askTick.start(250);
        }
        const bool small = slowBps > 0 || stopReadAfterMs >= 0 || burstEveryMs > 0;   // [ed2kslots-617] what it does not read stays with the uploader
        if (o.exempt && !sock.bind(exemptAddress(), 0)) return false;
        if (small) {
            sock.setReadBufferSize(4096);
            // [ed2kslots-617] r2 what such a downloader leaves with the uploader is what an internet line leaves
            if (!o.exempt && !sock.bind(QHostAddress::LocalHost, 0)) return false;
            internetSegments(sock);
            // [mac-617] its receive buffer from the first segment on (macOS run 5: set only after the connection, the
            // buffers of these readers held hundreds of KiB); set again after it below, as before
            sock.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, slowBps > 0 ? 16384 : 131072);
        }
        if (slowBps > 0) {
            QObject::connect(&slowTick, &QTimer::timeout, this, [this] {
                if (fastAfterMs >= 0 && since.isValid() && since.elapsed() >= fastAfterMs) {   // [ed2kslots-617] r2
                    slowBps = 0;
                    slowTick.stop();
                    sock.setReadBufferSize(0);
                    sock.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 1 << 20);
                    take();
                    return;
                }
                // [mac-617] by the time since the last tick (was slowBps / 20 a tick): ticks 75 ms apart on a loaded Mac
                // runner made a reader of 15 KiB/s read 10. At most a tenth of a second's worth, as before
                const qint64 ms = slowClock.restart();
                allowance = qMin(allowance + slowBps * ms / 1000, slowBps / 10);
                take();
            });
            slowTick.setTimerType(Qt::PreciseTimer);
            slowClock.start();
            slowTick.start(50);
        }
        if (burstEveryMs > 0) {   // [i69b-618] a burst: burstBytes may be read now, then nothing until the next
            QObject::connect(&burstTick, &QTimer::timeout, this, [this] {
                if (!burstClock.isValid() || burstClock.elapsed() >= burstEveryMs) {
                    burstClock.start();
                    burstLeft = burstBytes;
                }
                take();
            });
            burstTick.setTimerType(Qt::PreciseTimer);
            burstTick.start(20);
        }
        sock.connectToHost(QHostAddress::LocalHost, port);
        if (!sock.waitForConnected(5000)) return false;
        // [ed2kslots-617] one that stops reading: 128 KiB, above the loopback's segment of 64 KiB (with 16 KiB the
        // system sent nothing more after it read again: a window under a segment is not worth announcing)
        if (small) {
            segmentsErrno = internetSegmentsConnected(sock);   // [mac-617] macOS: before its hello, so before any file data
            sock.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, slowBps > 0 ? 16384 : 131072);
        }
        if (stopReadAfterMs >= 0 || stopAskAfterMs >= 0) {   // [ed2kslots-617]
            QObject::connect(&phaseTick, &QTimer::timeout, this, [this] {
                if (!since.isValid()) return;
                const bool stop = stopReadAfterMs >= 0 && since.elapsed() >= stopReadAfterMs &&
                                  (readAgainAfterMs < 0 || since.elapsed() < readAgainAfterMs);
                if (paused && !stop) {
                    paused = false;
                    // its read buffer was full: Qt reads from the system again only when told there is room (a read
                    // of what is buffered does not tell it)
                    sock.setReadBufferSize(0);
                    take();
                }
                paused = stop;
            });
            phaseTick.start(20);
        }
        hello();
        return true;
    }
    void hello()
    {
        e::Writer w;
        w.u8(16).hash16(userHash).u32(e::ipFromString(QStringLiteral("127.0.0.1"))).u16(4662);
        e::TagList tags;
        tags << e::Tag::makeStr(e::CT_NAME, QStringLiteral("limit peer")) << e::Tag::makeInt(e::CT_VERSION, 0x3c)
             << e::Tag::makeInt(e::CT_EMULE_MISCOPTIONS1, (4u << 24) | (4u << 12) | (2u << 8))
             << e::Tag::makeInt(e::CT_EMULE_VERSION, 50u << 10);
        e::writeTagList(w, tags, false);
        w.u32(0).u16(0);
        send(e::PROT_EDONKEY, e::OP_HELLO, w.take());
        e::Writer q;
        q.hash16(fileHash);
        send(e::PROT_EDONKEY, e::OP_STARTUPLOADREQ, q.data());
    }
    // [ed2kslots-617] r2 a new connection and the same request at once (it reads all now): 1 when it is told a queue
    // rank (queued), 0 when its upload starts, -1 neither within 5 s
    int askAgain()
    {
        sock.abort();
        phaseTick.stop();
        paused = false;
        stopReadAfterMs = -1;
        sock.setReadBufferSize(0);
        m_buf.clear();
        m_counted = 0;
        m_wireRead = 0;
        pending.clear();
        accepted = false;
        closedByPeer = false;
        const int ranks0 = ranks;
        sock.connectToHost(QHostAddress::LocalHost, port);
        if (!sock.waitForConnected(5000)) return -1;
        hello();
        if (!QTest::qWaitFor([&] { return accepted || ranks > ranks0; }, 5000)) return -1;
        return accepted ? 0 : 1;
    }
    void ask()
    {
        if (stopAskAfterMs >= 0 && since.isValid() && since.elapsed() >= stopAskAfterMs) return;   // [ed2kslots-617]
        if (askEveryMs > 0) {   // [ed2kslots-617] r2
            if (!pending.isEmpty() || (lastAsk.isValid() && lastAsk.elapsed() < askEveryMs)) return;
            lastAsk.start();
        }
        // [upwin-617] its habit (DownOpts::Ask)
        if (habit == DownOpts::Ask::TwoOfThree && pending.size() >= 2) return;
        if ((habit == DownOpts::Ask::AllEnded || habit == DownOpts::Ask::OneAtATime) && !pending.isEmpty()) return;
        const int ahead = askEveryMs > 0 || habit == DownOpts::Ask::OneAtATime ? 1 : 3;
        QList<std::pair<qint64, qint64>> fresh;
        while (pending.size() < ahead && (askBlocks <= 0 || askedBlocks < askBlocks)) {   // [upwin-617] r2 askBlocks
            if (next >= fileSize) next = 0;
            const qint64 end = qMin(fileSize, next + (askBytes > 0 ? askBytes : e::EMBLOCKSIZE));   // [rev-upwin] askBytes
            pending.append({next, end - next});
            fresh.append({next, end});
            askedEnd.insert(next, end);
            ++askedBlocks;
            next = end;
        }
        // [upwin-617] r2 Ask::Padded: the blocks still on their way fill the request up to 3; with none new, only those
        QList<std::pair<qint64, qint64>> list = fresh;
        if (habit == DownOpts::Ask::Padded)
            for (const auto &p : std::as_const(pending)) {
                const auto b = std::make_pair(p.first, askedEnd.value(p.first));
                if (list.size() < 3 && !list.contains(b)) list.append(b);
            }
        if (list.isEmpty()) return;   // (eMule and aMule send OP_CANCELTRANSFER when nothing is left: not needed here)
        e::Writer w;
        w.hash16(fileHash);
        for (int i = 0; i < 3; ++i) w.u32(i < list.size() ? quint32(list[i].first) : 0u);
        for (int i = 0; i < 3; ++i) w.u32(i < list.size() ? quint32(list[i].second) : 0u);
        lastAskPayload = w.data();   // [rev-upwin]
        send(e::PROT_EDONKEY, e::OP_REQUESTPARTS, w.data());
    }
    void take()
    {
        if (paused) return;   // [ed2kslots-617] the socket stays open, nothing is read
        if (burstEveryMs > 0) {   // [i69b-618]
            const qint64 n = qMin<qint64>(burstLeft, sock.bytesAvailable());
            if (n > 0) {
                const QByteArray chunk = sock.read(n);
                m_buf += chunk;
                m_wireRead += chunk.size();
                burstLeft -= chunk.size();
            }
        } else if (slowBps > 0) {
            const qint64 n = qMin<qint64>(allowance, sock.bytesAvailable());
            if (n > 0) {
                const QByteArray chunk = sock.read(n);
                m_buf += chunk;
                m_wireRead += chunk.size();
                allowance -= chunk.size();
            }
        } else {
            const QByteArray chunk = sock.readAll();
            m_buf += chunk;
            m_wireRead += chunk.size();
        }
        bool more = false;
        while (m_buf.size() >= 6) {
            quint32 len = 0;
            for (int i = 0; i < 4; ++i) len |= quint32(quint8(m_buf[1 + i])) << (8 * i);
            const quint8 proto = quint8(m_buf[0]), op = quint8(m_buf[5]);
            // the file bytes of a part packet count as they come (a slow reader has a packet half read for long)
            if (proto == e::PROT_EDONKEY && op == e::OP_SENDINGPART && len > 25 && m_buf.size() >= 30) {
                const qint64 have = qMin<qint64>(m_buf.size() - 30, qint64(len) - 25);
                received += have - m_counted;
                m_counted = have;
                if (received > 0 && !since.isValid()) since.start();   // [ed2kslots-617]
            }
            if (m_buf.size() < 5 + qsizetype(len)) break;
            if (proto == e::PROT_EDONKEY && op == e::OP_ACCEPTUPLOADREQ) {
                accepted = true;
                more = true;
            } else if (proto == e::PROT_EDONKEY && op == e::OP_OUTOFPARTREQS) {   // [ed2kslots-617] r2
                ++outOfParts;
                pending.clear();
                accepted = false;
            } else if ((proto == e::PROT_EMULE && op == e::OP_QUEUERANKING) || (proto == e::PROT_EDONKEY && op == e::OP_QUEUERANK)) {
                ++ranks;
            } else if (proto == e::PROT_EDONKEY && op == e::OP_SENDINGPART && len > 25) {
                const QByteArray head = m_buf.mid(6, 24);
                e::Reader r(head);
                r.hash16();
                const qint64 s = r.u32(), n = qint64(len) - 25;
                for (qsizetype i = 0; i < pending.size(); ++i) {
                    if (s < pending[i].first || s >= pending[i].first + e::EMBLOCKSIZE) continue;
                    if ((pending[i].second -= n) <= 0) { pending.removeAt(i); more = true; }
                    break;
                }
            }
            m_counted = 0;
            m_buf.remove(0, 5 + qsizetype(len));
        }
        if (more && accepted) ask();
    }

private:
    QTimer phaseTick;   // [ed2kslots-617]
    QByteArray m_buf;
    qint64 m_counted = 0;   // file bytes of the packet at the head of m_buf already counted
};

QString makeFile(const QString &dir, qint64 size)
{
    const QString path = dir + QStringLiteral("/limit test file.bin");
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return QString();
    QRandomGenerator rng(5);
    QByteArray buf(1 << 20, '\0');
    const bool compressible = qEnvironmentVariableIsSet("MX_UPLIMIT_COMPRESSIBLE");   // zlib makes about half of it
    while (f.size() < size) {
        for (auto &c : buf) c = compressible ? char('a' + rng.bounded(16)) : char(rng.bounded(256));
        f.write(buf.left(int(qMin<qint64>(buf.size(), size - f.size()))));
    }
    return path;
}

// an upload to a client outside the test (a real aMule): the bytes it was sent, as the upload row says
class RowDown : public Down {
public:
    QHash<QString, qint64> *done = nullptr;
    QString id;
    qint64 got() override { return done->value(id); }
};

class Ed2kSide : public Side {
public:
    ~Ed2kSide() override
    {
        peers.clear();
        if (p) {
            p->stop();
            delete p;
        }
    }
    const char *name() const override { return "eD2k"; }
    mx::Settings *settings() override { return &s; }
    bool start(mx::RateLimiter *lim, const QString &dir, int nSlots) override
    {
        for (const auto &kv : {std::pair<const char *, QVariant>{"ed2k/tcpPort", 0}, {"ed2k/udpPort", 0}, {"ed2k/autoConnect", false},
                               {"ed2k/autoUpdateServerList", false}, {"ed2k/udpPing", false}, {"ed2k/udpSearch", false},
                               {"ed2k/udpSources", false}, {"ed2k/allowLan", true}, {"ed2k/obfuscation", true}})
            s.setValue(QString::fromLatin1(kv.first), kv.second);
        s.setValue(QStringLiteral("ed2k/uploadSlots"), nSlots);
        // real clients (MX_UPLIMIT_AMULE_SPEC): a fixed address and port, obfuscation as asked
        const QString spec = qEnvironmentVariable("MX_UPLIMIT_AMULE_SPEC");
        if (!spec.isEmpty()) {
            s.setValue(QStringLiteral("ed2k/allowLan"), false);
            s.setValue(QStringLiteral("connection/bindInterface"), qEnvironmentVariable("MX_UPLIMIT_ED2K_BIND"));
            s.setValue(QStringLiteral("ed2k/tcpPort"), 4662);
            s.setValue(QStringLiteral("ed2k/obfuscation"), qEnvironmentVariable("MX_UPLIMIT_ED2K_OBFUSCATION") != QLatin1String("0"));
        }
        p = new e::Ed2kPlugin();
        mx::PluginContext ctx = mxtest::makeContext(&s, &lib, lim, dir);
        if (pool) {   // [limit-616] r2 the shared slots
            s.setValue(QStringLiteral("ed2k/uploadSlots"), 0);
            ctx.uploadSlots = pool;
        }
        p->init(ctx);
        // [limit-616] its upload line; r2b every line with MX_UPLIMIT_ED2K_LOG (real clients: who connected, when)
        const bool all = qEnvironmentVariableIsSet("MX_UPLIMIT_ED2K_LOG");
        clock.start();
        QObject::connect(p, &mx::NetworkPlugin::logMessage, p, [this, all](const QString &t) {
            log.append({qint64(clock.elapsed()), t});   // [ed2kslots-617]
            if (onLog) onLog(t);
            if (all) qInfo("ED2KLOG %lld %s", qint64(clock.elapsed()), qPrintable(t));
            else if (t.contains(QLatin1String("uploads under the shared limit"))) qInfo("%s", qPrintable(t));
        });
        QObject::connect(p, &mx::NetworkPlugin::uploadChanged, p, [this](const mx::TransferInfo &t) {
            if (t.state == mx::TransferState::Transferring) done.insert(t.id, t.done);
        });
        p->start();
        const QString path = makeFile(dir, spec.isEmpty() ? e::PARTSIZE + 4321 : 8 * e::PARTSIZE + 4321);
        if (path.isEmpty()) return false;
        file = lib.addFile(path);
        p->setSharedFiles(lib.sharedFiles());
        if (!spec.isEmpty()) {
            QFile f(spec);
            if (!f.open(QIODevice::WriteOnly)) return false;
            f.write(file.hashes.ed2k.toHex() + ' ' + QByteArray::number(file.size) + ' ' + QByteArray::number(p->core()->tcpPort()) + ' '
                    + p->core()->userHash().toHex() + '\n');
        }
        return p->core()->tcpPort() != 0;
    }
    Down *add(const DownOpts &o) override
    {
        if (o.external) {   // the next upload to a client outside the test
            QString id;
            if (!QTest::qWaitFor([&] {
                    for (auto it = done.cbegin(); it != done.cend(); ++it)
                        if (!bound.contains(it.key())) { id = it.key(); return true; }
                    return false;
                }, qEnvironmentVariableIntValue("MX_UPLIMIT_START_MS") > 0 ? qEnvironmentVariableIntValue("MX_UPLIMIT_START_MS") : 240000))
                return nullptr;
            bound << id;
            rows.push_back(std::make_unique<RowDown>());
            rows.back()->done = &done;
            rows.back()->id = id;
            return rows.back().get();
        }
        const int i = int(peers.size());
        peers.push_back(std::make_unique<SlotPeer>(char(0x41 + i), file.hashes.ed2k, file.size, qint64(i) * 13 * e::EMBLOCKSIZE % file.size));
        if (!peers.back()->open(p->core()->tcpPort(), o)) return nullptr;
        return peers.back().get();
    }
    int askAgain(Down *d) override   // [ed2kslots-617] r2
    {
        for (const auto &x : peers)
            if (x.get() == d) return x->askAgain();
        return -1;
    }
    // [mac-617] the uploader's socket to it (the connection's child: the product keeps it private), what it handed to it
    // and what it counts as taken
    QAbstractSocket *uploaderSocket(Down *d) override
    {
        e::PeerConnection *pc = connectionOf(d);
        return pc && pc->conn() ? pc->conn()->findChild<QTcpSocket *>(QString(), Qt::FindDirectChildrenOnly) : nullptr;
    }
    void uploaderCounts(Down *d, qint64 *handed, qint64 *taken) override
    {
        e::PeerConnection *pc = connectionOf(d);
        *handed = pc && pc->conn() ? pc->conn()->bytesOut() : -1;
        *taken = pc && pc->conn() ? pc->conn()->bytesTaken() : -1;
    }
    // [ed2kslots-617] r2 the uploader's connection to that downloader
    e::PeerConnection *connectionOf(Down *d) const
    {
        for (const auto &x : peers)
            if (x.get() == d) return p->core()->connectedPeer(x->userHash, e::ipFromString(QStringLiteral("127.0.0.1")), 0);
        return nullptr;
    }

    mxtest::MemSettings s;
    mxtest::FileLibrary lib;
    e::Ed2kPlugin *p = nullptr;
    mx::SharedFile file;
    std::vector<std::unique_ptr<SlotPeer>> peers;
    QHash<QString, qint64> done;   // bytes sent of each upload (its row)
    QElapsedTimer clock;           // [limit-616] r2b since start(), for MX_UPLIMIT_ED2K_LOG
    QSet<QString> bound;
    std::vector<std::unique_ptr<RowDown>> rows;
};

} // namespace

std::unique_ptr<Side> makeEd2k() { return std::make_unique<Ed2kSide>(); }

qint64 ed2kSocketBacklog(Side *side, Down *d)
{
    auto *s = dynamic_cast<Ed2kSide *>(side);
    e::PeerConnection *pc = s ? s->connectionOf(d) : nullptr;
    return pc && pc->conn() ? pc->conn()->socketBacklog() : -1;
}

void ed2kReadDelay(Side *side, int ms)
{
    if (auto *s = dynamic_cast<Ed2kSide *>(side)) s->lib.setReadDelayMs(ms);
}

qint64 ed2kTaken(Side *side, Down *d)
{
    auto *s = dynamic_cast<Ed2kSide *>(side);
    e::PeerConnection *pc = s ? s->connectionOf(d) : nullptr;
    return pc && pc->conn() ? pc->conn()->bytesTaken() : -1;
}

qint64 ed2kBookedMs(Side *side, Down *d)
{
    auto *s = dynamic_cast<Ed2kSide *>(side);
    e::PeerConnection *pc = s ? s->connectionOf(d) : nullptr;
    if (!pc || !pc->conn()) return -1;
    const e::Ed2kConnection::UpWaits w = pc->conn()->upWaits();
    return w.limitMs + w.socketMs + w.dataMs;
}

QString ed2kSocketFacts(Side *side, Down *d)
{
    auto *s = dynamic_cast<Ed2kSide *>(side);
    auto *x = dynamic_cast<SlotPeer *>(d);
    e::PeerConnection *pc = s ? s->connectionOf(d) : nullptr;
    // the connection's socket is its child (the product keeps it private)
    const QTcpSocket *up = pc && pc->conn() ? pc->conn()->findChild<QTcpSocket *>(QString(), Qt::FindDirectChildrenOnly) : nullptr;
    return QStringLiteral("the downloader's socket: %1; the uploader's: %2")
        .arg(x ? socketFacts(x->sock.socketDescriptor()) : QStringLiteral("none"),
             up ? socketFacts(up->socketDescriptor()) : QStringLiteral("none"));
}

qint64 ed2kUnsent(Side *side, Down *d)
{
    auto *s = dynamic_cast<Ed2kSide *>(side);
    e::PeerConnection *pc = s ? s->connectionOf(d) : nullptr;
    return pc && pc->conn() ? pc->conn()->unsentBytes() : -1;
}

bool ed2kKeepOpen(Side *side, Down *d)
{
    auto *s = dynamic_cast<Ed2kSide *>(side);
    e::PeerConnection *pc = s ? s->connectionOf(d) : nullptr;
    if (!pc) return false;
    pc->keepOpen(600000);
    return true;
}

int ed2kOutOfParts(Down *d)
{
    auto *x = dynamic_cast<SlotPeer *>(d);
    return x ? x->outOfParts : -1;
}

bool ed2kUploaderOpen(Side *side, Down *d)
{
    auto *s = dynamic_cast<Ed2kSide *>(side);
    e::PeerConnection *pc = s ? s->connectionOf(d) : nullptr;
    return pc && pc->isOpen();
}

// [mac-617] it asks for nothing more from now on (DownOpts::stopAskAfterMs, decided later)
void ed2kStopAsking(Down *d)
{
    if (auto *x = dynamic_cast<SlotPeer *>(d)) x->stopAskAfterMs = 0;
}

bool ed2kConnected(Down *d)
{
    auto *x = dynamic_cast<SlotPeer *>(d);
    return x && !x->closedByPeer && x->sock.state() == QAbstractSocket::ConnectedState;
}

void ed2kUploadTimes(qint64 noRequestMs, qint64 noRequestHoldMs, qint64 stallMs, qint64 stallHoldMs)
{
    if (noRequestMs < 0) {   // the program's
        e::UploadManager::setNoRequestTimesForTests(45000, 90000);
        e::UploadManager::setStallTimesForTests(-1, -1);
        return;
    }
    e::UploadManager::setNoRequestTimesForTests(noRequestMs, noRequestHoldMs);
    e::UploadManager::setStallTimesForTests(stallMs, stallHoldMs);
}

} // namespace uplimit
