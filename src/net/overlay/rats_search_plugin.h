// SPDX-License-Identifier: GPL-3.0-or-later
// Net::Rats: keyword search over the live rats-search P2P network. Private to mxnet_overlay.
#pragma once

#include "overlay_plugin.h"
#include "rats_node.h"

#include "mx/maps/rats_map.h"
#include "mx/map_run_log.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QTimer>

namespace mx::ovl {

// Settings this plugin reads that are not (yet) in the schema; defaults used when absent.
namespace ratskeys {
inline constexpr const char *Protocol = "rats/protocol";      // String, "rats-search/4"
inline constexpr const char *ListenPort = "rats/listenPort";  // Int, 4444 (busy → free port)
inline constexpr const char *DhtPort = "rats/dhtPort";        // Int, 0 = ephemeral
inline constexpr const char *SafeSearch = "rats/safeSearch";  // Bool, true
inline constexpr const char *MaxPeers = "rats/maxPeers";      // Int, 30
}
inline constexpr const char *kDefaultRatsProtocol = "rats-search/4";

class RatsSearchPlugin : public RatsSearchApi {
    Q_OBJECT
public:
    explicit RatsSearchPlugin(QObject *parent = nullptr);
    ~RatsSearchPlugin() override;

    Net net() const override { return Net::Rats; }
    int capabilities() const override { return CanSearch; }
    void init(const PluginContext &ctx) override;
    void start() override;
    void stop() override;
    NetworkStatus status() const override;
    QList<ServerEntry> servers() const override;
    void connectServer(const QString &id) override;
    void disconnectServer(const QString &id) override;
    void addServer(const QString &address, const QString &name) override;

    PluginDiagnostics diagnostics() const override;   // [diag-1]
    void search(const SearchQuery &q) override;
    void cancelSearch(quint32 queryId) override;
    void searchFull(quint32 queryId) override;   // [search-1]
    using NetworkPlugin::requestTorrentFiles;   // [parent-files] the core's hook of the same name (it asks requestBundleFiles)
    bool requestTorrentFiles(const QByteArray &btih) override;
    // generic core hook (NetworkPlugin): forwards to requestTorrentFiles; answer via bundleFiles
    void requestBundleFiles(const FileHashes &h) override;

    bool hasMap() const override { return true; }   // [maps-1] rats_map.cpp
    NetworkMap networkMap() const override;
    void forgetMapRuns() override;

    // [maps-3] the map's reach: a link somebody opened to us, not through a relay, says we can be called; else what the last
    // status said. Static: the rule is tested on links made up (a relayed link needs a relay)
    static ratsmap::Reach reachOf(const QList<RatsPeer> &peers, bool firewalled);

    // test / probe hooks
    RatsNode *node() const { return m_node; }
    void setDataDirForTest(const QString &d) { m_dataDir = d; }

private:
    struct PeerMeta {
        QString address;
        QString version;
        qint64 torrents = -1;
        qint64 files = -1;
        qint64 connectedMs = 0;
        QElapsedTimer linked;         // [maps-618] since the link came, on the monotonic clock (a run's times: MapSearch::now())
        QSet<quint32> queriesSent;
        QList<int> answerTimes;       // [maps-1] ms to the first result, of the last searches it answered
    };
    struct ActiveSearch {
        SearchQuery q;
        QString text;
        QStringList words;
        QString contentType;          // rats content type for q.type ("" = any)
        QElapsedTimer started;
        qint64 lastHitMs = 0;          // ms since start of last accepted hit
        QSet<QByteArray> seen;         // info-hashes
        int emitted = 0;
        int replies = 0;               // raw replies (before filtering)
        int peersAnswered = 0;
        QSet<QString> answeredBy;
        QList<SearchHit> pending;
        bool done = false;
        bool capped = false;           // [iss-2] rats/maxResults refused matching hits
        bool full = false;             // [search-1] the search's list is full: no peer met later is asked
    };

    QVariant setting(const char *key, const QVariant &def) const;
    void sendClientInfo(const QString &peerId);
    void sendQueries(const QString &peerId);
    void sendQuery(const QString &peerId, const ActiveSearch &s);
    void onPeerConnected(const RatsPeer &p);
    void onPeerDisconnected(const QString &id, const QString &reason);
    void onJson(const QString &peerId, const QString &type, const QJsonObject &o);
    void onHit(const QString &peerId, bool filesHit, const QJsonObject &o);
    void flush();
    void tick();
    void finish(quint32 qid);
    void updateStatus(bool force = false);
    bool safeSearch() const;

    PluginContext m_ctx;
    QString m_dataDir;
    QPointer<RatsNode> m_node;
    bool m_running = false;
    int m_wantPort = 0;   // [diag-1]
    QElapsedTimer m_startedAt;
    QHash<QString, PeerMeta> m_peers;
    QHash<quint32, ActiveSearch> m_searches;
    QHash<QByteArray, QStringList> m_hashPeers;   // btih → peers that reported it (bounded)
    QList<QByteArray> m_hashOrder;
    QTimer m_flushTimer, m_tickTimer;
    NetworkStatus m_lastStatus;
    TypedText m_lastError;   // [lang-1] review 3: typed
    bool m_serversDirty = false;
    // [iss-7] while there is no peer: what the start is waiting for (status text, once-a-minute log)
    bool m_dht = false;              // the DHT runs (off with MX_OVERLAY_DISCOVERY=0 and no routers)
    int m_shortLinks = 0;            // links that closed within 10 s of opening, since the last peer
    QString m_lastDropReason;
    int m_stuckLogged = 0;           // minutes without a peer already logged
    qint64 m_udpBlockedAfterMs = 60000;
    // [iss-7] no peer for a while although the DHT works: start the node again with a new peer id,
    // once per start (rats-search peers that still hold a link of the previous run under the old
    // id refuse a new one; measured: a new id is taken at once)
    RatsNodeConfig m_cfg;
    bool m_renewed = false;
    qint64 m_renewAfterMs = 90000;
    int m_renewMinNodes = 8;
    void renewIdentity();
    TypedText stuckText() const;

    // [maps-1] the user's last searches for the map (rats_map.cpp), [maps-2] in the run log every network uses
    MapRunLog m_mapRuns;
    struct MapSearch {                            // one that runs
        QString run;                              // its id in m_mapRuns
        QHash<QString, QSet<QByteArray>> counted; // the torrents already counted for each peer
        qint64 started = 0;                       // [maps-3] the run's start (wall clock); every later time of the run is
        QElapsedTimer clock;                      // started + clock.elapsed(): one clock for a run (mx/maps/rats_map.h)
        qint64 now() const { return started + clock.elapsed(); }
    };
    QHash<quint32, MapSearch> m_mapSearching;
    int m_mapSerial = 0;
    struct MapRecord {                            // what mapRecord() finds of a search that runs
        MapSearch *search = nullptr;
        MapRun *run = nullptr;
        MapSteps *steps = nullptr;
    };
    MapRecord mapRecord(quint32 qid);
    void mapStarted(const ActiveSearch &s);
    void mapAsked(const QString &peerId, const ActiveSearch &s);
    void mapAnswer(const QString &peerId, const ActiveSearch &s, const QByteArray &btih);
    void mapEnded(quint32 qid);
};

} // namespace mx::ovl
