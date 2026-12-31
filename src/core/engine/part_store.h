// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine: PartFileStore: a sparse <incomplete>/<id>.part file with a range map.
//
// Range states: missing → (requested: tracked by the Download) → held (received; written or queued
// for writing) → verified. "durable" = held bytes whose write has completed; [safe-1] "synced" =
// durable bytes the disk confirmed (fsync), the only ones the stored record may claim
// (persistable()). The part file is synced every kSyncBytes / kSyncMs of new data, before the final
// check and before the move to the target folder.
// Verification units, by preference: eD2k part hashes (9 728 000 bytes), TTH leaves, else the
// whole file at completion (finalCheck). All file I/O and hashing run on the store's serial
// IoQueue; results are posted back to the main thread.
// [i77b-618] Nothing here waits on the main thread for the queue while the program runs (only the quit's syncNow): close()
// and removeFile() close the store for new work at once and queue the closing behind the task that runs; a store that is
// let go of (PartStore::Ptr's deleter, retire()) finishes its queue on the I/O side and is freed after. One file has one
// store at a time: a new store of the same path runs nothing (not its open) before the earlier store's last task ended
// (the path gate); afterPathFree() tells a caller when every store of a path is done (a delete, a restart).
// [i77b-618] review r3/r4: the gate's key of the canonical path is found on a pool thread, one look per folder (a store does
// not run before it has it). A newer store of the same file name waits while an older one's key is not sure: not known yet,
// or made from the nearest folder there while its folder was away (it learns its real key at its open, or never: then the
// newer one waits for its end). Part files are named by their download, so one name is one download. What is verified is
// held, at every change (heldCheck: aborts in the engine's tests, MX_TEST_HOLDS_ABORT=1; elsewhere one warning).
#pragma once

#include <QtCore/QMutex>
#include <QtCore/QSet>
#include <QtCore/QTimer>

#include <functional>
#include <memory>

#include "core/engine/io_queue.h"
#include "core/engine/store.h"
#include "mx/types.h"

class QFile;

namespace mx::engine {

class PartStore : public Store {
    Q_OBJECT
public:
    enum Scheme { NoUnits = 0, Ed2kParts = 1, TthLeaves = 2 };
    static constexpr qint64 Ed2kPart = 9728000;

    // [i77b-618] the owner's handle: letting go of it (reset, a new store, the owner's end) hands the store to retire()
    struct Retire {
        void operator()(PartStore *s) const { PartStore::retire(s); }
    };
    using Ptr = std::unique_ptr<PartStore, Retire>;

    PartStore(QThreadPool *pool, const QString &path, qint64 size, bool preallocate, QObject *parent = nullptr);
    // a store let go of by retire() is idle here; deleted directly (tests), the task that runs is waited for (≤ 2 min)
    ~PartStore() override;
    // [i77b-618] no signal or result reaches the owner any more; what is queued ends on the I/O side (writes not started are
    // dropped unless close(Pending::Write) came first), the file is closed, then the store is freed on the main thread
    // [sls-618] the owner's pool goes (the engine's end, after its downloads): the stores of the path gate made with it
    // that have not ended (let go of while held behind an older store: an end without shutdown(), or after Close now) run
    // what they still have on the application's shared pool when they are let run. Main thread
    static void poolGone(QThreadPool *pool);
    static void retire(PartStore *s);
    // [i77b-618] fn on the main thread once every store of `path` that exists now has finished its last task after it was
    // let go of (at once, before returning, when there is none). ctx: fn is dropped when it is gone (nullptr: never)
    static void afterPathFree(const QString &path, QObject *ctx, std::function<void()> fn);
    static bool pathBusy(const QString &path);
    // [i77b-618] the quit: wait (≤ timeoutMs, the main thread) until the stores let go of have finished, and run what
    // waited for them (afterPathFree, the close results). True when none is left
    static bool waitClosing(int timeoutMs);

    void open();                                  // async; storeError on failure
    // [btaway-618] open() found the folder of a part file that holds data on record not there (a drive not mounted): it
    // made nothing and dropped none of the claims; folderAway() said so. A later open() that finds it: folderBack()
    // [i77b-618] r5: also a folder that is there without the file when no other part file of this session that claims
    // bytes is there in it (noteClaims): an empty folder at the place of a drive not mounted (made again by a program, or
    // the mount point itself) is no proof that the file was deleted. With such a file there it is: the claims go
    bool folderAway() const { return m_folderAway; }
    // [i77b-618] r5: the part file of a download whose record claims bytes (claims) or no longer (main thread)
    static void noteClaims(const QString &path, bool claims);
    // [i77b-618] r5: a part file noted so is in this folder (no look at the disk)
    static bool folderClaimed(const QString &dir);
    // [i77b-618] r5: the folder the finished file goes to and the drive an open saw it on (empty: none noted yet; an open
    // that finds the folder there notes it: targetDriveNoted). moveTo() into that folder makes it again only on that
    // drive; not there and not on it (a drive not mounted, its mount point): nothing is moved, targetAway() says so
    void setTargetFolder(const QString &dir, const QString &drive);
    // [btaway-618] the drive its data was written on (mx::storageRootOf of its folder), as the record noted it: open()
    // waits as for a folder not there when the folder is on another drive (mx::notedDriveGone) without the file. Set
    // before open(); driveNoted() gives the drive when it holds its data there (or a new one begins), to be noted
    void setNotedDrive(const QString &drive) { m_notedDrive = drive; }
    // [btaway-618] round 6: its file is taken where the user says it is now (Download::takeHeldAt): the units it had
    // verified are checked again once it is open there, nothing is taken on trust. [i77b-618] r5: set before open(): no
    // reader is given what it had verified until then, and that open() does not wait for a part file that is not there
    // (the user's say: it starts there from nothing)
    void setRecheckOnOpen(bool on);
    QString path() const { return m_path; }
    qint64 size() const { return m_size; }
    void setSize(qint64 size);                    // unknown size became known
    void restore(const RangeSet &held, const RangeSet &verified);
    // [i77b-618] bytes the store before it wrote to this file (its closing syncs them): held (and verified) at once, not
    // synced: the record claims them after this store's first sync, which runs after that store's last task
    void restoreWritten(const RangeSet &held, const RangeSet &verified);
    // [i77b-618] the closing of that store failed its sync: what it gave and had not synced before is not trusted (on Linux
    // a failed fsync may drop the pages, and a later fsync through another handle succeeds): no longer held, fetched again
    void dropWritten(const RangeSet &r);
    // [i77b-618] ... the closing synced: what it says is on the disk (Closed::held) is synced for this store as well
    void confirmWritten(const RangeSet &r);
    RangeSet held() const { return m_have; }
    RangeSet verified() const { return m_verified; }
    RangeSet durable() const { return m_durable; }
    RangeSet persistable() const;                 // [safe-1] held bytes that are synced to the disk
    RangeSet persistableVerified() const;         // [safe-1] verified bytes that are synced to the disk
    RangeSet synced() const { return m_synced; }
    RangeSet written() const;                     // [safe-1] held bytes in the file now (synced or not)
    // [safe-1] the sync schedule: after this much new data or this long after the first unsynced byte
    static constexpr qint64 kSyncBytes = qint64(16) << 20;
    static constexpr int kSyncMs = 1000;
    void flushToDisk();                           // queue a sync of everything written so far (no wait)
    // Wait (≤ timeoutMs) until every queued write is on the disk and synced and the results are in;
    // true when nothing is left. What is not synced then stays unclaimed (downloaded again).
    bool syncNow(int timeoutMs);
    qint64 unsyncedBytes() const;                 // held bytes not yet synced (queued + written)
    int syncCount() const { return m_syncs; }
    // [safe-1] the move to the target folder is announced in "<part>.moving" until the record knows
    // where the file went (Download::resolveInterruptedMove)
    static QString moveMarkerPath(const QString &partPath) { return partPath + QStringLiteral(".moving"); }
    static bool readMoveMarker(const QString &partPath, QString *target, QString *tempCopy);

    // Fine verification (the caller validated the set against the trusted root first).
    void setEd2kParts(const QList<QByteArray> &parts);
    void setTthLeaves(qint64 unit, const QList<QByteArray> &leaves);
    // [engine-3] drop the fine units (a provisional hash set proved wrong): verified bytes become
    // held-but-unverified again; the caller may install another set afterwards.
    void clearUnits();
    Scheme scheme() const { return m_scheme; }
    qint64 unitSize() const { return m_unit; }
    QList<QByteArray> unitHashes() const { return m_hashes; }

    bool fullyHeld() const;
    bool fullyVerified() const;
    void verifyHeldUnits();                       // queue a check for every complete, unverified unit
    void discardUnverified();                     // whole-file failure: drop everything not verified
    void markAllVerified();                       // whole-file check passed
    void clearError() { m_error = false; }
    bool hasError() const { return m_error; }
    bool openChecked() const { return m_openChecked; }   // [slsk-1] open() compared the claims with the file
    int verifyingCount() const { return m_verifying.size(); }

    struct FinalResult {
        bool ok = false;
        QString error;
        FileHashes hashes;
        QList<QByteArray> ed2kParts, aichParts;
        // [ver-1] the file's tiger tree level of tthUnit bytes (kept as its block hashes: Verify File)
        qint64 tthUnit = 0;
        QList<QByteArray> tthLevel;
    };
    // [ver-1] the unit of the block hashes a finished file keeps: 256 KiB or more, at most 4096 blocks
    static qint64 keptBlockUnit(qint64 size);
    void finalCheck(std::function<void(const FinalResult &)> done, bool blake3 = false);   // [ed3k-1] BLAKE3 too
    // Close the file and move it to dir/name (collision-safe "name (1).ext"). done(ok, path, error).
    // [dl-1] allowCopy = false: only a rename (same volume); fails while another program keeps the file
    // open without delete sharing (a preview player on Windows) instead of copying it
    // [iss-12] avoid: names in dir that are not on the disk but taken (files torrents will write): skipped as well
    // [i77b-618] r5: dir is the target folder (setTargetFolder) with its drive away: nothing is moved or made, done is not
    // called, targetAway(dir) is; the store stays closed for new work and moveTo() may be asked again
    void moveTo(const QString &dir, const QString &name, std::function<void(bool, const QString &, const QString &)> done,
                bool allowCopy = true, const QStringList &avoid = {});
    // Close the file and hand it over at exactly `target` (promotion to a torrent). Overwrites
    // nothing: fails if target exists.
    void moveExact(const QString &target, std::function<void(bool, const QString &)> done);
    // [i77b-618] closed for new work at once (nothing is accepted, verified, published, synced or moved any more; readers
    // get nothing); the file is closed (removed) by a task behind the one that runs: nothing waits for the disk here.
    // done(result) on the main thread when the file is closed, unless ctx is gone by then. Pending::Drop: writes not
    // started are dropped (unclaimed); Pending::Write: they are written and the file synced first, and the result says
    // what is on the disk then (what the record may claim). A second close only waits for the first
    enum class Pending { Drop, Write };
    struct Closed {
        RangeSet held, verified;   // what the record may claim then: synced (Write: every write that ran before it)
        bool failed = false;       // Write: the closing sync failed (held: only what earlier syncs covered). Logged as well
    };
    void close(Pending pending = Pending::Drop, QObject *ctx = nullptr, std::function<void(const Closed &)> done = {});
    void removeFile(QObject *ctx = nullptr, std::function<void()> done = {});   // delete (cancel): writes not started dropped
    bool isShut() const { return m_shut; }
    // [i77b-618] review r3: `to` was given `given` (restoreWritten) from the closing `closeOf` (0: none). When that closing
    // ends (earlierCloseDone, the main thread), every store given its bytes drops what it does not say is on the disk, and
    // confirms the rest: also a store let go of meanwhile (a second kept removal), before its own closing result
    static void noteGiven(quint64 closeOf, PartStore *to, const RangeSet &given);
    static void earlierCloseDone(quint64 closeOf, const Closed &closed);
    // SHA-1 of [s, e) as written so far (promotion check against a torrent piece hash).
    void sha1Range(qint64 s, qint64 e, std::function<void(const QByteArray &)> done);
    // [engine-3] SHA-1 of each range as it is on disk right now (queued behind earlier writes,
    // ahead of later ones). An unreadable range yields an empty hash.
    void sha1Ranges(const QList<Range> &ranges, std::function<void(const QList<QByteArray> &)> done);
    // [i77b-618] tests only: nothing in the program waits for the queue on the main thread any more (the quit: syncNow)
    bool drain(int timeoutMs);   // [i77b-618] review r3: and the look at its folder for the gate's key, first
    void abandon() { m_io.discardPending(); }
    // [api-2] test seam: called on the store's I/O thread when a final check ("final check", with its
    // cancel flag) or a move to the target folder ("move", no flag) starts; a test holds the step there.
    // [i77b-618] also when a sync of the part file starts ("sync"), when a closing task starts ("close") and when a
    // store opens its file ("open"). Empty (the default): nothing happens.
    using TestHold = std::function<void(const QString &step, const std::atomic<bool> *cancel)>;
    static void setTestHold(TestHold hold);
#ifdef MX_PART_STORE_TEST_HOOKS
    // [i77b-618] test seam (builds with MX_TEST_HOOKS): a sync of a part file fails when fails(closing) says so (closing: the
    // closing's sync, else a periodic one); called on the I/O thread. Empty (the default): none fails
    static void setTestSyncFails(std::function<bool(bool closing)> fails);
    // [i77b-618] review r3: the look at a store's folder for the gate's key (realpath) takes ms first (a share that is slow)
    static void setTestPathLookMs(int ms);
    // [sls-618] the pools the stores of the path gate run on (poolGone)
    static QList<QThreadPool *> testGatePools();
#endif
    // [ver-1] Verify File. done() runs on the main thread once every write queued so far is on disk.
    void afterWrites(std::function<void()> done);
    // the units that are held completely (verified or not) and are not being checked right now
    QList<Range> completeUnits() const;
    QByteArray unitHash(qint64 unitStart) const { return m_hashes.value(int(unitStart / qMax<qint64>(1, m_unit))); }
    // the outcome of reading a unit again: ok = verified; else its bytes are no longer held (they are
    // fetched again) and it is not verified; nobody is blamed (no unitFailed)
    void recheckResult(qint64 s, qint64 e, bool ok);
    // [aich-616] a unit that failed its check while its blocks are looked at (AICH recovery): frozen bytes are neither
    // fetched (fetchTarget) nor written (deliver drops what comes for them), so what is on the disk stays as the check
    // read it. thaw: the range is plain missing bytes again. reclaim: blocks of a frozen unit the trusted AICH root
    // proved are held again as they are on the disk (written; synced at the next sync, then the record claims them);
    // the unit is checked by its part hash once the rest comes, as any unit
    void freeze(qint64 s, qint64 e);
    void thaw(qint64 s, qint64 e);
    void reclaim(const RangeSet &proven);
    RangeSet frozen() const { return m_frozen; }
    // completion of a file repaired in place: close it where it is (pending writes first)
    void finishInPlace(std::function<void(bool, const QString &, const QString &)> done);

    // Thread-safe read of verified bytes (partial sharing). Empty unless fully verified.
    QByteArray readVerified(qint64 off, qint64 len) const;
    // The same as a free-standing, thread-safe function that stays valid after the store is gone.
    std::function<QByteArray(qint64, qint64)> verifiedReader() const;

    // Store
    Kind kind() const override { return Part; }
    qint64 extent() const override { return m_size; }
    RangeSet fetchTarget() const override;
    Range unitAt(qint64 pos) const override;
    bool canVerifyUnit(qint64 pos) const override;
    RangeSet deliver(qint64 off, const QByteArray &bytes) override;
    qint64 bufferedBytes() const override { return m_pendingWrite; }
    bool acceptingData() const override { return !m_error && !m_closed && !m_folderAway; }
    qint64 verifiedBytes() const override { return m_verified.total(); }
    qint64 heldBytes() const override { return m_have.total(); }
    void pieceMap(int cells, const RangeSet &inFlight, QByteArray *state, QByteArray *fill) const override;
    // [ui-i] the same map from stored ranges, for a download whose store does not exist yet
    // (restored after a restart, not resumed): complete = verified (with fine units) or held
    static void mapOf(int cells, qint64 size, const RangeSet &complete, QByteArray *state, QByteArray *fill);

private:
    // [i77] two locks: `mutex` guards the file and is held by an IoQueue task for the whole of its disk work (a write, a
    // unit read for its hash, a sync: seconds to minutes while another program or a check fills the disk); `state`
    // guards the copies the main thread and the readers of uploads take and give, and is held for the copy only. The
    // main thread never takes `mutex` on a path that runs while the download runs (publishVerified() waited for a
    // sync of the part file there, every verified unit). A task that changes `verified` or `path` takes both, `mutex`
    // first
    struct Shared {
        mutable QMutex mutex;
        std::unique_ptr<QFile> file;          // used only by IoQueue tasks
        bool shut = false;                    // [i77b-618] under mutex: closed for good (no open, check or move after it)
        mutable QMutex state;                 // [i77] verified, and path for the readers (path changes under both)
        RangeSet verified;                    // copy for readVerified()
        QString path;
    };
    static void clearVerified(Shared &sh);                      // [i77] under sh.mutex: takes sh.state too
    static void setPath(Shared &sh, const QString &path);       // [i77] under sh.mutex: takes sh.state too
    void checkUnitsIn(qint64 start, qint64 end);
    void queueVerify(qint64 s, qint64 e);
    void onWritten(qint64 off, qint64 n, bool ok, const QString &err, bool diskFull);
    void onVerified(qint64 s, qint64 e, bool ok, quint64 gen);
    void publishVerified();
    void heldCheck(const char *where) const;   // [i77b-618] review r3: verified within held
    void onSynced(const RangeSet &covered, bool ok);   // [safe-1]
    void onShortFile(const RangeSet &lost, bool gone = false);   // [safe-1] claims beyond the end of the file on disk ([partfix-618] gone: not there)

    void shutDown(Pending pending, bool remove, QObject *ctx, std::function<void(const Closed &)> done);   // [i77b-618]
    template <typename F> void toOwner(F &&fn);   // [i77b-618] a result for the owner (dropped once the store is let go of)
    void leaveGate();                          // [i77b-618] the path gate: the next store of the path may run (any thread)
    void rekeyIfAway();                        // [i77b-618] review r3: its I/O thread (open)

    QString m_path;
    quint64 m_gateTicket = 0;
    bool m_gateLeft = false;                  // under the gate's lock
    bool m_shut = false, m_retired = false;   // [i77b-618]
    qint64 m_size;
    bool m_prealloc;
    IoQueue m_io;
    std::shared_ptr<Shared> m_sh;
    RangeSet m_have, m_durable, m_verified;
    RangeSet m_synced, m_unsynced;            // [safe-1] synced; accepted since the last queued sync
    RangeSet m_syncFailed;                    // [i77b-618] covered by a sync that failed after the store was closed
    qint64 m_unsyncedBytes = 0;
    int m_syncsInFlight = 0, m_syncs = 0;
    QTimer m_syncTimer;
    QSet<qint64> m_verifying;                 // unit starts being checked
    RangeSet m_frozen;                        // [aich-616] failed units whose blocks are being looked at
    Scheme m_scheme = NoUnits;
    qint64 m_unit = Ed2kPart;
    QList<QByteArray> m_hashes;
    quint64 m_unitsGen = 0;                   // [engine-3] bumped by clearUnits(): stale checks are ignored
    qint64 m_pendingWrite = 0;
    bool m_error = false;
    bool m_openChecked = false;
    bool m_closed = false;
    bool m_folderAway = false;                // [btaway-618]
    bool m_recheckOnOpen = false;             // [btaway-618] round 6
    QString m_notedDrive;                     // [btaway-618]
    QSet<qint64> m_recheck;                   // [btaway-618] units checked again by recheckAllUnits()
    QString m_targetDir, m_targetDrive;       // [i77b-618] r5: setTargetFolder()
    void recheckAllUnits();
signals:
    void folderAwayNow(const QString &folder);   // [btaway-618]
    void folderBack();
    void driveNoted(const QString &drive);       // [btaway-618]
    void targetDriveNoted(const QString &dir, const QString &drive);   // [i77b-618] r5
    void targetAway(const QString &dir);                               // [i77b-618] r5: moveTo() moved nothing
};

} // namespace mx::engine
