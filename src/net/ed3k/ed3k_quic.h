// SPDX-License-Identifier: GPL-3.0-or-later
// ed3k: the "quic-obfs" binding (Protocol.md 4): QUIC of OpenSSL with raw Ed25519 keys on both sides,
// over one UDP socket whose datagrams are masked. One thread owns an endpoint and everything it makes.
// OpenSSL 3.5 neither migrates connections nor tells the address of an accepted one, so every remote
// address gets a listener of its own here.
#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <functional>
#include <memory>

#include "ed3k_base.h"
#include "ed3k_count.h"
#include "ed3k_obfs.h"

class QUdpSocket;
typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;
typedef struct bio_st BIO;
typedef struct bio_method_st BIO_METHOD;

namespace mx::ed3k {

class QuicConn;
class QuicEndpoint;

// The close codes of 4.1
enum CloseCode : int { CloseNormal = 0, CloseNoKey, CloseWrongPeer, CloseDenied, CloseProtocol, CloseBusy };

// The datagrams of one SSL object (a client connection, or the listener of one remote address)
struct QuicPath {
    QuicEndpoint *ep = nullptr;
    Endpoint remote;
    QByteArray obfId;                  // keys the datagrams
    Direction out = ToAcceptor;        // direction of what we send
    QList<QByteArray> inbox;           // QUIC datagrams not read yet
    qint64 inboxBytes = 0;
    QList<QByteArray> late;            // tests: datagrams held for the last SSL_handle_events of a pump
    int longSent[4] = {};              // long-header packets sent, by type (the third goes unsplit)
    qint64 lastIn = 0;
    // [ed3kidle-617] an accepted flow whose address no Retry validated: until its handshake completed, what we put on
    // the wire towards it, our header, padding and fragments included, stays within 3 times what came from it on the
    // wire (4.4 "Anti-amplification"); a datagram beyond is not sent, QUIC sends it again on the next Initial
    bool amplificationLimit = false;
    qint64 wireIn = 0, wireOut = 0;
    int heldBack = 0;                  // datagrams not sent for that limit
    // [ed3kidle-617] r3: of a flow's listener without address validation, its one connection: the first Initial's
    // destination connection ID, then the source IDs we sent (OpenSSL's server never gives the peer another)
    QList<QByteArray> ids;
    int retries = 0;                   // Retry packets sent
    QByteArray odcid;                  // [ed3kidle-617] r3: of a dialled one, the first Initial's destination ID
};

// [ed3kidle-617] the destination and source connection IDs of a QUIC long-header packet (RFC 9000 17.2, at most 20
// bytes each); false when it is none or is cut short
bool quicLongHeaderIds(QByteArrayView packet, QByteArrayView *dcid, QByteArrayView *scid);
// [ed3kidle-617] r3: a QUIC datagram for a connection we dialled holds a version negotiation or a Retry whose integrity
// tag (RFC 9001 5.8) is not of our first Initial's destination ID `odcid`: a packet the server did not send us
bool quicForeignControl(QByteArrayView datagram, const QByteArray &odcid);

// One exchange: a bidirectional stream.
class QuicStream : public QObject {
    Q_OBJECT
public:
    ~QuicStream() override;
    QuicConn *conn() const { return m_conn; }
    bool ours() const { return m_ours; }
    void write(const QByteArray &b, bool finish = false);
    void finish() { write({}, true); }
    void leave();                                  // deliver what is written, read no more, then gone
    void reset();                                  // give up both directions, code 0
    qint64 pending() const { return m_out.size(); }  // bytes not yet taken by QUIC
    qint64 unacked() const;                        // bytes written and not yet acknowledged by the peer
    qint64 written() const { return m_written; }   // bytes written, all told
    qint64 acked() const { return m_written - unacked(); }   // the first so many bytes are acknowledged
    QByteArray readAll() { return read(m_in.size()); }
    QByteArray read(qint64 max);
    qint64 available() const { return m_in.size(); }
    qint64 id() const;                             // QUIC's stream number; 0 carries the Hello
    bool atEnd() const { return m_end; }           // the peer half-closed
    void pauseReading(bool on);                    // flow control then holds the peer back
    // [ed3kcount-617] the kind of this exchange (Traffic::Class) by its first frame; the bytes counted before move along
    void setTrafficClass(int c);
    int trafficClass() const { return m_class; }   // -1: not known yet
    Counters *counters() const { return m_count; }
signals:
    void readyRead();                              // new data, or the peer half-closed
    void drained();                                // everything written was taken
    void failed();                                 // reset, or the connection is gone
private:
    friend class QuicConn;
    QuicStream(QuicConn *c, SSL *s, bool ours);
    bool pump();                                   // true: it read, wrote, ended or failed
    void fail();
    QPointer<QuicConn> m_conn;
    SSL *m_ssl = nullptr;
    QByteArray m_out, m_in;
    qint64 m_written = 0;
    Counters *m_count = nullptr;                   // [ed3kcount-617] the endpoint's, which outlives its streams
    int m_class = -1;
    qint64 m_countIn = 0, m_countOut = 0;          // bytes of this stream counted so far
    bool m_ours = false, m_finish = false, m_finished = false, m_end = false, m_dead = false, m_paused = false, m_leaving = false;
};

class QuicConn : public QObject {
    Q_OBJECT
public:
    ~QuicConn() override;
    Endpoint remote() const { return m_remote; }
    QByteArray peerId() const { return m_peerId; }        // known once ready
    QByteArray peerKey() const { return m_peerKey; }
    bool weDialled() const { return m_client; }
    bool isReady() const { return m_ready && !m_closed; }
    bool isClosed() const { return m_closed; }
    QuicStream *openStream();                             // null when not possible now
    void close(int code = CloseNormal);
    // an Error{MALFORMED} this node answered on the connection: more than 8 a minute close it with PROTOCOL (5,
    // spec 334c62b); true when this one closed it
    bool malformedAnswered();
    qint64 bytesIn() const { return m_bytesIn; }
    int streamCount() const;                              // open exchanges
    QString keyExchange() const;                          // the TLS group agreed on, "x25519"; empty before
    int exchanges() const { return m_exchanges; }         // [ed3kcount-617] exchanges but the Hello, either side
    // [ed3kidle-617] kept for nothing (4.1: no file stream, relay or index link): while no exchange is open no PING
    // goes out (OpenSSL's own, at half the idle timeout), and it closes with CLOSED 27 s after the peer's last packet,
    // before the 30 s idle timeout would end it unnoticed (a tenth of a shorter one the peer announced before it)
    void setLapse(bool on);
    bool quiet() const;                                   // lapse on, no exchange, nothing in for a third of the timeout
    bool lapseNearEnd() const;                            // [ed3kidle-617] within 5 s of its close: not handed out
    bool ending() const;                                  // [ed3kidle-617] r5: lapseNearEnd, or closing (either side)
    // [ed3kidle-617] the peer closed it with CLOSED (4.1), or OpenSSL took that in and closed() is yet to come (its
    // streams fail first, in the same pump)
    bool peerClosedNormally() const;
signals:
    void ready();
    void newStream(mx::ed3k::QuicStream *s);
    void closed(int code, bool byPeer);                   // code -1: timeout, TLS failure
private:
    friend class QuicEndpoint;
    friend class QuicStream;
    QuicConn(QuicEndpoint *e, SSL *s, bool client);
    void pump();
    void pumpSoon();
    bool workLeft();                                      // something taken in that no stream acted on yet
    void done(int code, bool byPeer);
    void takePeerKey();
    bool lapsing() const;                                 // [ed3kidle-617] setLapse() on and no exchange open
    qint64 sinceIn() const;                               // ms since the peer's last datagram
    qint64 lapseQuietMs() const { return m_idleMs / 3; }
    qint64 lapseCloseMs() const { return m_idleMs - m_idleMs / 10; }
    void arm();                                           // the timer to OpenSSL's next deadline, see setLapse()
    QPointer<QuicEndpoint> m_ep;
    SSL *m_ssl = nullptr;
    std::shared_ptr<QuicPath> m_path;
    Endpoint m_remote;
    QByteArray m_expect, m_peerId, m_peerKey;             // m_expect: the (first 12 bytes of the) node ID dialled
    QList<QPointer<QuicStream>> m_streams;
    QTimer m_timer, m_giveUp;
    qint64 m_bytesIn = 0;
    QList<qint64> m_malformed;                             // when the last ones were answered (ms)
    bool m_client = false, m_ready = false, m_closed = false, m_pumping = false, m_lapse = false, m_closedByPeer = false;
    int m_closeCode = 0;                                  // [ed3kidle-617] as closed() said
    qint64 m_idleMs = 30000;                              // [ed3kidle-617] the idle timeout agreed (4.1)
    int m_idleRounds = 0;                                 // pumps in a row that work was left for and none was done
    int m_exchanges = 0;                                  // [ed3kcount-617]
};

class QuicEndpoint : public QObject {
    Q_OBJECT
public:
    QuicEndpoint(std::shared_ptr<Identity> id, const QString &network, QObject *parent = nullptr);
    ~QuicEndpoint() override;
    bool isUsable() const { return m_clientCtx && m_serverCtx; }
    void setSocket(QUdpSocket *s);                        // bound already; owned by the endpoint
    quint16 port() const;
    bool namedNetwork() const { return !m_netId.isEmpty(); }
    const Identity &identity() const { return *m_id; }

    // id: the peer's node ID, or its first 12 bytes. Never null; a failure shows as closed(). [ed3kidle-617] r4: one
    // dialled connection per address and node (its first 12 bytes): while one is open or in its handshake, a dial
    // returns it (timeoutMs then changes nothing)
    QuicConn *dial(const QByteArray &id, const Endpoint &to, int timeoutMs = 10000);
    void sendProbe(const QByteArray &nodeId, const Endpoint &to, quint64 nonce);
    void blockHost(const Endpoint &e, qint64 ms);         // no new flows from there (4.6)
    // bytes on the wire: accounted by the owner (down, up)
    std::function<void(qint64, qint64)> traffic;
    static inline std::function<void(const QuicEndpoint *, const Endpoint &, qint64)> s_sentForTests;   // measurements
    // [ed3kidle-617] tests: what OpenSSL's message callback tells of the QUIC packets and frames of the endpoints made
    // while it is set (sent: ours; contentType: SSL3_RT_QUIC_PACKET, SSL3_RT_QUIC_FRAME_FULL, ..._HEADER, ..._PADDING)
    static inline std::function<void(const QuicEndpoint *, bool sent, int contentType, QByteArrayView data)> s_quicMsgForTests;
    static inline bool s_autoTickForTests = false;        // [ed3kidle-617] tests: OpenSSL's default, a packet per write
    static inline QList<const QuicEndpoint *> s_asBeforeForTests;   // [ed3kidle-617] tests: their connections never lapse
    // [ed3kidle-617] r4 tests: their dials always open a new connection, as another program's node may, to test the
    // side that takes a second connection from one address
    static inline QList<const QuicEndpoint *> s_newConnEachDialForTests;
    // [ed3kidle-617] a new address answers a Retry first while this many handshakes run, or more than
    // s_newFlowsPerSecond new flows came in a second, and 10 s after (flood-protection.md 2 "guarded"); tests: 0 =
    // always, as before. r3: a flow takes one connection without a Retry at most, its first (see Flow)
    static inline int s_guardFrom = 16;
    static inline int s_newFlowsPerSecond = 4;
    bool guardedForTests() const;
    int pendingHandshakes() const;                        // accepted connections still in their handshake
    int heldBackForTests() const;                         // datagrams the 4.4 limit held back, all flows
    static inline int s_amplificationFactor = 3;          // [ed3kidle-617] 4.4 (RFC 9000 8.1); tests lower it
    // [ed3kidle-617] flood-protection.md 3: handshakes started without a token, per host, site and block in a second;
    // beyond, the group gets a Retry as if guarded. A private address of a named network is exempt as in 4.6 (tests
    // clear it); tests widen the window
    bool privateExempt = true;
    static inline qint64 s_startWindow = 1000;
    static inline int s_idleTimeoutForTests = 30000;      // [ed3kidle-617] what dial() announces (4.1); tests lower it
    int handshakesStarted() const { return m_started; }   // [ed3kidle-617] connections accepted, all told
    // [ed3kidle-617] r3: datagrams handed to no OpenSSL object: a long header not of version 1, one for no listener of
    // its flow, at a dialled connection a packet the server did not send (quicForeignControl)
    int initialsRefused() const { return m_refused; }
    int retriesSent() const { return m_retries; }
    int retriesSentTo(const Endpoint &e) const;           // while its flow lives
    int pendingMostForTests() const { return m_pendingMost; }
    std::function<void(const QByteArray &)> stray;        // a datagram that is not ed3k
    std::function<void(const Endpoint &)> unmasked;       // a datagram of ours arrived (step 1 or 2 of 4.5)
    int flows() const { return int(m_flows.size()); }
    // tests: every datagram for a ready connection reaches OpenSSL only in the last SSL_handle_events of a pump
    // (after the streams were read and written), the order that lost wakeups need. Only once the connections are
    // ready: before, the datagrams held are never handed on and no handshake completes
    void setLateForTests(bool on) { m_lateForTests = on; }
    void send(QuicPath *p, QByteArrayView quic);          // called by OpenSSL through the BIO
    // [ed3kcount-617] what this endpoint and its node count (ed3k_count.h); its own until the owner gives one before
    // the start (the plugin keeps one over restarts). Never null
    Counters *counters() const { return m_count.get(); }
    void setCounters(std::shared_ptr<Counters> c) { if (c) m_count = std::move(c); }
signals:
    void incoming(mx::ed3k::QuicConn *c);                 // handshake complete
    void probe(quint64 nonce, const mx::ed3k::Endpoint &from);
private:
    friend class QuicConn;
    // everything that arrives from one address and port. [ed3kidle-617] r3: a flow taken while not under load starts
    // with `open`, a listener without address validation that takes the one connection of the flow's first Initial
    // and nothing else (openTakes); every other connection of the flow goes through `listener`, which asks a Retry of
    // it, as every flow did before. A flow taken under load has `listener` only. What a forged packet can do to each
    // state: the table at the head of tests/ed3k/tst_ed3k_idle.cpp
    struct Flow {
        SSL *listener = nullptr;                          // made at the first Initial `open` does not take
        std::shared_ptr<QuicPath> path;
        SSL *open = nullptr;                              // freed once its connection ended
        std::shared_ptr<QuicPath> openPath;               // under the 4.4 limit until its handshake completed
        QPointer<QuicConn> openConn;
        bool openTaken = false;
        QList<QPointer<QuicConn>> conns;                  // of both
        qint64 born = 0;
    };
    bool openTakes(const Flow &f, QByteArrayView quic) const;
    std::shared_ptr<QuicPath> newPath(const Endpoint &from);
    SSL *newListener(const std::shared_ptr<QuicPath> &p, bool validate);
    static void endOpen(Flow &f);
    static qint64 lastHeard(const Flow &f);               // [ed3kidle-617] r4: its creation or its last packet in
    bool dropIdlestFlow();
    void readSocket();
    void received(const Endpoint &from, const QByteArray &datagram);
    void deliver(QuicPath *p, const QByteArray &quic);
    void pumpFlow(const Endpoint &from);
    void writeWire(const QByteArray &d, const Endpoint &to, int wire);   // wire: Traffic::Wire, for the counters
    void housekeeping();
    SSL_CTX *makeCtx(bool server);
    BIO *makeBio(const std::shared_ptr<QuicPath> &p);
    bool overStartBudget(const Endpoint &from) const;     // [ed3kidle-617] flood-protection.md 3

    std::shared_ptr<Identity> m_id;
    std::shared_ptr<Counters> m_count = std::make_shared<Counters>();   // [ed3kcount-617]
    QByteArray m_netId, m_obfId;
    QUdpSocket *m_sock = nullptr;
    SSL_CTX *m_clientCtx = nullptr, *m_serverCtx = nullptr;
    QMultiHash<Endpoint, QPointer<QuicConn>> m_dialled;
    QHash<Endpoint, Flow> m_flows;
    Reassembler m_fragments;
    MsgIds m_msgIds;                                      // 4.4: no msg_id again towards one address within 3 s
    QHash<QByteArray, qint64> m_blocked;
    QElapsedTimer m_clock;
    QTimer m_house;
    bool m_lateForTests = false;
    // [ed3kidle-617] new flows ("new") and handshakes started without a token (per host, site, block): only these add
    // keys, at most s_newFlowsPerSecond flows a window unguarded, so the map stays small under any flood
    RateCounter m_starts{s_startWindow};
    int m_started = 0, m_refused = 0, m_retries = 0, m_pendingMost = 0;
    qint64 m_guardUntil = 0;                              // [ed3kidle-617] on m_clock
};

} // namespace mx::ed3k
