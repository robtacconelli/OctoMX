// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: the libtorrent session worker. Lives in its own QThread; owns the lt::session and
// makes every (potentially blocking) libtorrent call. Talks to the main-thread facade only through
// queued invocations on the sink object. Private to mxnet_bt.
#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QHash>
#include <QtCore/QJsonObject>
#include <QtCore/QMutex>
#include <QtCore/QObject>
#include <QtCore/QPointer>
#include <QtCore/QSet>
#include <QtCore/QTimer>

#include <atomic>
#include <mutex>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <thread>
#include <vector>

#include "mx/file_identity.h"
#include "mx/hash_gate.h"
#include "mx/profile_clock.h"

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/fwd.hpp>
#include <libtorrent/session_types.hpp>   // [readd-617] remove_flags_t
#include <libtorrent/span.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_status.hpp>

#include "bt_common.h"
#include "mx/dht_counts.h"
#include "mx/torrent_announce.h"
#include "bt_map.h"   // [maps-1]
#include "bt_pacing.h"
#include "bt_up_memory.h"
#include "mx/plugin.h"

namespace mx {
namespace bt {

// [iss-9] a library seed of the last session that libtorrent got after init() (see WorkerSink::wLibraryBatch())
struct RestoredSeed {
    TorrentSnapshot snap;
    std::shared_ptr<const lt::torrent_info> ti;
    QString seededPath;
    QString recordId;   // the id its record had (another one only when the record held another torrent)
};

// What the worker reports to the facade (all calls arrive queued on the main thread).
class WorkerSink {
public:
    virtual ~WorkerSink() = default;
    virtual void wTorrentAdded(const TorrentSnapshot &snap, const QString &seededPath) = 0;
    // [iss-9] a library seed comes with libtorrent's torrent_info instead of a copy of its piece hashes
    // [iss-12] decide: the names of its files are not decided yet; it downloads nothing until Worker::decideNames()
    // [ask-612] engine: its names are the engine's to decide (Record::engineNames)
    virtual void wTorrentMetadata(const QString &id, const QByteArray &pieceHashes, const TorrentSnapshot &snap,
                                  const std::shared_ptr<const lt::torrent_info> &ti, bool decide = false, bool engine = false) = 0;
    // [iss-12] the names decideNames() gave are in effect and it downloads; text: the files that got free names
    // (empty: none)
    virtual void wNamesDecided(const QString &id, const TorrentSnapshot &snap, const QString &text)
    { Q_UNUSED(id) Q_UNUSED(snap) Q_UNUSED(text) }
    // [iss-9] The library seeds of the last session come with init() as snapshots of their records only
    // (wTorrentAdded: torrents() and their uploads are right at once); libtorrent gets them afterwards, a
    // batch at a time, and each batch ends with this: the full snapshots, and (seeded path, id) of those
    // that do not come (a bad record: as at the start, they go without a torrentRemoved)
    virtual void wLibraryBatch(const QList<RestoredSeed> &seeds, const QList<QPair<QString, QString>> &notRestored)
    { Q_UNUSED(seeds) Q_UNUSED(notRestored) }
    // [onepass-618] with init()'s snapshots, before them: the content key of every library seed whose record has one
    // (Record::contentKey), torrent id -> key
    virtual void wSeedKeys(const QHash<QString, QString> &keys) { Q_UNUSED(keys) }
    virtual void wSnapshots(const QList<TorrentSnapshot> &snaps) = 0;
    virtual void wPieces(const QString &id, const QList<int> &finished, const QList<int> &failed) = 0;
    // [str-1] the bytes of these verified pieces are in the torrent's files
    virtual void wPiecesOnDisk(const QString &id, const QList<int> &pieces) { Q_UNUSED(id) Q_UNUSED(pieces) }
    // [safe-1] everything verified of the torrent is written to its files
    virtual void wFlushed(const QString &id) { Q_UNUSED(id) }
    virtual void wTorrentFinished(const TorrentSnapshot &snap) = 0;   // fresh snapshot
    // [readd-617] gen: the add of the torrent that left (AddRequest::gen; 0: restored at the start)
    virtual void wTorrentRemoved(const QString &id, quint64 gen) = 0;
    // [readd-617] a report of torrent id's add number gen is for the torrent the facade has (false: that add was removed
    // and the id added again since; the report is dropped). Asked on the main thread before each report of a torrent
    virtual bool wCurrent(const QString &id, quint64 gen) const { Q_UNUSED(id) Q_UNUSED(gen) return true; }
    // [mine-614e] the plugin's word number seq on the row of torrent id is settled: the snapshots from now on show it
    virtual void wNoRowSettled(const QString &id, quint64 seq) { Q_UNUSED(id) Q_UNUSED(seq) }
    // [own2-612] TorrentBackend::leftWord, posted before the torrent's wTorrentRemoved
    virtual void wLeftWord(const QString &id, const TorrentBackend::FileOrigins &word) { Q_UNUSED(id) Q_UNUSED(word) }
    virtual void wTorrentError(const QString &id, const QString &text) = 0;
    // [engine-3] move_storage finished (ok → path is the new save path)
    virtual void wStorageMoved(const QString &id, const QString &path, bool ok, const QString &error)
    { Q_UNUSED(id) Q_UNUSED(path) Q_UNUSED(ok) Q_UNUSED(error) }
    virtual void wTrackers(const QString &id, const TorrentTrackers &trackers) { Q_UNUSED(id) Q_UNUSED(trackers) }   // [trk-1]
    // [iss-12] renameFiles() ended: ok, or why the old names were kept; snap = the torrent as it is now
    virtual void wRenamed(const QString &id, bool ok, const QString &error, const TorrentSnapshot &snap)
    { Q_UNUSED(id) Q_UNUSED(ok) Q_UNUSED(error) Q_UNUSED(snap) }
    virtual void wStatus(const NetworkStatus &st, int dhtNodes) = 0;
    virtual void wUploads(const QList<TransferInfo> &changed, const QStringList &finished) = 0;
    virtual void wLog(const QString &text) = 0;
    virtual void wTraces(const QHash<QString, TorrentTrace> &traces) { Q_UNUSED(traces) }   // [iss-47] audit point 4
    virtual void wDhtCounts(const DhtCounts &c) { Q_UNUSED(c) }   // [iss-47] round 3, with the status
    virtual void wMap(const NetworkMap &m) { Q_UNUSED(m) }        // [maps-1] while it is watched
    virtual void wMapCounters(const QList<MapCounter> &c) { Q_UNUSED(c) }   // [maps-1] once a second
    virtual void wAnnounced(const QString &id, const AnnounceResult &r) { Q_UNUSED(id) Q_UNUSED(r) }   // [iss-51] -> announceNow
    // [glue-3] wire = peer traffic + DHT + tracker bytes since the last call; payload = file data
    virtual void wAccount(qint64 wireDown, qint64 wireUp, qint64 payloadDown, qint64 payloadUp) = 0;
    virtual void wWaiting(qint64 down, qint64 up) { Q_UNUSED(down) Q_UNUSED(up) }   // [bw-2] bytes queued for the rate limit
    virtual void wFlows(int upPeers) { Q_UNUSED(upPeers) }   // [limit-616] peers that take data from us now
    virtual void wAccountDiscovery(qint64 down, qint64 up) { Q_UNUSED(down) Q_UNUSED(up) }   // [bw-2] DHT + trackers
    // [diag-1] connection test counters, once a second with the snapshots
    virtual void wDiag(const QHash<QString, TorrentDiag> &torrents, const PluginDiagnostics &session)
    { Q_UNUSED(torrents) Q_UNUSED(session) }
    // [parent-files] bt_probe.cpp: a metadata-only fetch ended (ti null: failure says why); gone: it left the session
    virtual void wProbeDone(const QString &id, const std::shared_ptr<const lt::torrent_info> &ti, const QString &failure)
    { Q_UNUSED(id) Q_UNUSED(ti) Q_UNUSED(failure) }
    virtual void wProbeGone(const QString &id) { Q_UNUSED(id) }
    // [seed-611] a torrent without its row ends because this file of it was deleted or changed (wTorrentRemoved follows)
    virtual void wRowlessEnded(const QString &id, const QString &path) { Q_UNUSED(id) Q_UNUSED(path) }
};

// Thread-agnostic helpers (no session calls).
QByteArray v1PieceHashes(const lt::torrent_info &ti);                     // 20 bytes per piece; empty for v2-only
TorrentSnapshot snapshotFromParams(const lt::add_torrent_params &atp, const Record &rec);

struct AddRequest {
    QString id;
    std::shared_ptr<lt::add_torrent_params> atp;   // fully prepared (save_path, flags, priorities...)
    Record rec;
    QByteArray torrentFile;                         // raw .torrent to persist (may be empty)
    QList<int> wantedFiles;
    bool held = false;                              // [i2p-1] added when releaseTorrent() says so
    QString namesText;                              // [iss-12] the files that got free names (the engine is told after the add)
    quint64 gen = 0;                                // [readd-617] the facade's number of this add (one per add of an id)
};

class Worker : public QObject {
    Q_OBJECT
public:
    Worker(QObject *sinkObject, WorkerSink *sink, const QString &dataDir);
    // [i77-618] what fileOrigins answers, kept where the window's thread reads it (BtPlugin::fileOrigins: before, a blocking
    // question to this thread, which waited for whatever this thread did: minutes when its synced writes waited for a busy
    // disk). The origins are written here at every change (under the lock: an origin taken away is gone for the reader at
    // that moment, as for a question asked then); what was written is refreshed with every snapshot the worker makes (the
    // window never sees a snapshot newer than this count) and forgotten
    // before anything that can make it less (a check, a move, a rename, the removal): an old count is never more than a
    // fresh one, so a delete that reads it keeps more, never less. Set before the thread starts
    struct OriginBook {
        QMutex mutex;
        QHash<QString, TorrentBackend::FileOrigins> byId;
        QSet<QString> seedCounted;   // counted while it was a seed (it has it all): not counted again until that changes
    };
    void setOriginBook(std::shared_ptr<OriginBook> book) { m_book = std::move(book); }
    // [audit-611] the clock of the profile (null: the wall clock); set before the worker runs, read on its thread
    void setProfileClock(const ProfileClock *c) { m_profileClock = c; }
    // [btaway-618] round 8: the library's gate of the background reading (before the worker runs): the proof of a held
    // torrent's files takes its turn there as the other long reads of the shares do (proveHeld)
    void setHashGate(std::shared_ptr<HashGate> gate) { m_gate = std::move(gate); }
    void setHeldKnown(bool known) { m_heldKnown = known; }   // [mine-614b] before the thread starts
    const ProfileClock &profileClock() const
    {
        static const ProfileClock wall;   // not started: the wall clock (with a test's shift)
        return m_profileClock ? *m_profileClock : wall;
    }
    qint64 profileNow() const { return profileClock().now(); }
    qint64 profileAge(qint64 stamp) const { return profileClock().ageMs(stamp); }
    ~Worker() override;

    // ---- all of these run in the worker thread (posted by the facade)
    void init(const Config &cfg, const QStringList &userNodes, const QStringList &userTrackers);
    void goOnline(const Config &cfg);
    void goOffline(int timeoutMs, bool ending = false);   // save everything, then take the session offline
    // [limit-617] r4 the stop's first step (BtPlugin::stop()): libtorrent pauses, and this returns once its network
    // thread did it (no byte of a peer goes out after it), before the upload limit is told that its reports end
    void pauseNow();
    // [safe-1] the safe quit, first step: the session stops transferring, every torrent's resume
    // data is requested (written after its files were synced); no wait. quitSaving() (any thread):
    // requests of this step are still outstanding
    void beginOffline();
    bool quitSaving() const { return m_quitSaving.load(); }
    void armQuitSaving() { m_quitSaving = true; }   // any thread: beginOffline() was posted
    // [i77c-618] any thread: "Close now": a wait for resume data that runs or is queued (goOffline of a stop posted
    // earlier) lasts at most ms from its start (one that ran longer ends now)
    void hurry(int ms) { m_hurryMs = ms; }
    bool m_testResumeLost = false;   // [i77c-618] tests: a resume data request that never answers (BtPlugin::loseResumeDataForTests)
    // save everything + destroy the session. [i2p-3] The session gets endLimitMs to end (stop announces, its
    // threads); past it, it is left to end by itself and false is returned: an I2P router that hangs must not keep
    // OctoMX from closing. Everything was saved before (the resume data, as long as timeoutMs allows)
    bool teardown(int timeoutMs, int endLimitMs = kSessionEndMs);
    static constexpr int kSessionEndMs = 10000;
    void applyConfig(const Config &cfg);
    void setRateLimits(int downBps, int upBps);
    // [limit-617] r4 the MAIN thread, while this worker does not answer (BtPlugin::pollRates()): libtorrent's upload
    // limit set without it. A post to libtorrent's own thread (session_handle::apply_settings: no lock, no wait); the
    // session lives while the main thread is here (it is destroyed only in teardown() and ~Worker(), which the main
    // thread waits for in ~BtPlugin()). The next setRateLimits() applies the limits again, the same ones included
    void setUploadFromMainThread(int upBps);
    void setUserNodes(const QStringList &nodes, const QStringList &trackers);
    void addDhtNode(const QString &host, int port);
    void setMapWatched(bool on);   // [maps-1] bt_map.cpp
    void askMap();
    void forgetMapLookups();       // [maps-618] the user cleared the search history

    void addTorrent(const AddRequest &req);
    void releaseTorrent(const QString &id);        // [i2p-1]
    void setI2pAlso(const QString &id, bool also); // [i2p-1]
    void mergeTrackers(const QString &id, const std::vector<std::string> &trackers, bool link);
    void requestTrackers(const QString &id);   // [trk-1] -> wTrackers
    void editTrackers(const QString &id, const TrackerEdit &edit);
    // [i2p-1] quiet: its trackers are not told. [readd-617] gen: the add the facade removes (kAnyAdd: the one here)
    static constexpr quint64 kAnyAdd = ~quint64(0);
    void removeTorrent(const QString &id, bool deleteFiles, bool quiet = false, quint64 gen = kAnyAdd);
    void injectNotNow(const QString &id, int piece);   // [readd-617] r3: a piece for an add not in libtorrent yet: failed
    // [readd-617] a command of the facade for its add gen of torrent id: run now, or, while that add waits behind the
    // removal of the one before (Torrent::readd), kept for it (Torrent::readdOps)
    // ifWaiting: run instead of keeping it (a command with data of its own, inject: told failed at once)
    void forAdd(const QString &id, quint64 gen, std::function<void()> op, std::function<void()> ifWaiting = {});
    static constexpr std::size_t kReaddOpsMax = 4096;   // [readd-617] r3: commands kept for one readd at most (forAdd)
    // [readd-617] tests: the waits of m_leaving and of a readd looked at now as by the watchdog at its time
    // (watchLeaving; does something only in builds with MX_TEST_HOOKS), and the alerts MX_TEST_READD_SWALLOW took away
    void lookAtLeavingNowForTests();
    std::atomic<int> m_testSwallowed{0};
    // [readd-617] tests (MX_TEST_HOOKS): libtorrent's status of the torrents that changed, taken now (as by tick()) and
    // reported before the next command is taken; with finishedId, again until that torrent is finished (or 30 s)
    void stateUpdateNowForTests(const QString &finishedId = QString());
    int m_testStateUpdates = 0;
    // [readd-617] r3 tests (MX_TEST_HOOKS): libtorrent's removed or deleted alerts MX_TEST_READD_HOLD held back (count), and
    // given to the worker now; the watchdog's look as at its time (watch time over for every front); whether the
    // handle of torrent id is no longer valid (the torrent object of libtorrent destroyed)
    std::atomic<int> m_testHeldCount{0};
    void replayHeldForTests(int n = -1);   // [readd-617] r4: the first n held alerts (-1: all), and the torrents kept
    void lookAsAtWatchTimeForTests();
    bool handleGoneForTests(const QString &id);
    bool frontGoneForTests(const QString &id);   // [readd-617] r4: the handle of the earlier add that leaves is not valid
    int swapStepForTests(const QString &id);     // [readd-617] r4: Torrent::Swap::step (-1: no torrent)
    bool shownForTests(const QString &id);       // [readd-617] r4: the torrent of id is told to the facade (not leaving)
    bool knownForTests(const QString &id);       // [readd-617] r4: the worker has a torrent of id (restored, added)
    void leaveNotesForTests(const QString &id);  // [btfix11-618] every note that would run it, cashed three times
    bool runsForTests(const QString &id);        // [i77c-618] its add is in libtorrent and not paused there (asked now)
    bool rowlessForTests(const QString &id);     // [readd-617] r4: the torrent of id goes on without its row (Record::noRow)
    // [readd-617] r5: the torrent of id is in libtorrent only to leave and quiet there (quietToLeave): paused, not auto
    // managed, no DHT, LSD or PEX; with noTrackers also without trackers
    bool quietForTests(const QString &id, bool noTrackers);
    // [readd-617] r4: ops run now for torrent id, each as forAdd runs a command of the facade for its add now; with
    // asNotRemoving, a torrent being removed is taken as not removed while they run (only the command's own guards hold)
    void runForTests(const QString &id, const std::vector<std::function<void()>> &ops, bool asNotRemoving);
    void everyTorrentForTests();   // [readd-617] r3 tests: the settings that reach every torrent, applied again changed
    int watchedForTests(const QString &id);   // [readd-617] r3 tests: files of it whose writes are watched (origins)
    // [net-3] the upload rows of a torrent end now with this reason (it stops being offered)
    void endUploads(const QString &id, const TypedText &why);
    // [net-3] the Library's shared files (canonical paths): a finished torrent whose shared file left
    // the list stops seeding ("not shared"), and seeds again once all of them are back
    // [net-611] G4 nets: the folders switched off per network (canonical spellings too). The paths are without the files
    // of a folder switched off for BitTorrent; nets only names that reason (the uploads' end, the row's words)
    // [mine-614b] heldPaths: files of torrents out of the list because a download of OctoMX holds them (canonical): not
    // unshared
    void applySharing(const QSet<QString> &sharedPaths, const QSet<QString> &offlineSeeds = {},   // [iss-47] B6 offlineSeeds: library seeds kept while their folder is offline
                      const FolderNets &nets = {}, const QSet<QString> &heldPaths = {}, bool heldKnown = false,
                      const QSet<QString> &unsurePaths = {});   // [i77c-618] see m_unsurePaths
    void pauseTorrent(const QString &id);
    void resumeTorrent(const QString &id);
    // [iss-5] the user pauses the seeding of a finished torrent, or lets it seed again (Record::seedPaused)
    void setSeedingPaused(const QString &id, bool paused);
    void setSeedKey(const QString &id, const QString &key);   // [onepass-618] bt_file_pass.cpp: Record::contentKey, written
    bool seedModeForTests(const QString &id);   // [onepass-618] tests: libtorrent has it in seed mode (its file not checked)
    void setWantedFiles(const QString &id, const QList<int> &indexes);
    void setPriority(const QString &id, int priority);
    // [crashlie-618] r2m: how: TorrentBackend::RecheckHow (the worker's own rechecks join a check that runs, as in r2)
    void recheck(const QString &id, unsigned how = TorrentBackend::RecheckJoin);
    void dropFiles(const QString &id, const QList<int> &files);   // [after-files]
    void dropFilesDone(const QString &id, bool removed);          // [after-files]
    // [engine-3] [net-611] a file already in the new folder is used only when it is the move's own (a move there again
    // after a cut one, movedHere); any other file there makes libtorrent refuse the move (fail_if_exist)
    void moveStorage(const QString &id, const QString &dir);
    void cutMoveSettled(const QString &id);   // [net-611] TorrentBackend::cutMoveSettled
    // [btaway-618] not reachable in 6.18 (mx::kTorrentTakeOff): see docs/status (kept for a later version)
    void takeHeldAt(const QString &id, const QString &dir, bool again = false);   // [btaway-618] round 6: TorrentBackend::takeHeldAt (again: the look at held folders judges a take again)
    // [iss-12] bt_rename.cpp: rename files on the disk (index -> path relative to the save folder), one after the
    // other, all or nothing (-> wRenamed; quiet: a rename a stop cut, finished at the next start, without an answer);
    // a library seed whose shared file was renamed to `to` (the same folder) seeds it under that name
    void renameFiles(const QString &id, const QMap<int, QString> &paths, bool quiet);
    void followSeed(const QString &id, const QString &to);
    // [iss-12] the names the facade decided for a torrent held at its metadata (index -> path relative to the save
    // folder, only the files that get a free name; text: what the engine is told, empty when nothing changed)
    void decideNames(const QString &id, const QMap<int, QString> &freeNames, const QString &text);
    void reannounce(const QString &id);
    void announceNow(const QString &id);   // [iss-51] Force Reannounce: the minimum intervals kept -> wAnnounced
    void reserve(const QString &id, const QList<int> &pieces, bool reserve);
    // [dl-1] sequential_download flag + top priority for the head / tail band pieces of each wanted file
    void setOrder(const QString &id, bool sequential, bool firstLast);
    // [str-1] streaming: deadlines / top priority for the pieces players wait for (restrict: nothing
    // else is fetched); a torrent saved below the cache folder fetches nothing until it is told
    void setStream(const QString &id, const QList<QPair<int, int>> &pieces, bool restrict, int mode);
    // [ghost-618] also the torrents already in the session below it: from now on they fetch nothing either
    void setStreamCacheDir(const QString &dir);
    bool inStreamCache(const QString &savePath) const;
    // keep idle connections to seeds while a stream fetches only what is read, or a torrent is held with its
    // metadata until its names are decided
    void applyStreamPeers();
    // [str-1] libtorrent verifies a piece from its memory and writes it to the file afterwards: a
    // piece is read back (read_piece) and compared with the files until they hold it
    void confirmOnDisk(const QString &id, const QList<int> &pieces);
    // [safe-1] libtorrent's write queue of the torrent runs empty (flush_cache), then wFlushed
    void flush(const QString &id);
    void inject(const QString &id, int piece, const QByteArray &data);
    // [parent-files] bt_probe.cpp: the metadata of a torrent and nothing else (upload mode: no piece is asked for; no
    // record, no resume data, no file; never in m_t, so no snapshot, no upload row); removed when it has it
    void startProbe(const QString &id, std::shared_ptr<lt::add_torrent_params> atp);
    void stopProbe(const QString &id);
    int probesInSession() const { return m_probesInSession.load(); }   // tests: probes libtorrent holds now
#ifdef MX_TEST_HOOKS
    // [limit-617] r3 tests: libtorrent's own counters of each connected peer of a torrent, asked now (not the last
    // report): its endpoints as "address:port", payload sent to it and received from it. [limit-617] r4 the MAIN thread
    // only, as setUploadFromMainThread() (or a thread the main thread waits for before it destroys the plugin): the
    // session lives as long as the plugin, not as long as the atomic pointer says
    struct PeerBytes {
        QString remote, local;
        qint64 sent = 0, received = 0;
    };
    QList<PeerBytes> peerBytesForTests(const QString &id) const;
#endif
    void addPeer(const QString &id, const QString &endpoint);
    void banPeerAddress(const QString &address);

    static QString torrentsDir(const QString &dataDir) { return dataDir + QStringLiteral("/torrents"); }
    static constexpr int kLibraryBatch = 64;   // [iss-9]
    int addedInInit() const { return m_addedInInit.load(); }   // [iss-9] torrents init() handed to libtorrent (tests)
    qint64 pieceFlushSteps() const { return m_pieceFlushSteps.load(); }   // [iss-9] torrents looked at for piece events (tests)
    // [seed-611] bt_norow.cpp: a finished torrent without its row in Transfers (Record::noRow, its note in rowless.json)
    // [mine-614e] seq: the number of the plugin's word on the row (0: the worker's own call). The plugin keeps its word in
    // its snapshot until wNoRowSettled(id, seq) says that the snapshots after it show what the worker made of it
    void keepWithoutRow(const QString &id, quint64 seq = 0);
    void takeRowBack(const QString &id, quint64 seq = 0);
    // [readd-617] r5: TorrentBackend::torrentsWithRows: the notes of left names (leftNamesFile) of an id no row has go
    void torrentsWithRows(const QStringList &ids);
    // [ghost-618] issue 73: the core tells the rows (TorrentBackend::expectRows): a torrent no rows tell names fetches
    // nothing: upload only from its add until a tell names it; judged without a row at the first settled tell after its
    // add, or 30 s after it with no tell; a watch on the payload counter for what nobody knows (bt_guard.cpp)
    void setExpectRows(bool on, const QString &network) { m_expectRows = on; m_guardNet = network; }
    // [ghost-618] r2 the last tell of the rows (TorrentBackend::torrentsWithRows) before init(): a session made in the
    // middle of a run (the session of the torrents only over I2P) knows the rows from its first add
    void setRowsAtStart(const QStringList &ids);
    void rowsAdded(const QStringList &ids);   // [ghost-618] r2 TorrentBackend::rowsAdded: the rows of new downloads only
    void leavingSoon(const QString &id, quint64 gen, bool stop = false);   // [ghost-618] r4/r6 its removal is asked: not judged, nothing more fetched
    quint64 flagsForTests(const QString &id) const;   // [ghost-618] r2 tests: libtorrent's flags of a torrent, asked now
    // [readd-617] r6: TorrentBackend::torrentNamesTaken: the engine's row has these names (Record::namesUntold)
    void namesTaken(const QString &id, const QMap<int, QString> &names);
    QList<int> foreignFiles(const QString &id, const QList<int> &indexes);   // [seed-611] BtPlugin::foreignFiles
    TorrentBackend::FileOrigins fileOrigins(const QString &id);   // [own2-612] BtPlugin::fileOrigins
    void wantLeftWord(const QString &id);   // [own2-612] BtPlugin::wantLeftWord
    static QString rowlessFile(const QString &dataDir);   // <torrents>/rowless.json: the notes of every rowless torrent
    static constexpr int kRowlessBatchMs = 100;   // rows that go together are noted with one synced write
    qint64 rowlessWrites() const { return m_rowlessWrites.load(); }   // tests: synced writes of the notes until now
    // [seed-611] rowless.json is there and cannot be read, or is of a later version: it is kept as it is, no torrent
    // runs without its row from it and none is noted (keepWithoutRow says no: the torrent leaves with its row)
    bool rowlessFrozen() const { return m_rowlessFrozen.load(); }

private:
    struct Inject {
        QByteArray data;
        int retries = 0;
    };
    struct UpRow {
        TransferInfo info;
        qint64 lastActiveMs = 0;
        qint64 lastTotal = 0;     // libtorrent's per-connection counter at the last refresh
        qint64 base = 0;          // bytes of earlier connections of the same peer (address)
        bool peerSeed = false;    // the peer has the whole torrent now
        int peerProgressPpm = 0;  // the peer's own completion at the last refresh
        int peerRateBps = 0;      // how fast we were sending to it then
        qint64 lastSeenMs = 0;    // the last refresh that saw the peer connected
        qint64 lastWantedMs = 0;  // [iss-1] the last refresh that saw the peer interested in our pieces
        bool announced = false;
    };
    struct Torrent {
        QString id;
        quint64 gen = 0;   // [readd-617] AddRequest::gen (0: restored at the start)
        lt::torrent_handle h;
        bool inSession = false;
        std::shared_ptr<lt::add_torrent_params> later;   // [i2p-1]
        // [btaway-618] a download held at the start: its folder (the save path) is not there (a drive not mounted), or it
        // is on another drive than its data and holds none of its files. In `later` until the folder is back on its drive
        // (lookHeldFolders(), the only release: releaseTorrent() passes it over); nothing is made at that place meanwhile
        QString folderWait;
        // [btaway-618] review r6: taken where the user says its files are (takeHeldAt) and not judged yet: only takeJudged()
        // releases it (releaseTorrent() refuses it, the look at held folders passes it over); the blocks its resume data
        // listed as written for pieces not whole, kept for the judge (the full check after the take forgets them)
        bool taking = false;
        // [btaway-618] round 8: a record with a take's mark that does not hold the folder before the take: held for good
        // (only the user's removal ends it), never added by itself
        bool holdForGood = false;
        // [btaway-618] round 8: the pieces its resume data said it had when it was read at the start, before a full check
        // asked for forgets them: what the proof of a held torrent's files reads (proveHeld)
        lt::typed_bitfield<lt::piece_index_t> claimedHave;
        std::map<lt::piece_index_t, lt::bitfield> takeUnfinished;
        // [btaway-618] review r6 re-check: the drive of the folder taken when the user took it (mx::storageRootOf): its
        // judge's answer adds it only into that folder there on that drive (in memory: after a restart, the drive at the
        // first judge of that start)
        QString takeDrive;
        quint64 takeGen = 0;   // [btaway-618] review r6 re-check: one more per take: an answer of an earlier take is dropped
        QString driveLookedFor;   // [btaway-618] noteDataDrive: the folder looked at in this run
        bool fullCheckDrive = false;   // [btaway-618] the full check runs for checkInFullOnOtherDrive (its log line)
        bool leavingOnly = false;   // [readd-617] r5: in libtorrent only to leave (quietToLeave): nothing runs it again
        // [ghost-618] the guard (bt_guard.cpp): held upload only until a rows tell names it; judged without a row
        struct Guard {
            bool held = false, judged = false, paused = false, autoManaged = false;
            int seq = 0;              // the tells it had at its add (a tell after it can judge it)
            qint64 sinceMs = 0;       // m_clock at its add
            qint64 payload = 0;       // libtorrent's payload download counter last seen
            bool upOnlySeen = false;  // seen as upload only by its own add (its counter before that is a row's)
            qint64 heldMs = 0;        // m_clock when held (what was under way then still comes)
            bool upBefore = false;    // r2: upload only before it was held (a release gives back what was)
            bool waitSaid = false;    // r2: "the list has said nothing yet" said once
        } guard;
        bool behindProbe = false;   // [probe-604] `later` waits for the fetch of its file list to leave (sessionAdd())
        Record rec;
        std::shared_ptr<const lt::torrent_info> ti;
        std::vector<lt::download_priority_t> filePrio;
        QList<int> pendingWanted;        // wanted indexes to apply once metadata is known
        // [bundle-1] files this session made wanted (a widening, Select Files) that were not on the disk then, with the
        // folders that were missing for them (deepest first): only such a file is removed when it is unwanted holding
        // nothing, never a file of the user's (a torrent seeded in place, "Open Torrent File To" onto existing data)
        std::map<int, QStringList> madeWanted;
        // [iss-47] round 3: a wish of files that waits until libtorrent has taken the one before (Worker::wishInFlight)
        bool waitingWish = false;
        QList<int> waitingWanted;
        qint64 waitingSinceMs = 0;
        // [after-files] dropFiles(): the files that go, the pieces they share with wanted files (read before, written
        // again after the check that follows the removal) and where it stands
        struct Drop {
            enum Step { None, Reading, Flushing, Released, Checking } step = None;   // Released: the engine deletes
            QList<int> files;
            std::map<int, std::vector<char>> edges;   // piece -> its bytes (empty until read)
            bool recheck = false;                     // a piece of the files was had: libtorrent must forget it
            std::set<int> readd;                      // [after2] the edges shared with wanted files: written again
            std::set<int> verified;                   // [after2] read pieces whose bytes match their v1 hash
            QList<TorrentFileContent> content;        // [after2] taken when the files are closed
            int flushAt = 0;                          // [flush-1] released when the flushes up to this one are done
            bool late = false;                        // [drop-616] tests: this ask was held back already (MX_TEST_DROP_ASK_LATE_MS; a drop that starts sets it back)
        } drop;
        std::vector<lt::tcp::endpoint> pendingPeers;   // addPeer() before the torrent was in the session
        std::vector<std::function<void()>> pendingOps; // commands issued before add_torrent_alert
        // [btfix11-618] what stopped it, as the stop itself noted it (never worked out again later), where the record has no
        // standing word of its own (notShared, seedPaused: those are asked too). While it stands no note runs the torrent
        // (whyNotRun). An act clears it: a resume, the limits or the setting changed back. After a restart: from the paused
        // state saved with the resume data (restoreRecord), nothing more is stored
        enum class Stopped { No, Paused, SeedLimit, SeedingOff };
        Stopped stoppedFor = Stopped::No;
        quint32 pausesTaken = 0;   // [btfix11-618] pauses queued for its add that a resume took back (heldAsked)
        // [btfix11-618] somebody asked it to run although a file of it is not shared (resumeTorrent: a repair without the
        // library plugin's word): it runs as before until the next stop, also after a rename or a hold
        bool askedOver = false;
        // [btfix11-618] held for the shared list while it ran only for its check (pauseAfterCheck): the hold's end lets it run
        // for the rest of the check, not for good
        bool unsureCheck = false;
        const char *saidNotRun = nullptr;   // [btfix11-618] the refusal logged last (once until something changes)
        std::set<int> reserved;
        // [lt-1] libtorrent 2.1 verifies a piece in its memory and writes it afterwards: a verified piece is
        // told (finished, have, the download is finished) only once the files hold it, whoever is told reads them
        std::set<int> unwritten;
        bool checkRunning = false;       // [iss-5] a check runs: the pieces it finds were read from the files
        std::set<int> fenced;            // of them: written when flush number fenceAt is done
        int flushesAsked = 0, flushesDone = 0, fenceAt = 0;
        int engineFlushAt = 0;   // [flush-1] the engine's flushTorrent(): answered once the flushes up to this one are done
        // [part-612] libtorrent could not take a ticked file out of its part file (Worker::partPadAsk): the flush up to which
        // the part file is made whole, the tries since the last priorities libtorrent took; padding: until the outcome
        int partPadFlushAt = 0, partPadTries = 0;
        bool partPadding = false;
        qint64 fenceMs = 0;
        bool wroteAll = false;           // the last verified piece was written: maybe the torrent is finished
        bool saveAfterFlush = false;     // [lt-1] quit: everything is written first, then the resume data
        std::set<int> unsynced;          // [lt-1] finished since the files holding them were last synced
        bool syncAll = true;             // ... or not known: every file is synced with the next resume data
        // [eng-1] the files synced for syncAll during this check: a save in the middle of a check synced them, the save
        // after it (torrent_checked raises syncAll again) syncs only the others; emptied when the check is over and
        // whenever syncAll is raised for another reason (the files may hold data not synced since)
        QSet<QString> syncedInCheck;
        bool inCheck = true;             // [eng-1] from the add (a recheck, a check of libtorrent's own) to torrent_checked
        // [eng-1] restored from resume data libtorrent accepted: the pieces it claims were synced before it was
        // written ([safe-1], writeResume()), so the check at the add finds nothing to sync (no syncAll then)
        bool resumeTrusted = false;
        std::vector<bool> replayed;      // restored from resume data: libtorrent re-posts piece_finished for these at load
        std::vector<bool> restoredHave;  // the same pieces, shown until libtorrent has looked at the resume data (makeSnapshot)
        std::map<int, Inject> injected;  // waiting for piece_finished / hash_failed
        std::map<int, QByteArray> held;  // injected while checking files
        lt::torrent_status st;
        bool haveStatus = false;
        qint64 uploadedAtStart = 0;      // [ui-l] uploaded before this session (from the resume data)
        bool finishedReported = false;
        // [mine-614] a file made wanted that it does not have whole (applyWanted): it downloads again, with its row,
        // until libtorrent says it is finished (checkSharing)
        bool wantsMore = false;
        bool sharePausedRun = false;   // [mine-614b] checkSharing paused it while it downloaded (a file unshared)
        // [i77c-618] held while a file of it may have left the shared list (m_unsurePaths): paused by the program, and
        // whether it ran (or waited in the queue) before, as it is shown and saved meanwhile
        bool unsureHold = false, unsureRan = false, unsureAuto = false;
        bool metadataReported = false;
        bool torrentFileWritten = false;
        bool removing = false;
        bool quiet = false;         // [i2p-1]
        bool deleteFiles = false;
        // [readd-617] libtorrent was asked to delete its files (or its part file) with the removal, and which of the two
        // alerts came: it has left libtorrent when both did (see m_leaving)
        bool deleting = false, removedSeen = false, deletedSeen = false;
        bool afterLeaving = false;   // [readd-617] `later`: added once the earlier add of the id has left libtorrent
        std::shared_ptr<AddRequest> readd;   // [readd-617] the id added again while the removal of this one waits
        std::vector<std::function<void()>> readdOps;   // [readd-617] the facade's commands for the readd (forAdd)
        // [readd-617] adds of the id removed while they waited behind this one (a readd, never in libtorrent): told right
        // after this one's own removal, in this order (tellRemoved)
        QList<quint64> goneAfter;
        bool neverIn = false;   // [readd-617] in m_leaving, removed before it reached libtorrent: told at the front
        qint64 waitSinceMs = 0;   // [readd-617] since when it waits for libtorrent (m_leaving front, readd behind a rename)
        bool waitLogged = false;
        bool wantWord = false;      // [own2-612] TorrentBackend::wantLeftWord: takeLeftWord when it leaves the session
        QMap<QString, QString> sharedBefore;   // [btfix11-618] a shared file renamed here: its path now -> the one the list still has (listedAs)
        QList<int> refused;              // [btfix11-618] TorrentSnapshot::refusedFiles
        bool sharingChecked = false;     // [net-3] compared with the last shared list
        bool traceSaved = true;          // [iss-47] rec.trace as in the record file
        bool traceTold = false;          // [iss-47] rec.trace as the plugin knows it
        qint64 lastSeedLookMs = 0;       // [net-3] status refreshed for the seeding time limit
        qint64 originLookMs = -1000000, originGoneMs = 0;   // [frag-611] noteOrigins(): files begun, files with an origin
        // [frag-611] the change time of a file with an origin is noted while libtorrent writes it (lookOrigin): its progress
        // as seen last, when it last grew, and whether it stood still since and was looked at after a flush (settled; the
        // origin's "still" in the record)
        struct OriginWatch {
            qint64 progress = -1;
            qint64 grewMs = 0;
            qint64 notedMs = -1000000;   // the last look after a flush
            bool settled = false;
        };
        std::map<int, OriginWatch> watch;
        std::set<int> begun;           // [frag-611] files a block of which came (also one whose piece failed since)
        int settleFlushAt = 0;         // the flush asked for the look at files that stood still
        std::map<int, qint64> dipSeam;   // [stay-612] MX_TEST_ORIGIN_DIP: a file's count held down, until dipUntilMs
        qint64 dipUntilMs = 0;
        qint64 settleAskedMs = 0;
        bool notesDirty = false;       // change times noted and not written with the record yet
        std::set<int> endLook;         // [frag-611] the end: files looked at after the session has ended
        qint64 notesSavedMs = 0;
        QList<TransferSource> sources;
        QList<TransferSource> channels;  // [engine-4] DHT / trackers / PEX / web seeds (TorrentSnapshot::channels)
        QList<TransferSource> trackerRows;
        QStringList webSeeds;   // refreshed with the tracker rows
        qint64 lastTrackersMs = 0;
        std::optional<QList<Tracker>> trackersBefore;   // [trk-1] what the link or the .torrent came with (read once)
        qint64 lastResumeMs = 0;
        qint64 nextDhtAskMs = 0;         // [lt-1] findPeersNow()
        int dhtAsks = 0;
        bool seedAnnounced = false;      // [iss-47] round 3: the user's own seed asked the DHT since it runs
        bool resumeDirty = false;
        QList<int> pieceDone, pieceFail; // batched for the sink
        // [diag-1] connection test counters
        TorrentDiag diag;
        int encPeers = 0, plainPeers = 0, utpPeers = 0;   // [enc-1] connected peers by encryption / transport
        QHash<QString, TrackerDiag> trk;  // by announce URL: what the tracker alerts said
        // [dl-1] download order (set by the engine each session, not persisted here)
        bool seqOrder = false;
        bool firstLast = false;
        // [ver-1] checks of the files that ended (TorrentSnapshot::checksDone); a paused torrent that is
        // rechecked runs for the check only and is paused again when it ends
        int checksAsked = 0, checksDone = 0;
        bool pauseAfterCheck = false;
        // [crashlie-618] r2: a recheck() asked while libtorrent checked its resume data (it ignores force_recheck() then):
        // asked again when that check has ended
        bool recheckAfterCheck = false;
        unsigned recheckAfterHow = 0;   // [crashlie-618] r2m: what that recheck() asked (TorrentBackend::RecheckHow)
        // [crashlie-618] r2m: a recheck() with RecheckNothingFetched: held upload-only (uploadHold, holdAuto: what it was) while
        // it is checked; [btaway-618] round 8c: the check's end that finds it whole gives it back (uploadHoldChecked), else
        // its row's resume (letFetch); holdForCheck: that check is still to end (the engine's state says the rest)
        bool holdForCheck = false;
        // [btaway-618] round 8c/8d: a check that may repair (RecheckMayRepair) began and is not spent (the next check, a
        // pause, the repair's own letFetch): Record::changedKept may be written into then
        bool checkAsked = false;
        // [seed-611] a pause that waits for an announce on its way (pauseTellingTrackers()): m_clock by which it is
        // paused at the latest (-1: none), and whether it is still wanted then
        qint64 pauseByMs = -1;
        std::function<bool(const Torrent &)> pauseWhen;
        bool recheckOfFinished = false;   // the recheck began on a finished torrent
        // [net-611] a move a stop cut, settled at the start and waiting for the engine (TorrentSnapshot::cut*); the
        // full check of Record::fullCheck runs (at the add, or after the move)
        struct Cut {
            QString to;
            QStringList copies;
            QList<QVariantMap> copyIds;
            QStringList withheld;
            QString why;
            QStringList copyFrom = {};   // [net-611] the file in the folder it left, for each copy
            bool waiting = false;   // [net-611] the drive of the folder it left is away
        };
        std::optional<Cut> cut;
        bool fullCheckRunning = false;
        // [btaway-618] round 6 (the general rule): a finished torrent with a row is added upload-only (upload_mode, no
        // block is requested) until a check finds it whole (uploadHold; holdAuto: it was auto-managed, given back when
        // the hold ends). notWhole: the check found it not whole: it seeds what it has, fetches nothing until Resume.
        // uploadHold is THE answer to "may it fetch now" (false: it may); holdUntilRow: a torrent restored with a new
        // record (its own did not read, review item 5: it may have had no row): the engine's resume by its row
        // (resumeTorrent) lifts it too, as the user's Resume (setSeedingPaused) lifts both
        bool uploadHold = false, holdAuto = false, notWhole = false, holdUntilRow = false;
        std::set<int> bandPieces;         // pieces raised to top priority by firstLast
        // [str-1] streaming (set by the engine each session, never persisted)
        bool streamOn = false, streamRestrict = false;
        bool streamByCache = false;   // [ghost-618] r2 restricted by the stream folder's rule (no row names it), not by a player
        bool leavingSoon = false;     // [ghost-618] r4 its removal is asked (BtPlugin::removeTorrent, r6 every one): not judged, upload only
        std::set<int> streamPieces;
        // verified pieces whose bytes are being compared with the files, and those that matched
        // (batched for the sink)
        struct OnDisk { int tries = 0; qint64 askedMs = 0; };
        std::map<int, OnDisk> onDiskAsk;
        int onDiskLate = 0;   // pieces that were verified before their file held them
        QList<int> pieceOnDisk;
        // [ui-i] pieces in libtorrent's download queue with a block requested / being written
        // (TorrentSnapshot::downloading), refreshed with every status update
        QBitArray downloading;
        // [iss-12] a rename that runs (bt_rename.cpp): one file after the other
        struct Renaming {
            std::vector<std::pair<int, QString>> todo;   // index, new path ('/' separators)
            std::vector<std::pair<int, QString>> done;   // index, the path it had (an undo goes back to it)
            QMap<int, QString> before;                    // Record::names when it began
            QStringList oldPaths;                          // folders of these may be left empty
            QStringList newPaths;                          // the paths it gives the files
            QStringList madeDirs;                          // [readd-617] r4: folders it made (mkpath): an undo prunes only these
            QStringList stuck;                             // an undo that failed for these files
            QString error;
            int inFlight = -1;
            int crashAfter = -1;                           // test seam (MX_TEST_RENAME_CRASH_AFTER)
            bool undoing = false, quiet = false;
            // the torrent is paused while its files move (no peer reads or writes a file between our rename
            // on the disk and libtorrent taking the new name); it runs again afterwards as before
            bool heldPause = false, wasAuto = false, waitingPause = false;
            bool cut = false;                              // stopped in the middle: the next start finishes it
            std::vector<std::function<void()>> after;      // asked for while it ran (remove, move, check, pause, ...)
            bool seamWaited = false;                       // test seam (MX_TEST_RENAME_SLOW_MS)
            QStringList logValues;                         // the names of the files and folders (marked in the log)
        };
        std::shared_ptr<Renaming> renaming;
        bool renamePending = false;   // [iss-12] the rest of a rename a stop cut runs once it is in the session
        // [iss-12] its metadata is here and the names of its files are not decided (Record::namesDecided): every
        // file has priority 0 in libtorrent, what would raise one waits (deferNames); `naming`: decideNames() moves
        // libtorrent's mapping of the files (the save path to an empty folder `stage` and back, so that no file on
        // the disk is touched), 1 and 2 = the move that libtorrent confirms next
        bool namesHeld = false;
        bool prioGiven = false;   // [iss-12] got its priorities at the end of decideNames(): the resume data takes filePrio
        // -1: a step failed: it stays held, the steps run again (retryNames(): a few timed tries, Resume, the next start)
        int naming = 0;
        int namingTries = 0;      // timed tries after a failure
        int namingSeam = 0;       // the test seam of namingStep()
        QString stage, namingText;
        QString namingError;      // why it waits (the row's error text until the steps succeed)
        QMap<int, QString> namingChanges;
        // [mine-612] a file it does not want got a free name: libtorrent decided at its check whether the pieces such a
        // file shares with wanted files go to its part file (only for a file that is not there), under the old name,
        // where the user's file is. partsCheck: a check decides again under the new names before a priority is given;
        // partsWait: libtorrent's check still runs, the names take effect when it has ended (namesApplied)
        bool partsCheck = false;
        bool partsWait = false;
        lt::info_hash_t waitIh;   // [iss-12] in m_namesWait (see NamesWait) from its add until its names are in effect
        bool inNamesWait = false;
        bool recountAfterNames = false;   // see recountPeers
        bool leaveWaitAtDownloading = false;   // [frag-611] see namesWaitEnds
        int namesWaitSeq = 0;                  // [frag-611] which stay in NamesWait a timer of namesWaitEnds ends
        // [frag-611] bt_drop.cpp: pieces of files that go taken out of the torrent while it runs: their pieces are held at
        // priority 0, the had ones they share with wanted files go to the sidecar <id>.dropedges, the resume data no
        // longer claims any of their pieces, and the torrent leaves the session and comes back with it; the engine deletes
        // the files, then the pieces of the sidecar are written back (add_piece checks them). fullCheck: the edit was not
        // sure, the files are released as they are and a check of the whole torrent follows the delete (the safe way)
        struct Swap {
            // Settling: back in the session, libtorrent's check of the resume data not over yet (it decides then that a
            // missing file that goes uses the part file)
            enum Step { None, Reading, Flushing, Saving, Removing, Adding, Settling, Released, Checking, Readding };
            Step step = None;
            bool fullCheck = false;
            bool recovered = false;                 // taken up at a start (a crash cut it)
            QList<int> files;                       // that go
            std::set<int> touch;                    // the pieces that touch them: no longer claimed, held at 0 meanwhile
            std::set<int> edges;                    // had pieces across an edge of a file that goes: read (their slices' hashes)
            std::set<int> readd;                    // of the edges: those of a wanted file: written back from the sidecar
            std::deque<int> toRead;                 // edges not read yet
            int reading = 0;                        // read_piece asked, not answered
            qint64 readingBytes = 0;
            std::map<std::pair<int, int>, QByteArray> slices;   // (piece, file) -> SHA-1 of the file's slice of an edge
            std::map<int, std::pair<qint64, int>> at;           // readd piece -> offset in the sidecar, size
            qint64 sidecarSize = 0;
            QList<TorrentFileContent> content;      // what the engine checks of each file
            std::shared_ptr<lt::add_torrent_params> edited;
            QString mark;                           // in the edited resume data and in the record
            int flushAt = 0;
            bool endFlush = false;                  // every piece back: the flush asked before the end (their bytes written)
            int saveAt = 0;                         // the resume data asked for it is the answer number saveAt
            qint64 serial = 0;                      // TorrentSnapshot::dropSerial of the release
            qint64 startedMs = 0;
            std::set<int> pendingReadd;             // written back and not yet verified (or still to write)
            std::deque<int> readdQueue;
            qint64 readdBytes = 0;                  // in libtorrent's hands now
            QMap<QString, QPair<qint64, qint64>> neighbours;   // complete wanted files the edges touch: size, mtime (ms) before
            QMap<QString, QString> aside;           // path -> the name it has while the torrent comes back (see swapRemoved)
            std::vector<std::int64_t> flushProgress;   // file_progress at the flush: blocks that came after it, a flush again
            int flushes = 0;
            std::set<int> taken;                    // files that go whose name holds another file: nothing written back there (D1)
            std::set<int> ownWrites;                // neighbours the write back writes into: OctoMX's own change (D6)
            bool testHeld = false;                  // MX_TEST_DROP_HOLD_ASIDE_MS: held once
            std::optional<TorrentSnapshot> lastSnap;           // shown while it is out of the session
            std::set<int> late;                     // [drop-612] pieces of the files that go libtorrent may still have written
                                                    // after the resume data of the edit: looked at on the disk (swapLateContent)
            int lateTest = -1;                      // [drop-612] MX_TEST_DROP_LATE_PIECE: the piece left out
            // [drop-612] paused before it leaves the session: the trackers told of its start get the stop first, and it
            // leaves when they have answered it (swapStopTrackers)
            std::set<std::string> stopWait;         // their links, not answered yet
            qint64 stopSince = 0;
            bool stopFailed = false;                // a stop ended with an error (or libtorrent's time limit for it)
            qint64 stopFailedAt = -1;               // [drop3-612] when the last error came (m_clock), -1: none
            bool removeAsked = false;
        } swap;
        bool rowlessAfterSwap = false;   // [frag-611] its row went while a drop ran: without its row when the drop ends
        std::vector<std::function<void()>> swapOps;   // [frag-611] D4: a move, rename or check asked while a drop runs: after it
        std::vector<std::function<void()>> putBackOps;   // [frag-611] D4: a wish or a removal while files are aside: after the put back
        qint64 awayLookMs = 0;                  // [frag-611] D2: a drop waits for the folder of a file set aside: looked at
        int swapOpsAt = 0;                      // [frag-611] D4: the ops put off run when this resume save has answered
        qint64 lastSwapMs = -1000000;
        qint64 lastDropSerial = 0;              // [frag-611] the newest TorrentSnapshot::dropSerial
        int resumeAsked = 0, resumeGot = 0;     // [frag-611] save_resume_data asked / answered (alerts of this torrent)
        int heldSaves = 0;                      // [btfix11-618] of them, asked before its upload-only hold ended (writeResume)
    };

    void post(std::function<void()> fn);
    // [readd-617] a report of torrent t: dropped on the main thread when t is no longer the facade's add of its id
    template <typename F> void postFor(const Torrent &t, F fn)
    {
        post([sink = m_sink, id = t.id, gen = t.gen, fn = std::move(fn)] {
            if (sink->wCurrent(id, gen))
                fn();
        });
    }
    void postSnapshots(const QList<TorrentSnapshot> &snaps, const QList<quint64> &gens);   // [readd-617] each as postFor()
    // [readd-617] Adds of an id that was removed and added again: libtorrent deletes files asynchronously, and a new
    // torrent of the same info hash is a torrent of its own there, whose files the old one's delete would take. So the
    // removed one waits here (in the order of the adds) until libtorrent has let it go (torrent_removed_alert, and
    // torrent_deleted_alert or torrent_delete_failed_alert when its files go), and the new one is not given to
    // libtorrent before (Torrent::afterLeaving). Its alerts by handle are of nobody any more; those by info hash are
    // its own while it is here (only one add of an id is in libtorrent at a time). In libtorrent 2.1.3 the delete job is
    // queued before the stop job whose end posts torrent_removed_alert (session_impl::remove_torrent_impl, then
    // torrent::abort), so the deleted alert is not needed there; the wait for both stays, it does not count on that order
    std::map<QString, std::deque<Torrent>> m_leaving;
    Torrent *leavingFront(const QString &id);
    bool stillLeaving(const QString &id) const { return m_leaving.count(id) > 0; }
    void leave(Torrent &t);                // into m_leaving (t is erased from m_t)
    void leavingGone(const QString &id);   // the front has left libtorrent: told, the next one goes on
    void leavingNext(const QString &id);
    void tellRemoved(const Torrent &t);    // [readd-617] wTorrentRemoved of t, then of t.goneAfter
    // [readd-617] the watchdog: a wait for an alert of libtorrent that may have been lost (alerts_dropped_alert, or none
    // for watchMs): what libtorrent says now decides (now: also before watchMs, only what is certain)
    void watchLeaving(bool now);
    void leavingStuck(const QString &id, bool now);
    void renameStuck(Torrent &t, bool now);
    void persistWaitingReadds();   // [readd-617] at the end: what is kept of a readd that waits (r4: nothing, see there)
    void waitForReaddSteps(qint64 untilMs, const QElapsedTimer &clock);   // [readd-617] r3: the steps they wait for, at the end
    bool readdStepRuns(const Torrent &t) const;
    void crashSeam(int at);   // [readd-617] r4 tests: MX_TEST_READD_CRASH_AT (dev builds), the process ends there
    // [readd-617] r4: an add restored at the start whose removal was asked before (Record::kAfterRemove): it finishes what
    // it was doing and leaves, told to nobody (the facade never has this add); an add of the id meanwhile waits for it
    static constexpr quint64 kLeavingAtStart = ~quint64(0);
    // [readd-617] r5: the names an add removed without its files leaves its files under (bt_worker.cpp, rebaseNames)
    QString leftNamesFile(const QString &id) const;
    bool writeLeftNames(const Torrent &t);
    void rebaseNames(Torrent &t, const AddRequest &req);
    void keepNameRules(Torrent &t);   // [readd-617] r6: the names an add comes with keep the name rules (pathKeepsNameRules)
    QSet<QString> m_rowIds;     // [readd-617] r5: the torrents rows have (torrentsWithRows), once m_rowsKnown
    bool m_rowsKnown = false;
    bool m_expectRows = false;   // [ghost-618]
    QString m_guardNet = QStringLiteral("BitTorrent");
    int m_rowTellSeq = 0;        // [ghost-618] tells so far
    qint64 m_rowTellMs = 0;      // [ghost-618] m_clock at the last
    bool guardExempt(const Torrent &t) const;
    void guardAtAdd(Torrent &t, lt::add_torrent_params &atp);
    void guardJudge();
    void guardWatch(Torrent &t, const lt::torrent_status &s);
    void guardHold(Torrent &t, const QString &cameNote, qint64 bytes);
    void guardRelease(Torrent &t);
    // [readd-617] r5: an add that is in libtorrent only to leave: paused, no tracker, DHT, LSD or PEX, nothing runs it
    void quietToLeave(Torrent &t, lt::add_torrent_params *atp);
    lt::add_torrent_params persistAdd(Torrent &t, const AddRequest &req, qint64 sentBefore);
    lt::remove_flags_t removeHow(const Torrent &t) const;   // [readd-617] r3: what goes with its removal
    void onRemovedAlert(const QString &id, const lt::torrent_handle &h);   // [readd-617] r3: torrent_removed_alert
    void onDeletedAlert(const QString &id, const lt::torrent_handle &h);   // torrent_deleted_alert, torrent_delete_failed_alert
    bool testHold(const char *kind, const QString &id, const lt::torrent_handle &h);
    struct HeldAlert {
        QString kind, id;
        lt::torrent_handle h;
    };
    std::vector<HeldAlert> m_testHeld;   // [readd-617] r3 tests: MX_TEST_READD_HOLD
    std::vector<std::shared_ptr<lt::aux::torrent>> m_testKept;   // [readd-617] r4 tests: MX_TEST_READD_KEEP
    QStringList m_testHold;
    bool m_testKeep = false;
    bool testDeleteRuns(const QString &id, const Torrent &f) const;
    void testKeep(const lt::torrent_handle &h);
    void testLetKeptGo();
    int m_testStallRenameAfter = -1;     // [readd-617] r3 tests: MX_TEST_READD_STALL_RENAME_AFTER
    int m_testRenameFailAt = -1;         // [readd-617] r4 tests: MX_TEST_READD_RENAME_FAIL_AT
    qint64 m_testEndWaitMs = -1;         // [readd-617] r4 tests: MX_TEST_READD_END_WAIT_MS
    bool m_testEndUnsettled = false;     // [readd-617] r3 tests: MX_TEST_READD_END_UNSETTLED
    qint64 m_leavingWatchMs = 60000;   // [readd-617] tests: MX_TEST_READD_WATCH_MS (dev builds)
    QStringList m_testSwallow;         // [readd-617] tests: MX_TEST_READD_SWALLOW (dev builds), alert kinds taken away once
    bool testSwallow(const char *kind);
    void scheduleAlerts();
    void drainAlerts();
    void handleAlert(lt::alert *a);
    void tick();                                   // 1 Hz
    void periodicSave();                           // 30 s
    void saveSessionState();
    int saveAllResume(int timeoutMs, bool flush);  // returns number saved
    void flushPieceEvents();
    Torrent &notePieces(Torrent &t);   // [iss-9] before adding to its pieceDone, pieceFail or pieceOnDisk
    QSet<QString> m_pieceEvents;       // [iss-9] ids of the torrents that have some
    // [rare-604] requestTrackers() asked before the torrent was in the session: answered when a torrent of the id is. By id,
    // not with the torrent: one added again in its place (Restart Download) answers it
    QSet<QString> m_trackersAsked;
    std::atomic<qint64> m_pieceFlushSteps{0};

    Torrent *find(const QString &id);
    // true if the command was queued because the torrent is not in the session yet
    bool defer(Torrent *t, std::function<void()> op);
    Torrent *find(const lt::torrent_handle &h);
    void loadPersisted();
    // [iss-9] the library seeds of the last session: after init(), kLibraryBatch at a time, each batch when
    // libtorrent has added the one before
    struct RecordFiles {   // a record's resume data and .torrent, read beforehand (side by side)
        QByteArray resume, torrent;
        bool torrentExists = false;
        bool unreadable = false;   // [seed-611] one of them is there and gave no bytes
    };
    bool restoreRecord(Record rec, bool haveRecord, QList<TorrentSnapshot> *snaps, const RecordFiles *files = nullptr);
    void scheduleLibraryBatch();
    void restoreLibraryBatch();
    void libraryBatchLanded();
    std::deque<Record> m_libQueue;
    QSet<QString> m_libPendingIds;   // record ids in the queue (one removed meanwhile is not there any more)
    QSet<QString> m_libInFlight;     // added from the queue, their add alert is not here yet
    std::atomic<int> m_addedInInit{0};
    int m_libTotal = 0, m_libDone = 0;
    qint64 m_libStartMs = 0, m_libBatchMs = 0;
    bool m_libBatchPosted = false;
    // synced false: not synced to the disk (a note a lost write costs little: the wish, which the resume data holds too)
    void persistRecord(const Torrent &t, bool synced = true);
    // [small-611] a record, resume data or .torrent whose write failed (on Windows a scanner or an indexer that holds the
    // file makes the replace fail): written again 1 s later, 5 s after that, then every 30 s (tick), and at the close
    // (teardown: at most 1 s for all). Always the newest state; a torrent that is gone gets nothing back
    enum : int { kUnwrittenRecord = 1, kUnwrittenResume = 2, kUnwrittenTorrent = 4 };
    struct Unwritten {
        int what = 0, failed = 1, rounds = 0;   // failed writes, rounds of retryUnwritten()
        qint64 dueMs = 0;
        QByteArray resume;   // the newest resume data taken: written as it is only at the close (no session to ask)
        bool resumeSynced = true, resumeClearsNames = false;
    };
    QHash<QString, Unwritten> m_unwritten;
    void unwritten(const QString &id, int what, const QString &err);   // a write failed
    void writtenNow(const QString &id, int what);                        // a write worked
    void retryUnwritten(bool closing);
    // [readd-617] r7: a removed torrent's record, resume data, .torrent or note that could not be removed (on Windows a
    // scanner, an indexer or a reader that holds it open without sharing its delete): removed again 1 s later, 5 s after
    // that, then every 30 s (tick), and once at the close. Meanwhile, and after a stop, <id>.gone beside it says that the
    // torrent was removed: a start never restores a record older than that mark, it removes what is left (settleGone).
    // A new add of the id ends it (its files are its own then)
    struct Unremoved {
        QStringList paths;
        int failed = 1, rounds = 0;
        qint64 dueMs = 0;
    };
    QHash<QString, Unremoved> m_unremoved;
    QString goneFile(const QString &id) const;
    void removeOrLater(const QString &id, const QString &path);
    void retryUnremoved(bool closing);
    QSet<QString> settleGone();   // at the start: the ids whose records are not restored
    void forgetGone(const QString &id);   // a new add of the id
    // [i2p-1] about to run in the normal session (libtorrent announces at once): no longer "never run", on the disk first
    void noteRunsOpenly(Torrent &t, const lt::add_torrent_params *atp = nullptr);
    // [probe-604] every add of a torrent of ours to libtorrent: while a fetch of its file list (bt_probe.cpp) holds the
    // same info hash, libtorrent would hand the add that fetch's torrent and remove it when the fetch ends. The torrent
    // then waits as not yet in the session (`later`, behindProbe: defer() keeps its commands, removeTorrent() drops
    // it), the fetch is stopped, and it is added when the fetch has left (probeAlert()). openly: noteRunsOpenly()
    void sessionAdd(Torrent &t, lt::add_torrent_params atp, bool openly = true);
    void deletePersisted(const QString &id, bool keepRecord = false, bool keepLeftNames = false);
    void requestResume(Torrent &t, bool infoDict = true);
    // [lt-1] a library file seeded as a torrent: nothing of it needs to survive a crash (its record, its
    // .torrent and "it is a seed" say all; the library hashes it again when they are lost). There can be
    // thousands: they cost no disk sync and no resume data
    static bool librarySeed(const Torrent &t) { return !t.rec.seededPath.isEmpty(); }
    // [seed-611] bt_norow.cpp. A library seed or a rowless torrent: outside libtorrent's queue, not on the LAN, on the DHT
    // in the paced turns (never a private one)
    static bool quietSeed(const Torrent &t) { return librarySeed(t) || t.rec.noRow; }
    struct RowStamp { qint64 size = -1, mtimeMs = 0, awaySinceMs = 0; QString root; };
    QHash<QString, QMap<QString, RowStamp>> m_rowStamps;   // rowless id -> the files it covers (canonical path) as they were
    QHash<QString, QString> m_unsharedFile;            // id -> the shared file of it that left the list (checkSharing)
    void loadRowless();                                // loadPersisted, first: the notes into m_rowStamps
    void readRowless(Record &rec);                     // loadPersisted: noRow from its note
    QSet<QString> m_rowlessPending;                    // noted in memory, not yet on the disk: they change nothing yet
    bool m_rowlessDirty = false, m_rowlessFlushQueued = false;
    std::atomic<qint64> m_rowlessWrites{0};
    std::atomic<bool> m_rowlessFrozen{false};
    QSet<QString> m_recordNames;                       // loadPersisted: the names in the records' folder
    bool m_recordsListed = false;                      // ... and whether it could be listed whole
    // a covered file of a rowless torrent not in the shared list ([i77c-618] one of m_unsurePaths is not: unsure says so)
    QString rowlessUnshared(const Torrent &t, bool *unsure = nullptr) const;
    // [mine-614b] the bytes of each file it has in whole pieces, when a file of it is not wanted (else empty: no look)
    std::vector<std::int64_t> completeUnwanted(const Torrent &t) const;
    void rowlessChanged();                             // the notes are written within kRowlessBatchMs
    bool flushRowless();                               // the notes, one synced write; then the pending ones run rowless
    void applyRowless(const QString &id);
    void noRowSettled(const QString &id);   // [mine-614e] see keepWithoutRow
    QHash<QString, quint64> m_noRowWordSeq;   // [mine-614e] the plugin's last word on a row that is not settled yet
    QMap<QString, RowStamp> stampsNow(Torrent &t);     // its complete wanted files as they are now
    // [ghost-618] a wanted file of it that the stamps do not cover (not whole on the disk when its row went): "" when none
    QString rowlessUncovered(const Torrent &t, const QMap<QString, RowStamp> &stamps) const;
    void cleanRecords();                               // after init(): cleanStrays(), settleUnrestorable()
    void cleanStrays();                                // files of a record that is gone (a crash in deletePersisted)
    QSet<QString> m_failedNow;                         // record ids restoreRecord() could not restore at this start
    // (never one whose files are there and could not be read: those are kept and tried again at the next start)
    void settleUnrestorable();                         // they go at the 2nd start in a row, after a day of running, 30 days old
    void accountUnrestorable();                        // the running time since the last account, to each failing record
    qint64 m_unrestorableAccountMs = -1;               // m_clock at the last account (-1: none fails)
    QJsonObject m_unrestorable;                        // unrestorable.json: id -> {starts, ranMs}
public:
    // [seed-611] the part files .<hash>.parts in these folders of torrents that are gone (the engine knows: no row, no
    // kept download, no delete waiting for them); one of a torrent this session holds stays
    void removeLeftPartFiles(const QStringList &folders, const QStringList &infoHashes);
private:
    void checkRowless();                               // a covered file deleted or changed: it ends, with its part file
    bool rowlessMayRun(const Torrent &t) const;        // held out of the session: every shared file of it shared again
    bool rowlessHeld(Torrent &t, QStringList *back);   // applySharing: held since the start (back: may run now)
    void releaseRowless(const QStringList &ids);
    // [btfix11-618] The one gate of running a torrent. A stop calls forgetRuns: every note that would run it later is dropped
    // there (a note added later belongs there), and it leaves its mark (Torrent::stoppedFor, or the record's own word). And
    // whatever runs one (h.resume(), auto_managed: libtorrent resumes a paused torrent that is made auto-managed) goes
    // through runNow / setAutoManaged / sessionAdd, which ask whyNotRun first: a note left behind runs nothing, it is logged.
    // Note: something noted before (a hold's end, a rename's); Asked: the user or its row asks now; Check: only for its
    // check; Add: the flags it is added with
    enum class Ask { Note, Asked, Check, Add };
    const char *whyNotRun(const Torrent &t, Ask ask) const;   // null: it may run
    bool refuseRun(Torrent &t, const char *who, Ask ask);     // whyNotRun, with its line in the log
    void forgetRuns(Torrent &t);
    bool runNow(Torrent &t, const char *who, Ask ask = Ask::Note);
    void runBack(Torrent &t, int run, const char *who);   // Record::heldRun given back
    void runAgain(Torrent &t, const char *who, Ask ask = Ask::Note);                     // [bt-defaults] resume: the user's torrents in libtorrent's queue, a library seed outside it
    void askFlush(Torrent &t);                     // [lt-1] flush_cache(), counted
    bool partPadAsk(Torrent &t, const lt::file_error_alert &a);
    void noteExportOrigin(Torrent &t, const lt::file_error_alert &a);   // [part-612] a part file read short: made whole, tried again
    void partPadFlushed(Torrent &t);
    qint64 padPartFile(const Torrent &t, QString *why) const;
    QString partPadText(const Torrent &t, const QString &why) const;
    void fence(Torrent &t);                        // [lt-1] ... which tells when everything verified until now is written
    void onFlushed(Torrent &t);                    // [lt-1]
    void checkWritten();                           // [lt-1] which verified pieces are in the files now
    void saveForQuit(Torrent &t);                  // [lt-1]
    // [lt-1] what the library seeds uploaded, ever: one small file for all of them (one sync, and only when
    // something was uploaded since), because they have no resume data of their own
    void saveSeedUploads(bool exact);              // exact: asks libtorrent (quit); else the last status
    QHash<QString, qint64> m_seedUploads;          // torrent id → bytes
    QSet<QString> m_droppedSeeds;                  // a crash took their record: their count goes on when seeded again
    bool m_seedUploadsDirty = false;
    void findPeersNow(Torrent &t, qint64 nowMs);   // [lt-1] a download without peers asks the DHT itself
    void checkListening(qint64 nowMs);             // [lt-1] nothing listens: another port
    // [i2p-615] libtorrent's i2p acceptor (STREAM ACCEPT) that fails: libtorrent makes the next one after 1 to 60 s.
    // The user's log is told once when they keep failing, and once when they work again; each failure goes to the
    // log of the program only. One fails at every new SAM session (the old session's), that is no news
    void i2pListenFailed(const QString &msg, qint64 nowMs);
    void checkI2pListening(qint64 nowMs);
    int m_i2pListenFails = 0;
    qint64 m_i2pListenLastFailMs = 0;
    bool m_i2pListenTold = false;
    // [i2p-616] when the user last closed the SAM session there was (other tunnels, another bridge, I2P off): the
    // acceptor of that session ends then, which is no failure in a row; and how many such failures are still not counted
    qint64 m_i2pUserReopenMs = 0;
    int m_i2pUserReopenSpare = 0;
    void writeResume(const lt::add_torrent_params &p);
    // [iss-12] bt_rename.cpp
    void applyNamesAt(Torrent &t, lt::add_torrent_params &atp);   // at every add: each file under the name it is found under
    QString torrentName(const Torrent &t) const;                  // the name shown (renamed: the one on the disk)
    void noteNames(const Torrent &t, TorrentSnapshot &s) const;   // renamed files and name in a snapshot
    void renameNext(Torrent &t);
    void renameFailed(Torrent &t, const QString &why);
    bool afterRename(Torrent *t, std::function<void()> op);   // true: op runs once the rename ended
    void onFileRenamed(const lt::torrent_handle &h, int index, const QString &newName, const lt::error_code *ec);
    void finishRename(Torrent &t);
    // [iss-12] the paths the other torrents of this session use (a user rename is refused onto them)
    QSet<QString> otherTorrentFiles(const Torrent *self, bool caseSensitive, QSet<QString> *folders = nullptr) const;
    QHash<QString, QString> m_namesText;                          // the files that got free names before the add (told after it)
    void holdForNames(Torrent &t, lt::add_torrent_params &atp);   // a torrent whose names are not decided: nothing downloads
    void restoreNamesState(Torrent &t, lt::add_torrent_params &atp);
    void settleCutMove(Torrent &t, lt::add_torrent_params &atp);   // [del-611] a move a stop cut (Record::movingTo)   // at the start: held again, or the files it wanted
    // [net-611] the file at `path` in the folder a move goes to is the move's own (Record::movingOwn)
    static bool movedHere(const Record &rec, int index, const QString &path, qint64 torrentSize);
    static void putCut(const Torrent &t, TorrentSnapshot &s);   // [net-611] Torrent::cut into a snapshot
    std::vector<lt::download_priority_t> wantedPriorities(const Torrent &t) const;   // Record::wantFiles as priorities
    bool deferNames(Torrent *t, std::function<void()> op);       // true: op runs once its names are decided
    void namingStep(Torrent &t, bool ok, const QString &why);    // a move of decideNames() ended (storage_moved...)
    void startNaming(Torrent &t);                                 // the first move of the steps (also a try again)
    void retryNames(const QString &id, bool now);                 // a failed step: again now (Resume) or after a pause
    void namesApplied(Torrent &t);                                // decideNames() is in effect: it downloads
    void namesWaitEnds(Torrent &t, bool downloading, qint64 lookUntil = 0);   // [frag-611] once the priorities hold
    void leaveNamesWait(Torrent &t);                              // see NamesWait
    void removeStage(Torrent &t);                                 // the folder of the steps, only if it is empty
    void recountPeers();                                          // every torrent's list of peers counts its candidates again
    void writeTorrentFileNow(Torrent &t);                         // the .torrent of a held torrent at its metadata
    void onMetadata(Torrent &t);
    // the priorities its metadata brings in (wanted files, stream, ...); given: the file priorities just given (libtorrent
    // reports them only after a disk job)
    void metadataPriorities(Torrent &t, const std::vector<lt::download_priority_t> *given = nullptr);
    // [iss-4] bt/autoTrackers: what the torrent lacks of the list, in a tier after its own trackers (never a private torrent,
    // never one only over I2P, never one the user removed); for all torrents when the list changed against `old`
    void applyAutoTrackers(Torrent &t);
    void applyAutoTrackersToAll(const QStringList &old);
    void applyWanted(Torrent &t, const QList<int> &indexes);
    // [frag-611] the origin of the files libtorrent makes: which wanted files are not on the disk before libtorrent can
    // write (noteAbsent, true when the record changed), and the identity of each when it first appears (noteOrigins)
    bool noteAbsent(Torrent &t, const lt::file_storage &fs, const std::vector<lt::download_priority_t> &want, const std::string &save);
    void noteOrigins(Torrent &t, qint64 nowMs);
    // [frag-611] the change time of file i (with an origin) looked at: one that moved is noted when libtorrent may have
    // written (libtorrentMay), else it is somebody else's write and the file has no origin from then on. True: changed
    enum class Look { Libtorrent, Rule, Ours, Other };   // Other: [frag-611] libtorrent cannot write it (set aside): a change is not its
    bool lookOrigin(Torrent &t, int i, Look how, const QString &at = QString());   // at: [frag-611] the file is there, not under its name
    bool libtorrentWriting(Torrent &t, int i) const;   // its progress grew since the last look
    void writtenProgress(const Torrent &t, std::vector<std::int64_t> &fp) const;   // [frag-611] written or being written
    void takeLeftWord(Torrent &t);   // [own2-612] bt_norow.cpp
    void bookOrigins(const Torrent &t);         // [i77-618] bt_norow.cpp: the origins as they are now (OriginBook)
    void bookWritten(Torrent &t);               // and what it wrote (not while it checks)
    void bookIfMissing(Torrent &t);             // [i77-618] each tick: one not in the book
    void bookForgetWritten(const Torrent &t);   // before what can make it less
    void bookDrop(const QString &id);           // it leaves, or it is no longer known
    bool settleOrigins(Torrent &t, bool persist = false);   // the flush for the look at files that stood still is done
    void settleSoon(Torrent &t);      // a pause or an untick: the flush and the look at once
    void takeProgress(Torrent &t);    // the progress of the files being written, right before a flush is asked for
    void takeGrowth(Torrent &t);      // ... and a file grown since the last look is being written
    void flushAndSettle(Torrent &t);  // [frag-611] a drop's flush, the files being written looked at after it
    void settleForClose();            // going offline: every file being written settled, the records written
    void markForEnd();                // the end: the files to look at when the session has ended
    void settleAfterEnd();            // ... looked at, settled, the records written
    void checkOriginsAtStart(Torrent &t, const std::string &save);   // a change while OctoMX did not run is not libtorrent's
    void noteOursAll(Torrent &t);     // after OctoMX's own rename or move of the files
    bool wishInFlight(Torrent &t) const;   // [iss-47] round 3
    void dropReleased(Torrent &t);                                 // [after-files]
    // [frag-611] bt_drop.cpp: the drop of files while the torrent runs (Torrent::Swap)
    QString swapRefusal(const Torrent &t, const lt::torrent_status &st) const;   // empty: it may run now
    bool startSwap(Torrent &t, const QList<int> &going, const lt::torrent_status &st, const std::string &save);
    void swapReadNext(Torrent &t);
    void swapPieceRead(Torrent &t, const lt::read_piece_alert &ra);
    void swapFlushed(Torrent &t);
    void swapResume(Torrent &t, const lt::add_torrent_params &p);
    void swapResumeFailed(Torrent &t);
    void swapRemoved(Torrent &t);
    void swapLateContent(Torrent &t, const std::string &save);   // [drop-612]
    void swapStopTrackers(Torrent &t);                // [drop-612]
    void stayingBlocks(Torrent &t, const lt::torrent_status &now, const std::vector<lt::partial_piece_info> &queue);   // [stay-612]
    void putOwnWrites(Torrent &t, int piece);   // [stay-612]
    void swapStopAlert(lt::alert *a);
    void swapStopped(Torrent &t, bool timeUp);
    std::unordered_map<lt::torrent_handle, QString> m_swapStopping;   // [drop-612] paused for the trackers' stop
    void swapAdded(Torrent &t);
    void swapSettled(Torrent &t);
    bool swapPutBack(Torrent &t);   // the files set aside under their names again (false: one could not be)
    void swapRelease(Torrent &t);
    void swapFilesDone(Torrent &t, bool removed);
    void swapReaddNext(Torrent &t);
    void swapPieceDone(Torrent &t, int piece, bool ok);
    void swapChecked(Torrent &t);
    void swapEnd(Torrent &t, const QString &how);
    void swapAbort(Torrent &t, const QString &why);   // before anything changed: the files wait for the completion
    void swapRowGoes(Torrent &t);      // [seed-611] keepWithoutRow while it runs
    void swapRowlessNow(Torrent &t);   // at its end: keepWithoutRow again
    void swapRecover(Torrent &t);                     // at the add after a start: a drop a crash cut
    void swapApplyHolds(Torrent &t);
    void swapKeepPeers(Torrent &t);
    bool swapDefer(Torrent *t, std::function<void()> op);   // [frag-611] D4
    bool swapAsideNow(const Torrent &t) const;
    static void swapHoldInParams(lt::add_torrent_params &atp, const QVariant &touch);
    void swapRunPutBackOps(Torrent &t);
    void swapRunOps(Torrent &t);
    void swapForRemoval(Torrent &t, bool deleteFiles);
    void swapWait(Torrent &t);
    void swapLookAway(Torrent &t, qint64 nowMs);
    // [btaway-618] the folders of the downloads held at the start (Torrent::folderWait)
    void lookHeldFolders(qint64 nowMs);
    static void keepWish(Record &rec);   // [btaway-618] round 6
    // [btaway-618] round 6 (the general rule)
    static bool finishedWithRow(const Record &rec) { return rec.complete && !rec.noRow && rec.seededPath.isEmpty(); }
    static void holdInParams(Torrent &t, lt::add_torrent_params &atp);
    bool letFetch(Torrent &t, const char *why);   // false: it stays held (leaving, or endUploadHold's gate)
    // [btaway-618] round 8d: the only place the hold ends. The gate: a torrent with Record::changedKept and no check that may
    // repair (checkAsked) stays held, whoever asks (also "it is whole": a kept file may be unwanted now). false: still held
    bool endUploadHold(Torrent &t, const char *why);
    void changedKeptFound(Torrent &t);     // [btaway-618] round 8d
    void holdForChangedKept(Torrent &t);   // [btaway-618] round 8d
    void uploadHoldChecked(Torrent &t);
    bool judgeChangedAtStart(Torrent &t, lt::add_torrent_params &atp);   // true: a file it wants is gone
    QString freeNameBeside(Torrent &t, lt::add_torrent_params &atp, int i);
    static bool wholeInParams(const lt::add_torrent_params &atp);
    void freeNamesForUnwanted(Torrent &t, lt::add_torrent_params &atp, const std::vector<lt::download_priority_t> &before = {});   // [btaway-618]
    struct HeldFolder {
        bool there = false;
        bool filesThere = false;
        bool release = false;
        bool prove = false;   // [btaway-618] round 8: held, files at its names on the drive read now: the proof of its pieces
        QString root;
    };
    static QStringList claimedFiles(const lt::add_torrent_params &atp, int max = 16, const lt::typed_bitfield<lt::piece_index_t> *have = nullptr);
    // [btaway-618] round 8: the proof that the files at a held torrent's names are its data (every piece its resume data
    // said it had hashes right again from them, one at least), read on a thread of its own, one torrent at a time
    struct PieceProof {
        enum class Answer { Proven, Wrong, Unreadable, NoPieces, NoV1, DriveChanged, Stopped, Changed };   // Changed: [btaway-618] round 8c
        std::atomic<bool> done{false};
        std::mutex mutex;
        Answer answer = Answer::NoPieces;
        int checked = 0, claimed = 0, wrong = -1;
        QList<int> unproven;   // files wanted that sit at their names and proved nothing (no right piece of their own)
        int ownFiles = 0;      // files at their names proven the torrent's
        QList<int> dropPieces;   // claimed pieces that touch a file sent to a free name: off its record before the add
        std::atomic<bool> cancel{false};
        std::shared_ptr<HashGate::Job> job;   // its place in the gate's queue (an ordinary job: not `last`)
        QString folder, root;   // the folder read, the drive read at it (mx::storageRootOf) when the read began
        // [btaway-618] r8b review (M1): every wanted path as it was at the end of the read (pinOf): looked at again just
        // before the release (proveHeld); any difference, also nothing there before and a file now, reads it again
        std::map<int, std::pair<QString, QString>> pins;   // file index: its path, its pin
        int changedAt = -1;    // [btaway-618] round 8c (Answer::Changed): the file that changed during the read
        qint64 cancelMs = -1;  // [btaway-618] round 8c: Worker::m_clock when it was cancelled (a removal; -1: not)
    };
    static QString pinOf(const QString &path);   // [btaway-618] r8b review (M1): what is at a path now, as a text
    QHash<QString, int> m_proofChanged;          // by torrent id: proofs in a row whose files changed after their read
    QHash<QString, std::shared_ptr<PieceProof>> m_proofs;   // by torrent id: the one out
    std::shared_ptr<HashGate> m_gate;                       // [btaway-618] round 8 (setHashGate); none: not paced
    std::thread m_proofThread;                              // the proof that is out (joined at its answer, cancelProof)
    void cancelProof(const QString &id);                    // empty: all (the end)
    bool heldAsked(Torrent *t, bool check);
    void heldFlags(const Torrent &t, TorrentSnapshot &s) const;
    void giveAuto(Torrent &t, const char *who, Ask ask = Ask::Note);   // auto_managed, or noted for after an upload hold
    void postHeld(const Torrent &t);
    QStringList m_proofQueue;                              // torrent ids waiting for their proof
    QHash<QString, QString> m_proofFailed;                 // by torrent id: the drive read when its files were proven not its data
    void queueProof(const Torrent &t, const QString &root);
    void proveHeld();
    // zero: a torrent with nothing on record (files: the names of the files it wants; else those it claims data in)
    static HeldFolder folderNow(const QString &save, const QString &noted, const QStringList &files, bool zero = false,
                                const std::function<QStringList()> &all = {});
    static std::function<QStringList()> allWanted(const lt::add_torrent_params &atp);   // [btaway-618] r8b review
    static bool nothingOnRecord(const Torrent &t, const lt::add_torrent_params &atp);
    static QStringList wantedFiles(const lt::add_torrent_params &atp, int max = 16);
    static bool mayRelease(const QString &noted, const HeldFolder &h);   // [btaway-618] round 6
    static bool onTakeDrive(const Torrent &t, const QString &driveNow);   // [btaway-618] review item 4
    HeldFolder heldFolderNow(const QString &save, const QString &noted, const QStringList &files, bool zero = false,
                             const std::function<QStringList()> &all = {});
    QHash<QString, std::pair<qint64, HeldFolder>> m_folderAtStart;   // [btaway-618] heldFolderNow
    void noteDataDrive(Torrent &t, qint64 nowMs);
    void checkInFullOnOtherDrive(Torrent &t, lt::add_torrent_params &atp, const QString &noted, const QString &now);
    struct HeldLook {
        std::mutex mutex;
        QHash<QString, HeldFolder> seen;   // by torrent id
        std::atomic<bool> done{false};
    };
    static constexpr int kMaxHeldLooks = 4;                   // [btaway-618] looks out at a time
    QHash<QString, std::shared_ptr<HeldLook>> m_heldLooks;   // [btaway-618] by folder: the look that is out
    // [btaway-618] round 6: the files of a torrent judged on a thread of its own before its add (takeHeldAt): which are
    // the torrent's (every byte its pieces, zeros, or blocks its resume data lists as written: leftoverIsOwn) and which
    // somebody else's
    struct FileJudge {
        quint64 gen = 0;   // [btaway-618] review r6 re-check: the take it answers (Torrent::takeGen)
        std::atomic<bool> done{false};
        std::mutex mutex;
        QList<int> theirs;
        QMap<int, QString> why;
        QList<int> ours;
    };
    QHash<QString, std::shared_ptr<FileJudge>> m_judges;   // by torrent id
    void takeJudged();
    void checkInFullNow(Torrent &t, lt::add_torrent_params &atp);
    QHash<QString, qint64> m_heldLookMs;                      // by folder: when it was last asked
    bool swapTouchesTaken(const Torrent &t, int piece) const;
    void swapNoteOwnWrites(Torrent &t);
    static QString asideName(const QString &path, const QString &mark);
    void noteRenamedOrigin(Torrent &t, const std::shared_ptr<const lt::torrent_info> &ti, const std::string &save, const QString &from,
                           const QString &to, const mx::FileIdentity &before);
    bool swapFlushAgain(Torrent &t);   // before it leaves the session: the peers it connected to, again when it is back
    void swapMask(const Torrent &t, TorrentSnapshot &s) const;
    QString sidecarFile(const QString &id) const;
    static QString dropMarkOf(const QByteArray &resume);
    static qint64 newDropSerial();
    void dropStaleSidecars();
    void applyStreamPriorities(Torrent &t, bool force = false);   // [str-1] every piece by naturalPiecePriority()
    void streamRowsNamed();   // [ghost-618] r2 a tell names a torrent the stream folder's rule restricted: let go
    void setAutoManaged(Torrent &t, const char *who, Ask ask = Ask::Note);   // [ghost-618] r2 auto-managed, unless the guard holds it or no row names it
    bool uploadOnlyFree(const Torrent &t) const;        // [ghost-618] r5 upload_mode may be lifted: no damaged record's, not held before the guard
    bool guardHoldsUploadOnly(const Torrent &t) const;  // [ghost-618] r5 the guard holds it upload only now
    void askOnDisk(Torrent &t, int piece);                         // [str-1]
    void readForOnDisk(const QString &id, int piece);
    bool pieceIsInFiles(const Torrent &t, int piece, const char *data, int size) const;
    void applyReservations(Torrent &t);
    void applyFirstLast(Torrent &t);   // [dl-1] after anything that rewrites piece priorities
    lt::download_priority_t naturalPiecePriority(const Torrent &t, int piece) const;
    bool reallyFinished(const Torrent &t) const;
    void checkFinished(Torrent &t);
    void enforceSeedLimits(Torrent &t);
    bool seedLimitHolds(const Torrent &t, const lt::torrent_status &st) const;   // [iss-47]
    void releaseSeedLimits();                                                    // [iss-47]
    void flushHeld(Torrent &t);
    TorrentSnapshot makeSnapshot(Torrent &t, bool withFiles = true);
    void refreshQueue(Torrent &t);   // [ui-i]
    void refreshPeers(Torrent &t, qint64 nowMs, QList<TransferInfo> &upChanged, QSet<QString> &seenUp);
    void refreshChannels(Torrent &t, qint64 nowMs, const std::vector<lt::peer_info> &peers);   // [engine-4]
    void sweepUploads(qint64 nowMs, const QSet<QString> &refreshedTorrents, const QSet<QString> &seenUp,
                      QList<TransferInfo> &upChanged);
    void updateStatus();
    void applySettingsNow();
    lt::settings_pack currentPack() const;
    void applyPeerClassFilter();
    void applyIpFilter();
    void wakeTorrent(Torrent &t);
    void refreshSoon(const QString &id);
    void diagAlert(lt::alert *a);                  // [diag-1]
    void postDiag();                               // [diag-1]   // re-read status shortly after async priority changes    // reconnect after leaving libtorrent's finished state (see .cpp)

    QPointer<QObject> m_sinkObj;
    WorkerSink *m_sink;
    std::shared_ptr<OriginBook> m_book;   // [i77-618]
    QString m_dataDir;
    QString m_streamDir;   // [str-1]
    bool m_streamPeersKept = false;
    bool m_heldDialsOff = false;   // [frag-611] seeding_outgoing_connections off: see applyStreamPeers
    std::unique_ptr<lt::session> m_ses;
    std::atomic<lt::session *> m_sesMain{nullptr};    // [limit-617] r3 m_ses while it lives, for the main thread (r4 setUploadFromMainThread())
    std::atomic<bool> m_ratesStale{false};            // [limit-617] r4 setUploadFromMainThread() set libtorrent's limit
    Config m_cfg;
    bool m_online = false;
    std::atomic<bool> m_quitSaving{false};   // [safe-1]
    std::atomic<int> m_hurryMs{0};            // [i77c-618] hurry()
    int m_port = 0;              // configured/derived port for listen_interfaces
    int listenPortFor(const Config &cfg);   // [lt-1] the configured port, or a random one that works
    bool m_listenFailed = false;
    qint64 m_listenSinceMs = 0;  // [lt-1] listening since / last try of another port
    int m_downBps = 0, m_upBps = 0;
    QStringList m_userNodes, m_userTrackers;
    std::map<QString, Torrent> m_t;
    QSet<QString> m_sharedPaths;   // [net-3] the last shared list (canonical paths)
    QSet<QString> m_heldPaths;     // [mine-614b] files held by a download of OctoMX (applySharing)
    // [i77c-618] files that may have left the list (the plugin waits for the disk's answer on a file of the same name
    // in it): their torrents are held, neither served nor stopped, until the next applySharing without them
    QSet<QString> m_unsurePaths;
    void holdUnsure(Torrent &t, bool hold, bool runAgainAfter = true);
    bool unsureFileOf(const Torrent &t) const;   // releaseTorrent: added held
    bool m_heldKnown = false;       // [mine-614b] the plugin can say which files a download holds (it has the library)
    QSet<QString> m_offlineSeeds;   // [iss-47] B6 ids of library seeds the plugin keeps while their folder is offline
    FolderNets m_nets;              // [net-611] G4 applySharing
    bool offByFolder(const QString &path) const { return m_nets.offAt(path) & FolderNets::bit(Net::BitTorrent); }
    qint64 m_tracesSavedMs = 0;   // [iss-47] m_clock
    bool m_haveSharing = false;
    QString listedAs(const Torrent &t, const QString &path) const;   // [btfix11-618]
    void shareNoteFollows(Torrent &t, int index);                   // [btfix11-618]
    int writesNeighbour(Torrent &t, int i, const std::function<bool(int)> &staysUnwanted);   // [btfix11-618] applyWanted, foreignFiles
    QSet<QString> followShared(Torrent &t, const QString &save, const QStringList &current, bool *dirty);   // [btfix11-618]
    void checkSharing(Torrent &t);
    void pauseTellingTrackers(Torrent &t, std::function<bool(const Torrent &)> still, Torrent::Stopped what = Torrent::Stopped::No);   // [seed-611]
    bool announceInFlight(const Torrent &t) const;
    void pauseWaited(Torrent &t, bool timeUp);
    void checkOfflineSeed(Torrent &t);   // [iss-47] B6
    void noteTrace(Torrent &t);           // [iss-47] audit point 4: changed
    void saveTraces(bool all);           // [iss-47]
    void tellTraces();                   // [iss-47]
    // [iss-47] round 3: library seeds take turns on the DHT, and the DHT's send budget leaves room for answers
    void libDhtJoin(Torrent &t);
    void libDhtTick(qint64 nowMs);
    qint64 libDhtGapMs() const;
    void applyDhtBudget();
    // [maps-1] bt_map.cpp: the DHT for the Networks page
    void mapAlert(lt::alert *a);
    void tellMap();
    void tellMapCounters(lt::span<std::int64_t const> c);
    bool m_mapWatched = false;
    QTimer *m_mapTimer = nullptr;
    qint64 m_mapAskedMs = -1;            // m_clock: asked, the answer is not complete; -1: nothing asked
    QList<DhtTable> m_mapTables;         // of the answer that is coming in
    MapMemory m_mapMemory;
    QList<int> m_mapMetrics;
    qint64 m_dhtStored = 0;
    std::unordered_map<lt::torrent_handle, QString> m_byHandle;
    std::map<QString, UpRow> m_up;
    UpMemory m_upMem;   // [iss-1] ids of the upload rows, counts of ended ones (bounded, see bt_up_memory.h)
    std::atomic<bool> m_alertsPending{false};
    QTimer *m_tick = nullptr;
    QTimer *m_statsTimer = nullptr;   // [bw-2] session stats every 100 ms
    QTimer *m_saveTimer = nullptr;
    QTimer *m_stateTimer = nullptr;
    QTimer *m_writtenTimer = nullptr;   // [lt-1]
    QElapsedTimer m_clock;
    const ProfileClock *m_profileClock = nullptr;   // [audit-611]
    // network status
    QSet<QString> m_listen;      // "ip:port" tcp listen sockets
    int m_listenPort = 0;
    QString m_externalIp;
    int m_dhtNodes = 0;
    bool m_incoming = false;
    qint64 m_lastRecv = -1, m_lastSent = -1, m_lastStatsMs = 0;
    qint64 m_lastRecvPayload = 0, m_lastSentPayload = 0;
    int m_idxRecvPayload = -1, m_idxSentPayload = -1;
    int m_idxDhtIn = -1, m_idxDhtOut = -1, m_idxTrackerIn = -1, m_idxTrackerOut = -1; // [glue-3]
    int m_idxLimDownBytes = -1, m_idxLimUpBytes = -1;   // [bw-2] bytes waiting for the rate limit
    int m_idxDownPeers = -1, m_idxUpPeers = -1;         // [bw-2] peers with requests outstanding
    int m_idxUpUnchoked = -1;                           // [limit-616] r2 peers we unchoked (optimistic ones too)
    std::shared_ptr<PacingState> m_pacing = std::make_shared<PacingState>();
    std::shared_ptr<NamesWait> m_namesWait = std::make_shared<NamesWait>();   // [iss-12]
    int m_namesWaitSeq = 0;   // [frag-611] Torrent::namesWaitSeq
    int m_upPeers = 1;
    qint64 m_lastOtherRecv = 0, m_lastOtherSent = 0;   // [bw-2] DHT + tracker counters
    int m_appliedSendBuf = -1;
    void updatePacingPeers(int downPeers, int upPeers, qint64 recvBytes);
public:
    // [limit-616] r2 how many uploads libtorrent counts as in the shared upload limit: its peers with requests waiting,
    // at most the peers it unchoked (num_peers_up_requests also counts choked peers whose allowed-fast requests wait:
    // while many join it rose far above the unchoke slots, and those get a few blocks at most), at least one while one
    // waits
    static int uploadFlows(int withRequests, int unchoked) { return withRequests <= 0 ? 0 : qBound(1, unchoked, withRequests); }
private:
    qint64 m_pacingSinceMs = -1, m_pacingRecv0 = 0;
    qint64 m_lastWireRecv = -1, m_lastWireSent = 0;
    int m_rateDown = 0, m_rateUp = 0;
    int m_idxDhtNodes = -1, m_idxRecv = -1, m_idxSent = -1, m_idxIncoming = -1;
    int m_resumePending = 0;     // outstanding save_resume_data requests
    QSet<QString> m_banned;
    // [diag-1] connection test
    QString m_listenError;
    int m_listenErrorPort = 0;
    std::vector<qint64> m_incomingMs, m_incomingUtpMs;   // accepted incoming connections (last 15 min)
    int m_connectOk = 0, m_connectFailed = 0;
    int m_idxDhtMsgIn = -1;
    qint64 m_dhtMsgIn = 0;
    // [iss-47] round 3: queries of other nodes that libtorrent dropped (its DHT send budget was spent), the DHT's bytes
    int m_idxDhtDropped = -1;
    qint64 m_dhtDropped = 0, m_dhtBytesIn = 0, m_dhtBytesOut = 0;
    std::deque<QString> m_libDht;        // library seeds in the order of their turns on the DHT
    QSet<QString> m_libDhtIds;           // the ones in it
    qint64 m_libDhtNextMs = 0;           // m_clock: the next turn
    int m_dhtBudgetBps = -1;             // dht_upload_rate_limit as last set (-1: libtorrent's default, not set yet)
    QHash<QString, PortMapping> m_ownMaps;   // libtorrent's own mappings ("TCP/6881")
    // [parent-files] metadata-only fetches (bt_probe.cpp)
    struct Probe {
        lt::torrent_handle h;
        bool inSession = false;
        bool stopping = false;
    };
    std::map<QString, Probe> m_probes;
    std::unordered_map<lt::torrent_handle, QString> m_probeByHandle;
    // [parent-files] a fetch asked for again while the cancelled one still leaves the session: started after it
    std::map<QString, std::shared_ptr<lt::add_torrent_params>> m_probeRestart;
    std::atomic<int> m_probesInSession{0};
    bool probeAlert(lt::alert *a);   // true: the alert was a probe's and is handled
};

} // namespace bt
} // namespace mx
