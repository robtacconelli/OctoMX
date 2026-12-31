// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX web module: the NetworkPlugin facade (private; tests include it directly).
#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QTimer>

#include <functional>
#include <memory>

#include "hit_builder.h"
#include "http_index_provider.h"
#include "mx/plugin.h"
#include "mx/profile_clock.h"
#include "search_backend.h"
#include "web_map.h"

class QNetworkAccessManager;

namespace mx::web {

// Settings keys used by this plugin that are not (yet) in the core schema. SimpleSettings stores
// unknown keys as given; the plugin falls back to the defaults below.
namespace wkeys {
inline constexpr QLatin1StringView UserAgent{"web/userAgent"};          // String; empty = built-in browser UA
inline constexpr QLatin1StringView ProviderEnabled{"web/providerEnabled"}; // Map {providerId: bool} (user toggles)
inline constexpr QLatin1StringView AdultKeywords{"web/adultKeywords"};   // StringList; empty = built-in list
inline constexpr QLatin1StringView TimeoutSec{"web/timeoutSec"};         // Int; whole-search deadline (default 25)
inline constexpr QLatin1StringView ProbeOnStart{"web/probeOnStart"};     // Bool; health-check indexes on start (default true)
inline constexpr QLatin1StringView Trackers{"web/trackers"};             // StringList; trackers for magnets (default bt/extraTrackers)
}

QString defaultUserAgent();

class WebSearchPlugin : public NetworkPlugin {
    Q_OBJECT
public:
    explicit WebSearchPlugin(QObject *parent = nullptr);
    ~WebSearchPlugin() override;

    Net net() const override { return Net::Web; }
    int capabilities() const override { return CanSearch; }
    void init(const PluginContext &ctx) override;
    void start() override;
    void stop() override;
    NetworkStatus status() const override;

    QList<ServerEntry> servers() const override;
    void addServer(const QString &address, const QString &name) override;
    void removeServer(const QString &id) override;
    void connectServer(const QString &id) override;
    void disconnectServer(const QString &id) override;
    // [localidx-618] the window's answer about indexes of this computer or its network (mx/services.h): taken only for an
    // index that waits for it (heldLocal()) and whose definition is still the one asked about (ProviderDef::fingerprint)
    void answerLocalIndexes(const QMap<QString, QString> &keyById, bool allow) override;

    PluginDiagnostics diagnostics() const override;   // [diag-1] index hosts + their health
    void search(const SearchQuery &q) override;
    void cancelSearch(quint32 queryId) override;
    void searchFull(quint32 queryId) override;   // [search-1]

    // [maps-1] the map of the Networks page (web_map.cpp)
    bool hasMap() const override { return true; }
    NetworkMap networkMap() const override;
    void forgetMapRuns() override { m_mapRuns.forget(); }

    // --- module-internal API (tests, future backends)
    QList<SearchBackend *> backends() const { return m_backends; }
    SearchBackend *backend(const QString &id) const;
    void addBackend(SearchBackend *b);       // a non-HTTP backend (takes ownership)
    void reloadProviders();
    // Override the built-in provider list (tests); empty = the compiled-in resource.
    void setBuiltinProviders(const QByteArray &json) { m_builtinOverride = json; }
    bool installProviderFile(const QByteArray &json, const QString &suggestedName, QString *error);
    QString providersDir() const;
    // [maps-3] Remove deletes a file of the user, so ONE rule says which: a regular file of this profile's providers.d
    // (not a link nor a junction, its canonical path in the canonical folder, the folder no link nor junction) that
    // holds exactly this one definition and nothing else ([maps-618] readDefinitionFile(): one definition object, an
    // array of just it, or {"providers":[it]} with no other key, decided on the file's bytes now), which no other file
    // names, and that is no built-in index nor a change of one. The list asks it when it is built (ServerEntry::isStatic
    // offers Remove, ServerEntry::removeReason says why not) and removeServer() asks it again before it deletes.
    // *file: the file the reason is about (full path), if there is one
    RemoveReason removableFile(const QString &id, QString *file = nullptr) const;
    // [maps-618] Try Now asks an index at most once in kTryFloorMs, whatever its minIntervalMs: a press inside that time
    // sends nothing. Counted on a monotonic clock; tests give one of their own (ms that only move forward)
    static constexpr qint64 kTryFloorMs = 5000;
    void setTryClockForTest(std::function<qint64()> clock) { m_tryClock = std::move(clock); }

private:
    struct ActiveSearch {
        SearchQuery q;
        BackendQuery bq;
        QSet<SearchBackend *> pending;
        std::unique_ptr<HitMerger> merger;
        QTimer deadline;
        QElapsedTimer started;
        QHash<QString, int> perBackend;   // results accepted per backend
        QHash<SearchBackend *, int> newHits;  // distinct new hits contributed per backend
        QHash<SearchBackend *, int> dropped;  // [iss-2] matching rows the limit refused, per backend
        int backendCount = 1;
    };

    void applyNetworkSettings();
    void wireBackend(SearchBackend *b);
    void onResults(SearchBackend *b, quint32 searchId, const QList<TorrentRecord> &records);
    void onFinished(SearchBackend *b, quint32 searchId, bool ok, const QString &error);
    void finishSearch(quint32 searchId);
    void updateStatus();
    void probeStale();
    // [small-604] #52 a failing index is asked again by a probe when its back-off ends, never by a search
    void probeRecovered();
    void scheduleRetry();
    // [small-604] #52 whether a search asks this backend now
    bool searchable(const SearchBackend *b) const;
    // [small-604] review: every enabled index fails as not reachable: our connection, not the indexes
    bool noIndexAnswers() const;
    void updateOffline(SearchBackend *changed);
    void probeFailingNow(const QStringList &ids);
    bool persistedEnabled(const QString &id, bool def) const;
    void persistEnabled(const QString &id, bool on);
    // [maps-1] notes for the map (web_map.cpp)
    void noteSearch(const ActiveSearch *s);
    void noteAsked(SearchBackend *b, quint32 searchId);
    void noteRows(SearchBackend *b, quint32 searchId);
    void noteMore(SearchBackend *b, quint32 searchId);
    void noteFinished(SearchBackend *b, quint32 searchId, bool ok, const QString &error);
    void noteGone(SearchBackend *b);
    void noteEnd(quint32 searchId, const ActiveSearch *s, bool outOfTime);
    QStringList trackers() const;
    FilterOptions filterFor(SearchBackend *b) const;

    PluginContext m_ctx;
    QNetworkAccessManager *m_nam = nullptr;
    HttpEnvironment m_env;
    QList<SearchBackend *> m_backends;
    QHash<quint32, ActiveSearch *> m_searches;
    QByteArray m_builtinOverride;
    QTimer m_probeTimer;
    QTimer m_statusTimer;
    QTimer m_retryTimer;   // [small-604] the next back-off that ends
    bool m_offline = false;   // [small-604] review: no index answers (see noIndexAnswers())
    bool m_running = false;
    bool m_probing = false;
    NetworkStatus m_lastStatus;
    MapRunLog m_mapRuns;       // [maps-1] the user's last searches
    qint64 m_countsSince = ProfileClock::wallMs();   // [maps-618] the clock of the day fields (markOk(), markFailed())
    QStringList providerFiles() const;   // the files the definitions are read from, in that order
    // [maps-3] removableFile() when the list was last built, [maps-618] or when Remove was pressed last: the reason and
    // the file (full path) per index; the system's words of a failed delete
    struct RemoveState {
        RemoveReason reason = RemoveReason::None;
        QString file;
        QString error;
    };
    QHash<QString, RemoveState> m_removeStates;
    void noteRemoveState(const QString &id);
    // [localidx-618] An index of the user's files that sends its requests only to this computer or its network
    // (needsLocalAnswer()) is used only once the user said yes to it in the window: until then it is off whatever its
    // own on or off says, and connectServer() leaves it off (the command line, scripts and the first start have no
    // window to ask in). The answer is kept per index for its definition as it is (web/localIndexAnswers: the id ->
    // {"sha256": ProviderDef::fingerprint, "allow": bool}); it goes when the definition changes, is no index of the
    // user's own network any more, or is gone (as web/providerEnabled: only when every file was read without a fault)
    enum class LocalAnswer : quint8 { None, Allowed, Refused };
    LocalAnswer localAnswer(const ProviderDef &d) const;
    void switchOff(SearchBackend *b);   // Switch Off without its setting (disconnectServer(), an index that waits again)
    QSet<QString> m_heldLocal;   // the ids waiting for the user's yes (reloadProviders())
    std::function<qint64()> m_tryClock;          // [maps-618] Try Now's floor; empty: the monotonic clock
    QHash<QString, qint64> m_lastTry;           // [maps-618] id -> when Try Now last asked it (m_tryClock)
    qint64 tryNow() const;
};

} // namespace mx::web
