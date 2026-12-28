// SPDX-License-Identifier: GPL-3.0-or-later
// [wt-617] issue #72: WebTorrent (WebRTC peers found through ws:// trackers), with real libtorrent sessions on the
// loopback and the small WebSocket tracker of ws_tracker.h. Off by default: the tracker gets no connection and no
// WebRTC socket is opened. On: two OctoMX sessions exchange a file over WebRTC only (they know of each other only
// through the WebSocket tracker); the SDP they send names the address of the chosen adapter and no other; a proxy, a
// missing adapter and the session of the torrents only over I2P keep it off; no STUN server is asked unless one is set.
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QMutex>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QNetworkInterface>
#include <QtNetwork/QUdpSocket>
#include <QtTest/QSignalSpy>

#include <libtorrent/settings_pack.hpp>
#include <libtorrent/aux_/rtc_signaling.hpp>   // [rev2-wt-617] filter_remote_sdp
#include <libtorrent/add_torrent_params.hpp>     // [wt-617 r3b] the plain libtorrent peers
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/torrent_status.hpp>
#include <libtorrent/extensions.hpp>         // [wt-617 r5] code run on the network thread

#include <atomic>
#include <chrono>
#include <cstring>
#include <sstream>
#include <thread>

#include "bt_common.h"
#include "bt_plugin_impl.h"
#include "bt_test_util.h"
#include "fake_sam.h"
#include "mx/i2p.h"
#include "mx/net_policy.h"
#include "ws_tracker.h"

#if defined(Q_OS_LINUX)
#include <dlfcn.h>
#include <netdb.h>

// Every name this process looks up (libjuice, linked into this program, resolves the STUN server with getaddrinfo):
// noted here, then passed on. A name under .invalid is never passed on (nothing leaves to look it up).
namespace {
QMutex g_namesMutex;
QStringList g_names;
QStringList g_numericNames;   // [rev3-wt-617] nodes that are no address, passed with AI_NUMERICHOST (not looked up)
}
extern "C" int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res)
{
    using Real = int (*)(const char *, const char *, const struct addrinfo *, struct addrinfo **);
    static const Real real = reinterpret_cast<Real>(dlsym(RTLD_NEXT, "getaddrinfo"));
    // [wt-617 r3] a call that takes addresses only (AI_NUMERICHOST) asks nobody and is not noted: libdatachannel tries
    // every remote candidate that way, and (patch -webrtc-no-lookup) drops the ones that are no address
    // [rev3-wt-617] still noted apart: such a node got past filter_remote_sdp (the first line) to libdatachannel
    // (a scope id counts as a name: QHostAddress takes "1::1%anything", getaddrinfo does not)
    if (node && hints && (hints->ai_flags & AI_NUMERICHOST)
        && (QHostAddress(QString::fromLatin1(node)).isNull() || QByteArray(node).contains('%'))
        && QByteArray(node) != "localhost") {
        QMutexLocker l(&g_namesMutex);
        g_numericNames << QString::fromLatin1(node);
    }
    // [rev3-wt-617] a name under .slow-lo.invalid takes 2 s and then is 127.0.0.1 (a tracker name being looked up)
    if (node && QByteArray(node).endsWith(".slow-lo.invalid") && !(hints && (hints->ai_flags & AI_NUMERICHOST))) {
        {
            QMutexLocker l(&g_namesMutex);
            g_names << QString::fromLatin1(node);
        }
        QThread::msleep(2000);
        return real("127.0.0.1", service, hints, res);
    }
    if (node && !(hints && (hints->ai_flags & AI_NUMERICHOST))) {
        {
            QMutexLocker l(&g_namesMutex);
            g_names << QString::fromLatin1(node);
        }
        // [rev-wt-617] a name under .local is never passed on either (nss-mdns would ask the host's avahi over D-Bus,
        // outside this network namespace); a name under .slow.invalid takes 3 s, as a lookup that waits for an answer
        if (QByteArray(node).endsWith(".slow.invalid") && !(hints && (hints->ai_flags & AI_NUMERICHOST))) QThread::msleep(3000);
        if (QByteArray(node).endsWith(".invalid") || QByteArray(node).endsWith(".local")) return EAI_NONAME;
        // [rev-wt-617] and no other name either (a mutant with libtorrent's default STUN server would ask the system's
        // resolver for a real name): only addresses and "localhost" are passed on
        if (QHostAddress(QString::fromLatin1(node)).isNull() && QByteArray(node) != "localhost") return EAI_NONAME;
    }
    return real(node, service, hints, res);
}
#define MX_NAMES_SEEN 1
#endif

using namespace bttest;
using namespace mx;

namespace {

// the names looked up since `from` that are no address and not "localhost"
QStringList namesLookedUp(int from)
{
#ifdef MX_NAMES_SEEN
    QMutexLocker l(&g_namesMutex);
    QStringList out;
    for (const QString &n : g_names.mid(from))
        if ((QHostAddress(n).isNull() || n.contains(QLatin1Char('%'))) && n != QLatin1String("localhost") && !out.contains(n)) out << n;   // [rev3-wt-617] a scope id is a name
    return out;
#else
    Q_UNUSED(from)
    return {};
#endif
}
// [rev3-wt-617] the nodes that are no address passed to getaddrinfo with AI_NUMERICHOST since `from` (libdatachannel
// tries a remote candidate so: such a node got past filter_remote_sdp)
QStringList numericNamesSince(int from)
{
#ifdef MX_NAMES_SEEN
    QMutexLocker l(&g_namesMutex);
    QStringList out;
    for (const QString &n : g_numericNames.mid(from))
        if (!out.contains(n)) out << n;
    return out;
#else
    Q_UNUSED(from)
    return {};
#endif
}
int numericNamesNow()
{
#ifdef MX_NAMES_SEEN
    QMutexLocker l(&g_namesMutex);
    return int(g_numericNames.size());
#else
    return 0;
#endif
}

int namesNow()
{
#ifdef MX_NAMES_SEEN
    QMutexLocker l(&g_namesMutex);
    return int(g_names.size());
#else
    return 0;
#endif
}

// [wt-617 r2] the inodes of this process's sockets (Linux: /proc/self/fd): other tests may run beside it in the same
// network namespace, whose sockets /proc/net lists too
QSet<QByteArray> ownSockets()
{
    QSet<QByteArray> own;
#if defined(Q_OS_LINUX)
    for (const QString &fd : QDir(QStringLiteral("/proc/self/fd")).entryList(QDir::System | QDir::NoDotAndDotDot)) {
        const QByteArray name = QFile::symLinkTarget(QStringLiteral("/proc/self/fd/") + fd).toLatin1();
        const int at = int(name.indexOf("socket:["));   // ".../socket:[12345]"
        if (at >= 0) own.insert(name.mid(at + 8, name.size() - at - 9));
    }
#endif
    return own;
}

// the local UDP ports of this process (Linux: /proc/net/udp); empty elsewhere
QSet<int> udpPorts()
{
    QSet<int> out;
#if defined(Q_OS_LINUX)
    const QSet<QByteArray> own = ownSockets();
    for (const char *f : {"/proc/net/udp", "/proc/net/udp6"}) {
        QFile file(QString::fromLatin1(f));
        if (!file.open(QIODevice::ReadOnly)) continue;
        const QList<QByteArray> lines = file.readAll().split('\n');
        for (int i = 1; i < lines.size(); ++i) {
            const QList<QByteArray> cols = lines.at(i).simplified().split(' ');
            if (cols.size() > 9 && own.contains(cols.at(9)))
                out.insert(cols.at(1).mid(cols.at(1).lastIndexOf(':') + 1).toInt(nullptr, 16));
        }
    }
#endif
    return out;
}

// a v1 .torrent of `file` that names `trackers`
QByteArray torrentWith(const QString &file, const QStringList &trackers)
{
    lt::create_torrent ct(lt::list_files(QDir::toNativeSeparators(file).toStdString()), 32768, lt::create_torrent::v1_only);
    lt::set_piece_hashes(ct, QDir::toNativeSeparators(QFileInfo(file).absolutePath()).toStdString());
    int tier = 0;
    for (const QString &t : trackers) ct.add_tracker(t.toStdString(), tier++);
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), ct.generate());
    return QByteArray(out.data(), int(out.size()));
}

TorrentTrackers ask(Node &n, const QString &id)
{
    QSignalSpy spy(n.ev, &TorrentEvents::torrentTrackers);
    if (!n.be->requestTrackers(id)) return {};
    if (!QTest::qWaitFor([&] {
            for (const auto &a : spy) if (a.at(0).toString() == id) return true;
            return false;
        }, 60000))
        return {};
    for (const auto &a : spy)
        if (a.at(0).toString() == id) return a.at(1).value<TorrentTrackers>();
    return {};
}

const Tracker *wsRow(const TorrentTrackers &t)
{
    for (const Tracker &x : t.list)
        if (isWebTorrentTracker(x.url)) return &x;
    return nullptr;
}
const Tracker *wsRow(const TorrentTrackers &&) = delete;   // [mac-617] a pointer into a temporary list would dangle

QStringList connectionsOf(const TorrentSnapshot &s)
{
    QStringList out;
    for (const TransferSource &src : s.sources) out << src.connection;
    return out;
}

// a UDP socket on the loopback that counts what comes to it (a STUN server that answers nothing)
struct Canary {
    QUdpSocket sock;
    QList<QByteArray> got;
    Canary()
    {
        sock.bind(QHostAddress::LocalHost, 0);
        QObject::connect(&sock, &QUdpSocket::readyRead, &sock, [this] {
            while (sock.hasPendingDatagrams()) {
                QByteArray d(int(sock.pendingDatagramSize()), Qt::Uninitialized);
                sock.readDatagram(d.data(), d.size());
                got << d;
            }
        });
    }
    QString address() const { return QStringLiteral("127.0.0.1:%1").arg(sock.localPort()); }
    // a STUN Binding Request (RFC 5389: type 0x0001, magic cookie 0x2112A442)
    bool stunRequest() const
    {
        for (const QByteArray &d : got)
            if (d.size() >= 20 && d.at(0) == 0 && d.at(1) == 1 && d.mid(4, 4) == QByteArray::fromHex("2112a442")) return true;
        return false;
    }
};

// [rev-wt-617] a WebTorrent peer of its own making (a browser, or anybody who speaks the tracker's protocol): a plain
// WebSocket client to the test tracker that announces with offers it writes itself
struct WsClient {
    QTcpSocket s;
    QByteArray buf;
    bool open(quint16 port)
    {
        s.connectToHost(QHostAddress::LocalHost, port);
        if (!s.waitForConnected(5000)) return false;
        s.write("GET /announce HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n");
        return QTest::qWaitFor([this] { buf += s.readAll(); return buf.contains("\r\n\r\n"); }, 5000);
    }
    void sendText(const QByteArray &payload)
    {
        QByteArray f;
        f.append(char(0x81));
        if (payload.size() < 126) {
            f.append(char(0x80 | payload.size()));
        } else if (payload.size() < 65536) {
            f.append(char(0x80 | 126));
            f.append(char(payload.size() >> 8));
            f.append(char(payload.size() & 0xff));
        } else {
            f.append(char(0x80 | 127));
            for (int i = 7; i >= 0; --i) f.append(char((quint64(payload.size()) >> (8 * i)) & 0xff));
        }
        const QByteArray mask("\x11\x22\x33\x44", 4);
        f.append(mask);
        for (int i = 0; i < payload.size(); ++i) f.append(char(payload.at(i) ^ mask.at(i % 4)));
        s.write(f);
        s.flush();
    }
    // an announce with one offer whose SDP is `sdp`, for the swarm `infoHash` (as the tracker has it)
    void offer(const QString &infoHash, const QString &sdp, const QString &offerId = QStringLiteral("hostile-offer-000001"))
    {
        QJsonObject of;
        of.insert(QStringLiteral("offer_id"), offerId);
        QJsonObject o;
        o.insert(QStringLiteral("type"), QStringLiteral("offer"));
        o.insert(QStringLiteral("sdp"), sdp);
        of.insert(QStringLiteral("offer"), o);
        QJsonObject m;
        m.insert(QStringLiteral("action"), QStringLiteral("announce"));
        m.insert(QStringLiteral("info_hash"), infoHash);
        m.insert(QStringLiteral("peer_id"), QStringLiteral("-XX0001-hostilepeer1"));
        m.insert(QStringLiteral("numwant"), 1);
        m.insert(QStringLiteral("offers"), QJsonArray{of});
        sendText(QJsonDocument(m).toJson(QJsonDocument::Compact));
    }
};

// [wt-617 r3b] a plain libtorrent session with WebTorrent on, bound to `addr` (an address of the loopback), as OctoMX
// sets one up, but with no DHT, LSD, UPnP or NAT-PMP and no STUN server. Its BitTorrent peer id can be chosen whole
struct PlainPeer {
    std::unique_ptr<lt::session> ses;
    lt::torrent_handle h;
    explicit PlainPeer(const QString &addr)
    {
        bt::Config c;
        c.webtorrent = true;
        lt::settings_pack p = bt::makeSettingsPack(c, true, 0, {}, 0, 0);
        p.set_str(lt::settings_pack::listen_interfaces, (addr + QStringLiteral(":0")).toStdString());
        p.set_str(lt::settings_pack::outgoing_interfaces, addr.toStdString());
        p.set_bool(lt::settings_pack::enable_dht, false);
        p.set_bool(lt::settings_pack::enable_lsd, false);
        p.set_bool(lt::settings_pack::enable_upnp, false);
        p.set_bool(lt::settings_pack::enable_natpmp, false);
        p.set_str(lt::settings_pack::webtorrent_stun_server, std::string());
        ses = std::make_unique<lt::session>(lt::session_params(p));
    }
    bool add(const QByteArray &torrent, const QString &savePath)
    {
        lt::error_code ec;
        lt::add_torrent_params atp;
        atp.ti = std::make_shared<lt::torrent_info>(lt::span<char const>(torrent.constData(), torrent.size()), ec, lt::from_span);
        if (ec) return false;
        atp.save_path = QDir::toNativeSeparators(savePath).toStdString();
        h = ses->add_torrent(atp, ec);
        return !ec;
    }
    // every connection made from now on names this BitTorrent peer id (the tracker peer id of a torrent stays the
    // one it was given when added)
    void usePeerId(const std::string &pid)
    {
        lt::settings_pack p;
        p.set_str(lt::settings_pack::peer_fingerprint, pid);
        ses->apply_settings(p);
    }
    std::int64_t got() const { return h.status().total_payload_download; }
    int peers() const { return h.status().num_peers; }
};

// [wt-617 r5] runs `f` on the network thread of the session of `h` (a torrent extension is made there; `f` makes
// none) and waits until it has run
bool onNetworkThread(lt::torrent_handle h, const std::function<void(const lt::torrent_handle &)> &f)
{
    auto done = std::make_shared<std::atomic<bool>>(false);
    h.add_extension([f, done](const lt::torrent_handle &th, lt::client_data_t) -> std::shared_ptr<lt::torrent_plugin> {
        f(th);
        *done = true;
        return {};
    });
    return QTest::qWaitFor([&] { return done->load(); }, 120000);
}

// [wt-617 r5] the announces (not "stopped", no answer) from message `from` on, with their number of offers
QList<int> offerCounts(const WsTracker &tracker, int from = 0)
{
    QList<int> out;
    for (int i = from; i < tracker.messages.size(); ++i) {
        const QJsonObject &m = tracker.messages.at(i);
        if (m.value(QStringLiteral("action")).toString() != QLatin1String("announce") || m.contains(QStringLiteral("answer"))
            || m.value(QStringLiteral("event")).toString() == QLatin1String("stopped"))
            continue;
        out << int(m.value(QStringLiteral("offers")).toArray().size());
    }
    return out;
}

// [wt-617 r3b] how many answers went through `tracker` to the peer the others see as `pid`
int answersTo(const WsTracker &tracker, const QString &pid)
{
    int n = 0;
    for (const QJsonObject &m : tracker.messages)
        n += m.contains(QStringLiteral("answer")) && m.value(QStringLiteral("to_peer_id")).toString() == pid;
    return n;
}

// the threads of this process now (Linux); -1 elsewhere
int threadCount()
{
#if defined(Q_OS_LINUX)
    return int(QDir(QStringLiteral("/proc/self/task")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size());
#else
    return -1;
#endif
}

// `sdp` with its a=candidate lines replaced by `n` host candidates named `name(i)`
QString withCandidates(const QString &sdp, int n, const std::function<QString(int)> &name)
{
    QStringList out;
    bool put = false;
    for (const QString &line : sdp.split(QStringLiteral("\r\n"))) {
        if (line.startsWith(QLatin1String("a=candidate:"))) {
            if (!put)
                for (int i = 0; i < n; ++i)
                    out << QStringLiteral("a=candidate:%1 1 UDP 2122317823 %2 9 typ host").arg(i + 1).arg(name(i));
            put = true;
            continue;
        }
        if (line.startsWith(QLatin1String("a=end-of-candidates"))) continue;
        out << line;
    }
    return out.join(QStringLiteral("\r\n"));
}

// [rev2-wt-617] this process's resident memory in KiB (Linux); -1 elsewhere
int rssKiB()
{
#if defined(Q_OS_LINUX)
    QFile f(QStringLiteral("/proc/self/status"));
    if (!f.open(QIODevice::ReadOnly)) return -1;
    for (const QByteArray &l : f.readAll().split('\n'))
        if (l.startsWith("VmRSS:")) return l.mid(6).trimmed().split(' ').value(0).toInt();
#endif
    return -1;
}

// [rev2-wt-617] the node of an a=candidate line as libdatachannel reads it (Candidate::parse: "a=" and "candidate:" off,
// then std::istringstream >> foundation >> component >> transport >> priority >> node >> service >> "typ" >> type: any
// white space separates), and whether getaddrinfo takes it as an address (AI_NUMERICHOST, as
// PeerConnection::processRemoteCandidate tries first; when that fails it starts a thread that looks the node up)
bool numericAsLibdatachannelReadsIt(const std::string &line, std::string *nodeOut)
{
    std::string c = line;
    while (!c.empty() && (c.back() == '\r' || c.back() == '\n')) c.pop_back();
    for (const char *prefix : {"a=", "candidate:"})
        if (c.rfind(prefix, 0) == 0) c.erase(0, std::strlen(prefix));
    std::istringstream iss(c);
    std::string foundation, transport, node, service, typ, type;
    unsigned component = 0;
    std::uint32_t priority = 0;
    if (!(iss >> foundation >> component >> transport >> priority && iss >> node >> service >> typ >> type && typ == "typ"))
        return true;   // libdatachannel refuses the line (throws): nothing is looked up
    *nodeOut = node;
#if defined(Q_OS_LINUX)
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_flags = AI_NUMERICHOST;
    addrinfo *res = nullptr;
    const bool ok = ::getaddrinfo(node.c_str(), service.c_str(), &hints, &res) == 0;
    if (res) ::freeaddrinfo(res);
    return ok;
#else
    return !QHostAddress(QString::fromStdString(node)).isNull() && node.find('%') == std::string::npos;
#endif
}

// [wt-617 r2] the IPv6 sockets of this process (Linux: /proc/net/udp6 and tcp6); -1 elsewhere
int ipv6Sockets()
{
#if defined(Q_OS_LINUX)
    const QSet<QByteArray> own = ownSockets();
    int n = 0;
    for (const char *f : {"/proc/net/udp6", "/proc/net/tcp6"}) {
        QFile file(QString::fromLatin1(f));
        if (!file.open(QIODevice::ReadOnly)) continue;
        const QList<QByteArray> lines = file.readAll().split('\n');
        for (int i = 1; i < lines.size(); ++i) {
            const QList<QByteArray> cols = lines.at(i).simplified().split(' ');
            n += cols.size() > 9 && own.contains(cols.at(9));
        }
    }
    return n;
#else
    return -1;
#endif
}

// [wt-617 r2] how many of the peers of `s` are WebRTC peers
int webRtcPeers(const TorrentSnapshot &s)
{
    return int(connectionsOf(s).count(QStringLiteral("WebRTC")));
}

// [wt-617 r2] `sdp` with three candidates more after its first one: a name, a .local name (as browsers write theirs) and
// an address of the other family (IPv6, documentation range)
QString withForeignCandidates(const QString &sdp)
{
    QStringList out;
    bool put = false;
    for (const QString &line : sdp.split(QStringLiteral("\r\n"))) {
        out << line;
        if (!put && line.startsWith(QLatin1String("a=candidate:"))) {
            out << QStringLiteral("a=candidate:91 1 UDP 2122317823 mixed-peer.invalid 9 typ host")
                << QStringLiteral("a=candidate:92 1 UDP 2122317822 4f1d2c3b-mixed.local 9 typ host")
                << QStringLiteral("a=candidate:93 1 UDP 2122317821 2001:db8::7 9 typ host");
            put = true;
        }
    }
    return out.join(QStringLiteral("\r\n"));
}

// [wt-617 r2] the test adapters: "test-adapter" is 127.0.0.2, "test-adapter3" 127.0.0.3, any other name its own address
void useTestAdapters()
{
    netpolicy::setAdapterResolver([](const QString &wanted) {
        netpolicy::Adapter a;
        a.wanted = wanted;
        a.name = wanted;
        a.addresses << QHostAddress(wanted == QLatin1String("test-adapter")    ? QStringLiteral("127.0.0.2")
                                    : wanted == QLatin1String("test-adapter3") ? QStringLiteral("127.0.0.3")
                                                                               : wanted);
        return a;
    });
}

} // namespace

class TstBtWebtorrent : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { mx::registerMetaTypes(); }
    void cleanup() { netpolicy::setAdapterResolver({}); }
    void settingsPack();
    void trackerAddresses();
    void offByDefault();
    void exchangeOverWebRtcOnly();
    void adapterAddressOnly();
    void adapterWithoutAddress();
    void notWithAProxy();
    void stunOnlyWhenNamed();
    // [rev-wt-617] the reviewer's rows
    void offNoNameLookedUp();
    void peerNamesNotLookedUp();
    void peerOfferMakesFewThreads();
    void removedTorrentLeavesWsSwarm();
    void stunNameWithoutDot();
    // [wt-617 r2]
    void stunServerText();
    void exchangeOnePeerPerAddress();
    void mixedSdpConnects();
    void ipv6CandidatesOnlyWithIpv6();
    void movedToI2pOnlyLeavesWsSwarm();
    void webRtcPeersCountAgainstLimit();
    void proxyEndsWebRtcPeers();
    void adapterChangeEndsWebRtcPeers();
    void twoPeersOneAddressNoCrash();
    // [rev2-wt-617]
    void remoteSdpFilterAsLibdatachannelReads();
    void tabbedCandidateNotLookedUp();
    void hostileOffersLeaveNothing();
    // [wt-617 r3]
    void remoteSdpFilterRebuildsLines();
    void pendingSetupsCappedPerSession();
    void sessionEndsSoonWithWsTracker();
    // [wt-617 r3b]
    void sameAddressGreatestIdEvictsNobody();
    void copiedPeerIdFromElsewhereRefused();
    // [rev3-wt-617]
    void hostileSdpFormsReachNoResolver();
    void closedWhileResolvingConnectsNot();
    // [wt-617 r4]
    void sessionEndsSoonAfterPeersLeft();
    // [rev4-wt-617]
    void switchedOffWhileOffersGatherConnectsNot();
    // [wt-617 r5]
    void removedWhileOffersWaitAnnouncesNot();
    void switchedOffAndOnAnnouncesOwnOffers();

private:
    // [wt-617 r2] called for both nodes of exchange() before they start
    std::function<void(Node &)> m_beforeStart;
    // [wt-617 r2] a seed (upload slowed to `upBps`, so its peers stay) and `gets` downloaders with WebTorrent on, of
    // one torrent of `size` bytes whose only tracker is `tracker`; the seed has finished. Returns the id
    QString slowSwarm(const QString &name, WsTracker &tracker, Node &seed, const QList<Node *> &gets, qint64 size, int upBps);
    // [rev-wt-617] one downloader with WebTorrent on that has announced to `tracker` (its offers are there); the info
    // hash as the tracker has it in *ih and one of the downloader's own offers in *sdp
    QString announced(const QString &name, WsTracker &tracker, Node &n, QString *ih, QString *sdp);
    // seed and downloader with WebTorrent on (`setup` changes their settings first); the downloader fetches the file
    // through `tracker` only. Returns the id; done: the file arrived whole
    // downBps > 0: the downloader's download limit, *ms how long the file took
    QString exchange(const QString &name, WsTracker &tracker, Node &seed, Node &get, bool *done, QStringList *seen = nullptr,
                     qint64 size = 600000, int downBps = 0, qint64 *ms = nullptr);
};

// what the settings make of libtorrent's: off (the default) is max_webtorrent_offers 0 and no STUN server; on, the
// STUN server only as named; the session of the torrents only over I2P never
void TstBtWebtorrent::settingsPack()
{
    using sp = lt::settings_pack;
    bt::Config c;
    lt::settings_pack p = bt::makeSettingsPack(c, true, 6881, {}, 0, 0);
    QCOMPARE(p.get_int(sp::max_webtorrent_offers), 0);
    QCOMPARE(p.get_str(sp::webtorrent_stun_server), std::string());
    QCOMPARE(bt::webtorrentBlocked(c), int(Tracker::WebTorrentOff));
    c.webtorrent = true;
    p = bt::makeSettingsPack(c, true, 6881, {}, 0, 0);
    QVERIFY(p.get_int(sp::max_webtorrent_offers) > 0);
    QCOMPARE(p.get_str(sp::webtorrent_stun_server), std::string());   // never libtorrent's default server
    QCOMPARE(bt::webtorrentBlocked(c), 0);
    c.webtorrentStun = QStringLiteral("stun.example.org:3478");
    QCOMPARE(bt::makeSettingsPack(c, true, 6881, {}, 0, 0).get_str(sp::webtorrent_stun_server), std::string("stun.example.org:3478"));
    QCOMPARE(bt::makeSettingsPack(c, false, 6881, {}, 0, 0).get_int(sp::max_webtorrent_offers), 0);   // offline
    c.proxyType = QStringLiteral("socks5");
    c.proxyHost = QStringLiteral("127.0.0.1");
    QCOMPARE(bt::webtorrentBlocked(c), int(Tracker::ProxySet));
    c.proxyType = QStringLiteral("none");
    c.i2pOnly = true;
    p = bt::makeSettingsPack(c, true, 6881, {}, 0, 0);
    QCOMPARE(p.get_int(sp::max_webtorrent_offers), 0);
    QCOMPARE(p.get_str(sp::webtorrent_stun_server), std::string());
    QCOMPARE(p.get_int(sp::proxy_type), int(sp::socks5));   // and libtorrent's own rule: no WebRTC with a proxy
    QCOMPARE(bt::webtorrentBlocked(c), int(Tracker::WebTorrentOff));
}

// ws:// and wss:// are tracker addresses (the same tracker written otherwise is the same)
void TstBtWebtorrent::trackerAddresses()
{
    QVERIFY(trackerError(QStringLiteral("wss://tracker.example.org")).isEmpty());
    QVERIFY(trackerError(QStringLiteral("ws://tracker.example.org:8000/announce")).isEmpty());
    QVERIFY(!trackerError(QStringLiteral("wsx://tracker.example.org")).isEmpty());
    QCOMPARE(trackerKey(QStringLiteral("WSS://Tracker.Example.org:443/")), trackerKey(QStringLiteral("wss://tracker.example.org")));
    QCOMPARE(trackerKey(QStringLiteral("ws://tracker.example.org:80")), trackerKey(QStringLiteral("ws://tracker.example.org/")));
    QVERIFY(isWebTorrentTracker(QStringLiteral(" WSS://tracker.example.org")));
    QVERIFY(!isWebTorrentTracker(QStringLiteral("https://tracker.example.org")));
    const AutoTrackers a = autoTrackersFromText(QStringLiteral("WSS://tracker.example.org\nudp://tracker.example.org:1337"));
    QCOMPARE(a.urls, QStringList({QStringLiteral("wss://tracker.example.org"), QStringLiteral("udp://tracker.example.org:1337")}));
}

// Off (the default): the torrent keeps its ws:// tracker, which is shown as not used and never contacted; no WebRTC
// socket opens (the UDP sockets are the sessions' own listen sockets). The row's check of the sockets sees WebRTC's:
// exchangeOverWebRtcOnly()
void TstBtWebtorrent::offByDefault()
{
    const QString dir = freshDir(QStringLiteral("wt-off"));
    const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 1.bin");
    makeFile(file, 200000, 31);
    WsTracker tracker;
    const QByteArray torrent = torrentWith(file, {tracker.url()});
    const int names = namesNow();
    Node seed(dir + QStringLiteral("/a")), get(dir + QStringLiteral("/b"));
    seed.create();
    get.create();
    QVERIFY(seed.start());
    QVERIFY(get.start());
    QString err;
    const QString id = seed.be->addTorrent(QString(), torrent, dir + QStringLiteral("/seed"), false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QCOMPARE(get.be->addTorrent(QString(), torrent, dir + QStringLiteral("/got"), false, {}, &err), id);
    QTRY_VERIFY_WITH_TIMEOUT(seed.snap(id).finished, 30000);
    QTest::qWait(8000);   // announces go at once after the add
    QCOMPARE(tracker.connectedFrom.size(), 0);
    QVERIFY(!get.snap(id).finished);
    const TorrentTrackers t = ask(get, id);
    const Tracker *ws = wsRow(t);
    QVERIFY(ws);
    QCOMPARE(int(ws->state), int(Tracker::NotUsed));
    QCOMPARE(ws->notUsedWhy, int(Tracker::WebTorrentOff));
    bool rowSays = false;
    for (const TransferSource &c : get.snap(id).channels)
        rowSays = rowSays || c.statusText.contains(QStringLiteral("WebTorrent is off"));
    QVERIFY(rowSays);
    const QSet<int> own = {seed.plugin->status().listenPort, get.plugin->status().listenPort};
    QVERIFY2((udpPorts() - own).isEmpty() || udpPorts().isEmpty(),
             qPrintable(QStringLiteral("UDP sockets besides the listen sockets: %1").arg(udpPorts().size() - own.size())));
    QCOMPARE(namesLookedUp(names), QStringList());
}

QString TstBtWebtorrent::exchange(const QString &name, WsTracker &tracker, Node &seed, Node &get, bool *done, QStringList *seenOut,
                                  qint64 size, int downBps, qint64 *ms)
{
    *done = false;
    const QString dir = freshDir(name);
    const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 2.bin");
    makeFile(file, size, 32);
    const QByteArray torrent = torrentWith(file, {tracker.url()});
    for (Node *n : {&seed, &get}) {
        n->settings.setValue(QString(keys::bt::Webtorrent), true);
        n->create();
        if (m_beforeStart) m_beforeStart(*n);
        if (!n->start()) return QString();
    }
    QString err;
    const QString id = seed.be->addTorrent(QString(), torrent, dir + QStringLiteral("/seed"), false, {}, &err);
    if (id.isEmpty() || !QTest::qWaitFor([&] { return seed.snap(id).finished; }, 30000)) return QString();
    if (downBps > 0) get.ctl->setRateLimits(downBps, 0);
    QElapsedTimer clock;
    clock.start();
    qint64 firstByte = -1;
    if (get.be->addTorrent(QString(), torrent, dir + QStringLiteral("/got"), false, {}, &err) != id) return QString();
    QStringList seen;   // every connection kind the downloader had while it fetched
    *done = QTest::qWaitFor([&] {
        const TorrentSnapshot sn = get.snap(id);
        for (const QString &c : connectionsOf(sn))
            if (!seen.contains(c)) seen << c;
        if (firstByte < 0 && sn.totalDone > 0) firstByte = clock.elapsed();
        return sn.finished;
    }, 90000);
    if (ms) *ms = clock.elapsed() - qMax<qint64>(0, firstByte);
    if (*done) *done = sha1File(dir + QStringLiteral("/got/Sample Show - Episode 2.bin")) == sha1File(file);
    if (seenOut) *seenOut = seen;
    return id;
}

// On: the two sessions know of each other only through the WebSocket tracker (no other tracker, no DHT, no LSD, no
// peer added by hand) and the file arrives over WebRTC: every peer the downloader had was a WebRTC one; the SDP names
// 127.0.0.1 only (the address of the adapter the test nodes are bound to); WebRTC opened UDP sockets of its own. No
// STUN server is asked and no name looked up. Switched off, the WebSocket connections and the WebRTC peers end
void TstBtWebtorrent::exchangeOverWebRtcOnly()
{
    WsTracker tracker;
    const QString dir = dataRoot() + QStringLiteral("/wt-on");
    const int names = namesNow();
    Node seed(dir + QStringLiteral("/a")), get(dir + QStringLiteral("/b"), /*limitLan*/ true);   // 127.0.0.1 is a LAN peer
    bool done = false;
    QSet<int> udpWhile;
    bool seedSawWebRtc = false;   // [wt-617 r2] seen while the file came (two seeds let each other go once it is there)
    QTimer sample;
    connect(&sample, &QTimer::timeout, this, [&] {
        udpWhile += udpPorts();
        if (seed.be)
            for (const QString &t : seed.be->torrents())
                seedSawWebRtc = seedSawWebRtc || connectionsOf(seed.snap(t)).contains(QStringLiteral("WebRTC"));
    });
    sample.start(200);
    QStringList seen;
    qint64 ms = 0;
    const qint64 size = 2 * 1024 * 1024;
    const int limit = 256 * 1024;   // the WebRTC peer is under the download limit like any other
    const QString id = exchange(QStringLiteral("wt-on"), tracker, seed, get, &done, &seen, size, limit, &ms);
    sample.stop();
    QVERIFY(!id.isEmpty());
    // [wt-617 r2] what went out is checked first, whether the file came or not
    QVERIFY(tracker.connectedFrom.size() >= 2);
    QVERIFY(!tracker.offerSdps.isEmpty() && !tracker.answerSdps.isEmpty());
    const QStringList cands = tracker.candidates();
    QVERIFY(!cands.isEmpty());
    for (const QString &c : cands) QVERIFY2(c.contains(QStringLiteral(" 127.0.0.1 ")), qPrintable(c));
    QCOMPARE(namesLookedUp(names), QStringList());
    QVERIFY2(done, qPrintable(QStringLiteral("connections: %1, offers %2, answers %3, kinds %4")
                                  .arg(tracker.connectedFrom.size()).arg(tracker.offerSdps.size()).arg(tracker.answerSdps.size())
                                  .arg(seen.join(QLatin1Char(',')))));
    QVERIFY(!seen.isEmpty());
    for (const QString &c : seen) QCOMPARE(c, QStringLiteral("WebRTC"));
    QVERIFY2(ms >= size * 1000 / limit * 7 / 10, qPrintable(QStringLiteral("%1 ms at a limit of 256 KB/s").arg(ms)));
    const QSet<int> own = {seed.plugin->status().listenPort, get.plugin->status().listenPort};
    if (!udpWhile.isEmpty()) QVERIFY(!(udpWhile - own).isEmpty());   // WebRTC's own sockets were seen
    // the peer row says WebRTC; the seed's upload went to it
    QVERIFY(seedSawWebRtc);
    // switched off: the tracker connections end, the WebRTC peers too, nothing connects again
    for (Node *n : {&seed, &get}) n->settings.setValue(QString(keys::bt::Webtorrent), false);
    QTRY_COMPARE_WITH_TIMEOUT(tracker.open, 0, 20000);
    QTRY_VERIFY_WITH_TIMEOUT(get.snap(id).sources.isEmpty() && seed.snap(id).sources.isEmpty(), 20000);
    const int before = int(tracker.connectedFrom.size());
    QTest::qWait(3000);
    QCOMPARE(int(tracker.connectedFrom.size()), before);
    const TorrentTrackers trackers = ask(get, id);   // [mac-617] kept: ws points into its list
    const Tracker *ws = wsRow(trackers);
    QVERIFY(ws);
    QCOMPARE(int(ws->state), int(Tracker::NotUsed));
}

// A chosen adapter (127.0.0.2 here, through the test's adapter resolver): the seed's offers and answers name that
// address and no other, its WebSocket connection comes from it, and the other side sees the WebRTC peer there
void TstBtWebtorrent::adapterAddressOnly()
{
    useTestAdapters();
    WsTracker tracker;
    const QString dir = dataRoot() + QStringLiteral("/wt-adapter");
    Node seed(dir + QStringLiteral("/a")), get(dir + QStringLiteral("/b"));
    bool done = false;
    QString id;
    {
        const QString d = freshDir(QStringLiteral("wt-adapter"));
        const QString file = d + QStringLiteral("/seed/Sample Show - Episode 3.bin");
        makeFile(file, 400000, 33);
        const QByteArray torrent = torrentWith(file, {tracker.url()});
        for (Node *n : {&seed, &get}) {
            n->settings.setValue(QString(keys::bt::Webtorrent), true);
            n->create();
        }
        // create() binds the test nodes to 127.0.0.1: the seed's adapter is set after it, read by start()
        seed.settings.setValue(QString(keys::connection::BindInterface), QStringLiteral("test-adapter"));
        QVERIFY(seed.start());
        QVERIFY(get.start());
        QString err;
        id = seed.be->addTorrent(QString(), torrent, d + QStringLiteral("/seed"), false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QTRY_VERIFY_WITH_TIMEOUT(seed.snap(id).finished, 30000);
        QCOMPARE(get.be->addTorrent(QString(), torrent, d + QStringLiteral("/got"), false, {}, &err), id);
        // [wt-617 r2] what went out is checked first (an answer means both sides sent their SDPs), the file after it
        QVERIFY(QTest::qWaitFor([&] { return !tracker.answerSdps.isEmpty(); }, 30000));
        QVERIFY(tracker.connectedFrom.contains(QHostAddress(QStringLiteral("127.0.0.2"))));   // the seed's connection
        const QStringList cands = tracker.candidates();
        int seedCands = 0;
        for (const QString &c : cands) {
            QVERIFY2(c.contains(QStringLiteral(" 127.0.0.2 ")) || c.contains(QStringLiteral(" 127.0.0.1 ")), qPrintable(c));
            if (c.contains(QStringLiteral(" 127.0.0.2 "))) ++seedCands;
        }
        QVERIFY(seedCands > 0);
        done = QTest::qWaitFor([&] { return get.snap(id).finished; }, 90000);
        QVERIFY2(done, qPrintable(QStringLiteral("connections: %1, offers %2, answers %3")
                                      .arg(tracker.connectedFrom.size()).arg(tracker.offerSdps.size()).arg(tracker.answerSdps.size())));
        QCOMPARE(sha1File(d + QStringLiteral("/got/Sample Show - Episode 3.bin")), sha1File(file));
    }
    for (const QString &c : tracker.candidates())   // and the SDPs sent while the file came
        QVERIFY2(c.contains(QStringLiteral(" 127.0.0.2 ")) || c.contains(QStringLiteral(" 127.0.0.1 ")), qPrintable(c));
    // every SDP of the seed names 127.0.0.2 alone (the downloader's name 127.0.0.1 alone)
    for (const QString &sdp : tracker.offerSdps + tracker.answerSdps) {
        const bool two = sdp.contains(QStringLiteral(" 127.0.0.2 ")), one = sdp.contains(QStringLiteral(" 127.0.0.1 "));
        QVERIFY2(two != one, qPrintable(sdp));
    }
    bool atTwo = false;
    for (const TransferSource &s : get.snap(id).sources)
        atTwo = atTwo || (s.connection == QLatin1String("WebRTC") && s.user.address.startsWith(QLatin1String("127.0.0.2:")));
    QVERIFY(atTwo || get.snap(id).sources.isEmpty());   // the seed may have let it go once it was complete
}

// The chosen adapter has no address: the session is offline, the WebSocket tracker gets no connection
void TstBtWebtorrent::adapterWithoutAddress()
{
    netpolicy::setAdapterResolver([](const QString &wanted) {
        netpolicy::Adapter a;
        a.wanted = wanted;
        a.name = wanted;
        if (wanted != QLatin1String("gone-adapter")) a.addresses << QHostAddress(wanted);
        else a.present = false;
        return a;
    });
    const QString dir = freshDir(QStringLiteral("wt-gone"));
    const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 4.bin");
    makeFile(file, 100000, 34);
    WsTracker tracker;
    const QByteArray torrent = torrentWith(file, {tracker.url()});
    Node seed(dir + QStringLiteral("/a"));
    seed.settings.setValue(QString(keys::bt::Webtorrent), true);
    seed.create();
    seed.settings.setValue(QString(keys::connection::BindInterface), QStringLiteral("gone-adapter"));
    seed.plugin->start();
    QString err;
    const QString id = seed.be->addTorrent(QString(), torrent, dir + QStringLiteral("/seed"), false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QTest::qWait(8000);
    QCOMPARE(tracker.connectedFrom.size(), 0);
}

// A proxy (here one that does not exist) keeps WebTorrent off although it is switched on: the ws:// tracker is shown
// as not used because of the proxy and gets no connection
void TstBtWebtorrent::notWithAProxy()
{
    const QString dir = freshDir(QStringLiteral("wt-proxy"));
    const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 5.bin");
    makeFile(file, 100000, 35);
    WsTracker tracker;
    const QByteArray torrent = torrentWith(file, {tracker.url()});
    Node seed(dir + QStringLiteral("/a"));
    seed.settings.setValue(QString(keys::bt::Webtorrent), true);
    seed.settings.setValue(QString(keys::connection::ProxyType), QStringLiteral("socks5"));
    seed.settings.setValue(QString(keys::connection::ProxyHost), QStringLiteral("127.0.0.1"));
    seed.settings.setValue(QString(keys::connection::ProxyPort), 1);
    seed.create();
    seed.plugin->start();   // nobody can connect through a proxy: no listen port to wait for
    QString err;
    const QString id = seed.be->addTorrent(QString(), torrent, dir + QStringLiteral("/seed"), false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QTest::qWait(8000);
    QCOMPARE(tracker.connectedFrom.size(), 0);
    const TorrentTrackers trackers = ask(seed, id);   // [mac-617] kept: ws points into its list
    const Tracker *ws = wsRow(trackers);
    QVERIFY(ws);
    QCOMPARE(int(ws->state), int(Tracker::NotUsed));
    QCOMPARE(ws->notUsedWhy, int(Tracker::ProxySet));
}

// No STUN server is asked while none is named (exchangeOverWebRtcOnly: no name looked up, no packet to the canary
// below either). Named, it is: a server given by address gets a STUN request, one given by name is looked up (the
// lookup is stopped here, see getaddrinfo above). The row can see both, so the empty case proves something
void TstBtWebtorrent::stunOnlyWhenNamed()
{
    for (int named = 0; named < 3; ++named) {
        Canary canary;
        WsTracker tracker;
        const QString dir = dataRoot() + QStringLiteral("/wt-stun%1").arg(named);
        Node seed(dir + QStringLiteral("/a")), get(dir + QStringLiteral("/b"));
        const QString server = named == 1 ? canary.address() : named == 2 ? QStringLiteral("stun-canary.invalid:3478") : QString();
        for (Node *n : {&seed, &get}) n->settings.setValue(QString(keys::bt::WebtorrentStun), server);
        [[maybe_unused]] const int names = namesNow();           // read only where the names looked up can be seen
        bool done = false;
        const QString id = exchange(QStringLiteral("wt-stun%1").arg(named), tracker, seed, get, &done);
        QVERIFY(!id.isEmpty());
        QTest::qWait(500);
        // [wt-617 r2] what went out first, whether the file came or not
        QCOMPARE(canary.stunRequest(), named == 1);
        if (named == 0) QVERIFY(canary.got.isEmpty());
#ifdef MX_NAMES_SEEN
        QCOMPARE(namesLookedUp(names), named == 2 ? QStringList{QStringLiteral("stun-canary.invalid")} : QStringList());
#endif
        QVERIFY2(done, qPrintable(QStringLiteral("STUN %1").arg(server)));
    }
}

// ------------------------------------------------------------------------------------------------ [rev-wt-617]
// Off (the default): ws:// and wss:// trackers given by NAME (the torrent's own, the list added to every torrent, one
// added in Edit Trackers) are not looked up, also not on "reannounce" (offByDefault's tracker is an address, so it could
// not see a lookup)
void TstBtWebtorrent::offNoNameLookedUp()
{
    const QString dir = freshDir(QStringLiteral("wt-rev-offnames"));
    const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 8.bin");
    makeFile(file, 100000, 38);
    const QByteArray torrent = torrentWith(file, {QStringLiteral("wss://wt-own.invalid/announce"), QStringLiteral("ws://wt-own2.invalid:8000/announce")});
    Node n(dir + QStringLiteral("/a"));
    n.settings.setValue(QString(keys::bt::AutoTrackers), true);
    n.settings.setValue(QString(keys::bt::AutoTrackerList), QStringLiteral("wss://wt-auto.invalid\nws://wt-auto2.invalid:8000/announce"));
    const int names = namesNow();
    n.create();
    QVERIFY(n.start());
    QString err;
    const QString id = n.be->addTorrent(QString(), torrent, dir + QStringLiteral("/got"), false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QTest::qWait(3000);
    TorrentTrackers t = ask(n, id);
    TrackerEdit e;
    e.list = t.list;
    e.list << Tracker(QStringLiteral("wss://wt-edit.invalid/announce"), 5);
    QVERIFY(n.be->editTrackers(id, e));
    QTest::qWait(1000);
    n.be->reannounce(id);
    QTest::qWait(4000);
    t = ask(n, id);
    int ws = 0;
    for (const Tracker &x : t.list)
        if (isWebTorrentTracker(x.url)) {
            ++ws;
            QCOMPARE(int(x.state), int(Tracker::NotUsed));
        }
    qInfo() << "ws trackers" << ws << "names" << namesLookedUp(names);
    QCOMPARE(ws, 5);
    QCOMPARE(namesLookedUp(names), QStringList());
}

QString TstBtWebtorrent::announced(const QString &name, WsTracker &tracker, Node &n, QString *ih, QString *sdp)
{
    const QString dir = freshDir(name);
    const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 9.bin");
    makeFile(file, 200000, 39);
    const QByteArray torrent = torrentWith(file, {tracker.url()});
    n.settings.setValue(QString(keys::bt::Webtorrent), true);
    n.create();
    if (!n.start()) return QString();
    QString err;
    const QString id = n.be->addTorrent(QString(), torrent, dir + QStringLiteral("/got"), false, {}, &err);   // nothing there: a download
    if (id.isEmpty()) return QString();
    if (!QTest::qWaitFor([&] { return !tracker.offerSdps.isEmpty(); }, 30000)) return QString();
    for (const QJsonObject &m : tracker.messages)
        if (m.value(QStringLiteral("action")).toString() == QLatin1String("announce") && m.contains(QStringLiteral("info_hash")))
            *ih = m.value(QStringLiteral("info_hash")).toString();
    *sdp = tracker.offerSdps.first();
    qInfo().noquote() << "an offer as the tracker gets it:" << tracker.messages.first().value(QStringLiteral("offers")).toArray().first().toObject().value(QStringLiteral("offer")).toObject().value(QStringLiteral("sdp")).toString().replace(QStringLiteral("\r\n"), QStringLiteral(" | "));
    return id;
}

// A WebTorrent peer's offer names its candidates by host name (browsers name their own addresses NAME.local, mDNS):
// OctoMX must not look such a name up. libdatachannel (PeerConnection::processRemoteCandidate) asks the system's
// resolver for every candidate that is no address: DNS of the system, not of the chosen adapter, for names the peer
// chose (its DNS server learns who looks); .local goes to mDNS on every network of the machine
void TstBtWebtorrent::peerNamesNotLookedUp()
{
    WsTracker tracker;
    Node n(dataRoot() + QStringLiteral("/wt-rev-names/a"));
    QString ih, sdp;
    const QString id = announced(QStringLiteral("wt-rev-names"), tracker, n, &ih, &sdp);
    QVERIFY(!id.isEmpty());
    QVERIFY(!ih.isEmpty());
    const int names = namesNow();
    WsClient peer;
    QVERIFY(peer.open(tracker.serverPort()));
    peer.offer(ih, withCandidates(sdp, 2, [](int i) {
        return i == 0 ? QStringLiteral("peer-canary.invalid") : QStringLiteral("0b1c7e9a-3c2f-4d1e-9a5b-hostile.local");
    }));
    QTest::qWait(4000);
    qInfo() << "names looked up for the peer's offer:" << namesLookedUp(names) << "answers" << tracker.answerSdps.size();
    QVERIFY(!tracker.answerSdps.isEmpty());   // the offer was taken (OctoMX answered it)
    QCOMPARE(namesLookedUp(names), QStringList());
}

// One offer with many candidates that are names: every one of them gets a thread of its own (std::thread, detached,
// blocked in getaddrinfo for as long as the system's resolver takes). One peer, ten offers per torrent at once
void TstBtWebtorrent::peerOfferMakesFewThreads()
{
    WsTracker tracker;
    Node n(dataRoot() + QStringLiteral("/wt-rev-threads/a"));
    QString ih, sdp;
    const QString id = announced(QStringLiteral("wt-rev-threads"), tracker, n, &ih, &sdp);
    QVERIFY(!id.isEmpty());
    QTest::qWait(1000);
    const int before = threadCount();
    WsClient peer;
    QVERIFY(peer.open(tracker.serverPort()));
    peer.offer(ih, withCandidates(sdp, 300, [](int i) { return QStringLiteral("c%1.slow.invalid").arg(i); }));
    int most = before;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 2500) {
        QTest::qWait(100);
        most = qMax(most, threadCount());
    }
    qInfo() << "threads before" << before << "most while the offer was handled" << most << "answers" << tracker.answerSdps.size();
    QTest::qWait(4000);   // the lookups end (3 s each) before the node goes
    QVERIFY2(most - before < 30, qPrintable(QStringLiteral("%1 threads more for one offer").arg(most - before)));
}

// A torrent that leaves the session (removed, or moved to "Only over I2P", which takes it out of the open session):
// its WebSocket tracker is told (event "stopped", as the HTTP and UDP trackers are told) or the connection ends, so the
// tracker no longer hands this address out in that swarm. libtorrent sends a WebSocket tracker no "stopped"
// (tracker_manager::queue_request: num_want 0 is refused before a connection) and keeps the connection
void TstBtWebtorrent::removedTorrentLeavesWsSwarm()
{
    WsTracker tracker;
    Node n(dataRoot() + QStringLiteral("/wt-rev-stop/a"));
    QString ih, sdp;
    const QString id = announced(QStringLiteral("wt-rev-stop"), tracker, n, &ih, &sdp);
    QVERIFY(!id.isEmpty());
    QTRY_COMPARE_WITH_TIMEOUT(tracker.open, 1, 10000);
    const int before = int(tracker.messages.size());
    n.be->removeTorrent(id, false);
    QTest::qWait(6000);
    bool stopped = false;
    for (const QJsonObject &m : tracker.messages.mid(before))
        stopped = stopped || m.value(QStringLiteral("event")).toString() == QLatin1String("stopped");
    qInfo() << "after the removal: messages" << tracker.messages.size() - before << "stopped" << stopped << "open" << tracker.open;
    QVERIFY2(stopped || tracker.open == 0, "the WebSocket tracker still has this address in the swarm of a torrent that left");
}

// The STUN box takes host:port (its tool tip: "stun.example.org:3478"). A name without a dot ("stunhost:3478", a host
// of the home network) or an IPv6 address ("[2001:db8::1]:3478") is read by libdatachannel as the scheme of a URL
// (rtc::IceServer, "Unknown ICE server protocol") and throws inside rtc_signaling::create_connection
void TstBtWebtorrent::stunNameWithoutDot()
{
    WsTracker tracker;
    const QString dir = dataRoot() + QStringLiteral("/wt-rev-stun");
    Node seed(dir + QStringLiteral("/a")), get(dir + QStringLiteral("/b"));
    for (Node *x : {&seed, &get}) x->settings.setValue(QString(keys::bt::WebtorrentStun), QStringLiteral("stunhost:3478"));
    bool done = false;
    const QString id = exchange(QStringLiteral("wt-rev-stun"), tracker, seed, get, &done);
    qInfo() << "offers" << tracker.offerSdps.size() << "answers" << tracker.answerSdps.size() << "error"
            << (id.isEmpty() ? QString() : get.snap(id).errorText) << "seed error" << (id.isEmpty() ? QString() : seed.snap(id).errorText);
    QVERIFY(!id.isEmpty());
    QVERIFY2(done, "no WebRTC exchange with STUN server stunhost:3478 (a host name without a dot)");
}

// ------------------------------------------------------------------------------------------------ [wt-617 r2]
// The STUN box: host[:port] (a name with or without a dot, an IPv4 address, an [IPv6] address; port 3478 when not
// given) and nothing else (no URL, no TURN relay with a user and a password). A text written by hand that is no such
// thing gives libtorrent no STUN server at all
void TstBtWebtorrent::stunServerText()
{
    const QList<QPair<QString, QString>> good = {
        {QStringLiteral("stun.example.org:3478"), QStringLiteral("stun.example.org:3478")},
        {QStringLiteral(" stunhost "), QStringLiteral("stunhost:3478")},
        {QStringLiteral("stun:stun.example.org"), QStringLiteral("stun.example.org:3478")},
        {QStringLiteral("192.0.2.7:19302"), QStringLiteral("192.0.2.7:19302")},
        {QStringLiteral("[2001:db8::1]:3478"), QStringLiteral("[2001:db8::1]:3478")},
        {QStringLiteral("[2001:db8::1]"), QStringLiteral("[2001:db8::1]:3478")},
    };
    for (const auto &g : good) {
        QString out;
        QVERIFY2(parseStunServer(g.first, &out), qPrintable(g.first));
        QCOMPARE(out, g.second);
    }
    for (const QString &bad : {QStringLiteral("turn:user:pass@relay.example.org:3478"), QStringLiteral("stun.example.org:0"),
                               QStringLiteral("stun.example.org:65536"), QStringLiteral("2001:db8::1"), QStringLiteral("-stun"),
                               QStringLiteral("stun.example.org:34x"), QStringLiteral("[192.0.2.7]:3478"), QStringLiteral("a b"),
                               QStringLiteral("stuns://stun.example.org"), QString(),
                               // [wt-617 r3] no scope id
                               QStringLiteral("[fe80::1%stun-canary.invalid]:3478"), QStringLiteral("[2001:db8::1%1]")}) {
        QVERIFY2(!parseStunServer(bad, nullptr), qPrintable(bad));
        // [wt-617 r3] and libtorrent reads it the same way
        std::string host;
        std::uint16_t port = 0;
        QVERIFY2(!lt::aux::parse_stun_server(bad.toStdString(), host, port), qPrintable(bad));
    }
    for (const auto &g : good) {
        std::string host;
        std::uint16_t port = 0;
        QVERIFY2(lt::aux::parse_stun_server(g.first.toStdString(), host, port), qPrintable(g.first));
    }
    using sp = lt::settings_pack;
    bt::Config c;
    c.webtorrent = true;
    c.webtorrentStun = QStringLiteral("turn:user:pass@relay.example.org:3478");
    QCOMPARE(bt::makeSettingsPack(c, true, 6881, {}, 0, 0).get_str(sp::webtorrent_stun_server), std::string());
    c.webtorrentStun = QStringLiteral("stunhost");
    QCOMPARE(bt::makeSettingsPack(c, true, 6881, {}, 0, 0).get_str(sp::webtorrent_stun_server), std::string("stunhost:3478"));
}

// The other rows let several connections come from one address (the test nodes all have 127.0.0.1). OctoMX's own
// default is one: the file still comes over WebRTC (two OctoMX that answered each other's offer keep one connection
// between them, the same one on both ends)
void TstBtWebtorrent::exchangeOnePeerPerAddress()
{
    WsTracker tracker;
    const QString dir = dataRoot() + QStringLiteral("/wt-oneaddr");
    Node seed(dir + QStringLiteral("/a")), get(dir + QStringLiteral("/b"));
    m_beforeStart = [](Node &n) { n.settings.setValue(QStringLiteral("bt/allowMultipleConnectionsPerIp"), false); };
    bool done = false;
    QStringList seen;
    const QString id = exchange(QStringLiteral("wt-oneaddr"), tracker, seed, get, &done, &seen);
    m_beforeStart = {};
    QVERIFY(!id.isEmpty());
    QVERIFY2(done, qPrintable(QStringLiteral("offers %1, answers %2, kinds %3").arg(tracker.offerSdps.size())
                                  .arg(tracker.answerSdps.size()).arg(seen.join(QLatin1Char(',')))));
    for (const QString &c : seen) QCOMPARE(c, QStringLiteral("WebRTC"));
}

// A peer's SDP that names, beside its address, a host name, a .local name and an address of a family this side does not
// use (IPv6 while the nodes are bound to 127.0.0.1): the names are dropped unread, the IPv6 address too, and the
// connection is made through the address. Nothing is looked up
void TstBtWebtorrent::mixedSdpConnects()
{
    WsTracker tracker;
    tracker.rewrite = withForeignCandidates;
    const QString dir = dataRoot() + QStringLiteral("/wt-mixed");
    Node seed(dir + QStringLiteral("/a")), get(dir + QStringLiteral("/b"));
    const int names = namesNow();
    bool done = false;
    QStringList seen;
    const QString id = exchange(QStringLiteral("wt-mixed"), tracker, seed, get, &done, &seen);
    QVERIFY(!id.isEmpty());
    QCOMPARE(namesLookedUp(names), QStringList());
    QVERIFY2(done, qPrintable(QStringLiteral("offers %1, answers %2").arg(tracker.offerSdps.size()).arg(tracker.answerSdps.size())));
    for (const QString &c : seen) QCOMPARE(c, QStringLiteral("WebRTC"));
}

// No adapter chosen (every address of the machine) and IPv6 off: the SDP names no IPv6 address and no IPv6 socket
// opens; IPv6 on, the IPv6 address is there. Needs 192.0.2.1 and 2001:db8::1 on an interface of the test's network
// namespace on an interface that is no loopback (libjuice leaves those out); skipped without them. Run it so:
//   unshare -rn sh -c 'ip link set lo up && ip link add d0 type dummy && ip link set d0 up && ip addr add 192.0.2.1/24
//                      dev d0 && ip -6 addr add 2001:db8::1/64 dev d0 nodad && exec ./tst_bt_webtorrent ipv6CandidatesOnlyWithIpv6'
void TstBtWebtorrent::ipv6CandidatesOnlyWithIpv6()
{
    const QList<QHostAddress> all = QNetworkInterface::allAddresses();
    if (!all.contains(QHostAddress(QStringLiteral("2001:db8::1"))) || !all.contains(QHostAddress(QStringLiteral("192.0.2.1"))))
        QSKIP("needs 192.0.2.1 and 2001:db8::1 on an interface (see the comment of the row)");
    for (const bool v6 : {false, true}) {
        WsTracker tracker;
        Node n(dataRoot() + QStringLiteral("/wt-v6-%1/a").arg(int(v6)));
        n.settings.setValue(QString(keys::bt::Webtorrent), true);
        n.create();
        n.settings.setValue(QString(keys::connection::BindInterface), QString());   // no adapter: every address
        n.settings.setValue(QString(keys::connection::Ipv6), v6);
        const QString dir = freshDir(QStringLiteral("wt-v6-%1").arg(int(v6)));
        const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 10.bin");
        makeFile(file, 100000, 40);
        QVERIFY(n.start());
        QString err;
        const QString id = n.be->addTorrent(QString(), torrentWith(file, {tracker.url()}), dir + QStringLiteral("/got"), false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QVERIFY(QTest::qWaitFor([&] { return !tracker.offerSdps.isEmpty(); }, 30000));
        bool v4Cand = false, v6Cand = false;
        for (const QString &c : tracker.candidates()) {
            const QString addr = c.split(QLatin1Char(' ')).value(4);
            v4Cand = v4Cand || addr == QLatin1String("192.0.2.1");
            v6Cand = v6Cand || addr.contains(QLatin1Char(':'));
        }
        qInfo() << "IPv6" << v6 << "candidates" << tracker.candidates() << "IPv6 sockets" << ipv6Sockets();
        QVERIFY(v4Cand);
        QCOMPARE(v6Cand, v6);
        if (!v6) QCOMPARE(ipv6Sockets(), 0);
    }
}

// A torrent moved to "Only over I2P" leaves the open session quietly, as from its other trackers (i2p-616: nobody is told
// that it stopped, that could tie it to its I2P address): no "stopped", nothing more for that info hash, and the
// WebSocket connection closes (no torrent uses it), so the tracker drops it from the swarm. The session of the torrents
// only over I2P (live here, with the fake SAM bridge of tests/i2p) sends no offer and contacts no WebSocket tracker
void TstBtWebtorrent::movedToI2pOnlyLeavesWsSwarm()
{
    i2ptest::FakeSam sam;
    WsTracker tracker;
    const QString dir = freshDir(QStringLiteral("wt-i2ponly"));
    const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 11.bin");
    makeFile(file, 200000, 41);
    Node n(dir + QStringLiteral("/a"));
    n.settings.setValue(QString(keys::bt::Webtorrent), true);
    n.settings.setValue(QString(keys::i2p::Enabled), true);
    n.settings.setValue(QString(keys::i2p::OwnRouter), sam.address());
    mx::I2p i2p(&n.settings, n.profile);
    i2p.setActive(true);
    n.create(&i2p);
    static_cast<bt::BtPlugin *>(n.plugin.get())->setI2pSwitchDelay(0, 0);
    QVERIFY(n.start());
    QString err;
    const QString id = n.be->addTorrent(QString(), torrentWith(file, {tracker.url()}), dir + QStringLiteral("/got"), false, {}, &err);
    QVERIFY2(!id.isEmpty(), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return !tracker.offerSdps.isEmpty(); }, 30000));
    QTRY_COMPARE_WITH_TIMEOUT(tracker.open, 1, 10000);
    const QString ih = tracker.messages.first().value(QStringLiteral("info_hash")).toString();
    const int before = int(tracker.messages.size()), conns = int(tracker.connectedFrom.size());
    QVERIFY(n.be->setTorrentI2pMode(id, I2pMode::Only));
    QTRY_VERIFY_WITH_TIMEOUT(n.be->torrentI2pMode(id) == I2pMode::Only && n.be->torrents().contains(id), 20000);
    QTest::qWait(8000);   // the session over I2P runs it now
    const QList<QJsonObject> after = tracker.messages.mid(before);
    qInfo() << "after the move:" << after.size() << "messages, open" << tracker.open << "new connections"
            << tracker.connectedFrom.size() - conns;
    QCOMPARE(tracker.open, 0);
    QCOMPARE(after.size(), 0);   // nothing for it, from either session
    QCOMPARE(int(tracker.connectedFrom.size()), conns);
    QVERIFY(!ih.isEmpty());
}

QString TstBtWebtorrent::slowSwarm(const QString &name, WsTracker &tracker, Node &seed, const QList<Node *> &gets, qint64 size, int upBps)
{
    const QString dir = freshDir(name);
    const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 12.bin");
    makeFile(file, size, 42);
    const QByteArray torrent = torrentWith(file, {tracker.url()});
    QList<Node *> all{&seed};
    all << gets;
    for (Node *n : all) {
        n->settings.setValue(QString(keys::bt::Webtorrent), true);
        n->create();
        if (m_beforeStart) m_beforeStart(*n);
        if (!n->start()) return QString();
    }
    seed.ctl->setRateLimits(0, upBps);
    QString err;
    const QString id = seed.be->addTorrent(QString(), torrent, dir + QStringLiteral("/seed"), false, {}, &err);
    if (id.isEmpty() || !QTest::qWaitFor([&] { return seed.snap(id).finished; }, 30000)) return QString();
    int i = 0;
    for (Node *g : gets)
        if (g->be->addTorrent(QString(), torrent, dir + QStringLiteral("/got%1").arg(i++), false, {}, &err) != id) return QString();
    return id;
}

// A WebRTC peer counts against the torrent's connection limit like any other: a seed whose torrent may have 2
// connections, three downloaders that all want it, never more than 2 WebRTC peers at the seed
void TstBtWebtorrent::webRtcPeersCountAgainstLimit()
{
    WsTracker tracker;
    const QString dir = dataRoot() + QStringLiteral("/wt-limit");
    Node seed(dir + QStringLiteral("/a"), /*limitLan*/ true), g1(dir + QStringLiteral("/b")), g2(dir + QStringLiteral("/c")),
        g3(dir + QStringLiteral("/d"));
    seed.settings.setValue(QString(keys::bt::MaxConnectionsPerTorrent), 2);
    const QString id = slowSwarm(QStringLiteral("wt-limit"), tracker, seed, {&g1, &g2, &g3}, 4 * 1024 * 1024, 32 * 1024);
    QVERIFY(!id.isEmpty());
    int most = 0, seenAtGets = 0;
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 30000) {
        QTest::qWait(100);
        most = qMax(most, webRtcPeers(seed.snap(id)));
        seenAtGets = qMax(seenAtGets, webRtcPeers(g1.snap(id)) + webRtcPeers(g2.snap(id)) + webRtcPeers(g3.snap(id)));
    }
    qInfo() << "most WebRTC peers at the seed" << most << "offers" << tracker.offerSdps.size() << "answers" << tracker.answerSdps.size();
    QVERIFY(seenAtGets > 0);   // WebRTC worked in this swarm
    QVERIFY(most >= 1);
    QVERIFY2(most <= 2, qPrintable(QStringLiteral("%1 WebRTC peers at a torrent that may have 2 connections").arg(most)));
}

// Other settings changed while WebRTC peers are connected (here the rate limits; libtorrent passes every settings pack
// through update_listen_interfaces): they stay. A proxy switched on: they end (WebRTC cannot go through a proxy), the
// WebSocket tracker connection too
void TstBtWebtorrent::proxyEndsWebRtcPeers()
{
    WsTracker tracker;
    const QString dir = dataRoot() + QStringLiteral("/wt-proxy-live");
    Node seed(dir + QStringLiteral("/a"), /*limitLan*/ true), get(dir + QStringLiteral("/b"));
    const QString id = slowSwarm(QStringLiteral("wt-proxy-live"), tracker, seed, {&get}, 4 * 1024 * 1024, 32 * 1024);
    QVERIFY(!id.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(webRtcPeers(get.snap(id)) > 0, 60000);
    const int peers = webRtcPeers(get.snap(id));
    get.ctl->setRateLimits(4 * 1024 * 1024, 0);
    seed.ctl->setRateLimits(0, 40 * 1024);
    QTest::qWait(3000);
    QCOMPARE(webRtcPeers(get.snap(id)), peers);
    get.settings.setValue(QString(keys::connection::ProxyType), QStringLiteral("socks5"));
    get.settings.setValue(QString(keys::connection::ProxyHost), QStringLiteral("127.0.0.1"));
    get.settings.setValue(QString(keys::connection::ProxyPort), 1);
    QTRY_COMPARE_WITH_TIMEOUT(webRtcPeers(get.snap(id)), 0, 20000);
    QTRY_COMPARE_WITH_TIMEOUT(webRtcPeers(seed.snap(id)), 0, 20000);
    QTRY_COMPARE_WITH_TIMEOUT(tracker.open, 1, 20000);   // the seed's connection stays
    QTest::qWait(3000);
    QCOMPARE(webRtcPeers(get.snap(id)), 0);
}

// The adapter changed while WebRTC peers are connected: the peers made from the old address end, so does the WebSocket
// tracker connection from it, and an SDP sent after the change names the new address only
void TstBtWebtorrent::adapterChangeEndsWebRtcPeers()
{
    useTestAdapters();
    WsTracker tracker;
    const QString dir = dataRoot() + QStringLiteral("/wt-adapter-live");
    Node seed(dir + QStringLiteral("/a"), /*limitLan*/ true), get(dir + QStringLiteral("/b"));
    m_beforeStart = [&seed](Node &n) {
        if (&n == &seed) n.settings.setValue(QString(keys::connection::BindInterface), QStringLiteral("test-adapter"));
    };
    const QString id = slowSwarm(QStringLiteral("wt-adapter-live"), tracker, seed, {&get}, 4 * 1024 * 1024, 32 * 1024);
    m_beforeStart = {};
    QVERIFY(!id.isEmpty());
    const auto atTwo = [&] {
        for (const TransferSource &s : get.snap(id).sources)
            if (s.connection == QLatin1String("WebRTC") && s.user.address.startsWith(QLatin1String("127.0.0.2:"))) return true;
        return false;
    };
    const bool connected = QTest::qWaitFor([&] { return webRtcPeers(get.snap(id)) > 0; }, 60000);
    QStringList peers;
    for (const TransferSource &p : get.snap(id).sources) peers << p.connection + QLatin1Char(' ') + p.user.address;
    qInfo() << "the downloader's peers" << peers << "offers" << tracker.offerSdps.size() << "answers" << tracker.answerSdps.size();
    QVERIFY(connected);
    QVERIFY(atTwo());
    const int sdps = int(tracker.offerSdps.size() + tracker.answerSdps.size());
    seed.settings.setValue(QString(keys::connection::BindInterface), QStringLiteral("test-adapter3"));
    QTRY_VERIFY_WITH_TIMEOUT(!atTwo(), 20000);
    QTRY_COMPARE_WITH_TIMEOUT(tracker.open, 1, 20000);   // the seed's connection from 127.0.0.2 closed
    QTest::qWait(3000);
    QVERIFY(!atTwo());
    for (const QString &sdp : (tracker.offerSdps + tracker.answerSdps).mid(sdps))
        QVERIFY2(!sdp.contains(QStringLiteral(" 127.0.0.2 ")), qPrintable(sdp));
}

// WebRTC peers of one torrent from one address (several connections per address allowed, as in the other rows) come
// and go while others stay. libtorrent's peer_list::erase_peer took any entry of the same address and port, and every
// WebRTC peer has port 0: one peer's end freed another one's entry while it was in use, a newcomer got that memory, and
// the seed crashed later in the peer allocator (upstream bug, fixed in the bind patch)
void TstBtWebtorrent::twoPeersOneAddressNoCrash()
{
    WsTracker tracker;
    const QString dir = dataRoot() + QStringLiteral("/wt-twopeers");
    Node seed(dir + QStringLiteral("/a"), /*limitLan*/ true), g1(dir + QStringLiteral("/b")), g2(dir + QStringLiteral("/c"));
    const QString id = slowSwarm(QStringLiteral("wt-twopeers"), tracker, seed, {&g1, &g2}, 4 * 1024 * 1024, 32 * 1024);
    QVERIFY(!id.isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(webRtcPeers(seed.snap(id)) >= 2, 60000);
    const QByteArray torrent = torrentWith(dataRoot() + QStringLiteral("/wt-twopeers/seed/Sample Show - Episode 12.bin"), {tracker.url()});
    for (int round = 0; round < 3; ++round) {
        g1.destroy();   // one goes, the other stays
        QTest::qWait(2000);
        g1.profile = dir + QStringLiteral("/b%1").arg(round);   // a newcomer
        g1.create();
        QVERIFY(g1.start());
        QString err;
        QCOMPARE(g1.be->addTorrent(QString(), torrent, dir + QStringLiteral("/got-new%1").arg(round), false, {}, &err), id);
        QTRY_VERIFY_WITH_TIMEOUT(webRtcPeers(g1.snap(id)) > 0, 60000);
        g2.destroy();   // and now the one that stayed goes, the newcomer stays
        QTest::qWait(2000);
        g2.profile = dir + QStringLiteral("/c%1").arg(round);
        g2.create();
        QVERIFY(g2.start());
        QCOMPARE(g2.be->addTorrent(QString(), torrent, dir + QStringLiteral("/got-new2-%1").arg(round), false, {}, &err), id);
        QTRY_VERIFY_WITH_TIMEOUT(webRtcPeers(g2.snap(id)) > 0, 60000);
    }
    g1.destroy();
    g2.destroy();
    QTest::qWait(3000);
    QCOMPARE(webRtcPeers(seed.snap(id)), 0);
    seed.be->removeTorrent(id, false);   // the seed's peer list goes as a whole
    QTRY_VERIFY_WITH_TIMEOUT(!seed.be->torrents().contains(id), 20000);
    // [wt-617 r4] and the seed's session ends soon (it took 10 s: the WebSocket keepalive was armed again after the
    // tracker connection had closed)
    QElapsedTimer t;
    t.start();
    seed.destroy();
    qInfo() << "the seed ended in" << t.elapsed() << "ms";
    QVERIFY2(t.elapsed() < 2500, qPrintable(QString::number(t.elapsed())));
}

// ------------------------------------------------------------------------------------------------ [rev2-wt-617]
// filter_remote_sdp must keep no a=candidate line whose node libdatachannel then reads as a NAME: it would be looked up
// with the system's resolver in a thread of its own (PeerConnection::processRemoteCandidate). The filter splits fields
// on ' ' only; libdatachannel reads them with std::istringstream (a tab, \v, \f separate too). And boost's make_address
// takes "1::1%anything" (a scope after a non-link-local address is ignored), which getaddrinfo(AI_NUMERICHOST) refuses
void TstBtWebtorrent::remoteSdpFilterAsLibdatachannelReads()
{
    namespace la = lt::aux;
    const std::string head = "v=0\r\no=- 1 0 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0\r\n"
                             "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\nc=IN IP4 0.0.0.0\r\na=mid:0\r\n"
                             "a=ice-ufrag:abcd\r\na=ice-pwd:abcdefghijklmnopqrstuv\r\n";
    const std::vector<std::string> hostile = {
        "a=candidate:1\t1\tUDP\t2122317823 tab-canary.invalid 9 typ 127.0.0.1",   // the address is the "type"
        "a=candidate:2 1 UDP 2122317823 1::1%zone-canary.invalid 9 typ host",    // a scope that is a name
        "a=candidate:3 1 UDP 2122317823 fe80::1%zone-canary2.invalid 9 typ host",
    };
    la::webrtc_bind any;   // no adapter chosen, IPv6 on
    la::webrtc_bind v4;
    v4.restricted = true;
    v4.addr = lt::make_address("127.0.0.1");
    QStringList names;
    for (const auto &bind : {any, v4}) {
        std::string sdp = head;
        for (const auto &l : hostile) sdp += l + "\r\n";
        const std::string out = la::filter_remote_sdp(sdp, bind);
        std::istringstream lines(out);
        for (std::string l; std::getline(lines, l);) {
            if (l.rfind("a=candidate:", 0) != 0) continue;
            std::string node;
            if (!numericAsLibdatachannelReadsIt(l, &node)) names << QString::fromStdString(node) + (bind.addr ? QStringLiteral(" (IPv4 bind)") : QStringLiteral(" (any)"));
        }
    }
    // what else passes (informational): loopback, broadcast, port 0, IPv4-mapped, link-local, many candidates
    {
        std::string sdp = head;
        for (const char *a : {"127.0.0.1 1", "255.255.255.255 9", "192.0.2.9 0", "::ffff:192.0.2.9 9", "fe80::1 9", "169.254.1.1 9"})
            sdp += std::string("a=candidate:9 1 UDP 1 ") + a + " typ host\r\n";
        for (int i = 0; i < 20; ++i) sdp += "a=candidate:" + std::to_string(10 + i) + " 1 UDP 1 192.0.2." + std::to_string(10 + i) + " 9 typ host\r\n";
        const std::string out = la::filter_remote_sdp(sdp, any);
        int kept = 0;
        QStringList specials;
        std::istringstream lines(out);
        for (std::string l; std::getline(lines, l);)
            if (l.rfind("a=candidate:", 0) == 0) {
                ++kept;
                if (l.rfind("a=candidate:9 ", 0) == 0) specials << QString::fromStdString(l).trimmed();
            }
        qInfo() << "kept of 26:" << kept << "of them" << specials;
        QVERIFY(kept <= 16);
    }
    QVERIFY2(names.isEmpty(), qPrintable(QStringLiteral("kept, and libdatachannel would look up: ") + names.join(QStringLiteral(", "))));
}

// The same end to end: a peer's offer with a candidate whose fields are separated by tabs gets through the filter, and
// libdatachannel looks its name up (the system's DNS for a name the peer chose; NAME.local over mDNS)
void TstBtWebtorrent::tabbedCandidateNotLookedUp()
{
    WsTracker tracker;
    Node n(dataRoot() + QStringLiteral("/wt-rev2-tab/a"));
    QString ih, sdp;
    const QString id = announced(QStringLiteral("wt-rev2-tab"), tracker, n, &ih, &sdp);
    QVERIFY(!id.isEmpty());
    QVERIFY(!ih.isEmpty());
    QStringList out;
    bool put = false;
    for (const QString &line : sdp.split(QStringLiteral("\r\n"))) {
        out << line;
        if (!put && line.startsWith(QLatin1String("a=candidate:"))) {
            out << QStringLiteral("a=candidate:7\t1\tUDP\t2122317823 tab-canary.invalid 9 typ 127.0.0.1")
                << QStringLiteral("a=candidate:8\t1\tUDP\t2122317822 0b1c7e9a-3c2f-4d1e-9a5b-tabbed.local 9 typ 127.0.0.1")
                // [rev3-wt-617] the scope forms too (the filter drops them before libdatachannel)
                << QStringLiteral("a=candidate:9 1 UDP 2122317821 1::1%zone-e2e.invalid 9 typ host")
                << QStringLiteral("a=candidate:10 1 UDP 2122317820 fe80::1%zone-e2e2.invalid 9 typ host");
            put = true;
        }
    }
    const int names = namesNow(), numeric = numericNamesNow();
    WsClient peer;
    QVERIFY(peer.open(tracker.serverPort()));
    peer.offer(ih, out.join(QStringLiteral("\r\n")));
    QTest::qWait(4000);
    qInfo() << "names looked up for the peer's offer:" << namesLookedUp(names) << "answers" << tracker.answerSdps.size()
            << "| names that reached libdatachannel (tried as an address only)" << numericNamesSince(numeric);
    QVERIFY(!tracker.answerSdps.isEmpty());   // the offer was taken
    QCOMPARE(namesLookedUp(names), QStringList());
}

// 200 offers from one peer through the tracker, whose candidate (an address of the loopback) never answers: ICE never
// completes. Threads, sockets and memory while they come and after webtorrent_connection_timeout (120 s) has passed
void TstBtWebtorrent::hostileOffersLeaveNothing()
{
    WsTracker tracker;
    Node n(dataRoot() + QStringLiteral("/wt-rev2-flood/a"));
    QString ih, sdp;
    const QString id = announced(QStringLiteral("wt-rev2-flood"), tracker, n, &ih, &sdp);
    QVERIFY(!id.isEmpty());
    Canary silent;   // takes the ICE checks and answers none
    const QString offerSdp = withCandidates(sdp, 1, [&](int) { return QStringLiteral("127.0.0.1"); })
                                 .replace(QStringLiteral(" 127.0.0.1 9 typ"), QStringLiteral(" 127.0.0.1 %1 typ").arg(silent.sock.localPort()));
    QTest::qWait(3000);
    const int threads0 = threadCount(), socks0 = int(ownSockets().size()), rss0 = rssKiB();
    const int answers0 = int(tracker.answerSdps.size());
    WsClient peer;
    QVERIFY(peer.open(tracker.serverPort()));
    int threadsMost = threads0, socksMost = socks0;
    QList<QPair<int, int>> answersAt;   // (seconds, answers)
    QElapsedTimer t;
    t.start();
    for (int i = 0; i < 200; ++i) {
        peer.offer(ih, offerSdp, QStringLiteral("hostile-offer-%1").arg(i, 6, 10, QLatin1Char('0')));
        QTest::qWait(100);
        threadsMost = qMax(threadsMost, threadCount());
        socksMost = qMax(socksMost, int(ownSockets().size()));
    }
    while (t.elapsed() < 170000) {
        QTest::qWait(1000);
        threadsMost = qMax(threadsMost, threadCount());
        socksMost = qMax(socksMost, int(ownSockets().size()));
        if (t.elapsed() / 1000 % 10 == 0) answersAt << qMakePair(int(t.elapsed() / 1000), int(tracker.answerSdps.size()) - answers0);
    }
    const int threads1 = threadCount(), socks1 = int(ownSockets().size()), rss1 = rssKiB();
    QStringList at;
    for (const auto &a : answersAt) at << QStringLiteral("%1s:%2").arg(a.first).arg(a.second);
    qInfo() << "threads" << threads0 << "most" << threadsMost << "after" << threads1 << "| sockets" << socks0 << "most" << socksMost
            << "after" << socks1 << "| RSS KiB" << rss0 << "after" << rss1 << "| ICE checks at the silent socket" << silent.got.size();
    qInfo().noquote() << "offers answered (of 200) by time:" << at.join(QLatin1Char(' '));
    // [rev3-wt-617] the session's places for setups came back (what is left is this node's own offers, at most ten for
    // its one torrent)
    const int pendingAfter = lt::aux::rtc_pending_setups();
    qInfo() << "setups pending in the session after the timeout:" << pendingAfter;
    QVERIFY(pendingAfter <= 10);
    // the ten places for offers being set up are free again: 20 more offers, ten answered
    const int answers1 = int(tracker.answerSdps.size());
    for (int i = 200; i < 220; ++i) {
        peer.offer(ih, offerSdp, QStringLiteral("hostile-offer-%1").arg(i, 6, 10, QLatin1Char('0')));
        QTest::qWait(100);
    }
    QTest::qWait(5000);
    qInfo() << "answered of 20 more after the timeout:" << int(tracker.answerSdps.size()) - answers1;
    QVERIFY(int(tracker.answerSdps.size()) > answers1);
    QVERIFY(threads1 <= threads0 + 4);
    QVERIFY(socks1 <= socks0 + 2);
    QVERIFY(threadsMost - threads0 < 60);
}

// ------------------------------------------------------------------------------------------------ [wt-617 r3]
// filter_remote_sdp writes every candidate line it keeps anew from the fields it read (as libdatachannel reads them), and
// drops a line with a control character (\v, \f, a \r inside it, a tab), one too long, an address with a scope id, a port
// outside 1..65535, and addresses nobody can be reached at (unspecified, multicast, broadcast, IPv4-mapped), loopback and
// link-local ones unless WebRTC is bound to an address of that kind
void TstBtWebtorrent::remoteSdpFilterRebuildsLines()
{
    namespace la = lt::aux;
    const std::string head = "v=0\r\no=- 1 0 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE 0\r\n"
                             "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\nc=IN IP4 0.0.0.0\r\na=mid:0\r\n"
                             "a=ice-ufrag:abcd\r\na=ice-pwd:abcdefghijklmnopqrstuv\r\n";
    la::webrtc_bind any;   // no adapter chosen, IPv6 on
    la::webrtc_bind v4any;
    v4any.addr = lt::make_address("0.0.0.0");   // no adapter chosen, IPv6 off
    la::webrtc_bind lo;
    lo.restricted = true;
    lo.addr = lt::make_address("127.0.0.1");
    la::webrtc_bind doc;
    doc.restricted = true;
    doc.addr = lt::make_address("192.0.2.1");
    // the candidate lines kept of one line `l` (plus "\r\n")
    auto kept = [&](const std::string &l, const la::webrtc_bind &b) {
        const std::string out = la::filter_remote_sdp(head + l + "\r\n", b);
        QStringList lines;
        std::istringstream in(out);
        for (std::string x; std::getline(in, x);)
            if (x.rfind("a=candidate", 0) == 0) lines << QString::fromStdString(x);
        return lines;
    };
    const std::string ok = "a=candidate:5 1 UDP 2122317823 192.0.2.9 50000 typ host";
    QCOMPARE(kept(ok, any), QStringList{QString::fromStdString(ok) + QLatin1Char('\r')});
    // the line as it is written again: the fields alone, numbers written plainly, nothing after the type
    QCOMPARE(kept("a=candidate:5 001 udp 2122317823   192.0.2.9 05000 typ srflx raddr 0.0.0.0 rport 0 generation 0 network-id 1", any),
             QStringList{QStringLiteral("a=candidate:5 1 UDP 2122317823 192.0.2.9 5000 typ srflx\r")});
    QCOMPARE(kept("a=candidate:6 1 UDP 2122317823 2001:DB8:0:0::9 50000 typ host", any),
             QStringList{QStringLiteral("a=candidate:6 1 UDP 2122317823 2001:db8::9 50000 typ host\r")});
    // the head goes on as it came
    QVERIFY(la::filter_remote_sdp(head, any) == head);
    const std::vector<std::pair<const char *, std::string>> dropped = {
        {"\\v inside", "a=candidate:5 1 UDP 2122317823\v192.0.2.9 50000 typ host"},
        {"\\f inside", "a=candidate:5 1 UDP 2122317823\f192.0.2.9 50000 typ host"},
        {"\\r inside", "a=candidate:5 1 UDP 2122317823 192.0.2.9 50000 typ host\ra=candidate:6 1 UDP 1 192.0.2.8 9 typ host"},
        {"\\v at the end", "a=candidate:5 1 UDP 2122317823 192.0.2.9 50000 typ host\v"},
        {"a tab", "a=candidate:5\t1\tUDP\t2122317823 192.0.2.9 50000 typ host"},
        {"a byte outside ASCII", "a=candidate:5 1 UDP 2122317823 192.0.2.9 50000 typ host \xc3\xa9"},
        {"a scope that is a name", "a=candidate:5 1 UDP 2122317823 1::1%zone-canary.invalid 50000 typ host"},
        {"a link-local scope", "a=candidate:5 1 UDP 2122317823 fe80::1%zone-canary2.invalid 50000 typ host"},
        {"a numeric scope", "a=candidate:5 1 UDP 2122317823 2001:db8::9%1 50000 typ host"},
        {"a name", "a=candidate:5 1 UDP 2122317823 name-canary.invalid 50000 typ host"},
        {"a .local name", "a=candidate:5 1 UDP 2122317823 4f1d2c3b-sample.local 50000 typ host"},
        {"too long", ok + " generation 0" + std::string(260, 'x')},
        {"port 0", "a=candidate:5 1 UDP 2122317823 192.0.2.9 0 typ host"},
        {"port 65536", "a=candidate:5 1 UDP 2122317823 192.0.2.9 65536 typ host"},
        {"port a name", "a=candidate:5 1 UDP 2122317823 192.0.2.9 http typ host"},
        {"port negative", "a=candidate:5 1 UDP 2122317823 192.0.2.9 -9 typ host"},
        {"TCP", "a=candidate:5 1 TCP 2122317823 192.0.2.9 50000 typ host tcptype passive"},
        {"no typ", "a=candidate:5 1 UDP 2122317823 192.0.2.9 50000 host"},
        {"another type", "a=candidate:5 1 UDP 2122317823 192.0.2.9 50000 typ 127.0.0.1"},
        {"a foundation with a dot", "a=candidate:5.x 1 UDP 2122317823 192.0.2.9 50000 typ host"},
        {"priority too big", "a=candidate:5 1 UDP 4294967296 192.0.2.9 50000 typ host"},
        {"unspecified", "a=candidate:5 1 UDP 1 0.0.0.0 50000 typ host"},
        {"unspecified v6", "a=candidate:5 1 UDP 1 :: 50000 typ host"},
        {"broadcast", "a=candidate:5 1 UDP 1 255.255.255.255 50000 typ host"},
        {"multicast", "a=candidate:5 1 UDP 1 224.0.0.251 50000 typ host"},
        {"multicast v6", "a=candidate:5 1 UDP 1 ff02::fb 50000 typ host"},
        {"IPv4-mapped", "a=candidate:5 1 UDP 1 ::ffff:192.0.2.9 50000 typ host"},
        {"loopback", "a=candidate:5 1 UDP 1 127.0.0.1 50000 typ host"},
        {"loopback v6", "a=candidate:5 1 UDP 1 ::1 50000 typ host"},
        {"link-local", "a=candidate:5 1 UDP 1 169.254.1.1 50000 typ host"},
        {"link-local v6", "a=candidate:5 1 UDP 1 fe80::1 50000 typ host"},
    };
    for (const auto &d : dropped)
        for (const auto &b : {any, v4any, doc})
            QVERIFY2(kept(d.second, b).isEmpty(), d.first);
    // bound to the loopback (as the test nodes are), the loopback is taken, IPv4 alone; bound to 0.0.0.0, IPv4 alone
    QCOMPARE(kept("a=candidate:5 1 UDP 1 127.0.0.1 50000 typ host", lo).size(), 1);
    QCOMPARE(kept("a=candidate:5 1 UDP 1 127.0.0.2 50000 typ host", lo).size(), 1);
    QCOMPARE(kept("a=candidate:5 1 UDP 1 169.254.1.1 50000 typ host", lo).size(), 0);
    QCOMPARE(kept("a=candidate:5 1 UDP 1 2001:db8::9 50000 typ host", lo).size(), 0);
    QCOMPARE(kept("a=candidate:5 1 UDP 1 2001:db8::9 50000 typ host", v4any).size(), 0);
    QCOMPARE(kept("a=candidate:5 1 UDP 1 192.0.2.9 1 typ host", v4any).size(), 1);
    QCOMPARE(kept("a=candidate:5 1 UDP 1 192.0.2.9 65535 typ host", doc).size(), 1);
    // at most 16 candidates
    std::string many;
    for (int i = 0; i < 20; ++i) many += "a=candidate:" + std::to_string(10 + i) + " 1 UDP 1 192.0.2." + std::to_string(10 + i) + " 9 typ host\r\n";
    QCOMPARE(kept(many, any).size(), 16);
    // every line kept is one libdatachannel reads as an address
    for (const auto &b : {any, v4any, lo, doc}) {
        std::string sdp = head + many;
        for (const auto &d : dropped) sdp += d.second + "\r\n";
        std::istringstream in(la::filter_remote_sdp(sdp, b));
        for (std::string l; std::getline(in, l);) {
            if (l.rfind("a=candidate", 0) != 0) continue;
            std::string node;
            QVERIFY2(numericAsLibdatachannelReadsIt(l, &node), node.c_str());
            QVERIFY2(l.size() < 120, l.c_str());
        }
    }
}

// Four torrents on one tracker that passes our offers to nobody who answers and sends many offers of its own, none
// of which ever connects: the session sets up at most 32 WebRTC connections at a time (24 of ours, 24 of the peers', 32
// together), whatever the number of torrents; the rest of the offers is not answered and fewer offers of ours are made
void TstBtWebtorrent::pendingSetupsCappedPerSession()
{
    WsTracker tracker;
    const QString dir = freshDir(QStringLiteral("wt-r3-cap"));
    Node n(dir + QStringLiteral("/a"));
    n.settings.setValue(QString(keys::bt::Webtorrent), true);
    n.create();
    QVERIFY(n.start());
    QCOMPARE(lt::aux::rtc_pending_setups(), 0);
    QStringList ids;
    for (int i = 0; i < 4; ++i) {
        const QString file = dir + QStringLiteral("/seed%1/Sample Show - Episode %2.bin").arg(i).arg(20 + i);
        makeFile(file, 100000, quint32(60 + i));
        QString err;
        const QString id = n.be->addTorrent(QString(), torrentWith(file, {tracker.url()}), dir + QStringLiteral("/got%1").arg(i), false, {}, &err);
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        ids << id;
    }
    // every torrent announced (with as many offers as it could make)
    QSet<QString> hashes;
    QVERIFY(QTest::qWaitFor([&] {
        hashes.clear();
        for (const QJsonObject &m : tracker.messages)
            if (m.value(QStringLiteral("action")).toString() == QLatin1String("announce") && m.contains(QStringLiteral("info_hash")))
                hashes.insert(m.value(QStringLiteral("info_hash")).toString());
        return hashes.size() == 4;
    }, 60000));
    QTest::qWait(3000);
    const int ours = int(tracker.offerSdps.size());
    int most = lt::aux::rtc_pending_setups();
    qInfo() << "offers of ours with 4 torrents:" << ours << "setups pending" << most;
    QVERIFY(ours <= lt::aux::RTC_MAX_PENDING_ONE_WAY);
    QVERIFY(ours >= 10);
    // the hostile peer: 15 offers for each torrent, their candidate a socket that answers no ICE check
    Canary silent;
    QString sdp = tracker.offerSdps.first();
    const QString offerSdp = withCandidates(sdp, 1, [&](int) { return QStringLiteral("127.0.0.1"); })
                                 .replace(QStringLiteral(" 127.0.0.1 9 typ"), QStringLiteral(" 127.0.0.1 %1 typ").arg(silent.sock.localPort()));
    const int answers0 = int(tracker.answerSdps.size());
    WsClient peer;
    QVERIFY(peer.open(tracker.serverPort()));
    int k = 0;
    for (const QString &ih : hashes)
        for (int i = 0; i < 15; ++i) {
            peer.offer(ih, offerSdp, QStringLiteral("cap-offer-%1").arg(k++, 10, 10, QLatin1Char('0')));   // 20 characters, as an offer id is
            QTest::qWait(50);
            most = qMax(most, lt::aux::rtc_pending_setups());
        }
    for (int i = 0; i < 10; ++i) {
        QTest::qWait(500);
        most = qMax(most, lt::aux::rtc_pending_setups());
    }
    const int answered = int(tracker.answerSdps.size()) - answers0;
    qInfo() << "offers of the peer: 60, answered" << answered << "| setups pending at most" << most << "now" << lt::aux::rtc_pending_setups()
            << "| UDP sockets" << udpPorts().size();
    QVERIFY(most <= lt::aux::RTC_MAX_PENDING);
    QVERIFY(answered > 0);
    QVERIFY(answered <= lt::aux::RTC_MAX_PENDING - ours);
    QVERIFY(answered <= lt::aux::RTC_MAX_PENDING_ONE_WAY);
    QVERIFY(udpPorts().size() <= lt::aux::RTC_MAX_PENDING + 4);
    // the places are given back with the torrents
    for (const QString &id : ids) n.be->removeTorrent(id, false);
    QTRY_COMPARE_WITH_TIMEOUT(lt::aux::rtc_pending_setups(), 0, 20000);
}

// The session ends soon while a WebSocket tracker connection is open and the tracker does not answer the close (the
// test tracker runs in this thread, which waits for the session's end), and while one is still being opened (a
// tracker that takes the TCP connection and never answers the handshake). Each took 5 s before (10 s together)
void TstBtWebtorrent::sessionEndsSoonWithWsTracker()
{
    qint64 open = 0, opening = 0;
    {
        WsTracker tracker;
        Node n(dataRoot() + QStringLiteral("/wt-r3-end/a"));
        QString ih, sdp;
        QVERIFY(!announced(QStringLiteral("wt-r3-end"), tracker, n, &ih, &sdp).isEmpty());
        QCOMPARE(tracker.open, 1);
        QElapsedTimer t;
        t.start();
        n.destroy();
        open = t.elapsed();
    }
    {
        QTcpServer mute;   // takes connections, says nothing
        QVERIFY(mute.listen(QHostAddress::LocalHost));
        const QString dir = freshDir(QStringLiteral("wt-r3-end2"));
        const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 30.bin");
        makeFile(file, 100000, 70);
        Node n(dir + QStringLiteral("/a"));
        n.settings.setValue(QString(keys::bt::Webtorrent), true);
        n.create();
        QVERIFY(n.start());
        QString err;
        const QString url = QStringLiteral("ws://127.0.0.1:%1/announce").arg(mute.serverPort());
        QVERIFY(!n.be->addTorrent(QString(), torrentWith(file, {url}), dir + QStringLiteral("/got"), false, {}, &err).isEmpty());
        QVERIFY(mute.waitForNewConnection(30000));
        QTest::qWait(300);   // the handshake is sent and waits
        QElapsedTimer t;
        t.start();
        n.destroy();
        opening = t.elapsed();
    }
    qInfo() << "session ended in" << open << "ms with a tracker connection open," << opening << "ms with one being opened";
    QVERIFY2(open < 2500, qPrintable(QString::number(open)));
    QVERIFY2(opening < 2500, qPrintable(QString::number(opening)));
}

// ------------------------------------------------------------------------------------------------ [wt-617 r3b]
// One peer per address: a second WebTorrent user behind the same address (the same router) who claims the greatest
// tracker peer id does not take the place of the first one. The seed's offers reach nobody, so the first user's
// connection is the one that user made, which loses to the greatest id under the rule for two connections between the
// same two ends; the newcomer is no such second connection (another tracker peer id) and is refused
void TstBtWebtorrent::sameAddressGreatestIdEvictsNobody()
{
    WsTracker tracker;
    const QString least(20, QChar(1)), greatest(20, QChar(0xff));
    tracker.pidAs = [&](int nth) { return nth == 1 ? least : nth == 2 ? greatest : QString(); };
    tracker.silent = {0};
    const QString dir = dataRoot() + QStringLiteral("/wt-r3b-nat");
    Node seed(dir + QStringLiteral("/a"), /*limitLan*/ true), g1(dir + QStringLiteral("/b")), g2(dir + QStringLiteral("/c"));
    m_beforeStart = [](Node &n) { n.settings.setValue(QStringLiteral("bt/allowMultipleConnectionsPerIp"), false); };
    const QString id = slowSwarm(QStringLiteral("wt-r3b-nat"), tracker, seed, {}, 4 * 1024 * 1024, 32 * 1024);
    QVERIFY(!id.isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return !tracker.messages.isEmpty(); }, 30000));   // the seed is the first
    for (Node *g : {&g1, &g2}) {
        g->settings.setValue(QString(keys::bt::Webtorrent), true);
        g->create();
        m_beforeStart(*g);
        QVERIFY(g->start());
    }
    m_beforeStart = {};
    const QByteArray torrent = torrentWith(dataRoot() + QStringLiteral("/wt-r3b-nat/seed/Sample Show - Episode 12.bin"), {tracker.url()});
    QString err;
    QCOMPARE(g1.be->addTorrent(QString(), torrent, dir + QStringLiteral("/got1"), false, {}, &err), id);
    QTRY_VERIFY_WITH_TIMEOUT(webRtcPeers(g1.snap(id)) >= 1 && g1.haveCount(id) > 0, 60000);
    QCOMPARE(g2.be->addTorrent(QString(), torrent, dir + QStringLiteral("/got2"), false, {}, &err), id);
    QTRY_VERIFY_WITH_TIMEOUT(answersTo(tracker, greatest) > 0, 60000);   // the seed answered the newcomer
    QTest::qWait(8000);
    const int have = g1.haveCount(id);
    qInfo() << "first user: WebRTC peers" << webRtcPeers(g1.snap(id)) << "pieces" << have << "| seed: WebRTC peers"
            << webRtcPeers(seed.snap(id)) << "| answers to the newcomer" << answersTo(tracker, greatest);
    QCOMPARE(webRtcPeers(seed.snap(id)), 1);
    QTRY_VERIFY_WITH_TIMEOUT(g1.haveCount(id) > have + 2, 30000);   // and it goes on getting the file from the seed
}

// The same BitTorrent peer id from another address: a peer copies the peer id of a peer connected to the seed over
// WebRTC (a WebTorrent tracker shows it to the whole swarm) and claims the greatest tracker peer id. It is closed
// as a duplicate, the first peer stays and goes on downloading. Both are plain libtorrent sessions (their peer id can
// be set), the first at 127.0.0.1, the copy at 127.0.0.2
void TstBtWebtorrent::copiedPeerIdFromElsewhereRefused()
{
    WsTracker tracker;
    const QString least(20, QChar(1)), greatest(20, QChar(0xff));
    tracker.pidAs = [&](int nth) { return nth == 1 ? least : nth == 2 ? greatest : QString(); };
    tracker.silent = {0};
    const QString dir = dataRoot() + QStringLiteral("/wt-r3b-pid");
    Node seed(dir + QStringLiteral("/a"), /*limitLan*/ true);
    const QString id = slowSwarm(QStringLiteral("wt-r3b-pid"), tracker, seed, {}, 4 * 1024 * 1024, 32 * 1024);
    QVERIFY(!id.isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return !tracker.messages.isEmpty(); }, 30000));
    const QByteArray torrent = torrentWith(dataRoot() + QStringLiteral("/wt-r3b-pid/seed/Sample Show - Episode 12.bin"), {tracker.url()});
    const std::string copied = "-XX0001-samplepeer01";   // 20 bytes: the whole peer id
    PlainPeer first(QStringLiteral("127.0.0.1"));
    QVERIFY(first.add(torrent, dir + QStringLiteral("/got1")));
    first.usePeerId(copied);
    QTRY_VERIFY_WITH_TIMEOUT(first.peers() >= 1 && first.got() > 0, 60000);
    PlainPeer copy(QStringLiteral("127.0.0.2"));
    QVERIFY(copy.add(torrent, dir + QStringLiteral("/got2")));
    copy.usePeerId(copied);
    QTRY_VERIFY_WITH_TIMEOUT(answersTo(tracker, greatest) > 0, 60000);   // the seed answered the copy
    QTest::qWait(8000);
    const std::int64_t got = first.got();
    qInfo() << "first peer: peers" << first.peers() << "bytes" << got << "| the copy: peers" << copy.peers() << "bytes"
            << copy.got() << "| seed: WebRTC peers" << webRtcPeers(seed.snap(id));
    QCOMPARE(webRtcPeers(seed.snap(id)), 1);
    QTRY_VERIFY_WITH_TIMEOUT(first.got() > got + 64 * 1024, 30000);   // the first peer goes on downloading
}

// ------------------------------------------------------------------------------------------------ [rev3-wt-617]
// Every form of a remote SDP that could carry a name or an address the filter did not pass, end to end through the
// tracker (the node is bound to 127.0.0.1, so loopback candidates are taken): names behind a tab, \v or \f, a scope id,
// "a=Candidate", "a=candidate :", a bracketed IPv6 address, a name as raddr, in the c= line, in a=remote-candidates and
// a=rtcp; numbers too big for their field (to a socket that notes ICE checks); 20 good candidates to 20 sockets with
// a=end-of-candidates after the tenth. Nothing is looked up, no name even reaches libdatachannel (both lines), at most
// 16 candidates get ICE checks, none of the oversized ones
void TstBtWebtorrent::hostileSdpFormsReachNoResolver()
{
    WsTracker tracker;
    Node n(dataRoot() + QStringLiteral("/wt-rev3-forms/a"));
    QString ih, sdp;
    const QString id = announced(QStringLiteral("wt-rev3-forms"), tracker, n, &ih, &sdp);
    QVERIFY(!id.isEmpty());
    std::vector<std::unique_ptr<Canary>> good, bad;
    for (int i = 0; i < 20; ++i) good.push_back(std::make_unique<Canary>());
    for (int i = 0; i < 3; ++i) bad.push_back(std::make_unique<Canary>());
    QStringList hostile = {
        QStringLiteral("a=candidate:1\t1\tUDP\t2122317823 tab3.invalid 9 typ 127.0.0.1"),
        QStringLiteral("a=candidate:2\v1 UDP 2122317823 vt3.invalid 9 typ host"),
        QStringLiteral("a=candidate:3 1\fUDP 2122317823 ff3.invalid 9 typ host"),
        QStringLiteral("a=candidate:4 1 UDP 2122317823 1::1%zone3.invalid 9 typ host"),
        QStringLiteral("a=candidate:5 1 UDP 2122317823 fe80::1%zone3b.invalid 9 typ host"),
        QStringLiteral("a=Candidate:6 1 UDP 2122317823 upper3.invalid 9 typ host"),
        QStringLiteral("a=candidate :7 1 UDP 2122317823 spacecolon3.invalid 9 typ host"),
        QStringLiteral("a=candidate:8 1 UDP 2122317823 [2001:db8::5] 9 typ host"),
        QStringLiteral("a=candidate:9 1 UDP 2122317823 192.0.2.7 9 typ srflx raddr raddr3.invalid rport 9"),
        QStringLiteral("a=candidate:10 1 UDP 99999999999 127.0.0.1 %1 typ host").arg(bad[0]->sock.localPort()),
        QStringLiteral("a=candidate:11 0 UDP 2122317823 127.0.0.1 %1 typ host").arg(bad[1]->sock.localPort()),
        QStringLiteral("a=candidate:12 1 UDP 2122317823 127.0.0.1 0%1 typ host").arg(bad[2]->sock.localPort() + 100000),
        QStringLiteral("a=remote-candidates:1 remotecand3.invalid 9"),
        QStringLiteral("a=rtcp:9 IN IP4 rtcp3.invalid"),
    };
    for (int i = 0; i < 20; ++i) {
        hostile << QStringLiteral("a=candidate:%1 1 udp %2 127.0.0.1 %3 typ host generation 0").arg(100 + i).arg(2122317823 - i).arg(good[i]->sock.localPort());
        if (i == 9) hostile << QStringLiteral("a=end-of-candidates");
    }
    QStringList out;
    bool put = false;
    for (const QString &line : sdp.split(QStringLiteral("\r\n"))) {
        if (line.startsWith(QLatin1String("a=candidate:")) || line.startsWith(QLatin1String("a=end-of-candidates"))) {
            if (!put) out << hostile;
            put = true;
            continue;
        }
        out << (line.startsWith(QLatin1String("c=")) ? QStringLiteral("c=IN IP4 cline3.invalid") : line);
    }
    const int names = namesNow(), numeric = numericNamesNow();
    WsClient peer;
    QVERIFY(peer.open(tracker.serverPort()));
    peer.offer(ih, out.join(QStringLiteral("\r\n")));
    QTest::qWait(8000);
    int hit = 0, badHit = 0;
    for (const auto &c : good) hit += c->stunRequest();
    for (const auto &c : bad) badHit += c->stunRequest();
    qInfo() << "answers" << tracker.answerSdps.size() << "| names looked up" << namesLookedUp(names) << "| names that reached libdatachannel"
            << numericNamesSince(numeric) << "| good candidates checked" << hit << "of 20, oversized" << badHit;
    QVERIFY(!tracker.answerSdps.isEmpty());
    QCOMPARE(namesLookedUp(names), QStringList());
    QCOMPARE(numericNamesSince(numeric), QStringList());
    QVERIFY(hit > 0);
    QVERIFY(hit <= 16);
    QCOMPARE(badHit, 0);
}

// WebTorrent switched off (and, second, a proxy set) while the name of a ws tracker is being looked up: the tracker gets
// no connection. websocket_stream::close() of a connection still resolving closes a socket that is not open yet, and
// on_resolve() goes on to connect (and to the WebSocket handshake, then closes)
void TstBtWebtorrent::closedWhileResolvingConnectsNot()
{
#ifndef MX_NAMES_SEEN
    QSKIP("the lookup of a name is slowed down and seen only where getaddrinfo can be replaced (Linux)");
#endif
    QStringList seen;
    for (const bool proxy : {false, true}) {
        WsTracker tracker;
        const QString dir = freshDir(QStringLiteral("wt-rev3-resolve%1").arg(int(proxy)));
        const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 31.bin");
        makeFile(file, 100000, 71);
        Node n(dir + QStringLiteral("/a"));
        n.settings.setValue(QString(keys::bt::Webtorrent), true);
        n.create();
        QVERIFY(n.start());
        const QString host = QStringLiteral("wt%1.slow-lo.invalid").arg(int(proxy));
        const int names = namesNow();
        QString err;
        const QString url = QStringLiteral("ws://%1:%2/announce").arg(host).arg(tracker.serverPort());
        QVERIFY(!n.be->addTorrent(QString(), torrentWith(file, {url}), dir + QStringLiteral("/got"), false, {}, &err).isEmpty());
        QVERIFY(QTest::qWaitFor([&] { return namesLookedUp(names).contains(host); }, 30000));   // the lookup takes 2 s
        if (proxy) {
            n.settings.setValue(QString(keys::connection::ProxyType), QStringLiteral("socks5"));
            n.settings.setValue(QString(keys::connection::ProxyHost), QStringLiteral("127.0.0.1"));
            n.settings.setValue(QString(keys::connection::ProxyPort), 1);
        } else {
            n.settings.setValue(QString(keys::bt::Webtorrent), false);
        }
        QTest::qWait(6000);
        qInfo() << (proxy ? "proxy set" : "switched off") << "while the tracker name was looked up: connections at the tracker"
                << tracker.connectedFrom.size() << "messages" << tracker.messages.size();
        if (!tracker.connectedFrom.isEmpty())
            seen << QStringLiteral("%1: %2 connection(s)").arg(proxy ? QStringLiteral("proxy set") : QStringLiteral("switched off"))
                        .arg(tracker.connectedFrom.size());
    }
    QVERIFY2(seen.isEmpty(), qPrintable(seen.join(QStringLiteral("; "))));
}

// ------------------------------------------------------------------------------------------------ [wt-617 r4]
// A seed whose WebRTC peers have gone (their sessions ended) ends soon: with its torrent still there (the WebSocket
// tracker connection open, closed at the end: 1 s, as the test tracker cannot answer the close), and after the torrent
// was removed ("stopped" sent, the connection closed). No wait for the SCTP of the peers that are gone. (The 10 s end of
// twoPeersOneAddressNoCrash's seed was the WebSocket keepalive armed again after the close: that row measures it)
void TstBtWebtorrent::sessionEndsSoonAfterPeersLeft()
{
    QList<qint64> took;
    for (const bool removed : {false, true}) {
        WsTracker tracker;
        const QString name = QStringLiteral("wt-r4-end%1").arg(int(removed));
        const QString dir = dataRoot() + QLatin1Char('/') + name;
        Node seed(dir + QStringLiteral("/a"), /*limitLan*/ true), g1(dir + QStringLiteral("/b")), g2(dir + QStringLiteral("/c"));
        const QString id = slowSwarm(name, tracker, seed, {&g1, &g2}, 4 * 1024 * 1024, 32 * 1024);
        QVERIFY(!id.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(webRtcPeers(seed.snap(id)) >= 1, 60000);
        g1.destroy();
        g2.destroy();
        if (removed) {
            QTest::qWait(3000);
            seed.be->removeTorrent(id, false);
            QTRY_VERIFY_WITH_TIMEOUT(!seed.be->torrents().contains(id), 20000);
            QTest::qWait(500);
        }
        QElapsedTimer t;
        t.start();
        seed.destroy();
        took << t.elapsed();
    }
    qInfo() << "the seed ended in" << took.value(0) << "ms with its torrent," << took.value(1) << "ms after removing it";
    for (const qint64 ms : took) QVERIFY2(ms < 2500, qPrintable(QString::number(ms)));
}

// ------------------------------------------------------------------------------------------------ [rev4-wt-617]
// The offers of an announce are being made (ICE gathering, slowed here: the STUN server's name takes 2 s to look up and
// the server answers nothing) when WebRTC is switched off, or a proxy is set: the ws tracker gets no connection. The
// control run (nothing changed) shows the connection does come once the offers are made
void TstBtWebtorrent::switchedOffWhileOffersGatherConnectsNot()
{
#ifndef MX_NAMES_SEEN
    QSKIP("the lookup of a name is slowed down and seen only where getaddrinfo can be replaced (Linux)");
#endif
    QStringList seen;
    for (const int mode : {0, 1, 2}) {   // 0: control, 1: switched off, 2: proxy set
        WsTracker tracker;
        Canary stun;   // answers no STUN request
        const QString dir = freshDir(QStringLiteral("wt-rev4-gather%1").arg(mode));
        const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 32.bin");
        makeFile(file, 100000, quint32(72 + mode));
        Node n(dir + QStringLiteral("/a"));
        n.settings.setValue(QString(keys::bt::Webtorrent), true);
        const QString host = QStringLiteral("stun%1.slow-lo.invalid").arg(mode);
        n.settings.setValue(QString(keys::bt::WebtorrentStun), QStringLiteral("%1:%2").arg(host).arg(stun.sock.localPort()));
        n.create();
        QVERIFY(n.start());
        const int names = namesNow();
        QString err;
        QVERIFY(!n.be->addTorrent(QString(), torrentWith(file, {tracker.url()}), dir + QStringLiteral("/got"), false, {}, &err).isEmpty());
        QVERIFY(QTest::qWaitFor([&] { return namesLookedUp(names).contains(host); }, 30000));   // the offers are being made
        QCOMPARE(int(tracker.connectedFrom.size()), 0);
        if (mode == 1) {
            n.settings.setValue(QString(keys::bt::Webtorrent), false);
        } else if (mode == 2) {
            n.settings.setValue(QString(keys::connection::ProxyType), QStringLiteral("socks5"));
            n.settings.setValue(QString(keys::connection::ProxyHost), QStringLiteral("127.0.0.1"));
            n.settings.setValue(QString(keys::connection::ProxyPort), 1);
        }
        (void)QTest::qWaitFor([&] { return !tracker.connectedFrom.isEmpty(); }, 60000);   // judged below, in every mode
        qInfo() << (mode == 0 ? "control" : mode == 1 ? "switched off" : "proxy set") << "while the offers were made: connections at the tracker"
                << tracker.connectedFrom.size() << "STUN requests" << stun.got.size();
        if (mode == 0 && tracker.connectedFrom.isEmpty()) seen << QStringLiteral("control: no connection (the row proves nothing)");
        if (mode != 0 && !tracker.connectedFrom.isEmpty())
            seen << QStringLiteral("%1: %2 connection(s)").arg(mode == 1 ? QStringLiteral("switched off") : QStringLiteral("proxy set")).arg(tracker.connectedFrom.size());
    }
    QVERIFY2(seen.isEmpty(), qPrintable(seen.join(QStringLiteral("; "))));
}

// ------------------------------------------------------------------------------------------------ [wt-617 r5]
// A torrent removed (as when it moves to Only Over I2P) after its offers were made and posted but before they were
// taken: no announce of that torrent reaches the tracker afterwards. Built on the network thread: a forced announce
// makes the offers, the thread then sleeps 1.5 s (the offers are made and wait in its queue), then the torrent is
// removed (its "stopped" waits for that announce, so none is sent); the torrent object is kept for a while, as while
// its peers are let go. Control: the same without the removal sends those offers
void TstBtWebtorrent::removedWhileOffersWaitAnnouncesNot()
{
    QStringList seen;
    for (const bool remove : {false, true}) {
        WsTracker tracker;
        const QString dir = freshDir(QStringLiteral("wt-r5-removed%1").arg(int(remove)));
        const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 41.bin");
        const QString other = dir + QStringLiteral("/seed/Sample Show - Episode 42.bin");
        makeFile(file, 100000, quint32(81 + remove));
        makeFile(other, 100000, quint32(83 + remove));
        PlainPeer p(QStringLiteral("127.0.0.1"));
        QVERIFY(p.add(torrentWith(file, {tracker.url()}), dir + QStringLiteral("/got")));
        lt::error_code ec;
        lt::add_torrent_params atp;   // a second torrent, without trackers: its thread lets the kept torrent go
        const QByteArray second = torrentWith(other, {});
        atp.ti = std::make_shared<lt::torrent_info>(lt::span<char const>(second.constData(), second.size()), ec, lt::from_span);
        QVERIFY(!ec);
        atp.save_path = QDir::toNativeSeparators(dir + QStringLiteral("/got2")).toStdString();
        const lt::torrent_handle h2 = p.ses->add_torrent(atp, ec);
        QVERIFY(!ec);
        QVERIFY(QTest::qWaitFor([&] { return !offerCounts(tracker).isEmpty(); }, 30000));   // the first announce
        QTest::qWait(1000);
        const int before = int(tracker.messages.size());
        std::shared_ptr<lt::aux::torrent> keep;
        lt::session *ses = p.ses.get();
        QVERIFY(onNetworkThread(p.h, [&](const lt::torrent_handle &th) {
            keep = th.native_handle();
            th.force_reannounce(0, -1, lt::torrent_handle::ignore_min_interval | lt::torrent_handle::high_priority);
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
            if (remove) ses->remove_torrent(th);
        }));
        QTest::qWait(4000);
        const QList<int> counts = offerCounts(tracker, before);
        const int torrents = int(p.ses->get_torrents().size());
        qInfo() << (remove ? "removed" : "control") << "while its offers waited: announces with offers after it" << counts
                << "torrents in the session" << torrents;
        QVERIFY(onNetworkThread(h2, [&](const lt::torrent_handle &) { keep.reset(); }));
        if (!remove && (counts.isEmpty() || counts.first() == 0))
            seen << QStringLiteral("control: the offers were not sent (the row proves nothing)");
        if (remove && !counts.isEmpty())
            seen << QStringLiteral("removed: %1 announce(s) after the removal").arg(counts.size());
        if (torrents != (remove ? 1 : 2)) seen << QStringLiteral("%1 torrent(s) in the session").arg(torrents);
    }
    QVERIFY2(seen.isEmpty(), qPrintable(seen.join(QStringLiteral("; "))));
}

// WebRTC switched off and on again while the offers of an announce are being made (3 offers a batch before, 5 after):
// no announce sends offers of the batch asked for before the switch, and the next announce sends its own 5 offers.
// Before, the earlier batch stayed: its offers were still sent with its request after the switch (3 offers of
// connections already closed), and an offer that never came would have left that request waiting or let it take the
// first offers of the next announce
void TstBtWebtorrent::switchedOffAndOnAnnouncesOwnOffers()
{
    WsTracker tracker;
    const QString dir = freshDir(QStringLiteral("wt-r5-offon"));
    const QString file = dir + QStringLiteral("/seed/Sample Show - Episode 43.bin");
    makeFile(file, 100000, quint32(85));
    PlainPeer p(QStringLiteral("127.0.0.1"));
    {
        lt::settings_pack three;
        three.set_int(lt::settings_pack::max_webtorrent_offers, 3);
        p.ses->apply_settings(three);
    }
    QVERIFY(p.add(torrentWith(file, {tracker.url()}), dir + QStringLiteral("/got")));
    QVERIFY(QTest::qWaitFor([&] { return !offerCounts(tracker).isEmpty(); }, 30000));
    QCOMPARE(offerCounts(tracker).first(), 3);
    QTest::qWait(1000);
    const int before = int(tracker.messages.size());
    lt::session *ses = p.ses.get();
    QVERIFY(onNetworkThread(p.h, [&](const lt::torrent_handle &th) {
        th.force_reannounce(0, -1, lt::torrent_handle::ignore_min_interval | lt::torrent_handle::high_priority);
        lt::settings_pack off;   // before any of the 3 offers is made
        off.set_int(lt::settings_pack::max_webtorrent_offers, 0);
        ses->apply_settings(off);
        lt::settings_pack five;
        five.set_int(lt::settings_pack::max_webtorrent_offers, 5);
        ses->apply_settings(five);
    }));
    QTest::qWait(1000);
    QVERIFY(onNetworkThread(p.h, [&](const lt::torrent_handle &th) {
        th.force_reannounce(0, -1, lt::torrent_handle::ignore_min_interval | lt::torrent_handle::high_priority);
    }));
    (void)QTest::qWaitFor([&] { return !offerCounts(tracker, before).isEmpty(); }, 20000);
    QTest::qWait(2000);
    const QList<int> counts = offerCounts(tracker, before);
    qInfo() << "switched off and on while offers were made: the announces after the switch carry" << counts << "offers";
    QVERIFY2(!counts.isEmpty(), "no announce after WebRTC was switched on again");
    QCOMPARE(counts.first(), 5);
}

QTEST_GUILESS_MAIN(TstBtWebtorrent)
#include "tst_bt_webtorrent.moc"
