// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX web module: a SearchBackend driven by a ProviderDef: HTTP(S) request, JSON/RSS/XML/HTML
// response (private).
#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtNetwork/QHostAddress>

#include <deque>
#include <functional>
#include <memory>

#include "mx/plugin.h"
#include "provider_def.h"
#include "response_parser.h"
#include "search_backend.h"

class QNetworkAccessManager;
class QNetworkReply;
class QNetworkRequest;

namespace mx::web {

// [maps-618] The requests of all indexes to one host: at most kRunning at once (what Qt's connection to one host and port
// does for HTTP/1.1 anyway: 6 connections), the others wait in order, at most kWaiting of them; one more is refused.
// No rate: a relay of many indexes on this computer (one host) is asked as fast as 6 connections go
class HostSlots {
public:
    static constexpr int kRunning = 6;
    static constexpr int kWaiting = 256;
    // runs `start` now, or later when a request to `host` ends and `owner` still lives; false (and nothing runs) when
    // kWaiting requests wait already. Every start is followed by one release(host)
    bool acquire(const QString &host, QObject *owner, std::function<void()> start);
    void release(const QString &host);
    int running(const QString &host) const { return m_hosts.value(host).running; }   // tests
    int waiting(const QString &host) const { return int(m_hosts.value(host).waiting.size()); }

private:
    struct Host {
        int running = 0;
        std::deque<std::pair<QPointer<QObject>, std::function<void()>>> waiting;
    };
    QHash<QString, Host> m_hosts;
};

// Shared by all HTTP providers; owned by the plugin.
struct HttpEnvironment {
    QNetworkAccessManager *nam = nullptr;
    QString userAgent;
    bool verifyTls = true;
    mx::RateLimiter *limiter = nullptr;   // [glue-3] bandwidth graph accounting (Net::Web)
    bool namesByProxy = false;            // [maps-618] the proxy of the settings looks the names up (lookUpSide() is skipped)
    std::shared_ptr<HostSlots> hosts = std::make_shared<HostSlots>();   // [maps-618] the requests per host (HostSlots)
};
// [glue-3] account a reply's request + received bytes as Net::Web traffic
void meterReply(QNetworkReply *reply, mx::RateLimiter *limiter, qint64 requestBytes);
// [maps-618] What a request of an index may reach: one side only (mx::netpolicy::HostClass, ProviderDef::side)
struct WebGate {
    QString who;                 // the index's id, for the log; empty: a link the user gave (Add from a link)
    bool hasSide = false;        // every request is on `side` (its redirects stay on the side they start on anyway)
    mx::netpolicy::HostClass side = mx::netpolicy::HostClass::Outside;
    bool lookUp = false;         // a redirect to a name is followed once lookUpSide() allows it
};
enum class WebRefusal : quint8 { None, NotWeb, OtherSide, NameIsLocal, NameIsOutside, NameNotFound, HostBusy };
// [maps-618] The one way out of this module: every request of an index (a page, a next page, a details request whose
// link comes from a response) and the download of a definition file. Only an http(s) link leaves (isWebUrl(), after the
// template was expanded), and only to the gate's side; else nothing is sent, the answer is nullptr and *why says why
// (logged with the gate's who). Redirects are followed only where redirectAllowed() says so (Qt asks:
// QNetworkRequest::UserVerifiedRedirectPolicy), at most 5, and with gate.lookUp only once lookUpSide() allows them
QNetworkReply *sendWebRequest(QNetworkAccessManager *nam, QNetworkRequest req, const QString &method = QStringLiteral("GET"),
                              const QByteArray &body = QByteArray(), const WebGate &gate = WebGate(), WebRefusal *why = nullptr);
// the checks of sendWebRequest() that need no lookup: None, NotWeb or OtherSide
WebRefusal webRefusal(const QUrl &url, const WebGate &gate);
// [maps-618] a redirect is followed when it goes to an http(s) link, not from https to http, and stays on its side
// (LOCAL to OUTSIDE would carry what a local service answered out in its query; OUTSIDE to LOCAL is the classic way
// into the user's own network)
bool redirectAllowed(const QUrl &from, const QUrl &to);
// [maps-618] May an index on `side` ask `url`? A host of the other class is refused at once (OtherSide), an address of
// its class allowed at once (None); a name of its class is looked up first (QHostInfo, asynchronous) and refused when
// any of its addresses is of the other class: for an index of the internet a name that resolves to 127.0.0.1 or
// 192.168.x.x (NameIsLocal: DNS rebinding, or a name made for it); for an index of this computer or its network a
// name of one label or of .local, .lan ... that resolves to the internet (NameIsOutside: a DNS search domain, a
// resolver that answers every name, an LLMNR or mDNS answer, a top level domain with an address of its own). Refused
// as well when it has no address (NameNotFound: a failed lookup is not cached, the connection would ask again).
// Qt's connection looks the name up a moment later through the same QHostInfo cache (60 s): what remains open is an
// answer that changes in that moment, when our lookup took an entry of the cache at the end of its 60 s and the
// connection's lookup asks the DNS again. With a proxy that looks names up (an HTTP proxy, SOCKS5 with remote names)
// the proxy resolves the name, OctoMX never sees its address and this is skipped (HttpEnvironment::namesByProxy).
// The chosen adapter's relay (mx/net_policy.h) looks names up in this program, through the same cache: checked.
// Called back with ctx alive only, never during the call for a name
// [macsafe-618] An answer comes within limitMs: a resolver that has not answered by then counts as "not found" (the
// request of a page or details: its own timeout, at most kLookUpLimitMs)
constexpr int kLookUpLimitMs = 10000;
void lookUpSide(const QUrl &url, mx::netpolicy::HostClass side, QObject *ctx, std::function<void(WebRefusal)> then,
                int limitMs = kLookUpLimitMs);
// [macsafe-618] tests: lookUpSide() asks `f` instead of the system's resolver; `f` calls `answer` with the addresses of
// `host` (none: not found), at once or later (the answer reaches lookUpSide's caller later in any case). An empty `f`:
// the resolver again. False (and nothing changes) in a build without MX_TEST_HOOKS
using LookUpForTests = std::function<void(const QString &host, std::function<void(const QList<QHostAddress> &)> answer)>;
bool setLookUpForTests(LookUpForTests f);

// [maps-618] a request on its way: the lookup of its name first (lookUpSide()), then the reply. abort() stops
// either; before the reply nothing was sent and nothing is called back
class WebSending : public QObject {
public:
    using QObject::QObject;
    QPointer<QNetworkReply> reply;
    void abort();
};

class HttpIndexProvider : public SearchBackend {
    Q_OBJECT
public:
    HttpIndexProvider(const ProviderDef &def, HttpEnvironment *env, QObject *parent = nullptr);
    ~HttpIndexProvider() override;

    const ProviderDef &def() const { return m_def; }
    void setDef(const ProviderDef &def);   // on reload (running jobs keep their copy)

    QString id() const override { return m_def.id; }
    QString displayName() const override { return m_def.name; }
    QString description() const override;
    QString address() const override;
    bool isUserDefined() const override { return m_def.userDefined; }

    bool accepts(const BackendQuery &q) const override;
    void search(const BackendQuery &q) override;
    void cancel(quint32 searchId) override;
    void cancelAll() override;
    void stopPaging(quint32 searchId, int limit) override;   // [iss-2]
    void probe() override;
    bool canProbe() const override { return !m_def.probeQuery.isEmpty(); }   // [small-604]
    int probesOpen() const;                  // [maps-3] tests: probes asked and not done (one at a time)
    // [maps-618] at most this many requests of one index at once (pages, details, probe), each started no sooner than
    // the definition's minIntervalMs after the one before; a details request that could not start within kDetailsWindowMs
    // of its page is not asked (the row goes without its details)
    static constexpr int kMaxRunning = 2;
    static constexpr int kDetailsWindowMs = 10000;

    // [small-604] #52 what a failed reply was, in honest words: `error` is QNetworkReply::NetworkError, `status` the
    // HTTP status (0: none), `mitigated` the "cf-mitigated" header, `server` the "Server" header (exposed for tests)
    static FailKind classifyFailure(int error, int status, const QByteArray &mitigated, const QByteArray &server, TypedText *why);

    // Request building (exposed for tests).
    static QString encodeQuery(const QString &text, const QString &spaceAs);
    static QString categoryValue(const ProviderDef &def, MediaType t);
    // [ui-f] records of a query sent with the type's own category are of that type when nothing else
    // says what they are ("classify by the index category")
    static void tagQueryCategory(const ProviderDef &def, const BackendQuery &q, QList<TorrentRecord> *records);
    static QString expandRequest(const QString &tmpl, const ProviderDef &def, const BackendQuery &q, int page, bool urlContext);

private:
    struct Job {
        quint64 serial = 0;
        quint32 searchId = 0;
        bool probe = false;
        BackendQuery q;
        ProviderDef def;            // snapshot
        int page = 0;
        int pagesDone = 0;
        int delivered = 0;
        QPointer<WebSending> reply;
        QList<QPointer<WebSending>> detailReplies;
        QElapsedTimer started;
        bool anyOk = false;
        QString lastError;
        // [iss-2] what the index said about the rest of its list
        qint64 total = -1;          // its own number of matches (-1 = not said)
        int rawFetched = 0;         // rows of all pages taken so far
        int lastHasNext = -1;       // the last page's "has next" (-1 = not said)
        bool nextWanted = false;    // a next page is queued / on its way
        int stoppedByLimit = -1;    // stopPaging(): the plugin's limit (else -1)
        bool cutSent = false;
        bool behindProtection = false;   // [small-604] the last page came through a bot protection's server
    };
    // [iss-2] whether the index has rows beyond the pages taken, after page `res`
    static bool hasMoreRows(const Job *j, int rawItems, int hasNext);
    void reportCut(Job *j, mx::SearchCut::Reason reason, int limit = -1);

    // fn: true when it sent a request (the next waits minIntervalMs), false when it sent nothing
    // intervalMs: the time since the last start this request waits for; -1: the definition's minIntervalMs.
    // [macsafe-618] the start is when the request really goes out (send()'s fire, after the lookup of its name and the
    // wait for a slot of its host): the queue starts a paced entry (interval above 0) only once every request before it
    // is out, and its interval from then; an entry without a pace goes beside them, as before (kMaxRunning)
    void enqueue(quint64 serial, std::function<bool()> fn, int intervalMs = -1);
    void pumpQueue();
    void startPage(Job *job);
    bool startPageOf(quint64 serial);   // a queue entry: false when its search is gone
    void pageFinished(quint64 serial, QNetworkReply *reply, bool tooLarge, WebRefusal refused, qint64 latency);
    void parsed(quint64 serial, const ParseResult &res, qint64 latency);
    void runDetails(quint64 serial, QList<TorrentRecord> records, QList<ItemContext> contexts, int rawItems, int hasNext);
    void deliver(Job *job, const QList<TorrentRecord> &records, int rawItems, int hasNext);
    void finishJob(Job *job, bool ok, const QString &error);
    // nullptr (and *why) when refused at once; else `done` comes later, with the reply or, refused after the lookup of
    // its name, with nullptr and why
    WebSending *send(const QNetworkRequest &req, const QString &method, const QByteArray &body, int maxBytes,
                     std::function<void(QNetworkReply *, bool tooLarge, WebRefusal why)> done, WebRefusal *why = nullptr);
    Job *job(quint64 serial) const { return m_jobs.value(serial, nullptr); }

    ProviderDef m_def;
    HttpEnvironment *m_env = nullptr;
    QHash<quint64, Job *> m_jobs;
    quint64 m_nextSerial = 1;
    struct Queued {
        quint64 serial;
        std::function<bool()> start;
        int intervalMs;   // -1: m_def.minIntervalMs
    };
    std::deque<Queued> m_queue;
    QTimer m_gate;
    QElapsedTimer m_lastRequest;             // [macsafe-618] since the last request went out (or was refused after its wait)
    QList<QPointer<WebSending>> m_goingOut;  // [macsafe-618] sent, their names being looked up or their hosts busy
    bool goingOut();                         // some of them are (the gone ones dropped)
    int gapOf(const Queued &q) const;        // its interval: its own, else the definition's minIntervalMs
    quint64 m_wentOut = 0;                   // [macsafe-618] requests gone out (or refused after their wait)
    void wentOut(WebSending *s);             // [macsafe-618] its turn is over: the interval of the next one starts now
    void paceNext();                         // the gate for the next entry, unless it is paced and one is going out
    int m_running = 0;                       // [maps-618] requests of this index on their way (kMaxRunning)
};

} // namespace mx::web
