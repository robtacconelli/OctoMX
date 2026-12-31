// SPDX-License-Identifier: GPL-3.0-or-later
// [net-2] OctoMX: the connection policy every network follows (proxy, chosen adapter, IPv6).
//
// The settings on the Internet Connection pages apply to the whole program. This is the one
// place that turns them into what a socket may do:
//  * Proxy (connection/proxyType, host, port, user, password, proxyHostnames): every TCP
//    connection of every network goes through it (Qt sockets: QNetworkProxy; libtorrent: its own
//    proxy settings). UDP cannot go through it in the Qt networks: while a proxy is set they send
//    no UDP at all (udpAllowed() is false), and the networks that live on UDP or on librats (Kad,
//    the OctoMX network, Rats) do not run (verdict()). Nothing ever falls back to a direct
//    connection. SOCKS4 is not offered any more: a stored "socks4" is used as SOCKS5.
//  * Adapter (connection/bindInterface: an interface name, its friendly name, or an address):
//    every socket is bound to that adapter's address, or is not opened. When the adapter is
//    missing or has lost its address, every network stops (verdict()), the Qt sockets refuse to
//    open (prepareTcp(), bindUdp(), listenAddress()) and web requests fail (applyTo(): a local
//    relay that binds each connection). With a proxy as well, the proxy must be reached through
//    the adapter (or run on this computer), checked by route every two seconds.
//  * IPv6 (connection/ipv6): only BitTorrent and the OctoMX network use IPv6 at all.
// Name lookups: with a SOCKS5 proxy and "push host names through the proxy", host names are
// handed to the proxy (remoteDns). Otherwise the system resolver answers (a VPN normally sets
// its own DNS server; OctoMX has no resolver of its own).
#pragma once

#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QString>
#include <QtNetwork/QAbstractSocket>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QNetworkProxy>

class QUrl;

#include <functional>

#include "mx/types.h"

class QNetworkAccessManager;
class QNetworkReply;
class QNetworkRequest;
class QTcpServer;
class QTimer;
class QUdpSocket;

namespace mx {
class Settings;
namespace netpolicy {

struct Proxy {
    enum Kind { None = 0, Socks5, Http };
    Kind kind = None;
    QString host;
    quint16 port = 0;
    QString user, password;   // empty user: no authentication
    bool remoteDns = true;    // SOCKS5: host names are resolved by the proxy
    bool active() const { return kind != None; }
    QString describe(bool forLog = false) const; // "SOCKS5 proxy 10.0.0.1:1080" ([iss-10] forLog: the address marked)
    TypedText shown() const;                       // [lang-1] review 3: the same, typed
};

struct Adapter {
    QString wanted;                 // the setting, trimmed ("" = any adapter)
    bool present = true;            // nothing wanted, or the adapter is there with an address
    QString name;                   // the interface it resolved to (or the address)
    QList<QHostAddress> addresses;  // usable addresses (no IPv6 link-local)
    QHostAddress v4() const;
    QHostAddress v6() const;
    QString fingerprint() const;    // changes when the adapter or its addresses change
};

struct Policy {
    Proxy proxy;
    QString bind;      // connection/bindInterface, trimmed
    bool ipv6 = true;  // connection/ipv6
    bool i2pOnly = false;   // [ed3k-12] i2pOnly(): ed3k off (not in fingerprint(): no other network restarts for it)
    bool bindWanted() const { return !bind.isEmpty(); }
    QString fingerprint() const;
};

Policy fromSettings(const Settings *s);
// [ed3k-12] review 2, Medium 2: "Only over I2P" chosen for new torrents or for the OctoMX network. ed3k, an open
// network that shows the user's address, is off while it holds: no socket, no dial, no fetch (ed3k_fetch.cpp)
bool i2pOnly(const Settings *s);

// The adapter connection/bindInterface names, looked up now (cached for a second).
Adapter resolveAdapter(const QString &wanted);
using AdapterResolver = std::function<Adapter(const QString &)>;
void setAdapterResolver(const AdapterResolver &r);   // tests; an empty function restores the real one
void clearAdapterCache();

QNetworkProxy qtProxy(const Proxy &p);   // NoProxy for Proxy::None

// The local address the operating system would send from towards `target` (a UDP route
// lookup: nothing is sent). Null when there is no route.
QHostAddress localAddressTowards(const QHostAddress &target);

struct Verdict {
    bool allowed = true;
    ShownText reason;    // user text when not allowed (shown; [lang-1] typed, mx/typed_text.h)
    QString logReason;   // [iss-10] the same with the adapter's name marked, for the log (mx/log_text.h)
};

// Route facts the Monitor collects (true when the rule does not apply)
struct Routes {
    bool proxyViaAdapter = true;     // with a proxy and an adapter: the proxy is reached through it
    QString proxyProblem;            // why not (looking it up, other route)
    bool internetViaAdapter = true;  // with an adapter: the route to the internet uses it
};

// What network `n` may do (Net::Unknown: traffic of no network, the update check and the
// Connection Test). Pure: the caller supplies the adapter and the route facts.
Verdict verdictFor(Net n, const Policy &p, const Adapter &a, const Routes &r);
// The same with the facts looked up now (the Monitor's when there is one, else a quick check)
Verdict verdict(Net n, const Settings *s);

// ---- socket helpers: every connection of the Qt based networks is made through these
// Outgoing TCP: sets the proxy, or binds the socket to the adapter. False (with *why) when the
// socket must not be opened: then do not call connectToHost().
bool prepareTcp(QAbstractSocket *sock, const Settings *s, QString *why = nullptr,
                QAbstractSocket::NetworkLayerProtocol family = QAbstractSocket::IPv4Protocol);
// UDP: false while a proxy is set (no UDP at all) or when the adapter is missing.
bool udpAllowed(const Settings *s, QString *why = nullptr);
bool bindUdp(QUdpSocket *sock, const Settings *s, quint16 port, QString *why = nullptr,
             int bindMode = 0 /* QAbstractSocket::BindMode */);
// Where to listen for incoming TCP: AnyIPv4, or the adapter's IPv4 address. *ok false when the
// adapter is missing (do not listen then).
QHostAddress listenAddress(const Settings *s, bool *ok, QString *why = nullptr);
// HTTP(S) of a network or the program: the proxy, or (adapter chosen, no proxy) the local relay
// that binds every connection to the adapter and refuses when it is missing.
void applyTo(QNetworkAccessManager *nam, const Settings *s);
// The local relay that binds connections to `bind` (refuses while it is missing): for a
// QNetworkAccessManager that must keep to the adapter without a Settings object.
QNetworkProxy adapterRelayProxy(const QString &bind, bool ipv6);
// Networks with their own sockets (librats): the address to bind every socket to: "" (all,
// both families), "0.0.0.0" (IPv6 off) or the adapter's address. *ok false: do not start.
// [iss-10] a text of the program about the policy, for its log line: the adapter's name and the proxy's address marked
QString forLog(const Settings *s, const QString &text);
QString bindAddressFor(const Settings *s, bool *ok, QString *why = nullptr, QString *logWhy = nullptr);   // [iss-10] logWhy: for the log
// [addr-618] The own addresses a network whose sockets are bound to `bound` (what bindAddressFor() gave: "" every
// address, "0.0.0.0" IPv4 only, or the chosen adapter's address) may tell other peers it listens at. Bound to an
// address: that address only (no other adapter's address, not the home address beside a VPN). Otherwise the
// interface addresses `all` without link-local ones (169.254/16, fe80::/10), IPv6 ones only with `withV6`, loopback
// last (another program on this computer). Pure: the caller gives the interface addresses.
QList<QHostAddress> announceAddresses(const QString &bound, const QList<QHostAddress> &all, bool withV6);
// [addr-618] An address that means something only on this computer or its own network: loopback, private (10/8,
// 172.16/12, 192.168/16), link-local (169.254/16, fe80::/10), shared carrier space (100.64/10), unique-local IPv6
// (fc00::/7), the same as an IPv4-mapped IPv6 address
bool localOnlyAddress(const QHostAddress &a);
// [addr-618] An adapter of a virtual machine, container or tunnel program (its addresses are this computer's own
// inner network): of the type "virtual", or named so (docker, veth, virbr, vmnet, vboxnet, VirtualBox, Hyper-V,
// vEthernet, tun, tap, utun, wg, ...). `name` is the system name, `humanName` the one shown (Windows: the friendly name)
bool virtualAdapter(const QString &name, const QString &humanName, bool virtualType);
// [addr-618] To whom a network tells its own addresses: the whole mesh (a message that is flooded or relayed: presence,
// relay requests, searches, source and hash link lookups), one peer that is itself on a local-only address (a hello to
// a peer of this network or computer), or a link over I2P (an I2P destination: never a clear-net address)
enum class TellTo { Mesh, LanPeer, I2pLink };
// "1.2.3.4:5", "[2001:db8::1]:5", "1.2.3.4" → the host; a null address for anything else (an I2P destination)
QHostAddress endpointHost(const QString &endpoint);
// [addr-618] Of the own endpoints `own` ("ip:port", "[v6]:port", "<52>.b32.i2p"), in their order, those that may be
// told to `to`: the mesh hears no local-only address and no address of a virtual adapter (`virtualHosts`); a peer on a
// local-only address hears all; an I2P link hears the I2P destinations alone. `loopbackMesh` (tests: every node on one
// computer) lets the mesh hear loopback addresses
QStringList addressesToTell(const QStringList &own, TellTo to, const QList<QHostAddress> &virtualHosts, bool loopbackMesh = false);
// Host names: true when a SOCKS5 proxy resolves them (do not look them up here then).
bool proxyResolvesNames(const Settings *s);

// ---- the monitor: one per program (the core makes it); watches the adapter and the routes
// every two seconds while an adapter is chosen, and tells when what is allowed changes.
class Monitor : public QObject {
    Q_OBJECT
public:
    explicit Monitor(Settings *settings, QObject *parent = nullptr);
    ~Monitor() override;
    static Monitor *instance();   // the one made last, or null

    Policy policy() const { return m_policy; }
    Adapter adapter() const { return m_adapter; }
    Routes routes() const { return m_routes; }
    // with the settings as they are now (a change not yet rechecked is rechecked first)
    Verdict verdict(Net n) const;
    // one line for the status bar / Connection Test: what is reduced or off, and why
    QString summary() const;
    void recheck();               // now (tests, settings changes)
    void setIntervalMs(int ms);   // tests

signals:
    void changed();               // the policy, the adapter or a route fact changed

private:
    void lookupProxy();
    Settings *m_settings;
    Policy m_policy;
    Adapter m_adapter;
    Routes m_routes;
    QString m_state;
    QTimer *m_timer = nullptr;
    QHostAddress m_proxyIp;
    QString m_proxyIpFor;
    int m_lookupId = -1;
};

// The text the Settings pages and the Connection Test show for a proxy: what goes through it,
// what is off. Kept here so every place says the same.
QString proxyCoverageText();
QString adapterCoverageText();

// [iss-11] #37 a listener whose accept() fails for any reason but "try again" is paused by Qt for good: no
// incoming connection would ever be taken again. This takes it up again and tells the log why, at most once a
// minute per listener: after 5 s when it ran out of descriptors (EMFILE: the open file limit; the connection
// that waited stays queued on Linux, macOS drops it), [iss-14] after 100 ms for any other error (macOS and the
// BSDs return ECONNABORTED for a connection reset before it was taken: only that one is lost).
// Qt's socket notifiers are level-triggered (poll in the Unix dispatcher, select behind CFSocket in the Cocoa
// one), so a connection already waiting is seen as soon as the listener is taken up again.
void keepAccepting(QTcpServer *server, const QString &what, const std::function<void(const QString &)> &log);

// [iss-11] Tests reach only this computer: with MX_LOOPBACK_ONLY=1 in the environment (every ctest test has
// it, see the root CMakeLists.txt; the eD2k test support sets it too) eD2k and Kad connect, send and download
// lists only to loopback addresses and names ("localhost"); anything else is refused and logged. Real-network
// checks (ed2k_probe) are started on purpose and set MX_LOOPBACK_ONLY=0.
bool loopbackOnly();
// [iss-11] G-2 the shipped program honours it too (tests run the release code), and says so wherever one looks:
// at the start (log), in the eD2k and Kad status, in the Connection Test and in the problem report. Empty when off.
QString loopbackOnlyNotice();
bool isLoopbackHost(const QString &host);   // 127.0.0.0/8, ::1, "localhost"
bool allowedTarget(const QHostAddress &a);  // true unless loopbackOnly() and a is not loopback
bool allowedTarget(const QString &host);    // the same for a name or an address in text
// a TCP connection made as prepareTcp() sets it up: through the proxy of the settings the first hop is the
// proxy (allowed when it is on this computer: a test's own), else the target itself
bool allowedTcp(const Settings *s, const QString &target);

// [maps-618] Where a host is: LOCAL (this computer or its network) or OUTSIDE (the internet). A Web index stays on
// one side (src/net/web: its requests, its redirects, the links of its results).
// LOCAL: the addresses of classifyAddress() (mx/diagnostics.h) that are not Public: loopback (127.0.0.0/8, ::1),
// private (10/8, 172.16/12, 192.168/16, fc00::/7), link-local (169.254/16, fe80::/10), carrier NAT (100.64/10),
// 0.0.0.0/8 and "::", multicast, broadcast and the old site-local fec0::/10; the IPv4-mapped (::ffff:a.b.c.d) and
// IPv4-compatible (::a.b.c.d) forms of an IPv4 address count as that address. The names "localhost" and any name
// ending ".localhost", ".local", ".lan", ".home.arpa" or ".internal", and every name of one label (no dot).
// Everything else is OUTSIDE (NAT64 64:ff9b::/96 and 6to4 2002::/16 too: they lead to a gateway, not here).
// The host is taken as QUrl::host() gives it and is read again as QUrl reads one: the odd IPv4 spellings
// ("2130706433", "0x7f.0.0.1", "0177.0.0.1", "127.1") are 127.0.0.1 by then; a trailing dot ("localhost.",
// "127.0.0.1.", "0x7f.1.", which QUrl keeps as they are) and brackets are dropped here, an IPv6 zone ("%eth0") is
// read with the address, case is ignored.
// A name is classed by its text; what it resolves to is checked where a request is sent (src/net/web).
enum class HostClass : quint8 { Local, Outside };
HostClass hostClass(const QString &host, int port = -1);   // port: for the test hook only
HostClass hostClassOf(const QUrl &url);                          // its host (and its port, for the test hook)
HostClass addressClass(const QHostAddress &a, int port = -1);
#ifdef MX_HOST_CLASS_TEST_HOOKS
// tests only (never in a release build): these hosts ("127.0.0.1", "localhost") or endpoints ("127.0.0.1:5000",
// "[::1]:5000") count as OUTSIDE, so that a server of the test on this computer can stand for the internet
void setOutsideForTest(const QStringList &hostsOrEndpoints);
#endif

// [maps-618] A hop of a redirect, for the downloaders of links (src/net/http, the .torrent fetch of BitTorrent): refused
// when it goes from a host of the internet to one of this computer or its network (by the hosts' classes above). A
// local service may send the user to the internet, and redirects inside one side are followed as before
bool redirectHopAllowed(const QUrl &from, const QUrl &to);
// The same for a name of the internet that resolves here: hopNeedsLookup() says whether `to` is looked up before the
// hop (from the internet to a name of the internet, names resolved by this program: not when the proxy of the settings
// looks them up, namesByProxy()). lookUpHop() calls back once (never during the call, never once ctx is gone): false
// when any address of the name is on this computer or its network. A name without an address is followed: the
// connection fails on its own. Qt's connection looks the name up a moment later through the same QHostInfo cache
// (60 s); the chosen adapter's relay looks names up in this program as well
bool namesByProxy(const Settings *s);
bool hopNeedsLookup(const QUrl &from, const QUrl &to, bool namesByProxy);
void lookUpHop(const QUrl &to, QObject *ctx, std::function<void(bool follow)> then);

// [maps-618] The one way a link is requested outside src/net/http and src/net/web (which have their own gates with the
// same rule: RedirectTracker::next() and sendWebRequest()): the .torrent of a link (BitTorrent's download and "Files Of
// This Torrent..."), the lists of servers, nodes and caches, the update check, the Connection Test's HTTP checks.
// The request is sent with Qt's QNetworkRequest::UserVerifiedRedirectPolicy and each redirect is followed only when it
// goes to http(s), not from https to http (what Qt's NoLessSafeRedirectPolicy did) and redirectHopAllowed(); a hop from
// the internet to a name of the internet first waits for lookUpHop() (unless namesByProxy(s)). A hop refused for its
// side ends the reply (OperationCanceledError) and redirectedHome() says so; redirectedHomeText() is the reason to show
enum class LinkVerb : quint8 { Get, Head, Post };
QNetworkReply *sendLink(QNetworkAccessManager *nam, QNetworkRequest req, const Settings *s, LinkVerb verb = LinkVerb::Get,
                        const QByteArray &body = QByteArray());
bool redirectedHome(const QNetworkReply *reply);
QString redirectedHomeText();

// [pub-618] What a finished reply brought (at most `max` bytes, -1: all). A reply Qt ended itself (its transfer timeout,
// an abort()) is closed before it says finished: reading it then prints "QIODevice::read (...): device not open"
// (issue 78's report); this gives nothing then
QByteArray replyBody(QNetworkReply *reply, qint64 max = -1);

} // namespace netpolicy
} // namespace mx
