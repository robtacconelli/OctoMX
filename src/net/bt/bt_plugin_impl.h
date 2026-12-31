// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: BitTorrent plugin facade (main thread). Private to mxnet_bt.
#pragma once

#include <functional>

#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QThread>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>

#include <atomic>
#include <memory>

#include "bt_plugin.h"
#include "bt_worker.h"
#include "mx/dht_counts.h"
#include "mx/file_pass.h"   // [onepass-618]
#include "mx/file_identity.h"   // [seed-611]
#include "mx/torrent_announce.h"
#include "mx/torrent_walk.h"
#include "mx/hash_gate.h"
#include "mx/i2p.h"
#include "mx/offline_files.h"
#include "mx/torrent_trace.h"
#include "mx/settings_keys.h"

class QNetworkAccessManager;
class QNetworkReply;   // [parent-files]

namespace mx {
namespace bt {

class BtPlugin : public NetworkPlugin, public TorrentBackend, public BitTorrentControl, public WorkerSink,
                 public OfflineFilesSink,    // [iss-47] B6
                 public DhtCountsSource,     // [iss-47] round 3
                 public TorrentAnnouncer,    // [iss-51]
                 public TorrentWalker,       // [load-604]
                 public FilePassSink {       // [onepass-618] bt_file_pass.cpp
    Q_OBJECT
public:
    explicit BtPlugin(QObject *parent = nullptr);
    ~BtPlugin() override;
    // [i2p-1] how long a torrent moved to or from "only over I2P" waits before the other session starts it
    void setI2pSwitchDelay(int minMs, int maxMs)
    {
        m_switchMinMs = minMs;
        m_switchMaxMs = qMax(minMs, maxMs);
        if (m_hidden) m_hidden->setI2pSwitchDelay(minMs, maxMs);
    }
    // [i2p-3] how long a session may take to end when the plugin is destroyed (Worker::teardown())
    void setSessionEndLimit(int ms)
    {
        m_sessionEndMs = ms;
        if (m_hidden) m_hidden->setSessionEndLimit(ms);
    }

    // NetworkPlugin
    Net net() const override { return Net::BitTorrent; }
    int capabilities() const override { return CanServe; }
    void init(const PluginContext &ctx) override;
    void start() override;
    void stop() override;
    void stopSoon() override;   // [i77-618]
    void prepareStop(bool closeNow) override;   // [safe-1]
    bool savePending() const override;
    NetworkStatus status() const override { return m_status; }
    QList<ServerEntry> servers() const override;
    void addServer(const QString &address, const QString &name) override;
    void removeServer(const QString &id) override;
    void connectServer(const QString &id) override;
    void setSharedFiles(const QList<SharedFile> &files) override;
    PublishInfo publishInfo(const SharedFile &f) const override;   // [pubview]
    void setOfflineFiles(const QStringList &paths) override;   // [iss-47] B6
    void setAwayFiles(const QStringList &paths) override;      // [seedkeep-617]
    // [iss-47] audit point 4: what proves that the torrent is announced and reached (saved with it); empty if unknown
    TorrentTrace torrentTrace(const QString &id) const { return m_traces.value(id); }
    void setOwnIndexAgeForTests(qint64 ms) { m_ownMaxAgeMs = ms; }
    // [readd-617] tests, builds with MX_TEST_HOOKS only (else nothing changes): while on, a worker's report that a torrent
    // left the session is handed on only once its id was added again (queued behind that add), as when the report comes
    // late on a loaded computer. lateRemovalsHeld(): reports held back now
    void setLateRemovalsForTests(bool on) { m_testLateRemovals = on; }
    int lateRemovalsHeld() const { return int(m_testLateHeld.size()); }
    // [i77e-618] tests, builds with MX_TEST_HOOKS only: the worker takes a removal this many ms after it was asked (the
    // torrent goes on meanwhile), as on a loaded computer where its queue is long
    void setRemoveDelayForTests(int ms) { m_testRemoveDelayMs = ms; }
    // [i77e-618] tests, MX_TEST_HOOKS only: fileOrigins answers "not known" (the worker's book not caught up yet, as under load)
    void setOriginsUnknownForTests(bool on) { m_testOriginsUnknown = on; }
    // [i77e-618] r2 tests, MX_TEST_HOOKS only: leftWord answers "not known" (the word had not reached the engine by a quit)
    void setWithholdLeftWordForTests(bool on) { m_testWithholdWord = on; }
    // [readd-617] tests: the worker's watchdog of m_leaving looks now (what is certain only: a torrent libtorrent has let
    // go, a rename that has ended), and the alerts MX_TEST_READD_SWALLOW took away (both do something with MX_TEST_HOOKS only)
    void lookAtLeavingNowForTests()
    {
        if (Worker *w = m_worker)
            toWorker([w] { w->lookAtLeavingNowForTests(); });
    }
    int readdSwallowedForTests() const { return m_worker ? m_worker->m_testSwallowed.load() : 0; }
    // [readd-617] r3 tests (MX_TEST_HOOKS): see Worker::replayHeldForTests, lookAsAtWatchTimeForTests, handleGoneForTests;
    // commandsForTests sends the worker every command of the facade for torrent id (its add now), with harmless arguments
    void replayHeldForTests(int n = -1)
    {
        if (Worker *w = m_worker)
            toWorker([w, n] { w->replayHeldForTests(n); });
    }
    // [readd-617] r4 tests: what the worker says now (blocking): see Worker::frontGoneForTests, swapStepForTests, shownForTests
    bool askWorkerForTests(const std::function<bool(Worker *)> &ask);
    bool frontGoneForTests(const QString &id) { return askWorkerForTests([id](Worker *w) { return w->frontGoneForTests(id); }); }
    bool swapStepIsForTests(const QString &id, int step)
    {
        return askWorkerForTests([id, step](Worker *w) { return w->swapStepForTests(id) == step; });
    }
    bool shownForTests(const QString &id) { return askWorkerForTests([id](Worker *w) { return w->shownForTests(id); }); }
    bool knownForTests(const QString &id) { return askWorkerForTests([id](Worker *w) { return w->knownForTests(id); }); }
    void leaveNotesForTests(const QString &id) { askWorkerForTests([id](Worker *w) { w->leaveNotesForTests(id); return true; }); }   // [btfix11-618]
    bool runsForTests(const QString &id) { return askWorkerForTests([id](Worker *w) { return w->runsForTests(id); }); }   // [i77c-618]
    bool rowlessForTests(const QString &id) { return askWorkerForTests([id](Worker *w) { return w->rowlessForTests(id); }); }
    bool quietForTests(const QString &id, bool noTrackers) { return askWorkerForTests([id, noTrackers](Worker *w) { return w->quietForTests(id, noTrackers); }); }
    void lookAsAtWatchTimeForTests()
    {
        if (Worker *w = m_worker)
            toWorker([w] { w->lookAsAtWatchTimeForTests(); });
    }
    int heldForTests() const { return m_worker ? m_worker->m_testHeldCount.load() : 0; }
    bool handleGoneForTests(const QString &id);
    int watchedForTests(const QString &id);
    void commandsForTests(const QString &id, bool asNotRemoving = false);
    void stateUpdateNowForTests(const QString &finishedId = QString())
    {
        if (Worker *w = m_worker)
            toWorker([w, finishedId] { w->stateUpdateNowForTests(finishedId); });
    }
    // [seed-611] bt_norow.cpp
    bool keepWithoutRow(const QString &id) override;
    bool takeRowBack(const QString &id) override;
    void torrentsWithRows(const QStringList &ids) override;   // [readd-617] r5
    void rowsAdded(const QStringList &ids) override;          // [ghost-618] r2
    void torrentNamesTaken(const QString &id, const QMap<int, QString> &names) override;   // [readd-617] r6
    QList<int> foreignFiles(const QString &id, const QList<int> &indexes) override;   // [seed-611]
    void askForeignFiles(const QString &id, const QList<int> &indexes, QObject *context,
                         std::function<void(const QList<int> &)> done) override;   // [i77-618]
    FileOrigins fileOrigins(const QString &id) override;   // [own2-612]
    void wantLeftWord(const QString &id) override;   // [own2-612]
    FileOrigins leftWord(const QString &id) override;
    bool holdsTorrent(const QString &id) const override;
    void removeLeftPartFiles(const QStringList &folders, const QStringList &infoHashes) override;
    DhtCounts dhtCounts() const override { return m_dhtCounts; }   // [iss-47] round 3
    // [maps-1] bt_map.cpp
    bool hasMap() const override { return true; }
    void setMapWatched(bool on) override;
    void forgetMapRuns() override;
    NetworkMap networkMap() const override { return m_map; }
    QList<MapCounter> mapCounters() const override { return m_mapCounters; }
    void askMapForTests();   // now, instead of at the next second
    // [load-604] the snapshots of both sessions in place (the same torrents as torrents())
    void forEachTorrent(const std::function<void(const TorrentSnapshot &)> &fn) const override
    {
        for (const TorrentSnapshot &s : std::as_const(m_snap)) fn(s);
        if (m_hidden)
            for (const TorrentSnapshot &s : std::as_const(m_hidden->m_snap)) fn(s);
    }
    bool announceNow(const QString &id, std::function<void(const AnnounceResult &)> done) override;   // [iss-51]
    void cancelUpload(const QString &uploadId) override;
    // [diag-1]
    PluginDiagnostics diagnostics() const override { return m_sessionDiag; }
    QList<MemoryUse> memoryUse() const override;   // [iss-11]
    void recheckConnectivity() override;
    void portMappingChanged(const PortMapping &m) override;
    // [parent-files] bt_probe.cpp: the file list of a torrent for "Files Of This Torrent..."
    void requestBundleFiles(const FileHashes &h) override;   // only what is here (cheap, never the swarm)
    void requestTorrentFiles(const TorrentFilesAsk &ask) override;
    void cancelTorrentFiles(quint32 token) override;
    static constexpr int kMaxProbes = 3;           // metadata-only fetches at once (per session); more wait their turn
    static constexpr int kProbeMs = 120000;        // one probe's limit (DHT lookup, trackers, peers, the metadata)
    static constexpr int kMetaKeep = 16;           // fetched metadata kept for the download that may follow ...
    static constexpr qint64 kMetaKeepMs = 3600000; // ... for an hour
    void setProbeLimitMs(int ms) { m_probeMs = ms; if (m_hidden) m_hidden->m_probeMs = ms; }   // tests
    int probesRunning() const { return m_probeRunning; }   // tests: started, not yet ended
    int probesWaiting() const { return int(m_probeQueue.size()); }
    int probesInSession() const { return m_worker ? m_worker->probesInSession() : 0; }
    bool hasProbeMetadata(const QString &id) const { return m_meta.contains(id); }
    // [probe-604] tests: a fetch of the swarm also for a torrent of ours (the worker must then keep the two apart)
    void setProbeOwnTorrentsForTests(bool on) { m_probeOwnForTests = on; }
#ifdef MX_TEST_HOOKS
    // [limit-617] r3 tests, main thread only: libtorrent's counters of each peer of a torrent, asked now
    // (Worker::peerBytesForTests())
    QList<Worker::PeerBytes> peerBytesForTests(const QString &id) const { return m_worker ? m_worker->peerBytesForTests(id) : QList<Worker::PeerBytes>{}; }
    // [limit-617] r3 tests: stop() waits this long on the session's thread before it saves the resume data (a slow disk)
    void setStopHoldMsForTests(int ms) { m_stopHoldMsForTests = ms; }
    void loseResumeDataForTests()   // [i77c-618] the waits for resume data at a stop last their whole time
    {
        if (Worker *w = m_worker)
            toWorker([w] { w->m_testResumeLost = true; });
    }
    // [limit-617] r4 tests: the worker's thread does nothing else for this long (a worker that hangs), from now
    void hangWorkerForTests(int ms);
    void setForeignAnswerDelayForTests(int ms) { m_foreignDelayForTests = ms; }   // [i77c-618] askForeignFiles answers that late
    int foreignAsksForTests() const { return m_foreignAsksForTests; }             // [i77c-618] review L4: how often asked
    // [i77-618] tests: each question to the disk for the real path of a shared file takes this long (a slow disk), and
    // how many of them were asked on the window's thread so far (every plugin of the process)
    static void setSlowPathsForTests(int us);
    static int pathAsksOnMainForTests();
#endif
    // [ghost-618] r2 tests: libtorrent's flags of a torrent (either session), asked now; 0 when it is not in libtorrent
    quint64 flagsForTests(const QString &id) const
    {
        const BtPlugin *side = hiddenSide(id) ? m_hidden : this;
        return side->m_worker ? side->m_worker->flagsForTests(id) : 0;
    }
    TorrentDiag torrentDiagnostics(const QString &id) const override { return (hiddenSide(id) ? m_hidden : this)->m_torrentDiag.value(id); }

    // TorrentBackend
    QString addTorrent(const QString &uri, const QByteArray &torrentFile, const QString &saveDir, bool paused,
                       const QList<int> &wantedFiles, QString *error) override;
    void removeTorrent(const QString &id, bool deleteFiles) override;
    void pauseTorrent(const QString &id) override;
    void resumeTorrent(const QString &id) override;
    bool setSeedingPaused(const QString &id, bool paused) override;   // [iss-5]
    void setWantedFiles(const QString &id, const QList<int> &indexes) override;
    void setTorrentPriority(const QString &id, int priority) override;
    void recheck(const QString &id, unsigned how = RecheckFresh) override;   // [crashlie-618] r2m
    void dropFiles(const QString &id, const QList<int> &files) override;   // [after-files]
    void dropFilesDone(const QString &id, bool removed) override;         // [after-files]
    bool moveStorage(const QString &id, const QString &newSaveDir) override;   // [engine-3]
    bool takeHeldAt(const QString &id, const QString &dir) override;           // [btaway-618] round 6
    void cutMoveSettled(const QString &id) override;                           // [net-611]
    void reannounce(const QString &id) override;
    QStringList torrents() const override;
    TorrentSnapshot snapshot(const QString &id) const override { return (hiddenSide(id) ? m_hidden : this)->m_snap.value(id); }
    // [i2p-1] bt_i2p.cpp
    QString addTorrentI2p(const QString &uri, const QByteArray &torrentFile, const QString &saveDir, bool paused,
                          const QList<int> &wantedFiles, I2pMode mode, QString *error) override;
    I2pMode torrentI2pMode(const QString &id) const override;
    bool setTorrentI2pMode(const QString &id, I2pMode mode) override;
    BtPlugin *hiddenPlugin() const { return m_hidden; }   // tests
    QThread *sessionThread() const { return m_thread; }   // tests ([i2p-2] a test holds the worker up there)
    QByteArray pieceHash(const QString &id, int piece) const override;
    void reservePieces(const QString &id, const QList<int> &pieces, bool reserve) override;
    bool setDownloadOrder(const QString &id, bool sequential, bool firstLast) override;   // [dl-1]
    bool setStreamPieces(const QString &id, const QList<QPair<int, int>> &pieceDeadlines, bool restrict, int mode) override;   // [str-1]
    void setStreamCacheDir(const QString &dir) override;   // [str-1]
    void expectRows() override;   // [ghost-618]
    bool confirmPiecesOnDisk(const QString &id, const QList<int> &pieces) override;   // [str-1]
    bool flushTorrent(const QString &id) override;   // [safe-1]
    bool requestTrackers(const QString &id) override;   // [trk-1]
    bool editTrackers(const QString &id, const TrackerEdit &edit) override;
    TorrentTrackers trackersIn(const QString &uri) const override;
    bool renameTorrentFiles(const QString &id, const QMap<int, QString> &paths, QString *error) override;   // [iss-12] bt_rename.cpp
    bool followRenamedFile(const QString &from, const QString &to) override;
    void setKnownFiles(KnownFiles knownFiles) override;   // [iss-12] bt_rename.cpp
    void setNamesGate(NamesGate gate) override;           // [ask-612] bt_rename.cpp
    bool hasNamesGate() const override { return true; }   // [ask-612]
    bool namesWait(const QString &id) const override;
    QString torrentIdOfFile(const QString &path, QString *v1 = nullptr) const override;   // [mine-612]
    bool decideNames(const QString &id, const QMap<int, QString> &names) override;
    void injectPiece(const QString &id, int piece, const QByteArray &data) override;
    bool seedLocalFile(const QString &path, QString *error) override { return startSeed(path, error, false); }
    QObject *torrentEvents() override { return m_events; }

    // BitTorrentControl
    void setRateLimits(int downBps, int upBps) override;
    int downloadRateLimit() const override { return m_appliedDown; }
    int uploadRateLimit() const override { return m_appliedUp; }
    void addPeer(const QString &id, const QString &endpoint) override;

    // WorkerSink (called on the main thread)
    void wTorrentAdded(const TorrentSnapshot &snap, const QString &seededPath) override;
    void wTorrentMetadata(const QString &id, const QByteArray &pieceHashes, const TorrentSnapshot &snap,
                          const std::shared_ptr<const lt::torrent_info> &ti, bool decide = false, bool engine = false) override;
    void wNamesDecided(const QString &id, const TorrentSnapshot &snap, const QString &text) override;   // [iss-12]
    void wLibraryBatch(const QList<RestoredSeed> &seeds, const QList<QPair<QString, QString>> &notRestored) override;   // [iss-9]
    void wRenamed(const QString &id, bool ok, const QString &error, const TorrentSnapshot &snap) override;   // [iss-12]

    // [iss-9] what the plugin did, for the tests (they count work instead of timing it)
    struct Counts {
        int addedInInit = 0;         // torrents handed to libtorrent while init() ran
        int libraryArrived = 0;      // library seeds of the last session that libtorrent got after init()
        int seedHashes = 0;          // files read to make a torrent of them
        qint64 seedIndexSteps = 0;   // entries of the seeded-file index looked at (SeedIndex)
        qint64 pieceFlushSteps = 0;  // torrents the worker looked at for piece events to pass on
        qint64 rowlessWrites = 0;    // [seed-611] synced writes of the notes of the rowless torrents
        int listsApplied = 0;        // [i77-618] lists of shared files taken in full (their real paths known)
        int seedAsks = 0;            // [onepass-618] files asked of the library (askFilePass) instead of read here
        int seedPushed = 0;          // [onepass-618] torrents made from the pieces the library gave (no read here)
        int seedMoved = 0;           // [onepass-618] library seeds that went on at a new place by their content key
    };
    Counts counts() const
    {
        Counts c = m_counts;
        c.addedInInit = m_worker ? m_worker->addedInInit() : 0;
        c.seedIndexSteps = m_seeds.steps();
        c.pieceFlushSteps = m_worker ? m_worker->pieceFlushSteps() : 0;
        c.rowlessWrites = m_worker ? m_worker->rowlessWrites() : 0;
        return c;
    }
    // [seed-611] tests: `fn` runs on this thread once the session's thread has done what it was given before
    void afterSessionThread(std::function<void()> fn);
#define MX_BT_NOTES_BATCHED 1   // [seed-611] the notes of the rowless torrents: one file, written for a batch

    void wSnapshots(const QList<TorrentSnapshot> &snaps) override;
    void wPieces(const QString &id, const QList<int> &finished, const QList<int> &failed) override;
    void wPiecesOnDisk(const QString &id, const QList<int> &pieces) override;
    void wFlushed(const QString &id) override;
    void wTorrentFinished(const TorrentSnapshot &snap) override;
    void wTorrentRemoved(const QString &id, quint64 gen) override;
    bool wCurrent(const QString &id, quint64 gen) const override { return m_gen.value(id, 0) == gen; }   // [readd-617]
    void wNoRowSettled(const QString &id, quint64 seq) override;   // [mine-614e]
    void keepNoRowWord(TorrentSnapshot &s) const;   // [mine-614e]
    void wLeftWord(const QString &id, const FileOrigins &word) override { m_leftWords.insert(id, word); }   // [own2-612]
    void wTorrentError(const QString &id, const QString &text) override;
    void wStorageMoved(const QString &id, const QString &path, bool ok, const QString &error) override;
    void wTrackers(const QString &id, const TorrentTrackers &trackers) override;   // [trk-1]
    void wStatus(const NetworkStatus &st, int dhtNodes) override;
    void wUploads(const QList<TransferInfo> &changed, const QStringList &finished) override;
    void wLog(const QString &text) override;
    void wTraces(const QHash<QString, TorrentTrace> &traces) override;   // [iss-47]
    void wDhtCounts(const DhtCounts &c) override { m_dhtCounts = c; }   // [iss-47] round 3
    void wMap(const NetworkMap &m) override;   // [maps-1]
    void wMapCounters(const QList<MapCounter> &c) override;
    void wAnnounced(const QString &id, const AnnounceResult &r) override;   // [iss-51]
    void wAccount(qint64 wireDown, qint64 wireUp, qint64 payloadDown, qint64 payloadUp) override;
    void wWaiting(qint64 down, qint64 up) override;   // [bw-2]
    void wFlows(int upPeers) override;                // [limit-616]
    int m_upFlows = 0;                                // [limit-616] its peers that take data (last report)
    bool m_reportsEnded = true;                       // [limit-617] r2 the limiter was told that its reports ended
    void endLimiterReports();                         // [limit-617] r2
    int m_stopHoldMsForTests = 0;
    int m_foreignDelayForTests = 0;   // [i77c-618]
    int m_foreignAsksForTests = 0;    // [i77c-618]                     // [limit-617] r3 setStopHoldMsForTests()
    // [limit-617] r4 the worker's reports (wFlows()), timed: none for kWorkerLostMs while they run is a worker that
    // hangs; libtorrent's upload limit is then set from here (pollRates()), until the worker reports again
    QElapsedTimer m_flowsClock;
    bool m_uploadHeld = false;
    static constexpr int kWorkerLostMs = 10000;       // as CoreRateLimiter::kBtLostMs: the limiter frees its part then
    void wAccountDiscovery(qint64 down, qint64 up) override;   // [bw-2]
    void wDiag(const QHash<QString, TorrentDiag> &torrents, const PluginDiagnostics &session) override;
    void wProbeDone(const QString &id, const std::shared_ptr<const lt::torrent_info> &ti, const QString &failure) override;   // [parent-files]
    void wProbeGone(const QString &id) override;
    void wRowlessEnded(const QString &id, const QString &path) override { m_rowlessEnded.insert(id, path); }   // [seed-611]
    void wSeedKeys(const QHash<QString, QString> &keys) override;   // [onepass-618]

    // [onepass-618] FilePassSink (bt_file_pass.cpp): the library reads a shared file once and gives the pieces of its
    // torrent; a library seed is made of them without a read here
    int filePassWants() const override;
    void takeFilePass(const FilePass &pass) override;
    bool takeListNumber(quint64 number) override;   // r3
    // the .torrent of one file from its pieces, as startSeed() makes it after its read (empty, *why: not the torrent
    // libtorrent would make for that size: another piece length or count)
    static QByteArray torrentFromPieces(const QString &name, qint64 size, qint64 pieceLength, const QList<QByteArray> &pieces,
                                        const QString &creator, QString *why);
    // the library's key of a file's content: its size, '-', the hex of its SHA-1 (as ed3k's ShareIndex::keyOf); empty
    // without a SHA-1
    static QString contentKeyOf(qint64 size, const FileHashes &h);
    QString seedKeyForTests(const QString &id) const { return m_seedKeys.value(id); }
    int pushedKeptForTests() const { return int(m_pushed.size()); }
    bool seedModeForTests(const QString &id) { return askWorkerForTests([id](Worker *w) { return w->seedModeForTests(id); }); }

private:
    // [i77c-618] the commands reach the worker in the order this thread gave them: while a removal waits for the notes
    // of the private torrents (m_afterPrivateSave, written on m_privatePool), every later command waits behind it
    template <typename F> void toWorker(F &&fn)
    {
        if (!m_worker)
            return;
        if (commandsWait()) {
            m_afterPrivateSave << AfterNotes{[this, f = std::function<void()>(std::forward<F>(fn))] {
                if (m_worker)
                    QMetaObject::invokeMethod(m_worker, f, Qt::QueuedConnection);
            }, false};
            return;
        }
        QMetaObject::invokeMethod(m_worker, std::forward<F>(fn), Qt::QueuedConnection);
    }
    bool commandsWait() const { return !m_notesFailing && (!m_afterPrivateSave.isEmpty() || m_privateThenWaits); }
    template <typename F> void toWorkerBlocking(F &&fn);
    // [readd-617] a command for the facade's add of torrent id: the worker gives it to that add, also while it waits as the
    // readd of the one before (Worker::forAdd)
    template <typename F> void toAdd(const QString &id, F &&fn, std::function<void()> ifWaiting = {})
    {
        if (Worker *w = m_worker)
            toWorker([w, id, gen = m_gen.value(id, 0), fn = std::function<void()>(std::forward<F>(fn)), ifWaiting] {
                w->forAdd(id, gen, fn, ifWaiting);
            });
    }
    QString addParams(std::shared_ptr<lt::add_torrent_params> atp, Record rec, const QByteArray &torrentBytes,
                      const QList<int> &wanted, QString *error);
    void fetchUrl(const QString &url, const QString &saveDir, bool paused, const QList<int> &wanted);
    // [parent-files] bt_probe.cpp
    struct ProbeWant {
        QSet<quint32> tokens;
        QHash<quint32, QByteArray> askIds;   // token -> the id its ask named (answers carry it)
        std::shared_ptr<lt::add_torrent_params> atp;
        QTimer *timer = nullptr;
        bool running = false;
    };
    QHash<QString, ProbeWant> m_probeWants;   // torrent id -> who waits for it
    QStringList m_probeQueue;
    int m_probeRunning = 0;
    int m_probeMs = kProbeMs;
    bool m_probeOwnForTests = false;   // [probe-604]
    struct Meta { std::shared_ptr<const lt::torrent_info> ti; qint64 atMs = 0; };
    QHash<QString, Meta> m_meta;   // id -> metadata fetched (a probe, a .torrent address)
    QHash<QString, QHash<quint32, QByteArray>> m_waitMeta;   // a torrent of ours that fetches its metadata: tokens wait for it
    QHash<quint32, QNetworkReply *> m_urlReplies;
    std::shared_ptr<const lt::torrent_info> cachedMeta(const QString &id);
    void keepMeta(const std::shared_ptr<const lt::torrent_info> &ti, const QString &alsoId);
    void answerFiles(quint32 token, const QByteArray &askId, const QString &name, const QList<BundleFile> &files);
    void answerFailure(quint32 token, const QByteArray &askId, const QString &why);
    void fetchTorrentUrl(const TorrentFilesAsk &ask, int which);
    void startProbe(quint32 token, const QByteArray &askId, const TorrentFilesAsk &ask);
    void launchProbes();
    void endProbe(const QString &id, const std::shared_ptr<const lt::torrent_info> &ti, const QString &failure);
    void failAllProbes(const QString &why);
    bool newTorrentsI2pOnly() const;
    void onSeedHashed(const QString &path, const QByteArray &torrent, const QString &error, qint64 madeMs);   // [seedkeep-617] madeMs
    QString defaultSaveDir() const;
    void loadNodes();
    void saveNodes();
    void reloadConfig();
    void applyCtxToConfig();   // [diag-1] client name / version, central port mapping, announce port
    void pollRates();
    void noteChanged(const QString &id);
    void flushChanged();

    // [i2p-1] the torrents that are only there over I2P: a plugin of its own with a session of its own.
    // Every call for a torrent goes to the side that has it (hiddenSide() is null for the normal one)
    BtPlugin *hiddenSide(const QString &id) const;
    void makeHiddenSide();
    void applyI2pConfig();
    void noteAlso(const QString &id, bool also);
    void showI2pWait(TorrentSnapshot &s) const;
    int splitBudget(int budget, int dir) const;
    BtPlugin *m_hidden = nullptr;
    bool m_isHidden = false;
    bool m_addAlso = false, m_addHeld = false;   // for the torrent being added now
    int m_switchMinMs = 10 * 60000, m_switchMaxMs = 30 * 60000;   // [i2p-1] a torrent moved to or from "only" starts this much later
    int m_sessionEndMs = Worker::kSessionEndMs;   // [i2p-3]
    QSet<QString> m_also;
    // [i2p-1] torrents moving to the other session ([readd-617] -> each add that moves: moved back and forth before the
    // worker's first report, every add of it is a quiet move of its own)
    QMultiHash<QString, quint64> m_moving;
    // [readd-617] the number of each add (AddRequest::gen): the newest add of an id, as long as it may still get reports
    // (none: 0, restored at the start). A report of an earlier add of the id (removed, the id added again before the
    // report came) is dropped (WorkerSink::wCurrent); its removal leaves the new one as it is
    QHash<QString, quint64> m_gen;
    quint64 m_genNext = 0;
    bool m_testLateRemovals = false;                    // [readd-617] setLateRemovalsForTests
    int m_testRemoveDelayMs = 0;                        // [i77e-618] setRemoveDelayForTests
    bool m_testOriginsUnknown = false;                  // [i77e-618] setOriginsUnknownForTests
    bool m_testWithholdWord = false;                    // [i77e-618] r2 setWithholdLeftWordForTests
    QList<QPair<QString, quint64>> m_testLateHeld;
    // [i2p-616] the open side: torrents that left the hidden session in this run (removed, or moved here): their hidden
    // record may still be on the disk a moment (its worker deletes it), they are no unread record
    QSet<QString> m_hiddenLeft;
    bool hiddenRecordUnread(const QString &id) const;

    PluginContext m_ctx;
    QString m_dataDir;
    Config m_cfg;
    QString m_streamDir;   // [str-1] stream caches: sparse, not persisted
    bool m_expectRows = false;   // [ghost-618]
    QStringList m_lastRowIds;    // [ghost-618] r2 the last torrentsWithRows (for the session of the torrents only over I2P)
    bool m_rowsTold = false;
    bool m_inited = false;
    bool m_started = false;
    bool m_quitPrepared = false, m_quitHurry = false;   // [safe-1]
    QThread *m_thread = nullptr;
    Worker *m_worker = nullptr;
    BitTorrentEvents *m_events = nullptr;
    NetworkStatus m_status;
    QHash<QString, TorrentSnapshot> m_snap;
    // [mine-614e] the plugin's word on a torrent's row (keepWithoutRow, takeRowBack) until the worker has settled it: a
    // report the worker made before it took the word, and that comes after it, does not undo it
    struct NoRowWord { quint64 seq = 0; bool noRow = false; };
    QHash<QString, NoRowWord> m_noRowWord;
    quint64 m_noRowSeq = 0;
    QStringList m_order;
    QHash<QString, QByteArray> m_pieceHashes;
    QHash<QString, std::shared_ptr<const lt::torrent_info>> m_seedTi;   // [iss-9] library seeds: no copy of their hashes
    QHash<QString, TrackerEdit> m_trackerEdits;   // [trk-1] for torrents that are not added yet
    // [flaky-1] the last edit sent to the worker, per torrent: a move to the other session ([i2p-1]) takes it along. The
    // worker writes it into the record only when it gets to it (seconds later behind synced writes, or once the torrent
    // is in libtorrent), and the move read the record before that: the edit was lost
    QHash<QString, TrackerEdit> m_editsSent;
    QSet<QString> m_resumedHere;   // [flaky-1] resumed in the normal session, the worker has not said "ran openly" yet
    void keepRanOpenly(TorrentSnapshot &s);
    // [i2p-2] paused by the user here (pauseTorrent, setSeedingPaused): paused, whatever a report of the worker taken
    // before it got to the pause says, until the user resumes it. A move to the other session ([i2p-1]) starts it as the
    // snapshot says: an older report set "paused" back, and the torrent ran and announced there
    QSet<QString> m_pausedHere;
    void keepPaused(TorrentSnapshot &s) const;
    // [i2p-2] the last priority and the last wanted files sent to the worker: a move takes them along (the record holds
    // the priority only once the worker got to it, the snapshot the wanted files only once the worker reported them)
    QHash<QString, int> m_prioritySent;
    QHash<QString, QList<int>> m_wantedSent;
    QHash<QString, QMap<int, QString>> m_nameEdits;   // [iss-12] file names for torrents that are not added yet
    // [iss-12] bt_rename.cpp: the names of a torrent's files, decided before it can write (TorrentBackend::setKnownFiles).
    // files: index -> (path relative to the save folder, '/'; size), pads left out. Returns index -> free name for
    // the files that get one; *told: "a" -> "a (2)" for each
    QMap<int, QString> freeNames(const QString &id, const QString &save, const QMap<int, QPair<QString, qint64>> &files,
                                 QStringList *told) const;
    BtPlugin *openSide() const;   // the plugin of the open session (this one, or the parent of the hidden side)
    void overlayNames(TorrentSnapshot &s) const;   // the decided names until the worker has them (m_namesOverlay)
    KnownFiles m_knownFiles;   // on the open side
    // [ask-612] the engine holds the decision of a torrent's names (TorrentBackend::setNamesGate): on the open side; per
    // side the torrents it holds (true: the session asked for the names already, false: not yet) and the names the
    // engine gave before the session asked
    NamesGate m_namesGate;
    QHash<QString, bool> m_namesGated;
    QHash<QString, QMap<int, QString>> m_namesGiven;
    // the gate's answer (1 held, 0 no download holds it, -1 the engine does not know yet, or there is no gate); fromUrl: the
    // address a fetched .torrent came from, while it is added
    int gateAnswer(const QString &id, const QString &fromUrl = QString()) const;
    void decideGiven(const QString &id, const QMap<int, QString> &given);   // the session asked: the names now
    // a torrent whose names wait while no download holds them (the gate answers 0 for kOrphanMs): decided here, after a
    // look at its folder off the main thread (a file of its names there gets a free name beside it)
    QTimer m_orphanTimer;
    QHash<QString, qint64> m_orphanSince;   // id -> since when (m_clock) the gate answers 0
    QSet<QString> m_orphanLooking;
    void gateNoted();                       // a torrent was held: the timer runs
    void checkOrphans();
    QString m_addingFromUrl;                // [ask-612] fetchUrl(): the address of the .torrent being added
    QHash<QString, QMap<int, QString>> m_namesOverlay;   // decided at the metadata, not in the worker's snapshots yet
    QSet<QString> m_renaming;                         // [iss-12] a rename runs
    // the library files seeded as torrents: canonical path → id, and [iss-9] the other way (one lookup per id).
    // Every entry looked at is counted, so a test sees when something goes through all of them per file again
    class SeedIndex
    {
    public:
        bool hasPath(const QString &path) const { ++m_steps; return m_byPath.contains(path); }
        QString idOf(const QString &path) const { ++m_steps; return m_byPath.value(path); }
        bool hasId(const QString &id) const { ++m_steps; return m_byId.contains(id); }
        bool anyPathIn(const QString &id, const QSet<QString> &paths) const   // [seedkeep-617]
        {
            for (auto it = m_byId.constFind(id); it != m_byId.cend() && it.key() == id; ++it) {
                ++m_steps;
                if (paths.contains(it.value())) return true;
            }
            return false;
        }
        // [seedcopy-618] one of the places of the torrent that is in `paths` (empty: none)
        QString pathIn(const QString &id, const QSet<QString> &paths) const
        {
            for (auto it = m_byId.constFind(id); it != m_byId.cend() && it.key() == id; ++it) {
                ++m_steps;
                if (paths.contains(it.value())) return it.value();
            }
            return QString();
        }
        QStringList pathsOf(const QString &id) const { ++m_steps; return m_byId.values(id); }   // [seedcopy-618]
        void note(const QString &path, const QString &id);
        void forgetId(const QString &id);
        void forgetPath(const QString &path);   // [seedcopy-618] only this place of its torrent (a copy): the torrent stays
        template <typename F> void forEach(F &&f) const
        {
            for (auto it = m_byPath.cbegin(); it != m_byPath.cend(); ++it) {
                ++m_steps;
                f(it.key(), it.value());
            }
        }
        qint64 steps() const { return m_steps; }
    private:
        QHash<QString, QString> m_byPath;
        QMultiHash<QString, QString> m_byId;
        mutable qint64 m_steps = 0;
    };
    SeedIndex m_seeds;
    void forgetQuietly(const QString &id);   // [iss-9]
    QSet<QString> m_hashing;                      // canonical paths being hashed
    QList<SharedFile> m_lastShared;               // [net-3] the Library's last list
    QSet<QString> m_lastSharedSet;   // [i77c-618] the paths of m_lastShared (files with bytes)
    QStringList m_lastOffline;                    // [net-611] the last setOfflineFiles (for the I2P session)
    QStringList m_lastAway;                       // [seedkeep-617] the last setAwayFiles (the same)
    QHash<QString, QString> m_canon;    // [hash-1] shared path -> canonicalPath()
    QSet<QString> m_seedWanted;                   // [net-3] canonical paths that may be seeded (bt/seedLibrary)
    QSet<QString> m_offline;                      // [iss-47] B6 canonical paths of shared files whose folder is offline
                                                  // ([seedkeep-617] or that are away below a shared folder that is there)
    QSet<QString> m_away;                         // [seedkeep-617] of those, the ones away below a folder that is there
    QHash<QString, QString> m_offlineAs;          // [seedkeep-617] their paths as the library spells them -> canonical
    // [seedkeep-617] a library seed kept while its file is offline or away: the size and time (ms) the file had in the
    // last list that had it, -1 where not known. Back with another, the torrent is not that file's: it is made again
    struct KeptAs {
        qint64 size = -1;
        qint64 mtimeMs = -1;
        QByteArray sha1;   // [hashkeep-618] the library's SHA-1 of it then (empty: not known)
    };
    QHash<QString, KeptAs> m_keptAs;              // canonical path -> as it was listed
    // [i77-618] the real path of a file is a question to the disk (milliseconds each on a slow or busy one, 47,000 at
    // the first list after a start in issue 77): never asked on the window's thread. A list (or the offline files)
    // with paths not known yet waits while m_pathPool asks for them; the latest list is the one taken (takeLists), and
    // the files that left it stop being offered at once meanwhile (unshareAtOnce)
    void takeLists();
    void pathsKnown(const QHash<QString, QString> &paths, const QHash<QString, QString> &folders);
    void applyList(const QList<SharedFile> &files);   // every path of the list known
    void applyOffline(const QStringList &paths);
    void unshareAtOnce(const QList<SharedFile> &files);
    // [i77c-618] a file of m_sharedCanon out of the newest list under its spelling while a file of the same name in it
    // waits for the disk (it may be the same file spelled another way): its torrent is held, neither served nor
    // stopped, until the list is taken (cleared by applyList)
    QSet<QString> m_unsureCanon;
    void sharingToWorker();   // m_sharedCanon without m_unsureCanon, and m_unsureCanon held
    void dropSeed(const QString &path, const QString &id, bool seedLibrary);
    bool knownCanon(const QString &path, QString *canon) const;   // never the disk
    QString canonOrClean(const QString &path) const;              // the same; a path not known yet as it is spelled
    QStringList heldPaths() const;   // [mine-614b] files of torrents held for a download of OctoMX, as the torrents spell them
    std::shared_ptr<Worker::OriginBook> m_book;   // [i77-618] Worker::OriginBook: what fileOrigins answers
    QThreadPool m_pathPool;
    std::shared_ptr<std::atomic<bool>> m_cancelPaths = std::make_shared<std::atomic<bool>>(false);
    bool m_pathsAsked = false;     // m_pathPool asks the disk now
    bool m_listWaits = false;      // m_lastShared is not taken yet
    bool m_offlineWaits = false;   // m_lastOffline is not taken yet
    QList<SharedFile> m_takenShared;          // the last list taken in full
    QHash<QString, QString> m_answers;        // path -> real path, answers not taken yet
    QHash<QString, QString> m_folderCanon;    // shared folder -> its real path (empty: not there), until the offline files change
    QHash<QString, QString> m_heldCanon;      // heldPaths() -> real path
    QSet<QString> m_takenOfflineSeeds, m_takenHeld;   // what the worker got with the last list taken in full
    // [seedcopy-618] a copy: a shared file read in this session that made a torrent already here (the same name and
    // bytes at another place), with the size and time (ms) it had at that reading. Such a copy can carry the torrent
    // without a reading when the place the torrent was made at leaves the list (seedFromCopy)
    struct CopyRead {
        QString id;
        qint64 size = -1;
        qint64 mtimeMs = -1;
    };
    QHash<QString, CopyRead> m_copyRead;          // canonical path -> its reading
    bool seedFromCopy(const QString &id, const QString &to, qint64 size, qint64 mtimeMs);
    // [onepass-618] bt_file_pass.cpp. A library seed's torrent made of the pieces the library gave before the plugin's
    // first list (the start): kept for the lists that may name it (r2: by its bytes and by lists only, never by a count
    // or a time that can end before the library's next list)
    struct Pushed {
        QByteArray torrent;
        qint64 size = -1, mtimeMs = -1;
        QString key;
        int lists = 0;     // lists taken since, without it
        qint64 atMs = 0;   // m_clock
    };
    QHash<QString, Pushed> m_pushed;              // canonical path -> its torrent
    qint64 m_pushedBytes = 0;
    static constexpr qint64 kPushedMaxBytes = 64 * 1024 * 1024;
    static constexpr int kPushedLists = 3;
    // r2: canonical path -> the number of the last list made before its torrent was made at once of a pass (takeFilePass)
    // without naming it. r3: a list made before it leaves it alone; the first list made after it that does not name it
    // ends it (FilePass::listsBefore; a test's lists without numbers: as they come here)
    QHash<QString, quint64> m_madeAhead;
    quint64 m_listNoNext = 0;     // r3 takeListNumber(), for the list that comes next
    quint64 m_lastSharedNo = 0;   // r3 the number of m_lastShared
    quint64 m_listsCame = 0;      // r3 lists that came (the number of one without a number)
    bool m_listsNumbered = false;   // r3 a number came with a list (NetworkManager): the passes' numbers are of the same lists
    void keepPushed(const QString &c, const QByteArray &torrent, qint64 size, qint64 mtimeMs, const QString &key);
    void dropPushed(const QString &c);
    bool usePushed(const SharedFile &f, const QString &c);   // applyList: its torrent from what was kept (no read)
    bool askLibrary(const SharedFile &f, const QString &c);  // applyList: asked of the library (no read here)
    void agePushed();                                        // applyList: after the files
    QSet<QString> m_asked;                        // canonical paths asked of the library (also in m_hashing)
    // [onepass-618] library seed id -> the content key of its file when its torrent was made (Record::contentKey)
    QHash<QString, QString> m_seedKeys;
    struct ListedKey { QString key; qint64 size = -1, mtimeMs = -1; QByteArray sha1; };
    QHash<QString, ListedKey> m_listedKeys;       // the last list taken: canonical path -> its content key
    QString m_madePath, m_madeKey;                // the file onSeedHashed() makes a torrent of now from given pieces
    QSet<QString> m_passBad;                      // given pieces that made no torrent: read here (canonical paths)
    void makeFromPushed(const QString &c, const QByteArray &torrent, qint64 mtimeMs, const QString &key);
    QString seedKeyFor(const QString &path, qint64 size, qint64 mtimeMs) const;   // onSeedHashed(): for its record
    void keySeeds(const QList<SharedFile> &files, const QSet<QString> &paths);    // applyList: before the seeds are judged
    QHash<QString, TorrentTrace> m_traces;        // [iss-47] the worker's, as it last told them
    QHash<QString, FileOrigins> m_leftWords;      // [own2-612] TorrentBackend::leftWord, until the engine takes it
    DhtCounts m_dhtCounts;                        // [iss-47] round 3
    NetworkMap m_map;                             // [maps-1] the worker's last one, kept only while the tab is watched
    bool m_mapWatched = false;                    // [maps-618]
    QList<MapCounter> m_mapCounters;
    QHash<QString, QList<std::function<void(const AnnounceResult &)>>> m_announceAsked;   // [iss-51] id -> who waits
    bool m_haveShared = false;
    QHash<QString, QString> m_libraryDupes;       // [net-3] shared file -> the download torrent that is the same
    // [pubview] the files of the user's own torrents (not library seeds): full path -> torrent id, made again from
    // the snapshots when asked and older than m_ownMaxAgeMs (publishInfo is asked for many files in a row)
    PublishInfo torrentInfo(const BtPlugin *side, const QString &id, PublishReason kind) const;
    mutable QHash<QString, QString> m_ownFiles;
    // [mine-614] files of those torrents that are not wanted (priority 0) and complete: every piece that touches them
    // is had, and libtorrent serves pieces it has whatever the priority (a torrent added again with only a new file
    // ticked). Full path -> torrent id, and their sizes; only for what the column says (publishInfo), not for
    // coveringTorrent
    mutable QHash<QString, QString> m_heldFiles;
    mutable QHash<QString, qint64> m_heldSizes;
    mutable QElapsedTimer m_ownBuilt;
    qint64 m_ownMaxAgeMs = 2000;
    // [seed-611] bt_norow.cpp. A shared file that is a file of a torrent in the session (with its row or without it) is
    // offered with that torrent, never with one of OctoMX (bt/seedLibrary); nor one of a private torrent that left the
    // session with its files kept, while it is unchanged (private-files.json)
    void buildOwnFiles() const;                    // m_ownFiles when older than m_ownMaxAgeMs
    bool sharedOnBitTorrent(const QString &path) const;   // in the library's last list (net-611: and on for BitTorrent)
    // [i77c-618] as sharedOnBitTorrent, by the newest list the window's thread has: while a list waits for the real
    // paths of its files (m_listWaits), that one (a file in it under the same spelling or a real path known already);
    // never the disk, never a wait
    bool sharedNow(const QString &path) const;
    QSet<QString> m_sharedCanon;                   // the canonical paths of that list
    // [net-611] G4 the folders switched off per network, as the library spells them and canonical (setSharedFiles)
    FolderNets m_nets;
    bool offByFolder(const QString &path) const { return !path.isEmpty() && (m_nets.offAt(path) & FolderNets::bit(Net::BitTorrent)); }
    // [mine-614b] a BEP 47 pad file (priority 0 and counted as had: never a file it serves or that is listed)
    static bool padFile(const TorrentFile &tf)
    {
        const QString p = QDir::fromNativeSeparators(tf.path);
        return p.startsWith(QLatin1String(".pad/")) || p.contains(QLatin1String("/.pad/"));
    }
    void ownFilesChanged() { m_ownBuilt.invalidate(); }
    mutable QHash<QString, qint64> m_ownSizes;     // full path -> the size of that file in its torrent
    QString coveringTorrent(const QString &canonPath, qint64 size, const QString &asListed = QString()) const;   // id, or empty
    // a file of a private torrent that left the session: at its noted path, or under another name (renamed, moved or
    // linked: the same mx::FileIdentity), or a copy (the same size and time; a hint that is enough to say no)
    bool privateOrigin(const QString &canonPath, qint64 size = -1) const;
    bool offeredByOrigin(const QString &canonPath, qint64 size, const QString &asListed = QString()) const
    {
        return !coveringTorrent(canonPath, size, asListed).isEmpty() || privateOrigin(canonPath, size);
    }
    bool notePrivateOrigin(const TorrentSnapshot &sn);   // it leaves the session, its files stay (true: a file noted)
    void loadPrivateOrigins();
    bool savePrivateOrigins() const;
    QByteArray privateOriginsData() const;   // [i77-618]
    static bool writePrivateOrigins(const QString &dataDir, const QByteArray &data);
    void flushPrivateOriginsNow();   // [i77-618] the stop's
    // the file is written once for every change of one pass of the event loop (150 private rows removed at once: one
    // synced write, not 150 on the window's thread); the removals that wait for their notes are posted after it
    void privateOriginsChanged();
    void flushPrivateOrigins();
    bool m_privateDirty = false, m_privateFlushQueued = false;
    bool m_privateWriting = false;   // [i77-618] the notes are being written on m_privatePool
    bool m_privateThenWaits = false;   // [i77c-618] commands wait for the write that runs
    // [i77c-618] the last write of the notes failed (tried again every 5 s): only the removals wait for it, as in 6.17;
    // the other commands go to the worker (a profile that cannot be written does not stop the session)
    bool m_notesFailing = false;
    struct AfterNotes {
        std::function<void()> send;
        bool removal = false;   // of a private torrent whose files are noted: waits for the notes on the disk
    };
    void sendWaiting(const QList<AfterNotes> &then);
    void notesFailed(const QList<AfterNotes> &then);
    QThreadPool m_privatePool;       // [i77-618] one thread: the writes in their order
    QList<AfterNotes> m_afterPrivateSave;
    // setSharedFiles: an entry whose file was deleted goes (mx::fileFate), unless a shared file is it under another
    // name (the entry follows it); else it stays: it restricts, so no end by time and none when the file changed
    void sweepPrivateOrigins(const QHash<QString, qint64> &sharedSizes);
    bool m_privateSweeping = false, m_privateSweepWaits = false;   // [i77-618] m_pathPool looks; a list came meanwhile
    QHash<QString, qint64> m_privateSweepAgain;
    // [i77c-618] review L2: entries the last sweep found deleted; one goes when the next sweep finds it deleted again
    // (a sweep follows after privateSweepAgainMs() if no list comes)
    QSet<QString> m_privateGoneOnce;
    QHash<QString, qint64> m_lastSharedSizes;   // the sizes of the last list taken (canonical path -> size)
    static int privateSweepAgainMs() { return 3000; }
    struct PrivateOrigin { qint64 size = -1, mtimeMs = 0; QString infoHash, root; FileIdentity ident; };
    QHash<QString, PrivateOrigin> m_privateOrigins;   // canonical path -> the file as its private torrent had it
    void takePrivateSweep(const QHash<QString, PrivateOrigin> &entries, const QStringList &gone,
                          const QHash<QString, std::pair<QString, PrivateOrigin>> &moved);   // [i77-618]
    QMultiHash<qint64, QString> m_privateBySize;      // size -> the paths of m_privateOrigins (made by indexPrivateOrigins)
    void indexPrivateOrigins();
    QString privateMatch(const QString &canonPath, qint64 size) const;   // the entry that is this file (by identity or hint)
    bool m_privateLoaded = false;
    // private-files.json is there and cannot be read, is damaged or of a later version: kept as it is, nothing written
    // over it, and the library makes no torrent of any file (which files came from private torrents is not known)
    bool m_privateFrozen = false;
    mutable bool m_privateMatchLogged = false;
    // [seed-611] step 2: why a torrent did not go on without its row, for Shared Files (bt_norow.cpp)
    struct EndedWithRow { QString other, root; bool folderOff = false; qint64 size = -1, mtimeMs = 0; };
    QHash<QString, EndedWithRow> m_endedWithRow;   // canonical path of a shared file -> why its torrent ended
    bool m_endedLoaded = false, m_endedFrozen = false;
    void loadEndedWithRow();
    void saveEndedWithRow();
    void noteEndedWithRow(const QStringList &shared, const QString &unshared);
    void sweepEndedWithRow();
    bool m_endedSweeping = false, m_endedSweepAgain = false;   // [i77-618] m_pathPool looks; a list came meanwhile
    QHash<QString, QString> m_rowlessEnded;        // id -> its file that was deleted or changed (not noted as private)
    QSet<QString> m_confirmed;                    // ids the worker confirmed (torrentAdded emitted)
    QSet<QString> m_metaEmitted;
    bool m_restoring = false;
    Counts m_counts;
    QStringList m_userNodes, m_userTrackers;
    QHash<QString, qint64> m_lastChanged;
    QSet<QString> m_dirty;
    QElapsedTimer m_clock;
    qint64 m_startedEpochMs = 0;   // [pub-618] review 4: the wall clock at the start, taken once (a suspend, a clock step)
    QTimer m_changedTimer, m_cfgTimer, m_rateTimer;
    bool m_manualRates = false;
    int m_appliedDown = -1, m_appliedUp = -1;
    QNetworkAccessManager *m_nam = nullptr;
    // [diag-1]
    PluginDiagnostics m_sessionDiag;
    QHash<QString, TorrentDiag> m_torrentDiag;
    int m_announcePort = 0;
    // [lt-1] background: a file of the library: lowest priority, one at a time, after the library's own
    // hashing, and the library's gate holds for it (pause, speed limit, slower while downloads run)
    // [i77-618] canon: its real path, known (a file of the library's list): the file is looked at by the hashing
    // thread, not here (background only)
    bool startSeed(const QString &path, QString *error, bool background, const QString &canon = QString());
    std::shared_ptr<HashGate> m_gate;
    std::shared_ptr<HashGate::Job> m_gateJob = std::make_shared<HashGate::Job>(true);
    QThreadPool m_hashPool, m_libraryPool;
    std::shared_ptr<std::atomic<bool>> m_cancelHashing = std::make_shared<std::atomic<bool>>(false);
};

} // namespace bt
} // namespace mx
