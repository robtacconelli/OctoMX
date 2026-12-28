// SPDX-License-Identifier: GPL-3.0-or-later
#include "ed3k_quic.h"

#include <QtCore/QDateTime>
#include <QtCore/QVarLengthArray>
#include <QtCore/QVariant>
#include <QtCore/QtEndian>
#include <QtNetwork/QUdpSocket>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/quic.h>
#include <openssl/ssl.h>
#ifdef Q_OS_WIN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/time.h>
#endif
#include <algorithm>
#include <cstring>

#include "ed3k_version.h"
#include "mx/net_policy.h"

namespace mx::ed3k {

namespace {

constexpr int kMaxFlows = 512;                 // remote addresses that dialled in and are still open
constexpr qint64 kGuardHold = 10000;           // [ed3kidle-617] a Retry for all so long after the load (a handshake's time)
constexpr int kMaxInbox = 512 * 1024;          // datagrams waiting for one connection
constexpr int kStreamBuffer = 256 * 1024;      // bytes read from a stream before its reader takes them

struct BioState { std::shared_ptr<QuicPath> path; };

BIO_ADDR *toBioAddr(const Endpoint &e, BIO_ADDR *a)
{
    if (e.v4()) BIO_ADDR_rawmake(a, AF_INET, e.ip.constData(), 4, qToBigEndian(e.port));
    else if (e.v6()) BIO_ADDR_rawmake(a, AF_INET6, e.ip.constData(), 16, qToBigEndian(e.port));
    return a;
}

int bioRecv(BIO *b, BIO_MSG *msg, size_t stride, size_t num, uint64_t, size_t *done)
{
    auto *s = static_cast<BioState *>(BIO_get_data(b));
    *done = 0;
    while (s && *done < num && !s->path->inbox.isEmpty()) {
        auto *m = reinterpret_cast<BIO_MSG *>(reinterpret_cast<char *>(msg) + *done * stride);
        const QByteArray d = s->path->inbox.takeFirst();
        s->path->inboxBytes -= d.size();
        if (size_t(d.size()) > m->data_len) continue;        // cannot be a datagram QUIC would accept
        std::memcpy(m->data, d.constData(), size_t(d.size()));
        m->data_len = size_t(d.size());
        m->flags = 0;
        if (m->peer) toBioAddr(s->path->remote, m->peer);
        if (m->local) BIO_ADDR_clear(m->local);
        ++*done;
    }
    if (*done) return 1;
    ERR_raise(ERR_LIB_BIO, BIO_R_NON_FATAL);
    return 0;
}

long bioCtrl(BIO *, int cmd, long, void *)
{
    switch (cmd) {
    case BIO_CTRL_FLUSH: return 1;
    case BIO_CTRL_DGRAM_GET_EFFECTIVE_CAPS:
    case BIO_CTRL_DGRAM_GET_CAPS: return BIO_DGRAM_CAP_HANDLES_DST_ADDR | BIO_DGRAM_CAP_PROVIDES_SRC_ADDR;
    case BIO_CTRL_DGRAM_GET_MTU: return 1452;                // what fits a datagram we may receive
    default: return 0;
    }
}

int bioDestroy(BIO *b)
{
    delete static_cast<BioState *>(BIO_get_data(b));
    BIO_set_data(b, nullptr);
    return 1;
}

// a raw key proves itself by the handshake; it has to pass the strict checks of 10.7 there, or the handshake fails
// (bad_certificate, 4.1). Its ID is checked after
int checkPeerKey(X509_STORE_CTX *ctx, void *)
{
    EVP_PKEY *k = X509_STORE_CTX_get0_rpk(ctx);
    QByteArray key(32, 0);
    size_t n = 32;
    return k && EVP_PKEY_id(k) == EVP_PKEY_ED25519 && EVP_PKEY_get_raw_public_key(k, reinterpret_cast<uchar *>(key.data()), &n) == 1
           && n == 32 && strictPublicKey(key);
}

int chooseAlpn(SSL *, const unsigned char **out, unsigned char *outLen, const unsigned char *in, unsigned int inLen, void *)
{
    const size_t want = std::strlen(version::alpn);
    for (unsigned int i = 0; i < inLen && i + 1 + in[i] <= inLen; i += 1 + in[i]) {
        if (in[i] == want && std::memcmp(in + i + 1, version::alpn, want) == 0) {
            *out = in + i + 1;
            *outLen = in[i];
            return SSL_TLSEXT_ERR_OK;
        }
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

// [ed3kidle-617] tests only (s_quicMsgForTests): the packets and frames OpenSSL sends and takes
void quicMsg(int writeP, int, int contentType, const void *buf, size_t len, SSL *, void *arg)
{
    if (QuicEndpoint::s_quicMsgForTests)
        QuicEndpoint::s_quicMsgForTests(static_cast<const QuicEndpoint *>(arg), writeP != 0, contentType,
                                        QByteArrayView(static_cast<const char *>(buf), qsizetype(len)));
}

} // namespace

int ed3kBioSend(BIO *b, BIO_MSG *msg, size_t stride, size_t num, uint64_t, size_t *done)
{
    auto *s = static_cast<BioState *>(BIO_get_data(b));
    for (*done = 0; *done < num; ++*done) {
        auto *m = reinterpret_cast<BIO_MSG *>(reinterpret_cast<char *>(msg) + *done * stride);
        if (s && s->path->ep)
            s->path->ep->send(s->path.get(), QByteArrayView(static_cast<const char *>(m->data), qsizetype(m->data_len)));
        m->flags = 0;
    }
    return 1;
}

namespace {
BIO_METHOD *bioMethod()
{
    static BIO_METHOD *m = [] {
        BIO_METHOD *x = BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "ed3k datagrams");
        BIO_meth_set_sendmmsg(x, ed3kBioSend);
        BIO_meth_set_recvmmsg(x, bioRecv);
        BIO_meth_set_ctrl(x, bioCtrl);
        BIO_meth_set_destroy(x, bioDestroy);
        return x;
    }();
    return m;
}
} // namespace

// ---------------------------------------------------------------- a stream
QuicStream::QuicStream(QuicConn *c, SSL *s, bool ours) : QObject(c), m_conn(c), m_ssl(s), m_ours(ours)
{
    SSL_set_mode(s, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (c && c->m_ep) m_count = c->m_ep->counters();       // [ed3kcount-617]
}

QuicStream::~QuicStream() { SSL_free(m_ssl); }

void QuicStream::write(const QByteArray &b, bool fin)
{
    if (m_dead || m_finish) return;
    m_out += b;
    m_written += b.size();
    m_finish = fin;
    if (m_conn) m_conn->pumpSoon();
}

void QuicStream::leave()
{
    if (m_dead) return;
    m_leaving = true;
    m_in.clear();
    write({}, true);
    if (m_conn) m_conn->pumpSoon();
}

void QuicStream::reset()
{
    if (m_dead) return;
    m_dead = true;
    if (!m_finished) {
        SSL_STREAM_RESET_ARGS a{};
        SSL_stream_reset(m_ssl, &a, sizeof a);
    }
    if (m_conn) m_conn->pumpSoon();
    deleteLater();                                   // freeing it tells the peer to stop sending
}

void QuicStream::fail()
{
    if (m_dead) return;
    m_dead = true;
    deleteLater();
    emit failed();
}

qint64 QuicStream::unacked() const
{
    uint64_t n = 0;
    if (m_ssl && !m_dead) SSL_get_stream_write_buf_used(m_ssl, &n);
    return m_out.size() + qint64(n);
}

QByteArray QuicStream::read(qint64 max)
{
    const bool full = m_in.size() >= kStreamBuffer;
    QByteArray r;
    if (max >= m_in.size()) {
        r = std::move(m_in);
        m_in = {};
    } else if (max > 0) {
        r = m_in.left(max);
        m_in.remove(0, max);
    }
    if (full && m_in.size() < kStreamBuffer && m_conn) m_conn->pumpSoon();
    return r;
}

qint64 QuicStream::id() const { return qint64(SSL_get_stream_id(m_ssl)); }

// [ed3kcount-617] the first class an exchange gets counts it, asked or asking; a later one (Node::request's INDEX before
// the frame's own) only moves its bytes
void QuicStream::setTrafficClass(int c)
{
    if (!m_count || c == m_class || c < 0 || c >= Traffic::Classes) return;
    const int was = m_class < 0 ? int(Traffic::Other) : m_class;
    m_count->bytes[0][was] -= m_countIn;
    m_count->bytes[1][was] -= m_countOut;
    m_count->bytes[0][c] += m_countIn;
    m_count->bytes[1][c] += m_countOut;
    if (m_class < 0) {
        ++(m_ours ? m_count->asking : m_count->asked)[c];
        if (c != Traffic::Hello && m_conn) ++m_conn->m_exchanges;
    }
    m_class = c;
}

void QuicStream::pauseReading(bool on)
{
    m_paused = on;
    if (!on && m_conn) m_conn->pumpSoon();
}

bool QuicStream::pump()
{
    const QPointer<QuicStream> self(this);
    bool wrote = false;
    while (!m_dead && !m_finished && (!m_out.isEmpty() || m_finish)) {
        size_t n = 0;
        ERR_clear_error();
        int ok = 0;
        if (m_out.isEmpty()) {
            ok = SSL_stream_conclude(m_ssl, 0);
            m_finished = true;
        } else {
            ok = SSL_write_ex2(m_ssl, m_out.constData(), size_t(m_out.size()), 0, &n);
            m_out.remove(0, qsizetype(n));
            if (m_count) {                                    // [ed3kcount-617] what QUIC took
                m_count->bytes[1][m_class < 0 ? int(Traffic::Other) : m_class] += qint64(n);
                m_countOut += qint64(n);
            }
            wrote = wrote || n > 0;
        }
        if (!ok) {
            const int e = SSL_get_error(m_ssl, 0);
            if (e != SSL_ERROR_WANT_WRITE && e != SSL_ERROR_WANT_READ && !m_finished) {
                // the peer stopped reading: what it still sends is of no use either
                fail();
                return true;
            }
            break;
        }
    }
    if (m_leaving && !m_dead) {
        if (!m_finished) return wrote;
        m_dead = true;
        deleteLater();
        return true;
    }
    bool news = false;
    while (!m_dead && !m_end && !m_paused && m_in.size() < kStreamBuffer) {
        char buf[16384];
        size_t n = 0;
        ERR_clear_error();
        if (SSL_read_ex(m_ssl, buf, sizeof buf, &n)) {
            m_in.append(buf, qsizetype(n));
            if (m_count) {                                    // [ed3kcount-617]
                m_count->bytes[0][m_class < 0 ? int(Traffic::Other) : m_class] += qint64(n);
                m_countIn += qint64(n);
            }
            news = true;
            continue;
        }
        const int e = SSL_get_error(m_ssl, 0);
        if (e == SSL_ERROR_ZERO_RETURN) {
            m_end = true;
            news = true;
        } else if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) {
            if (news) emit readyRead();              // what arrived before the reset still counts
            if (self) fail();
            return true;
        }
        break;
    }
    if (news) emit readyRead();
    if (self && !m_dead && wrote && m_out.isEmpty()) emit drained();
    if (self && !m_dead && m_finished && m_end && m_in.isEmpty()) {       // both directions are over
        m_dead = true;
        deleteLater();
    }
    return wrote || news;
}

// ---------------------------------------------------------------- a connection
QuicConn::QuicConn(QuicEndpoint *e, SSL *s, bool client) : QObject(e), m_ep(e), m_ssl(s), m_client(client)
{
    m_timer.setSingleShot(true);
    // [timers-615] coarse, as a QTimer is by default, said here: armed with OpenSSL's next deadline after every pump,
    // one per connection. Measured over the ed3k transfer tests: about 3 % of the deadlines are 20 ms or less, a third
    // are the 25 ms ACK delay; a floor of 21 ms changed no transfer time there, but no test loses packets
    m_timer.setTimerType(Qt::CoarseTimer);
    m_giveUp.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, &QuicConn::pump);
    connect(&m_giveUp, &QTimer::timeout, this, [this] { if (!m_ready) done(-1, false); });
}

QuicConn::~QuicConn()
{
    for (const auto &s : std::as_const(m_streams)) delete s.data();
    SSL_free(m_ssl);
}

QuicStream *QuicConn::openStream()
{
    if (!isReady()) return nullptr;
    ERR_clear_error();
    SSL *s = SSL_new_stream(m_ssl, SSL_STREAM_FLAG_NO_BLOCK);
    if (!s) return nullptr;
    auto *q = new QuicStream(this, s, true);
    m_streams << q;
    return q;
}

int QuicConn::streamCount() const
{
    int n = 0;
    for (const auto &s : m_streams)
        if (s && !s->m_dead && !(s->m_finished && s->m_end)) ++n;
    return n;
}

QString QuicConn::keyExchange() const
{
    if (!m_ssl || !m_ready) return {};
    const char *n = SSL_group_to_name(m_ssl, SSL_get_negotiated_group(m_ssl));
    return n ? QString::fromLatin1(n).toLower() : QString();
}

void QuicConn::close(int code)
{
    if (m_closed) return;
    SSL_SHUTDOWN_EX_ARGS a{};
    a.quic_error_code = quint64(code);
    ERR_clear_error();
    SSL_shutdown_ex(m_ssl, SSL_SHUTDOWN_FLAG_RAPID | SSL_SHUTDOWN_FLAG_NO_STREAM_FLUSH | SSL_SHUTDOWN_FLAG_NO_BLOCK, &a, sizeof a);
    SSL_handle_events(m_ssl);
    done(code, false);
}

void QuicConn::done(int code, bool byPeer)
{
    if (m_closed) return;
    m_closed = true;
    m_closeCode = code;
    m_closedByPeer = byPeer;
    m_timer.stop();
    m_giveUp.stop();
    const QPointer<QuicConn> self(this);
    const auto streams = m_streams;
    for (const auto &s : streams) {
        if (s) s->fail();
        if (!self) return;
    }
    emit closed(code, byPeer);
    if (self) deleteLater();
}

bool QuicConn::malformedAnswered()
{
    const qint64 t = QDateTime::currentMSecsSinceEpoch();
    m_malformed.removeIf([t](qint64 at) { return t - at >= 60000; });
    m_malformed << t;
    if (m_malformed.size() <= 8 || m_closed) return false;
    // after this turn of the event loop, so the Error that counted is written first
    QTimer::singleShot(0, this, [this] { close(CloseProtocol); });
    return true;
}

void QuicConn::takePeerKey()
{
    EVP_PKEY *k = SSL_get0_peer_rpk(m_ssl);
    size_t n = 32;
    m_peerKey.resize(32);
    if (!k || EVP_PKEY_id(k) != EVP_PKEY_ED25519
        || EVP_PKEY_get_raw_public_key(k, reinterpret_cast<uchar *>(m_peerKey.data()), &n) != 1 || n != 32
        || !strictPublicKey(m_peerKey)) {
        m_peerKey.clear();
        return;
    }
    m_peerId = nodeIdOf(m_peerKey);
}

void QuicConn::pumpSoon()
{
    if (!m_closed) m_timer.start(0);
}

// [ed3kidle-617] a lapsing connection (setLapse): OpenSSL's deadlines a third of the idle timeout after the peer's last
// datagram or later are its PING (half the idle timeout) and the idle timeout, not an ACK or a loss timer of an
// exchange; it closes a tenth of the idle timeout before its end (27 s of 30 s). The timeout is the one both sides
// agreed, the lower of the two (RFC 9000 10.1): a peer announcing a shorter one is closed before it times out

void QuicConn::setLapse(bool on)
{
    on = on && !QuicEndpoint::s_asBeforeForTests.contains(m_ep.data());
    if (on == m_lapse || m_closed) return;
    m_lapse = on;
    if (!on) return pumpSoon();                       // what OpenSSL has due goes out, the PING too
    if (m_ready && !m_pumping && m_timer.isActive() && m_timer.remainingTime() > 0) {
        m_timer.stop();
        arm();
    }
}

bool QuicConn::lapsing() const
{
    return m_lapse && m_ready && streamCount() == 0;
}

bool QuicConn::peerClosedNormally() const
{
    if (m_closed) return m_closedByPeer && m_closeCode == CloseNormal;
    SSL_CONN_CLOSE_INFO info{};
    return m_ssl && SSL_get_conn_close_info(m_ssl, &info, sizeof info) && !(info.flags & SSL_CONN_CLOSE_FLAG_LOCAL)
           && !(info.flags & SSL_CONN_CLOSE_FLAG_TRANSPORT) && info.error_code == CloseNormal;
}

bool QuicConn::quiet() const
{
    return m_lapse && m_ready && !m_closed && streamCount() == 0 && sinceIn() >= lapseQuietMs();
}

// both sides close about lapseCloseMs() after the last packet between them: a request sent later than 5 s before that
// could meet the peer's CLOSED on the way (it closes up to half a round trip earlier than we do). Node::reach hands out
// none so close to its end, so one handed out has 5 s at least to be used in (what a request needs is one pump)
bool QuicConn::ending() const
{
    SSL_CONN_CLOSE_INFO info{};
    return lapseNearEnd() || (m_ssl && SSL_get_conn_close_info(m_ssl, &info, sizeof info) == 1);
}

bool QuicConn::lapseNearEnd() const
{
    return m_lapse && m_ready && streamCount() == 0 && sinceIn() >= lapseCloseMs() - 5000;
}

qint64 QuicConn::sinceIn() const
{
    return m_ep && m_path ? m_ep->m_clock.elapsed() - m_path->lastIn : 0;
}

void QuicConn::arm()
{
    timeval tv{};
    int never = 0;
    if (!SSL_get_event_timeout(m_ssl, &tv, &never) || never) return;
    qint64 ms = qint64(tv.tv_sec) * 1000 + qint64(tv.tv_usec + 999) / 1000;
    // [ed3kidle-617] 4.1: "Otherwise it sends none and lets the timeout run, or closes with CLOSED". Before, every
    // connection sent OpenSSL's PING at 15 s and took its ACK until the sweep closed it at 30 s
    if (lapsing() && sinceIn() + ms >= lapseQuietMs()) ms = lapseCloseMs() - sinceIn();
    m_timer.start(int(qBound(qint64(1), ms, qint64(60000))));
}

void QuicConn::pump()
{
    if (m_closed || m_pumping) return;
    // [ed3kidle-617] lapsing and nothing came for a third of the idle timeout (a datagram would be newer): all OpenSSL has
    // due is its PING, or its idle timeout; a timer armed while an exchange was still open comes here too
    if (lapsing() && sinceIn() >= lapseQuietMs()) {
        if (sinceIn() >= lapseCloseMs()) return close(CloseNormal);
        m_timer.start(int(lapseCloseMs() - sinceIn()));
        return;
    }
    const QPointer<QuicConn> self(this);
    m_pumping = true;
    ERR_clear_error();
    if (!m_ready) {
        const int r = SSL_do_handshake(m_ssl);
        if (r != 1) {
            const int e = SSL_get_error(m_ssl, r);
            if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) {
                m_pumping = false;
                done(-1, false);
                return;
            }
        } else {
            m_ready = true;
            m_giveUp.stop();
            if (m_path) m_path->amplificationLimit = false;   // [ed3kidle-617] the address is proven (4.4)
            uint64_t idle = 0;                        // [ed3kidle-617] the lower of the two sides' (RFC 9000 10.1)
            if (SSL_get_feature_negotiated_uint(m_ssl, SSL_VALUE_QUIC_IDLE_TIMEOUT, &idle) && idle > 0)
                m_idleMs = qint64(qMin<uint64_t>(idle, 30000));
            // [ed3kidle-617] from here on only pump() moves OpenSSL (SSL_handle_events, twice a pump). By default every
            // SSL_write and SSL_stream_conclude sent at once: an exchange's frame and its end went in two packets, and
            // each exchange written in one pump in a packet of its own. Now what a pump wrote leaves together
            if (!QuicEndpoint::s_autoTickForTests) SSL_set_event_handling_mode(m_ssl, SSL_VALUE_EVENT_HANDLING_MODE_EXPLICIT);
            takePeerKey();
            m_pumping = false;
            if (m_peerId.isEmpty()) {
                close(CloseNoKey);
                return;
            }
            if (!m_expect.isEmpty() && !m_peerId.startsWith(m_expect)) {
                close(CloseWrongPeer);
                return;
            }
            emit ready();
            if (!self || m_closed) return;
            m_pumping = true;
        }
    }
    // not ready: SSL_do_handshake above handled the events last, and saw what they completed (fifth fix round, second pass: a
    // call after it could take in the end of the handshake with no pump to follow)
    bool progress = false;
    if (m_ready) {
        SSL_handle_events(m_ssl);
        while (SSL *s = SSL_accept_stream(m_ssl, SSL_ACCEPT_STREAM_NO_BLOCK)) {
            progress = true;
            auto *q = new QuicStream(this, s, false);
            m_streams << q;
            emit newStream(q);
            if (!self || m_closed) return;
        }
        ERR_clear_error();
        for (int i = 0; i < m_streams.size(); ++i) {
            if (const QPointer<QuicStream> s = m_streams[i]; s && !s->m_dead) progress = s->pump() || progress;
            if (!self || m_closed) return;
        }
        m_streams.removeIf([](const QPointer<QuicStream> &s) { return s.isNull(); });
        if (m_path && !m_path->late.isEmpty()) m_path->inbox += std::exchange(m_path->late, {});   // tests
        SSL_handle_events(m_ssl);                     // what the streams wrote goes out now
    }
    m_pumping = false;
    SSL_CONN_CLOSE_INFO info{};
    if (SSL_get_conn_close_info(m_ssl, &info, sizeof info)) {
        const bool app = !(info.flags & SSL_CONN_CLOSE_FLAG_TRANSPORT);
        done(app ? int(qMin<quint64>(info.error_code, 1000)) : -1, !(info.flags & SSL_CONN_CLOSE_FLAG_LOCAL));
        return;
    }
    // fifth fix round, T: every SSL_handle_events can take in datagrams, the last one of a pump too, after the
    // streams were read and written. What it took in (data, an end, a new stream, room to write) waits for no
    // deadline of OpenSSL's, which may be half the idle timeout away: the next pump comes at once. A pump that found
    // work left and did none three times in a row falls back to a short timer, so nothing spins. Third audit (minor):
    // that timer doubles each further round without progress, 20 ms up to 1 s, so work that is never acted on costs
    // one pump a second, not fifty
    if (workLeft()) {
        m_idleRounds = progress ? 0 : m_idleRounds + 1;
        if (m_idleRounds <= 3) return pumpSoon();
        if (!m_timer.isActive()) m_timer.start(int(qMin<qint64>(1000, qint64(20) << qMin(m_idleRounds - 4, 6))));
        return;
    }
    m_idleRounds = 0;
    if (!m_timer.isActive()) arm();
}

bool QuicConn::workLeft()
{
    if (!m_ready || m_closed) return false;
    if (SSL_get_accept_stream_queue_len(m_ssl) > 0) return true;
    QVarLengthArray<SSL_POLL_ITEM, 16> items;
    for (const auto &s : std::as_const(m_streams)) {
        if (!s || s->m_dead) continue;
        uint64_t ev = 0;
        if (!s->m_end && !s->m_paused && !s->m_leaving && s->m_in.size() < kStreamBuffer) ev |= SSL_POLL_EVENT_R | SSL_POLL_EVENT_ER;
        if (!s->m_finished && (!s->m_out.isEmpty() || s->m_finish)) ev |= SSL_POLL_EVENT_W | SSL_POLL_EVENT_EW;
        if (!ev) continue;
        SSL_POLL_ITEM it{};
        it.desc = SSL_as_poll_descriptor(s->m_ssl);
        it.events = ev;
        items.append(it);
    }
    if (items.isEmpty()) return false;
    timeval zero{};
    size_t n = 0;
    ERR_clear_error();
    const int ok = SSL_poll(items.data(), size_t(items.size()), sizeof(SSL_POLL_ITEM), &zero, SSL_POLL_FLAG_NO_HANDLE_EVENTS, &n);
    ERR_clear_error();
    return ok && n > 0;
}

// ---------------------------------------------------------------- the endpoint
QuicEndpoint::QuicEndpoint(std::shared_ptr<Identity> id, const QString &network, QObject *parent)
    : QObject(parent), m_id(std::move(id)), m_netId(netIdOf(network)), m_obfId(obfIdOf(m_id->nodeId()))
{
    m_clock.start();
    m_clientCtx = makeCtx(false);
    m_serverCtx = makeCtx(true);
    connect(&m_house, &QTimer::timeout, this, &QuicEndpoint::housekeeping);
    m_house.start(5000);
}

QuicEndpoint::~QuicEndpoint()
{
    const auto conns = findChildren<QuicConn *>(Qt::FindDirectChildrenOnly);
    for (QuicConn *c : conns) {
        c->blockSignals(true);
        c->close(CloseNormal);
        delete c;
    }
    for (const Flow &f : std::as_const(m_flows)) {
        SSL_free(f.open);
        SSL_free(f.listener);
    }
    SSL_CTX_free(m_clientCtx);
    SSL_CTX_free(m_serverCtx);
}

SSL_CTX *QuicEndpoint::makeCtx(bool server)
{
    SSL_CTX *c = SSL_CTX_new(server ? OSSL_QUIC_server_method() : OSSL_QUIC_client_method());
    if (!c) return nullptr;
    static const unsigned char rpk[] = {TLSEXT_cert_type_rpk};
    if (!SSL_CTX_set1_server_cert_type(c, rpk, 1) || !SSL_CTX_set1_client_cert_type(c, rpk, 1)
        || SSL_CTX_use_PrivateKey(c, m_id->pkey()) != 1 || !SSL_CTX_set1_sigalgs_list(c, "ed25519")
        // X25519 alone, as version 1 says (4.1): OpenSSL 3.5 would also offer X25519MLKEM768, 1.2 KB more in every
        // ClientHello (two Initial datagrams) and a handshake unlike other clients' (docs/hybrid-key-exchange.md)
        || !SSL_CTX_set1_groups_list(c, "X25519")) {
        SSL_CTX_free(c);
        return nullptr;
    }
    SSL_CTX_set_verify(c, SSL_VERIFY_PEER | (server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0), nullptr);
    SSL_CTX_set_cert_verify_callback(c, checkPeerKey, nullptr);
    SSL_CTX_set_session_cache_mode(c, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_num_tickets(c, 0);                    // no resumption: it would carry no key (4.1)
    if (server) SSL_CTX_set_alpn_select_cb(c, chooseAlpn, nullptr);
    if (s_quicMsgForTests) {                          // [ed3kidle-617] tests
        SSL_CTX_set_msg_callback(c, quicMsg);
        SSL_CTX_set_msg_callback_arg(c, this);
    }
    return c;
}

BIO *QuicEndpoint::makeBio(const std::shared_ptr<QuicPath> &p)
{
    BIO *b = BIO_new(bioMethod());
    BIO_set_data(b, new BioState{p});
    BIO_set_init(b, 1);
    return b;
}

void QuicEndpoint::setSocket(QUdpSocket *s)
{
    m_sock = s;
    s->setParent(this);
    s->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 2 * 1024 * 1024);
    s->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, 1024 * 1024);
    connect(s, &QUdpSocket::readyRead, this, &QuicEndpoint::readSocket);
}

quint16 QuicEndpoint::port() const { return m_sock ? m_sock->localPort() : 0; }

QuicConn *QuicEndpoint::dial(const QByteArray &id, const Endpoint &to, int timeoutMs)
{
    // [ed3kidle-617] r4: our connection IDs are empty (OpenSSL's client), so the datagrams of one address are told
    // apart only by the mask, the node's first 12 bytes (received, 1.): a second connection to the same node took
    // all of them and the first went deaf until its idle timeout. Since 6.02
    // r5: one about to end (within 5 s of its lapse close, or closed by the peer and closed() yet to come) is not
    // handed out: it is closed now and a new one made, still one per address
    const QByteArray obf = obfIdOf(id);
    const auto running = s_newConnEachDialForTests.contains(this) ? QList<QPointer<QuicConn>>() : m_dialled.values(to);
    for (const QPointer<QuicConn> &x : running) {
        if (!x || x->m_closed || !x->m_path || x->m_path->obfId != obf) continue;
        if (!x->ending()) return x;
        x->close(CloseNormal);
    }
    SSL *s = m_clientCtx ? SSL_new(m_clientCtx) : nullptr;
    auto *c = new QuicConn(this, s, true);
    c->m_remote = to;
    c->m_expect = id;
    if (!s || !m_sock || !to.isValid() || id.size() < 12) {
        QTimer::singleShot(0, c, [c] { c->done(-1, false); });
        return c;
    }
    c->m_path = std::make_shared<QuicPath>();
    c->m_path->ep = this;
    c->m_path->remote = to;
    c->m_path->obfId = obfIdOf(id);
    c->m_path->out = ToAcceptor;
    BIO *b = makeBio(c->m_path);
    SSL_set_bio(s, b, b);
    BIO_ADDR *a = toBioAddr(to, BIO_ADDR_new());
    SSL_set1_initial_peer_addr(s, a);
    BIO_ADDR_free(a);
    SSL_set_blocking_mode(s, 0);
    unsigned char alpn[16];
    alpn[0] = uchar(std::strlen(version::alpn));
    std::memcpy(alpn + 1, version::alpn, alpn[0]);
    SSL_set_alpn_protos(s, alpn, alpn[0] + 1u);
    SSL_set_default_stream_mode(s, SSL_DEFAULT_STREAM_MODE_NONE);
    SSL_set_incoming_stream_policy(s, SSL_INCOMING_STREAM_POLICY_ACCEPT, 0);
    SSL_set_feature_request_uint(s, SSL_VALUE_QUIC_IDLE_TIMEOUT, uint64_t(s_idleTimeoutForTests));
    m_dialled.insert(to, c);
    c->m_giveUp.start(timeoutMs);
    c->pumpSoon();
    return c;
}

void QuicEndpoint::sendProbe(const QByteArray &nodeId, const Endpoint &to, quint64 nonce)
{
    QByteArray n(8, 0);
    qToBigEndian(nonce, n.data());
    writeWire(maskDatagram(m_netId, obfIdOf(nodeId), ToAcceptor, DgramKind::Probe, n), to, Traffic::Probe);
}

void QuicEndpoint::blockHost(const Endpoint &e, qint64 ms)
{
    m_blocked.insert(groupKey(e, Group::Host), m_clock.elapsed() + ms);
}

void QuicEndpoint::writeWire(const QByteArray &d, const Endpoint &to, int wire)
{
    if (!m_sock || !to.isValid()) return;
    if (netpolicy::loopbackOnly() && !to.address().isLoopback()) return;   // [ed3k-12] tests: nothing leaves this computer
    const qint64 n = m_sock->writeDatagram(d, to.address(), to.port);
    if (n > 0) {                                               // [ed3kcount-617] as `traffic` counts it
        m_count->wire[1][wire] += n;
        ++m_count->datagrams[1][wire];
    }
    if (n > 0 && traffic) traffic(0, n);
    if (n > 0 && s_sentForTests) s_sentForTests(this, to, n);
}

void QuicEndpoint::send(QuicPath *p, QByteArrayView q)
{
    if (q.isEmpty()) return;
    QList<QByteArray> wire;
    int kind = Traffic::Data;
    if (!(quint8(q[0]) & 0x80)) {
        wire << maskDatagram(m_netId, p->obfId, p->out, DgramKind::Data, q);
    } else {
        const int type = quint8(q[0]) >> 4 & 3;
        const bool split = p->longSent[type]++ < 2;   // an unanswered handshake goes unsplit from the third on
        const int id = split ? m_msgIds.pick(p->remote.wire(), m_clock.elapsed()) : -1;
        wire = maskHandshake(m_netId, p->obfId, p->out, q, id >= 0, id);
        kind = Traffic::Handshake;
        QByteArrayView scid;
        if (type == 3) {                              // [ed3kidle-617] a Retry
            ++p->retries;
            ++m_retries;
        } else if (p->out == ToAcceptor && p->odcid.isEmpty() && type == 0) {
            QByteArrayView dcid;                      // [ed3kidle-617] r3: a dialled connection's first Initial
            if (quicLongHeaderIds(q, &dcid, nullptr)) p->odcid = dcid.toByteArray();
        } else if (p->amplificationLimit && p->ids.size() < 4 && quicLongHeaderIds(q, nullptr, &scid)
                   && !std::any_of(p->ids.cbegin(), p->ids.cend(), [&](const QByteArray &x) { return x == scid; })) {
            p->ids << scid.toByteArray();             // the ID the client sends to once it has our Initial
        }
    }
    if (p->amplificationLimit) {                      // [ed3kidle-617] 4.4: the whole QUIC datagram or nothing
        qint64 n = 0;
        for (const QByteArray &d : std::as_const(wire)) n += d.size();
        if (p->wireOut + n > s_amplificationFactor * p->wireIn) {
            ++p->heldBack;
            return;
        }
        p->wireOut += n;
    }
    for (const QByteArray &d : std::as_const(wire)) writeWire(d, p->remote, kind);
}

int QuicEndpoint::pendingHandshakes() const
{
    int n = 0;
    for (const Flow &f : m_flows)
        for (const auto &c : f.conns) n += c && !c->m_closed && !c->m_ready;
    return n;
}

int QuicEndpoint::heldBackForTests() const
{
    int n = 0;
    for (const Flow &f : m_flows) n += (f.path ? f.path->heldBack : 0) + (f.openPath ? f.openPath->heldBack : 0);
    return n;
}

bool QuicEndpoint::guardedForTests() const
{
    return m_clock.elapsed() < m_guardUntil || pendingHandshakes() >= s_guardFrom;
}

int QuicEndpoint::retriesSentTo(const Endpoint &e) const
{
    const auto f = m_flows.constFind(e);
    return f == m_flows.cend() || !f->path ? 0 : f->path->retries;
}

bool QuicEndpoint::overStartBudget(const Endpoint &from) const
{
    if (privateExempt && namedNetwork() && isPrivate(from)) return false;
    const qint64 t = m_clock.elapsed();
    return m_starts.count('h' + groupKey(from, Group::Host), t) >= 4 || m_starts.count('s' + groupKey(from, Group::Site), t) >= 16
           || m_starts.count('b' + groupKey(from, Group::Block), t) >= 64;
}

bool quicLongHeaderIds(QByteArrayView p, QByteArrayView *dcid, QByteArrayView *scid)
{
    // first byte, version (4), DCID length, DCID, SCID length, SCID
    if (p.size() < 7 || !(quint8(p[0]) & 0x80)) return false;
    const qsizetype dl = quint8(p[5]);
    if (dl > 20 || p.size() < 7 + dl) return false;
    const qsizetype sl = quint8(p[6 + dl]);
    if (sl > 20 || p.size() < 7 + dl + sl) return false;
    if (dcid) *dcid = p.sliced(6, dl);
    if (scid) *scid = p.sliced(7 + dl, sl);
    return true;
}

namespace {
// a variable-length integer (RFC 9000 16) at `at`, which it moves past; false when cut short
bool varint(QByteArrayView p, qsizetype *at, quint64 *v)
{
    if (*at >= p.size()) return false;
    const int n = 1 << (quint8(p[*at]) >> 6);
    if (p.size() - *at < n) return false;
    *v = quint8(p[*at]) & 0x3f;
    for (int i = 1; i < n; ++i) *v = *v << 8 | quint8(p[*at + i]);
    *at += n;
    return true;
}

bool retryTagValid(QByteArrayView retry, const QByteArray &odcid)
{
    static const unsigned char key[16] = {0xbe, 0x0c, 0x69, 0x0b, 0x9f, 0x66, 0x57, 0x5a, 0x1d, 0x76, 0x6b, 0x54, 0xe3, 0x68, 0xc8, 0x4e};
    static const unsigned char nonce[12] = {0x46, 0x15, 0x99, 0xd3, 0x5d, 0x63, 0x2b, 0xf2, 0x23, 0x98, 0x25, 0xbb};
    if (retry.size() < 7 + 16 || odcid.isEmpty() || odcid.size() > 20) return false;
    QByteArray aad;                                  // the Retry pseudo-packet
    aad.append(char(odcid.size())).append(odcid).append(retry.first(retry.size() - 16));
    unsigned char tag[16];
    int n = 0;
    EVP_CIPHER_CTX *x = EVP_CIPHER_CTX_new();
    const bool ok = x && EVP_EncryptInit_ex(x, EVP_aes_128_gcm(), nullptr, key, nonce) == 1
                    && EVP_EncryptUpdate(x, nullptr, &n, reinterpret_cast<const unsigned char *>(aad.constData()), int(aad.size())) == 1
                    && EVP_EncryptFinal_ex(x, tag, &n) == 1 && EVP_CIPHER_CTX_ctrl(x, EVP_CTRL_GCM_GET_TAG, 16, tag) == 1
                    && CRYPTO_memcmp(tag, retry.last(16).data(), 16) == 0;
    EVP_CIPHER_CTX_free(x);
    return ok;
}
} // namespace

// OpenSSL's client counts a Retry or a version negotiation it throws away as a packet it processed, and then fails on
// the server's own Retry ("handling retry packet"): a spoofer that sends Initials from a node's address and port
// to a server that answers with Retry (every server under load; 6.16 always) ended the node's handshakes with that
// server. Every packet of the datagram is looked at, as OpenSSL takes coalesced ones
bool quicForeignControl(QByteArrayView p, const QByteArray &odcid)
{
    qsizetype at = 0;
    while (at < p.size() && (quint8(p[at]) & 0x80)) {
        const QByteArrayView q = p.sliced(at);
        if (q.size() < 7) return false;               // OpenSSL takes nothing of it either
        if (q.sliced(1, 4) == QByteArrayView("\0\0\0\0", 4)) return true;   // never ours: we speak version 1 only
        const int type = quint8(q[0]) >> 4 & 3;
        if (type == 3) return !retryTagValid(q, odcid); // a Retry runs to the end of the datagram
        QByteArrayView dcid, scid;
        if (!quicLongHeaderIds(q, &dcid, &scid)) return false;
        qsizetype i = 7 + dcid.size() + scid.size();
        quint64 n = 0;
        if (type == 0 && (!varint(q, &i, &n) || n > quint64(q.size()))) return false;   // an Initial's token
        i += qsizetype(n);
        if (!varint(q, &i, &n) || n > quint64(q.size())) return false;
        at += i + qsizetype(n);
    }
    return false;
}

void QuicEndpoint::readSocket()
{
    const QPointer<QuicEndpoint> self(this);
    for (int i = 0; m_sock->hasPendingDatagrams(); ++i) {
        QByteArray d(65536, Qt::Uninitialized);
        QHostAddress from;
        quint16 port = 0;
        if (i >= 64) {                                // let the rest of the program run in between
            QTimer::singleShot(0, this, &QuicEndpoint::readSocket);
            return;
        }
        const qint64 n = m_sock->readDatagram(d.data(), d.size(), &from, &port);
        if (n < 0) continue;                          // an ICMP error of an earlier datagram
        d.resize(n);
        if (traffic) traffic(n, 0);
        received(Endpoint::from(from, port), d);
        if (!self) return;
    }
}

void QuicEndpoint::deliver(QuicPath *p, const QByteArray &quic)
{
    p->lastIn = m_clock.elapsed();
    if (p->inboxBytes + quic.size() > kMaxInbox) return;       // QUIC resends what is dropped here
    (m_lateForTests ? p->late : p->inbox) << quic;
    p->inboxBytes += quic.size();
}

void QuicEndpoint::received(const Endpoint &from, const QByteArray &datagram)
{
    // [ed3kcount-617] each datagram once, by the kind its mask says; one that unmasks for nobody is stray
    bool counted = false;
    const auto count = [&](int wire) {
        if (counted) return;
        counted = true;
        m_count->wire[0][wire] += datagram.size();
        ++m_count->datagrams[0][wire];
    };
    const auto kindOf = [](const Dgram &x) {
        return x.kind == DgramKind::Probe ? Traffic::Probe : x.kind == DgramKind::Data ? Traffic::Data : Traffic::Handshake;
    };
    if (!from.isValid() || !from.v4()) return count(Traffic::Stray);   // IPv4 only until IPv6 is done as 8 and 9 say
    Dgram d;
    // 1. a connection we dialled
    const auto conns = m_dialled.values(from);
    for (const QPointer<QuicConn> &c : conns) {
        if (!c || c->m_closed || !unmaskDatagram(m_netId, c->m_path->obfId, FromAcceptor, datagram, &d)) continue;
        count(kindOf(d));
        if (unmasked) unmasked(from);
        if (d.kind == DgramKind::Probe) break;
        QByteArray quic = d.body;
        if (d.kind == DgramKind::Fragment) quic = m_fragments.add(from, c->m_path->obfId + char(FromAcceptor), d.body, m_clock.elapsed());
        const bool longHeader = !quic.isEmpty() && (quint8(quic[0]) & 0x80);
        if (quic.isEmpty() || longHeader != (d.kind != DgramKind::Data)) return;
        if (longHeader && quicForeignControl(quic, c->m_path->odcid)) {   // [ed3kidle-617] r3
            ++m_refused;
            return;
        }
        c->m_bytesIn += quic.size();
        deliver(c->m_path.get(), quic);
        c->pumpSoon();
        return;
    }
    // 2. something for our own node ID
    if (!unmaskDatagram(m_netId, m_obfId, ToAcceptor, datagram, &d)) {
        count(Traffic::Stray);
        if (stray) stray(datagram);
        return;
    }
    count(kindOf(d));
    if (unmasked) unmasked(from);
    if (d.kind == DgramKind::Probe) {
        if (d.body.size() == 8) emit probe(qFromBigEndian<quint64>(d.body.constData()), from);
        return;
    }
    QByteArray quic = d.body;
    if (d.kind == DgramKind::Fragment) quic = m_fragments.add(from, m_obfId + char(ToAcceptor), d.body, m_clock.elapsed());
    if (quic.isEmpty()) return;
    const bool longHeader = quint8(quic[0]) & 0x80;
    if (longHeader != (d.kind != DgramKind::Data)) return;
    // [ed3kidle-617] r3: a long header of QUIC version 1 only (4.1): no version negotiation, which a forged source
    // would aim at another host, and both connection IDs within their bounds
    QByteArrayView dcid;
    if (longHeader && (QByteArrayView(quic).mid(1, 4) != QByteArrayView("\0\0\0\1", 4) || !quicLongHeaderIds(quic, &dcid, nullptr))) {
        ++m_refused;
        return;
    }
    // a new flow starts with an Initial, padded to 1,200 bytes
    const bool initial = longHeader && quic.size() >= 1200 && (quint8(quic[0]) & 0x30) == 0;
    auto f = m_flows.find(from);
    bool fresh = false;
    if (f == m_flows.end()) {
        if (!initial || !m_serverCtx) return;
        if (m_blocked.value(groupKey(from, Group::Host), 0) > m_clock.elapsed()) return;
        if (m_flows.size() >= kMaxFlows && !dropIdlestFlow()) return;
        // [ed3kidle-617] a Retry only under load (flood-protection.md 2 "guarded"; Protocol.md 4.1: a node MAY answer
        // an Initial with Retry). Always, as before, it cost every connection from outside one more round trip and a
        // second padded Initial, about 1.3 KB on the wire: a third of what an incoming handshake brought in. Without
        // it 4.4's limit on what goes out holds until the handshake completed. The load: s_guardFrom handshakes
        // running, or more than s_newFlowsPerSecond new flows in a second, guarded ones too (a forged source can end
        // its own handshake at once with a CLOSE in an Initial, so the running ones alone bound nothing); then Retry
        // for all until 10 s passed without such load, so a flood above it meets exactly the behaviour before the
        // change, and one below it costs at most s_newFlowsPerSecond handshakes a second. r3: decided here only, for
        // the flow's first connection; every later one of the flow gets a Retry (openTakes)
        const qint64 t = m_clock.elapsed();
        if (m_starts.add(QByteArrayLiteral("new"), t) > s_newFlowsPerSecond || pendingHandshakes() >= s_guardFrom)
            m_guardUntil = t + kGuardHold;
        const bool guarded = t < m_guardUntil || overStartBudget(from);
        Flow n;
        n.born = t;
        if (guarded) {
            n.path = newPath(from);
            n.listener = newListener(n.path, true);
            if (!n.listener) return;
        } else {
            n.openPath = newPath(from);
            n.openPath->amplificationLimit = true;
            n.openPath->ids << dcid.toByteArray();
            n.open = newListener(n.openPath, false);
            if (!n.open) return;
        }
        f = m_flows.insert(from, n);
        fresh = true;
    }
    QuicPath *to = nullptr;
    if (openTakes(*f, quic)) {
        to = f->openPath.get();
    } else {
        // [ed3kidle-617] r3: every other connection of the flow proves its address with a Retry first, as before: a
        // forged Initial of a new connection gets a Retry (it cannot answer it), and the flow's connection without
        // one, pending or proven, goes on as it was
        if (!f->listener) {
            if (!initial) {                           // nothing a listener of its own could take
                ++m_refused;
                return;
            }
            f->path = newPath(from);
            f->listener = newListener(f->path, true);
            if (!f->listener) return;
        }
        to = f->path.get();
    }
    // [ed3kidle-617] 4.4: what came on the wire; of a message in pieces the QUIC datagram they made, less than its pieces
    // brought (those before the last were counted for no flow yet), so the limit errs on the safe side
    to->wireIn += d.kind == DgramKind::Fragment ? quic.size() : datagram.size();
    deliver(to, quic);
    for (const auto &c : std::as_const(f->conns))
        if (c && c->m_path.get() == to) c->m_bytesIn += quic.size();
    pumpFlow(from);
    // [ed3kidle-617] r3: a first Initial that neither started a handshake nor got a Retry (it did not decrypt) keeps
    // no flow and no listener
    if (fresh && (f = m_flows.find(from)) != m_flows.end() && f->conns.isEmpty() && !f->openTaken && (!f->path || !f->path->retries)) {
        SSL_free(f->open);
        SSL_free(f->listener);
        m_flows.erase(f);
    }
}

qint64 QuicEndpoint::lastHeard(const Flow &f)
{
    return qMax(f.born, qMax(f.path ? f.path->lastIn : 0, f.openPath ? f.openPath->lastIn : 0));
}

// [ed3kidle-617] r4: the table is full (forged sources at more than 51 new addresses a second fill it, each kept
// 10 s): the flow quiet longest that never got a handshake (only its first Initial, or a Retry for it) makes room, so
// a new node is not dropped unanswered as 6.16 dropped every new address from about 51 new ones a second. One with a
// connection, running or done, is never taken. r5, measured by the review (revR4EvictionFlood): at about 512 forged
// addresses per round trip or more (5,000 a second at a 100 ms round trip) an honest flow between our Retry and its
// second Initial is taken too; that Initial meets a new listener with a new token key, and the dial fails at its own
// 10 s give-up even when the flood stopped meanwhile. Below that (2,000 a second) it connects, in 222 to 225 ms
// against 112 to 121 without a flood. Not mended here: OpenSSL keeps the token key per listener, so a flow made again
// cannot take the old token. Each forged Initial at a full table costs about 0.09 ms of CPU (a listener and a Retry),
// what every one below 512 flows cost already
bool QuicEndpoint::dropIdlestFlow()
{
    auto idlest = m_flows.end();
    qint64 oldest = 0;
    for (auto it = m_flows.begin(); it != m_flows.end(); ++it) {
        if (!it->conns.isEmpty() || it->openTaken) continue;
        const qint64 last = lastHeard(*it);
        if (idlest == m_flows.end() || last < oldest) {
            idlest = it;
            oldest = last;
        }
    }
    if (idlest == m_flows.end()) return false;
    SSL_free(idlest->open);
    SSL_free(idlest->listener);
    m_flows.erase(idlest);
    return true;
}

// [ed3kidle-617] r3: the flow's listener without address validation takes only what belongs to its one connection,
// and only while that lives: packets to the first Initial's destination ID or to the ID we chose (a short header
// carries ours at its start), no Initial once the handshake completed (the client sends none then; another one would
// be a new connection to OpenSSL)
bool QuicEndpoint::openTakes(const Flow &f, QByteArrayView quic) const
{
    if (!f.open || (f.openTaken && (!f.openConn || f.openConn->m_closed))) return false;
    if (quint8(quic[0]) & 0x80) {
        QByteArrayView dcid;
        if (!quicLongHeaderIds(quic, &dcid, nullptr)) return false;
        if ((quint8(quic[0]) & 0x30) == 0 && f.openConn && f.openConn->m_ready) return false;
        return std::any_of(f.openPath->ids.cbegin(), f.openPath->ids.cend(), [&](const QByteArray &x) { return x == dcid; });
    }
    for (qsizetype i = 1; i < f.openPath->ids.size(); ++i) {
        const QByteArray &id = f.openPath->ids.at(i);
        if (quic.size() > id.size() && quic.sliced(1, id.size()) == id) return true;
    }
    return false;
}

std::shared_ptr<QuicPath> QuicEndpoint::newPath(const Endpoint &from)
{
    auto p = std::make_shared<QuicPath>();
    p->ep = this;
    p->remote = from;
    p->obfId = m_obfId;
    p->out = FromAcceptor;
    return p;
}

SSL *QuicEndpoint::newListener(const std::shared_ptr<QuicPath> &p, bool validate)
{
    SSL *l = SSL_new_listener(m_serverCtx, validate ? 0 : SSL_LISTENER_FLAG_NO_VALIDATE);
    if (!l) return nullptr;
    BIO *b = makeBio(p);
    SSL_set_bio(l, b, b);
    SSL_set_blocking_mode(l, 0);
    if (SSL_listen(l) != 1) {
        SSL_free(l);
        return nullptr;
    }
    return l;
}

// [ed3kidle-617] r3: once the one connection of `open` ended, the listener goes (the connection holds a reference of
// its own) and whatever comes for that connection later is handed to no listener without validation
void QuicEndpoint::endOpen(Flow &f)
{
    if (!f.open || !f.openTaken || (f.openConn && !f.openConn->m_closed)) return;
    SSL_free(f.open);
    f.open = nullptr;
    f.openPath.reset();
}

void QuicEndpoint::pumpFlow(const Endpoint &from)
{
    auto f = m_flows.find(from);
    if (f == m_flows.end()) return;
    ERR_clear_error();
    for (SSL *l : {f->open, f->listener}) {
        if (!l) continue;
        const bool open = l == f->open;
        SSL_handle_events(l);
        while (SSL *s = SSL_accept_connection(l, SSL_ACCEPT_CONNECTION_NO_BLOCK)) {
            if (open && f->openTaken) {               // [ed3kidle-617] r3: never (openTakes); one connection at most
                SSL_free(s);
                ++m_refused;
                continue;
            }
            auto *c = new QuicConn(this, s, false);
            c->m_remote = from;
            c->m_path = open ? f->openPath : f->path;
            SSL_set_blocking_mode(s, 0);
            SSL_set_default_stream_mode(s, SSL_DEFAULT_STREAM_MODE_NONE);
            SSL_set_incoming_stream_policy(s, SSL_INCOMING_STREAM_POLICY_ACCEPT, 0);
            if (s_quicMsgForTests) {                  // [ed3kidle-617] tests: an accepted one does not take the context's
                SSL_set_msg_callback(s, quicMsg);
                SSL_set_msg_callback_arg(s, this);
            }
            c->m_giveUp.start(10000);
            connect(c, &QuicConn::ready, this, [this, c] { emit incoming(c); });
            f->conns << c;
            ++m_started;
            if (open) {                               // [ed3kidle-617] started without a token (flood-protection.md 3)
                f->openTaken = true;
                f->openConn = c;
                const qint64 t = m_clock.elapsed();
                m_starts.add('h' + groupKey(from, Group::Host), t);
                m_starts.add('s' + groupKey(from, Group::Site), t);
                m_starts.add('b' + groupKey(from, Group::Block), t);
            }
            m_pendingMost = qMax(m_pendingMost, pendingHandshakes());
        }
    }
    ERR_clear_error();
    f->conns.removeIf([](const QPointer<QuicConn> &c) { return c.isNull() || c->m_closed; });
    endOpen(*f);
    for (const auto &c : std::as_const(f->conns)) c->pumpSoon();
}

void QuicEndpoint::housekeeping()
{
    const qint64 now = m_clock.elapsed();
    for (auto it = m_dialled.begin(); it != m_dialled.end();)
        it = it.value().isNull() || it.value()->m_closed ? m_dialled.erase(it) : std::next(it);
    for (auto it = m_flows.begin(); it != m_flows.end();) {
        it->conns.removeIf([](const QPointer<QuicConn> &c) { return c.isNull(); });
        endOpen(*it);
        if (it->conns.isEmpty() && now - lastHeard(*it) > 10000) {
            SSL_free(it->open);
            SSL_free(it->listener);
            it = m_flows.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_blocked.begin(); it != m_blocked.end();) it = it.value() <= now ? m_blocked.erase(it) : std::next(it);
}

} // namespace mx::ed3k
