// SPDX-License-Identifier: GPL-3.0-or-later
// [ed3kidle-617] ed3k's idle traffic: what QUIC sends besides the exchanges (by frame, through OpenSSL's message
// callback), connections kept between nodes that come back, and dial-backs of nodes that dialled in. Everything on
// this computer in the named test network; only generated keys.
//
// [ed3kidle-617] r3: what a forged packet does to a node that accepts, by the state of the flow (one remote address
// and port; QuicEndpoint::Flow) it arrives at. Off-path: the forger sends from any address but receives nothing sent
// to it. "Open": the listener without address validation that takes the flow's first connection and nothing else.
// The guard (more than 4 new flows in a second, or 16 handshakes running, or a group's budget; 10 s held) decides
// only whether a NEW flow starts with "open"; every later connection of a flow gets a Retry first, as in 6.16.
// Measured here: an unvalidated handshake about 4.8 ms CPU and 176 KB for its 10 s; a silent source got 2.8 KB back
// for its 1.3 KB Initial (OpenSSL's resend, under 4.4's 3 times); a Retry about 220 B. Every cell not listed is
// dropped before OpenSSL at the cost of reading a header.
//
// [ed3kidle-617] r4: what silent forged sources (each its own port, never answering) are sent, by their rate (rows
// revR3AmplificationRates, 12 s; floodBelowGuard 10 min). Below 1.6 a second the 16 running handshakes (each held
// 10 s) are never reached, so the guard never trips: 1.5 a second is the worst, about 4.1 KB/s for as long as it
// lasts (60 s: 90 handshakes, 0 Retry, 2.09 bytes out per byte in), about 14.7 MB/h, 12 times "Retry always"
// (0.33 KB/s), under the RFC's 3 times. From 1.6 a second the bound trips within 10 s and Retry follows.
//
//   new flows a second      | KB/s out, first 10 s | KB/s out after | bytes out per byte in, after | handshakes, Retry
//   ------------------------+----------------------+----------------+------------------------------+------------------
//   1.0                     | 2.5                  | 2.8            | 2.1                          | 12, 0
//   1.5                     | 3.9                  | 4.0            | 2.1                          | 18, 0
//   1.6                     | 4.2                  | 1.2            | 0.5                          | 16, 4
//   2.0                     | 4.4                  | 0.4            | 0.15                         | 16, 8
//   3.0                     | 4.7                  | 0.8            | 0.2                          | 16, 21
//   4.0                     | 3.3                  | 1.0            | 0.2                          | 10, 38
//   Retry always: 1.0 / 1.6 / 4.0 | 0.2 / 0.35 / 0.9 | the same     | 0.15 to 0.18                 | 0, one each
//
// A full flow table (512, each flow kept 10 s; [ed3kidle-617] r4, r5 measured by the review, revR4EvictionFlood): the
// quietest flow without a connection makes room. 6.16 dropped every new address from about 51 new ones a second;
// now an honest dial connects under 2,000 forged addresses a second (222 to 225 ms against 112 to 121 without a
// flood), and fails at its own 10 s give-up from about 512 forged addresses per round trip (5,000 a second at 100 ms:
// its flow is taken between our Retry and its second Initial, which meets a new listener with a new token key; the
// key is per listener in OpenSSL). About 0.09 ms of CPU per forged Initial at a full table.
//
// 4.4's factor 2 instead of 3 about halves what goes out while the guard is off (measured: 1.0 a second 2.5 -> 1.4
// KB/s; 1.6 a second, first 10 s, 4.2 -> 2.2 KB/s) and is not taken: the RFC's 3 stays, so a lost flight of ours need
// not wait for the client's resend timer.
//
//   state              | packet                               | what we do; cost                     | the honest peer
//   -------------------+--------------------------------------+--------------------------------------+---------------
//   none, guard off    | Initial, new connection ID           | flow, "open", one handshake; 4.8 ms, | its own first
//                      |                                      | 176 KB 10 s, <= 3x its bytes back    | dial: a Retry
//   none, guard on     | Initial, new connection ID           | flow, listener, Retry; ~220 B back,  | none
//                      |                                      | a listener 10 s (512 flows at most)  |
//   none               | Initial that does not decrypt        | AEAD tried, no flow kept; nothing    | none
//                      |                                      | back (r3: no Retry, no listener)     |
//   none               | Initial with a token, valid or not   | as without one ("open" takes no      | as above
//                      |                                      | token; a listener's tokens are its   |
//                      |                                      | own: a Retry)                        |
//   unproven, no Retry | Initial, new connection ID           | listener made, Retry; ~220 B         | none (r2: its
//   pending (open's    |                                      |                                      | handshake was
//   handshake running) |                                      |                                      | refused, H1)
//   unproven, no Retry | Initial, open's ID resent            | to its connection (a duplicate:      | none
//                      |                                      | ACK, within the 3x of that flow)     |
//   unproven with Retry| Initial, new ID or resent            | Retry; ~220 B                        | none
//   unproven with Retry| Initial, valid token of this flow    | handshake on the listener (address   | none
//                      | (only on-path or the honest peer:    | proven, as 6.16; 10 s, bound to the  |
//                      | the Retry went to its address)       | address and the Retry's ID)          |
//   any but none       | Initial, invalid token               | Retry                                | none
//   proven, live       | Initial, new connection ID           | Retry; ~220 B (r2: a handshake each, | none (100 in a
//                      |                                      | unbounded: H2)                       | row: 0 started)
//   proven, live       | Initial, open's ID resent            | open takes no Initial once ready:    | none
//                      |                                      | Retry                                |
//   proven, all closed | Initial, any                         | "open" freed with its connection:    | its redial from
//   (flow kept 10 s)   |                                      | Retry                                | the port: Retry
//   unproven or proven | Handshake or 1-RTT, a known ID       | to its connection: AEAD fails, the   | none
//                      |                                      | packet dropped (microseconds)        |
//   any with a listener| Handshake or 1-RTT, unknown ID       | OpenSSL's lookup, dropped            | none
//   any                | long header of another version       | r3: dropped (6.16: OpenSSL answered  | none
//                      | (version negotiation bait)           | with version negotiation, unbounded) |
//   unproven           | CLOSE in an Initial of its own       | ends that handshake at once (its CPU | none
//                      | connection                           | spent): why the guard counts new     |
//                      |                                      | flows, not only those running        |
//   any                | CLOSE for the honest connection      | needs its keys: Initial keys only    | on-path only
//                      |                                      | on-path (QUIC; 6.16 the same), else  | (QUIC itself)
//                      |                                      | AEAD fails, dropped                  |
//
// At the node that dials (the forger sends Initials from its address and port to a server that answers with Retry,
// or sends it packets as the server): a Retry whose integrity tag is not of its first Initial's ID, and any version
// negotiation, are dropped before OpenSSL (r3, quicForeignControl). Before, OpenSSL's client counted such a packet
// as processed and failed on the server's own Retry ("handling retry packet"), so Initials forged in a node's name
// ended its handshakes with every server answering Retry: in 6.16 every server, always (victimUnderForgedInitials,
// "Retry always"). Bounds over all states: 4 handshakes a second without a Retry, 16 running, at most one per flow;
// above them Retry for every new flow, exactly 6.16, for 10 s after the load ended.
#include <QtNetwork/QUdpSocket>
#include <QtTest/QtTest>
#include <ctime>
#include <random>
#include <thread>
#include <atomic>
#include <chrono>
#ifndef Q_OS_WIN   // the flooder of revR4EvictionFlood: POSIX sockets
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>   // [mac-617] SIGPIPE ignored
#endif
#ifdef Q_OS_MACOS
#include <mach/mach.h>   // [mac-617] the resident size (no /proc there)
#endif
#include <fcntl.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "ed3k_kad.h"
#include "ed3k_test_util.h"

namespace {

// OpenSSL's SSL3_RT_QUIC_PACKET, _FRAME_FULL, _FRAME_HEADER, _FRAME_PADDING (ssl3.h)
constexpr int kPacket = 0x201, kFrameFull = 0x202, kFrameHeader = 0x203, kFramePadding = 0x204;

// the short-header packets one endpoint sent and took, by the frame that names them
struct Frames {
    struct Pkt { QSet<int> types; qint64 bytes = 0; bool shortHdr = false, stream = false, end = false; };
    QMap<QString, qint64> sentN, sentB, takenN, takenB;
    qint64 noEndSent = 0;    // [ed3kidle-617] r2: packets sent with stream data and no stream's end
    Pkt cur[2];              // [0] taken (header first, then frames), [1] sent (frames first, then header)
    static QString name(const QSet<int> &t)
    {
        bool stream = false;
        for (int x : t) stream = stream || (x >= 0x08 && x <= 0x0f);
        if (stream) return QStringLiteral("stream");
        if (t.contains(0x06)) return QStringLiteral("crypto");
        if (t.contains(0x1c) || t.contains(0x1d)) return QStringLiteral("close");
        if (t.contains(0x1e)) return QStringLiteral("handshake_done");
        if (t.contains(0x18) || t.contains(0x07)) return QStringLiteral("new_cid_token");
        if (t.contains(0x04) || t.contains(0x05)) return QStringLiteral("reset");
        if (t.contains(0x10) || t.contains(0x11) || t.contains(0x12) || t.contains(0x13)) return QStringLiteral("max");
        if (t.contains(0x01)) return QStringLiteral("ping");
        if (t.contains(0x02) || t.contains(0x03)) return QStringLiteral("ack");
        return QStringLiteral("other");
    }
    void close(bool sent)
    {
        Pkt &p = cur[sent];
        if (p.types.isEmpty() && !p.bytes) return;
        if (p.shortHdr) {
            if (sent && p.stream && !p.end) ++noEndSent;
            const QString n = name(p.types);
            (sent ? sentN : takenN)[n] += 1;
            (sent ? sentB : takenB)[n] += p.bytes;
        }
        p = Pkt();
    }
    void msg(bool sent, int type, QByteArrayView d)
    {
        if (type == kPacket) {
            if (!sent) close(false);           // a packet taken: its header comes first
            Pkt &p = cur[sent];
            p.shortHdr = !d.isEmpty() && !(quint8(d[0]) & 0x80);
            p.bytes += d.size();
            if (sent) close(true);             // a packet sent: its header comes last
        } else if (type == kFrameFull || type == kFrameHeader || type == kFramePadding) {
            if (d.isEmpty()) return;
            if (type == kFrameHeader && quint8(d[0]) >= 0x08 && quint8(d[0]) <= 0x0f) {
                cur[sent].stream = true;
                cur[sent].end = cur[sent].end || (quint8(d[0]) & 0x01);   // FIN
            }
            cur[sent].types.insert(int(quint8(d[0])));
            cur[sent].bytes += d.size();
        }
    }
    QString show(bool sent) const
    {
        QStringList l;
        const auto &n = sent ? sentN : takenN;
        const auto &b = sent ? sentB : takenB;
        for (auto it = n.cbegin(); it != n.cend(); ++it) l << QStringLiteral("%1 %2 (%3 B)").arg(it.key(), QString::number(it.value()), QString::number(b.value(it.key())));
        return l.join(QStringLiteral(", "));
    }
};

QHash<const QuicEndpoint *, Frames> &frames()
{
    static QHash<const QuicEndpoint *, Frames> h;
    return h;
}

struct Peer {
    std::shared_ptr<Identity> id = Identity::generate();
    std::unique_ptr<Node> n;
    Contact contact;
    explicit Peer(bool router, bool privateExempt = true)
    {
        Node::Options o;
        o.network = kNet;
        o.privateExempt = privateExempt;
        o.agent = router ? "router" : "leaf";
        o.router = router;
        o.storeNeedsContacts = 1;
        n = std::make_unique<Node>(id, o);
        auto *s = new QUdpSocket;
        if (!s->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
        n->start(s);
        contact = {n->id(), n->adopted()};
    }
    QVariantMap map() const { return counterMap(*n->quic()->counters(), HeldAndOwn()); }
    qint64 v(const QString &k) const { return map().value(k).toLongLong(); }
};

// [ed3kidle-617] r2: an endpoint at its own loopback address and port that sends what it is told and reads nothing
QuicEndpoint *silentEndpoint(const QHostAddress &at = QHostAddress::LocalHost)
{
    auto *e = new QuicEndpoint(Identity::generate(), kNet);
    auto *sock = new QUdpSocket;
    if (!sock->bind(at, 0)) qFatal("no port");
    e->setSocket(sock);
    QObject::disconnect(sock, &QUdpSocket::readyRead, e, nullptr);
    return e;
}

Endpoint addressOf(const QuicEndpoint *e) { return Endpoint::from(QHostAddress::LocalHost, e->port()); }

QPointer<QuicConn> connectTo(Node *from, const Contact &to)
{
    QPointer<QuicConn> c;
    from->reach(PeerAddr{to.id, to.ep, {}}, [&](QuicConn *x) { c = x; });
    for (int i = 0; i < 400 && !(c && from->session(c) && from->session(c)->helloDone); ++i) QTest::qWait(25);
    return c;
}

// [ed3kidle-617] r3: n Initials of new connections to the node `toId`, as a client sends them (each a list of
// datagrams: the pieces of one message), to be sent again from another address and port, as a spoofer would
QList<QList<QByteArray>> forgedInitials(const QByteArray &toId, int n)
{
    QUdpSocket cap;
    if (!cap.bind(QHostAddress::LocalHost, 0)) qFatal("no port");
    const Endpoint to = Endpoint::from(QHostAddress::LocalHost, cap.localPort());
    QList<QList<QByteArray>> out;
    while (out.size() < n) {
        QuicEndpoint *e = silentEndpoint();
        e->dial(toId, to, 30000);
        QList<QByteArray> one;
        for (int i = 0; i < 500 && !cap.hasPendingDatagrams(); ++i) QTest::qWait(2);
        QTest::qWait(5);                                     // the pieces of the flight leave together
        while (cap.hasPendingDatagrams()) {
            QByteArray d(int(cap.pendingDatagramSize()), Qt::Uninitialized);
            cap.readDatagram(d.data(), d.size());
            one << d;
        }
        delete e;                                            // its CLOSE is no part of the next one
        QTest::qWait(3);
        for (char drop[2048]; cap.hasPendingDatagrams();) cap.readDatagram(drop, sizeof drop);
        if (!one.isEmpty()) out << one;
    }
    return out;
}

void sendFrom(QUdpSocket *s, const QList<QByteArray> &one, const Contact &to)
{
    for (const QByteArray &d : one) s->writeDatagram(d, QHostAddress::LocalHost, to.ep.port);
}

int ask(Node *from, QuicConn *to, const KadRequestMsg &m)
{
    int type = 0;
    bool done = false;
    from->request(to, Msg::KadRequest, m.encode(), 5000, [&](int t, const QByteArray &) { type = t; done = true; });
    for (int i = 0; i < 200 && !done; ++i) QTest::qWait(25);
    return type;
}


// [rev-ed3kidle-617 r3] a relay between a dialling node (it dials `front`) and a target (reached from `back`, the
// flow's address at the target). `toTarget` and `toNode` see the datagrams of one read in order and may hold, add
// or drop some before they go on; the first read towards the target can be held for `holdFirstMs` and then sent
// with `firstExtra` before or after it, all in one burst (the target reads them in one batch)
struct RevRelay : QObject {
    QUdpSocket front, back;
    quint16 nodePort = 0, targetPort = 0;
    std::function<void(QList<QByteArray> &)> toTarget, toNode;
    QList<QByteArray> firstExtra, held;
    bool extraFirst = true, firstDone = false;
    int holdFirstMs = -1;
    explicit RevRelay(quint16 target) : targetPort(target)
    {
        if (!front.bind(QHostAddress::LocalHost, 0) || !back.bind(QHostAddress::LocalHost, 0)) qFatal("no port");
        connect(&front, &QUdpSocket::readyRead, this, [this] {
            QList<QByteArray> l;
            while (front.hasPendingDatagrams()) {
                QByteArray d(int(qMax<qint64>(front.pendingDatagramSize(), 0)), Qt::Uninitialized);
                QHostAddress a;
                if (front.readDatagram(d.data(), d.size(), &a, &nodePort) >= 0) l << d;
            }
            if (holdFirstMs >= 0 && !firstDone) {
                if (held.isEmpty())
                    QTimer::singleShot(holdFirstMs, this, [this] {
                        firstDone = true;
                        QList<QByteArray> all = extraFirst ? firstExtra + held : held + firstExtra;
                        held.clear();
                        for (const QByteArray &d : std::as_const(all)) back.writeDatagram(d, QHostAddress::LocalHost, targetPort);
                    });
                held += l;
                return;
            }
            if (toTarget) toTarget(l);
            for (const QByteArray &d : std::as_const(l)) back.writeDatagram(d, QHostAddress::LocalHost, targetPort);
        });
        connect(&back, &QUdpSocket::readyRead, this, [this] {
            QList<QByteArray> l;
            while (back.hasPendingDatagrams()) {
                QByteArray d(int(qMax<qint64>(back.pendingDatagramSize(), 0)), Qt::Uninitialized);
                if (back.readDatagram(d.data(), d.size()) >= 0) l << d;
            }
            if (toNode) toNode(l);
            if (nodePort)
                for (const QByteArray &d : std::as_const(l)) front.writeDatagram(d, QHostAddress::LocalHost, nodePort);
        });
    }
    Endpoint ep() const { return Endpoint::from(QHostAddress::LocalHost, front.localPort()); }
    Endpoint flow() const { return Endpoint::from(QHostAddress::LocalHost, back.localPort()); }
};

// [rev-ed3kidle-617 r3] a client's Initial flight to `toId` and, with `withClose`, its CLOSE right after (the client
// shut down during its handshake): what a forger replays from another address
QList<QByteArray> revCaptureInitial(const QByteArray &toId, bool withClose)
{
    QUdpSocket cap;
    if (!cap.bind(QHostAddress::LocalHost, 0)) qFatal("no port");
    QuicEndpoint *e = silentEndpoint();
    QPointer<QuicConn> c = e->dial(toId, Endpoint::from(QHostAddress::LocalHost, cap.localPort()), 30000);
    for (int i = 0; i < 500 && !cap.hasPendingDatagrams(); ++i) QTest::qWait(2);
    QTest::qWait(5);
    if (withClose && c) {
        c->close(CloseNormal);
        QTest::qWait(20);
    }
    QList<QByteArray> out;
    while (cap.hasPendingDatagrams()) {
        QByteArray d(int(cap.pendingDatagramSize()), Qt::Uninitialized);
        cap.readDatagram(d.data(), d.size());
        out << d;
    }
    e->findChild<QUdpSocket *>()->close();
    delete e;
    return out;
}

// [rev-ed3kidle-617 r3] a long-header packet a forger sends a dialling node as if from the target: masked as the
// target's handshake datagrams are (the obfuscation key is the target's public node ID)
QByteArray revMaskFromTarget(const QByteArray &targetId, const QByteArray &quic)
{
    return maskHandshake(netIdOf(kNet), obfIdOf(targetId), FromAcceptor, quic, false).value(0);
}
QByteArray revForgedRetry()                                   // to a client with an empty source ID, a wrong tag
{
    QByteArray p;
    p.append(char(0xf0)).append(QByteArray::fromHex("00000001")).append(char(0)).append(char(8)).append(randomBytes(8));
    return p + randomBytes(24) + randomBytes(16);             // token, integrity tag
}
QByteArray revForgedVersionNegotiation(bool listsV1)
{
    QByteArray p;
    p.append(char(0x80 | 0x4a)).append(QByteArray(4, 0)).append(char(0)).append(char(8)).append(randomBytes(8));
    p.append(QByteArray::fromHex("0a0a0a0a"));
    if (listsV1) p.append(QByteArray::fromHex("00000001"));
    return p;
}

// [rev-ed3kidle-617 r3] RFC 4648 base32 as 6.16 wrote it (src/api/types.cpp at 02595a04), its int replaced by an
// unsigned one of the same width: only the low 12 bits are ever read, which the signed shift's wrap kept as well
QString revBase32At616(const QByteArray &in)
{
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    QString out;
    quint32 buffer = 0;
    int bits = 0;
    for (unsigned char c : in) {
        buffer = (buffer << 8) | c;
        bits += 8;
        while (bits >= 5) {
            out.append(QLatin1Char(alphabet[(buffer >> (bits - 5)) & 31]));
            bits -= 5;
        }
    }
    if (bits > 0) out.append(QLatin1Char(alphabet[(buffer << (5 - bits)) & 31]));
    return out;
}


// [rev-ed3kidle-617 r4] forged Initials from its own thread at `perSecond`, each from the next of `ports` sockets
// (127.0.0.1, one port each, cycled; more sockets than the table's 512 flows so each comes back as a new flow)
#ifndef Q_OS_WIN
struct RevFlooder {
    std::atomic<bool> stop{false};
    std::atomic<qint64> sent{0};
    // [mac-617] the sends that failed, by errno (the Intel Mac's run died of SIGPIPE in this thread)
    std::atomic<qint64> epipe{0}, enobufs{0}, eagain{0}, other{0};
    std::thread th;
    std::vector<int> fds;
    QString errors() const
    {
        return QStringLiteral("sends failed: EPIPE %1, ENOBUFS %2, EAGAIN %3, other %4")
            .arg(epipe.load()).arg(enobufs.load()).arg(eagain.load()).arg(other.load());
    }
    RevFlooder(const QList<QList<QByteArray>> &pool, quint16 target, int perSecond, int ports)
    {
        for (int i = 0; i < ports; ++i) {
            const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);   // SOCK_NONBLOCK is not there on macOS
            if (fd >= 0) ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
            if (fd >= 0) {   // [mac-617] a failed send is an error, not a signal (where MSG_NOSIGNAL is not known)
                const int one = 1;
                ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
            }
#endif
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) != 0) qFatal("no port");
            fds.push_back(fd);
        }
        th = std::thread([this, pool, target, perSecond] {
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            to.sin_port = htons(target);
            const auto t0 = std::chrono::steady_clock::now();
            qint64 n = 0;
            while (!stop) {
                const qint64 due = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()
                                   * perSecond / 1000000;
                if (n >= due) {
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                    continue;
                }
                const int fd = fds[size_t(n % qint64(fds.size()))];
#ifdef MSG_NOSIGNAL
                constexpr int flags = MSG_NOSIGNAL;   // [mac-617]
#else
                constexpr int flags = 0;
#endif
                for (const QByteArray &d : pool[int(n % pool.size())]) {
                    if (::sendto(fd, d.constData(), size_t(d.size()), flags, reinterpret_cast<const sockaddr *>(&to), sizeof to) >= 0) continue;
                    const int e = errno;
                    (e == EPIPE ? epipe : e == ENOBUFS ? enobufs : e == EAGAIN ? eagain : other)++;
                }
                ++n;
                sent = n;
            }
        });
    }
    ~RevFlooder()
    {
        stop = true;
        th.join();
        for (int fd : fds) ::close(fd);
    }
};
#else
// on Windows the rows with a flood are skipped (the flooder uses POSIX sockets)
struct RevFlooder {
    std::atomic<qint64> sent{0};
    RevFlooder(const QList<QList<QByteArray>> &, quint16, int, int) {}
    QString errors() const { return QString(); }
};
#endif

} // namespace

class TstEd3kIdle : public QObject {
    Q_OBJECT
    int m_guardFrom = 0, m_newFlowsPerSecond = 0;           // [ed3kidle-617] r3: as shipped (initTestCase)
private slots:
    void initTestCase()
    {
        QuicEndpoint::s_quicMsgForTests = [](const QuicEndpoint *e, bool sent, int type, QByteArrayView d) { frames()[e].msg(sent, type, d); };
        m_guardFrom = QuicEndpoint::s_guardFrom;            // r3: the rows that change them get the shipped values back
        m_newFlowsPerSecond = QuicEndpoint::s_newFlowsPerSecond;
#ifndef Q_OS_WIN
        ::signal(SIGPIPE, SIG_IGN);   // [mac-617] a send of the test's own sockets that fails is no end of the program
#endif
    }

    void cleanup()
    {
        Node::s_nowShift = 0;
        QuicEndpoint::s_guardFrom = m_guardFrom;
        QuicEndpoint::s_newFlowsPerSecond = m_newFlowsPerSecond;
        QuicEndpoint::s_amplificationFactor = 3;
        QuicEndpoint::s_autoTickForTests = false;
        QuicEndpoint::s_asBeforeForTests.clear();
        QuicEndpoint::s_newConnEachDialForTests.clear();
        QuicEndpoint::s_startWindow = 1000;
        QuicEndpoint::s_idleTimeoutForTests = 30000;
        QuicEndpoint::s_sentForTests = nullptr;
    }

    // 4.4 "Anti-amplification" without a Retry: a client at an address that sends one Initial and nothing more (a
    // forged source) gets at most 3 times its bytes on the wire back, our header, padding and fragments counted. OpenSSL
    // answers with one flight of about the Initial's size and does not resend it to a silent client within the 10 s
    // the flow lives, so the limit does not bind here; with the factor 0 for the test nothing may go out at all
    void amplificationLimit_data()
    {
        QTest::addColumn<int>("factor");
        QTest::newRow("3 times") << 3;
        QTest::newRow("nothing before validation (test)") << 0;
    }
    void amplificationLimit()
    {
        QFETCH(int, factor);
        QuicEndpoint::s_amplificationFactor = factor;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        auto *e = new QuicEndpoint(Identity::generate(), kNet);
        auto *sock = new QUdpSocket;
        QVERIFY(sock->bind(QHostAddress::LocalHost, 0));
        e->setSocket(sock);
        QObject::disconnect(sock, &QUdpSocket::readyRead, e, nullptr);   // it never reads an answer
        const Endpoint from = Endpoint::from(QHostAddress::LocalHost, sock->localPort());
        qint64 sent = 0, back = 0;
        bool gone = false;
        QuicEndpoint::s_sentForTests = [&](const QuicEndpoint *who, const Endpoint &to, qint64 n) {
            if (who == e && !gone) {
                sent += n;
                QTimer::singleShot(0, [&] {                   // after its first flight, the whole of it
                    if (gone) return;
                    gone = true;
                    delete e;
                });
            } else if (who == r.n->quic() && to == from) {
                back += n;
            }
        };
        e->dial(r.n->id(), r.contact.ep, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(gone, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(back > 0 || r.n->quic()->heldBackForTests() > 0, 5000);
        QTest::qWait(factor ? 9000 : 1000);                  // resends within the flow's 10 s, if any
        const int held = r.n->quic()->heldBackForTests();
        QuicEndpoint::s_sentForTests = nullptr;
        qInfo("one Initial of %lld B on the wire brought back %lld B (%d datagrams held back)", sent, back, held);
        QVERIFY(sent >= 1200);
        QVERIFY2(back <= factor * sent, qPrintable(QStringLiteral("%1 of %2").arg(QString::number(back), QString::number(sent))));
        if (!factor) QVERIFY(held >= 1);
        else QVERIFY(back > 0);
    }

    // a connection from outside: what its handshake brings in and takes out at the accepting node, without a Retry
    // and with one (as before for every connection, now only while 16 handshakes run at once)
    void handshakeWithoutRetry()
    {
        qint64 in[2], out[2], dIn[2], dOut[2];
        int retries[2];
        for (int retry = 0; retry < 2; ++retry) {
            QuicEndpoint::s_guardFrom = retry ? 0 : 16;
            Peer r(true), l(false);
            r.n->kad()->setPassiveForTests();
            l.n->kad()->setPassiveForTests();
            QPointer<QuicConn> conn = connectTo(l.n.get(), r.contact);
            QVERIFY(conn);
            QTest::qWait(1000);
            in[retry] = r.v("in.handshake");
            out[retry] = r.v("out.handshake");
            dIn[retry] = r.v("datagrams.in.handshake");
            dOut[retry] = r.v("datagrams.out.handshake");
            retries[retry] = r.n->quic()->retriesSentTo(addressOf(l.n->quic()));
            qInfo("%s: accepting node took %lld B in %lld datagrams, sent %lld B in %lld (%d Retry packets)",
                  retry ? "with Retry" : "without Retry", in[retry], dIn[retry], out[retry], dOut[retry], retries[retry]);
        }
        // [ed3kidle-617] r2: the Retry packets themselves, not the bytes (a resent Initial on a slow runner moves those)
        QCOMPARE(retries[0], 0);
        QVERIFY(retries[1] >= 1);
    }

    // an exchange's answer and its end in one packet, and so its request: OpenSSL's default sent a packet at every
    // SSL_write and another at SSL_stream_conclude. 20 lookups of a leaf at a router, and what the router sent
    void onePacketPerAnswer()
    {
        constexpr int kAsks = 20;
        qint64 streamPkts[2] = {}, allPkts[2] = {}, quicOut[2] = {}, clientStream[2] = {}, noEnd[2] = {}, clientNoEnd[2] = {};
        for (int old = 0; old < 2; ++old) {
            QuicEndpoint::s_autoTickForTests = old;
            Peer r(true), c(false);
            r.n->kad()->setPassiveForTests();
            c.n->kad()->setPassiveForTests();
            QPointer<QuicConn> conn = connectTo(c.n.get(), r.contact);
            QVERIFY(conn);
            QTest::qWait(300);
            frames()[r.n->quic()] = Frames();
            frames()[c.n->quic()] = Frames();
            const qint64 q0 = r.v("out.quic");
            for (int i = 0; i < kAsks; ++i) {
                KadRequestMsg m;
                m.target = randomBytes(16);
                m.want = 1;
                QCOMPARE(ask(c.n.get(), conn, m), int(Msg::KadAnswer));
            }
            QTest::qWait(300);                               // the last ACKs
            const Frames &f = frames()[r.n->quic()];
            streamPkts[old] = f.sentN.value(QStringLiteral("stream"));
            for (qint64 n : f.sentN) allPkts[old] += n;
            clientStream[old] = frames()[c.n->quic()].sentN.value(QStringLiteral("stream"));
            quicOut[old] = r.v("out.quic") - q0;
            noEnd[old] = f.noEndSent;
            clientNoEnd[old] = frames()[c.n->quic()].noEndSent;
            qInfo("%s: the router sent %lld packets for %d answers, %lld of them with stream data (%s), %lld with data "
                  "and not its end; QUIC's own bytes %lld; the leaf sent %lld packets with stream data, %lld without the end",
                  old ? "a packet a write (before)" : "a packet a pump", allPkts[old], kAsks, streamPkts[old],
                  qPrintable(f.show(true)), noEnd[old], quicOut[old], clientStream[old], clientNoEnd[old]);
        }
        // [ed3kidle-617] r2: the thing itself, data that leaves without its end (a resend of data and end keeps them
        // together), not totals a resend moves
        QCOMPARE(noEnd[0], 0);
        QCOMPARE(clientNoEnd[0], 0);
        QVERIFY(noEnd[1] >= kAsks);                        // as before: data and end apart
    }

    // what an unused connection sends until it is closed: before, OpenSSL's PING at half the idle timeout (15 s) and its
    // ACK on both sides until the sweep closed it 30 s after its last use; now none from an updated node (4.1: a PING
    // only where the connection is wanted kept). Against a node as before (6.16) only that node's
    void idleCost_data()
    {
        QTest::addColumn<int>("asBefore");                   // 0 none, 1 the accepting node, 2 both
        QTest::newRow("updated") << 0;
        QTest::newRow("accepting node as before") << 1;
        QTest::newRow("both as before") << 2;
    }
    void idleCost()
    {
        QFETCH(int, asBefore);
        Peer r(true), c(true);
        r.n->kad()->setPassiveForTests();
        c.n->kad()->setPassiveForTests();
        if (asBefore >= 1) QuicEndpoint::s_asBeforeForTests << r.n->quic();
        if (asBefore >= 2) QuicEndpoint::s_asBeforeForTests << c.n->quic();
        QPointer<QuicConn> conn = connectTo(c.n.get(), r.contact);
        QVERIFY(conn);
        KadRequestMsg m;
        m.target = randomBytes(16);
        m.want = 1;
        QCOMPARE(ask(c.n.get(), conn, m), int(Msg::KadAnswer));
        QTest::qWait(1000);
        frames()[r.n->quic()] = Frames();
        frames()[c.n->quic()] = Frames();
        const qint64 r0 = r.v("wire.out"), c0 = c.v("wire.out");
        QElapsedTimer t;
        t.start();
        QTRY_VERIFY_WITH_TIMEOUT(!conn, 45000);
        const qint64 ms = t.elapsed();
        QTest::qWait(500);
        const qint64 bytes = r.v("wire.out") - r0 + c.v("wire.out") - c0;
        const Frames &fr = frames()[r.n->quic()], &fc = frames()[c.n->quic()];
        qInfo("idle %lld ms until closed: the accepting node sent %s; the dialling node sent %s; %lld B on the wire both ways",
              ms, qPrintable(fr.show(true)), qPrintable(fc.show(true)), bytes);
        const qint64 pingsR = fr.sentN.value(QStringLiteral("ping")), pingsC = fc.sentN.value(QStringLiteral("ping"));
        if (asBefore >= 1) QVERIFY(pingsR >= 1);
        else QCOMPARE(pingsR, 0);
        if (asBefore >= 2) QVERIFY(pingsC >= 1);
        else QCOMPARE(pingsC, 0);
        QuicEndpoint::s_asBeforeForTests.clear();
    }

    // 10.2 "Contacts that dialled in": a node whose Hello says ROUTER and nat = 1 on a connection it opened is dialled
    // back before it goes into the table. Here the check fails every time (our dial finds a leaf, as a node behind a
    // NAT that claims to be open would show): the node shows it about every minute and is dialled back at once, again
    // after 5 minutes (r2: one failure may be a lost packet), then not before an hour after that: 3 times in 66 visits.
    // Our own address changing forgets it: dialled back at the next visit
    void dialBackOncePerNode()
    {
        Peer r(true), l(false);
        r.n->kad()->setPassiveForTests();
        l.n->kad()->setPassiveForTests();
        QPointer<QuicConn> conn;
        int dials = 0;
        // the node opens a connection, shows a router's Hello on it, and is dialled back or not
        const auto visit = [&](bool dialled) {
            if (conn) conn->close(CloseNormal);
            QTRY_COMPARE_WITH_TIMEOUT(r.n->sessions(), 0, 10000);
            conn = connectTo(l.n.get(), r.contact);
            QVERIFY(conn);
            QuicConn *in = r.n->connectionTo(l.n->id());
            QVERIFY(in && !in->weDialled());
            HelloMsg h;                                    // what a router behind a NAT may claim
            h.caps = CapRouter;
            h.nat = 1;
            h.ep4 = in->remote().wire();
            QVERIFY(r.n->kad()->wouldInsertForTests({l.n->id(), in->remote()}, true));
            const qint64 out = r.v("connOut");
            r.n->kad()->onSession(in, h);
            dials += dialled;
            QCOMPARE(r.n->kad()->dialBacks(), dials);
            if (!dialled) return;
            // our dial, and our connection closed again once the leaf's Hello failed the check
            QTRY_COMPARE_WITH_TIMEOUT(r.v("connOut"), out + 1, 10000);
            QTRY_COMPARE_WITH_TIMEOUT(r.n->sessions(), 1, 10000);
        };
        const qint64 out0 = r.v("connOut");
        // the visits (seconds after the first): 60 to 240 no; 330 again (5 minutes after one check); every 60 s up to
        // 3,870 no (3,540 s after the second); 3,960 again. At least 30 s from each bound, whatever the test takes
        const auto at = [&](int k) { return k == 0 ? 0 : k <= 4 ? 60 * k : k == 5 ? 330 : k <= 64 ? 330 + 60 * (k - 5) : 3960; };
        for (int k = 0; k <= 65; ++k) {
            if (k) Node::s_nowShift += qint64(at(k) - at(k - 1)) * 1000;
            visit(k == 0 || k == 5 || k == 65);
            if (QTest::currentTestFailed()) return qInfo("at visit %d", k);
        }
        QCOMPARE(r.v("connOut") - out0, qint64(3));
        qInfo("dial-backs of one node that opened 66 connections in 66 minutes: %d (connections we opened %lld)",
              r.n->kad()->dialBacks(), r.v("connOut") - out0);
        Node::s_nowShift += 61 * 1000;
        visit(false);                                      // an hour not over
        r.n->kad()->ownAddressChanged();
        Node::s_nowShift += 61 * 1000;
        visit(true);
    }

    // ... and none for a node the table would not take: here its bucket is full
    void noDialBackWhenNotKept()
    {
        Peer r(true), l(false);
        r.n->kad()->setPassiveForTests();
        l.n->kad()->setPassiveForTests();
        QPointer<QuicConn> conn = connectTo(l.n.get(), r.contact);
        QVERIFY(conn);
        QuicConn *in = r.n->connectionTo(l.n->id());
        QVERIFY(in);
        const Contact it{l.n->id(), in->remote()};
        Kad *k = r.n->kad();
        for (int i = 0; i < 20000 && k->wouldInsertForTests(it, true); ++i)
            k->insertForTests({randomBytes(16), Endpoint::from(QHostAddress::LocalHost, quint16(1024 + i))});
        QVERIFY(!k->wouldInsertForTests(it, true));
        const int table = int(k->tableForTests().size());
        HelloMsg h;
        h.caps = CapRouter;
        h.nat = 1;
        h.ep4 = in->remote().wire();
        const qint64 out0 = r.v("connOut");
        k->onSession(in, h);
        QCOMPARE(k->dialBacks(), 0);
        QTest::qWait(500);
        QCOMPARE(r.v("connOut"), out0);
        QCOMPARE(int(k->tableForTests().size()), table);
        // a router that dials in and fits is still verified and taken, with the dialled-in mark (the table loses
        // nothing it would have kept)
        Peer r2(true), r3(true);
        r2.n->kad()->setPassiveForTests();
        r3.n->kad()->setPassiveForTests();
        QPointer<QuicConn> c3 = connectTo(r3.n.get(), r2.contact);
        QVERIFY(c3);
        QTRY_VERIFY_WITH_TIMEOUT(r2.n->kad()->dialledInForTests(r3.n->id()), 10000);
        QCOMPARE(r2.n->kad()->dialBacks(), 1);
    }

    // ---------------------------------------------------------------- [ed3kidle-617] r2: handshakes without a Retry

    // r3: a flow takes one connection without a Retry, its first. A forged source and port that sends Initials of 10
    // connections starts one handshake; the other nine get a Retry each (none is handed to the listener without
    // validation), also after the first one ended unproven (the accepting side gives up after 10 s, the Initials are
    // resent). A node's second connection from the port of its first gets a Retry and connects
    void oneOpenHandshakePerFlow()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        QuicEndpoint *e = silentEndpoint();
        QuicEndpoint::s_newConnEachDialForTests << e;          // r4: 10 connections from one port, as another program
        const Endpoint at = addressOf(e);
        for (int i = 0; i < 10; ++i) e->dial(r.n->id(), r.contact.ep, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(r.n->quic()->retriesSentTo(at) >= 9, 5000);
        QCOMPARE(r.n->quic()->handshakesStarted(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.n->quic()->pendingHandshakes(), 0, 15000);   // the give-up
        const int retries = r.n->quic()->retriesSentTo(at);
        QTRY_VERIFY_WITH_TIMEOUT(r.n->quic()->retriesSentTo(at) > retries, 10000);   // a resent Initial: a Retry
        QCOMPARE(r.n->quic()->handshakesStarted(), 1);
        QCOMPARE(r.n->quic()->pendingMostForTests(), 1);
        delete e;
        Peer l(false);
        l.n->kad()->setPassiveForTests();
        QPointer<QuicConn> first = connectTo(l.n.get(), r.contact);
        QVERIFY(first);
        const Endpoint lat = addressOf(l.n->quic());
        QCOMPARE(r.n->quic()->retriesSentTo(lat), 0);
        QuicEndpoint::s_newConnEachDialForTests << l.n->quic();
        QPointer<QuicConn> second = l.n->quic()->dial(r.n->id(), r.contact.ep);   // same address and port
        QTRY_VERIFY_WITH_TIMEOUT(second && second->isReady(), 10000);
        qInfo("one forged source, Initials of 10 connections: %d handshake started, %d Retry packets (also after its give-up); "
              "a node's second connection from its port connected after %d Retry",
              1, r.n->quic()->retriesSentTo(at), r.n->quic()->retriesSentTo(lat));
        QCOMPARE(r.n->quic()->retriesSentTo(lat), 1);
        QVERIFY(first && !first->isClosed());
    }

    // the long header's connection IDs: random and cut-short packets never read past their end, never give an ID over
    // 20 bytes; such datagrams of our mask sent to a node, whole or cut, start no handshake and break nothing
    void longHeaderFuzz()
    {
        QRandomGenerator g(617);
        const auto noise = [&](int n) {
            QByteArray b(n, Qt::Uninitialized);
            for (char &c : b) c = char(g.bounded(256));
            return b;
        };
        for (int i = 0; i < 200000; ++i) {
            QByteArray p = noise(int(g.bounded(48)));
            if (!p.isEmpty() && (i & 1)) p[0] = char(quint8(p[0]) | 0x80);
            if (p.size() > 5 && (i & 2)) p[5] = char(g.bounded(24));
            if (p.size() > 30 && (i & 4)) p[6 + quint8(p[5]) % 21] = char(g.bounded(24));
            QByteArrayView d, sc;
            if (!quicLongHeaderIds(p, &d, &sc)) continue;
            QVERIFY(d.size() <= 20 && sc.size() <= 20);
            QVERIFY(d.data() >= p.constData() && d.data() + d.size() <= p.constData() + p.size());
            QVERIFY(sc.data() >= p.constData() && sc.data() + sc.size() <= p.constData() + p.size());
        }
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        QUdpSocket sock;
        QVERIFY(sock.bind(QHostAddress::LocalHost, 0));
        const QByteArray net = netIdOf(kNet), obf = obfIdOf(r.n->id());
        for (int i = 0; i < 600; ++i) {
            QByteArray q = noise(int(g.bounded(1, 1500)));
            if (i % 4) {                                     // an Initial's first bytes, then anything
                q = noise(1200 + int(g.bounded(250)));
                q[0] = char(0xc0 | g.bounded(4));
                q.replace(1, 4, QByteArray::fromHex("00000001"));
                q[5] = char(g.bounded(30));
                if (i % 3 == 0) q.truncate(int(g.bounded(1, 40)));
                else if (i % 5 == 0) q.replace(1, 4, noise(4));   // r3: another version: OpenSSL would negotiate
            }
            sock.writeDatagram(maskDatagram(net, obf, ToAcceptor, DgramKind::Handshake, q), QHostAddress::LocalHost, r.contact.ep.port);
            if (i % 50 == 0) QTest::qWait(20);
        }
        QTest::qWait(500);
        QCOMPARE(r.n->quic()->handshakesStarted(), 0);
        QCOMPARE(r.n->quic()->pendingHandshakes(), 0);
        // r3: nothing came back (no version negotiation, no Retry: none of it decrypted) and no flow was kept
        QCOMPARE(sock.hasPendingDatagrams(), false);
        QCOMPARE(r.n->quic()->flows(), 0);
        QCOMPARE(r.n->quic()->retriesSent(), 0);
        Peer l(false);
        l.n->kad()->setPassiveForTests();
        QVERIFY(connectTo(l.n.get(), r.contact));
    }

    // the guard over the whole endpoint: 200 forged sources (each its own port) start at most s_newFlowsPerSecond (r3:
    // 4) handshakes in all; every one after gets a Retry, as every connection did before the change. An honest node
    // that connects meanwhile gets through, with a Retry. A private address of the named test network is exempt from the budgets of
    // flood-protection.md 3, so the guard alone is at work here
    void guardBoundsForgedSources()
    {
        constexpr int kSources = 200;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        std::vector<QuicEndpoint *> forged;
        for (int i = 0; i < kSources; ++i) forged.push_back(silentEndpoint());
        const std::clock_t cpu0 = std::clock();
        QElapsedTimer wall;
        wall.start();
        for (QuicEndpoint *e : forged) e->dial(r.n->id(), r.contact.ep, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(r.n->quic()->retriesSent() >= kSources - QuicEndpoint::s_newFlowsPerSecond, 20000);
        const double cpu = double(std::clock() - cpu0) / CLOCKS_PER_SEC;
        const int started = r.n->quic()->handshakesStarted(), most = r.n->quic()->pendingMostForTests();
        Peer l(false);
        l.n->kad()->setPassiveForTests();
        QPointer<QuicConn> honest = connectTo(l.n.get(), r.contact);
        const int honestRetries = r.n->quic()->retriesSentTo(addressOf(l.n->quic()));
        for (QuicEndpoint *e : forged) delete e;
        qInfo("%d forged sources: %d handshakes started, at most %d pending, %d Retry packets, %.2f s CPU in %lld ms (this "
              "process makes the Initials too); an honest node %s, after %d Retry",
              kSources, started, most, r.n->quic()->retriesSent(), cpu, wall.elapsed(), honest ? "connected" : "did not connect",
              honestRetries);
        QVERIFY2(started <= QuicEndpoint::s_newFlowsPerSecond, qPrintable(QString::number(started)));
        QVERIFY2(most <= QuicEndpoint::s_newFlowsPerSecond, qPrintable(QString::number(most)));
        QVERIFY(honest);
        QVERIFY(honestRetries >= 1);
        QVERIFY(r.n->quic()->pendingMostForTests() <= QuicEndpoint::s_newFlowsPerSecond + 1);   // and the honest one
    }

    // the guard also counts handshakes running: 40 forged sources at 10 a second that never end their handshakes start
    // 16, then every new one gets a Retry (r3: the rate rule raised out of the way here; at 4 new flows a second it
    // trips first)
    void guardPendingBound()
    {
        QuicEndpoint::s_newFlowsPerSecond = 1000;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        std::vector<QuicEndpoint *> forged;
        for (int i = 0; i < 40; ++i) {
            forged.push_back(silentEndpoint());
            forged.back()->dial(r.n->id(), r.contact.ep, 30000);
            QTest::qWait(100);
        }
        QTRY_VERIFY_WITH_TIMEOUT(r.n->quic()->handshakesStarted() + r.n->quic()->retriesSent() >= 40, 10000);
        const int started = r.n->quic()->handshakesStarted(), most = r.n->quic()->pendingMostForTests();
        for (QuicEndpoint *e : forged) delete e;
        qInfo("40 forged sources at 10 a second: %d handshakes started, at most %d pending", started, most);
        QVERIFY2(most <= QuicEndpoint::s_guardFrom, qPrintable(QString::number(most)));
        QVERIFY2(started <= QuicEndpoint::s_guardFrom, qPrintable(QString::number(started)));
    }

    // a forged source can end its own handshake at once (a CLOSE in an Initial: here the endpoint deleted), so running
    // handshakes alone bound nothing: the guard counts new flows too, guarded ones included, and then holds. Five
    // rounds of 8 sources that end at once: 4 handshakes (r3: s_newFlowsPerSecond), then a Retry for every one (a
    // minute's window for the test, so the count does not depend on the runner's speed)
    void guardBoundsCycling()
    {
        QuicEndpoint::s_startWindow = 60000;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        const std::clock_t cpu0 = std::clock();
        for (int round = 1; round <= 5; ++round) {
            std::vector<QuicEndpoint *> forged;
            for (int i = 0; i < 8; ++i) {
                forged.push_back(silentEndpoint());
                forged.back()->dial(r.n->id(), r.contact.ep, 30000);
            }
            QTRY_VERIFY_WITH_TIMEOUT(r.n->quic()->handshakesStarted() + r.n->quic()->retriesSent() >= 8 * round, 10000);
            for (QuicEndpoint *e : forged) delete e;
            QTRY_COMPARE_WITH_TIMEOUT(r.n->quic()->pendingHandshakes(), 0, 10000);
        }
        qInfo("40 forged handshakes ended at once by their sources, in rounds of 8: %d started, %d Retry packets, %.2f s CPU in "
              "all (this process makes the Initials too)",
              r.n->quic()->handshakesStarted(), r.n->quic()->retriesSent(), double(std::clock() - cpu0) / CLOCKS_PER_SEC);
        QCOMPARE(r.n->quic()->handshakesStarted(), 4);          // the shipped rate, not the variable
        QVERIFY(r.n->quic()->guardedForTests());
    }

    // once the load tripped the guard it holds 10 s: 5 forged flows in one second start 4 and trip it (r3: more than
    // s_newFlowsPerSecond); their sources end them; 3 more in a later second (under the bound, nothing running) still
    // get a Retry each. So a flood above the bound meets the behaviour before the change throughout, not 4 handshakes
    // every second
    void guardHolds()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        const auto burst = [&](int n) {
            const int before = r.n->quic()->handshakesStarted() + r.n->quic()->retriesSent();
            std::vector<QuicEndpoint *> forged;
            for (int i = 0; i < n; ++i) {
                forged.push_back(silentEndpoint());
                forged.back()->dial(r.n->id(), r.contact.ep, 30000);
            }
            QTRY_VERIFY_WITH_TIMEOUT(r.n->quic()->handshakesStarted() + r.n->quic()->retriesSent() >= before + n, 10000);
            for (QuicEndpoint *e : forged) delete e;
            QTRY_COMPARE_WITH_TIMEOUT(r.n->quic()->pendingHandshakes(), 0, 10000);
        };
        burst(QuicEndpoint::s_newFlowsPerSecond + 1);
        QCOMPARE(r.n->quic()->handshakesStarted(), QuicEndpoint::s_newFlowsPerSecond);
        QTest::qWait(1500);                                 // another second, nothing running
        burst(QuicEndpoint::s_newFlowsPerSecond - 1);
        qInfo("after the guard tripped: %d handshakes started in all, %d Retry packets", r.n->quic()->handshakesStarted(),
              r.n->quic()->retriesSent());
        QCOMPARE(r.n->quic()->handshakesStarted(), QuicEndpoint::s_newFlowsPerSecond);
    }

    // flood-protection.md 3: handshakes without a token, 4 a second per host, 16 per site, 64 per block; beyond, the
    // group gets a Retry (no Initial dropped). Here the private address is not exempt and the window is a minute, so
    // the counts do not depend on the runner's speed; the guard is out of the way. Sites and blocks need more loopback
    // addresses than 127.0.0.1: Linux and Windows answer on all of 127/8; macOS only on what tools/mac/loopback.sh
    // added to lo0 (r3: tried, skipped when an address does not bind)
    void startBudgets()
    {
        QuicEndpoint::s_startWindow = 60000;
        QuicEndpoint::s_guardFrom = 1000;
        QuicEndpoint::s_newFlowsPerSecond = 1000;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        r.n->quic()->privateExempt = false;
        std::vector<QuicEndpoint *> forged;
        const auto flood = [&](const QList<QHostAddress> &from) {
            const int before = r.n->quic()->handshakesStarted() + r.n->quic()->retriesSent();
            for (const QHostAddress &a : from) {
                forged.push_back(silentEndpoint(a));
                forged.back()->dial(r.n->id(), r.contact.ep, 30000);
            }
            QTRY_VERIFY_WITH_TIMEOUT(r.n->quic()->handshakesStarted() + r.n->quic()->retriesSent() >= before + from.size(), 20000);
        };
        flood(QList<QHostAddress>(10, QHostAddress::LocalHost));   // one host, 10 ports
        QCOMPARE(r.n->quic()->handshakesStarted(), 4);
        QVERIFY(r.n->quic()->retriesSent() >= 6);
        QList<QHostAddress> site, block;
        for (int h = 2; h <= 21; ++h) site << QHostAddress(QStringLiteral("127.0.0.%1").arg(h));
        for (int s2 = 1; s2 <= 4; ++s2)
            for (int h = 1; h <= 16; ++h) block << QHostAddress(QStringLiteral("127.0.%1.%2").arg(QString::number(s2), QString::number(h)));
        for (const QHostAddress &a : site + block) {
            QUdpSocket probe;
            if (!probe.bind(a, 0)) {
                for (QuicEndpoint *e : forged) delete e;
                QSKIP(qPrintable(QStringLiteral("the host's budget held; %1 does not bind here, so no site or block").arg(a.toString())));
            }
        }
        flood(site);                                         // its site: 16 with the 4 above
        QCOMPARE(r.n->quic()->handshakesStarted(), 16);
        flood(block);                                        // its block: 64 with the 16 above
        QCOMPARE(r.n->quic()->handshakesStarted(), 64);
        qInfo("handshakes started without a token: %d, Retry packets: %d", r.n->quic()->handshakesStarted(), r.n->quic()->retriesSent());
        for (QuicEndpoint *e : forged) delete e;
    }

    // a peer announcing an idle timeout under 30 s (here the dialling node, 12 s): the connection kept for nothing is
    // closed with CLOSED, ours (a tenth before that timeout; OpenSSL's own timeout would end it without a code), and
    // without a PING (its PING would be due at 6 s). r3: the time only bounded loosely, a busy runner's timers are late
    void lapseUnderShorterIdle()
    {
        QuicEndpoint::s_idleTimeoutForTests = 12000;
        Peer r(true), c(true);
        r.n->kad()->setPassiveForTests();
        c.n->kad()->setPassiveForTests();
        QPointer<QuicConn> conn = connectTo(c.n.get(), r.contact);
        QVERIFY(conn);
        int code = -2;
        connect(conn, &QuicConn::closed, this, [&](int x, bool) { code = x; });
        KadRequestMsg m;
        m.target = randomBytes(16);
        m.want = 1;
        QElapsedTimer t;
        t.start();
        QCOMPARE(ask(c.n.get(), conn, m), int(Msg::KadAnswer));
        QTest::qWait(1000);                                 // OpenSSL's own ACK and PING after an exchange are not idle
        frames()[r.n->quic()] = Frames();
        frames()[c.n->quic()] = Frames();
        QTRY_VERIFY_WITH_TIMEOUT(!conn, 40000);
        const qint64 ms = t.elapsed();
        const qint64 pings = frames()[r.n->quic()].sentN.value(QStringLiteral("ping")) + frames()[c.n->quic()].sentN.value(QStringLiteral("ping"));
        qInfo("idle timeout 12 s: closed after %lld ms with code %d, %lld PINGs; the accepting node sent %s; the dialling node sent %s",
              ms, code, pings, qPrintable(frames()[r.n->quic()].show(true)), qPrintable(frames()[c.n->quic()].show(true)));
        QCOMPARE(code, int(CloseNormal));
        QVERIFY2(ms < 25000, qPrintable(QString::number(ms)));
        QCOMPARE(pings, 0);
    }

    // a connection within 5 s of its lapse close is not handed out by reach() (a request on it could meet the peer's
    // CLOSED): it is closed and a new one dialled. Before that it is handed out as it is
    void reachSkipsNearEnd()
    {
        Peer r(true), c(true);
        r.n->kad()->setPassiveForTests();
        c.n->kad()->setPassiveForTests();
        QPointer<QuicConn> conn = connectTo(c.n.get(), r.contact);
        QVERIFY(conn);
        KadRequestMsg m;
        m.target = randomBytes(16);
        m.want = 1;
        QCOMPARE(ask(c.n.get(), conn, m), int(Msg::KadAnswer));
        QTest::qWait(15000);
        QCOMPARE(connectTo(c.n.get(), r.contact).data(), conn.data());   // 15 s quiet: the same one
        QTest::qWait(8000);                                 // 23 s: within 5 s of 27
        const qint64 out = c.v("connOut");
        QPointer<QuicConn> fresh = connectTo(c.n.get(), r.contact);
        QVERIFY(fresh);
        QVERIFY(fresh.data() != conn.data());
        QVERIFY(!conn || conn->isClosed());
        QCOMPARE(c.v("connOut"), out + 1);
        QCOMPARE(ask(c.n.get(), fresh, m), int(Msg::KadAnswer));
    }

    // a request on a connection quiet for a while that meets the peer's CLOSED (both closed it at once) goes again on a
    // new connection, once, and the caller sees the answer; on a connection in use the CLOSED is a failure as before
    void requestRetriedAfterClosed()
    {
        Peer r(true), c(true);
        r.n->kad()->setPassiveForTests();
        c.n->kad()->setPassiveForTests();
        KadRequestMsg m;
        m.target = randomBytes(16);
        m.want = 1;
        const auto race = [&](int quietMs) {
            QPointer<QuicConn> conn = connectTo(c.n.get(), r.contact);
            if (!conn) return -2;
            if (ask(c.n.get(), conn, m) != int(Msg::KadAnswer)) return -3;
            QTest::qWait(quietMs);
            QPointer<QuicConn> back = r.n->connectionTo(c.n->id());
            if (!back) return -4;
            int type = 0;
            bool done = false;
            c.n->request(conn, Msg::KadRequest, m.encode(), 5000, [&](int t, const QByteArray &) { type = t; done = true; });
            back->close(CloseNormal);                       // the peer's CLOSED crosses the request
            for (int i = 0; i < 400 && !done; ++i) QTest::qWait(25);
            return type;
        };
        QCOMPARE(race(12000), int(Msg::KadAnswer));
        QCOMPARE(c.n->requestsRetried(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(r.n->sessions(), 1, 5000);
        r.n->connectionTo(c.n->id())->close(CloseNormal);
        QTRY_COMPARE_WITH_TIMEOUT(c.n->sessions(), 0, 5000);
        QCOMPARE(race(500), -1);                             // in use: not quiet
        QCOMPARE(c.n->requestsRetried(), 1);
    }

    // ---------------------------------------------------------------- [ed3kidle-617] r3: forged Initials at a peer's port

    // a node dials from its one port (its Kad records publish it); a spoofer sends forged Initials of new connections
    // from that address and port, one every 1 s, 100 ms or 10 ms, from before the node's first dial on. Each of the
    // node's four dials (each after the last connection closed) connects within the dial timeout
    void victimUnderForgedInitials_data()
    {
        QTest::addColumn<int>("everyMs");
        QTest::addColumn<bool>("retryAlways");
        QTest::newRow("1 s") << 1000 << false;
        QTest::newRow("100 ms") << 100 << false;
        QTest::newRow("10 ms") << 10 << false;
        QTest::newRow("10 ms, Retry always (6.16)") << 10 << true;
    }
    void victimUnderForgedInitials()
    {
        QFETCH(int, everyMs);
        QFETCH(bool, retryAlways);
        if (retryAlways) QuicEndpoint::s_guardFrom = 0;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        const auto pool = forgedInitials(r.n->id(), qMin(400, 5000 / everyMs + 2));
        auto *s = new QUdpSocket;
        QVERIFY(s->bind(QHostAddress::LocalHost, 0));
        const Endpoint at = Endpoint::from(QHostAddress::LocalHost, s->localPort());
        Node::Options o;
        o.network = kNet;
        o.agent = "leaf";
        auto victim = std::make_unique<Node>(Identity::generate(), o);
        victim->start(s);                                    // it reads what comes back to the forged ones too
        victim->kad()->setPassiveForTests();
        int sent = 0;
        QTimer flood;
        flood.setTimerType(Qt::PreciseTimer);
        connect(&flood, &QTimer::timeout, this, [&] { sendFrom(s, pool[sent++ % pool.size()], r.contact); });
        sendFrom(s, pool[sent++], r.contact);               // the spoofer comes first
        flood.start(everyMs);
        QTest::qWait(qMin(everyMs, 300) + 50);
        QStringList times;
        int ok = 0;
        for (int k = 0; k < 4; ++k) {
            QElapsedTimer t;
            t.start();
            QPointer<QuicConn> c;
            bool called = false;
            victim->reach(PeerAddr{r.n->id(), r.contact.ep, {}}, [&](QuicConn *x) { c = x; called = true; }, 10000);
            QTRY_VERIFY_WITH_TIMEOUT(called, 15000);
            times << QString::number(t.elapsed());
            ok += c && t.elapsed() < 10000;
            if (c) c->close(CloseNormal);
            QTest::qWait(300);
        }
        flood.stop();
        qInfo("a forged Initial every %d ms from the node's address and port (%d sent): the node's dials took %s ms (%d of 4 within "
              "10 s); the target started %d handshakes, at most %d pending, sent %d Retry packets to that address",
              everyMs, sent, qPrintable(times.join(QLatin1Char(' '))), ok, r.n->quic()->handshakesStarted(),
              r.n->quic()->pendingMostForTests(), r.n->quic()->retriesSentTo(at));
        victim->shutdown();
        QCOMPARE(ok, 4);
    }

    // the worst moment: a forged Initial comes while the node's own handshake runs at the target (sent from the node's
    // port right after the node's first flight left, so the target takes it before the node can answer). The node's
    // handshake goes on and connects; the forged Initial gets a Retry
    void forgedDuringVictimHandshake()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        const auto pool = forgedInitials(r.n->id(), 1);
        auto *s = new QUdpSocket;
        QVERIFY(s->bind(QHostAddress::LocalHost, 0));
        Node::Options o;
        o.network = kNet;
        o.agent = "leaf";
        auto victim = std::make_unique<Node>(Identity::generate(), o);
        victim->start(s);
        victim->kad()->setPassiveForTests();
        bool forged = false;
        QuicEndpoint::s_sentForTests = [&](const QuicEndpoint *who, const Endpoint &to, qint64) {
            if (who != victim->quic() || to != r.contact.ep || forged) return;
            forged = true;
            QTimer::singleShot(0, this, [&] { sendFrom(s, pool[0], r.contact); });   // after the rest of its flight
        };
        QElapsedTimer t;
        t.start();
        QPointer<QuicConn> c;
        bool called = false;
        victim->reach(PeerAddr{r.n->id(), r.contact.ep, {}}, [&](QuicConn *x) { c = x; called = true; }, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(called, 15000);
        QuicEndpoint::s_sentForTests = nullptr;
        const qint64 ms = t.elapsed();
        qInfo("a forged Initial during the node's handshake: the node %s after %lld ms; the target started %d handshakes, "
              "%d Retry packets", c ? "connected" : "failed", ms, r.n->quic()->handshakesStarted(), r.n->quic()->retriesSent());
        victim->shutdown();
        QVERIFY(forged);
        QVERIFY(c);
        QVERIFY2(ms < 10000, qPrintable(QString::number(ms)));
    }

    // a proven flow (the node's live connection) and 100 forged Initials from its address and port: none starts a
    // handshake (each gets a Retry), the live connection answers every request meanwhile, and the node's own second
    // connection from that port (a Retry first) connects
    void provenFlowUnderForged()
    {
        Peer r(true), c(true);
        r.n->kad()->setPassiveForTests();
        c.n->kad()->setPassiveForTests();
        QPointer<QuicConn> conn = connectTo(c.n.get(), r.contact);
        QVERIFY(conn);
        const auto pool = forgedInitials(r.n->id(), 100);
        auto *s = c.n->quic()->findChild<QUdpSocket *>();
        QVERIFY(s);
        const Endpoint at = addressOf(c.n->quic());
        const int started = r.n->quic()->handshakesStarted();
        int sent = 0;
        QTimer flood;
        flood.setTimerType(Qt::PreciseTimer);
        connect(&flood, &QTimer::timeout, this, [&] {
            if (sent < pool.size()) sendFrom(s, pool[sent++], r.contact);
        });
        flood.start(5);
        KadRequestMsg m;
        m.target = randomBytes(16);
        m.want = 1;
        int answers = 0;
        for (int k = 0; k < 10; ++k) answers += ask(c.n.get(), conn, m) == int(Msg::KadAnswer);
        QTRY_COMPARE_WITH_TIMEOUT(sent, int(pool.size()), 10000);
        flood.stop();
        QTest::qWait(300);
        const int forgedStarts = r.n->quic()->handshakesStarted() - started;
        const int retries = r.n->quic()->retriesSentTo(at);
        QPointer<QuicConn> second = c.n->quic()->dial(r.n->id(), r.contact.ep);
        QTRY_VERIFY_WITH_TIMEOUT(second && second->isReady(), 5000);
        qInfo("100 forged Initials on a live connection's flow: %d handshakes started for them, %d Retry packets; the live "
              "connection answered %d of 10 requests meanwhile; a second connection from that port connected after %d Retry",
              forgedStarts, retries, answers, r.n->quic()->retriesSentTo(at) - retries);
        QCOMPARE(answers, 10);
        QCOMPARE(forgedStarts, 0);
        QVERIFY2(retries >= 95, qPrintable(QString::number(retries)));
        QVERIFY(conn && !conn->isClosed());
    }

    // r3: once its handshake completed, the listener without validation takes no Initial: the honest client's first
    // Initial sent again from its address (on-path, captured by a relay between the two) after the connection was
    // ready gets a Retry (OpenSSL had dropped that connection ID by then and would start a second connection
    // without validation); the connection goes on
    void openTakesNoInitialOnceReady()
    {
        Peer r(true), c(false);
        r.n->kad()->setPassiveForTests();
        c.n->kad()->setPassiveForTests();
        QUdpSocket front, back;                              // c -> front, back -> r, and the answers the other way
        QVERIFY(front.bind(QHostAddress::LocalHost, 0));
        QVERIFY(back.bind(QHostAddress::LocalHost, 0));
        quint16 cPort = 0;
        QList<QByteArray> first;                             // what c sent before the first answer: its Initial
        bool answered = false;
        connect(&front, &QUdpSocket::readyRead, this, [&] {
            while (front.hasPendingDatagrams()) {
                QByteArray d(int(front.pendingDatagramSize()), Qt::Uninitialized);
                QHostAddress a;
                front.readDatagram(d.data(), d.size(), &a, &cPort);
                if (!answered) first << d;
                back.writeDatagram(d, QHostAddress::LocalHost, r.contact.ep.port);
            }
        });
        connect(&back, &QUdpSocket::readyRead, this, [&] {
            while (back.hasPendingDatagrams()) {
                QByteArray d(int(back.pendingDatagramSize()), Qt::Uninitialized);
                back.readDatagram(d.data(), d.size());
                answered = true;
                if (cPort) front.writeDatagram(d, QHostAddress::LocalHost, cPort);
            }
        });
        QPointer<QuicConn> conn = connectTo(c.n.get(), Contact{r.n->id(), Endpoint::from(QHostAddress::LocalHost, front.localPort())});
        QVERIFY(conn);
        QVERIFY(!first.isEmpty());
        const Endpoint relay = Endpoint::from(QHostAddress::LocalHost, back.localPort());
        QCOMPARE(r.n->quic()->handshakesStarted(), 1);
        QCOMPARE(r.n->quic()->retriesSentTo(relay), 0);
        QTest::qWait(300);
        for (const QByteArray &d : std::as_const(first)) back.writeDatagram(d, QHostAddress::LocalHost, r.contact.ep.port);
        QTRY_VERIFY_WITH_TIMEOUT(r.n->quic()->retriesSentTo(relay) >= 1, 3000);
        KadRequestMsg m;
        m.target = randomBytes(16);
        m.want = 1;
        qInfo("the client's first Initial again after the handshake: %d handshakes started in all, %d Retry packets",
              r.n->quic()->handshakesStarted(), r.n->quic()->retriesSentTo(relay));
        QCOMPARE(r.n->quic()->handshakesStarted(), 1);
        QCOMPARE(ask(c.n.get(), conn, m), int(Msg::KadAnswer));
    }

    // r3: what a dialling connection takes of the long-header packets before the server's own: a Retry only with
    // the integrity tag of its first Initial's destination ID (RFC 9001 5.8; the vector of RFC 9001 A.4), never a
    // version negotiation, also when coalesced behind another packet (quicForeignControl)
    void foreignControlPackets()
    {
        const QByteArray odcid = QByteArray::fromHex("8394c8f03e515708");
        const QByteArray retry = QByteArray::fromHex("ff000000010008f067a5502a4262b5746f6b656e04a265ba2eff4d829058fb3f0f2496ba");
        QCOMPARE(quicForeignControl(retry, odcid), false);
        QCOMPARE(quicForeignControl(retry, QByteArray::fromHex("8394c8f03e515709")), true);
        QCOMPARE(quicForeignControl(retry, {}), true);
        QByteArray flipped = retry;
        flipped[12] = char(flipped[12] ^ 1);                 // the token
        QCOMPARE(quicForeignControl(flipped, odcid), true);
        const QByteArray vn = QByteArray::fromHex("c00000000008f067a5502a4262b50400000001");
        QCOMPARE(quicForeignControl(vn, odcid), true);
        // a Handshake packet (type 2) of 4 bytes of payload, then the Retry coalesced behind it
        const QByteArray hs = QByteArray::fromHex("e00000000108f067a5502a4262b50004") + QByteArray(4, 'x');
        QCOMPARE(quicForeignControl(hs, odcid), false);
        QCOMPARE(quicForeignControl(hs + retry, odcid), false);
        QCOMPARE(quicForeignControl(hs + flipped, odcid), true);
        QCOMPARE(quicForeignControl(hs + vn, odcid), true);
        // an Initial (type 0) with a token of 2 bytes, then the forged one
        const QByteArray in = QByteArray::fromHex("c00000000108f067a5502a4262b500") + QByteArray::fromHex("02aaaa") + QByteArray::fromHex("04") + QByteArray(4, 'y');
        QCOMPARE(quicForeignControl(in + flipped, odcid), true);
        QCOMPARE(quicForeignControl(in.first(10), odcid), false);   // cut short: OpenSSL takes nothing of it either
    }

    // r3 (M1): forged sources at the rate the guard lets through, each its own port: "silent" sends a client's Initial
    // and never answers, the handshake waits for its 10 s give-up (so the 16 running trip the guard after 4 s at 4 a
    // second; r4: 1.5 a second never reaches them, the worst rate: the table at the head of this file); "closing"
    // ends its handshake at once (deleted: a CLOSE). Against
    // Retry always (6.16): what goes out to the forged sources, CPU, memory. MX_FLOOD_SECONDS runs it longer, with the
    // RSS and the heap in use (glibc) every 30 s; from 2 min on the second half must add no more than 2 MB, and once
    // the flows are freed (20 s after) the heap must be back within 1 MB of where it started
    void floodBelowGuard_data()
    {
        QTest::addColumn<bool>("silent");
        QTest::addColumn<int>("everyMs");
        QTest::addColumn<bool>("retryAlways");
        QTest::newRow("silent, 4 a second") << true << 250 << false;
        QTest::newRow("silent, 1.5 a second") << true << 667 << false;
        QTest::newRow("silent, 4 a second, Retry always (6.16)") << true << 250 << true;
        QTest::newRow("closing, 4 a second") << false << 250 << false;
        QTest::newRow("closing, 4 a second, Retry always (6.16)") << false << 250 << true;
    }
    void floodBelowGuard()
    {
        QFETCH(bool, silent);
        QFETCH(int, everyMs);
        QFETCH(bool, retryAlways);
        const int envSeconds = qEnvironmentVariableIntValue("MX_FLOOD_SECONDS");
        const int seconds = envSeconds > 0 ? envSeconds : 8;
        if (retryAlways) QuicEndpoint::s_guardFrom = 0;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        const auto pool = silent ? forgedInitials(r.n->id(), 40) : QList<QList<QByteArray>>();
        QTest::qWait(300);
        const double c0 = revCpuMs();
        const qint64 m0 = revRssKb(), out0 = r.v("wire.out"), in0 = r.v("wire.in"), h0 = heapKb();
        QList<QPair<qint64, QUdpSocket *>> live;             // a silent source keeps its port 12 s, past the give-up
        QStringList rss, heap;
        qint64 rssMid = 0;
        QElapsedTimer t;
        t.start();
        int sources = 0;
        while (t.elapsed() < seconds * 1000) {
            if (silent) {
                auto *s = new QUdpSocket;
                if (!s->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
                sendFrom(s, pool[sources % pool.size()], r.contact);
                live << qMakePair(t.elapsed(), s);
                while (!live.isEmpty() && t.elapsed() - live.first().first > 12000) delete live.takeFirst().second;
            } else {
                QuicEndpoint *e = silentEndpoint();
                QPointer<QuicConn> c = e->dial(r.n->id(), r.contact.ep, 30000);
                QTest::qWait(3);
                if (c) c->close(CloseNormal);
                QTest::qWait(2);
                delete e;
            }
            ++sources;
            if (seconds >= 60 && sources % (30000 / everyMs) == 0) {
                rss << QString::number(revRssKb() - m0);
                heap << QString::number(heapKb() - h0);
                if (t.elapsed() <= seconds * 500) rssMid = revRssKb() - m0;
            }
            while (t.elapsed() < qint64(sources) * everyMs) QTest::qWait(2);
        }
        for (auto &x : live) delete x.second;
        QTest::qWait(seconds >= 60 ? 20000 : 1000);
        const double cpu = revCpuMs() - c0;
        const qint64 heapEnd = heapKb() - h0;
        const qint64 out = r.v("wire.out") - out0, in = r.v("wire.in") - in0, rssEnd = revRssKb() - m0;
        qInfo("%s forged sources every %d ms, %s, %d s: %d sources, %d handshakes started, %d Retry packets; the node took %lld B "
              "and sent %lld B to them (%.2f KB/s, %.2f times what came); process CPU %.0f ms (%.1f ms/s, the Initials made here "
              "too), RSS %+lld KB, heap in use %+lld KB%s%s%s%s",
              silent ? "silent" : "closing", everyMs, retryAlways ? "Retry always" : "as now", seconds, sources,
              r.n->quic()->handshakesStarted(), r.n->quic()->retriesSent(), in, out, double(out) / 1024.0 / seconds,
              in ? double(out) / double(in) : 0.0, cpu, cpu / seconds, rssEnd, heapEnd, rss.isEmpty() ? "" : "; RSS every 30 s: ",
              qPrintable(rss.join(QLatin1Char(' '))), heap.isEmpty() ? "" : "; heap every 30 s: ", qPrintable(heap.join(QLatin1Char(' '))));
        if (retryAlways) QCOMPARE(r.n->quic()->handshakesStarted(), 0);
        QVERIFY2(r.n->quic()->handshakesStarted() <= QuicEndpoint::s_newFlowsPerSecond * (seconds + 1),
                 qPrintable(QString::number(r.n->quic()->handshakesStarted())));
        QVERIFY2(out <= 3 * in, qPrintable(QStringLiteral("%1 of %2").arg(out).arg(in)));
#ifndef __SANITIZE_ADDRESS__                                // ASan holds freed memory back (its quarantine, 256 MB)
        if (seconds >= 120) QVERIFY2(rssEnd - rssMid < 2048, qPrintable(rss.join(QLatin1Char(' '))));
#endif
        if (seconds >= 60) QVERIFY2(heapEnd < 1024, qPrintable(heap.join(QLatin1Char(' '))));
    }

    // r3: the message IDs of pieces (4.3) are remembered per address for 4 s only (r4: was 3): 1,000 forged sources,
    // each its own port, a Retry to each, leave nothing 4 s later (it kept up to 4,096 addresses for good: 0.7 MB)
    void msgIdsForgetAddresses()
    {
        MsgIds ids;
        for (int i = 0; i < 1000; ++i) QVERIFY(ids.pick(Endpoint::from(QHostAddress::LocalHost, quint16(20000 + i)).wire(), 10) >= 0);
        QCOMPARE(ids.addresses(), 1000);
        QVERIFY(ids.pick(Endpoint::from(QHostAddress::LocalHost, 19999).wire(), 10 + 3999) >= 0);   // a forget runs
        QCOMPARE(ids.addresses(), 1001);                     // r4: 3,999 ms is not yet 4 s
        QVERIFY(ids.pick(Endpoint::from(QHostAddress::LocalHost, 19998).wire(), 10 + 3999 + 4000) >= 0);   // the next
        QCOMPARE(ids.addresses(), 1);
    }

    // r3: Node::Options::privateExempt reaches the endpoint's start budgets: 6 sources at 127.0.0.1 (6 ports), the
    // rate rule out of the way, start 6 handshakes when local addresses are exempt (the default), 4 (one host's
    // budget) when not
    void privateExemptOption()
    {
        QuicEndpoint::s_newFlowsPerSecond = 1000;
        for (const bool exempt : {true, false}) {
            Peer r(true, exempt);
            r.n->kad()->setPassiveForTests();
            QCOMPARE(r.n->quic()->privateExempt, exempt);
            std::vector<QuicEndpoint *> forged;
            for (int i = 0; i < 6; ++i) {
                forged.push_back(silentEndpoint());
                forged.back()->dial(r.n->id(), r.contact.ep, 30000);
            }
            QTRY_VERIFY_WITH_TIMEOUT(r.n->quic()->handshakesStarted() + r.n->quic()->retriesSent() >= 6, 10000);
            QTest::qWait(200);
            qInfo("local addresses %s: %d handshakes started, %d Retry packets", exempt ? "exempt" : "counted",
                  r.n->quic()->handshakesStarted(), r.n->quic()->retriesSent());
            QCOMPARE(r.n->quic()->handshakesStarted(), exempt ? 6 : 4);
            for (QuicEndpoint *e : forged) delete e;
        }
    }

    // r4: ... and the node's limit of 30 connections a minute from one host: 31 nodes at 127.0.0.1 that complete their
    // handshakes all get in when local addresses are exempt (the default), the 31st is refused BUSY when not
    void privateExemptIncoming()
    {
        QuicEndpoint::s_newFlowsPerSecond = 1000;
        for (const bool exempt : {true, false}) {
            Peer r(true, exempt);
            r.n->kad()->setPassiveForTests();
            std::vector<std::unique_ptr<QuicEndpoint>> nodes;
            int ready = 0, busy = 0;
            for (int i = 0; i < 31; ++i) {
                nodes.push_back(std::make_unique<QuicEndpoint>(Identity::generate(), kNet));
                auto *s = new QUdpSocket;
                QVERIFY(s->bind(QHostAddress::LocalHost, 0));
                nodes.back()->setSocket(s);
                QuicConn *c = nodes.back()->dial(r.n->id(), r.contact.ep, 10000);
                connect(c, &QuicConn::ready, this, [&] { ++ready; });
                connect(c, &QuicConn::closed, this, [&](int code, bool) { busy += code == int(CloseBusy); });
                QTRY_COMPARE_WITH_TIMEOUT(ready, i + 1, 5000);
            }
            QTest::qWait(500);
            qInfo("local addresses %s: 31 connections from one host, %d refused BUSY", exempt ? "exempt" : "counted", busy);
            QCOMPARE(busy, exempt ? 0 : 1);
        }
    }

    // ---------------------------------------------------------------- [rev-ed3kidle-617] the reviewer's rows

    // [rev-ed3kidle-617] a forged source: one address and port that sends Initials of many connections (each a new
    // destination connection ID) and never answers. Before the change each got a Retry and no handshake work; the guard
    // must still bound the handshakes such a source starts: at most s_guardFrom pending at once
    void revForgedFlowBounded()
    {
        constexpr int kInitials = 48;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        auto *e = new QuicEndpoint(Identity::generate(), kNet);
        auto *sock = new QUdpSocket;
        QVERIFY(sock->bind(QHostAddress::LocalHost, 0));
        e->setSocket(sock);
        QObject::disconnect(sock, &QUdpSocket::readyRead, e, nullptr);   // it never reads an answer
        for (int i = 0; i < kInitials; ++i) e->dial(r.n->id(), r.contact.ep, 30000);
        int most = 0;
        for (int i = 0; i < 40; ++i) {
            QTest::qWait(50);
            most = qMax(most, r.n->quic()->pendingHandshakes());
        }
        qInfo("%d Initials of one forged source and port: %d handshakes pending at most at the accepting node (guard from %d)",
              kInitials, most, QuicEndpoint::s_guardFrom);
        delete e;
        QVERIFY2(most <= QuicEndpoint::s_guardFrom, qPrintable(QString::number(most)));
    }

    // [rev-ed3kidle-617] the guard comes on at s_guardFrom pending handshakes and goes off again once they ended (the
    // count falls on the 10 s give-up; r2: here at once, the forged endpoints deleted send their CLOSE, and the guard
    // holds 10 s after the load): a new address then is served without a Retry again
    void revGuardFallsBack()
    {
        QuicEndpoint::s_guardFrom = 2;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        std::vector<QuicEndpoint *> forged;
        for (int i = 0; i < 2; ++i) {                        // two forged sources, one Initial each
            auto *e = new QuicEndpoint(Identity::generate(), kNet);
            auto *sock = new QUdpSocket;
            QVERIFY(sock->bind(QHostAddress::LocalHost, 0));
            e->setSocket(sock);
            QObject::disconnect(sock, &QUdpSocket::readyRead, e, nullptr);
            e->dial(r.n->id(), r.contact.ep, 30000);
            forged.push_back(e);
        }
        QTRY_COMPARE_WITH_TIMEOUT(r.n->quic()->pendingHandshakes(), 2, 5000);
        // [ed3kidle-617] r2: the Retry packets an honest connection got, not its bytes (a resend moves those)
        const auto retriesFor = [&](int *n) {
            Peer l(false);
            l.n->kad()->setPassiveForTests();
            QPointer<QuicConn> c = connectTo(l.n.get(), r.contact);
            QVERIFY(c);
            *n = r.n->quic()->retriesSentTo(addressOf(l.n->quic()));
        };
        int guarded = 0, open = 0;
        retriesFor(&guarded);
        for (QuicEndpoint *e : forged) delete e;            // r2: no Initial resent after the accepting side gave up
        QElapsedTimer t;
        t.start();
        QTRY_VERIFY_WITH_TIMEOUT(!r.n->quic()->guardedForTests(), 20000);   // r2: the guard's state (10 s after the load)
        const qint64 held = t.elapsed();
        retriesFor(&open);
        qInfo("Retry packets to an honest node with the guard on: %d, after the forged ones ended (%lld ms later): %d", guarded, held, open);
        QVERIFY(guarded >= 1);
        QCOMPARE(open, 0);
    }

    // [rev-ed3kidle-617] 4.4 counts what goes on the wire, this layer's header, padding and fragments included, not the
    // QUIC datagram: with the factor 1 for the test a server flight (a 1,200-byte QUIC datagram plus our header) may not
    // go out for one client Initial (1,200 bytes of QUIC); with 2, one flight but not more than twice the QUIC bytes
    void revAmplificationCountsWire_data()
    {
        QTest::addColumn<int>("factor");
        QTest::newRow("1") << 1;
        QTest::newRow("2") << 2;
    }
    void revAmplificationCountsWire()
    {
        QFETCH(int, factor);
        QuicEndpoint::s_amplificationFactor = factor;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        auto *e = new QuicEndpoint(Identity::generate(), kNet);
        auto *sock = new QUdpSocket;
        QVERIFY(sock->bind(QHostAddress::LocalHost, 0));
        e->setSocket(sock);
        QObject::disconnect(sock, &QUdpSocket::readyRead, e, nullptr);
        const Endpoint from = Endpoint::from(QHostAddress::LocalHost, sock->localPort());
        qint64 back = 0;
        bool gone = false;
        QuicEndpoint::s_sentForTests = [&](const QuicEndpoint *who, const Endpoint &to, qint64 n) {
            if (who == e && !gone) {
                QTimer::singleShot(0, [&] {
                    if (gone) return;
                    gone = true;
                    delete e;
                });
            } else if (who == r.n->quic() && to == from) {
                back += n;
            }
        };
        e->dial(r.n->id(), r.contact.ep, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(gone, 5000);
        QTest::qWait(3000);
        QuicEndpoint::s_sentForTests = nullptr;
        constexpr qint64 quicIn = 1200;                      // the client's Initial datagram, padded to 1,200 bytes
        qInfo("factor %d: one Initial (1,200 B of QUIC) brought %lld B back on the wire, %d datagrams held back", factor,
              back, r.n->quic()->heldBackForTests());
        QVERIFY2(back <= factor * quicIn, qPrintable(QStringLiteral("%1 of %2").arg(QString::number(back), QString::number(quicIn))));
        if (factor == 2) QVERIFY(back > 0);
    }

    // [rev-ed3kidle-617] a relay reservation is kept (4.1: PING for a relay reservation, 9.4): the leaf's connection to
    // its relay lives past the 27 s of a connection kept for nothing, on both sides, with nothing on it
    void revRelayNotLapsed()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        Node::Options o;
        o.network = kNet;
        o.assumeClosed = true;
        auto leaf = std::make_unique<Node>(Identity::generate(), o);
        auto *s = new QUdpSocket;
        QVERIFY(s->bind(QHostAddress::LocalHost, 0));
        leaf->start(s);
        leaf->kad()->addSeed(r.contact, true);
        QTRY_COMPARE_WITH_TIMEOUT(leaf->relays().size(), 1, 15000);
        leaf->kad()->setPassiveForTests();                  // from here nothing else uses the connection
        QPointer<QuicConn> mine = leaf->connectionTo(r.n->id());
        QPointer<QuicConn> theirs = r.n->connectionTo(leaf->id());
        QVERIFY(mine && theirs);
        frames()[r.n->quic()] = Frames();
        frames()[leaf->quic()] = Frames();
        QTest::qWait(36000);
        qInfo("relay connection after 36 s: leaf side %s, relay side %s; the leaf sent %s; the relay sent %s", mine ? "open" : "closed",
              theirs ? "open" : "closed", qPrintable(frames()[leaf->quic()].show(true)), qPrintable(frames()[r.n->quic()].show(true)));
        QVERIFY(mine && !mine->isClosed());
        QVERIFY(theirs && !theirs->isClosed());
        QCOMPARE(leaf->relays().size(), 1);
        leaf->shutdown();
    }

    // [rev-ed3kidle-617] the dial-back memory is per node ID, not per address: two nodes at one address (a carrier NAT,
    // here the loopback) are each dialled back once
    void revDialBackPerNode()
    {
        Peer r(true), l1(false), l2(false);
        r.n->kad()->setPassiveForTests();
        l1.n->kad()->setPassiveForTests();
        l2.n->kad()->setPassiveForTests();
        int n = 0;
        for (Peer *l : {&l1, &l2}) {
            QPointer<QuicConn> conn = connectTo(l->n.get(), r.contact);
            QVERIFY(conn);
            QuicConn *in = r.n->connectionTo(l->n->id());
            QVERIFY(in && !in->weDialled());
            QVERIFY(r.n->kad()->wouldInsertForTests({l->n->id(), in->remote()}, true));
            HelloMsg h;
            h.caps = CapRouter;
            h.nat = 1;
            h.ep4 = in->remote().wire();
            r.n->kad()->onSession(in, h);
            QCOMPARE(r.n->kad()->dialBacks(), ++n);
        }
    }

    // [rev-ed3kidle-617] a connection kept for nothing still carries an exchange that starts after 10 s of quiet (the
    // guard at the top of pump()), from either side, and its answer comes at once, not at the 27 s close
    void revExchangeAfterQuiet()
    {
        Peer r(true), c(true);
        r.n->kad()->setPassiveForTests();
        c.n->kad()->setPassiveForTests();
        QPointer<QuicConn> conn = connectTo(c.n.get(), r.contact);
        QVERIFY(conn);
        KadRequestMsg m;
        m.target = randomBytes(16);
        m.want = 1;
        QCOMPARE(ask(c.n.get(), conn, m), int(Msg::KadAnswer));
        QTest::qWait(12000);                                // both sides lapsing, nothing in for 12 s
        QVERIFY(conn);
        QElapsedTimer t;
        t.start();
        QCOMPARE(ask(c.n.get(), conn, m), int(Msg::KadAnswer));
        const qint64 dialler = t.elapsed();
        QTest::qWait(12000);
        QPointer<QuicConn> back = r.n->connectionTo(c.n->id());
        QVERIFY(back);
        t.restart();
        QCOMPARE(ask(r.n.get(), back, m), int(Msg::KadAnswer));
        const qint64 acceptor = t.elapsed();
        qInfo("an exchange after 12 s of quiet took %lld ms from the dialling side, %lld ms from the accepting side", dialler, acceptor);
        QVERIFY2(dialler < 3000 && acceptor < 3000, qPrintable(QStringLiteral("%1 %2").arg(QString::number(dialler), QString::number(acceptor))));
    }
    // ---------------------------------------------------------------- [rev-ed3kidle-617 r2] the reviewer's rows, round 2

    // [rev-ed3kidle-617 r2] what the process spent (CPU ms) and holds (RSS KB)
    static double revCpuMs()
    {
        timespec ts{};
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
        return double(ts.tv_sec) * 1000.0 + double(ts.tv_nsec) / 1e6;
    }
    static qint64 revRssKb()
    {
#ifdef Q_OS_MACOS
        // [mac-617] the resident size now, as /proc/self/statm says it on Linux (macOS has no /proc: it said +0 KB)
        mach_task_basic_info_data_t info{};
        mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
        if (::task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return 0;
        return qint64(info.resident_size / 1024);
#else
        QFile f(QStringLiteral("/proc/self/statm"));
        if (!f.open(QIODevice::ReadOnly)) return 0;
        return f.readAll().split(' ').value(1).toLongLong() * 4;
#endif
    }
    static qint64 heapKb()                                  // [ed3kidle-617] r3: glibc's heap in use; 0 elsewhere
    {
#ifdef __GLIBC__
        return qint64(mallinfo2().uordblks / 1024);
#else
        return 0;
#endif
    }
    static int revSeconds(int dflt)
    {
        const int s = qEnvironmentVariableIntValue("MX_REV_SECONDS");
        return s > 0 ? s : dflt;
    }

    // [rev-ed3kidle-617 r2] 1(i): ONE forged address and port cycles handshakes as fast as it can: each Initial's
    // connection is ended at once by its own CLOSE (OpenSSL's client, shut down during its handshake), then the next
    // Initial comes with a new connection ID, and the flow is decided anew. Without budgets (the loopback is exempt in
    // the named network) the rate rule must bound it to s_guardFrom handshakes, then Retry; with the host budget (not
    // exempt) to 4 a second. Against "Retry always" (6.16) for the cost
    void revR2CycleOneFlow_data()
    {
        QTest::addColumn<int>("mode");                       // 0 exempt (rate rule only), 1 host budget, 2 Retry always
        QTest::newRow("rate rule only") << 0;
        QTest::newRow("host budget") << 1;
        QTest::newRow("Retry always (6.16)") << 2;
    }
    void revR2CycleOneFlow()
    {
        QFETCH(int, mode);
        const int seconds = revSeconds(8);
        if (mode == 2) QuicEndpoint::s_guardFrom = 0;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        if (mode == 1) r.n->quic()->privateExempt = false;
        QuicEndpoint *e = silentEndpoint();
        QTest::qWait(300);
        const double c0 = revCpuMs();
        const qint64 m0 = revRssKb();
        QElapsedTimer t;
        t.start();
        int initials = 0;
        QList<int> perSecond;
        int last = 0;
        while (t.elapsed() < seconds * 1000) {
            QPointer<QuicConn> c = e->dial(r.n->id(), r.contact.ep, 30000);
            QTest::qWait(2);                                 // its Initial goes out
            if (c) c->close(CloseNormal);                    // and its CLOSE
            QTest::qWait(2);
            ++initials;
            if (t.elapsed() / 1000 > perSecond.size()) {
                perSecond << r.n->quic()->handshakesStarted() - last;
                last = r.n->quic()->handshakesStarted();
            }
        }
        QTest::qWait(500);
        const double cpu = revCpuMs() - c0;
        const qint64 rss = revRssKb() - m0;
        const int started = r.n->quic()->handshakesStarted();
        QStringList ps;
        for (int n : perSecond) ps << QString::number(n);
        qInfo("mode %d, %d s: %d Initials (each closed at once) from one address and port; %d handshakes started (per second: %s), "
              "%d Retry packets, %d refused, at most %d pending; process CPU %.0f ms (%.1f ms/s, the Initials made here too), RSS %+lld KB",
              mode, seconds, initials, started, qPrintable(ps.join(QLatin1Char(' '))), r.n->quic()->retriesSent(),
              r.n->quic()->initialsRefused(), r.n->quic()->pendingMostForTests(), cpu, cpu / seconds, rss);
        delete e;
        if (mode == 0) QVERIFY2(started <= QuicEndpoint::s_guardFrom + 1, qPrintable(QString::number(started)));
        if (mode == 1) QVERIFY2(started <= 4 * (seconds + 1), qPrintable(QString::number(started)));
        if (mode == 2) QCOMPARE(started, 0);
    }

    // [rev-ed3kidle-617 r2] 1(ii): the author's worst case: forged sources, each its own port, just under the rate rule
    // (15 new flows a second, the loopback exempt from budgets as many sites would be), each ending its handshake at
    // once. 15 handshakes a second for as long as it lasts; what that costs against "Retry always" (6.16)
    void revR2FloodUnderRate_data()
    {
        QTest::addColumn<bool>("retryAlways");
        QTest::newRow("as now") << false;
        QTest::newRow("Retry always (6.16)") << true;
    }
    void revR2FloodUnderRate()
    {
        QFETCH(bool, retryAlways);
        const int seconds = revSeconds(8);
        if (retryAlways) QuicEndpoint::s_guardFrom = 0;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        QTest::qWait(300);
        const double c0 = revCpuMs();
        const qint64 m0 = revRssKb(), out0 = r.v("wire.out");
        qint64 mostRss = 0;
        QElapsedTimer t;
        t.start();
        int sources = 0;
        while (t.elapsed() < seconds * 1000) {
            const qint64 second = t.elapsed() / 1000;
            for (int i = 0; i < 15; ++i) {                  // 15 in this second, spread over it
                QuicEndpoint *e = silentEndpoint();
                QPointer<QuicConn> c = e->dial(r.n->id(), r.contact.ep, 30000);
                QTest::qWait(3);
                if (c) c->close(CloseNormal);
                QTest::qWait(2);
                delete e;
                ++sources;
                while (t.elapsed() < second * 1000 + (i + 1) * 60) QTest::qWait(5);
            }
            while (t.elapsed() < (second + 1) * 1000 + 20) QTest::qWait(5);
            mostRss = qMax(mostRss, revRssKb() - m0);
        }
        QTest::qWait(500);
        const double cpu = revCpuMs() - c0;
        qInfo("%s, %d s: %d forged sources at 15 a second, each closed at once: %d handshakes started, %d Retry packets, "
              "guarded at the end %d; process CPU %.0f ms (%.1f ms/s, the Initials made here too), RSS at most %+lld KB, at the end %+lld KB; "
              "the node sent %lld B to the forged sources (%.1f KB/s)",
              retryAlways ? "Retry always" : "as now", seconds, sources, r.n->quic()->handshakesStarted(), r.n->quic()->retriesSent(),
              int(r.n->quic()->guardedForTests()), cpu, cpu / seconds, mostRss, revRssKb() - m0, r.v("wire.out") - out0,
              double(r.v("wire.out") - out0) / 1024.0 / seconds);
        if (retryAlways) QCOMPARE(r.n->quic()->handshakesStarted(), 0);
    }

    // [rev-ed3kidle-617 r2] an address that completed one handshake is proven, so its flow takes Initials of new
    // connections without a Retry, without the one-at-a-time rule, without the budgets and without the guard (all of
    // them are decided only for an unproven or a new flow). A node at a real address that opens one connection and then
    // sends Initials of 48 more from the same port, never finishing them: the bound of s_guardFrom pending must hold
    void revR2ProvenFlowBounded()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        auto *e = new QuicEndpoint(Identity::generate(), kNet);
        auto *sock = new QUdpSocket;
        QVERIFY(sock->bind(QHostAddress::LocalHost, 0));
        e->setSocket(sock);
        QPointer<QuicConn> first = e->dial(r.n->id(), r.contact.ep, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(first && first->isReady(), 10000);
        QTest::qWait(300);
        QObject::disconnect(sock, &QUdpSocket::readyRead, e, nullptr);   // from here it reads nothing
        for (int i = 0; i < 48; ++i) e->dial(r.n->id(), r.contact.ep, 30000);
        int most = 0;
        for (int i = 0; i < 40; ++i) {
            QTest::qWait(50);
            most = qMax(most, r.n->quic()->pendingHandshakes());
        }
        qInfo("a proven address and port sent Initials of 48 more connections: %d handshakes started, %d pending at most, %d refused, "
              "%d Retry packets", r.n->quic()->handshakesStarted(), most, r.n->quic()->initialsRefused(), r.n->quic()->retriesSent());
        delete e;
        QVERIFY2(most <= QuicEndpoint::s_guardFrom, qPrintable(QString::number(most)));
    }

    // [rev-ed3kidle-617 r2] 1(v) the named limit, as a user meets it: our client dials every peer from the node's one
    // port. A dial whose handshake stays pending at the peer (here: the client reads nothing at first, as when the
    // peer's answers are lost) and a new dial to that peer from the same port: how long until it connects. 6.16 (a
    // Retry for every new flow) and round 1 served it at once
    void revR2RedialSamePort()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        auto *e = new QuicEndpoint(Identity::generate(), kNet);
        auto *sock = new QUdpSocket;
        QVERIFY(sock->bind(QHostAddress::LocalHost, 0));
        e->setSocket(sock);
        QObject::disconnect(sock, &QUdpSocket::readyRead, e, nullptr);
        QPointer<QuicConn> lost = e->dial(r.n->id(), r.contact.ep, 3000);   // its answers never read
        QTRY_COMPARE_WITH_TIMEOUT(r.n->quic()->pendingHandshakes(), 1, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!lost || lost->isClosed(), 5000);          // our side gave up after 3 s
        for (char drop[2048]; sock->hasPendingDatagrams();) sock->readDatagram(drop, sizeof drop);   // the lost answers (and Qt reports new ones again)
        e->setSocket(sock);                                  // it reads again
        QElapsedTimer t;
        t.start();
        QPointer<QuicConn> again = e->dial(r.n->id(), r.contact.ep, 20000);
        QTRY_VERIFY_WITH_TIMEOUT((again && again->isReady()) || !again || again->isClosed(), 25000);
        const qint64 ms = t.elapsed();
        const bool ok = again && again->isReady();
        qInfo("a redial from the same port while the first handshake was pending at the peer: %s after %lld ms (%d Initials refused)",
              ok ? "connected" : "failed", ms, r.n->quic()->initialsRefused());
        delete e;
        QVERIFY(ok);
        QVERIFY2(ms < 3000, qPrintable(QString::number(ms)));
    }
    // [rev-ed3kidle-617 r2] 1(iii): a flood above the rate rule that goes on longer than the 10 s hold keeps the guard on
    // (the guarded new flows count too): 20 forged sources a second for 14 s, each ending its handshake at once, start
    // s_guardFrom handshakes in all, not s_guardFrom again every 10 s
    void revR2GuardHeldUnderFlood()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        QElapsedTimer t;
        t.start();
        int sources = 0;
        while (t.elapsed() < 14000) {
            const qint64 second = t.elapsed() / 1000;
            for (int i = 0; i < 20 && t.elapsed() < 14000; ++i) {
                QuicEndpoint *e = silentEndpoint();
                QPointer<QuicConn> c = e->dial(r.n->id(), r.contact.ep, 30000);
                QTest::qWait(3);
                if (c) c->close(CloseNormal);
                QTest::qWait(2);
                delete e;
                ++sources;
                while (t.elapsed() < second * 1000 + (i + 1) * 45) QTest::qWait(2);
            }
            while (t.elapsed() < (second + 1) * 1000) QTest::qWait(2);
        }
        qInfo("%d forged sources at 20 a second for 14 s: %d handshakes started, %d Retry packets, guarded at the end %d", sources,
              r.n->quic()->handshakesStarted(), r.n->quic()->retriesSent(), int(r.n->quic()->guardedForTests()));
        QVERIFY2(r.n->quic()->handshakesStarted() <= QuicEndpoint::s_guardFrom + 1, qPrintable(QString::number(r.n->quic()->handshakesStarted())));
        QVERIFY(r.n->quic()->guardedForTests());
    }

    // [rev-ed3kidle-617 r2] 2: only the peer's normal CLOSED on a quiet connection sends a request again; a DENIED (a
    // peer that refuses us) is a failure, not retried
    void revR2NoRetryOnDenied()
    {
        Peer r(true), c(true);
        r.n->kad()->setPassiveForTests();
        c.n->kad()->setPassiveForTests();
        KadRequestMsg m;
        m.target = randomBytes(16);
        m.want = 1;
        QPointer<QuicConn> conn = connectTo(c.n.get(), r.contact);
        QVERIFY(conn);
        QCOMPARE(ask(c.n.get(), conn, m), int(Msg::KadAnswer));
        QTest::qWait(12000);
        QPointer<QuicConn> back = r.n->connectionTo(c.n->id());
        QVERIFY(back);
        int type = 0;
        bool done = false;
        c.n->request(conn, Msg::KadRequest, m.encode(), 5000, [&](int t, const QByteArray &) { type = t; done = true; });
        back->close(CloseDenied);
        QTRY_VERIFY_WITH_TIMEOUT(done, 10000);
        QCOMPARE(type, -1);
        QCOMPARE(c.n->requestsRetried(), 0);
    }
    // [rev-ed3kidle-617 r2] 1(v) as an attack: a node dials from its one port, which its Kad records publish. A spoofer
    // that sends one Initial from that address and port to a target (here: an endpoint bound to the port first, gone
    // before the node starts there) holds the target's one handshake for that flow; the node's own dial to the target is
    // then refused until the target gives the forged one up. One forged Initial every 10 s would keep the node out.
    // 6.16 and round 1 served the node at once
    void revR2SpoofedVictimPort()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        QuicEndpoint *e = silentEndpoint();
        const quint16 port = e->port();
        e->dial(r.n->id(), r.contact.ep, 30000);
        QTRY_COMPARE_WITH_TIMEOUT(r.n->quic()->pendingHandshakes(), 1, 5000);
        e->findChild<QUdpSocket *>()->close();               // the spoofer sends nothing more (no CLOSE either)
        delete e;
        Node::Options o;
        o.network = kNet;
        o.agent = "leaf";
        auto victim = std::make_unique<Node>(Identity::generate(), o);
        auto *s = new QUdpSocket;
        QVERIFY(s->bind(QHostAddress::LocalHost, port));
        victim->start(s);
        victim->kad()->setPassiveForTests();
        QElapsedTimer t;
        t.start();
        QPointer<QuicConn> c;
        bool called = false;
        victim->reach(PeerAddr{r.n->id(), r.contact.ep, {}}, [&](QuicConn *x) { c = x; called = true; });
        QTRY_VERIFY_WITH_TIMEOUT(called, 30000);
        const qint64 ms = t.elapsed();
        qInfo("a node at a port a spoofer used once: reach() %s after %lld ms (%d Initials refused)", c ? "connected" : "failed", ms,
              r.n->quic()->initialsRefused());
        victim->shutdown();
        QVERIFY(c);
        QVERIFY2(ms < 3000, qPrintable(QString::number(ms)));
    }

    // ---------------------------------------------------------------- [rev-ed3kidle-617 r3] the reviewer's rows, third look

    // [rev-ed3kidle-617 r3] 1(a): which Initial is "first" when a forged one and the node's own arrive for a new flow in
    // the same read (a relay holds the node's first flight and sends both in one burst), or the forged one ended at once
    // by its own CLOSE, or forged ones before and during the node's Retry round trip. Five fresh flows each: every dial
    // connects, the node pays at most its one Retry, and its own handshake is never the one refused
    void revR3ForgedFirstOrders_data()
    {
        QTest::addColumn<int>("mode");
        QTest::newRow("forged first, one read") << 0;
        QTest::newRow("node first, one read") << 1;
        QTest::newRow("forged with its CLOSE first, one read") << 2;
        QTest::newRow("forged first, again during the Retry round trip") << 3;
        QTest::newRow("forged 30 ms ahead (other read)") << 4;
    }
    void revR3ForgedFirstOrders()
    {
        QFETCH(int, mode);
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        QStringList times;
        int ok = 0, retriesToNode = 0, started = 0;
        for (int k = 0; k < 5; ++k) {
            const QList<QByteArray> forged = revCaptureInitial(r.n->id(), mode == 2);
            const auto again = forgedInitials(r.n->id(), 3);
            RevRelay relay(r.contact.ep.port);
            relay.holdFirstMs = 20;
            relay.firstExtra = forged;
            relay.extraFirst = mode != 1;
            if (mode == 4) {
                relay.holdFirstMs = -1;
                for (const QByteArray &d : forged) relay.back.writeDatagram(d, QHostAddress::LocalHost, r.contact.ep.port);
                QTest::qWait(30);
            }
            int injected = 0;
            if (mode == 3)
                relay.toNode = [&](QList<QByteArray> &) {   // each answer of the target sends another forged Initial
                    if (injected < 3)
                        for (const QByteArray &d : again[injected++]) relay.back.writeDatagram(d, QHostAddress::LocalHost, r.contact.ep.port);
                };
            const int retries0 = r.n->quic()->retriesSent(), started0 = r.n->quic()->handshakesStarted();
            auto *cli = new QuicEndpoint(Identity::generate(), kNet);
            auto *sock = new QUdpSocket;
            QVERIFY(sock->bind(QHostAddress::LocalHost, 0));
            cli->setSocket(sock);
            QElapsedTimer t;
            t.start();
            QPointer<QuicConn> c = cli->dial(r.n->id(), relay.ep(), 10000);
            QTRY_VERIFY_WITH_TIMEOUT(!c || c->isReady() || c->isClosed(), 15000);
            times << QString::number(t.elapsed());
            ok += c && c->isReady();
            started += r.n->quic()->handshakesStarted() - started0;
            retriesToNode += r.n->quic()->retriesSent() - retries0;
            delete cli;
            QTest::qWait(50);
        }
        qInfo("mode %d: 5 dials took %s ms, %d connected; the target started %d handshakes and sent %d Retry packets to the "
              "flows (forged ones included)", mode, qPrintable(times.join(QLatin1Char(' '))), ok, started, retriesToNode);
        QCOMPARE(ok, 5);
    }

    // [rev-ed3kidle-617 r3] 1(b): one flow with the connection of "open" and connections of the validating listener,
    // closed in every order (by the client, by the server, the server endpoint deleted with both live, the client gone
    // without a word and the flow freed by housekeeping), then a third connection from the same port. Under ASan
    // this is the lifetime check: SSL_free of "open" while its connection lives, of the listener with an accepted one
    void revR3MixedCloseOrders_data()
    {
        QTest::addColumn<int>("order");
        QTest::newRow("client closes open's, then the validated") << 0;
        QTest::newRow("client closes the validated, then open's") << 1;
        QTest::newRow("server closes open's, then the validated") << 2;
        QTest::newRow("server closes the validated, then open's") << 3;
        QTest::newRow("server endpoint deleted with both live") << 4;
        QTest::newRow("client gone silent, idle ends both, flow freed") << 5;
        QTest::newRow("open's closed, the validated lives, third dial") << 6;
    }
    void revR3MixedCloseOrders()
    {
        QFETCH(int, order);
        if (order == 5) QuicEndpoint::s_idleTimeoutForTests = 3000;
        const auto srvIdentity = Identity::generate();
        const QByteArray srvId = srvIdentity->nodeId();
        auto *srv = new QuicEndpoint(srvIdentity, kNet);
        QPointer<QuicEndpoint> srvAlive(srv);
        auto *ss = new QUdpSocket;
        QVERIFY(ss->bind(QHostAddress::LocalHost, 0));
        srv->setSocket(ss);
        QList<QPointer<QuicConn>> accepted;
        connect(srv, &QuicEndpoint::incoming, this, [&](QuicConn *c) { accepted << c; });
        const Endpoint srvEp = Endpoint::from(QHostAddress::LocalHost, srv->port());
        auto *cli = new QuicEndpoint(Identity::generate(), kNet);
        QuicEndpoint::s_newConnEachDialForTests << cli;        // [ed3kidle-617] r4: two from one port, as another program
        auto *cs = new QUdpSocket;
        QVERIFY(cs->bind(QHostAddress::LocalHost, 0));
        cli->setSocket(cs);
        QPointer<QuicConn> a = cli->dial(srvId, srvEp, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(a && a->isReady(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(accepted.size(), 1, 3000);
        const Endpoint cliEp = Endpoint::from(QHostAddress::LocalHost, cli->port());
        QCOMPARE(srv->retriesSentTo(cliEp), 0);
        QPointer<QuicConn> b = cli->dial(srvId, srvEp, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(b && b->isReady(), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(accepted.size(), 2, 3000);
        QVERIFY(srv->retriesSentTo(cliEp) >= 1);
        QCOMPARE(srv->handshakesStarted(), 2);
        QPointer<QuicConn> sa = accepted[0], sb = accepted[1];
        switch (order) {
        case 0: a->close(CloseNormal); QTest::qWait(200); b->close(CloseNormal); break;
        case 1: b->close(CloseNormal); QTest::qWait(200); a->close(CloseNormal); break;
        case 2: sa->close(CloseNormal); QTest::qWait(200); sb->close(CloseNormal); break;
        case 3: sb->close(CloseNormal); QTest::qWait(200); sa->close(CloseNormal); break;
        case 4: delete srv; break;
        case 5:
            cli->findChild<QUdpSocket *>()->close();
            delete cli;
            cli = nullptr;
            QTRY_VERIFY_WITH_TIMEOUT((!sa || sa->isClosed()) && (!sb || sb->isClosed()), 10000);
            QTest::qWait(16000);                             // housekeeping frees the flow (10 s quiet, every 5 s)
            break;
        case 6: {
            a->close(CloseNormal);
            QTRY_VERIFY_WITH_TIMEOUT(!sa || sa->isClosed(), 3000);
            QTest::qWait(200);
            QPointer<QuicConn> c3 = cli->dial(srvId, srvEp, 10000);
            QTRY_VERIFY_WITH_TIMEOUT(c3 && c3->isReady(), 5000);
            QCOMPARE(srv->handshakesStarted(), 3);
            QVERIFY(sb && !sb->isClosed());
            c3->close(CloseNormal);
            b->close(CloseNormal);
            break;
        }
        }
        QTest::qWait(500);
        if (srvAlive) {
            qInfo("order %d: server started %d, Retry to the client %d, pending %d; client conns a %s, b %s", order,
                  srv->handshakesStarted(), srv->retriesSentTo(cliEp), srv->pendingHandshakes(),
                  a ? (a->isClosed() ? "closed" : "live") : "gone", b ? (b->isClosed() ? "closed" : "live") : "gone");
            QCOMPARE(srv->pendingHandshakes(), 0);
        }
        delete cli;
        if (srvAlive) delete srv;
        QTest::qWait(50);
    }

    // [rev-ed3kidle-617 r3] 1(c): tokens. An on-path relay keeps the client's Initial that answered the Retry (its token
    // and the Retry's ID) and sends it again 200 times within the token's 10 s from the same address; then from another
    // port of the address (another flow), with and without the guard. What starts
    void revR3TokenReplay_data()
    {
        QTest::addColumn<bool>("retryAlways");
        QTest::newRow("as now") << false;
        QTest::newRow("Retry always (6.16)") << true;
    }
    void revR3TokenReplay()
    {
        QFETCH(bool, retryAlways);
        if (retryAlways) QuicEndpoint::s_guardFrom = 0;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        RevRelay relay(r.contact.ep.port);
        QList<QByteArray> tokenInitial;
        bool afterRetry = false, capturing = true;
        relay.toTarget = [&](QList<QByteArray> &l) {
            if (!capturing) return;
            if (afterRetry) {
                tokenInitial += l;
                QTimer::singleShot(20, this, [&] { capturing = false; });
            }
        };
        relay.toNode = [&](QList<QByteArray> &) {
            if (r.n->quic()->retriesSentTo(relay.flow()) >= 1) afterRetry = true;
        };
        auto *cli = new QuicEndpoint(Identity::generate(), kNet);
        QuicEndpoint::s_newConnEachDialForTests << cli;        // [ed3kidle-617] r4: two from one port, as another program
        auto *cs = new QUdpSocket;
        QVERIFY(cs->bind(QHostAddress::LocalHost, 0));
        cli->setSocket(cs);
        QPointer<QuicConn> first;
        if (!retryAlways) {                                  // the flow's connection without Retry first
            capturing = false;
            first = cli->dial(r.n->id(), relay.ep(), 10000);
            QTRY_VERIFY_WITH_TIMEOUT(first && first->isReady(), 5000);
            capturing = true;
        }
        QPointer<QuicConn> b = cli->dial(r.n->id(), relay.ep(), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(b && b->isReady(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!capturing, 2000);
        QVERIFY(!tokenInitial.isEmpty());
        const int started0 = r.n->quic()->handshakesStarted();
        for (int i = 0; i < 200; ++i) {
            for (const QByteArray &d : std::as_const(tokenInitial)) relay.back.writeDatagram(d, QHostAddress::LocalHost, r.contact.ep.port);
            QTest::qWait(25);
        }
        QTest::qWait(300);
        const int sameFlow = r.n->quic()->handshakesStarted() - started0;
        const int pendingMost = r.n->quic()->pendingMostForTests();
        b->close(CloseNormal);                               // its connection ended, the token still within its 10 s
        QTest::qWait(300);
        const int started2 = r.n->quic()->handshakesStarted();
        for (int i = 0; i < 40; ++i) {
            for (const QByteArray &d : std::as_const(tokenInitial)) relay.back.writeDatagram(d, QHostAddress::LocalHost, r.contact.ep.port);
            QTest::qWait(25);
        }
        QTest::qWait(300);
        const int afterEnd = r.n->quic()->handshakesStarted() - started2;
        QUdpSocket other;
        QVERIFY(other.bind(QHostAddress::LocalHost, 0));
        const int started1 = r.n->quic()->handshakesStarted(), retries1 = r.n->quic()->retriesSent();
        QuicEndpoint::s_guardFrom = 0;                       // another flow, guarded: the listener's own token check
        for (const QByteArray &d : std::as_const(tokenInitial)) other.writeDatagram(d, QHostAddress::LocalHost, r.contact.ep.port);
        QTest::qWait(300);
        const int otherFlow = r.n->quic()->handshakesStarted() - started1, otherRetries = r.n->quic()->retriesSent() - retries1;
        qInfo("%s: the token Initial (%d datagrams) sent again 200 times in 5 s on its flow started %d handshakes (pending at "
              "most %d); 40 times more after that connection ended: %d; on another flow (guarded) %d handshakes, %d Retry",
              retryAlways ? "Retry always" : "as now", int(tokenInitial.size()), sameFlow, pendingMost, afterEnd, otherFlow, otherRetries);
        QVERIFY2(sameFlow <= 2, qPrintable(QString::number(sameFlow)));
        QVERIFY2(afterEnd <= 2, qPrintable(QString::number(afterEnd)));
        QCOMPARE(otherFlow, 0);
        QVERIFY(otherRetries >= 1);
        delete cli;
    }

    // [rev-ed3kidle-617 r3] 2: the dialling side. Through a relay that adds packets of its own towards the node before
    // the target's first answer: Initials forged in the node's name at a target that answers with Retry (the 6.02 attack:
    // one is enough), a Retry with a wrong tag, version negotiation without and with version 1. The node must connect
    void revR3ForeignAtDialler_data()
    {
        QTest::addColumn<int>("kind");
        QTest::newRow("one forged Initial in the node's name, target Retry always") << 0;
        QTest::newRow("forged Retry, wrong tag, target Retry always") << 1;
        QTest::newRow("forged version negotiation without v1") << 2;
        QTest::newRow("forged version negotiation listing v1") << 3;
        QTest::newRow("forged Retry coalesced behind a junk Handshake packet, Retry always") << 4;
    }
    void revR3ForeignAtDialler()
    {
        QFETCH(int, kind);
        if (kind == 0 || kind == 1 || kind == 4) QuicEndpoint::s_guardFrom = 0;
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        const auto pool = forgedInitials(r.n->id(), 1);
        RevRelay relay(r.contact.ep.port);
        bool done = false;
        if (kind == 0) {
            relay.holdFirstMs = 20;
            relay.firstExtra = pool[0];
            relay.extraFirst = true;
        } else {
            relay.toNode = [&](QList<QByteArray> &l) {
                if (done) return;
                done = true;
                QByteArray q = kind == 1 ? revForgedRetry() : kind == 4 ? QByteArray::fromHex("e00000000100080102030405060708" "04") + QByteArray(4, 'x') + revForgedRetry()
                                                                        : revForgedVersionNegotiation(kind == 3);
                l.prepend(revMaskFromTarget(r.n->id(), q));
            };
        }
        auto *cli = new QuicEndpoint(Identity::generate(), kNet);
        auto *cs = new QUdpSocket;
        QVERIFY(cs->bind(QHostAddress::LocalHost, 0));
        cli->setSocket(cs);
        QElapsedTimer t;
        t.start();
        QPointer<QuicConn> c = cli->dial(r.n->id(), relay.ep(), 6000);
        QTRY_VERIFY_WITH_TIMEOUT(!c || c->isReady() || c->isClosed(), 10000);
        qInfo("kind %d: the dial %s after %lld ms; the dialler refused %d datagrams; the target sent %d Retry", kind,
              c && c->isReady() ? "connected" : "failed", t.elapsed(), cli->initialsRefused(), r.n->quic()->retriesSent());
        QVERIFY(c && c->isReady());
        QVERIFY(cli->initialsRefused() >= 1);
        delete cli;
    }

    // [rev-ed3kidle-617 r3] 2: quicForeignControl on cut, oversized and coalesced packets, each in a buffer of its exact
    // size (ASan sees a read past its end); and at a dialling node, 300 masked junk long-header packets from the target's
    // address during each of 5 handshakes
    void revR3ForeignFuzz()
    {
        std::mt19937 g(617);
        const QByteArray odcid = QByteArray::fromHex("8394c8f03e515708");
        const QByteArray retry = QByteArray::fromHex("ff000000010008f067a5502a4262b5746f6b656e04a265ba2eff4d829058fb3f0f2496ba");
        int foreign = 0;
        const auto rb = [&](int n) {
            QByteArray b(n, Qt::Uninitialized);
            for (char &c : b) c = char(g());
            return b;
        };
        const auto packet = [&]() {                       // a long header with lengths that may lie
            QByteArray p;
            const int type = int(g() % 4);
            p.append(char(0xc0 | type << 4 | (g() & 15)));
            p.append(g() % 8 ? QByteArray::fromHex("00000001") : g() % 2 ? QByteArray(4, 0) : rb(4));
            const int dl = int(g() % 24), sl = int(g() % 24);
            p.append(char(dl)).append(rb(qMin(dl, 20))).append(char(sl)).append(rb(qMin(sl, 20)));
            if (type == 0) p.append(char(g() % 2 ? 0x40 | (g() & 0x3f) : g() & 0x3f)).append(rb(int(g() % 8)));
            if (type == 3) return p + rb(int(g() % 40));
            const int len = int(g() % 64);
            p.append(char(g() % 3 ? len : 0x40 | (g() & 0x3f))).append(char(g() % 3 ? 0 : g())).append(rb(int(g() % 70)));
            return p;
        };
        for (int i = 0; i < 200000; ++i) {
            QByteArray d;
            const int n = 1 + int(g() % 4);
            for (int k = 0; k < n; ++k) d += k == n - 1 && g() % 4 == 0 ? retry : packet();
            if (g() % 3 == 0) d.truncate(int(g() % (d.size() + 1)));
            std::vector<char> exact(d.cbegin(), d.cend());
            foreign += quicForeignControl(QByteArrayView(exact.data(), qsizetype(exact.size())), odcid);
        }
        qInfo("200,000 junk datagrams: %d taken for foreign control packets", foreign);
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        int ok = 0;
        for (int k = 0; k < 5; ++k) {
            RevRelay relay(r.contact.ep.port);
            int sent = 0;
            relay.toNode = [&](QList<QByteArray> &l) {
                for (int j = 0; j < 60 && sent < 300; ++j, ++sent) {
                    QByteArray q;
                    for (int m = 1 + int(g() % 3); m > 0; --m) q += packet();
                    if (g() % 2) q.truncate(int(g() % (q.size() + 1)));
                    if (q.isEmpty() || !(quint8(q[0]) & 0x80)) continue;
                    l.prepend(revMaskFromTarget(r.n->id(), q));
                }
            };
            auto *cli = new QuicEndpoint(Identity::generate(), kNet);
            auto *cs = new QUdpSocket;
            QVERIFY(cs->bind(QHostAddress::LocalHost, 0));
            cli->setSocket(cs);
            QPointer<QuicConn> c = cli->dial(r.n->id(), relay.ep(), 8000);
            QTRY_VERIFY_WITH_TIMEOUT(!c || c->isReady() || c->isClosed(), 10000);
            ok += c && c->isReady();
            delete cli;
        }
        qInfo("5 dials, junk long-header packets from the target's address before each answer: %d connected", ok);
        QCOMPARE(ok, 5);
    }

    // [rev-ed3kidle-617 r3] 3: silent forged sources (each its own port, a client's Initial each, nothing more) at 1.0 to
    // 4.0 new flows a second, against Retry always, and the factor 2 for the 4.4 limit: what goes out to them in the
    // first 10 s and after (MX_REV_SECONDS long, 12 s by default), per second and per byte that came
    void revR3AmplificationRates_data()
    {
        QTest::addColumn<int>("everyMs");
        QTest::addColumn<int>("factor");
        QTest::addColumn<bool>("retryAlways");
        QTest::newRow("1.0 a second") << 1000 << 3 << false;
        QTest::newRow("1.5 a second (16 pending not reached)") << 667 << 3 << false;
        QTest::newRow("1.6 a second") << 625 << 3 << false;
        QTest::newRow("2.0 a second") << 500 << 3 << false;
        QTest::newRow("3.0 a second") << 333 << 3 << false;
        QTest::newRow("4.0 a second") << 250 << 3 << false;
        QTest::newRow("1.6 a second, factor 2") << 625 << 2 << false;
        QTest::newRow("1.0 a second, factor 2") << 1000 << 2 << false;
        QTest::newRow("1.0 a second, Retry always") << 1000 << 3 << true;
        QTest::newRow("1.6 a second, Retry always") << 625 << 3 << true;
        QTest::newRow("4.0 a second, Retry always") << 250 << 3 << true;
    }
    void revR3AmplificationRates()
    {
        QFETCH(int, everyMs);
        QFETCH(int, factor);
        QFETCH(bool, retryAlways);
        QuicEndpoint::s_amplificationFactor = factor;
        if (retryAlways) QuicEndpoint::s_guardFrom = 0;
        const int seconds = qMax(12, revSeconds(12));
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        const auto pool = forgedInitials(r.n->id(), 40);
        QTest::qWait(300);
        const qint64 out0 = r.v("wire.out"), in0 = r.v("wire.in");
        qint64 out10 = 0, in10 = 0;
        QList<QPair<qint64, QUdpSocket *>> live;
        QElapsedTimer t;
        t.start();
        int sources = 0;
        while (t.elapsed() < seconds * 1000) {
            auto *s = new QUdpSocket;
            if (!s->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
            sendFrom(s, pool[sources % pool.size()], r.contact);
            live << qMakePair(t.elapsed(), s);
            while (!live.isEmpty() && t.elapsed() - live.first().first > 12000) delete live.takeFirst().second;
            ++sources;
            while (t.elapsed() < qint64(sources) * everyMs) {
                QTest::qWait(2);
                if (!out10 && t.elapsed() >= 10000) {
                    out10 = r.v("wire.out") - out0;
                    in10 = r.v("wire.in") - in0;
                }
            }
        }
        const qint64 out = r.v("wire.out") - out0, in = r.v("wire.in") - in0;
        for (auto &x : live) delete x.second;
        const double rest = seconds - 10.0;
        qInfo("%s every %d ms, factor %d, %d s, %d sources: first 10 s %.2f KB/s out, %.2f B per B in; after %.2f KB/s out, "
              "%.2f B per B in (in %.2f KB/s); %d handshakes, %d Retry, %d held back",
              retryAlways ? "Retry always" : "as now", everyMs, factor, seconds, sources, out10 / 1024.0 / 10, in10 ? double(out10) / in10 : 0.0,
              (out - out10) / 1024.0 / rest, in - in10 ? double(out - out10) / double(in - in10) : 0.0, (in - in10) / 1024.0 / rest,
              r.n->quic()->handshakesStarted(), r.n->quic()->retriesSent(), r.n->quic()->heldBackForTests());
        QVERIFY(out <= factor * in);
    }

    // [rev-ed3kidle-617 r3] 3: an honest handshake without Retry, factor 3 and 2: the accepting node's bytes before the
    // connection was ready against the client's, datagrams the limit held back, and the time. 10 clients each
    void revR3HonestBeforeValidation()
    {
        for (const int factor : {3, 2}) {
            QuicEndpoint::s_amplificationFactor = factor;
            Peer r(true);
            r.n->kad()->setPassiveForTests();
            qint64 most = 0;
            double worst = 0;
            QStringList ms;
            int ok = 0;
            for (int k = 0; k < 10; ++k) {
                auto *cli = new QuicEndpoint(Identity::generate(), kNet);
                auto *cs = new QUdpSocket;
                QVERIFY(cs->bind(QHostAddress::LocalHost, 0));
                cli->setSocket(cs);
                const Endpoint at = Endpoint::from(QHostAddress::LocalHost, cli->port());
                qint64 up = 0, down = 0;
                bool ready = false;
                const auto conn = connect(r.n->quic(), &QuicEndpoint::incoming, this, [&](QuicConn *) { ready = true; });
                QuicEndpoint::s_sentForTests = [&](const QuicEndpoint *who, const Endpoint &to, qint64 n) {
                    if (ready) return;
                    if (who == cli) up += n;
                    else if (who == r.n->quic() && to == at) down += n;
                };
                QElapsedTimer t;
                t.start();
                QPointer<QuicConn> c = cli->dial(r.n->id(), r.contact.ep, 10000);
                QTRY_VERIFY_WITH_TIMEOUT(c && c->isReady() && ready, 10000);
                ms << QString::number(t.elapsed());
                ok += c && c->isReady();
                QuicEndpoint::s_sentForTests = nullptr;
                disconnect(conn);
                most = qMax(most, down);
                worst = qMax(worst, up ? double(down) / up : 0.0);
                delete cli;
            }
            qInfo("factor %d: 10 honest handshakes took %s ms, %d connected; before ready the accepting node sent at most %lld B, "
                  "at most %.2f times what the client sent; %d datagrams held back", factor, qPrintable(ms.join(QLatin1Char(' '))),
                  ok, most, worst, r.n->quic()->heldBackForTests());
            QCOMPARE(ok, 10);
        }
    }

    // [rev-ed3kidle-617 r3] 4: MsgIds forgets an address whose last ID is 3 s old, never one used later: 256 IDs to A at
    // t, then the forget runs at t + 2999 (another address, the prune due): A has no free ID until t + 3000. And over a
    // random load of 300 addresses for 20 s: no ID twice towards an address within 3 s
    // [ed3kidle-617] r4: 4 s now (a margin over the receiver's 3 s): the boundary at 4009 / 4010, no ID twice within 4 s
    void revR3MsgIdsForgetBoundary()
    {
        MsgIds ids;
        const QByteArray a = Endpoint::from(QHostAddress::LocalHost, 30001).wire();
        QVERIFY(ids.pick(Endpoint::from(QHostAddress::LocalHost, 30000).wire(), 0) >= 0);   // m_pruned = 0
        for (int i = 0; i < 256; ++i) QVERIFY(ids.pick(a, 10) >= 0);
        QCOMPARE(ids.pick(a, 10), -1);
        QVERIFY(ids.pick(Endpoint::from(QHostAddress::LocalHost, 30002).wire(), 4009) >= 0);   // prune runs at 4009
        QCOMPARE(ids.pick(a, 4009), -1);
        QVERIFY(ids.pick(a, 4010) >= 0);
        MsgIds load;
        std::mt19937 g(4);
        QHash<QByteArray, QHash<int, qint64>> last;
        int picks = 0, reused = 0;
        for (qint64 now = 0; now < 20000; now += 1 + qint64(g() % 7)) {
            const QByteArray to = Endpoint::from(QHostAddress::LocalHost, quint16(31000 + g() % 300)).wire();
            const int id = load.pick(to, now);
            if (id < 0) continue;
            ++picks;
            if (last[to].contains(id) && now - last[to].value(id) < 4000) ++reused;
            last[to][id] = now;
        }
        qInfo("%d picks over 300 addresses: %d IDs used again within 4 s; %d addresses remembered at the end", picks, reused,
              load.addresses());
        QCOMPARE(reused, 0);
    }

    // [rev-ed3kidle-617 r3] 5: the links' base32 is RFC 4648's (its vectors, no padding) and writes what 6.16 wrote for
    // 1,000 random byte strings of 0 to 64 bytes, high bytes included (sha1 in a magnet, BLAKE3 in an ed3k link)
    void revR3Base32As616()
    {
        const auto magnet = [](const QByteArray &b) {
            FileHashes h;
            h.sha1 = b;
            const QString m = h.toMagnet({}, 0);
            const int at = m.indexOf(QLatin1String("xt=urn:sha1:"));
            return at < 0 ? QString() : m.mid(at + 12).section(QLatin1Char('&'), 0, 0);
        };
        const QList<QPair<QByteArray, QString>> rfc{{"f", "MY"}, {"fo", "MZXQ"}, {"foo", "MZXW6"}, {"foob", "MZXW6YQ"},
                                                    {"fooba", "MZXW6YTB"}, {"foobar", "MZXW6YTBOI"},
                                                    {QByteArray::fromHex("fedcba98765432100180""7fff00"), "73OLVGDWKQZBAAMAP77QA"}};
        for (const auto &v : rfc) QCOMPARE(magnet(v.first), v.second);
        std::mt19937 g(1000);
        int same = 0;
        for (int i = 0; i < 1000; ++i) {
            QByteArray b(int(1 + g() % 64), Qt::Uninitialized);
            for (char &c : b) c = char(i % 2 ? 0x80 | g() : g());
            same += magnet(b) == revBase32At616(b);
        }
        int links = 0;
        for (int i = 0; i < 200; ++i) {
            FileHashes h;
            h.blake3 = randomBytes(32);
            links += h.toEd3kLink(QStringLiteral("x"), 1) == QStringLiteral("ed3k:file?b3=") + revBase32At616(h.blake3).toLower() + QStringLiteral("&sz=1&dn=x");
        }
        qInfo("base32: %d of 1000 random strings and %d of 200 ed3k links as 6.16 wrote them", same, links);
        QCOMPARE(same, 1000);
        QCOMPARE(links, 200);
    }

    // [rev-ed3kidle-617 r3] the guard holds under a flood of sources that end their handshakes at once (nothing stays
    // pending, so only the count of new flows, guarded ones included, keeps it): 20 a second for 25 s start no more
    // than the first second's 4 and the one that tripped it
    void revR3GuardHeldClosingFlood()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        QElapsedTimer t;
        t.start();
        int sources = 0;
        while (t.elapsed() < 25000) {
            QuicEndpoint *e = silentEndpoint();
            QPointer<QuicConn> c = e->dial(r.n->id(), r.contact.ep, 30000);
            QTest::qWait(3);
            if (c) c->close(CloseNormal);
            QTest::qWait(2);
            delete e;
            ++sources;
            while (t.elapsed() < qint64(sources) * 50) QTest::qWait(2);
        }
        qInfo("%d closing sources in 25 s: %d handshakes started, %d Retry, still guarded %d", sources, r.n->quic()->handshakesStarted(),
              r.n->quic()->retriesSent(), int(r.n->quic()->guardedForTests()));
        QVERIFY2(r.n->quic()->handshakesStarted() <= QuicEndpoint::s_newFlowsPerSecond + 2, qPrintable(QString::number(r.n->quic()->handshakesStarted())));
        QVERIFY(r.n->quic()->guardedForTests());
    }

    // [rev-ed3kidle-617 r3] the flow table (512 flows, each kept 10 s): forged sources at 60 a second for 12 s fill it
    // (then a new flow is dropped unanswered, as in 6.16: measured, not asserted); 16 s after the flood a node's dial
    // must connect again (the flows freed)
    // [ed3kidle-617] r4: a full table gives up its quietest flow that has no connection (a Retry sent, never answered):
    // a node dialling during the flood, the table full, connects; the forged handshakes held open are never given up
    void revR3FlowTableRecovers()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        const auto pool = forgedInitials(r.n->id(), 40);
        QElapsedTimer t;
        t.start();
        int sources = 0, most = 0;
        bool during = false, tried = false;
        QuicEndpoint *cli = nullptr;
        QPointer<QuicConn> c;
        while (t.elapsed() < 12000) {
            QUdpSocket s;
            if (!s.bind(QHostAddress::LocalHost, 0)) qFatal("no port");
            sendFrom(&s, pool[sources % pool.size()], r.contact);
            ++sources;
            most = qMax(most, r.n->quic()->flows());
            if (!tried && r.n->quic()->flows() >= 512) {      // r4: full, the flood going on
                tried = true;
                cli = new QuicEndpoint(Identity::generate(), kNet);
                auto *cs = new QUdpSocket;
                if (!cs->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
                cli->setSocket(cs);
                c = cli->dial(r.n->id(), r.contact.ep, 3000);
            }
            if (c && c->isReady()) during = true;
            while (t.elapsed() < qint64(sources) * 1000 / 60) QTest::qWait(1);
        }
        delete cli;
        const auto dialOnce = [&](int ms) {
            auto *cli = new QuicEndpoint(Identity::generate(), kNet);
            auto *cs = new QUdpSocket;
            if (!cs->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
            cli->setSocket(cs);
            QPointer<QuicConn> c = cli->dial(r.n->id(), r.contact.ep, ms);
            const bool settled = QTest::qWaitFor([&] { return !c || c->isReady() || c->isClosed(); }, ms + 2000);
            const bool ok = settled && c && c->isReady();
            delete cli;
            return ok;
        };
        const bool right = dialOnce(3000);
        QTest::qWait(16000);
        const bool after = dialOnce(5000);
        qInfo("%d forged sources in 12 s, at most %d flows: a dial with the table full %s, right after the flood %s, 16 s later %s",
              sources, most, during ? "connected" : "failed", right ? "connected" : "failed", after ? "connected" : "failed");
        QVERIFY(tried);
        QVERIFY(during);
        QVERIFY(right);
        QVERIFY(after);
    }

    // [ed3kidle-617] r4: a full table gives up only a flow without a connection: a node connected before 800 forged
    // sources (200 a second, the table full) and quiet since is still answered on its connection after them; of the
    // forged ones (a Retry each, the guard tripped) the quietest went first: the 100th is gone, the 800th still there
    void fullTableKeepsConnectedFlows()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        auto *cli = new QuicEndpoint(Identity::generate(), kNet);
        auto *cs = new QUdpSocket;
        QVERIFY(cs->bind(QHostAddress::LocalHost, 0));
        cli->setSocket(cs);
        QPointer<QuicConn> c = cli->dial(r.n->id(), r.contact.ep, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(c && c->isReady(), 5000);
        const auto pool = forgedInitials(r.n->id(), 40);
        QElapsedTimer t;
        t.start();
        int most = 0;
        Endpoint hundredth, last;
        QUdpSocket kept;                                     // the 100th's port is not used again by a later source
        for (int i = 0; i < 800; ++i) {
            QUdpSocket s;
            QUdpSocket *from = i == 99 ? &kept : &s;
            if (!from->bind(QHostAddress::LocalHost, 0)) qFatal("no port");
            sendFrom(from, pool[i % pool.size()], r.contact);
            (i == 99 ? hundredth : last) = Endpoint::from(QHostAddress::LocalHost, from->localPort());
            if (i == 99) QTRY_COMPARE_WITH_TIMEOUT(r.n->quic()->retriesSentTo(hundredth), 1, 2000);
            most = qMax(most, r.n->quic()->flows());
            while (t.elapsed() < qint64(i + 1) * 5) QTest::qWait(1);
        }
        QVERIFY(c && !c->isClosed());
        const qint64 in0 = c->bytesIn();
        QuicStream *q = c->openStream();
        QVERIFY(q);
        q->write(QByteArray("ping"), true);
        QTRY_VERIFY_WITH_TIMEOUT(c && c->bytesIn() > in0, 3000);
        qInfo("800 forged sources in %lld ms, at most %d flows: the connection made before them answered", t.elapsed(), most);
        QCOMPARE(most, 512);
        QCOMPARE(r.n->quic()->retriesSentTo(hundredth), 0);
        QVERIFY(r.n->quic()->retriesSentTo(last) >= 1);      // more than 1 when an earlier source had its port
        delete cli;
    }

    // [ed3kidle-617] r4: a node's two dials of one peer at once, the plain one and the outbound one (a dial-back check),
    // get the one connection the endpoint keeps per address: one handshake at the peer, and both callers can use it
    void reachBothKindsOneConnection()
    {
        Peer a(false), r(true);
        a.n->kad()->setPassiveForTests();
        r.n->kad()->setPassiveForTests();
        QPointer<QuicConn> plain, outbound;
        int called = 0;
        a.n->reach(PeerAddr{r.n->id(), r.contact.ep, {}}, [&](QuicConn *x) { plain = x; ++called; }, 10000);
        a.n->reach(PeerAddr{r.n->id(), r.contact.ep, {}}, [&](QuicConn *x) { outbound = x; ++called; }, 10000, true);
        QTRY_COMPARE_WITH_TIMEOUT(called, 2, 8000);
        QVERIFY(plain && outbound);
        QCOMPARE(plain.data(), outbound.data());
        QCOMPARE(r.n->quic()->handshakesStarted(), 1);
        const qint64 in0 = plain->bytesIn();
        QuicStream *q = plain->openStream();
        QVERIFY(q);
        q->write(QByteArray("ping"), true);
        QTRY_VERIFY_WITH_TIMEOUT(plain && plain->bytesIn() > in0, 3000);
    }

    // [ed3kidle-617] r4: the shared connection is not closed by the dial that ends first: the plain dial and the outbound
    // one share a handshake to an address that never answers; the peer's own connection in ends the plain dial, the
    // outbound one keeps waiting on the shared handshake (closed, it would have failed at once)
    void sharedDialOutlivesOtherDial()
    {
        Peer a(false), r(true);
        a.n->kad()->setPassiveForTests();
        r.n->kad()->setPassiveForTests();
        std::unique_ptr<QuicEndpoint> silent(silentEndpoint());
        const PeerAddr at{r.n->id(), addressOf(silent.get()), {}};
        QPointer<QuicConn> plain;
        bool plainCalled = false, outCalled = false;
        a.n->reach(at, [&](QuicConn *x) { plain = x; plainCalled = true; }, 8000);
        a.n->reach(at, [&](QuicConn *) { outCalled = true; }, 8000, true);
        QCOMPARE(a.n->handshakesForTests(), 1);
        QVERIFY(connectTo(r.n.get(), a.contact));
        QTRY_VERIFY_WITH_TIMEOUT(plainCalled, 5000);
        QVERIFY(plain && !plain->weDialled());
        QTest::qWait(500);
        QVERIFY(!outCalled);
        QCOMPARE(a.n->handshakesForTests(), 1);
    }

    // [rev-ed3kidle-617 r3] two dials of one endpoint to one target at once: both must get their own packets (the
    // dialled connections are found by the target's address, then by who unmasks: both do)
    // [ed3kidle-617] r4: one dialled connection per address and node: the second dial, while the first is in its
    // handshake or open, is the first connection, which keeps getting its packets; once it closed, a dial makes a new
    // one that gets them
    void revR3TwoDialsToOneTarget()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        auto *cli = new QuicEndpoint(Identity::generate(), kNet);
        auto *cs = new QUdpSocket;
        QVERIFY(cs->bind(QHostAddress::LocalHost, 0));
        cli->setSocket(cs);
        QPointer<QuicConn> a = cli->dial(r.n->id(), r.contact.ep, 10000);
        QCOMPARE(cli->dial(r.n->id(), r.contact.ep, 10000), a.data());   // r4: during its handshake
        QTRY_VERIFY_WITH_TIMEOUT(a && a->isReady(), 5000);
        const qint64 alone0 = a->bytesIn();                  // control: the same with a alone
        QuicStream *s0 = a->openStream();
        QVERIFY(s0);
        s0->write(QByteArray("ping"), true);
        QTest::qWait(1500);
        const qint64 alone = a->bytesIn() - alone0;
        QPointer<QuicConn> b = cli->dial(r.n->id(), r.contact.ep, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(b && b->isReady(), 5000);
        QuicStream *sa = a->openStream();
        QVERIFY(sa);
        const qint64 aIn0 = a->bytesIn();
        sa->write(QByteArray("ping"), true);
        QTest::qWait(1500);
        const qint64 aIn = a->bytesIn() - aIn0;
        qInfo("the first connection took %lld B for a stream alone, %lld B for the next after the second connected; first %s, second %s", alone, aIn,
              a && !a->isClosed() ? "live" : "closed", b && !b->isClosed() ? "live" : "closed");
        QVERIFY(aIn > 0);
        QCOMPARE(b.data(), a.data());                        // r4: the second dial is the first connection
        QCOMPARE(r.n->quic()->handshakesStarted(), 1);
        a->close(CloseNormal);                               // r4: closed, a dial makes a new one that hears
        QPointer<QuicConn> c = cli->dial(r.n->id(), r.contact.ep, 10000);
        QVERIFY(c.data() != a.data());
        QTRY_VERIFY_WITH_TIMEOUT(c && c->isReady(), 5000);
        QuicStream *sc = c->openStream();
        QVERIFY(sc);
        const qint64 cIn0 = c->bytesIn();
        sc->write(QByteArray("ping"), true);
        QTRY_VERIFY_WITH_TIMEOUT(c->bytesIn() > cIn0, 3000);
        delete cli;
    }


    // ---------------------------------------------------------------- [ed3kidle-617] r5

    // r5 (F1b): a failed dial counts once per connection. A plain and an outbound dial share one handshake to an address
    // that never answers, both still waiting when it gives up at 10 s: one failed dial from that host (each dial counted
    // it: 2, so the 8 an hour were used up after 4). A handshake we close ourselves is no failure. Counted also for a
    // loopback address of the named network (only mayDial exempts it)
    void failedDialCountedOnce()
    {
        Peer a(false);
        a.n->kad()->setPassiveForTests();
        std::unique_ptr<QuicEndpoint> silent(silentEndpoint());
        const PeerAddr at{randomBytes(16), addressOf(silent.get()), {}};
        QuicConn *mine = a.n->dialForTests(randomBytes(16), at.ep);   // the host is the count's key: this one first
        mine->close(CloseNormal);
        QTest::qWait(100);
        const int closedByUs = a.n->failedDialsForTests(at.ep);
        QCOMPARE(closedByUs, 0);
        int called = 0;
        a.n->reach(at, [&](QuicConn *) { ++called; }, 15000);
        a.n->reach(at, [&](QuicConn *) { ++called; }, 15000, true);
        QCOMPARE(a.n->handshakesForTests(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(a.n->failedDialsForTests(at.ep), 1, 14000);
        QTRY_COMPARE_WITH_TIMEOUT(called, 2, 3000);
        QTest::qWait(300);
        qInfo("one we closed: %d failed dial counted; a shared handshake that failed: %d", closedByUs, a.n->failedDialsForTests(at.ep));
        QCOMPARE(a.n->failedDialsForTests(at.ep), 1);
    }

    // r5 (F1c): the dial-back check does not close a connection another caller got. Our plain reach gets a connection
    // to the target; the target then dials in and the check runs (its reach hands out that same connection): the
    // plain caller's request on it is answered
    void dialBackLeavesSharedConnection()
    {
        Peer r(true), t(false);                              // a leaf: not in the table (that one maintenance verifies)
        r.n->kad()->setPassiveForTests();
        t.n->kad()->setPassiveForTests();
        QPointer<QuicConn> mine = connectTo(r.n.get(), t.contact);
        QVERIFY(mine && mine->weDialled());
        // the target's connection in, from another port of its host (its identity on an endpoint of its own). From the
        // target's own port, a second connection the other way stalled in its handshake in 2 of about 40 runs on a
        // starved CPU (the router accepted it and gave up at 10 s; the target had 1,324 B in): reported, not examined
        // in this round
        auto *theirs = new QuicEndpoint(t.id, kNet);
        auto *ts = new QUdpSocket;
        QVERIFY(ts->bind(QHostAddress::LocalHost, 0));
        theirs->setSocket(ts);
        QPointer<QuicConn> in;
        connect(r.n->quic(), &QuicEndpoint::incoming, this, [&](QuicConn *c) { in = c; });
        QVERIFY(theirs->dial(r.n->id(), r.contact.ep, 10000));
        QTRY_VERIFY_WITH_TIMEOUT(in && in->peerId() == t.n->id(), 10000);
        QVERIFY(r.n->kad()->wouldInsertForTests({t.n->id(), in->remote()}, true));
        HelloMsg h;
        h.caps = CapRouter;
        h.nat = 1;
        h.ep4 = in->remote().wire();
        const int checks = r.n->kad()->dialBacks();
        r.n->kad()->onSession(in, h);
        QCOMPARE(r.n->kad()->dialBacks(), checks + 1);
        QTest::qWait(200);                                   // the check's answer came (next turn of the loop)
        QVERIFY(mine && !mine->isClosed());
        KadRequestMsg m;
        m.target = randomBytes(16);
        m.want = 1;
        QCOMPARE(ask(r.n.get(), mine, m), int(Msg::KadAnswer));
        delete theirs;
    }

    // r5 (3b): a dial is not handed a connection within 5 s of its lapse close: that one is closed and a new one made
    // (still one per address), which connects
    void dialSkipsEndingConnection()
    {
        QuicEndpoint::s_idleTimeoutForTests = 7000;          // the lapse close at 6.3 s: near its end 1.3 s after the last packet
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        auto *cli = new QuicEndpoint(Identity::generate(), kNet);
        auto *cs = new QUdpSocket;
        QVERIFY(cs->bind(QHostAddress::LocalHost, 0));
        cli->setSocket(cs);
        QPointer<QuicConn> a = cli->dial(r.n->id(), r.contact.ep, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(a && a->isReady(), 5000);
        a->setLapse(true);
        QCOMPARE(cli->dial(r.n->id(), r.contact.ep, 10000), a.data());   // not near its end yet: shared
        QTRY_VERIFY_WITH_TIMEOUT(a && a->lapseNearEnd(), 4000);
        QPointer<QuicConn> b = cli->dial(r.n->id(), r.contact.ep, 10000);
        QVERIFY(b && b.data() != a.data());
        QVERIFY(!a || a->isClosed());
        QTRY_VERIFY_WITH_TIMEOUT(b && b->isReady(), 5000);
        delete cli;
    }

    // ---------------------------------------------------------------- [rev-ed3kidle-617 r4] the reviewer's rows, fourth look

    // [rev-ed3kidle-617 r4] 1(d): a dial naming another node at an address we hold a connection to (another id: the
    // mask differs) is not handed the first one, and the first stays able to hear: the mask keeps them apart. 1(e): a
    // connection we closed is never handed to the next dial
    void revR4OtherIdAndClosed()
    {
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        auto *cli = new QuicEndpoint(Identity::generate(), kNet);
        auto *cs = new QUdpSocket;
        QVERIFY(cs->bind(QHostAddress::LocalHost, 0));
        cli->setSocket(cs);
        QPointer<QuicConn> a = cli->dial(r.n->id(), r.contact.ep, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(a && a->isReady(), 5000);
        QPointer<QuicConn> other = cli->dial(randomBytes(16), r.contact.ep, 2000);   // another node at that address
        QVERIFY(other && other.data() != a.data());
        const qint64 in0 = a->bytesIn();
        QuicStream *q = a->openStream();
        QVERIFY(q);
        q->write(QByteArray("ping"), true);
        QTRY_VERIFY_WITH_TIMEOUT(a && a->bytesIn() > in0, 3000);
        QTRY_VERIFY_WITH_TIMEOUT(!other || other->isClosed(), 5000);
        QVERIFY(a && a->isReady());
        a->close(CloseNormal);
        QPointer<QuicConn> again = cli->dial(r.n->id(), r.contact.ep, 10000);
        QVERIFY(again && again.data() != a.data());
        QTRY_VERIFY_WITH_TIMEOUT(again && again->isReady(), 5000);
        qInfo("another id at the address: its own connection, closed at its give-up, the first heard; a closed one not handed out");
        delete cli;
    }

    // [rev-ed3kidle-617 r4] 1(a)/(c): a plain and an outbound dial share one handshake to an address that never
    // answers. Each caller gets its answer at its own timeout (300 ms and 1,000 ms here, the handshake's give-up is
    // 10 s); once both are over, the shared handshake still runs until its give-up (no dial closes it), then it is
    // gone. Then the same with the Node deleted while both dials run (ASan: nothing used after free)
    void revR4SharedHandshakeEnds_data()
    {
        QTest::addColumn<bool>("deleteNode");
        QTest::newRow("both time out") << false;
        QTest::newRow("node deleted mid-dial") << true;
    }
    void revR4SharedHandshakeEnds()
    {
        QFETCH(bool, deleteNode);
        auto a = std::make_unique<Peer>(false);
        a->n->kad()->setPassiveForTests();
        std::unique_ptr<QuicEndpoint> silent(silentEndpoint());
        const PeerAddr at{randomBytes(16), addressOf(silent.get()), {}};
        QElapsedTimer t;
        t.start();
        qint64 plainAt = -1, outAt = -1;
        bool plainNull = false, outNull = false;
        a->n->reach(at, [&](QuicConn *x) { plainAt = t.elapsed(); plainNull = !x; }, 1000);
        a->n->reach(at, [&](QuicConn *x) { outAt = t.elapsed(); outNull = !x; }, 300, true);
        QCOMPARE(a->n->handshakesForTests(), 1);
        if (deleteNode) {
            QTest::qWait(100);
            a.reset();
            QTest::qWait(500);
            qInfo("node deleted with a shared handshake running: callbacks plain %lld ms, outbound %lld ms", plainAt, outAt);
            return;
        }
        QTRY_VERIFY_WITH_TIMEOUT(plainAt >= 0 && outAt >= 0, 5000);
        const int after = a->n->handshakesForTests();
        QTRY_COMPARE_WITH_TIMEOUT(a->n->handshakesForTests(), 0, 15000);
        qInfo("shared handshake: outbound answered at %lld ms (null %d), plain at %lld ms (null %d); %d handshake left when both "
              "were over, gone after %lld ms", outAt, int(outNull), plainAt, int(plainNull), after, t.elapsed());
        QVERIFY(outNull && plainNull);
        QVERIFY2(outAt < 900, qPrintable(QString::number(outAt)));
        QVERIFY2(plainAt < 1900, qPrintable(QString::number(plainAt)));
    }

    // [rev-ed3kidle-617 r4] 2: an honest node 50 ms away each way (a relay) dials during a flood of forged Initials from
    // a thousand ports (from their own thread) at 0, 2,000 and 10,000 a second; the flood stops 3 s after the dial
    // began. Does it connect, when; what the flood cost (process CPU, RSS, Retry packets a second)
    void revR4EvictionFlood_data()
    {
        QTest::addColumn<int>("perSecond");
        QTest::newRow("no flood") << 0;
        QTest::newRow("2,000 a second") << 2000;
        QTest::newRow("5,000 a second") << 5000;
        QTest::newRow("10,000 a second") << 10000;
    }
    void revR4EvictionFlood()
    {
        QFETCH(int, perSecond);
        Peer r(true);
        r.n->kad()->setPassiveForTests();
        const auto pool = forgedInitials(r.n->id(), 40);
        RevRelay relay(r.contact.ep.port);
        const auto later = [&](QUdpSocket *s, quint16 *port, QList<QByteArray> &l) {
            const QList<QByteArray> held = l;
            l.clear();
            QTimer::singleShot(50, &relay, [s, port, held] {
                for (const QByteArray &d : held) s->writeDatagram(d, QHostAddress::LocalHost, *port);
            });
        };
        relay.toTarget = [&](QList<QByteArray> &l) { later(&relay.back, &relay.targetPort, l); };
        relay.toNode = [&](QList<QByteArray> &l) { later(&relay.front, &relay.nodePort, l); };
        const double c0 = revCpuMs();
        const qint64 m0 = revRssKb();
        const int retries0 = r.n->quic()->retriesSent();
#ifdef Q_OS_WIN
        if (perSecond) QSKIP("the flooder of this row uses POSIX sockets");
#endif
        std::unique_ptr<RevFlooder> flood;
        if (perSecond) flood = std::make_unique<RevFlooder>(pool, r.contact.ep.port, perSecond, 1000);
        QTest::qWait(1000);
        const int fullFlows = r.n->quic()->flows();
        auto *cli = new QuicEndpoint(Identity::generate(), kNet);
        auto *cs = new QUdpSocket;
        QVERIFY(cs->bind(QHostAddress::LocalHost, 0));
        cli->setSocket(cs);
        QElapsedTimer t;
        t.start();
        QPointer<QuicConn> c = cli->dial(r.n->id(), relay.ep(), 10000);
        bool stopped = false;
        qint64 sent = 0, readyAt = -1;
        QString stoppedErrors;   // [mac-617] the flooder's failed sends, when it stopped
        while (t.elapsed() < 12000 && c && !c->isClosed() && !c->isReady()) {
            QTest::qWait(10);
            if (!stopped && t.elapsed() >= 3000) {
                stopped = true;
                if (flood) sent = flood->sent;
                if (flood) stoppedErrors = flood->errors();
                flood.reset();
            }
        }
        if (c && c->isReady()) readyAt = t.elapsed();
        if (flood) sent = flood->sent;
        QString floodErrors;   // [mac-617]
        if (flood) floodErrors = flood->errors();
        flood.reset();
        const double cpu = revCpuMs() - c0;
        const double secs = (t.elapsed() + 1000) / 1000.0;
        qInfo("%d forged a second (%lld sent, %d flows when the dial began): the honest dial %s at %lld ms (the flood stopped at "
              "3 s); %d Retry (%.0f a second); process CPU %.0f ms (%.0f ms/s, the flooder thread included), RSS %+lld KB; "
              "the dialler dropped %d foreign packets; %s",
              perSecond, sent, fullFlows, readyAt >= 0 ? "connected" : "failed", readyAt >= 0 ? readyAt : t.elapsed(),
              r.n->quic()->retriesSent() - retries0, (r.n->quic()->retriesSent() - retries0) / secs, cpu, cpu / secs,
              revRssKb() - m0, cli->initialsRefused(),
              qPrintable(floodErrors.isEmpty() ? (stoppedErrors.isEmpty() ? QStringLiteral("no flood") : stoppedErrors) : floodErrors));
        delete cli;
        if (perSecond <= 2000) QVERIFY(readyAt >= 0);
    }

};

QTEST_GUILESS_MAIN(TstEd3kIdle)
#include "tst_ed3k_idle.moc"
