// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX core: the shared-files library: LibraryService (UI) + LibraryAccess (plugins).
//
// * Shared folders and exclusions are persisted in the DB (shared_folders, library_excluded).
//   The incoming directory is shared implicitly while transfers/shareCompleted is on.
// * Scanning walks the folders in a worker thread; the hash cache (library_files, keyed by
//   path+size+mtime) is consulted there, so unchanged files are never re-hashed.
// * New/changed files are hashed by mxhash::MultiHasher (ed2k + part hashes, AICH, SHA-1, TTH,
//   SHA-256) on background threads (library/hashThreads), with best-effort audio metadata.
// * [hash-1] Hashing the shares must not be felt: the threads run behind everything else (CPU and disk,
//   mx/background.h) and ask mx/hash_gate.h between two blocks, which pauses them (library/hashPaused),
//   slows them while the engine downloads or checks (library/hashGiveWay) and keeps the speed limit
//   (library/hashLimit). Files somebody waits for (requestHash) have a pool of their own and never wait.
// * QFileSystemWatcher + a periodic timer (library/rescanIntervalMin) trigger rescans.
// * sharedFilesUpdated() (debounced 2 s) carries the list of HASHED files; the NetworkManager
//   forwards it to every plugin's setSharedFiles().
// * LibraryAccess methods are thread-safe (plugins may call read() from their own threads).
#pragma once

#include <QtCore/QRegularExpression>

#include <QtCore/QElapsedTimer>
#include <QtCore/QFileSystemWatcher>
#include <QtCore/QFutureWatcher>
#include <QtCore/QHash>
#include <QtCore/QMutex>
#include <QtCore/QPointer>
#include <QtCore/QReadWriteLock>
#include <QtCore/QSet>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>

#include "core/hash_keep.h"
#include "mx/file_pass.h"
#include "mx/plugin.h"
#include "mx/services.h"

#include "mx/hash_gate.h"
#include "mx/file_fate.h"
#include "mx/file_identity.h"

namespace mx {

class Database;
class LibraryDao;
class OnePass;
class PublishView;

class Library : public LibraryService, public LibraryAccess {
    Q_OBJECT
public:
    Library(Settings *settings, Database *db, QObject *parent = nullptr);
    ~Library() override;

    void start();                       // load folders from the DB, first scan, timers, watcher
    void stop(int waitMs = 3000);       // cancel hashing and wait for the workers
    // Test helper: process events until no scan/hash work is pending (or timeout). True if idle.
    bool waitIdle(int timeoutMs);

    // ---- LibraryService
    QList<SharedFolder> folders() const override;
    void addFolder(const QString &path, bool recursive = true) override;
    void removeFolder(const QString &path) override;
    void rescan() override;
    QList<SharedFile> files(const QString &folder = QString()) const override;
    int fileCount() const override;
    qint64 totalBytes() const override;
    bool isScanning() const override;
    QString scanStatus() const override;
    QString hashingNote() const override;             // [hash-1] "paused", "slower while downloads run"
    void unshareFile(const QString &path) override;   // a file or a whole sub-directory
    void unshareFiles(const QStringList &paths) override;   // [unshared-617] many at once: one pass, one transaction
    // [unshared-617] issue 76: the greyed rows of Shared Files (mx/services.h). Main thread, no disk access: the sizes and
    // times come from the entries that were erased by the unsharing, else from a look on the scan's thread (at each scan,
    // and right after an unsharing whose path had no entry)
    QList<UnsharedPath> unsharedPaths() const override;
    void shareAgain(const QStringList &paths) override;
    // [unshared-617] OctoMX itself takes this file or folder out of the shares (the files of a torrent that runs only over
    // I2P: offered openly, they would show who has them): as unshareFile, and marked (kv "libraryKeptOut") so that Shared
    // Files never lists it among what the user unshared (Share Again would offer it openly). A path that is unshared
    // already is only marked. 0: marked before; 1: unshared before, marked now; 2: unshared and marked now
    // (reshareFile undoes both)
    int keepOut(const QString &path);
    // [unshared-617] the marks of keepOut() go (the torrent no longer runs only over I2P, or the change was refused): the
    // paths stay unshared, and are listed as the user's unshared files from now on
    void releaseKeptOut(const QStringList &paths);
    bool keptOut(const QString &path) const { return m_keptOut.contains(normPathOf(path)); }
    QStringList keptOutPaths() const { return QStringList(m_keptOut.cbegin(), m_keptOut.cend()); }
    // [unshared-617] round 2: a core whose engine makes the marks of keepOut() at its load says so before the library
    // starts (DownloadEngine's constructor): until keptOutKnown() in this session, unsharedPaths() lists nothing, since
    // a file of a torrent that runs only over I2P may not be marked yet (a profile of 6.16 has none; a paused or finished
    // torrent's own marking runs only at its metadata, completion, move or mode change). A library without an engine
    // (the library's own tests) lists from the start; the engine says it after its load, or never in this session
    // when a download's record could not be read (nothing is known then)
    void waitForKeptOut() { m_keptOutWait = true; m_keptOutKnown = false; }
    void keptOutKnown();
    bool keptOutWaits() const { return m_keptOutWait && !m_keptOutKnown; }
    // [unshared-617] tests: paths looked at on the scan's thread for unsharedPaths() since the start
    qint64 unsharedLooksForTest() const { return m_look->unsharedLooked.load(); }
    void forgetPaths(const QStringList &paths) override;   // [ui-j] deleted from the disk
    // [pubview] where a shared file is really published, through the core's PublishView (RealCore sets it;
    // without one, as in the library's own tests, the answers are empty: not known)
    QList<PublishInfo> publishInfo(const QString &path) const override;
    QList<PublishTotals> folderPublishInfo(const QString &folder) const override;
    QDateTime folderPublishCountedAt(const QString &folder) const override;
    void setPublishView(PublishView *view);
    // [net-611] networks switched off for folders (mx/folder_nets.h). The choices live here: stored in the kv table
    // (ns "folderNets"), stamped on every entry (SharedFile::netsOff), kept while they restrict something: a choice
    // goes only when its folder is really deleted on a drive that is there, or when no shared folder holds it any
    // more. A folder renamed or moved outside OctoMX is found again by its identity (volume and file id).
    FolderNets folderNets() const override { return m_nets; }
    void setFolderNet(const QStringList &folders, Net n, bool on) override;
    bool forgetsWithFolder(const QString &folder) const override;
    quint32 netsOffAt(const QString &path) const { return m_nets.offAt(normPathOf(path)); }   // main thread
    QString netSetAt(const QString &path, Net n) const { return m_nets.setAt(normPathOf(path), n); }   // main thread
    static QString normPathOf(const QString &path);   // the library's spelling of a path
    // [net-611] what one network may see (deny: FolderNets::bit of it; 0: everything). Thread-safe like the
    // LibraryAccess calls; NetLibrary (core/net_library.h) is the view each network gets
    QList<SharedFile> sharedFilesFor(quint32 deny) const;
    bool findByHashFor(const FileHashes &h, SharedFile *out, quint32 deny) const;
    QByteArray readFor(const FileHashes &h, qint64 offset, qint64 length, quint32 deny);
    QList<QByteArray> ed2kPartHashesFor(const FileHashes &h, quint32 deny) const;
    QList<QByteArray> aichPartHashesFor(const FileHashes &h, quint32 deny) const;   // [aich-615]
    bool partialRangesFor(const FileHashes &h, QList<QPair<qint64, qint64>> *have, quint32 deny) const;
    QList<SharedFile> partialSharesFor(quint32 deny) const;
    bool offHereFor(const FileHashes &h, quint32 deny) const;
    // [net-611] the drive side of "deleted or away" (mx::fileFate), a seam for tests; default: the system's
    void setFateProbe(const mx::FateProbe &probe) { m_probe = probe; m_probeSet = true; }
    // [mine-614i] tests: called on the look's thread before it looks at a file a download let go of (it may block there)
    void setLookHookForTest(std::function<void(const QString &)> hook) { m_lookHook = std::move(hook); }
    int looksRunningForTest() const { return m_looksRunning; }
    // [i77c-618] tests: called on its thread before the look at where the folders of busy files are (it may block there)
    void setBusyLookHookForTest(std::function<void()> hook) { m_busyLookHook = std::move(hook); }
    // [rehash-617] tests: the modification time the scan's listing gives for a file (path, time from the listing), as a
    // directory entry on Windows can differ from the file's own record (called on the scan's thread)
    void setListedTimeHookForTest(std::function<qint64(const QString &, qint64)> hook) { m_listedHook = std::move(hook); }
    // [glue-3] Shared File Types filter (settings library/sharedTypes, otherExtensions,
    // shareUnlistedTypes), sub-folder exclusion, media folder suggestions
    QStringList sharedTypes() const override;
    void setSharedTypes(const QStringList &typeIds) override;
    QString otherExtensions() const override;
    void setOtherExtensions(const QString &extensions) override;
    void excludeFolder(const QString &path, bool excluded) override;
    QStringList excludedFolders() const override;
    QStringList suggestMediaFolders() const override;
    void setSuggestHomeFolders(bool on) { m_suggestHome = on; }   // [core-5] off for an isolated profile
    static QStringList standardMediaFolders();        // candidates (existing or not)
    bool typeAllowed(const QString &fileName) const;  // current Shared File Types filter

    // ---- LibraryAccess (thread-safe)
    QList<SharedFile> sharedFiles() const override;   // hashed files only
    bool findByHash(const FileHashes &h, SharedFile *out) const override;
    QByteArray read(const FileHashes &h, qint64 offset, qint64 length) override;
    QList<QByteArray> ed2kPartHashes(const FileHashes &h) const override;
    bool partialRanges(const FileHashes &h, QList<QPair<qint64, qint64>> *have) const override;   // [up-1]
    QList<SharedFile> partialShares() const override;   // [share-ed2k] round 2

    // ---- extras for the core / engine
    QList<QByteArray> aichPartHashes(const FileHashes &h) const override;   // [aich-615] now also LibraryAccess
    // [iss-9] The file files() lists under this path (the same spelling as QFileInfo::absoluteFilePath()),
    // hashed or not: one lookup instead of the whole list (the engine asks once per seeded file)
    bool sharedFileAt(const QString &path, SharedFile *out) const;
    // [libfix-618] findByHash, also before the hash cache is taken in (main thread only): from the stored hashes, a file
    // that is on the disk with the size and time they were read at, in a shared folder by the rules now, not unshared,
    // not in a folder that is away. Once the cache is taken: findByHash
    bool findByHashAtStart(const FileHashes &h, SharedFile *out) const;
    // [del-611] whether the file at `path` is in a shared folder by its rules (shared or to be shared once the scan has
    // hashed it): what the clean-up of the stream caches never deletes. Main thread
    bool inSharedFolder(const QString &path) const;
    // [del-611] the same, by a shared folder that is `dir` or lies inside it (the user shared something inside that folder
    // on purpose, not a folder around it)
    bool inSharedFolderWithin(const QString &path, const QString &dir) const;
    // [del-611] the first scan of this run has not listed the shared folders yet (scanListed() comes when it has; the
    // hashing may go on after it). false with no shared folder
    bool listingPending() const { return !m_listedOnce && !effectiveFolders().isEmpty(); }
    // [iss-9] entries that files() and sharedFiles() went through since the start (tests count them)
    qint64 entriesListed() const { return m_listed.load(); }
    QStringList excludedPaths() const;
    void reshareFile(const QString &path);            // undo unshareFile
    // [iss-12] A file, or a folder with everything below it, was renamed on the disk (Rename... of a download):
    // its entries and cached hashes follow (nothing is read again), the networks get the new names at once.
    // Returns the files that moved (from -> to).
    QList<QPair<QString, QString>> renamePaths(const QString &from, const QString &to);
    // Hash a file now (front of the queue), whether shared or not; the result is cached in the DB
    // and reported with fileHashed(). Used by the engine on download completion. If the file lies in
    // a shared folder (or the shared incoming dir) it becomes shared.
    // [hash-1] A file that is in the shares under another spelling (a link, another case on Windows) is
    // not read a second time: fileHashed() comes for both spellings.
    void requestHash(const QString &path);
    // [engine] The caller already hashed `path` (e.g. the download engine's final verification
    // pass): store the result in the hash cache (path+size+mtime) and index it like requestHash()
    // would, without reading the file again.
    void addHashed(const QString &path, const FileHashes &hashes, const QList<QByteArray> &ed2kParts,
                   const QList<QByteArray> &aichParts);
    // Number of files actually read + hashed by this Library (cache hits not counted). For tests.
    // [i77c-618] the start's entries from the hash cache are taken in (read on the scan's thread): before, files() and
    // sharedFiles() are empty and no list goes to the networks
    bool cacheLoaded() const { return m_loaded; }
    // [libfix-618] tests: the hash cache read at start() is taken in only when released (false)
    void holdCacheForTest(bool hold);
    int hashRuns() const { return m_look->hashRuns.load(); }
    // [hashkeep-618] tests: what a shared folder's volume is (file system type, identity), the UTC offset of now
    void setVolumeProbeForTest(std::function<hashkeep::Volume(const QString &folder)> probe) { m_volumeOf = std::move(probe); }
    void setUtcOffsetForTest(std::function<int()> offset) { m_utcOffsetNow = std::move(offset); }
    int peakParallelHashes() const { return m_look->hashPeak.load(); }   // [set-1] most files hashed at once (tests)
    // [libgo-618] tests: called on a hashing task's thread at its first line ("start") and after its turn in the gate
    // ("gate"), before it asks anything more (it may block there); set before the tasks start
    void setHashTaskHookForTest(std::function<void(const char *where)> hook) { m_hashTaskHook = std::move(hook); }
    // [libgo-618] tests: the hashing tasks that came back after the library ended (their result dropped), readable after
    // the library is gone
    std::shared_ptr<const std::atomic<int>> tasksBackAfterTheEndForTest() const { return {m_look, &m_look->backAfterEnd}; }
    int hashingNow() const { return m_look->hashingNow.load(); }          // [del-611] files being read now (tests)
    // [iss-11] the library's tables for the memory line: files, their block hashes, files waiting to be hashed
    QList<MemoryUse> memoryUse() const;
    void recordUpload(const FileHashes &h, qint64 bytes);   // per-file statistics
    // The engine can expose the verified part of running downloads for serving:
    using PartialFinder = std::function<bool(const FileHashes &, SharedFile *)>;
    using PartialReader = std::function<QByteArray(const FileHashes &, qint64, qint64)>;
    void setPartialProvider(PartialFinder finder, PartialReader reader);
    // [up-1] for a running download: the byte ranges verified against its trusted hashes, and the
    // trusted eD2k part hash set its own parts are checked against (empty when it has none, or only a
    // provisional one). false = not a running download.
    using PartialDetails = std::function<bool(const FileHashes &, QList<QPair<qint64, qint64>> *, QList<QByteArray> *)>;
    void setPartialDetails(PartialDetails details);
    // [share-ed2k] round 2 every download whose verified data the partial provider serves (partialShares)
    using PartialLister = std::function<QList<SharedFile>()>;
    void setPartialLister(PartialLister lister);
    // [up-1] Files a running download is still writing (a torrent's payload in the shared incoming
    // folder, a part file in a shared folder). They are never hashed by the scan and never offered as
    // complete files (hashes over a half-written file, holes included, are wrong); the engine serves
    // their verified part through the partial provider instead. A directory covers everything under
    // it (a torrent's folder). Set by the engine whenever its downloads change.
    // [del-611] deleting: those of them a delete is to take (a subset): a read of one of them stops at once
    void setBusyPaths(const QSet<QString> &paths, const QSet<QString> &deleting = {});
    // [del-611] incomplete files OctoMX withholds, by their identity: never hashed or offered under any name (a folder
    // renamed or moved on the same drive). Only a file of one of their sizes is looked at for it (one lstat)
    // [net-611] also a weak identity (no birth time where the file system has none: FileIdentity::restricts). Given before
    // start() too (DownloadEngine::holdForLibrary), so that the first scan knows them
    void setHeldFiles(const QList<FileIdentity> &files);
    // [iss-47] B6 the files kept for shared folders that are offline (not there at the last look): not offered,
    // their hashes kept; offered again, without being read, when the folder is back
    QStringList offlineFiles() const;
    // [seedkeep-617] of those, the files missing below a shared folder that is there (not of a folder offline)
    QStringList awayPaths() const;
    // [audit-611] the last scan was complete (core/profile_sweep.h): not cut short, every folder could be read, no
    // shared folder lost all of its files at once. Only then is anything forgotten that is not shared any more.
    bool lastScanComplete() const { return m_lastComplete; }
    QString lastScanGap() const { return m_lastGap; }      // why not (no names)
    // [audit-611] a scan went over every folder (not cut short) since the start; the folders whose files were not
    // known then (unreadable: what is below them is kept); and whether things
    // that cannot be told by a place (hash links, ed3k trees, totals without a path) may go: no such folder, or the
    // newest of them is so for 90 days
    bool lastScanWalked() const { return m_lastWalked; }
    QStringList unknownFolders() const;
    bool pathlessMayGo() const;
    bool isBusy(const QString &path) const;
    bool heldForDownload(const QString &path) const override;   // [mine-614b] busy (or just let go), shared by the rules, not for a delete
    // [hash-1] What the download engine is doing now: hashing the shares gives way to it
    void setEngineLoad(HashGate::Load load);
    std::shared_ptr<HashGate> hashGate() const override { return m_gate; }   // [lt-1]
    QStringList sharedFolderPaths() const override;                           // [share-gnut]
    bool scanComplete() const override { return pathlessMayGo(); }            // [audit-611] (mx/plugin.h)
    int storedSharedCount() const override { return int(m_storedListed.load()); }   // [libfix3-618] (mx/plugin.h)
    QList<SharedFile> awayFiles() const override;                             // [audit-611]
    HashGate::Load engineLoad() const { return m_load; }
    // [onepass-618] one read per shared file (mx/file_pass.h, core/one_pass.h). wants: on the main thread, what the
    // networks want of a shared file's read beyond its hashes (FilePass kinds; the folder's networks already left out)
    void setPassWants(std::function<int(const QString &path)> wants);
    bool askFilePass(const SharedFile &f, int kinds) override { return askFilePassFor(f, kinds, 0); }
    bool askFilePassFor(const SharedFile &f, int kinds, quint32 deny);   // a network's view (NetLibrary)
    OnePass *onePass() const { return m_onePass; }                       // tests
    quint64 listsMade() const { return m_listsMade; }   // [onepass-618] r3: sharedFilesUpdated() so far (the last one's number)
    // The network plugins get the list again after at least this time when the last push took costMs
    // on the main thread (at most one per cent of it), and a change on the disk starts the next scan
    // after at least this time when the last scan took costMs.
    static int pushIntervalMs(qint64 costMs) { return int(qBound(qint64(2000), costMs * 100, qint64(300 * 1000))); }
    static int rescanDelayMs(qint64 costMs) { return int(qBound(qint64(3000), costMs * 10, qint64(600 * 1000))); }

signals:
    void sharedFilesUpdated(const QList<mx::SharedFile> &files);
    // [iss-47] B6 the files of shared folders that are not there now (offlineFiles()); comes before the
    // sharedFilesUpdated() that leaves them out, so a network can keep what it has for them
    void offlineFilesChanged(const QStringList &paths);
    void fileHashed(const mx::SharedFile &file);
    // [onepass-618] what a read gave beyond the hashes, right after it (main thread): to the networks (FilePassSink)
    void filePassed(const mx::FilePass &pass);
    void scanFinished();
    void scanListed();   // [del-611] a scan listed the shared folders (every file in them has its entry, hashed or not)

private:
    struct Entry {
        SharedFile file;
        QList<QByteArray> ed2kParts;
        QList<QByteArray> aichParts;
        bool shared = true;            // false: hashed on request only (not in a shared folder)
        bool offline = false;          // [iss-47] B6 its shared folder is not there: kept, not offered, not indexed
        quint32 scanMark = 0;          // [i77c-618] the scan that listed it last (onScanDone: m_scanGen)
    };
    struct ScanItem;
    struct ScanResult;
    struct HashResult;
    // [i77c-618] the start's entries from the hash cache, read and built on the scan's thread (48,000 rows: 2 s of the
    // window's thread before), taken in with one turn of the event loop (takeCache). Until then the library is "not
    // loaded": no list goes to the networks (a network without a list reads it as not known, never as unshared) and the
    // scan waits
    struct CacheRules {
        QList<SharedFolder> folders;
        QSet<QString> excluded;
        QStringList patterns;
        bool hidden = false;
        QStringList typeIds;
        QString otherExt;
        bool unlisted = false;
        FolderNets nets;
        bool operator==(const CacheRules &o) const;
    };
    struct LoadedCache {
        QHash<QString, Entry> entries;
        QMultiHash<QByteArray, QString> index;
        qint64 readMs = 0, buildMs = 0;
        int rows = 0;
    };
    CacheRules cacheRules() const;
    static void buildFromCache(const QString &dbPath, const CacheRules &rules, const QSet<QString> &offline, LoadedCache *out,
                               const std::atomic<bool> *cancel);
    void takeCache(LoadedCache *c, const CacheRules &rules, const QStringList &offlineRoots);
    bool m_loaded = false;   // [i77c-618] takeCache ran
    // [libfix3-618] the count and size of the shared files as last listed (kv libraryFigures), given by fileCount() and
    // totalBytes() from start() until the hash cache is taken in (the status from the first paint); -1: none
    // (and storedSharedCount() the length of that list)
    std::atomic<qint64> m_storedCount{-1}, m_storedBytes{-1}, m_storedListed{-1};
    std::array<qint64, 3> m_noted{-1, -1, -1};   // what was last written: count, bytes, listed
    int m_lastListed = 0;                        // the length of the last list pushed
    void noteFigures(int listed);                // after each list: written when it changed (deferred)
    bool m_holdCache = false;               // [libfix-618] holdCacheForTest
    std::function<void()> m_heldTake;       // the take of a held cache
    quint64 m_listsMade = 0;   // [onepass-618] r3 listsMade()
    QList<QPair<SharedFile, int>> m_asksBeforeCache;   // [onepass-618] askFilePassFor before takeCache
    QList<QPair<QString, QString>> m_inLoad;   // [i77d-618] deleted (no new path) or renamed in OctoMX during the load
    quint32 m_scanGen = 0;   // [i77c-618] onScanDone: the entries this scan listed carry it (no set of 48,000 paths)

    QList<SharedFolder> effectiveFolders() const;
    // [i77c-618] hiddenDirs: folder -> hidden, kept by a caller that asks for many files (the hidden rule asks the disk
    // on Windows and macOS: once per folder then, not once per file and folder)
    bool isUnderSharedFolder(const QString &path, const QList<QRegularExpression> *patterns = nullptr,
                             QHash<QString, bool> *hiddenDirs = nullptr) const;
    void startScan();
    void onScanDone();
    void pumpHashQueue();
    // [i77c-618] review L6: stat, when given, is what a thread found of the file (exists, size, mtime): not asked here
    struct FileStat {
        bool exists = false, isFile = false;
        qint64 size = -1, mtimeMs = 0;
    };
    static FileStat statOf(const QString &path);
    bool deliverFromCache(const QString &path, bool priority, const FileStat *stat = nullptr);
    // [i77c-618] review L6: the spelling under which the scan knows a file and what the disk says of it, asked on
    // m_spellPool (a drive that spins up held the window at every completed download); then requestHashAt / the store
    struct Spelled {
        QString path;   // sharedSpelling()
        FileStat stat;
    };
    static Spelled spellOf(const QString &asked, const QList<SharedFolder> &folders);
    void requestHashAt(const QString &asked, const Spelled &s);
    std::unique_ptr<QThreadPool> m_spellPool = std::make_unique<QThreadPool>();
    int m_spellsOut = 0;   // asked on m_spellPool, not taken yet (waitIdle waits for them)
    void startHashJob(const QString &path, bool prompt);       // [hash-1]
    // [libgo-618] what a hashing task holds of the library: shared state, taken on the window's thread when the task is
    // made. A task that does not end in stop()'s time is let go of at the end (~Library) and may go on after the library
    // is gone: it touches nothing of it (hashNow is static), and its result is dropped once the state says the end
    struct LookState;
    struct HashTask {
        std::shared_ptr<HashGate> gate;
        std::shared_ptr<LookState> state;
        std::function<void(const char *)> hook;   // tests
    };
    static HashResult hashNow(const HashTask &t, const QString &path, const HashGate::Job &job, int passKinds);   // on its thread
    void store(const HashResult &r);
    void dequeue(const std::function<bool(const QString &)> &gone);
    void announce(const SharedFile &f);                         // fileHashed(), for every spelling asked for
    struct Root { QString path, real; };
    void applyHashSettings();
    void onHashed(const HashResult &r);
    void queueChangedLater(const QString &path);   // [net-612]
    void indexEntryLocked(const Entry &e);
    void unindexLocked(const Entry &e);
    void scheduleUpdate(bool soon = false);
    void pushRemovalNow();   // [net-3] a file left the shares: every network hears it at once
    void emitProgress(const QString &current);
    void entriesChanged() { ++m_entriesGen; }   // [iss-64]
    void countShown() const;                     // [iss-64]
    int countedLocked(const QString &path) const;   // [iss-64] 0 not counted, 1 shared and not hashed, 2 shared and hashed
    void shownProgress(int *done, int *total, bool keep) const;   // [iss-64] hashed (never back) and shared, while it reads
    void updateWatcher(const QStringList &dirs);
    void stopWatcher(int waitMs = 0);   // [i77-618] [i77c-618] waitMs: at the end, how long its thread may take to end
    QString findPathLocked(const FileHashes &h, quint32 deny = 0) const;
    bool partialFound(const FileHashes &h, SharedFile *out, quint32 deny) const;   // [net-611] a running download
    // [net-611]
    void loadFolderNets();
    void saveFolderNet(const QString &folder);
    void restampAll();                                // every entry again after a change of the choices
    void stampLocked(Entry &e) const { e.file.netsOff = m_nets.offAt(e.file.path); }
    bool underEffectiveFolder(const QString &path) const;
    void dropUnheldRestrictions();                    // choices and exclusions no shared folder holds any more
    void forgetNetsAt(const QString &folder, bool notify);
    void forgetExcluded(const QStringList &paths, const char *why);   // D5: unshared entries that no longer restrict
    void keepExcluded(const QString &path);
    struct ForgetJob {
        QMutex m;
        QSet<QString> keep;   // unshared again while its entry was being forgotten
    };
    std::shared_ptr<ForgetJob> m_forget = std::make_shared<ForgetJob>();   // [net-611] shared with the scan's thread
    // [net-611] the drive of each shared folder (mx::storageRootOf: its place and what it is), noted at the first
    // complete scan that finds the folder there, in the session of that scan. Nothing below a shared folder is
    // removed while another drive is at its place, nor before its note is of an earlier session (unless the folder
    // is on the profile's drive)
    struct DriveNote {
        QString drive;
        int session = 0;
    };
    QHash<QString, DriveNote> m_drives;
    int m_session = 0;                 // counted up at each start
    QSet<QString> m_otherDriveSaid;    // logged once a session
    mx::FateProbe m_probe;
    bool m_probeSet = false;
    void loadDriveNotes();
    void dropUnheldDriveNotes();
    bool busyLocked(const QString &path) const;
    bool heldByDownload(const QString &normPath) const;   // [i77-618] heldForDownload without the rules of the shares (takes m_lock)
    // [iss-47] offline; busy; [mine-614h] let go of by a download and not compared with the disk yet
    bool hiddenLocked(const Entry &e) const { return e.offline || busyLocked(e.file.path) || m_afterBusy.contains(e.file.path); }
    bool offeredLocked(const Entry &e) const { return e.shared && !hiddenLocked(e); }   // [onepass-618] r3: what the lists show
    bool offeredNow(const QString &path) const;   // [onepass-618] r3: listed, and under a shared folder by the rules now
    void setOfflineRoots(const QStringList &roots);   // [iss-47] B6
    void emitOfflineFiles();                          // [iss-47] B6 when they changed
    void lookForOfflineRoots();                       // [iss-47] B6

    Settings *m_settings;
    Database *m_db;
    LibraryDao *m_dao;

    QPointer<PublishView> m_publishView;   // [pubview]
    mutable QReadWriteLock m_lock;     // guards m_entries + m_index + partial provider
    QHash<QString, Entry> m_entries;   // path -> entry (shared or hashed-on-request)
    QMultiHash<QByteArray, QString> m_index;   // kind byte + hash -> every path with it ([net-611] two copies: both)
    PartialFinder m_partialFinder;
    PartialReader m_partialReader;
    PartialDetails m_partialDetails;   // [up-1]
    PartialLister m_partialLister;     // [share-ed2k] round 2
    QSet<QString> m_busy;              // [up-1] normalised paths written by running downloads
    QSet<QString> m_deleting;          // [del-611] those a delete is to take (setBusyPaths)
    // [mine-614b] busy paths a download let go of (not for a delete), until a scan that started after that lists what is
    // there again: a scan skipped them while they were busy, so they are in no list for a moment. Path -> when ([mine-614j]
    // monoMs(), a clock that never steps back); m_scanStartMs: when the scan that runs now started
    QHash<QString, qint64> m_released;
    // [mine-614h] entries under paths a download let go of (or a delete that did not happen): hidden (no list, no lookup
    // by hash, on any network) until their size and time are compared with the disk. The same: shown again as soon as
    // the look has answered (lookAfterBusy, off the main thread). Not the same (written, cut, grown): hidden until read
    // again (onHashed, with what is on the disk then, or a scan that finds them in the cache). Not there: hidden until
    // the scan drops them. [mine-614i] held: a download let go of it (not a delete): heldForDownload says so for as long
    // as the mark hides it, a torrent that shares it is not stopped for it
    struct AfterBusy {
        qint64 sinceMs = 0;
        bool held = false;
        // [mine-614k] readings refused since the release (a virus scanner, a backup, no read right for a moment): when
        // the first was (monoMs) and how many; read again with growing pauses, held until refusedHoldMs()
        qint64 refusedSinceMs = 0;
        int refused = 0;
    };
    void refusedLater(const QString &path, const AfterBusy &mark);   // [mine-614k]
    QHash<QString, AfterBusy> m_afterBusy;
    // [mine-614i] the looks: marked entries not asked for yet (main thread); one look per entry and release, on a
    // thread of its own (a drive that does not answer holds neither the window nor the quit: it is not waited for)
    QSet<QString> m_toLook;
    int m_looksRunning = 0;
    qint64 m_lookStartedMs = 0;
    bool m_lookRetry = false;
    struct LookState {   // [mine-614j] shared with the looks' threads: stop() and a look's post under one lock
        std::mutex mutex;
        std::atomic<bool> stop{false};
        // [i77c-618] review L7: what the threads of the scan and of the hashing touch of the library, here: a thread left
        // running at the end (a read that does not come back) touches nothing that was freed
        std::atomic<bool> cancel{false};
        std::atomic<int> hashRuns{0};
        std::atomic<int> hashingNow{0}, hashPeak{0};   // [set-1]
        std::atomic<qint64> unsharedLooked{0};
        std::atomic<int> backAfterEnd{0};   // [libgo-618] tests: hashing tasks that came back after the end
        // [libgo-618] what a hashing task asks of the busy paths: m_busy and m_busyUnsureNames, copied here with them on
        // the window's thread (busyForTask)
        std::mutex busyMutex;
        QSet<QString> busy, unsureNames;
        std::atomic<bool> unsureRefused{false};   // a file was not hashed for an unsure name: looked at again when known
    };
    static bool busyForTask(LookState &s, const QString &path);   // [libgo-618] isBusy() || busyUnsureFor(), on its thread
    std::shared_ptr<LookState> m_look = std::make_shared<LookState>();
    std::function<void(const QString &)> m_lookHook;   // tests: called on the look's thread before a file is looked at
    std::function<void()> m_busyLookHook;               // [i77c-618] tests
    std::function<void(const char *)> m_hashTaskHook;   // [libgo-618] tests
    std::function<qint64(const QString &, qint64)> m_listedHook;   // [rehash-617] tests: the listing's time of a file
    struct LookResult {
        QString path;
        qint64 sinceMs = 0, size = 0, mtimeMs = 0;   // the mark and the entry it looked for
        int state = 0;                               // 0 the same, 1 changed, 2 not there
    };
    void lookAfterBusy();
    void tookLooks(const QList<LookResult> &results);
    QHash<QString, Entry>::iterator eraseEntryLocked(QHash<QString, Entry>::iterator it);   // [mine-614j] with its mark
    qint64 m_scanStartMs = 0;
    QHash<qint64, QList<FileIdentity>> m_held;   // [del-611] withheld files by their size (setHeldFiles)

    QList<SharedFolder> m_folders;     // user folders (main thread)
    QSet<QString> m_excluded;
    QSet<QString> m_scanExcluded;   // [netcol-604] m_excluded when the running scan began
    // [unshared-617] what is known of the unshared paths (main thread): from the entry the unsharing erased, or from a look
    // on the scan's thread (lookUnshared). listable: there, below a shared folder by its rules, and shared again by
    // Share Again (the Shared File Types, the patterns, hidden files and empty files would not leave it out anyway).
    // A path without an entry here is not listed (not looked at yet, or gone)
    struct UnsharedInfo {
        bool folder = false;
        qint64 size = -1;
        qint64 mtimeMs = -1;
        bool listable = false;
        bool operator==(const UnsharedInfo &o) const
        {
            return folder == o.folder && size == o.size && mtimeMs == o.mtimeMs && listable == o.listable;
        }
    };
    struct UnsharedRules {   // what a look needs to tell listable (a copy for the scan's thread)
        QList<SharedFolder> folders;
        QList<QRegularExpression> patterns;
        bool hidden = false;
        QStringList typeIds;
        QString otherExt;
        bool unlisted = false;
    };
    QHash<QString, UnsharedInfo> m_unsharedInfo;
    QHash<QString, UnsharedInfo> m_againInfo;   // shared again, until a scan that started after it has listed the shares
    QSet<QString> m_keptOut;                     // [unshared-617] keepOut(): kept out by OctoMX, never listed
    bool m_keptOutWait = false;                  // [unshared-617] round 2: waitForKeptOut()
    bool m_keptOutKnown = false;
    bool unshareNow(const QStringList &paths, bool evenIfUnwritten);   // unshareFiles(); keepOut() unshares even then
    UnsharedRules unsharedRules() const;
    static QHash<QString, UnsharedInfo> lookUnshared(const QStringList &paths, const UnsharedRules &rules,
                                                     const std::atomic<bool> *cancel, std::atomic<qint64> *counter);
    void tookUnsharedLook(const QStringList &asked, const QHash<QString, UnsharedInfo> &looked);
    void lookUnsharedSoon(const QStringList &paths);   // on the scan's thread, the answer through tookUnsharedLook
    QStringList unsharedToLook() const;                 // m_excluded without the kept-out paths
    void forgetKeptOut(const QStringList &paths);

    std::shared_ptr<HashGate> m_gate = std::make_shared<HashGate>();   // [hash-1] before the pools: their threads use it until they end
    // [i77c-618] review L7: let go of at the end when a task does not end in time (~Library)
    std::unique_ptr<QThreadPool> m_scanPool = std::make_unique<QThreadPool>();
    std::unique_ptr<QThreadPool> m_hashPool = std::make_unique<QThreadPool>();     // the shares: background priority
    std::unique_ptr<QThreadPool> m_promptPool = std::make_unique<QThreadPool>();   // [hash-1] requestHash(): somebody waits for these
    // [i77-618] setBusyPaths() asks the disk nothing on the window's thread: where each folder of a busy file really is (and
    // where the shared folders really are) is asked on m_busyLookPool once and kept; until it is known only the path as
    // given is busy (the other spellings follow when the answer is there)
    std::unique_ptr<QThreadPool> m_busyLookPool = std::make_unique<QThreadPool>();
    QHash<QString, QString> m_busyDirs;                 // folder -> where it really is ("" : nowhere)
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    QHash<QString, QHash<QString, QString>> m_busyNames;   // real folder -> its entries, by name in lower case
#endif
    QList<Root> m_busyRoots;
    QStringList m_busyRootsKey;
    bool m_busyLooking = false;
    // [i77c-618] while the folder of a busy path (or the real place of a share) is not known yet, a shared file of the
    // same name may be that file under another spelling: held as busy until it is known (a listed one is in m_busy
    // meanwhile; one not listed yet is not hashed). The names (m_lock; folded as the system compares them)
    QSet<QString> m_busyUnsureNames;   // ([libgo-618] a file not hashed for it: LookState::unsureRefused)
    bool busyUnsureFor(const QString &path) const;
    QSet<QString> m_busyIn, m_busyInDeleting;           // the last paths given
    HashGate::Load m_load = HashGate::Load::None;
    QHash<QString, std::shared_ptr<HashGate::Job>> m_running;   // read right now
    QMultiHash<QString, QString> m_spellings;   // shared path -> other spellings whose hashes were asked for
    QSet<QString> m_again;             // changed on the disk while being read
    QHash<QString, int> m_changedTries;   // [net-612] read again later (queueChangedLater): the times it changed
    QSet<QString> m_busyStopped;       // [del-611] its read was stopped because it became busy (closed at once)
    QSet<QString> m_storedAside;       // in the hash cache, maybe not yet when the running scan read it
    // [hashkeep-618] core/hash_keep.h: the recorded files whose time changed (not their folder's system's), not offered
    // until their reading ends (offline for the networks meanwhile; under m_lock); new files that wait until they have
    // been still for a moment; what this round decided (one line in the log when it ends)
    QSet<QString> m_rereads;
    QSet<QString> m_settling;
    std::function<hashkeep::Volume(const QString &)> m_volumeOf;   // empty: QStorageInfo and storageRootOf
    std::function<int()> m_utcOffsetNow;                          // empty: the computer's
    int utcOffsetNow() const { return m_utcOffsetNow ? m_utcOffsetNow() : QDateTime::currentDateTime().offsetFromUtc(); }
    QHash<QString, hashkeep::Volume> m_volumeNotes;   // shared folder -> its volume at the last complete scan (kv)
    hashkeep::Counts m_keepRound;
    void waitStill(const QString &path, qint64 mtimeMs);
    void logKeepRound();
    int m_bulkRunning = 0, m_promptRunning = 0;
    QFutureWatcher<ScanResult *> m_scanWatcher;
    bool m_scanning = false;
    bool m_listedOnce = false;   // [del-611] scanListed() came in this run
    bool m_rescanPending = false;
    QStringList m_hashQueue;
    QStringList m_promptQueue;         // [hash-1] served first, by m_promptPool
    QSet<QString> m_queued;
    QSet<QString> m_priority;          // requested via requestHash (always hashed)
    int m_inFlight = 0;
    int m_hashTotal = 0;               // this round of reading (logs); [iss-64] the status counts the whole library:
    int m_hashDone = 0;
    // [iss-64] the shared files the first field counts ("N files shared", fileCount()) and how many of them are hashed,
    // kept without a pass over the list at each update of the status: counted again after a change of the entries
    // (entriesChanged()), and a finished reading (onHashed) counts its own file
    std::atomic<quint64> m_entriesGen{1};
    mutable quint64 m_countedGen = 0;
    mutable int m_countShared = 0, m_countHashed = 0;
    mutable int m_shownDone = 0, m_shownTotal = 0;   // what the status said last in this round of reading: never back
    QString m_current;
    mutable std::atomic<qint64> m_listed{0};   // [iss-9] entriesListed()
    bool m_started = false;
    bool m_stopped = false;
    std::atomic<bool> m_lastComplete{false};
    std::atomic<bool> m_lastWalked{false};   // [audit-611]
    std::atomic<qint64> m_holdUntil{0};
    QStringList m_unknown;                    // (m_lock)
    QList<SharedFile> m_missing;              // (m_lock) missing below a shared folder, noted for 90 days
    void noteUnknown(const QStringList &unknown);
    QString m_lastGap;

    QTimer m_updateTimer;              // debounced filesChanged (500 ms)
    QTimer m_pushTimer;                // debounced sharedFilesUpdated (2 s)
    QTimer m_rescanTimer;              // periodic
    QTimer m_watchDebounce;
    QElapsedTimer m_scanClock;         // [hash-1] how long a scan takes
    QObject *m_watchHome = nullptr;    // [i77-618] [winquit-618] on m_watchThread: the QFileSystemWatcher's parent, the
                                       // watcher built, used and deleted there (never across threads)
    std::shared_ptr<std::atomic<bool>> m_watchLive = std::make_shared<std::atomic<bool>>(false);   // its reports are taken
    QThread *m_watchThread = nullptr;
    QSet<QString> m_watched;           // [i77-618] what the watcher watches (or is asked to)
    std::shared_ptr<std::atomic<int>> m_watchAsks = std::make_shared<std::atomic<int>>(0);   // [i77-618] changes the watcher's thread has not made yet (waitIdle)
    QStringList m_offlineRoots;        // [iss-47] B6 shared folders that were not there at the last look
    FolderNets m_nets;                 // [net-611] main thread; entries carry what it says for them
    QHash<QString, QString> m_netIds;  // [net-611] folder with choices -> its identity (to find it after a move outside)
    QHash<QString, QJsonObject> m_netUnknown;   // [net-611] names of networks of a newer version, kept as they were
    QStringList m_offlineSent;         // what offlineFilesChanged() said last
    QStringList m_awaySent;            // [seedkeep-617] and awayPaths() then
    QTimer m_offlineTimer;             // looks for them now and then (on the scan's thread: a dead network drive can hang)
    bool m_offlineLooking = false;
    qint64 m_lastProgressMs = 0;
    bool m_suggestHome = true;
    OnePass *m_onePass = nullptr;      // [onepass-618] the catch-up reads and the hand-over (a child of this object)
};

} // namespace mx
