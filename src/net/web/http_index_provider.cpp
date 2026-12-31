// SPDX-License-Identifier: GPL-3.0-or-later
#include "http_index_provider.h"
#include "mx/log_text.h"
#include "mx/profile_clock.h"
#include "mx/ui_text.h"

#include <algorithm>

#include <QtConcurrent/QtConcurrentRun>
#include <QtCore/QDeadlineTimer>
#include <QtCore/QFutureWatcher>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QLoggingCategory>
#include <QtCore/QUrl>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QHostInfo>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <memory>

Q_DECLARE_LOGGING_CATEGORY(lcWeb)

namespace mx::web {

// ---------------------------------------------------------------- SearchBackend helpers
void SearchBackend::markOk(int latencyMs, int results)
{
    const QDateTime now = QDateTime::currentDateTimeUtc();
    m_health.state = BackendState::Ok;
    m_health.lastOk = now;
    m_health.lastAttempt = now;
    m_health.lastLatencyMs = latencyMs;
    m_health.consecutiveFailures = 0;
    m_health.backoffUntil = QDateTime();
    m_health.lastError.clear();
    m_health.lastWhy.clear();
    m_health.lastKind = FailKind::None;
    m_health.lastResultCount = results;
    m_day.note(true, ProfileClock::wallMs());   // [maps-1] [maps-3] the wall clock of the map (tests: one that is later)
    emit healthChanged();
}

qint64 SearchBackend::backoffSecs(int failures)
{
    const int f = qBound(1, failures, 11);
    return qMin<qint64>(30LL << (f - 1), 6 * 3600);   // 30 s, 1 min, 2, 4 ... 4 h 16 min, then 6 h
}

void SearchBackend::markFailed(const TypedText &error, int latencyMs, int minBackoffSec, FailKind kind)
{
    const QDateTime now = QDateTime::currentDateTimeUtc();
    m_health.lastAttempt = now;
    if (latencyMs >= 0) m_health.lastLatencyMs = latencyMs;
    m_health.lastError = error.english();
    m_health.lastWhy = error;
    m_health.lastKind = kind;
    m_health.consecutiveFailures++;
    // [small-604] #52 back-off: 30 s, 1 min, 2 min, ... at most 6 h (it was 30 min: an index the provider blocks
    // was asked 48 times a day); the plugin asks a failing index again only by a probe, never in a search
    const qint64 secs = qMax<qint64>(minBackoffSec, backoffSecs(m_health.consecutiveFailures));
    m_health.backoffUntil = now.addSecs(secs);
    m_health.state = BackendState::BackingOff;
    m_day.note(false, ProfileClock::wallMs());   // [maps-1] [maps-3] as in markOk()
    emit healthChanged();
}

// ---------------------------------------------------------------- [small-604] #52 failure words
FailKind HttpIndexProvider::classifyFailure(int error, int status, const QByteArray &mitigated, const QByteArray &server,
                                            TypedText *why)
{
    TypedText w;
    FailKind k = FailKind::Broken;
    const QByteArray srv = server.trimmed().toLower();
    if (status > 0) {
        // the site answered: a bot protection's refusal (Cloudflare marks its challenge, DDoS-Guard names itself)
        const bool protection = mitigated.trimmed().toLower() == "challenge"
                                || ((status == 403 || status == 503) && srv.startsWith("ddos-guard"));
        if (status == 429) {
            k = FailKind::SlowDown;
            w = MX_TT("HTTP %1").num(status);
        } else if (protection) {
            k = FailKind::Protected;
            /*: Networks page and Connection Test, a web torrent index: the site's anti-bot service (e.g. Cloudflare)
                refused OctoMX's request. %1: the HTTP status number */
            w = MX_TT("HTTP %1, refused by the site's bot protection").num(status);
        } else if (status == 403) {
            k = FailKind::Refused;
            /*: Networks page and Connection Test, a web torrent index refused the request. %1: the HTTP status number */
            w = MX_TT("HTTP %1, refused by the site").num(status);
        } else if (status == 451) {
            k = FailKind::Refused;
            /*: Networks page and Connection Test, a web torrent index: HTTP 451 means "unavailable for legal reasons"
                (a block ordered for this country or provider). %1: the HTTP status number */
            w = MX_TT("HTTP %1, blocked for legal reasons").num(status);
        } else if (status >= 500) {
            k = FailKind::Broken;
            /*: Networks page and Connection Test, a web torrent index answered with a server error. %1: the HTTP status number */
            w = MX_TT("HTTP %1, error of the site").num(status);
        } else {
            k = FailKind::Broken;
            w = MX_TT("HTTP %1").num(status);
        }
    } else {
        k = FailKind::Unreachable;
        switch (QNetworkReply::NetworkError(error)) {
        case QNetworkReply::OperationCanceledError:
        case QNetworkReply::TimeoutError:
            /*: Networks page and Connection Test, a web torrent index: no answer came in time. "From this connection":
                the user's provider may block it, or the site is down; OctoMX cannot tell which */
            w = MX_TT("timed out, not reachable from this connection");
            break;
        case QNetworkReply::HostNotFoundError:
            /*: Networks page and Connection Test, a web torrent index: the site's name could not be looked up (DNS) */
            w = MX_TT("name not found, not reachable from this connection");
            break;
        case QNetworkReply::ConnectionRefusedError:
            w = MX_TT("connection refused, not reachable from this connection");
            break;
        case QNetworkReply::RemoteHostClosedError:
            /*: Networks page and Connection Test, a web torrent index closed the connection before answering */
            w = MX_TT("connection closed, not reachable from this connection");
            break;
        case QNetworkReply::SslHandshakeFailedError:
            /*: Networks page and Connection Test, a web torrent index: the HTTPS check failed (often another server,
                such as a provider's block page, answered in the site's place) */
            w = MX_TT("secure connection failed, not reachable from this connection");
            break;
        default:
            if (error == QNetworkReply::NoError) {
                k = FailKind::Broken;
                w = MX_TT("no answer");
            } else {
                w = MX_TT("network error, not reachable from this connection");
            }
            break;
        }
    }
    if (why) *why = w;
    return k;
}

// ---------------------------------------------------------------- HttpIndexProvider
HttpIndexProvider::HttpIndexProvider(const ProviderDef &def, HttpEnvironment *env, QObject *parent)
    : SearchBackend(parent), m_def(def), m_env(env)
{
    m_enabled = def.enabled;
    m_gate.setSingleShot(true);
    connect(&m_gate, &QTimer::timeout, this, &HttpIndexProvider::pumpQueue);
}

HttpIndexProvider::~HttpIndexProvider()
{
    cancelAll();
}

void HttpIndexProvider::setDef(const ProviderDef &def)
{
    m_def = def;
}

QString HttpIndexProvider::description() const
{
    return QUrl(m_def.url).host();
}

QString HttpIndexProvider::address() const
{
    return m_def.homepage.isEmpty() ? QStringLiteral("https://") + QUrl(m_def.url).host() + QLatin1Char('/') : m_def.homepage;
}

QString HttpIndexProvider::encodeQuery(const QString &text, const QString &spaceAs)
{
    QString enc = QString::fromLatin1(QUrl::toPercentEncoding(text));
    if (spaceAs != QLatin1String("%20")) enc.replace(QLatin1String("%20"), spaceAs);
    return enc;
}

QString HttpIndexProvider::categoryValue(const ProviderDef &def, MediaType t)
{
    auto it = def.categories.constFind(int(t));
    if (it != def.categories.constEnd()) return it.value();
    return def.categories.value(int(MediaType::Any));
}

void HttpIndexProvider::tagQueryCategory(const ProviderDef &def, const BackendQuery &q, QList<TorrentRecord> *records)
{
    if (!records || q.type == MediaType::Any || q.type == MediaType::Other) return;
    const auto it = def.categories.constFind(int(q.type));
    if (it == def.categories.constEnd() || it.value().isEmpty()) return;
    if (def.hasAnyCategory && it.value() == def.categories.value(int(MediaType::Any))) return;   // no real narrowing
    for (TorrentRecord &r : *records)
        if (r.type == MediaType::Any || r.type == MediaType::Other) r.type = q.type;
}

bool HttpIndexProvider::accepts(const BackendQuery &q) const
{
    if (q.type == MediaType::Any) return !m_def.strictCategories || m_def.hasAnyCategory || m_def.categories.isEmpty();
    if (m_def.strictCategories) return m_def.categories.contains(int(q.type));
    return true;
}

QString HttpIndexProvider::expandRequest(const QString &tmpl, const ProviderDef &def, const BackendQuery &q, int page, bool urlContext)
{
    QString s = tmpl;
    const QString jsonQ = [&] {
        const QString a = QString::fromUtf8(QJsonDocument(QJsonArray{q.text}).toJson(QJsonDocument::Compact));
        return a.mid(1, a.size() - 2);
    }();
    s.replace(QLatin1String("{query_json}"), jsonQ);
    s.replace(QLatin1String("{query_raw}"), q.text);
    s.replace(QLatin1String("{query}"), urlContext ? encodeQuery(q.text, def.spaceAs) : q.text);
    s.replace(QLatin1String("{page}"), QString::number(page));
    s.replace(QLatin1String("{offset}"), QString::number(qMax(0, page - def.firstPage) * qMax(1, def.pageSize)));
    s.replace(QLatin1String("{pageSize}"), QString::number(def.pageSize));
    s.replace(QLatin1String("{maxResults}"), QString::number(q.maxResults));
    s.replace(QLatin1String("{category}"), categoryValue(def, q.type));
    s.replace(QLatin1String("{adult_hide}"), q.adultFilter ? QStringLiteral("true") : QStringLiteral("false"));
    return s;
}

void HttpIndexProvider::search(const BackendQuery &q)
{
    auto *j = new Job;
    j->serial = m_nextSerial++;
    j->searchId = q.searchId;
    j->q = q;
    j->def = m_def;
    j->page = m_def.firstPage;
    j->started.start();
    m_jobs.insert(j->serial, j);
    const quint64 serial = j->serial;
    enqueue(serial, [this, serial] { return startPageOf(serial); });
}

void HttpIndexProvider::probe()
{
    if (m_def.probeQuery.isEmpty()) return;
    for (Job *j : std::as_const(m_jobs))
        if (j->probe) return;   // one at a time
    BackendQuery q;
    q.text = m_def.probeQuery;
    q.maxResults = 5;
    auto *j = new Job;
    j->serial = m_nextSerial++;
    j->probe = true;
    j->q = q;
    j->def = m_def;
    j->def.maxPages = 1;
    j->def.details = DetailsSpec();
    j->page = m_def.firstPage;
    j->started.start();
    m_jobs.insert(j->serial, j);
    const quint64 serial = j->serial;
    enqueue(serial, [this, serial] { return startPageOf(serial); });
}

int HttpIndexProvider::probesOpen() const
{
    return int(std::count_if(m_jobs.cbegin(), m_jobs.cend(), [](const Job *j) { return j->probe; }));
}

void HttpIndexProvider::cancel(quint32 searchId)
{
    const auto jobs = m_jobs.values();
    for (Job *j : jobs) {
        if (j->probe || j->searchId != searchId) continue;
        m_jobs.remove(j->serial);
        // [iss-2] stopped, closed or out of time while the index had more: say so
        if (j->nextWanted) reportCut(j, j->total >= 0 || j->lastHasNext == 1 ? SearchCut::SourceTotal : SearchCut::FullPage);
        if (j->reply) j->reply->abort();
        for (const auto &r : std::as_const(j->detailReplies)) if (r) r->abort();
        delete j;
    }
}

void HttpIndexProvider::cancelAll()
{
    const auto jobs = m_jobs.values();
    m_jobs.clear();
    m_queue.clear();
    for (Job *j : jobs) {
        if (j->reply) j->reply->abort();
        for (const auto &r : std::as_const(j->detailReplies)) if (r) r->abort();
        delete j;
    }
}

void HttpIndexProvider::stopPaging(quint32 searchId, int limit)
{
    for (Job *j : std::as_const(m_jobs))
        if (!j->probe && j->searchId == searchId) j->stoppedByLimit = limit;
}

void HttpIndexProvider::reportCut(Job *j, SearchCut::Reason reason, int limit)
{
    if (j->probe || j->cutSent) return;
    j->cutSent = true;
    SearchCut c;
    c.reason = reason;
    c.total = j->total;
    c.delivered = j->delivered;
    c.limit = limit;
    qCInfo(lcWeb) << userText(m_def.id) << "search" << j->searchId << "more exist: reason" << int(reason) << "total" << j->total
                  << "delivered" << j->delivered << "pages" << j->pagesDone;
    emit cut(j->searchId, c);
}

void HttpIndexProvider::enqueue(quint64 serial, std::function<bool()> fn, int intervalMs)
{
    m_queue.push_back(Queued{serial, std::move(fn), intervalMs});
    if (!m_gate.isActive()) m_gate.start(0);
}

bool HttpIndexProvider::startPageOf(quint64 serial)
{
    Job *j = job(serial);
    if (!j) return false;
    startPage(j);
    return true;
}

void HttpIndexProvider::pumpQueue()
{
    for (;;) {
        // drop entries of cancelled jobs
        while (!m_queue.empty() && !m_jobs.contains(m_queue.front().serial)) m_queue.pop_front();
        if (m_queue.empty()) return;
        const int gap = gapOf(m_queue.front());
        if (gap > 0 && goingOut()) return;      // [macsafe-618] paced: the ones before must be out first (wentOut() pumps again)
        if (m_running >= kMaxRunning) return;   // [maps-618] the end of one of them pumps again (send())
        const qint64 since = m_lastRequest.isValid() ? m_lastRequest.elapsed() : LLONG_MAX;
        if (since < gap) {
            m_gate.start(int(gap - since));
            return;
        }
        auto fn = std::move(m_queue.front().start);
        m_queue.pop_front();
        const quint64 before = m_wentOut;
        const qsizetype goingBefore = m_goingOut.size();
        if (fn()) {   // a request went out, or is on its way (its name, its host): the next one waits its interval from then
            const bool going = goingOut() && m_goingOut.size() > goingBefore;   // wentOut() starts the interval then
            if (!going && m_wentOut == before) m_lastRequest.start();          // refused at once: counted as sent, as before
            paceNext();
            return;
        }
    }
}

int HttpIndexProvider::gapOf(const Queued &q) const
{
    return q.intervalMs >= 0 ? q.intervalMs : m_def.minIntervalMs;
}

bool HttpIndexProvider::goingOut()
{
    m_goingOut.removeIf([](const QPointer<WebSending> &p) { return p.isNull(); });   // aborted, or refused at once
    return !m_goingOut.isEmpty();
}

void HttpIndexProvider::paceNext()
{
    if (m_queue.empty() || m_gate.isActive()) return;
    const int gap = gapOf(m_queue.front());
    if (gap > 0 && goingOut()) return;   // wentOut() of the last one calls again
    m_gate.start(qMax(0, gap));
}

void HttpIndexProvider::wentOut(WebSending *s)
{
    m_goingOut.removeIf([s](const QPointer<WebSending> &p) { return p.isNull() || p == s; });
    m_lastRequest.start();
    ++m_wentOut;
    paceNext();
}

// ---------------------------------------------------------------- [maps-618] HostSlots
bool HostSlots::acquire(const QString &host, QObject *owner, std::function<void()> start)
{
    Host &h = m_hosts[host];
    if (h.running < kRunning && h.waiting.empty()) {
        ++h.running;
        start();
        return true;
    }
    if (int(h.waiting.size()) >= kWaiting) return false;
    h.waiting.emplace_back(owner, std::move(start));
    return true;
}

void HostSlots::release(const QString &host)
{
    auto it = m_hosts.find(host);
    if (it == m_hosts.end()) return;
    if (it->running > 0) --it->running;
    while (it->running < kRunning && !it->waiting.empty()) {
        auto next = std::move(it->waiting.front());
        it->waiting.pop_front();
        if (!next.first) continue;   // given up while it waited
        ++it->running;
        next.second();               // may release() again (refused): `it` is looked up anew
        it = m_hosts.find(host);
        if (it == m_hosts.end()) return;
    }
    if (it->running == 0 && it->waiting.empty()) m_hosts.erase(it);
}

void meterReply(QNetworkReply *reply, mx::RateLimiter *limiter, qint64 requestBytes)
{
    if (!reply || !limiter) return;
    // [bw-2] index queries are search: counted for the graph, never charged to the transfer limits
    limiter->accountExempt(mx::RateLimiter::Up, mx::Net::Web, requestBytes, 0);   // request line + headers (estimate)
    auto last = std::make_shared<qint64>(0);
    QObject::connect(reply, &QNetworkReply::downloadProgress, reply, [limiter, last](qint64 got, qint64) {
        if (got > *last) { limiter->accountExempt(mx::RateLimiter::Down, mx::Net::Web, got - *last, 0); *last = got; }
    });
}

bool redirectAllowed(const QUrl &from, const QUrl &to)
{
    if (!isWebUrl(to)) return false;   // file:, qrc:, data: ... never
    if (mx::netpolicy::hostClassOf(from) != mx::netpolicy::hostClassOf(to)) return false;   // one side only
    return !(from.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) == 0
             && to.scheme().compare(QLatin1String("http"), Qt::CaseInsensitive) == 0);   // no less safe (as Qt's NoLessSafeRedirectPolicy)
}

WebRefusal webRefusal(const QUrl &url, const WebGate &gate)
{
    if (!isWebUrl(url)) return WebRefusal::NotWeb;
    if (gate.hasSide && mx::netpolicy::hostClassOf(url) != gate.side) return WebRefusal::OtherSide;
    return WebRefusal::None;
}

namespace {
// [maps-618] the words of a request not sent because HostSlots::kWaiting requests wait for its host already
TypedText hostBusyText()
{
    /*: Networks page and Connection Test, a web torrent index: OctoMX did not send this request because too many
        requests of the user's indexes already wait for the same site (more than 256) */
    return MX_TT("not sent: too many requests to this site are waiting");
}

void logRefusal(const WebGate &gate, WebRefusal why)
{
    if (gate.who.isEmpty()) return;
    const bool outside = gate.side == mx::netpolicy::HostClass::Outside;
    switch (why) {
    case WebRefusal::NotWeb:
        qCInfo(lcWeb) << userText(gate.who) << "not sent: not an http(s) link";
        break;
    case WebRefusal::OtherSide:
    case WebRefusal::NameIsLocal:
    case WebRefusal::NameIsOutside:
        if (why == WebRefusal::NameIsLocal || (outside && why == WebRefusal::OtherSide))
            qCInfo(lcWeb) << userText(gate.who) << "not sent: an index of the internet cannot ask this computer or its network";
        else
            qCInfo(lcWeb) << userText(gate.who) << "not sent: an index of this computer or its network cannot ask the internet";
        break;
    case WebRefusal::NameNotFound:
        qCInfo(lcWeb) << userText(gate.who) << "not sent: the name was not found";
        break;
    case WebRefusal::HostBusy:
        qCInfo(lcWeb) << userText(gate.who) << "not sent: too many requests wait for its host";
        break;
    case WebRefusal::None:
        break;
    }
}

// [maps-618] the words of a request refused for its side: those of a definition that mixes the two (provider_def.cpp)
TypedText sidesText(const QString &id)
{
    return MX_TT("%1: an index cannot mix addresses of this computer or its network with addresses on the internet").user(id);
}

bool isAddress(const QString &host)
{
    QHostAddress a;
    return a.setAddress(host);
}
} // namespace

#ifdef MX_TEST_HOOKS
namespace {
LookUpForTests &lookUpForTests()
{
    static LookUpForTests f;
    return f;
}
} // namespace
#endif

bool setLookUpForTests(LookUpForTests f)
{
#ifdef MX_TEST_HOOKS
    lookUpForTests() = std::move(f);
    return true;
#else
    Q_UNUSED(f)
    return false;
#endif
}

void lookUpSide(const QUrl &url, mx::netpolicy::HostClass side, QObject *ctx, std::function<void(WebRefusal)> then, int limitMs)
{
    using mx::netpolicy::HostClass;
    if (mx::netpolicy::hostClassOf(url) != side) { then(WebRefusal::OtherSide); return; }
    if (isAddress(url.host())) { then(WebRefusal::None); return; }
    const int port = url.port(url.scheme().compare(QLatin1String("https"), Qt::CaseInsensitive) == 0 ? 443 : 80);
    // [macsafe-618] one answer only: the resolver's, or "not found" when it has not answered within limitMs (a late
    // answer is dropped; it is not kept as a failure anywhere, and Qt's cache keeps only names that were found)
    auto answered = std::make_shared<bool>(false);
    QTimer::singleShot(qMax(1, limitMs), ctx, [then, answered] {
        if (*answered) return;
        *answered = true;
        then(WebRefusal::NameNotFound);
    });
    auto judge = [then, port, side, answered](const QList<QHostAddress> &addresses) {
        if (*answered) return;
        *answered = true;
        if (addresses.isEmpty()) { then(WebRefusal::NameNotFound); return; }
        for (const QHostAddress &a : addresses)
            if (mx::netpolicy::addressClass(a, port) != side) {
                then(side == HostClass::Outside ? WebRefusal::NameIsLocal : WebRefusal::NameIsOutside);
                return;
            }
        then(WebRefusal::None);
    };
#ifdef MX_TEST_HOOKS
    if (const LookUpForTests &f = lookUpForTests()) {   // [macsafe-618] the test's resolver: later, and with ctx alive only
        const QPointer<QObject> alive(ctx);
        f(url.host(), [alive, judge](const QList<QHostAddress> &addresses) {
            if (alive) QMetaObject::invokeMethod(alive.data(), [judge, addresses] { judge(addresses); }, Qt::QueuedConnection);
        });
        return;
    }
#endif
    QHostInfo::lookupHost(url.host(), ctx, [judge](const QHostInfo &hi) {
        judge(hi.error() == QHostInfo::NoError ? hi.addresses() : QList<QHostAddress>());
    });
}

void WebSending::abort()
{
    if (reply) reply->abort();
    else deleteLater();   // still looking the name up: nothing was sent, nothing is called back
}

QNetworkReply *sendWebRequest(QNetworkAccessManager *nam, QNetworkRequest req, const QString &method, const QByteArray &body,
                              const WebGate &gate, WebRefusal *why)
{
    const WebRefusal refused = nam ? webRefusal(req.url(), gate) : WebRefusal::NotWeb;
    if (why) *why = refused;
    if (refused != WebRefusal::None) {
        logRefusal(gate, refused);
        return nullptr;
    }
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::UserVerifiedRedirectPolicy);
    req.setMaximumRedirectsAllowed(5);
    QNetworkReply *reply = method == QLatin1String("POST") ? nam->post(req, body) : nam->get(req);
    // where the request is now: Qt has set reply->url() to the target already when it asks (QNetworkReply::redirected)
    auto at = std::make_shared<QUrl>(req.url());
    QObject::connect(reply, &QNetworkReply::redirected, reply, [reply, at, gate](const QUrl &toIn) {
        const QUrl to = at->resolved(toIn);
        if (!redirectAllowed(*at, to)) {
            if (mx::netpolicy::hostClassOf(*at) != mx::netpolicy::hostClassOf(to)) logRefusal(gate, WebRefusal::OtherSide);
            reply->abort();   // finished with OperationCanceledError: nothing of the other place is read
            return;
        }
        auto follow = [reply, at, to, gate](WebRefusal r) {
            if (r != WebRefusal::None) {
                logRefusal(gate, r);
                reply->abort();
                return;
            }
            *at = to;
            emit reply->redirectAllowed();
        };
        if (gate.lookUp && !isAddress(to.host()))
            lookUpSide(to, gate.hasSide ? gate.side : mx::netpolicy::hostClassOf(to), reply, follow);
        else
            follow(WebRefusal::None);
    });
    return reply;
}

WebSending *HttpIndexProvider::send(const QNetworkRequest &reqIn, const QString &method, const QByteArray &body, int maxBytes,
                                    std::function<void(QNetworkReply *, bool, WebRefusal)> done, WebRefusal *why)
{
    QNetworkRequest req = reqIn;
    if (!m_env->userAgent.isEmpty()) req.setHeader(QNetworkRequest::UserAgentHeader, m_env->userAgent);
    WebGate gate;
    gate.who = m_def.id;
    gate.hasSide = true;
    gate.side = m_def.side;
    gate.lookUp = !m_env->namesByProxy;
    const WebRefusal now = m_env->nam ? webRefusal(req.url(), gate) : WebRefusal::NotWeb;
    if (why) *why = now;
    if (now != WebRefusal::None) {   // [maps-618] nothing leaves
        logRefusal(gate, now);
        return nullptr;
    }
    auto *sending = new WebSending(this);
    // [maps-618] on its way until it is gone (kMaxRunning): its end lets the queue go on
    ++m_running;
    m_goingOut << QPointer<WebSending>(sending);   // [macsafe-618] a paced request waits until this is out (fire) or refused
    connect(sending, &QObject::destroyed, this, [this] {
        --m_running;
        if (!m_queue.empty() && !m_gate.isActive()) m_gate.start(0);
    });
    const std::weak_ptr<HostSlots> hosts = m_env->hosts;
    const QString hostKey = req.url().host().toLower();
    auto refuse = [this, sending, done, gate](WebRefusal why) {   // only after a lookup or a wait: never during send()
        logRefusal(gate, why);
        wentOut(sending);   // [macsafe-618] its turn is over
        sending->deleteLater();
        done(nullptr, false, why);
    };
    // the request itself, once its host has a free slot (HostSlots)
    auto fire = [this, sending, req, method, body, maxBytes, done, gate, hosts, hostKey, refuse] {
        wentOut(sending);   // [macsafe-618] the interval of the next request counts from the moment this one goes out
        WebRefusal refused = WebRefusal::None;
        QNetworkReply *reply = sendWebRequest(m_env->nam, req, method, body, gate, &refused);
        if (!reply) {
            if (const auto h = hosts.lock()) h->release(hostKey);
            sending->deleteLater();
            done(nullptr, false, refused);
            return;
        }
        // the slot is given back when the reply ends, whoever still listens (reply as the context)
        connect(reply, &QNetworkReply::finished, reply, [hosts, hostKey] {
            if (const auto h = hosts.lock()) h->release(hostKey);
        });
        sending->reply = reply;
        meterReply(reply, m_env->limiter, req.url().toEncoded().size() + 300 + body.size());
        auto tooLarge = std::make_shared<bool>(false);
        connect(reply, &QNetworkReply::metaDataChanged, reply, [reply, maxBytes, tooLarge] {
            const qint64 len = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
            if (len > maxBytes) { *tooLarge = true; reply->abort(); }
        });
        connect(reply, &QNetworkReply::downloadProgress, reply, [reply, maxBytes, tooLarge](qint64 got, qint64) {
            if (got > maxBytes && !*tooLarge) { *tooLarge = true; reply->abort(); }
        });
        if (!m_env->verifyTls)
            connect(reply, &QNetworkReply::sslErrors, reply, [reply](const QList<QSslError> &) { reply->ignoreSslErrors(); });
        connect(reply, &QNetworkReply::finished, this, [reply, tooLarge, done, sending] {
            done(reply, *tooLarge, WebRefusal::None);
            reply->deleteLater();
            sending->deleteLater();
        });
    };
    auto go = [sending, hosts, hostKey, fire, refuse](WebRefusal looked) {
        if (looked != WebRefusal::None) { refuse(looked); return; }
        const auto h = hosts.lock();
        if (!h || !h->acquire(hostKey, sending, fire)) refuse(WebRefusal::HostBusy);
    };
    // [maps-618] a name is looked up before anything is sent (lookUpSide()); an address is not
    if (gate.lookUp && !isAddress(req.url().host())) {
        // [macsafe-618] within the request's own timeout, at most kLookUpLimitMs
        const int limit = req.transferTimeout() > 0 ? qMin(req.transferTimeout(), kLookUpLimitMs) : kLookUpLimitMs;
        lookUpSide(req.url(), gate.side, sending, go, limit);
        return sending;
    }
    if (!m_env->hosts->acquire(hostKey, sending, fire)) {   // refused at once: nothing is called back
        if (why) *why = WebRefusal::HostBusy;
        logRefusal(gate, WebRefusal::HostBusy);
        delete sending;
        return nullptr;
    }
    return sending;
}

void HttpIndexProvider::startPage(Job *j)
{
    if (j->stoppedByLimit >= 0 && j->pagesDone > 0) {   // [iss-2] the search takes no more from us
        j->nextWanted = false;
        reportCut(j, SearchCut::OurLimit, j->stoppedByLimit);
        finishJob(j, true, QString());
        return;
    }
    const QString url = expandRequest(j->def.url, j->def, j->q, j->page, true);
    QNetworkRequest req{QUrl(url, QUrl::TolerantMode)};
    if (!isWebUrl(req.url())) { finishJob(j, false, MX_TR("invalid URL")); return; }   // [maps-618] send() checks it again
    req.setTransferTimeout(j->def.timeoutMs);
    for (auto it = j->def.headers.constBegin(); it != j->def.headers.constEnd(); ++it)
        req.setRawHeader(it.key().toUtf8(), it.value().toUtf8());
    QByteArray body;
    if (j->def.method == QLatin1String("POST")) {
        body = expandRequest(j->def.body, j->def, j->q, j->page, false).toUtf8();
        req.setHeader(QNetworkRequest::ContentTypeHeader,
                      j->def.contentType.isEmpty() ? QStringLiteral("application/json") : j->def.contentType);
    }
    const quint64 serial = j->serial;
    auto timer = std::make_shared<QElapsedTimer>();
    timer->start();
    qCDebug(lcWeb) << userText(m_def.id) << "GET" << userText(req.url().toString(QUrl::RemoveUserInfo));
    if (!j->probe && j->pagesDone == 0) emit asked(j->searchId);   // [maps-1]
    WebRefusal refused = WebRefusal::None;
    j->reply = send(req, j->def.method, body, j->def.maxBytes, [this, serial, timer](QNetworkReply *r, bool tooLarge, WebRefusal why) {
        pageFinished(serial, r, tooLarge, why, timer->elapsed());
    }, &refused);
    if (!j->reply)   // [maps-618] refused by send()
        finishJob(j, false, refused == WebRefusal::NotWeb     ? MX_TR("invalid URL")
                            : refused == WebRefusal::HostBusy ? hostBusyText().english()
                                                              : sidesText(m_def.id).english());
}

void HttpIndexProvider::pageFinished(quint64 serial, QNetworkReply *reply, bool tooLarge, WebRefusal refused, qint64 latency)
{
    Job *j = job(serial);
    if (!j) return;
    j->reply = nullptr;
    if (!reply) {   // [maps-618] not sent: refused after the lookup of its name
        TypedText err;
        FailKind kind = FailKind::Refused;
        if (refused == WebRefusal::NameNotFound) {
            kind = classifyFailure(int(QNetworkReply::HostNotFoundError), 0, QByteArray(), QByteArray(), &err);
        } else if (refused == WebRefusal::HostBusy) {
            kind = FailKind::SlowDown;
            err = hostBusyText();
        } else {
            err = sidesText(m_def.id);
        }
        markFailed(err, int(latency), 0, kind);
        finishJob(j, j->anyOk, err.english());
        return;
    }
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (tooLarge) {
        const TypedText err = MX_TT("response larger than %1").arg(mx::typedNoun(j->def.maxBytes, MX_TR("byte")));
        markFailed(err, int(latency), 0, FailKind::Broken);
        finishJob(j, j->anyOk, err.english());
        return;
    }
    if (reply->error() != QNetworkReply::NoError) {
        // [small-604] #52 words that say what can be known: not reachable from this connection (a provider's block
        // or a site that is down), refused by the site or its bot protection, or an error of the site
        TypedText err;
        const FailKind kind = classifyFailure(int(reply->error()), status, reply->rawHeader("cf-mitigated"),
                                              reply->rawHeader("Server"), &err);
        int minBackoff = 0;
        if (status == 429) {   // [diag-1] "too many requests": at least Retry-After, at least 5 minutes
            const int ra = reply->rawHeader("Retry-After").trimmed().toInt();
            minBackoff = qBound(300, ra, 3600);
        }
        markFailed(err, int(latency), minBackoff, kind);
        qCInfo(lcWeb) << userText(m_def.id) << "failed:" << err.logged();
        finishJob(j, j->anyOk, err.english());
        return;
    }
    const QByteArray body = reply->readAll();
    // [small-604] #52 a challenge page answered with 200 (DDoS-Guard does so) cannot be parsed: say whose it is
    j->behindProtection = reply->rawHeader("cf-mitigated").trimmed().toLower() == "challenge"
                          || reply->rawHeader("Server").trimmed().toLower().startsWith("ddos-guard");
    ProviderDef def = j->def;
    auto *watcher = new QFutureWatcher<ParseResult>(this);
    connect(watcher, &QFutureWatcher<ParseResult>::finished, this, [this, watcher, serial, latency] {
        const ParseResult res = watcher->result();
        watcher->deleteLater();
        parsed(serial, res, latency);
    });
    watcher->setFuture(QtConcurrent::run([def, body] { return parseResponse(def, body); }));
}

void HttpIndexProvider::parsed(quint64 serial, const ParseResult &res, qint64 latency)
{
    Job *j = job(serial);
    if (!j) return;
    if (!res.ok) {
        if (j->behindProtection)   // [small-604] #52
            markFailed(MX_TT("refused by the site's bot protection"), int(latency), 0, FailKind::Protected);
        else
            markFailed(res.why, int(latency), 0, FailKind::Broken);
        qCInfo(lcWeb) << userText(m_def.id) << "unparsable response:" << userText(res.error);   // [maps-618] it may quote the response
        finishJob(j, j->anyOk, res.error);
        return;
    }
    j->anyOk = true;
    if (res.total >= 0) j->total = res.total;   // [iss-2]
    markOk(int(latency), res.records.size());
    if (res.skipped > 0) qCDebug(lcWeb) << userText(m_def.id) << "skipped" << res.skipped << "of" << res.rawItems << "rows";
    if (j->probe) { finishJob(j, true, QString()); return; }
    // [iss-2] the details requests (one per item) only for the first page: later pages cost the index
    // one request each, not one per row
    if (j->def.details.valid() && !res.records.isEmpty() && j->def.details.maxItems > 0 && j->pagesDone == 0) {
        runDetails(serial, res.records, res.contexts, res.rawItems, res.hasNext);
        return;
    }
    deliver(j, res.records, res.rawItems, res.hasNext);
}

void HttpIndexProvider::runDetails(quint64 serial, QList<TorrentRecord> records, QList<ItemContext> contexts, int rawItems, int hasNext)
{
    Job *j = job(serial);
    if (!j) return;
    struct State {
        QList<TorrentRecord> records;
        int pending = 0;
        int rawItems = 0;
        int hasNext = -1;
        QDeadlineTimer window;
    };
    auto st = std::make_shared<State>();
    st->records = records;
    st->rawItems = rawItems;
    st->hasNext = hasNext;
    // a request planned within the window (below) is not dropped because a timer fired late: the deadline has a second
    // more; it ends those the queue held up (two running, slow answers)
    st->window = QDeadlineTimer(kDetailsWindowMs + 1000);
    // [maps-618] one details request after the other through the queue of the index, as its pages: the details interval
    // (details.minIntervalMs, else limits.minIntervalMs) between their starts, at most kMaxRunning at once. Those that
    // could not start within kDetailsWindowMs are not asked: the k-th can start at the earliest (k + 1) intervals after
    // the page (less what passed)
    const int gap = j->def.detailsIntervalMs();
    const qint64 since = m_lastRequest.isValid() ? m_lastRequest.elapsed() : LLONG_MAX;
    const qint64 first = since >= gap ? 0 : gap - since;
    const int n = qMin(j->def.details.maxItems, records.size());
    auto ended = [this, serial, st] {
        if (--st->pending == 0)
            if (Job *jb = job(serial)) deliver(jb, st->records, st->rawItems, st->hasNext);
    };
    int skipped = 0;
    for (int i = 0; i < n; ++i) {
        if (first + qint64(st->pending) * gap > kDetailsWindowMs) { skipped = n - i; break; }
        // [maps-618] the template takes values of the response: the link is known only now, and send() refuses all
        // but http(s)
        QNetworkRequest req{QUrl(expandTemplate(j->def.details.url, contexts.at(i)), QUrl::TolerantMode)};
        if (!req.url().isValid()) continue;
        req.setTransferTimeout(j->def.details.timeoutMs);
        const ItemContext ctx = contexts.at(i);
        st->pending++;
        enqueue(serial, [this, serial, st, i, ctx, req, ended]() -> bool {
            Job *jb = job(serial);
            if (!jb) return false;
            if (st->window.hasExpired()) { ended(); return false; }   // its page waited long enough: without it
            const ProviderDef def = jb->def;
            WebSending *sending = send(req, QStringLiteral("GET"), QByteArray(), def.maxBytes,
                                       [this, st, i, ctx, def, ended](QNetworkReply *r, bool tooLarge, WebRefusal) {
                if (!r || tooLarge || r->error() != QNetworkReply::NoError) { ended(); return; }   // r: nullptr when refused after a lookup
                // [maps-618] read off the GUI thread as a page is; the search or the index may be gone when it is done
                const QByteArray body = r->readAll();
                const TorrentRecord rec = st->records.at(i);
                auto *watcher = new QFutureWatcher<std::pair<bool, TorrentRecord>>(this);
                connect(watcher, &QFutureWatcher<std::pair<bool, TorrentRecord>>::finished, this, [watcher, st, i, ended] {
                    const auto res = watcher->result();
                    watcher->deleteLater();
                    if (res.first) st->records[i] = res.second;
                    ended();
                });
                watcher->setFuture(QtConcurrent::run([def, ctx, body, rec] {
                    TorrentRecord out = rec;
                    const bool ok = applyDetails(def, ctx, body, &out);
                    return std::make_pair(ok, out);
                }));
            });
            if (!sending) { ended(); return false; }   // refused at once: its finished never comes
            jb->detailReplies << sending;
            return true;
        }, gap);
    }
    if (skipped > 0)
        qCInfo(lcWeb) << userText(m_def.id) << "details not asked for" << skipped << "rows: past the interval of the definition";
    if (st->pending == 0) deliver(j, st->records, st->rawItems, st->hasNext);
}

bool HttpIndexProvider::hasMoreRows(const Job *j, int rawItems, int hasNext)
{
    // [iss-2] the index's own word first (bitsearch "hasNext", Knaben / Internet Archive totals), else
    // a full last page; a page of unknown size says nothing
    if (hasNext >= 0) return hasNext == 1;
    if (j->total >= 0) return j->total > j->rawFetched;
    return j->def.pageSize > 0 && rawItems >= j->def.pageSize;
}

void HttpIndexProvider::deliver(Job *j, const QList<TorrentRecord> &records, int rawItems, int hasNext)
{
    j->detailReplies.clear();
    j->pagesDone++;
    j->delivered += records.size();
    j->rawFetched += rawItems;
    j->lastHasNext = hasNext;
    j->nextWanted = false;
    // emitting may make the plugin call stopPaging() for this search
    const quint64 serial = j->serial;
    if (!records.isEmpty()) {
        QList<TorrentRecord> tagged = records;
        tagQueryCategory(j->def, j->q, &tagged);   // [ui-f]
        emit results(j->searchId, tagged);
        j = job(serial);
        if (!j) return;
    }
    // a page of unknown size: the next one is asked for while pages have rows (as before)
    const bool more = hasMoreRows(j, rawItems, hasNext);
    const bool tryNext = more || (hasNext < 0 && j->total < 0 && j->def.pageSize <= 0 && rawItems > 0);
    const bool limitReached = j->delivered >= j->q.maxResults;
    if (tryNext && j->pagesDone < j->def.maxPages && !limitReached && j->stoppedByLimit < 0) {
        j->page++;
        j->nextWanted = true;
        enqueue(serial, [this, serial] { return startPageOf(serial); });
        return;
    }
    if (more) {   // [iss-2] the index has more than we take
        if (j->stoppedByLimit >= 0) reportCut(j, SearchCut::OurLimit, j->stoppedByLimit);
        else if (limitReached) reportCut(j, SearchCut::OurLimit, j->q.maxResults);
        else reportCut(j, j->total >= 0 || hasNext == 1 ? SearchCut::SourceTotal : SearchCut::FullPage);
    }
    finishJob(j, true, QString());
}

void HttpIndexProvider::finishJob(Job *j, bool ok, const QString &error)
{
    // [iss-2] a later page failed (HTTP error, 429, time-out of the page): the rows it would have had are missing
    if (j->nextWanted) reportCut(j, j->total >= 0 || j->lastHasNext == 1 ? SearchCut::SourceTotal : SearchCut::FullPage);
    m_jobs.remove(j->serial);
    const bool probe = j->probe;
    const quint32 id = j->searchId;
    delete j;
    if (!probe) emit finished(id, ok, error);
}

} // namespace mx::web
