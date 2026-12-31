// SPDX-License-Identifier: GPL-3.0-or-later
#include "web_plugin.h"

#include <QtCore/QDir>
#include <QtCore/QRegularExpression>

#include <algorithm>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QLoggingCategory>
#include <QtCore/QSaveFile>
#include <QtCore/QUrl>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkProxy>
#include <QtNetwork/QNetworkReply>

#include "mx/log_text.h"
#include "mx/net_policy.h"
#include "mx/settings_keys.h"
#include "mx/ui_text.h"
#include "transforms.h"
#include "web_search_plugin.h"

Q_LOGGING_CATEGORY(lcWeb, "mx.web")

static void initWebResources()
{
    Q_INIT_RESOURCE(web);
}

namespace mx {

NetworkPlugin *createWebSearchPlugin(QObject *parent)
{
    return new web::WebSearchPlugin(parent);
}

namespace web {

static constexpr int kRecentOkSecs = 30 * 60;

QString defaultUserAgent()
{
    // Several index sites refuse unknown agents; identify as a current desktop browser.
    return QStringLiteral("Mozilla/5.0 (Windows NT 10.0; Win64; x64; rv:128.0) Gecko/20100101 Firefox/128.0");
}

WebSearchPlugin::WebSearchPlugin(QObject *parent) : NetworkPlugin(parent)
{
    initWebResources();
    qRegisterMetaType<mx::web::TorrentRecord>();
    m_nam = new QNetworkAccessManager(this);
    m_nam->setAutoDeleteReplies(false);
    m_env.nam = m_nam;
    m_env.userAgent = defaultUserAgent();
    m_probeTimer.setInterval(10 * 60 * 1000);
    connect(&m_probeTimer, &QTimer::timeout, this, &WebSearchPlugin::probeStale);
    m_retryTimer.setSingleShot(true);
    connect(&m_retryTimer, &QTimer::timeout, this, &WebSearchPlugin::probeRecovered);
    m_statusTimer.setSingleShot(true);
    m_statusTimer.setInterval(200);
    connect(&m_statusTimer, &QTimer::timeout, this, [this] {
        const NetworkStatus st = status();
        emit statusChanged(st);
        emit serversChanged();
    });
}

WebSearchPlugin::~WebSearchPlugin()
{
    for (ActiveSearch *s : std::as_const(m_searches)) delete s;
    m_searches.clear();
    for (SearchBackend *b : std::as_const(m_backends)) b->cancelAll();
}

void WebSearchPlugin::init(const PluginContext &ctx)
{
    m_ctx = ctx;
    m_env.limiter = ctx.limiter;   // [glue-3]
    if (!m_ctx.dataDir.isEmpty()) QDir().mkpath(m_ctx.dataDir);
    if (m_ctx.settings) {
        connect(m_ctx.settings, &Settings::changed, this, [this](const QString &key, const QVariant &) {
            if (key.startsWith(QLatin1String("connection/proxy")) || key == wkeys::UserAgent
                || key == QLatin1String("connection/bindInterface") || key == QLatin1String("connection/ipv6")
                || key == QLatin1String(keys::http::VerifyTls))
                applyNetworkSettings();
        });
    }
    applyNetworkSettings();
    reloadProviders();
}

void WebSearchPlugin::applyNetworkSettings()
{
    Settings *s = m_ctx.settings;
    if (!s) return;
    const QString ua = s->s(wkeys::UserAgent).trimmed();
    m_env.userAgent = ua.isEmpty() ? defaultUserAgent() : ua;
    const QVariant vt = s->value(keys::http::VerifyTls);
    m_env.verifyTls = vt.isValid() ? vt.toBool() : true;

    // [net-2] the proxy, or the chosen adapter (mx/net_policy.h); never direct when either is set
    mx::netpolicy::applyTo(m_nam, s);
    // [maps-618] a proxy that looks names up: what a name resolves to is the proxy's (lookUpOutside())
    m_env.namesByProxy = mx::netpolicy::namesByProxy(s);
}

QString WebSearchPlugin::providersDir() const
{
    return m_ctx.dataDir.isEmpty() ? QString() : m_ctx.dataDir + QStringLiteral("/providers.d");
}

QStringList WebSearchPlugin::providerFiles() const
{
    QStringList files;
    if (!m_ctx.dataDir.isEmpty()) {
        files << m_ctx.dataDir + QStringLiteral("/providers.json");
        const QDir d(providersDir());
        for (const QString &f : d.entryList({QStringLiteral("*.json")}, QDir::Files, QDir::Name)) files << d.filePath(f);
    }
    return files;
}

void WebSearchPlugin::reloadProviders()
{
    const QStringList files = providerFiles();
    const ProviderSet set = loadProviders(files, m_builtinOverride);
    for (const QString &m : set.messages)
        qCWarning(lcWeb).noquote() << userPathsIn(m);   // [iss-10] the program's sentence, the folders marked; [iss-6] once: logMessage would put it in the log a second time (NetworkManager)
    QList<SearchBackend *> keep;
    QSet<QString> ids;
    QSet<QString> held;   // [localidx-618]
    for (const ProviderDef &def : set.providers) {
        ids.insert(def.id);
        HttpIndexProvider *p = nullptr;
        for (SearchBackend *b : std::as_const(m_backends))
            if (b->id() == def.id) p = qobject_cast<HttpIndexProvider *>(b);
        // [localidx-618] an index of this computer or its network from a file of the user: off until the user said yes
        // to it as it is (a no keeps it off too; the file stays)
        const bool waits = needsLocalAnswer(def) && localAnswer(def) != LocalAnswer::Allowed;
        // [localidx-618] review: one that was on and waits now sends nothing more, also of a search begun before (as
        // Switch Off, without its setting)
        if (waits && p && p->isEnabled()) switchOff(p);
        if (p) {
            p->setDef(def);
        } else {
            p = new HttpIndexProvider(def, &m_env, this);
            wireBackend(p);
        }
        if (waits) {
            held.insert(def.id);
            if (!m_heldLocal.contains(def.id))
                emit logMessage(QStringLiteral("Web search: index %1 sends its requests only to this computer or its network: it is used once you allow it in the window")
                                    .arg(userText(def.id)));
        }
        p->setEnabled(persistedEnabled(def.id, def.enabled) && !waits);
        keep << p;
    }
    for (SearchBackend *b : std::as_const(m_backends)) {
        if (keep.contains(b)) continue;
        if (!qobject_cast<HttpIndexProvider *>(b)) { keep << b; continue; }   // non-HTTP backends stay
        b->cancelAll();
        for (ActiveSearch *s : std::as_const(m_searches)) s->pending.remove(b);
        noteGone(b);   // [maps-1]
        b->deleteLater();
    }
    m_backends = keep;
    m_heldLocal = held;   // [localidx-618]
    // [maps-3] where the list offers Remove: the one rule, asked now (removeServer() asks it again before it deletes)
    m_removeStates.clear();
    for (const SearchBackend *b : std::as_const(m_backends)) noteRemoveState(b->id());
    // [maps-618] a hand-placed file may change a built-in index (an install may not): said at every load
    for (const ProviderDef &def : set.providers)
        if (!def.userDefined && def.origin != QLatin1String("builtin"))
            emit logMessage(QStringLiteral("Web search: the built-in index %1 is changed by a file of yours").arg(userText(def.id)));
    // [audit-611] the on/off of a provider that no definition names any more goes (only when every file was read
    // without a fault: a file that could not be read may name it again)
    if (m_ctx.settings && set.messages.isEmpty()) {
        QVariantMap m = m_ctx.settings->value(wkeys::ProviderEnabled).toMap();
        bool changed = false;
        for (auto it = m.begin(); it != m.end();) {
            if (!ids.contains(it.key()) && !backend(it.key())) {
                it = m.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        if (changed) m_ctx.settings->setValue(wkeys::ProviderEnabled, m);
    }
    // [localidx-618] an answer means nothing any more when its index is another definition now (a changed file: asked
    // again), is no index of the user's own network any more, or is gone (only when every file was read without a
    // fault, as above: a file that could not be read may define it again as it was)
    if (m_ctx.settings) {
        QHash<QString, const ProviderDef *> byId;
        for (const ProviderDef &def : set.providers) byId.insert(def.id, &def);
        QVariantMap answers = m_ctx.settings->value(keys::web::LocalIndexAnswers).toMap();
        bool changed = false;
        for (auto it = answers.begin(); it != answers.end();) {
            const ProviderDef *d = byId.value(it.key());
            const QVariantMap a = it.value().toMap();
            const bool same = d && a.value(QStringLiteral("sha256")).toString() == d->fingerprint;
            // [localidx-618] review: a yes for content that changed is kept only as "allowed before" (the question says
            // so); it never counts as a yes (localAnswer() compares the fingerprint), and it goes as an answer does
            const bool before = d && !same && needsLocalAnswer(*d)
                                && (a.value(QStringLiteral("allow")).toBool() || a.value(QStringLiteral("allowedBefore")).toBool());
            const bool stale = d ? !needsLocalAnswer(*d) || (!same && !before) : set.messages.isEmpty();
            if (before && a != QVariantMap{{QStringLiteral("allowedBefore"), true}}) {
                it.value() = QVariantMap{{QStringLiteral("allowedBefore"), true}};
                changed = true;
            }
            if (stale) {
                it = answers.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
        if (changed) m_ctx.settings->setValue(keys::web::LocalIndexAnswers, answers);
    }
    qCInfo(lcWeb) << "providers:" << m_backends.size();
    m_statusTimer.start();
}

void WebSearchPlugin::wireBackend(SearchBackend *b)
{
    connect(b, &SearchBackend::results, this, [this, b](quint32 id, const QList<TorrentRecord> &recs) { onResults(b, id, recs); });
    connect(b, &SearchBackend::finished, this, [this, b](quint32 id, bool ok, const QString &err) { onFinished(b, id, ok, err); });
    connect(b, &SearchBackend::healthChanged, this, [this, b] {
        m_statusTimer.start();
        updateOffline(b);   // [small-604] review: before the retry is planned (it may shorten the back-offs)
        scheduleRetry();    // [small-604]
    });
    // [iss-2] "this index had more": the search page names it in the tool tip of its status line
    connect(b, &SearchBackend::cut, this, [this, b](quint32 id, const SearchCut &cut) {
        SearchCut c = cut;
        c.net = Net::Web;
        if (c.source.isEmpty()) c.source = b->displayName();
        noteMore(b, id);   // [maps-1]
        emit searchCut(id, c);
    });
    connect(b, &SearchBackend::asked, this, [this, b](quint32 id) { noteAsked(b, id); });   // [maps-1]
}

void WebSearchPlugin::addBackend(SearchBackend *b)
{
    b->setParent(this);
    b->setEnabled(persistedEnabled(b->id(), b->isEnabled()));
    wireBackend(b);
    m_backends << b;
    m_statusTimer.start();
}

SearchBackend *WebSearchPlugin::backend(const QString &id) const
{
    for (SearchBackend *b : m_backends)
        if (b->id() == id) return b;
    return nullptr;
}

bool WebSearchPlugin::persistedEnabled(const QString &id, bool def) const
{
    if (!m_ctx.settings) return def;
    const QVariantMap m = m_ctx.settings->value(wkeys::ProviderEnabled).toMap();
    auto it = m.constFind(id);
    return it == m.constEnd() ? def : it.value().toBool();
}

// [localidx-618] the user's answer for this definition as it is now: an answer about other content of the same id is none
WebSearchPlugin::LocalAnswer WebSearchPlugin::localAnswer(const ProviderDef &d) const
{
    if (!m_ctx.settings || d.fingerprint.isEmpty()) return LocalAnswer::None;
    const QVariantMap a = m_ctx.settings->value(keys::web::LocalIndexAnswers).toMap().value(d.id).toMap();
    if (a.value(QStringLiteral("sha256")).toString() != d.fingerprint) return LocalAnswer::None;
    return a.value(QStringLiteral("allow")).toBool() ? LocalAnswer::Allowed : LocalAnswer::Refused;
}

void WebSearchPlugin::answerLocalIndexes(const QMap<QString, QString> &keyById, bool allow)
{
    if (!m_ctx.settings) return;
    QVariantMap answers = m_ctx.settings->value(keys::web::LocalIndexAnswers).toMap();
    bool changed = false;
    for (auto it = keyById.cbegin(); it != keyById.cend(); ++it) {
        auto *index = qobject_cast<HttpIndexProvider *>(backend(it.key()));
        // only an index that waits, and only for the definition the user was asked about: a file changed meanwhile is
        // another definition, and the window asks about it again
        if (!index || !m_heldLocal.contains(it.key()) || it.value().isEmpty() || index->def().fingerprint != it.value()) continue;
        const ProviderDef &d = index->def();
        answers.insert(d.id, QVariantMap{{QStringLiteral("sha256"), d.fingerprint}, {QStringLiteral("allow"), allow}});
        changed = true;
        if (!allow) {
            emit logMessage(QStringLiteral("Web search: index %1 of this computer or its network refused by the user: it stays off").arg(userText(d.id)));
            continue;
        }
        emit logMessage(QStringLiteral("Web search: index %1 of this computer or its network allowed by the user").arg(userText(d.id)));
        m_heldLocal.remove(d.id);
        index->setEnabled(persistedEnabled(d.id, d.enabled));
        if (m_running && index->isEnabled()) index->probe();
    }
    if (changed) m_ctx.settings->setValue(keys::web::LocalIndexAnswers, answers);
    m_statusTimer.start();
}

void WebSearchPlugin::persistEnabled(const QString &id, bool on)
{
    if (!m_ctx.settings) return;
    QVariantMap m = m_ctx.settings->value(wkeys::ProviderEnabled).toMap();
    m.insert(id, on);
    m_ctx.settings->setValue(wkeys::ProviderEnabled, m);
}

QStringList WebSearchPlugin::trackers() const
{
    if (!m_ctx.settings) return {};
    const QStringList own = m_ctx.settings->sl(wkeys::Trackers);
    if (!own.isEmpty()) return own;
    return m_ctx.settings->sl(keys::bt::ExtraTrackers);
}

FilterOptions WebSearchPlugin::filterFor(SearchBackend *b) const
{
    FilterOptions o;
    if (auto *h = qobject_cast<HttpIndexProvider *>(b)) o.matchName = h->def().matchName;
    o.adultFilter = m_ctx.settings && m_ctx.settings->b(keys::search::AdultFilter);
    if (o.adultFilter) {
        o.adultKeywords = m_ctx.settings->sl(wkeys::AdultKeywords);
        if (o.adultKeywords.isEmpty()) o.adultKeywords = defaultAdultKeywords();
    }
    return o;
}

void WebSearchPlugin::start()
{
    m_running = true;
    m_probeTimer.start();
    const bool probe = !m_ctx.settings || !m_ctx.settings->value(wkeys::ProbeOnStart).isValid()
                       || m_ctx.settings->b(wkeys::ProbeOnStart);
    if (probe) {
        m_probing = true;
        // a little later, so an immediate search is not slowed down by the health checks
        QTimer::singleShot(3000, this, [this] {
            if (m_running) probeStale();
        });
    }
    // [small-604] review: the indexes failing now (a restart for a new adapter or connection setting) are asked once,
    // a second later; nothing to do on a first start
    QStringList failing;
    for (SearchBackend *b : std::as_const(m_backends))
        if (b->isEnabled() && b->isFailing() && b->canProbe()) failing << b->id();
    if (!failing.isEmpty()) QTimer::singleShot(1000, this, [this, failing] { probeFailingNow(failing); });
    m_statusTimer.start();
}

void WebSearchPlugin::probeStale()
{
    const QDateTime now = QDateTime::currentDateTimeUtc();
    for (SearchBackend *b : std::as_const(m_backends)) {
        if (!b->isEnabled() || b->isBackingOff()) continue;
        const BackendHealth &h = b->health();
        if (h.lastAttempt.isValid() && h.lastAttempt.secsTo(now) < kRecentOkSecs / 2) continue;
        b->probe();
    }
    m_statusTimer.start();
}

// [small-604] #52 An index whose last request failed is left out of searches: a search never waits for one that
// does not answer (12 s before) and a blocked index is not asked at every search. When its back-off ends (30 s,
// doubling, at most 6 h), one probe asks it again; a probe that gets an answer brings it back into searches.
// A backend that cannot be probed (no probe query) is asked by searches again when its back-off ends, as before.
bool WebSearchPlugin::searchable(const SearchBackend *b) const
{
    if (!b->isEnabled()) return false;
    if (m_offline) return true;   // [small-604] review: no index answers: a search asks them all the same
    if (b->isBackingOff()) return false;
    return !(b->isFailing() && b->canProbe());
}

// [small-604] review: when every enabled index fails as not reachable, it is our connection (offline, asleep, a VPN
// or router down), not the indexes. Then no back-off grows past kOfflineBackoffSecs and a search asks them all; the
// first answer of any kind (an HTTP error is an answer too) brings every other index's probe forward, once. An index
// that fails while another answers keeps its long back-off.
static constexpr int kOfflineBackoffSecs = 120;

bool WebSearchPlugin::noIndexAnswers() const
{
    int enabled = 0;
    for (const SearchBackend *b : std::as_const(m_backends)) {
        if (!b->isEnabled()) continue;
        ++enabled;
        if (!b->isFailing() || b->health().lastKind != FailKind::Unreachable) return false;
    }
    return enabled > 0;
}

void WebSearchPlugin::updateOffline(SearchBackend *changed)
{
    if (noIndexAnswers()) {
        if (!m_offline) qCInfo(lcWeb) << "no index answers: the connection, not the indexes; asked again within" << kOfflineBackoffSecs << "s";
        m_offline = true;
        for (SearchBackend *b : std::as_const(m_backends)) b->capBackoff(kOfflineBackoffSecs);
        return;
    }
    if (!m_offline) return;
    // only an answer ends it: not an index switched off or on (its health reset), not one more "not reachable"
    const BackendHealth &h = changed->health();
    if (!changed->isEnabled() || !h.lastAttempt.isValid()) return;
    if (changed->isFailing() && h.lastKind == FailKind::Unreachable) return;
    m_offline = false;
    if (!m_running) return;
    qCInfo(lcWeb) << userText(changed->id()) << "answers again: the other indexes are asked now";
    for (SearchBackend *b : std::as_const(m_backends))
        if (b != changed && b->isEnabled() && b->isFailing() && b->canProbe()) b->probe();
}

// [small-604] review: the plugin starts again (also when the core restarts it for a new adapter or connection setting):
// every failing index is asked once, whatever its back-off
void WebSearchPlugin::probeFailingNow(const QStringList &ids)
{
    if (!m_running) return;
    for (SearchBackend *b : std::as_const(m_backends))
        if (ids.contains(b->id()) && b->isEnabled() && b->isFailing() && b->canProbe()) b->probe();
}

void WebSearchPlugin::scheduleRetry()
{
    if (!m_running) return;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    qint64 next = -1;
    for (SearchBackend *b : std::as_const(m_backends)) {
        if (!b->isEnabled() || !b->isFailing() || !b->canProbe()) continue;
        const QDateTime until = b->health().backoffUntil;
        const qint64 ms = until.isValid() ? qMax<qint64>(0, now.msecsTo(until)) : 0;
        if (next < 0 || ms < next) next = ms;
    }
    if (next < 0) { m_retryTimer.stop(); return; }
    const int ms = int(qMin<qint64>(next + 100, 24LL * 3600 * 1000));
    if (m_retryTimer.isActive() && m_retryTimer.remainingTime() <= ms) return;
    m_retryTimer.start(ms);
}

void WebSearchPlugin::probeRecovered()
{
    if (!m_running) return;
    for (SearchBackend *b : std::as_const(m_backends)) {
        if (!b->isEnabled() || !b->isFailing() || !b->canProbe() || b->isBackingOff()) continue;
        qCInfo(lcWeb) << userText(b->id()) << "asked again after" << b->health().consecutiveFailures << "failures";
        b->probe();
    }
}

void WebSearchPlugin::stop()
{
    m_running = false;
    m_probing = false;
    m_probeTimer.stop();
    m_retryTimer.stop();
    const QList<quint32> ids = m_searches.keys();
    for (quint32 id : ids) finishSearch(id);
    for (SearchBackend *b : std::as_const(m_backends)) b->cancelAll();
    m_statusTimer.start();
}

// [small-604] #52 the short result of a failing index in the Connection Test
static TypedText failureResult(FailKind k)
{
    switch (k) {
    case FailKind::Unreachable:
        return MX_TT("Not reachable");
    case FailKind::Protected:
    case FailKind::Refused:
        return MX_TT("Refused");
    default:
        return MX_TT("Fails");
    }
}

// [small-604] #52 what a failing index means for the user, by the kind of its last failure
static TypedText failureAdvice(const BackendHealth &h)
{
    if (h.lastKind == FailKind::SlowDown || h.lastError.contains(QLatin1String("429")))
        return MX_TT("This torrent index asks for fewer requests: OctoMX waits a few minutes before asking it again. The other indexes still work.");
    switch (h.lastKind) {
    case FailKind::Unreachable:
        /*: Connection Test, a web torrent index that gives no answer to this computer */
        return MX_TT("This torrent index cannot be reached from your connection. Most often the internet provider blocks it; "
                     "it may also be down. OctoMX leaves it out of searches and tries it again by itself, less often each time "
                     "(at most every 6 hours). The other indexes still work.");
    case FailKind::Protected:
        /*: Connection Test, a web torrent index whose anti-bot service (e.g. Cloudflare) refuses OctoMX */
        return MX_TT("The site's bot protection refuses OctoMX from your connection. OctoMX does not try to get around it: "
                     "it leaves the index out of searches and tries it again by itself, less often each time. The other indexes still work.");
    case FailKind::Refused:
        return MX_TT("This torrent index refuses requests from your connection. OctoMX leaves it out of searches and tries it "
                     "again by itself, less often each time. The other indexes still work.");
    case FailKind::Broken:
    default:
        /*: Connection Test, a web torrent index that answers, but with an error or a page OctoMX cannot read */
        return MX_TT("This torrent index answers with an error or with a page OctoMX cannot read: the site has a problem or has "
                     "changed. OctoMX leaves it out of searches and tries it again by itself. The other indexes still work.");
    }
}

// [diag-1] Connection Test: which index hosts we depend on and how the last requests went
PluginDiagnostics WebSearchPlugin::diagnostics() const
{
    PluginDiagnostics d;
    d.valid = true;
    for (SearchBackend *b : m_backends) {
        if (!b->isEnabled()) continue;
        const QString host = QUrl(b->address().section(QLatin1Char(' '), 0, 0)).host();
        if (!host.isEmpty() && !host.contains(QLatin1Char('{')) && !d.hosts.contains(host)) d.hosts << host;
        const BackendHealth &h = b->health();
        if (!h.lastAttempt.isValid()) continue;
        const bool ok = h.lastOk.isValid() && h.consecutiveFailures == 0;
        // [lang-1] review 3: typed; the index's own error (h.lastWhy) keeps its pieces
        const TypedText why = h.lastError.size() <= 80 ? h.lastWhy : TypedText::outside(h.lastError.left(80));
        d.items << DiagItem{QStringLiteral("web.index.") + b->id(), MX_TT("Index %1").user(b->displayName()),
                            ok ? DiagLevel::Ok : h.consecutiveFailures >= 3 ? DiagLevel::Limited : DiagLevel::Unknown,
                            ok ? MX_TT("Answers (%1 ms)").num(h.lastLatencyMs) : failureResult(h.lastKind),
                            ok ? (h.lastResultCount >= 0 ? MX_TT("%1 last time").arg(typedNoun(h.lastResultCount, MX_TR("result"))) : TypedText())
                            : h.lastError.contains(QLatin1String("429"))
                                ? MX_TT("%1 in a row: %2").arg(typedNoun(h.consecutiveFailures, MX_TR("failure"))).arg(MX_TT("asks us to slow down (HTTP 429)"))
                                : MX_TT("%1 in a row: %2").arg(typedNoun(h.consecutiveFailures, MX_TR("failure"))).arg(why),
                            ok ? TypedText() : failureAdvice(h)};
    }
    {   // [enc-1] which indexes are asked over HTTPS
        int https = 0, all = 0;
        for (SearchBackend *b : m_backends) {
            if (!b->isEnabled()) continue;
            ++all;
            if (b->address().startsWith(QLatin1String("https://"), Qt::CaseInsensitive)) ++https;
        }
        if (all > 0)
            d.items << DiagItem{QStringLiteral("web.encryption"), MX_TT("Encryption"), https == all ? DiagLevel::Ok : DiagLevel::Unknown,
                                MX_TT("HTTPS for %1 of %2").num(https).arg(typedNoun(all, MX_TR("index"), MX_TR("indexes"))),
                                m_env.verifyTls ? MX_TT("certificates are checked") : MX_TT("certificate checks are off (http/verifyTls)"), ShownText()};
    }
    return d;
}

NetworkStatus WebSearchPlugin::status() const
{
    NetworkStatus st;
    st.net = Net::Web;
    int enabled = 0, ok = 0, tried = 0;
    const QDateTime now = QDateTime::currentDateTimeUtc();
    for (SearchBackend *b : m_backends) {
        if (!b->isEnabled()) continue;
        ++enabled;
        const BackendHealth &h = b->health();
        if (h.lastAttempt.isValid()) ++tried;
        if (h.state == BackendState::Ok && h.lastOk.isValid() && h.lastOk.secsTo(now) < kRecentOkSecs) ++ok;
    }
    st.peers = ok;
    if (!m_running) {
        st.state = ConnState::Disconnected;
        st.statusText = MX_TT("Offline (%1)").arg(typedNoun(enabled, MX_TR("index"), MX_TR("indexes")));
    } else if (enabled == 0) {
        st.state = ConnState::Error;
        st.statusText = MX_TT("No search indexes enabled");
    } else if (ok > 0) {
        st.state = ConnState::Connected;
        st.statusText = MX_TN("%1 of %n index responding", "%1 of %n indexes responding", enabled).num(ok);
    } else if (tried < enabled) {
        st.state = ConnState::Connecting;
        st.statusText = MX_TT("Checking %1...").arg(typedNoun(enabled, MX_TR("index"), MX_TR("indexes")));
    } else {
        st.state = ConnState::Error;
        st.statusText = MX_TN("0 of %n index responding", "0 of %n indexes responding", enabled);
    }
    return st;
}

QList<ServerEntry> WebSearchPlugin::servers() const
{
    QList<ServerEntry> out;
    for (SearchBackend *b : m_backends) {
        ServerEntry e;
        e.net = Net::Web;
        e.id = b->id();
        e.name = b->displayName();
        e.address = b->address();
        TypedText desc = TypedText::outside(b->description());   // the index's host name
        // [maps-3] Remove is offered where it removes (removableFile()); [maps-618] and the list says why not
        const RemoveState rs = m_removeStates.value(b->id());
        e.isStatic = rs.reason == RemoveReason::Removable;
        e.removeReason = rs.reason;
        e.removeFile = rs.file.isEmpty() ? QString() : QFileInfo(rs.file).fileName();
        e.removeError = rs.error;
        // [localidx-618] it waits for the user's yes: asked at once when it would be on and was never answered, else
        // when it is switched on
        if (const auto *index = qobject_cast<const HttpIndexProvider *>(b); index && m_heldLocal.contains(b->id())) {
            const ProviderDef &d = index->def();
            const LocalAnswer answer = localAnswer(d);
            e.localAsk = answer == LocalAnswer::None && persistedEnabled(d.id, d.enabled) ? LocalAsk::AskNow : LocalAsk::AskBeforeOn;
            e.localAskKey = d.fingerprint;
            // [localidx-618] review: every place it would send requests to by itself (the pages and the probe: request.url;
            // a request per result: details.url; nothing else of a definition is asked without a click: homepage, result
            // links and trackers only when the user opens or downloads), and whether the user had allowed it as it was
            QStringList hosts;
            for (const QString &tmpl : {d.url, d.details.url}) {
                if (tmpl.isEmpty()) continue;
                const QUrl origin = templateOrigin(tmpl);
                const QString host = origin.host().contains(QLatin1Char(':')) ? QLatin1Char('[') + origin.host() + QLatin1Char(']') : origin.host();
                const QString place = origin.port() < 0 ? host : host + QLatin1Char(':') + QString::number(origin.port());
                if (!host.isEmpty() && !hosts.contains(place)) hosts << place;
            }
            e.localAskHost = hosts.join(QLatin1Char(' '));
            e.localAskRefused = answer == LocalAnswer::Refused;
            e.localAskChanged = answer == LocalAnswer::None && m_ctx.settings
                                && m_ctx.settings->value(keys::web::LocalIndexAnswers).toMap().value(d.id).toMap().value(QStringLiteral("allowedBefore")).toBool();
            // the state column of the row says why it is off
            desc = MX_TT("%1 (%2)").arg(desc).arg(answer == LocalAnswer::Refused ? MX_TT("not allowed by you") : MX_TT("waits for your answer"));
        }
        const BackendHealth &h = b->health();
        e.pingMs = h.lastLatencyMs;
        // [core-5] the last answer's result count is no "files" figure of the index: description only
        // [lang-1] review 3: one text; [localidx-618] review: a row that waits for the user says its reason last, alone
        if (h.lastResultCount >= 0 && e.localAsk == LocalAsk::None) desc = MX_TT("%1, %2 last search").arg(desc).arg(typedNoun(h.lastResultCount, MX_TR("result")));
        if (!b->isEnabled()) e.state = ConnState::Disconnected;
        else if (!m_running) e.state = ConnState::Disconnected;
        else if (h.state == BackendState::Ok) e.state = ConnState::Connected;
        else if (h.state == BackendState::BackingOff || h.state == BackendState::Failing) e.state = ConnState::Error;
        else e.state = ConnState::Connecting;
        if (e.state == ConnState::Error && !h.lastError.isEmpty()) desc = MX_TT("%1 (%2)").arg(desc).arg(h.lastWhy);
        e.description = desc;
        // [lang-1] a text of ours (translated where it is shown) with the host name and the words of others (an error of
        // Qt, an id of a definition) as values of someone else: shown as they are, each "hidden" under Hide Addresses
        e.ownDescription = true;
        out << e;
    }
    return out;
}

void WebSearchPlugin::connectServer(const QString &id)
{
    SearchBackend *b = backend(id);
    if (!b) return;
    if (m_heldLocal.contains(id)) {   // [localidx-618] only the user's yes in the window switches it on (answerLocalIndexes())
        emit logMessage(QStringLiteral("Web search: index %1 not switched on: it sends its requests only to this computer or its network and is used once you allow it in the window")
                            .arg(userText(id)));
        return;
    }
    // [maps-1] on already ("Try Now", a double click): it is asked once, and what is known of it stays until it answers
    const bool askOnly = b->isEnabled() && b->canProbe();
    if (askOnly) {   // [maps-618] at most once in kTryFloorMs: a press inside that time sends nothing
        const qint64 now = tryNow();
        const auto last = m_lastTry.constFind(id);
        if (last != m_lastTry.constEnd() && now - last.value() < kTryFloorMs) return;
        if (m_running) m_lastTry.insert(id, now);
    }
    b->setEnabled(true);
    if (!askOnly) b->resetHealth();
    persistEnabled(id, true);
    if (m_running) b->probe();
    m_statusTimer.start();
}

void WebSearchPlugin::disconnectServer(const QString &id)
{
    SearchBackend *b = backend(id);
    if (!b) return;
    switchOff(b);
    persistEnabled(id, false);
    m_statusTimer.start();
}

// off at once: nothing more of it is sent, the searches it was part of finish without it (its setting is not written)
void WebSearchPlugin::switchOff(SearchBackend *b)
{
    b->setEnabled(false);
    b->cancelAll();
    noteGone(b);   // [maps-1]
    for (auto it = m_searches.begin(); it != m_searches.end(); ++it) {
        if (it.value()->pending.remove(b) && it.value()->pending.isEmpty()) {
            const quint32 sid = it.key();
            QTimer::singleShot(0, this, [this, sid] { if (m_searches.contains(sid) && m_searches.value(sid)->pending.isEmpty()) finishSearch(sid); });
        }
    }
}

namespace {
// [maps-618] a link or a Windows junction: never written through, never deleted through
bool isLink(const QFileInfo &fi) { return fi.isSymLink() || fi.isJunction(); }
// [maps-618] Windows: the longest path (MAX_PATH less its end) that every program there can open
[[maybe_unused]] constexpr int kWindowsMaxPath = 259;   // used on Windows only
}

bool WebSearchPlugin::installProviderFile(const QByteArray &json, const QString &suggestedName, QString *error)
{
    // [maps-3] outside data: bounded before it is read (providerObjects() bounds the number of definitions)
    if (json.size() > kMaxProviderFileBytes) { if (error) *error = MX_TR("larger than 1 MB"); return false; }
    QString err;
    const QList<QJsonObject> objs = providerObjects(json, &err);
    if (objs.isEmpty()) { if (error) *error = err; return false; }
    // [maps-618] every definition is checked in full, whether an index of its id exists or not: an install never puts an
    // object that is no working definition on the disk. A built-in's id is refused (a file from outside would send the
    // built-in's searches to its own host); the same id twice in one file is refused (the reader would merge them)
    const QSet<QString> builtin = builtinProviderIds(m_builtinOverride);
    QStringList ids;
    for (const QJsonObject &o : objs) {
        const QString id = o.value(QLatin1String("id")).toString().trimmed();
        if (id.isEmpty()) { if (error) *error = MX_TR("provider without id"); return false; }
        if (ids.contains(id)) { if (error) *error = MX_TR("%1 is defined twice in this file").arg(outsideText(id)); return false; }
        const SearchBackend *have = backend(id);
        if (builtin.contains(id) || (have && !qobject_cast<const HttpIndexProvider *>(have))) {
            if (error) *error = MX_TR("%1 is a built-in index: a file from outside cannot change it").arg(outsideText(id));
            return false;
        }
        ProviderDef d;
        QString perr;
        if (!parseProviderDef(o, &d, &perr)) { if (error) *error = perr; return false; }
        ids << id;
    }
    const QString dir = providersDir();
    if (dir.isEmpty()) { if (error) *error = MX_TR("no data directory"); return false; }
    QDir().mkpath(dir);
    if (isLink(QFileInfo(dir))) { if (error) *error = MX_TR("the folder of your definitions is a link"); return false; }
    // (not "cannot create the folder of your definitions": "cannot create the folder of %1" of the updates reads that
    // as a value of someone else, and it stayed English; tst_lang everyCoreTextTranslatesInEveryLanguage)
    if (!QFileInfo(dir).isDir()) { if (error) *error = MX_TR("cannot create \"%1\"").arg(outsideText(QDir::toNativeSeparators(dir))); return false; }
    QString base = ids.size() == 1 ? ids.first() : QFileInfo(suggestedName).completeBaseName();
    base.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9._-]")), QStringLiteral("_"));
    // [maps-618] a pack's name comes from a link or a file name of any length: at most 64 characters (an id has no more)
    base.truncate(kMaxProviderIdLength);
    // [maps-3] nothing of the id is left (another script: "торренты" is all "_"): a fixed name; the free name rule below
    // keeps two such ids apart (index.json, index-2.json)
    static const QRegularExpression letterOrDigit(QStringLiteral("[A-Za-z0-9]"));
    if (!base.contains(letterOrDigit)) base = ids.size() == 1 ? QStringLiteral("index") : QStringLiteral("providers");
    // [maps-3] Windows: a device name (CON, NUL, COM1 ...) is the device with any extension, never a file of the folder
    static const QRegularExpression device(QStringLiteral("^(con|prn|aux|nul|com[0-9]|lpt[0-9])(\\.|$)"), QRegularExpression::CaseInsensitiveOption);
    if (device.match(base).hasMatch()) base.prepend(QLatin1Char('_'));
    if (base.startsWith(QLatin1Char('.'))) base.prepend(QLatin1Char('_'));   // a hidden file is never read (reloadProviders())
    // [maps-3] never destroy a definition this file does not replace itself: a file of that name is replaced only when
    // it is a regular file (no link) that defines no id but those coming in (an update of the user's own index) and
    // [maps-618] holds nothing but definitions (readDefinitionFile()); else the first free name: <name>-2.json ...
    const QSet<QString> incoming(ids.cbegin(), ids.cend());
    QString target, kept;
    for (int n = 1; n <= 100 && target.isEmpty(); ++n) {
        const QString path = dir + QLatin1Char('/') + base + (n == 1 ? QString() : QStringLiteral("-%1").arg(n)) + QStringLiteral(".json");
        const QFileInfo fi(path);
        if (!fi.exists() && !isLink(fi)) { target = path; break; }   // free (a dangling link is not)
        bool update = false;
        QFile old(path);
        if (!isLink(fi) && fi.isFile() && fi.size() <= kMaxProviderFileBytes && old.open(QIODevice::ReadOnly)) {
            const DefinitionFile have = readDefinitionFile(old.readAll());
            update = have.onlyDefinitions;
            for (const QString &id : have.ids) update = update && incoming.contains(id);
        }
        if (update) target = path;
        else if (kept.isEmpty()) kept = path;
    }
    if (target.isEmpty()) { if (error) *error = MX_TR("no free file name in the folder of your definitions"); return false; }
#ifdef Q_OS_WIN
    if (QDir::toNativeSeparators(target).size() > kWindowsMaxPath) {   // [maps-618] more than every program there opens
        if (error) *error = MX_TR("%1: the path is longer than Windows allows (%2 characters)").arg(outsideText(QDir::toNativeSeparators(target)), QString::number(kWindowsMaxPath));
        return false;
    }
#endif
    QJsonArray arr;
    for (const QJsonObject &o : objs) arr.append(o);
    const QByteArray bytes = QJsonDocument(QJsonObject{{QStringLiteral("providers"), arr}}).toJson(QJsonDocument::Indented);
    // [maps-618] what the reader would make of the files with this one written: each incoming index must come out of it
    // as a working definition (merged with what other files of the user say of it), else nothing is written
    {
        QStringList paths = providerFiles();   // providers.json first, then providers.d by name (QDir::Name)
        if (!paths.contains(target)) {
            paths << target;
            std::stable_sort(paths.begin() + 1, paths.end(), [](const QString &x, const QString &y) {
                return QString::compare(QFileInfo(x).fileName(), QFileInfo(y).fileName(), Qt::CaseSensitive) < 0;
            });
        }
        QList<ProviderFile> files;
        for (const QString &path : std::as_const(paths)) {
            if (path == target) files.append(ProviderFile{path, bytes, true});
            else files.append(readProviderFiles({path}));
        }
        const ProviderSet after = loadProviderFiles(files, m_builtinOverride);
        for (const QString &id : std::as_const(ids)) {
            const bool works = std::any_of(after.providers.cbegin(), after.providers.cend(), [&id](const ProviderDef &d) { return d.id == id; });
            if (!works) { if (error) *error = after.refused.value(id, MX_TR("no provider objects")); return false; }
        }
    }
    // written whole or not at all: a temporary file in the same folder, renamed over the old one (never written directly)
    const bool replacing = QFileInfo::exists(target);
    QSaveFile f(target);
    if (!f.open(QIODevice::WriteOnly)) { if (error) *error = f.errorString(); return false; }
    f.write(bytes);
    if (!f.commit()) { if (error) *error = f.errorString(); return false; }
    if (!kept.isEmpty())
        emit logMessage(QStringLiteral("Web search: %1 was kept (it holds other definitions, cannot be read, or is a link); the new definition is in %2")
                            .arg(userText(kept), userText(target)));
    else if (replacing) emit logMessage(QStringLiteral("Web search: provider definition %1 replaced").arg(userText(target)));
    else emit logMessage(QStringLiteral("Web search: provider definition written to %1").arg(userText(target)));
    // an index another file of the user defines too: both are read (in name order, the later one's fields win), and
    // Remove is refused for it while both are there
    const QStringList files = providerFiles();
    for (const QString &other : files) {
        if (other == target) continue;
        QFile o(other);
        if (o.size() > kMaxProviderFileBytes || !o.open(QIODevice::ReadOnly)) continue;
        for (const QJsonObject &obj : providerObjects(o.readAll(), nullptr)) {
            const QString id = obj.value(QLatin1String("id")).toString().trimmed();
            if (incoming.contains(id)) emit logMessage(QStringLiteral("Web search: index %1 is also defined in %2").arg(userText(id), userText(other)));
        }
    }
    // a newly added provider starts enabled unless its definition says otherwise
    if (m_ctx.settings) {
        QVariantMap m = m_ctx.settings->value(wkeys::ProviderEnabled).toMap();
        bool changed = false;
        for (const QString &id : ids) changed |= m.remove(id) > 0;
        if (changed) m_ctx.settings->setValue(wkeys::ProviderEnabled, m);
    }
    reloadProviders();
    if (m_running)
        for (const QString &id : ids)
            if (SearchBackend *b = backend(id); b && b->isEnabled()) b->probe();
    return true;
}

void WebSearchPlugin::addServer(const QString &addressIn, const QString &name)
{
    const QString address = addressIn.trimmed();
    auto report = [this](bool ok, const QString &what) {
        emit logMessage(ok ? QStringLiteral("Web search: installed provider definition %1").arg(userText(what))
                           : QStringLiteral("Web search: cannot add provider: %1").arg(userText(what)));
    };
    if (address.startsWith(QLatin1String("http://")) || address.startsWith(QLatin1String("https://"))) {
        QNetworkRequest req{QUrl(address)};
        req.setTransferTimeout(15000);
        req.setHeader(QNetworkRequest::UserAgentHeader, m_env.userAgent);
        QNetworkReply *r = sendWebRequest(m_nam, req);   // [maps-618] its redirects stay on the web and on their side too
        if (!r) { report(false, MX_TR("invalid URL")); return; }
        meterReply(r, m_env.limiter, address.size() + 300);   // [glue-3]
        connect(r, &QNetworkReply::downloadProgress, r, [r](qint64 got, qint64) { if (got > 1024 * 1024) r->abort(); });
        connect(r, &QNetworkReply::finished, this, [this, r, address, name, report] {
            r->deleteLater();
            if (r->error() != QNetworkReply::NoError) { report(false, address + QStringLiteral(": ") + r->errorString()); return; }
            QString err;
            const QString fileName = name.isEmpty() ? QUrl(address).fileName() : name;
            if (installProviderFile(r->readAll(), fileName, &err)) report(true, address);
            else report(false, err);
        });
        return;
    }
    QString path = address;
    if (path.startsWith(QLatin1String("file:"))) path = QUrl(path).toLocalFile();
    QFile f(path);
    if (!f.exists() || f.size() > 1024 * 1024 || !f.open(QIODevice::ReadOnly)) {
        report(false, MX_TR("%1: not a readable JSON file").arg(outsideText(path)));
        return;
    }
    QString err;
    if (installProviderFile(f.readAll(), name.isEmpty() ? QFileInfo(path).fileName() : name, &err)) report(true, path);
    else report(false, err);
}

RemoveReason WebSearchPlugin::removableFile(const QString &id, QString *file) const
{
    if (file) file->clear();
    const SearchBackend *b = backend(id);
    if (!b) return RemoveReason::Gone;
    const auto *index = qobject_cast<const HttpIndexProvider *>(b);
    if (!index) return RemoveReason::BuiltIn;   // a backend of the program, no definition
    if (!b->isUserDefined()) {                  // built in; a file of the user may change it, never removes it
        const QString origin = index->def().origin;
        if (origin.isEmpty() || origin == QLatin1String("builtin")) return RemoveReason::BuiltIn;
        if (file) *file = origin;
        return RemoveReason::BuiltInChangedByAFile;
    }
    const QString dir = providersDir();
    const QFileInfo folder(dir);
    if (dir.isEmpty()) return RemoveReason::Gone;
    if (isLink(folder)) return RemoveReason::NotAPlainFile;
    const QString canonicalDir = folder.canonicalFilePath();
    // every file the definitions are read from, as reloadProviders() reads them: how many name this id, and the first
    const QStringList files = providerFiles();
    int naming = 0;
    qsizetype at = -1;
    DefinitionFile first;
    for (qsizetype i = 0; i < files.size(); ++i) {
        QFile f(files.at(i));
        if (f.size() > kMaxProviderFileBytes || !f.open(QIODevice::ReadOnly)) continue;
        const DefinitionFile df = readDefinitionFile(f.readAll());
        if (!df.ids.contains(id)) continue;
        if (++naming == 1) { at = i; first = df; }
    }
    if (naming == 0) return RemoveReason::Gone;
    if (file) *file = files.at(at);
    if (naming > 1) return RemoveReason::InTwoFiles;
    if (at == 0) return RemoveReason::InMainFile;   // <dataDir>/providers.json, never deleted
    if (first.ids.count(id) != first.ids.size()) return RemoveReason::SharesItsFile;
    if (!first.onlyDefinitions || first.ids.size() != 1) return RemoveReason::FileHoldsMore;   // a note beside it, the id twice
    const QFileInfo fi(files.at(at));
    if (!fi.isFile() || isLink(fi) || fi.canonicalFilePath() != canonicalDir + QLatin1Char('/') + fi.fileName())
        return RemoveReason::NotAPlainFile;
    return RemoveReason::Removable;
}

void WebSearchPlugin::noteRemoveState(const QString &id)
{
    RemoveState st;
    st.reason = removableFile(id, &st.file);
    m_removeStates.insert(id, st);
}

qint64 WebSearchPlugin::tryNow() const
{
    if (m_tryClock) return m_tryClock();
    static const QElapsedTimer mono = [] { QElapsedTimer t; t.start(); return t; }();
    return mono.elapsed();
}

void WebSearchPlugin::removeServer(const QString &id)
{
    if (!backend(id)) return;
    // [maps-3] decided again now, never on what the list was built from: the file may have changed since. Refused:
    // nothing changes, the index stays as it is, and the server messages say why; [maps-618] and the row says it
    // (ServerEntry::removeReason) as soon as Remove returns
    QString file;
    const RemoveReason why = removableFile(id, &file);
    if (why != RemoveReason::Removable) {
        m_removeStates.insert(id, RemoveState{why, file, QString()});
        m_statusTimer.start();
    }
    switch (why) {
    case RemoveReason::Removable: break;
    case RemoveReason::None:
    case RemoveReason::BuiltIn:
    case RemoveReason::BuiltInChangedByAFile:
        emit logMessage(QStringLiteral("Web search: index %1 not removed: it is built in, or your file only changes a built-in index").arg(userText(id)));
        return;
    case RemoveReason::NotAPlainFile:
        if (const QFileInfo folder(providersDir()); isLink(folder) || !folder.isDir()) {
            emit logMessage(QStringLiteral("Web search: index %1 not removed: the folder of your definitions is missing or a link").arg(userText(id)));
            return;
        }
        [[fallthrough]];
    case RemoveReason::SharesItsFile:
    case RemoveReason::FileHoldsMore:
        emit logMessage(QStringLiteral("Web search: index %1 not removed: its file defines other indexes too, or is a link").arg(userText(id)));
        return;
    case RemoveReason::InMainFile:
        emit logMessage(QStringLiteral("Web search: index %1 not removed: it is defined in providers.json, which is never deleted").arg(userText(id)));
        return;
    case RemoveReason::InTwoFiles:
        emit logMessage(QStringLiteral("Web search: index %1 not removed: more than one of your files names it").arg(userText(id)));
        return;
    case RemoveReason::Gone:
    case RemoveReason::DeleteFailed:
        emit logMessage(QStringLiteral("Web search: index %1 not removed: no file of yours defines it now").arg(userText(id)));
        return;
    }
    // deleted directly (no Recycle Bin): the user said yes to a question that names the index
    QFile f(file);
    if (!f.remove()) {
        emit logMessage(QStringLiteral("Web search: cannot delete %1: %2").arg(userText(file), f.errorString()));
        m_removeStates.insert(id, RemoveState{RemoveReason::DeleteFailed, file, f.errorString()});
        m_statusTimer.start();
        return;
    }
    emit logMessage(QStringLiteral("Web search: index %1 removed, %2 deleted").arg(userText(id), userText(file)));
    // what was kept of it means nothing any more: its on/off goes (its health and day go with the index)
    if (m_ctx.settings) {
        QVariantMap m = m_ctx.settings->value(wkeys::ProviderEnabled).toMap();
        if (m.remove(id) > 0) m_ctx.settings->setValue(wkeys::ProviderEnabled, m);
        QVariantMap answers = m_ctx.settings->value(keys::web::LocalIndexAnswers).toMap();   // [localidx-618] and its answer
        if (answers.remove(id) > 0) m_ctx.settings->setValue(keys::web::LocalIndexAnswers, answers);
    }
    reloadProviders();
    m_statusTimer.start();
}

// ---------------------------------------------------------------- search
void WebSearchPlugin::search(const SearchQuery &q)
{
    const quint32 id = q.id;
    auto doneLater = [this, id] { QTimer::singleShot(0, this, [this, id] { emit searchDone(id); }); };
    if (!q.networks.isEmpty() && !q.networks.contains(Net::Web) && !q.networks.contains(Net::BitTorrent)) { doneLater(); return; }
    BackendQuery bq;
    bq.searchId = id;
    bq.text = (q.text + QLatin1Char(' ') + q.text2).simplified();
    bq.type = q.type;
    int maxResults = q.maxResults > 0 ? q.maxResults : 2000;
    if (m_ctx.settings) {
        const int webMax = m_ctx.settings->i(keys::web::MaxResults);
        if (webMax > 0) maxResults = qMin(maxResults, webMax);
    }
    bq.maxResults = maxResults;
    bq.adultFilter = m_ctx.settings && m_ctx.settings->b(keys::search::AdultFilter);
    if (!m_running || bq.text.isEmpty() || m_searches.contains(id)) { doneLater(); return; }

    auto *s = new ActiveSearch;
    s->q = q;
    s->bq = bq;
    s->merger = std::make_unique<HitMerger>(maxResults);
    s->started.start();
    for (SearchBackend *b : std::as_const(m_backends)) {
        if (!searchable(b) || !b->accepts(bq)) continue;   // [small-604] #52 not one that is failing
        s->pending.insert(b);
    }
    noteSearch(s);   // [maps-1] also when no index is asked: the map says why
    if (s->pending.isEmpty()) {
        delete s;
        emit logMessage(QStringLiteral("Web search: no index available (all disabled or not answering)"));
        doneLater();
        return;
    }
    m_searches.insert(id, s);
    int timeout = 25;
    if (m_ctx.settings) {
        const QVariant t = m_ctx.settings->value(wkeys::TimeoutSec);
        if (t.isValid() && t.toInt() > 0) timeout = t.toInt();
        const int global = m_ctx.settings->i(keys::search::TimeoutSec);
        if (global > 0) timeout = qMin(timeout, global);
    }
    s->deadline.setSingleShot(true);
    s->deadline.setInterval(qBound(3, timeout, 300) * 1000);
    connect(&s->deadline, &QTimer::timeout, this, [this, id] {
        if (ActiveSearch *as = m_searches.value(id)) {
            for (SearchBackend *b : std::as_const(as->pending)) {
                qCInfo(lcWeb) << "search" << id << userText(b->id()) << "did not finish in time";
                b->cancel(id);
            }
        }
        finishSearch(id);
    });
    s->deadline.start();
    qCInfo(lcWeb) << "search" << id << userText(bq.text) << "on" << s->pending.size() << "indexes";
    const QSet<SearchBackend *> targets = s->pending;
    s->backendCount = targets.size();
    for (SearchBackend *b : targets) b->search(bq);
}

void WebSearchPlugin::onResults(SearchBackend *b, quint32 searchId, const QList<TorrentRecord> &records)
{
    ActiveSearch *s = m_searches.value(searchId);
    if (!s) return;
    noteRows(b, searchId);   // [maps-1]
    const FilterOptions opt = filterFor(b);
    const QStringList tr = trackers();
    QList<int> changed;
    int accepted = 0;
    // best rows first, and a fair share of the result limit for every index: a backend may exceed its
    // quota only as far as the quotas still reserved for the indexes that have not answered allow
    QList<TorrentRecord> sorted = records;
    std::stable_sort(sorted.begin(), sorted.end(), [](const TorrentRecord &x, const TorrentRecord &y) { return x.seeders > y.seeders; });
    const int quota = qMax(10, s->merger->maxHits() / qMax(1, s->backendCount));
    int dropped = 0;   // [iss-2] matching rows our limit did not take
    for (const TorrentRecord &r : std::as_const(sorted)) {
        if (!recordMatches(r, s->q, opt)) continue;
        const bool isNew = !s->merger->contains(HitMerger::keyFor(r));
        int &mine = s->newHits[b];
        if (isNew && mine >= quota) {
            int reserved = 0;
            for (SearchBackend *o : std::as_const(s->pending))
                if (o != b) reserved += qMax(0, quota - s->newHits.value(o));
            if (s->merger->size() + reserved >= s->merger->maxHits()) { ++dropped; continue; }
        }
        const int idx = s->merger->add(r, searchId, b->displayName(), tr);
        if (idx < 0) {
            if (isNew && s->merger->isFull()) ++dropped;
            continue;
        }
        if (isNew) ++mine;
        ++accepted;
        if (!changed.contains(idx)) changed << idx;
    }
    s->perBackend[b->id()] += accepted;
    if (dropped > 0) {
        // [iss-2] web/maxResults (or this index's share of it while others still answer) dropped rows
        s->dropped[b] += dropped;
        noteMore(b, searchId);   // [maps-1]
        SearchCut c;
        c.net = Net::Web;
        c.source = b->displayName();
        c.reason = SearchCut::OurLimit;
        c.limit = s->merger->maxHits();
        c.delivered = s->newHits.value(b);
        qCInfo(lcWeb) << "search" << searchId << userText(b->id()) << "rows over the limit:" << s->dropped.value(b);
        emit searchCut(searchId, c);
        // the list is full: no further page of any index can add a row
        if (s->merger->isFull())
            for (SearchBackend *o : std::as_const(s->pending)) o->stopPaging(searchId, s->merger->maxHits());
    }
    if (changed.isEmpty()) return;
    QList<SearchHit> hits;
    hits.reserve(changed.size());
    for (int idx : std::as_const(changed)) hits << s->merger->hit(idx);
    emit searchHits(searchId, hits);
}

void WebSearchPlugin::onFinished(SearchBackend *b, quint32 searchId, bool ok, const QString &error)
{
    ActiveSearch *s = m_searches.value(searchId);
    if (!s) return;
    s->pending.remove(b);
    noteFinished(b, searchId, ok, error);   // [maps-1]
    qCInfo(lcWeb) << "search" << searchId << userText(b->id()) << (ok ? "ok" : "failed") << userText(error)   // [maps-618] it may quote a server
                  << s->perBackend.value(b->id()) << "hits" << s->started.elapsed() << "ms";
    if (s->pending.isEmpty()) finishSearch(searchId);
}

void WebSearchPlugin::finishSearch(quint32 searchId)
{
    ActiveSearch *s = m_searches.take(searchId);
    if (!s) return;
    for (SearchBackend *b : std::as_const(s->pending)) b->cancel(searchId);
    noteEnd(searchId, s, m_running);   // [maps-1] what is pending now ran out of time, unless the network stops
    delete s;
    emit searchDone(searchId);
}

void WebSearchPlugin::cancelSearch(quint32 queryId)
{
    ActiveSearch *s = m_searches.take(queryId);
    if (!s) return;
    for (SearchBackend *b : std::as_const(m_backends)) b->cancel(queryId);
    noteEnd(queryId, s, false);   // [maps-1]
    delete s;
}

// [search-1] the search's list is full (search/maxResults across all networks): no index fetches a further page;
// the pages being fetched still arrive
void WebSearchPlugin::searchFull(quint32 queryId)
{
    ActiveSearch *s = m_searches.value(queryId);
    if (!s) return;
    const QList<SearchBackend *> pending(s->pending.cbegin(), s->pending.cend());
    for (SearchBackend *b : pending) b->stopPaging(queryId, s->q.maxResults);
}

void WebSearchPlugin::updateStatus()
{
    m_statusTimer.start();
}

} // namespace web
} // namespace mx
