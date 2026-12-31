// SPDX-License-Identifier: GPL-3.0-or-later
// [i77b-618] issue 77, the rest of PartStore's waits on the engine's thread: close(), removeFile(), the store's end
// (drain(120000)), the kept removal's syncNow(60000) and the final check's drain each waited there for the one task the
// part file's queue was doing: a write, a unit's read for its hash, a sync (seconds to minutes on a busy disk). Every sync
// takes kSlowSyncMs here (MX_TEST_SLOW_SYNC_MS, the hard disk's test seam); each row acts while one runs and measures
// the longest stretch the event loop did not turn (the action's own call included). Then the order the closing keeps:
// a new store of the same file runs after the old one's last task, a delete after the last write, nothing made again.
#include <QtCore/QElapsedTimer>
#include <QtCore/QRegularExpression>
#include <QtCore/QScopeGuard>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>

#include <atomic>
#include <cstring>
#include <chrono>
#include <memory>
#include <new>
#include <QtTest/QTest>

#include "core/engine/part_store.h"
#include "mx/durable_file.h"
#include "mxhash/tiger_tree.h"
#include "engine_env.h"

using namespace mx;
using namespace mx::etest;

namespace {

constexpr int kSlowSyncMs = 2500;
constexpr int kBoundMs = 300;
// Remove (keep) and Remove (delete): the engine writes the kept list (saveKept) and the delete list (saveDeletes) with a
// synced QSaveFile on the window's thread, which on a busy disk waits for the file system's journal now and then (573 and
// 386 ms seen once each). Not the part file's queue: an inline wait for its sync would show 2350 ms or more, so the rows keep
// their meaning with this bound. Back to kBoundMs once those two saves have left the window's thread (issue 77, the other half)
constexpr int kSavesBoundMs = 1000;

const bool g_slowSync = [] {   // before anything syncs: the seam is read once
    if (!qEnvironmentVariableIsSet("MX_TEST_SLOW_SYNC_MS")) qputenv("MX_TEST_SLOW_SYNC_MS", QByteArray::number(kSlowSyncMs));
    return true;
}();

qint64 steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// the seam's steps, as the store's I/O threads reach them (the time of the last one of each kind)
struct Steps {
    std::atomic<qint64> syncAt{0}, openAt{0}, closeAt{0};
    std::atomic<int> syncs{0}, opens{0}, closes{0};
    Steps()
    {
        engine::PartStore::setTestHold([this](const QString &st, const std::atomic<bool> *) {
            if (st == QLatin1String("sync")) {
                syncAt = steadyMs();
                ++syncs;
            } else if (st == QLatin1String("open")) {
                openAt = steadyMs();
                ++opens;
            } else if (st == QLatin1String("close")) {
                closeAt = steadyMs();
                ++closes;
            }
        });
    }
    ~Steps() { engine::PartStore::setTestHold({}); }
    // a sync started less than `fresh` ms ago (so most of it is still to come)
    bool syncRunning(int fresh = 150) const
    {
        const qint64 at = syncAt.load();
        return at > 0 && steadyMs() - at < fresh;
    }
};

// the longest stretch the event loop did not turn, from now on
class Turns {
public:
    Turns()
    {
        m_clock.start();
        m_timer.setInterval(10);
        QObject::connect(&m_timer, &QTimer::timeout, [this] {
            const qint64 now = m_clock.elapsed();
            m_longest = qMax(m_longest, now - m_last);
            m_last = now;
        });
        m_timer.start();
    }
    qint64 longest() const { return qMax(m_longest, m_clock.elapsed() - m_last); }

private:
    QElapsedTimer m_clock;
    QTimer m_timer;
    qint64 m_last = 0, m_longest = 0;
};

// the action while a sync runs, then `after` ms of the event loop: the longest stand-still (the call included)
qint64 standStill(const std::function<void()> &action, int after = kSlowSyncMs + 1000, qint64 *callMs = nullptr)
{
    Turns turns;
    QElapsedTimer t;
    t.start();
    action();
    const qint64 call = t.elapsed();
    if (callMs) *callMs = call;
    QTest::qWait(after);
    return qMax(call, turns.longest());
}

DownloadRequest req(const QString &name, const QByteArray &data, const SearchSource &src)
{
    DownloadRequest r;
    r.name = name;
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {src};
    return r;
}

// [i77b-review] r4: the syncs without the hard disk's delay from here to the row's end (init() sets it back): the tail of a
// row whose claims are checked (the rest of the file), and the teardown of a download (its last syncs)
void diskFast()
{
#ifdef MX_DURABLE_TEST_HOOKS
    durable::setTestSlowSyncMs(0);
#endif
}

// the syncs with the hard disk's delay again (a row's own part, after its setup)
void diskSlow()
{
#ifdef MX_DURABLE_TEST_HOOKS
    durable::setTestSlowSyncMs(kSlowSyncMs);
#endif
}

// (a base: before the engine's setup, whose records and database are synced too)
struct DiskFastFirst {
    DiskFastFirst() { diskFast(); }
};

// a part download of an eD2k source (2 MB/s: the engine's own small synced writes on this thread, the records and the
// delete list, wait for the file system's journal, which more unwritten data fills on a busy machine), with a sync on its way
struct Running : DiskFastFirst {
    Env env;
    QByteArray data;
    QString id, part;
    SearchSource src;
    TestPlugin *ed = nullptr;
    explicit Running(const QString &name, int seed, int bytesPerSec = 2 << 20, bool partHashesAtFind = true) : env(name)
    {
        ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
        data = randomBytes(24 * 1024 * 1024 + 321, quint32(seed));
        if (partHashesAtFind) ed->hashSetOnFind << qMakePair(qint64(hash::Ed2kHasher::PartSize), ed2kParts(data));
        SourceConfig c;
        c.data = data;
        c.bytesPerSec = bytesPerSec;
        c.chunk = 256 * 1024;
        src = ed->addSource(QStringLiteral("ed2k://close-%1").arg(seed), c, QStringLiteral("30.0.0.%1:4662").arg(seed % 200 + 1));
        env.engineUp();
        diskSlow();   // [i77b-review] r4: the setup without the delay (it only made the suite long)
    }
    bool start(Steps &steps)
    {
        id = env.engine->download(req(QStringLiteral("Sample Show %1.avi").arg(env.root.section(QLatin1Char('/'), -1)), data, src));
        if (id.isEmpty()) return false;
        part = env.engine->incompleteDir() + QLatin1Char('/') + id + QStringLiteral(".part");
        // data flows (r4: its syncs without the delay, they only made the suite long), then the moment a slow sync of the
        // part file has just begun
        diskFast();
        const bool flows = QTest::qWaitFor([&] { return env.engine->debugInfo(id).value(QStringLiteral("writtenBytes")).toLongLong() >= 3 << 20; }, 60000);
        diskSlow();
        const int syncs = steps.syncs.load();
        return flows && QTest::qWaitFor([&] { return steps.syncs.load() > syncs && steps.syncRunning(); }, 20000);
    }
    ~Running() { diskFast(); }   // (before the engine goes: its quit syncs every part file)
};

// the rest of a row's download, once what the row is about was checked: syncs without the delay, a new connection at 16 MB/s
void fastTail(Running &r, const QString &id)
{
    diskFast();
    r.ed->configs[r.src.uri].bytesPerSec = 16 << 20;
    r.env.engine->pause(id);
    r.env.engine->resume(id);
}

void report(const char *row, qint64 still, int bound = kBoundMs)
{
    qInfo("%s while a sync of %d ms runs: the event loop stood still %lld ms at most (bound %d ms)", row, kSlowSyncMs, still, bound);
}


} // namespace

class TstEngineClose : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        QVERIFY(g_slowSync);
        qputenv("MX_PORT_MAPPING", "0");
    }
    // the engine's actions, each while a sync of the part file runs
    void pauseWhileSyncing();
    void removeKeepWhileSyncing();
    void removeDeleteWhileSyncing();
    void restartWhileSyncing();
    void verifyRunningWhileSyncing();
    void keepThenQuitClaimsTheClose();
    // the store's own: its end (a Download's end), close + end (giveUpRepair), remove + end (dropCopy's new part file)
    void storeEndWhileSyncing();
    void closeAndEndWhileSyncing();
    void removeAndEndWhileSyncing();
    // the order
    void newStoreOfTheSameFileWaits();
    void twoClosesInARow();
    void closeThenQuit();
    void writeCloseClaimsOnlyWhatWasWritten();
    // [i77b-review] an independent review's rows
    void reviewTakenUpClaimedAfterOwnSync();
    void reviewThreeStoresInARow();
    void reviewWaiterAfterLastTask();
    void reviewRemoveThenNewStoreOfTheSameFile();
    void reviewWaiterBeforeNewerStore();
    void reviewSymlinkSpellingIsGated();
    void reviewKeepThenTakeUpAtOnce();
    void reviewRemoveDeleteThenQuit();
    void reviewRestartThenRemoveDelete();
    void reviewRestartThenQuit();
    // [i77b-review] round 2: a closing sync that fails
    void failedClosingSyncClaimsNothing();
    void failedSyncInTheClosingIsNotClaimed();
    void takeUpWhileTheClosingSyncFails();
    // [i77b-review] round 2
    void reviewDroppedUnitNotVerifiedBack();
    void reviewAwayFolderTwoSpellings();
    void reviewHeldStoreCloseClaimsTheRecord();
    // [i77b-review] round 3
    void takeUpDroppedUnitsAreFetchedAgain();
    void theFolderLookDoesNotStopTheWindow();
    void awayFolderKeyIsNotKept();
    void secondKeepWhileTheFirstClosingFails();
    // [i77b-review] round 3, the review's rows (the gate's look on a pool thread)
    void reviewTwoSpellingsBothUnresolvedKeepOrder();
    void reviewColdStartLooksOncePerFolder();
    void reviewQuitWhileTheLookRuns();
    void reviewOlderAwayStoreDoesNotRemoveTheNewerFile();
    // [i77b-review] round 4
    void awayStoreOpenedThenLetGoOrdersTheNewer();
    void takeOffersNothingBeforeItsCheck();   // [i77b-618] r5
    void heldStoreOutlivesItsPool();          // [sls-618]
    void engineEndWithHeldStore();            // [sls-618]
    // (each row prints its time: the suite takes long, review r3)
    void init()
    {
        m_row.start();
#ifdef MX_DURABLE_TEST_HOOKS
        durable::setTestSlowSyncMs(kSlowSyncMs);   // (a row before may have made it fast)
#endif
    }
    void cleanup() { qInfo("row time: %s %lld ms", QTest::currentTestFunction(), m_row.elapsed()); }

private:
    QElapsedTimer m_row;
};

void TstEngineClose::pauseWhileSyncing()
{
    Steps steps;
    Running r(QStringLiteral("close-pause"), 11);
    QVERIFY(r.start(steps));
    const qint64 still = standStill([&] { r.env.engine->pause(r.id); });
    report("Pause", still);
    QCOMPARE(r.env.info(r.id).state, TransferState::Paused);
    QVERIFY2(still < kBoundMs, qPrintable(QStringLiteral("Pause waited for the part file's sync: %1 ms").arg(still)));
}

void TstEngineClose::removeKeepWhileSyncing()
{
    Steps steps;
    Running r(QStringLiteral("close-keep"), 12);
    QVERIFY(r.start(steps));
    const qint64 still = standStill([&] { r.env.engine->removeDownload(r.id, FileRemoval::Keep); });
    report("Remove (keep its data)", still, kSavesBoundMs);
    QVERIFY(r.env.engine->downloads().isEmpty());
    QCOMPARE(r.env.engine->keptDownloads().size(), 1);
    QVERIFY(QFileInfo::exists(r.part));
    QVERIFY2(still < kSavesBoundMs, qPrintable(QStringLiteral("Remove (keep) waited for the part file's sync: %1 ms").arg(still)));
}

// [ordering] the delete comes after the last write and the close: the part file is gone at the end, nothing makes it again
void TstEngineClose::removeDeleteWhileSyncing()
{
    Steps steps;
    Running r(QStringLiteral("close-delete"), 13, 1 << 20);   // (1 MB/s: two writes of the delete list come in this row)
    QVERIFY(r.start(steps));
    QVERIFY(QFileInfo::exists(r.part));
    qint64 call = 0;
    const qint64 still = standStill([&] { r.env.engine->removeDownload(r.id, FileRemoval::Delete); }, kSlowSyncMs + 1000, &call);
    report("Remove (delete its data)", still, kSavesBoundMs);
    QVERIFY(r.env.engine->downloads().isEmpty());
    QVERIFY2(QTest::qWaitFor([&] { return !QFileInfo::exists(r.part); }, 20000), "the part file was not deleted");
    QTest::qWait(kSlowSyncMs + 500);
    QVERIFY2(!QFileInfo::exists(r.part), "the part file was made again after its delete");
    // (review r3: which part it was: the click writes the delete list, synced, on this thread; the delete itself writes it
    // again when the part file's last task has ended, a stand-still after the call)
    QVERIFY2(still < kSavesBoundMs, qPrintable(QStringLiteral("Remove (delete) stood still %1 ms: the call itself (the delete list "
                                                              "written at the click) %2 ms, the longest stand-still after it "
                                                              "(the list again when the delete ran) the rest")
                                                   .arg(still)
                                                   .arg(call)));
}

// Restart Download and the size switch (Download::noteSize, its trial's timer) are one path: DownloadEngine's restart().
// [ordering] its new part file of the same name is made after the old store's last task; the file is right at the end
void TstEngineClose::restartWhileSyncing()
{
    Steps steps;
    Running r(QStringLiteral("close-restart"), 14);
    QVERIFY(r.start(steps));
    const qint64 still = standStill([&] { QVERIFY(r.env.engine->restartDownload(r.id)); });
    report("Restart Download", still);
    fastTail(r, r.id);   // (the stand-still is measured)
    QVERIFY2(r.env.waitDone(r.id, 120000), qPrintable(r.env.info(r.id).statusText));
    QCOMPARE(readFile(r.env.info(r.id).savePath), r.data);
    QVERIFY2(still < kBoundMs, qPrintable(QStringLiteral("Restart Download waited for the part file's sync: %1 ms").arg(still)));
}

void TstEngineClose::verifyRunningWhileSyncing()
{
    Steps steps;
    Running r(QStringLiteral("close-verify"), 15);
    QVERIFY(r.start(steps));
    const qint64 still = standStill([&] { QVERIFY(r.env.engine->verifyDownload(r.id)); });
    report("Verify File of a running download", still);
    QVERIFY2(still < kBoundMs, qPrintable(QStringLiteral("Verify File waited for the part file's sync: %1 ms").arg(still)));
}

// [ordering] close then quit: a kept removal whose close (its writes written and synced) is still on its way when the
// program quits. The quit waits for it, and the kept record claims what that close synced, not only what was synced at
// the click
void TstEngineClose::keepThenQuitClaimsTheClose()
{
    Steps steps;
    Running r(QStringLiteral("close-keepquit"), 16);
    QVERIFY(r.start(steps));
    // [i77b-review] well into the sync: what came meanwhile is held, its writes queued behind the sync. Only the closing's
    // own writes and sync make it claimable (a close that dropped the pending writes claims what the running sync covers,
    // which is all that was written at the click: so the row compares with what was held then)
    QTest::qWait(1500);
    QVERIFY(steps.syncRunning(kSlowSyncMs - 300));
    const QVariantMap before = r.env.engine->debugInfo(r.id);
    const qint64 written = before.value(QStringLiteral("writtenBytes")).toLongLong();
    const qint64 synced = before.value(QStringLiteral("syncedBytes")).toLongLong();
    const qint64 held = before.value(QStringLiteral("held")).toLongLong();
    r.env.engine->removeDownload(r.id, FileRemoval::Keep);
    r.env.engineDown(true);   // at once: the close is still on its way
    qInfo("at the click: %lld bytes held, %lld written, %lld synced", held, written, synced);
    QVERIFY2(held > written && written > synced, "nothing was waiting for a write or a sync at the click: the row proves less");
    r.ed->configs[r.src.uri].bytesPerSec = 1;   // what the store claims at its start, not what comes after
    r.env.engineUp();
    QCOMPARE(r.env.engine->keptDownloads().size(), 1);
    const QString again = r.env.engine->download(req(QStringLiteral("Sample Show close-keepquit.avi"), r.data, r.src));
    QCOMPARE(again, r.id);   // the kept download comes back
    QVERIFY(QTest::qWaitFor([&] { return r.env.engine->debugInfo(again).contains(QStringLiteral("syncedBytes")); }, 10000));
    const qint64 claimed = r.env.engine->debugInfo(again).value(QStringLiteral("syncedBytes")).toLongLong();
    qInfo("taken up again: its record claims %lld bytes", claimed);
    QVERIFY2(claimed >= held, qPrintable(QStringLiteral("the kept record claims %1 of the %2 bytes held at the click").arg(claimed).arg(held)));
}

namespace {
// a store with 1 MiB written and a sync of it on its way
struct Store {
    QTemporaryDir dir;
    QThreadPool pool;
    QString path;
    QByteArray data;
    engine::PartStore::Ptr ps;
    explicit Store(Steps &steps, int seed = 1) : data(randomBytes(1 << 20, quint32(seed)))
    {
        path = dir.filePath(QStringLiteral("incomplete/one.part"));
        ps.reset(new engine::PartStore(&pool, path, 4 << 20, false));
        ps->open();
        ps->deliver(0, data);
        ps->flushToDisk();
        QVERIFY(QTest::qWaitFor([&] { return steps.syncRunning(); }, 10000));
    }
};
} // namespace

// a Download's end lets go of its store (before: ~PartStore drained the queue here, the sync included)
void TstEngineClose::storeEndWhileSyncing()
{
    Steps steps;
    Store s(steps);
    const qint64 still = standStill([&] { s.ps.reset(); });
    report("A store's end", still);
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(s.path); }, 10000));
    QVERIFY2(still < kBoundMs, qPrintable(QStringLiteral("the store's end waited for its sync: %1 ms").arg(still)));
}

// giveUpRepair: close() and the end of the store
void TstEngineClose::closeAndEndWhileSyncing()
{
    Steps steps;
    Store s(steps);
    bool closed = false;
    QObject ctx;
    const qint64 still = standStill([&] {
        s.ps->close(engine::PartStore::Pending::Drop, &ctx, [&](const engine::PartStore::Closed &) { closed = true; });
        QVERIFY(s.ps->isShut());
        QVERIFY(!s.ps->acceptingData());
        s.ps.reset();
    });
    report("close() and the store's end", still);
    QVERIFY(QTest::qWaitFor([&] { return closed; }, 10000));
    QVERIFY(QFileInfo::exists(s.path));
    QVERIFY2(still < kBoundMs, qPrintable(QStringLiteral("close() waited for the sync: %1 ms").arg(still)));
}

// dropCopy's new part file: the old one removed, the store let go of. [ordering] the file is gone after the sync that
// ran, and nothing makes it again
void TstEngineClose::removeAndEndWhileSyncing()
{
    Steps steps;
    Store s(steps);
    qint64 removedAt = 0;
    const qint64 syncAt = steps.syncAt.load();
    const qint64 still = standStill([&] {
        s.ps->removeFile(nullptr, [&] { removedAt = steadyMs(); });
        s.ps.reset();
    });
    report("removeFile() and the store's end", still);
    QVERIFY(QTest::qWaitFor([&] { return removedAt > 0; }, 10000));
    QVERIFY2(removedAt - syncAt >= kSlowSyncMs - 50, "removed before the sync that ran ended");
    QVERIFY(!QFileInfo::exists(s.path));
    QTest::qWait(300);
    QVERIFY(!QFileInfo::exists(s.path));
    QVERIFY2(still < kBoundMs, qPrintable(QStringLiteral("removeFile() waited for the sync: %1 ms").arg(still)));
}

// [ordering] a restart that makes a new store of the same file while the old one's sync still runs: the new store opens
// the file (its first task) only after the old one's last task; its bytes are what the file holds at the end
void TstEngineClose::newStoreOfTheSameFileWaits()
{
    Steps steps;
    Store s(steps, 2);
    const qint64 syncAt = steps.syncAt.load();
    const int opens = steps.opens.load();
    s.ps->close();
    s.ps.reset();
    QVERIFY(engine::PartStore::pathBusy(s.path));
    const QByteArray fresh = randomBytes(1 << 20, 3);
    engine::PartStore::Ptr b(new engine::PartStore(&s.pool, s.path, 4 << 20, false));
    b->open();
    b->deliver(0, fresh);
    b->flushToDisk();
    bool freed = false;
    engine::PartStore::afterPathFree(s.path, nullptr, [&] { freed = true; });
    QVERIFY(QTest::qWaitFor([&] { return steps.opens.load() > opens; }, 15000));
    const qint64 opened = steps.openAt.load();
    qInfo("the old store's sync began at 0, the new store opened the file at %lld ms (a sync takes %d ms)", opened - syncAt, kSlowSyncMs);
    QVERIFY2(opened - syncAt >= kSlowSyncMs - 50, "the new store opened the file while the old one's sync still ran");
    bool done = false;
    engine::PartStore::Closed result;
    b->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &c) {
        result = c;
        done = true;
    });
    b.reset();
    QVERIFY(QTest::qWaitFor([&] { return done; }, 20000));
    QVERIFY(QTest::qWaitFor([&] { return freed; }, 10000));
    QVERIFY(result.held.contains(0, fresh.size()));   // what the close synced
    QCOMPARE(readFile(s.path).left(fresh.size()), fresh);
}

void TstEngineClose::twoClosesInARow()
{
    Steps steps;
    Store s(steps, 4);
    QList<int> order;
    s.ps->close(engine::PartStore::Pending::Drop, nullptr, [&](const engine::PartStore::Closed &) { order << 1; });
    s.ps->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &) { order << 2; });
    const QString path = s.path;
    s.ps.reset();
    QVERIFY(QTest::qWaitFor([&] { return order.size() == 2; }, 15000));
    QCOMPARE(order, (QList<int>{1, 2}));
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(path); }, 10000));
    QVERIFY(QFileInfo::exists(path));
}

// [ordering] close then quit: the quit's wait (on the main thread, as the quit's other stages) ends when the closing has,
// and what waited for it has run before it returns
void TstEngineClose::closeThenQuit()
{
    Steps steps;
    Store s(steps, 5);
    bool closed = false, freed = false;
    engine::PartStore::Closed result;
    const QByteArray more = randomBytes(1 << 20, 6);
    s.ps->deliver(1 << 20, more);   // queued behind the sync that runs
    s.ps->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &c) {
        result = c;
        closed = true;
    });
    engine::PartStore::afterPathFree(s.path, nullptr, [&] { freed = true; });
    s.ps.reset();
    QElapsedTimer t;
    t.start();
    QVERIFY(engine::PartStore::waitClosing(30000));
    qInfo("the quit waited %lld ms for the closing store", t.elapsed());
    QVERIFY(closed && freed);   // before waitClosing returned
    QVERIFY(result.held.contains(0, 2 << 20));
    QCOMPARE(readFile(s.path).left(2 << 20), s.data + more);
}

// [crash-safety] a closing that writes and syncs what is pending (a kept removal) claims only bytes a write put in the
// file: writes dropped before it (a removal during the final check: cancelFinalCheck's abandon()) are not claimed
void TstEngineClose::writeCloseClaimsOnlyWhatWasWritten()
{
    Steps steps;
    Store s(steps, 7);
    const QByteArray dropped = randomBytes(1 << 20, 8);
    QCOMPARE(s.ps->deliver(1 << 20, dropped).total(), qint64(1 << 20));   // queued behind the sync that runs
    s.ps->abandon();                                                      // and dropped before it ran
    bool done = false;
    engine::PartStore::Closed result;
    s.ps->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &c) {
        result = c;
        done = true;
    });
    s.ps.reset();
    QVERIFY(QTest::qWaitFor([&] { return done; }, 20000));
    QVERIFY(result.held.contains(0, 1 << 20));
    QVERIFY2(!result.held.intersects(1 << 20, 2 << 20), "the closing claims bytes whose write was dropped");
    QCOMPARE(readFile(s.path).left(1 << 20), s.data);
}

// ---- [i77b-review] an independent review's rows

// [crash-safety] the take-up's held-at-once (restoreWritten): what the old store had written is held by the new store at
// once, but its record claims it only after the new store's own first sync, which runs after the old store's last task
// (its closing sync). A record claiming it earlier would claim bytes a power cut during the old store's sync zeroes
void TstEngineClose::reviewTakenUpClaimedAfterOwnSync()
{
    Steps steps;
    Store s(steps, 21);   // 1 MiB written, its sync (kSlowSyncMs) running
    const qint64 syncAt = steps.syncAt.load();
    const engine::RangeSet written = s.ps->written();
    QVERIFY(written.contains(0, 1 << 20));
    QVERIFY(!s.ps->persistable().intersects(0, 1 << 20));   // not synced yet: the row means something
    s.ps->close(engine::PartStore::Pending::Write);   // a kept removal: written and synced on its queue
    s.ps.reset();
    engine::PartStore::Ptr b(new engine::PartStore(&s.pool, s.path, 4 << 20, false));
    b->restore(engine::RangeSet(), engine::RangeSet());
    b->restoreWritten(written, engine::RangeSet());
    b->open();
    QVERIFY(b->held().contains(0, 1 << 20));                                            // held at once: not asked again
    QVERIFY2(!b->persistable().intersects(0, 1 << 20), "claimed before any sync of it");   // not claimed yet
    qint64 claimedAt = 0;
    QVERIFY(QTest::qWaitFor([&] {
        if (b->persistable().contains(0, 1 << 20)) claimedAt = steadyMs();
        return claimedAt > 0;
    }, 30000));
    qInfo("the old store's sync began at 0, the new store's record may claim the bytes at %lld ms", claimedAt - syncAt);
    // the old store's sync, its closing sync, then the new store's own sync: three slow syncs one after another
    QVERIFY2(claimedAt - syncAt >= 3 * kSlowSyncMs - 150, "claimed before the new store's own sync after the old store's last task");
    QCOMPARE(readFile(s.path).left(1 << 20), s.data);
}

// [ordering] three stores of one file one after another, the middle one let go of while still held (never ran, never
// opened): the third opens the file only after the first one's last task, nobody stays stuck, the gate empties
void TstEngineClose::reviewThreeStoresInARow()
{
    Steps steps;
    Store s(steps, 22);
    const qint64 syncAt = steps.syncAt.load();
    const int opens = steps.opens.load();
    s.ps->close();
    s.ps.reset();
    engine::PartStore::Ptr b(new engine::PartStore(&s.pool, s.path, 4 << 20, false));
    b->open();
    b->deliver(0, randomBytes(1 << 20, 23));   // queued, held: dropped by its end
    b.reset();                                 // let go of before it ran anything
    const QByteArray fresh = randomBytes(1 << 20, 24);
    engine::PartStore::Ptr c(new engine::PartStore(&s.pool, s.path, 4 << 20, false));
    c->open();
    c->deliver(0, fresh);
    bool done = false;
    engine::PartStore::Closed result;
    QVERIFY(QTest::qWaitFor([&] { return steps.opens.load() > opens; }, 15000));
    QVERIFY2(steps.openAt.load() - syncAt >= kSlowSyncMs - 50, "a later store opened the file while the first one's sync ran");
    c->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &r) {
        result = r;
        done = true;
    });
    c.reset();
    QVERIFY(QTest::qWaitFor([&] { return done; }, 20000));
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(s.path); }, 10000));
    QCOMPARE(steps.opens.load(), opens + 1);   // the middle one never opened (its open found it shut)
    QVERIFY(result.held.contains(0, 1 << 20));
    QCOMPARE(readFile(s.path).left(1 << 20), fresh);
}

// [ordering] afterPathFree's contract on its own (what the removal's delete, the restart's delete and the preview's
// removal rely on; on Linux no engine row sees a delete that comes too early): the waiter runs after the old store's last
// task, the sync that ran included, never at the store's end
void TstEngineClose::reviewWaiterAfterLastTask()
{
    Steps steps;
    Store s(steps, 28);
    const qint64 syncAt = steps.syncAt.load();
    qint64 freedAt = 0;
    s.ps->removeFile();
    s.ps.reset();
    QVERIFY(engine::PartStore::pathBusy(s.path));
    engine::PartStore::afterPathFree(s.path, nullptr, [&] { freedAt = steadyMs(); });
    QVERIFY(QTest::qWaitFor([&] { return freedAt > 0; }, 15000));
    QVERIFY2(freedAt - syncAt >= kSlowSyncMs - 50, "the waiter ran before the old store's last task");
    QVERIFY(!QFileInfo::exists(s.path));
    QVERIFY(!engine::PartStore::pathBusy(s.path));
}

// [ordering] resetBrokenStore with nothing kept: the old store's removeFile() is queued behind the task that runs (before:
// the file was deleted at once, here), then a new store of the same path is made. The new store must not open the old
// file before the remove and then lose its own file to it: it opens after the remove, its bytes stay
void TstEngineClose::reviewRemoveThenNewStoreOfTheSameFile()
{
    Steps steps;
    Store s(steps, 29);
    const qint64 syncAt = steps.syncAt.load();
    const int opens = steps.opens.load();
    s.ps->removeFile();
    s.ps.reset();
    const QByteArray fresh = randomBytes(1 << 20, 30);
    engine::PartStore::Ptr b(new engine::PartStore(&s.pool, s.path, 4 << 20, false));
    b->restore(engine::RangeSet(), engine::RangeSet());
    b->open();
    b->deliver(1 << 20, fresh);   // another place than the old bytes: the old ones must be gone
    QVERIFY(QTest::qWaitFor([&] { return steps.opens.load() > opens; }, 15000));
    QVERIFY2(steps.openAt.load() - syncAt >= kSlowSyncMs - 50, "the new store opened the file before the old one's remove");
    bool done = false;
    engine::PartStore::Closed result;
    b->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &c) {
        result = c;
        done = true;
    });
    b.reset();
    QVERIFY(QTest::qWaitFor([&] { return done; }, 20000));
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(s.path); }, 10000));
    QVERIFY2(QFileInfo::exists(s.path), "the new store's file was removed");
    const QByteArray now = readFile(s.path);
    QCOMPARE(now.mid(1 << 20, fresh.size()), fresh);
    QVERIFY2(now.left(1 << 20) != s.data, "the old bytes are still there: the new store opened the old file");
    QVERIFY(!result.held.intersects(0, 1 << 20));
}

// [ordering] a delete that waits for the path to be free (afterPathFree: cancel()'s remove, flushPendingDelete, a
// restart's runDelete) and a newer store of the same path made after it asked: the waiter runs first, then the newer
// store (both through the relay, in that order), so the delete never removes the newer store's file. (Before the review's
// fix the gate let the newer store run from the I/O side while the waiter was only posted.) No path of the program makes
// such a store today (a restart's new download waits for its delete, the part file of a new download has a new id)
void TstEngineClose::reviewWaiterBeforeNewerStore()
{
    Steps steps;
    Store s(steps, 25);
    const QString path = s.path;
    s.ps->close();
    s.ps.reset();
    bool removed = false;
    engine::PartStore::afterPathFree(path, nullptr, [&] {
        QFile::remove(path);
        removed = true;
    });
    const int opens = steps.opens.load();
    engine::PartStore::Ptr b(new engine::PartStore(&s.pool, path, 4 << 20, false));
    b->open();
    // the event loop does not turn here: a waiter posted to this thread cannot have run
    QElapsedTimer t;
    t.start();
    while (steps.opens.load() == opens && t.elapsed() < 10000) QThread::msleep(5);
    const bool openedFirst = steps.opens.load() > opens;
    const QByteArray fresh = randomBytes(1 << 20, 26);
    b->deliver(0, fresh);
    bool done = false;
    b->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &) { done = true; });
    b.reset();
    QVERIFY(QTest::qWaitFor([&] { return done && removed; }, 20000));
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(path); }, 10000));
    QVERIFY2(!openedFirst, "the newer store opened the file before the delete that waited for the older one ran");
    // (on Windows the delete would fail instead, the newer store having the file open: the delete asked for lost)
    QVERIFY2(QFileInfo::exists(path) && readFile(path).left(fresh.size()) == fresh, "the newer store's file was deleted");
}

// [ordering] one part file through two spellings: its folder through a symbolic link (Windows, macOS: another case). The
// gate's key is the canonical folder plus the name: the newer store is held. (The program keeps one spelling per download: m_partPath is stored
// with the record; a change of the incomplete folder to another spelling of the same folder between a store's end and a
// new store with a cleared part path, resetBrokenStore, is the way there)
void TstEngineClose::reviewSymlinkSpellingIsGated()
{
    Steps steps;
    Store s(steps, 27);
    const qint64 syncAt = steps.syncAt.load();
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // there the other spelling is the case of a name (the gate folds it, as the file systems do): held
    const QString other = s.dir.filePath(QStringLiteral("INCOMPLETE/One.part"));
#else
    const QString link = s.dir.filePath(QStringLiteral("alias"));
    QVERIFY(QFile::link(s.dir.filePath(QStringLiteral("incomplete")), link));
    const QString other = link + QStringLiteral("/one.part");
#endif
    QVERIFY(QFileInfo(other).exists());
    const int opens = steps.opens.load();
    s.ps->close();
    s.ps.reset();
    engine::PartStore::Ptr b(new engine::PartStore(&s.pool, other, 4 << 20, false));
    b->open();
    QVERIFY(QTest::qWaitFor([&] { return steps.opens.load() > opens; }, 15000));
    const qint64 openedAt = steps.openAt.load() - syncAt;
    b.reset();
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(s.path) && !engine::PartStore::pathBusy(other); }, 10000));
    QVERIFY2(openedAt >= kSlowSyncMs - 50, qPrintable(QStringLiteral("the store of the other spelling opened the file at %1 ms, "
                                                                    "while the old store's sync ran").arg(openedAt)));
}

// [crash-safety] [ordering] Remove (keep) and the same download added again at once, while the old store's close (its
// pending writes and the sync) still runs: what it had written is held at once, its record claims no more than is synced,
// and the file is right at the end
void TstEngineClose::reviewKeepThenTakeUpAtOnce()
{
    Steps steps;
    Running r(QStringLiteral("close-takeup"), 17);
    QVERIFY(r.start(steps));
    const QVariantMap before = r.env.engine->debugInfo(r.id);
    const qint64 written = before.value(QStringLiteral("writtenBytes")).toLongLong();
    const qint64 synced = before.value(QStringLiteral("syncedBytes")).toLongLong();
    r.env.engine->removeDownload(r.id, FileRemoval::Keep);
    QVERIFY(engine::PartStore::pathBusy(r.part));   // its close still runs
    QCOMPARE(r.env.engine->keptDownloads().size(), 1);
    const QString again = r.env.engine->download(req(QStringLiteral("Sample Show close-takeup.avi"), r.data, r.src));
    QCOMPARE(again, r.id);
    QVERIFY(QTest::qWaitFor([&] { return r.env.engine->debugInfo(again).contains(QStringLiteral("held")); }, 10000));
    const QVariantMap now = r.env.engine->debugInfo(again);
    qInfo("at the click: %lld written, %lld synced; taken up: %lld held, %lld synced", written, synced,
          now.value(QStringLiteral("held")).toLongLong(), now.value(QStringLiteral("syncedBytes")).toLongLong());
    QVERIFY2(written > synced, "nothing was waiting for a sync at the click: the row proves less");
    QVERIFY2(now.value(QStringLiteral("held")).toLongLong() >= written, "what the old store had written is fetched again");
    if (engine::PartStore::pathBusy(r.part))   // the old store has not ended: nothing it wrote after the last sync is claimed
        QVERIFY(now.value(QStringLiteral("syncedBytes")).toLongLong() <= synced);
    fastTail(r, again);   // (its claims are checked)
    QVERIFY2(r.env.waitDone(again, 120000), qPrintable(r.env.info(again).statusText));
    QCOMPARE(readFile(r.env.info(again).savePath), r.data);
}

// [ordering] Remove (delete) while the close runs, then the quit at once: the delete that waited for the close is carried
// out by the quit or at the next start, never lost, and nothing makes the file again
void TstEngineClose::reviewRemoveDeleteThenQuit()
{
    Steps steps;
    Running r(QStringLiteral("close-delquit"), 18, 1 << 20);
    QVERIFY(r.start(steps));
    r.env.engine->removeDownload(r.id, FileRemoval::Delete);
    QVERIFY(engine::PartStore::pathBusy(r.part));
    QVERIFY(QFileInfo::exists(r.part));
    r.env.engineDown(true);
    const bool goneAtQuit = !QFileInfo::exists(r.part);
    qInfo("the part file is %s after the quit", goneAtQuit ? "gone" : "still there");
    r.env.engineUp();
    QVERIFY2(QTest::qWaitFor([&] { return !QFileInfo::exists(r.part); }, 20000), "the delete that waited for the close was lost");
    QVERIFY(r.env.engine->downloads().isEmpty());
    QTest::qWait(500);
    QVERIFY(!QFileInfo::exists(r.part));
}

// [ordering] Restart, then Remove (delete) before the old store's last task: the restart's delete (waiting for the path)
// stands down, the removal's delete runs after the close, the file is gone and stays gone
void TstEngineClose::reviewRestartThenRemoveDelete()
{
    Steps steps;
    Running r(QStringLiteral("close-restartdel"), 19);
    QVERIFY(r.start(steps));
    QVERIFY(r.env.engine->restartDownload(r.id));
    QVERIFY(engine::PartStore::pathBusy(r.part));
    r.env.engine->removeDownload(r.id, FileRemoval::Delete);
    QVERIFY(r.env.engine->downloads().isEmpty());
    QVERIFY2(QTest::qWaitFor([&] { return !QFileInfo::exists(r.part); }, 20000), "the part file was not deleted");
    QTest::qWait(kSlowSyncMs + 500);
    QVERIFY(!QFileInfo::exists(r.part));
    QVERIFY(r.env.engine->downloads().isEmpty());
}

// [crash-safety] Restart, then the quit at once (the old store's close still runs): the next start has a download that
// starts from zero (or the old one again) and the file is right at the end, never a mix
void TstEngineClose::reviewRestartThenQuit()
{
    Steps steps;
    Running r(QStringLiteral("close-restartquit"), 20);
    QVERIFY(r.start(steps));
    QVERIFY(r.env.engine->restartDownload(r.id));
    QVERIFY(engine::PartStore::pathBusy(r.part));
    r.env.engineDown(true);
    r.env.engineUp();
    QCOMPARE(r.env.engine->downloads().size(), 1);
    fastTail(r, r.id);   // (the quit is behind it)
    QVERIFY2(r.env.waitDone(r.id, 120000), qPrintable(r.env.info(r.id).statusText));
    QCOMPARE(readFile(r.env.info(r.id).savePath), r.data);
}

#ifdef MX_PART_STORE_TEST_HOOKS
namespace {
// the seam is set back at the row's end, also when a check fails before
struct SyncFails {
    explicit SyncFails(std::function<bool(bool)> fails) { engine::PartStore::setTestSyncFails(std::move(fails)); }
    ~SyncFails() { engine::PartStore::setTestSyncFails({}); }
};
} // namespace
#endif

// [crash-safety] a closing that writes and syncs (a kept removal) and whose sync fails: the result says so, claims only
// what the sync before it covered, and the log has it (also when nobody waits for the result)
void TstEngineClose::failedClosingSyncClaimsNothing()
{
#ifndef MX_PART_STORE_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (PartStore::setTestSyncFails)");
#else
    Steps steps;
    Store s(steps, 31);   // 1 MiB, its sync running (it succeeds: it began before the seam)
    QCOMPARE(s.ps->deliver(1 << 20, randomBytes(1 << 20, 32)).total(), qint64(1 << 20));   // queued behind it
    SyncFails fails([](bool closing) { return closing; });
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("its closing sync failed")));
    bool done = false;
    engine::PartStore::Closed result;
    s.ps->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &c) {
        result = c;
        done = true;
    });
    s.ps.reset();
    const bool came = QTest::qWaitFor([&] { return done; }, 20000);
    QVERIFY(came);
    QVERIFY(result.failed);
    QVERIFY(result.held.contains(0, 1 << 20));   // what the sync before it covered
    QVERIFY2(!result.held.intersects(1 << 20, 2 << 20), "the closing claims bytes its failed sync was to make durable");
#endif
}

// [crash-safety] a periodic sync that fails while the store closes (its closing writes and syncs): its bytes are not claimed
// by the closing, though the closing's own sync succeeds (on Linux the pages of a failed fsync may be gone, and the next
// fsync does not say so)
void TstEngineClose::failedSyncInTheClosingIsNotClaimed()
{
#ifndef MX_PART_STORE_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (PartStore::setTestSyncFails)");
#else
    Steps steps;
    Store s(steps, 34);   // 1 MiB, its sync running (it succeeds: it began before the seam)
    SyncFails fails([](bool closing) { return !closing; });
    QCOMPARE(s.ps->deliver(1 << 20, randomBytes(1 << 20, 35)).total(), qint64(1 << 20));   // queued behind it
    s.ps->flushToDisk();                                                                   // a sync of it: fails
    bool done = false;
    engine::PartStore::Closed result;
    s.ps->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &c) {
        result = c;
        done = true;
    });
    s.ps.reset();
    const bool came = QTest::qWaitFor([&] { return done; }, 20000);
    QVERIFY(came);
    QVERIFY(!result.failed);
    QVERIFY(result.held.contains(0, 1 << 20));
    QVERIFY2(!result.held.intersects(1 << 20, 2 << 20), "the closing claims bytes whose sync failed");
#endif
}

// [crash-safety] Remove (keep) and the same download taken up again at once, and the old store's closing sync fails: what
// it had written after its last good sync is no longer held by the new store (on Linux the pages of a failed fsync may be
// gone, and the new store's own sync through another handle would succeed and claim them): fetched again, the finished
// file is right
void TstEngineClose::takeUpWhileTheClosingSyncFails()
{
#ifndef MX_PART_STORE_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (PartStore::setTestSyncFails)");
#else
    Steps steps;
    Running r(QStringLiteral("close-takeup-fail"), 33);
    QVERIFY(r.start(steps));
    // from the next sync on every sync fails (a periodic one after kSlowSyncMs, as a slow disk that then says no) until
    // the old store's closing sync, which fails as well; the click comes while the first of them runs: what was written then
    // is covered by no sync that succeeds
    auto used = std::make_shared<std::atomic<bool>>(false);
    const int syncs = steps.syncs.load();
    SyncFails fails([used](bool closing) {
        if (used->load()) return false;   // after the old store's closing: the new store's syncs succeed
        if (closing) used->store(true);
        else QThread::msleep(kSlowSyncMs);
        return true;
    });
    QVERIFY(QTest::qWaitFor([&] { return steps.syncs.load() > syncs && steps.syncRunning(); }, 20000));
    const QVariantMap before = r.env.engine->debugInfo(r.id);
    const qint64 written = before.value(QStringLiteral("writtenBytes")).toLongLong();
    const qint64 synced = before.value(QStringLiteral("syncedBytes")).toLongLong();
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("its closing sync failed")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("did not reach the disk")));
    r.ed->configs[r.src.uri].bytesPerSec = 1;   // the taken-up download fetches nothing meanwhile: its held bytes tell
    r.env.engine->removeDownload(r.id, FileRemoval::Keep);
    diskFast();   // (r4: the syncs that fail or wait here do so through the seam above, not the hard disk's delay)
    const QString again = r.env.engine->download(req(QStringLiteral("Sample Show close-takeup-fail.avi"), r.data, r.src));
    QCOMPARE(again, r.id);
    QVERIFY(QTest::qWaitFor([&] { return r.env.engine->debugInfo(again).contains(QStringLiteral("held")); }, 10000));
    const qint64 heldAtOnce = r.env.engine->debugInfo(again).value(QStringLiteral("held")).toLongLong();
    QVERIFY(QTest::qWaitFor([&] { return used->load(); }, 20000));   // the closing sync ran, and failed
    QVERIFY(QTest::qWaitFor([&] { return r.env.engine->debugInfo(again).value(QStringLiteral("held")).toLongLong() < heldAtOnce; }, 20000));
    const QVariantMap after = r.env.engine->debugInfo(again);
    const qint64 heldAfter = after.value(QStringLiteral("held")).toLongLong();
    qInfo("at the click: %lld written, %lld synced; taken up: %lld held at once, %lld after the failed closing", written, synced,
          heldAtOnce, heldAfter);
    QVERIFY2(written > synced, "nothing was waiting for the closing sync: the row proves less");
    QVERIFY(heldAtOnce >= written);
    // (+4096: what the source at 1 byte a second sent meanwhile)
    QVERIFY2(heldAfter <= synced + (heldAtOnce - written) + 4096, "the new store still holds what the failed closing sync was to make durable");
    QVERIFY2(after.value(QStringLiteral("syncedBytes")).toLongLong() <= synced, "claimed what the failed closing sync was to make durable");
    // fetched again: a new connection at the old speed
    fastTail(r, again);   // (its claims are checked)
    QVERIFY2(r.env.waitDone(again, 120000), qPrintable(r.env.info(again).statusText));
    QCOMPARE(readFile(r.env.info(again).savePath), r.data);
#endif
}

// ---- [i77b-review] round 2

// [crash-safety] the take-up whose earlier closing sync fails: dropWritten() takes the bytes it gave back (they are to be
// fetched again: after a failed fsync the pages may be clean in the cache and never reach the disk). But a check of a unit
// of those bytes, queued on the new store before the drop (verifyHeldUnits when its hashes are applied: createPartStore),
// still runs after it, reads the bytes from the cache, and onVerified() marks the unit verified although the store no
// longer holds it. With the other units verified the store is fully verified with a hole: Download::maybeComplete() looks
// at fullyVerified() first and finishes (final check from the same cache, the move) without fetching the dropped bytes
// again: after a power cut, a complete file that is shared with bytes that never reached the disk
void TstEngineClose::reviewDroppedUnitNotVerifiedBack()
{
#ifndef MX_PART_STORE_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (PartStore::setTestSyncFails)");
#else
    Steps steps;
    QTemporaryDir dir;
    QThreadPool pool;
    const QString path = dir.filePath(QStringLiteral("incomplete/unit.part"));
    const qint64 unit = 1 << 20;
    const QByteArray data = randomBytes(int(2 * unit), 41);
    QList<QByteArray> leaves;
    for (int i = 0; i < 2; ++i) {
        hash::TigerTree t;
        t.update(data.mid(int(i * unit), int(unit)));
        leaves << t.finish();
    }
    // the periodic sync that runs at the click fails after kSlowSyncMs, then the closing sync fails; the new store's succeed
    auto used = std::make_shared<std::atomic<bool>>(false);
    SyncFails fails([used](bool closing) {
        if (used->load()) return false;
        if (closing) used->store(true);
        else QThread::msleep(kSlowSyncMs);
        return true;
    });
    engine::PartStore::Ptr a(new engine::PartStore(&pool, path, 2 * unit, false));
    a->open();
    a->deliver(0, data.left(int(unit)));   // unit 0 written (the old store has no unit hashes: it never checked it)
    a->flushToDisk();
    QVERIFY(QTest::qWaitFor([&] { return steps.syncRunning(); }, 10000));
    const engine::RangeSet given = a->written();
    QVERIFY(given.contains(0, unit));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("its closing sync failed")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("did not reach the disk")));
    engine::PartStore::Ptr b;
    bool done = false, failed = false;
    // what Download::earlierCloseDone does with the result
    a->close(engine::PartStore::Pending::Write, nullptr, [&, given](const engine::PartStore::Closed &c) {
        failed = c.failed;
        engine::RangeSet lost = given;
        lost.remove(c.held);
        b->dropWritten(lost);
        if (!c.failed) b->confirmWritten(c.held);
        done = true;
    });
    a.reset();
    // the take-up: Download::createPartStore (restore, restoreWritten, the hashes, open)
    b.reset(new engine::PartStore(&pool, path, 2 * unit, false));
    b->restore(engine::RangeSet(), engine::RangeSet());
    b->restoreWritten(given, engine::RangeSet());
    b->open();
    b->setTthLeaves(unit, leaves);   // applyHashSets: unit 0 is held, its check is queued behind the open (held at the gate)
    QCOMPARE(b->verifyingCount(), 1);
    QVERIFY(QTest::qWaitFor([&] { return done; }, 20000));
    QVERIFY(failed);
    QVERIFY2(!b->held().intersects(0, unit), "the bytes of the failed closing are still held");
    QVERIFY(QTest::qWaitFor([&] { return b->verifyingCount() == 0; }, 20000));   // the check queued before the drop ran
    const bool verifiedBack = b->verified().intersects(0, unit);
    qInfo("the check queued before the drop ran: unit 0 held %d, verified %d", int(b->held().contains(0, unit)), int(verifiedBack));
    QCOMPARE(b->deliver(unit, data.mid(int(unit))).total(), unit);
    QVERIFY(QTest::qWaitFor([&] { return b->verifyingCount() == 0; }, 20000));
    QVERIFY(QTest::qWaitFor([&] { return b->verified().contains(unit, 2 * unit); }, 5000));
    qInfo("after the drop: unit 0 held %d, verified %d; fully verified %d, fully held %d", int(b->held().contains(0, unit)),
          int(b->verified().contains(0, unit)), int(b->fullyVerified()), int(b->fullyHeld()));
    QVERIFY2(!verifiedBack, "a unit whose bytes were dropped (a failed closing sync) counts as verified again");
    QVERIFY2(!(b->fullyVerified() && !b->fullyHeld()), "fully verified while bytes are not held: it completes without them");
    bool closed = false;
    b->close(engine::PartStore::Pending::Drop, nullptr, [&](const engine::PartStore::Closed &) { closed = true; });
    b.reset();
    QVERIFY(QTest::qWaitFor([&] { return closed && !engine::PartStore::pathBusy(path); }, 20000));
#endif
}

// [ordering] the gate's key when the folder is away at the first store (the nearest folder there, cached for the run):
// one spelling stays one key when the folder is back; two spellings of one file (its folder through a link to the drive
// that was away, and the folder itself) are two keys: the second store is not held behind the first
void TstEngineClose::reviewAwayFolderTwoSpellings()
{
#ifdef Q_OS_WIN
    QSKIP("symbolic links");
#else
    Steps steps;
    QTemporaryDir dir;
    QThreadPool pool;
    const QString real = dir.filePath(QStringLiteral("drive/inc"));   // away at first
    const QString alias = dir.filePath(QStringLiteral("alias"));
    QVERIFY(QFile::link(real, alias));   // a link to it, dangling while it is away
    const QString viaAlias = alias + QStringLiteral("/one.part"), viaReal = real + QStringLiteral("/one.part");
    engine::PartStore::Ptr a(new engine::PartStore(&pool, viaAlias, 4 << 20, false));   // made while the folder is away
    QTest::qWait(100);                     // (r3: its folder is looked at, on a pool thread, while it is away)
    QVERIFY(QDir().mkpath(real));          // back
    QVERIFY(engine::PartStore::pathBusy(viaAlias));
    a->open();
    a->deliver(0, randomBytes(1 << 20, 42));
    a->flushToDisk();
    QVERIFY(QTest::qWaitFor([&] { return steps.syncRunning(); }, 10000));
    const qint64 syncAt = steps.syncAt.load();
    const int opens = steps.opens.load();
    a->close();
    a.reset();
    const bool sameKey = engine::PartStore::pathBusy(viaReal);
    engine::PartStore::Ptr b(new engine::PartStore(&pool, viaReal, 4 << 20, false));
    b->open();
    QVERIFY(QTest::qWaitFor([&] { return steps.opens.load() > opens; }, 15000));
    const qint64 openedAt = steps.openAt.load() - syncAt;
    b.reset();
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(viaAlias) && !engine::PartStore::pathBusy(viaReal); }, 10000));
    qInfo("the store through the folder itself opened the file at %lld ms (the old store's sync takes %d ms)", openedAt, kSlowSyncMs);
    QVERIFY2(sameKey && openedAt >= kSlowSyncMs - 50, "two stores of one file under two keys: the second opened it during the first's sync");
#endif
}

// [crash-safety] a store held because its folder is away (the folder-away work: nothing made there, open() again later)
// is removed with its data kept: its close(Write) syncs nothing (no file) and reports exactly the record's claims, not
// failed; the folder is not made. The take-up's store, the folder back: holds them, drops nothing, the file is right
void TstEngineClose::reviewHeldStoreCloseClaimsTheRecord()
{
    QTemporaryDir dir;
    QThreadPool pool;
    const QString inc = dir.filePath(QStringLiteral("drive/inc"));
    QVERIFY(QDir().mkpath(inc));
    const QString path = inc + QStringLiteral("/one.part");
    const QByteArray data = randomBytes(2 << 20, 43);
    {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(data), qint64(data.size()));
    }
    const engine::RangeSet claims(0, 2 << 20);
    QVERIFY(QDir().rename(dir.filePath(QStringLiteral("drive")), dir.filePath(QStringLiteral("away"))));   // its drive goes
    engine::PartStore::Ptr a(new engine::PartStore(&pool, path, 4 << 20, false));
    a->restore(claims, claims);
    a->open();
    QVERIFY(QTest::qWaitFor([&] { return a->folderAway(); }, 10000));
    const engine::RangeSet given = a->written();
    QVERIFY(given == claims);
    bool done = false;
    engine::PartStore::Closed res;
    a->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &c) {
        res = c;
        done = true;
    });
    a.reset();
    QVERIFY(QTest::qWaitFor([&] { return done; }, 10000));
    QVERIFY2(!res.failed, "a held store's closing reported a failed sync");
    QVERIFY2(res.held == claims && res.verified == claims, "a held store's closing claims other than its record");
    QVERIFY2(!QFileInfo::exists(inc), "the closing made the folder of a held store");
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(path); }, 10000));
    QVERIFY(QDir().rename(dir.filePath(QStringLiteral("away")), dir.filePath(QStringLiteral("drive"))));   // back
    engine::PartStore::Ptr b(new engine::PartStore(&pool, path, 4 << 20, false));
    b->restore(claims, claims);
    b->restoreWritten(given, given);
    engine::RangeSet lost = given;
    lost.remove(res.held);
    b->dropWritten(lost);
    b->confirmWritten(res.held);
    b->open();
    QVERIFY(QTest::qWaitFor([&] { return b->openChecked(); }, 10000));
    QVERIFY(!b->folderAway());
    QVERIFY(b->held() == claims && b->persistable() == claims && b->verified() == claims);
    QCOMPARE(readFile(path), data);
    b.reset();
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(path); }, 10000));
}

// ---- [i77b-review] round 3

// [crash-safety] the engine's take-up whose earlier closing sync fails while checks of the units it gave wait: the old store
// had no part hashes (it never checked those units); the new one gets them at once, so its checks of the given units are
// queued behind the old store's last task. The closing sync fails, the bytes are dropped, and the checks that run after
// read them from the cache: nothing is verified that is not held, the bytes are fetched again, the file is right
void TstEngineClose::takeUpDroppedUnitsAreFetchedAgain()
{
#ifndef MX_PART_STORE_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (PartStore::setTestSyncFails)");
#else
    Steps steps;
    // 40 MB/s: the first sync of the part file (its timer, or 16 MB not synced) covers a whole part and more, all of it
    // ([mac-618] was 16 MB/s: the arm64 Mac runner had 8 MiB of it, less than a part, when the timer's second was over)
    // written before it runs (one queue); the click comes while it runs, then it fails, and so does the closing sync. The
    // part is written at the click and given to the new store; none of it is on the disk
    Running r(QStringLiteral("close-takeup-units"), 37, 40 << 20, false);
    struct Phase {
        std::atomic<bool> clicked{false}, used{false};
        std::atomic<int> periodic{0};
    };
    auto st = std::make_shared<Phase>();
    SyncFails fails([st](bool closing) {
        if (st->used.load()) return false;   // after the old store's closing: the new store's syncs succeed
        if (closing) {
            st->used = true;
            return true;
        }
        if (st->periodic.fetch_add(1) > 0) return false;   // (after the click: what they cover is theirs)
        while (!st->clicked.load()) QThread::msleep(10);
        return true;
    });
    const auto letGo = qScopeGuard([st] { st->clicked = true; });   // [mac-618] a row that fails before the click: its sync does not wait for good
    const qint64 part = hash::Ed2kHasher::PartSize;
    r.id = r.env.engine->download(req(QStringLiteral("Sample Show close-takeup-units.avi"), r.data, r.src));
    QVERIFY(!r.id.isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return steps.syncs.load() >= 1 && steps.syncRunning(); }, 30000));
    QTest::qWait(300);   // (the results of the writes before it have come)
    const auto first = [&](const char *k) { return r.env.engine->debugInfo(r.id).value(QLatin1String(k)).toLongLong(); };
    const qint64 written = first("writtenBytes");
    qInfo("at the click: %lld written, %lld synced", written, first("syncedBytes"));
    QVERIFY2(written >= part + (1 << 20), "less than a part written at the click: the row proves less");   // given, never checked
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("its closing sync failed")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("did not reach the disk")));
    r.ed->configs[r.src.uri].bytesPerSec = 1;
    r.env.engine->removeDownload(r.id, FileRemoval::Keep);
    st->clicked = true;
    diskFast();   // (r4: the syncs that fail here do so through the seam above, not the hard disk's delay)
    const qint64 servedAtClick = r.ed->served(r.src.uri);
    const QString again = r.env.engine->download(req(QStringLiteral("Sample Show close-takeup-units.avi"), r.data, r.src));
    QCOMPARE(again, r.id);
    r.ed->emitHashSet(again, QStringLiteral("ed2k-parts"), part, ed2kParts(r.data));   // its checks: queued, held at the gate
    const auto info = [&](const char *k) { return r.env.engine->debugInfo(again).value(QLatin1String(k)).toLongLong(); };
    QVERIFY(QTest::qWaitFor([&] { return r.env.engine->debugInfo(again).contains(QStringLiteral("held")); }, 10000));
    const qint64 heldAtOnce = info("held");
    QVERIFY(QTest::qWaitFor([&] { return st->used.load(); }, 20000));
    QVERIFY(QTest::qWaitFor([&] { return info("held") < heldAtOnce && info("verifyingUnits") == 0; }, 20000));
    QTest::qWait(500);   // (what the checks said has come)
    const qint64 dropped = heldAtOnce - info("held");
    qInfo("taken up: %lld held at once; after the failed closing and the checks: %lld held, %lld verified",
          heldAtOnce, info("held"), info("verified"));
    QVERIFY2(info("verified") <= info("held"), "verified bytes that are not held: a check read them from the cache");
    QVERIFY2(info("verified") == 0, "a unit whose bytes were dropped counts as verified");
    fastTail(r, again);   // (its claims are checked)
    QVERIFY2(r.env.waitDone(again, 120000), qPrintable(r.env.info(again).statusText));
    const qint64 servedAfter = r.ed->served(r.src.uri) - servedAtClick;
    qInfo("finished: %lld bytes served after the click, %lld were dropped", servedAfter, dropped);
    QVERIFY2(servedAfter >= dropped, "finished before the dropped bytes were fetched again");
    QCOMPARE(readFile(r.env.info(again).savePath), r.data);
#endif
}

// [i77b-review] r3: the look at a store's folder for its key (realpath) is not on the window's thread: with a look that takes
// 2 s (a share that is slow to answer) a new store, pathBusy and afterPathFree return at once; the store runs its first task
// once its key is known
void TstEngineClose::theFolderLookDoesNotStopTheWindow()
{
#ifndef MX_PART_STORE_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (PartStore::setTestPathLookMs)");
#else
    struct LookMs {
        LookMs() { engine::PartStore::setTestPathLookMs(2000); }
        ~LookMs() { engine::PartStore::setTestPathLookMs(0); }
    } look;
    Steps steps;
    QTemporaryDir dir;
    QThreadPool pool;
    const QString path = dir.filePath(QStringLiteral("slow-share/one.part"));   // a folder not looked at before
    QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
    const int opens = steps.opens.load();
    engine::PartStore::Ptr ps;
    qint64 madeAt = 0;
    bool ran = false;
    const qint64 still = standStill([&] {
        madeAt = steadyMs();
        ps.reset(new engine::PartStore(&pool, path, 4 << 20, false));
        ps->open();
        QVERIFY(engine::PartStore::pathBusy(path));
        engine::PartStore::afterPathFree(dir.filePath(QStringLiteral("elsewhere/two.part")), nullptr, [&] { ran = true; });
    }, 300);
    qInfo("a store, pathBusy and afterPathFree while the look at its folder takes 2000 ms: the event loop stood still %lld ms", still);
    QVERIFY(ran);   // (no store there: at once)
    QVERIFY2(still < kBoundMs, qPrintable(QStringLiteral("the window waited for the look at the folder: %1 ms").arg(still)));
    // while a look runs (a second store, another folder): the gate's lock is free, pathBusy and afterPathFree do not wait
    const QString other = dir.filePath(QStringLiteral("slow-share-2/three.part"));
    QVERIFY(QDir().mkpath(QFileInfo(other).absolutePath()));
    engine::PartStore::Ptr ps2(new engine::PartStore(&pool, other, 4 << 20, false));
    QTest::qWait(300);
    QElapsedTimer during;
    during.start();
    const bool busy = engine::PartStore::pathBusy(other);
    engine::PartStore::afterPathFree(dir.filePath(QStringLiteral("elsewhere/four.part")), nullptr, [] {});
    const qint64 duringMs = during.elapsed();
    qInfo("pathBusy and afterPathFree while a look runs on a pool thread: %lld ms", duringMs);
    QVERIFY(busy);
    QVERIFY2(duringMs < kBoundMs, qPrintable(QStringLiteral("the gate's lock was held during the look: %1 ms").arg(duringMs)));
    ps2.reset();
    QVERIFY(QTest::qWaitFor([&] { return steps.opens.load() > opens; }, 10000));
    const qint64 openedAfter = steps.openAt.load() - madeAt;
    qInfo("the store opened its file %lld ms after it was made", openedAfter);
    QVERIFY2(openedAfter >= 1900, "the store ran before its key was known");
    ps.reset();
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(path); }, 10000));
#endif
}

// [ordering] review r3: what the look at a folder found while it was away (the nearest folder there) is not kept: a later store
// in that folder (through the link to it) has the key of the folder itself once it is back, and a store of the same file
// through the folder's own spelling waits behind it
void TstEngineClose::awayFolderKeyIsNotKept()
{
#ifdef Q_OS_WIN
    QSKIP("symbolic links");
#else
    Steps steps;
    QTemporaryDir dir;
    QThreadPool pool;
    const QString real = dir.filePath(QStringLiteral("drive/inc"));   // away at first
    const QString alias = dir.filePath(QStringLiteral("alias"));
    QVERIFY(QFile::link(real, alias));
    {
        engine::PartStore::Ptr a(new engine::PartStore(&pool, alias + QStringLiteral("/one.part"), 4 << 20, false));
        QTest::qWait(300);   // its folder looked at while away; never opened
    }
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(alias + QStringLiteral("/one.part")); }, 10000));
    QVERIFY(QDir().mkpath(real));   // back
    engine::PartStore::Ptr b(new engine::PartStore(&pool, alias + QStringLiteral("/two.part"), 4 << 20, false));
    b->open();
    b->deliver(0, randomBytes(1 << 20, 43));
    b->flushToDisk();
    QVERIFY(QTest::qWaitFor([&] { return steps.syncRunning(); }, 10000));
    const qint64 syncAt = steps.syncAt.load();
    const int opens = steps.opens.load();
    b->close();
    b.reset();   // (its sync goes on, then its last task)
    engine::PartStore::Ptr c(new engine::PartStore(&pool, real + QStringLiteral("/two.part"), 4 << 20, false));
    c->open();
    QVERIFY(QTest::qWaitFor([&] { return steps.opens.load() > opens; }, 15000));
    const qint64 openedAt = steps.openAt.load() - syncAt;
    c.reset();
    qInfo("the store through the folder itself opened the file at %lld ms (the store through the link syncs for %d ms)", openedAt, kSlowSyncMs);
    QVERIFY2(openedAt >= kSlowSyncMs - 50, "a key found while the folder was away was kept: two stores of one file ran at once");
#endif
}

// [crash-safety] review r3: Remove (keep), taken up, Remove (keep) again at once (the second store is let go of before it ran,
// its closing waits behind the first), taken up again; the first closing sync fails. The second store, let go of, still
// drops what it was given of those bytes before its own closing says what it holds: the third store does not hold them
void TstEngineClose::secondKeepWhileTheFirstClosingFails()
{
#ifndef MX_PART_STORE_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (PartStore::setTestSyncFails)");
#else
    Steps steps;
    Running r(QStringLiteral("close-keep-twice"), 39);
    QVERIFY(r.start(steps));
    auto used = std::make_shared<std::atomic<bool>>(false);
    const int syncs = steps.syncs.load();
    SyncFails fails([used](bool closing) {   // as takeUpWhileTheClosingSyncFails
        if (used->load()) return false;
        if (closing) used->store(true);
        else QThread::msleep(kSlowSyncMs);
        return true;
    });
    QVERIFY(QTest::qWaitFor([&] { return steps.syncs.load() > syncs && steps.syncRunning(); }, 20000));
    const QVariantMap before = r.env.engine->debugInfo(r.id);
    const qint64 written = before.value(QStringLiteral("writtenBytes")).toLongLong();
    const qint64 synced = before.value(QStringLiteral("syncedBytes")).toLongLong();
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("its closing sync failed")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("did not reach the disk")));   // the second store
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("did not reach the disk")));   // the third
    r.ed->configs[r.src.uri].bytesPerSec = 1;
    const QString name = QStringLiteral("Sample Show close-keep-twice.avi");
    r.env.engine->removeDownload(r.id, FileRemoval::Keep);
    diskFast();   // (r4: the first closing waits behind a sync the seam above holds, not the hard disk's delay)
    QCOMPARE(r.env.engine->download(req(name, r.data, r.src)), r.id);
    QTest::qWait(50);
    r.env.engine->removeDownload(r.id, FileRemoval::Keep);   // the first closing still runs
    const QString again = r.env.engine->download(req(name, r.data, r.src));
    QCOMPARE(again, r.id);
    const auto held = [&] { return r.env.engine->debugInfo(again).value(QStringLiteral("held")).toLongLong(); };
    QVERIFY(QTest::qWaitFor([&] { return r.env.engine->debugInfo(again).contains(QStringLiteral("held")); }, 10000));
    const qint64 heldAtOnce = held();
    QVERIFY(QTest::qWaitFor([&] { return used->load(); }, 20000));
    QVERIFY2(QTest::qWaitFor([&] { return held() < heldAtOnce; }, 20000), "the third store still holds what the failed first closing was to make durable");
    QTest::qWait(kSlowSyncMs + 500);   // (the second closing ended)
    const qint64 heldAfter = held();
    qInfo("at the first click: %lld written, %lld synced; the third store: %lld held at once, %lld after both closings", written,
          synced, heldAtOnce, heldAfter);
    QVERIFY2(written > synced, "nothing was waiting for the closing sync: the row proves less");
    QVERIFY2(heldAfter <= synced + (heldAtOnce - written) + 8192, "the third store holds what the failed first closing was to make durable");
    fastTail(r, again);   // (its claims are checked)
    QVERIFY2(r.env.waitDone(again, 120000), qPrintable(r.env.info(again).statusText));
    QCOMPARE(readFile(r.env.info(again).savePath), r.data);
#endif
}

// ---- [i77b-review] round 3, the review's rows: the gate's look at a folder on a pool thread

namespace {
#ifdef MX_PART_STORE_TEST_HOOKS
struct LookMsFor {   // PartStore::setTestPathLookMs for a row (read by each look when it starts)
    explicit LookMsFor(int ms) { engine::PartStore::setTestPathLookMs(ms); }
    ~LookMsFor() { engine::PartStore::setTestPathLookMs(0); }
};
#endif
// the seam's steps in the order the I/O threads reach them; the first open may be held until hold is cleared
struct StepLog {
    QMutex m;
    QList<QPair<QString, qint64>> steps;
    std::atomic<bool> holdFirstOpen{false};
    std::atomic<int> opens{0};
    StepLog()
    {
        engine::PartStore::setTestHold([this](const QString &st, const std::atomic<bool> *) {
            {
                QMutexLocker l(&m);
                steps << qMakePair(st, steadyMs());
            }
            if (st == QLatin1String("open") && opens.fetch_add(1) == 0)
                for (int i = 0; i < 1000 && holdFirstOpen.load(); ++i) QThread::msleep(10);   // (10 s at most)
        });
    }
    ~StepLog() { engine::PartStore::setTestHold({}); }
    QList<QPair<QString, qint64>> all()
    {
        QMutexLocker l(&m);
        return steps;
    }
    QString text()
    {
        QStringList out;
        for (const auto &s : all()) out << s.first;
        return out.join(QLatin1Char(' '));
    }
};
} // namespace

// [ordering] review r3: two stores of one file through two spellings (a link to the folder, the folder itself), both made
// before either look has answered. The newer one may not run before the older one's last task, whichever look answers
// first: (0) the newer one's (it waits by the file name), (1) the older one's (the newer joins the gate of the real path
// behind it while the older one's closing sync runs)
void TstEngineClose::reviewTwoSpellingsBothUnresolvedKeepOrder()
{
#if !defined(MX_PART_STORE_TEST_HOOKS) || defined(Q_OS_WIN)
    QSKIP("needs a build with MX_TEST_HOOKS (PartStore::setTestPathLookMs) and symbolic links");
#else
    for (int order = 0; order < 2; ++order) {
        StepLog log;
        QTemporaryDir dir;
        QThreadPool pool;
        const QString real = dir.filePath(QStringLiteral("inc")), alias = dir.filePath(QStringLiteral("alias"));
        QVERIFY(QDir().mkpath(real));
        QVERIFY(QFile::link(real, alias));
        LookMsFor look(order == 0 ? 800 : 200);
        engine::PartStore::Ptr a(new engine::PartStore(&pool, alias + QStringLiteral("/one.part"), 4 << 20, false));
        a->open();
        a->deliver(0, randomBytes(1 << 20, 60 + order));
        a->flushToDisk();
        bool closed = false;
        a->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &) { closed = true; });
        QTest::qWait(50);   // (its look has started: it read its time)
        engine::PartStore::setTestPathLookMs(order == 0 ? 0 : 1500);
        a.reset();
        engine::PartStore::Ptr b(new engine::PartStore(&pool, real + QStringLiteral("/one.part"), 4 << 20, false));
        b->open();
        QVERIFY2(QTest::qWaitFor([&] { return log.opens.load() >= 2; }, 20000), qPrintable(log.text()));
        b.reset();
        QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(real + QStringLiteral("/one.part")); }, 10000));
        const auto steps = log.all();
        int opens = 0, opensBeforeClose = 0;
        qint64 syncAt = -1, closeAt = -1, newerOpenAt = -1;   // the older store's first sync and its closing, the newer one's open
        for (const auto &s : steps) {
            if (s.first == QLatin1String("open")) {
                if (closeAt < 0) ++opensBeforeClose;
                if (++opens == 2) newerOpenAt = s.second;
            } else if (s.first == QLatin1String("close") && closeAt < 0) {
                closeAt = s.second;
            } else if (s.first == QLatin1String("sync") && syncAt < 0) {
                syncAt = s.second;
            }
        }
        qInfo("order %d (%s answers first): %s; the newer store opened %lld ms after the older one's sync began, %lld ms after its "
              "closing began", order, order == 0 ? "the newer store's look" : "the older store's look", qPrintable(log.text()),
              newerOpenAt - syncAt, newerOpenAt - closeAt);
        QVERIFY2(opensBeforeClose == 1 && closeAt > 0 && syncAt > 0,
                 qPrintable(QStringLiteral("order %1: the newer store ran before the older one closed: %2").arg(order).arg(log.text())));
        QVERIFY2(newerOpenAt >= closeAt && newerOpenAt - syncAt >= kSlowSyncMs - 100, "the newer store opened during the older one's sync");
    }
#endif
}

// [i77b-review] r3: at a cold start every restored download makes its store in one turn of the window's thread, all in the one
// incomplete folder: none finds the folder in the cache, so each starts its own look on the engine's pool (4 threads). With a
// look of 400 ms (a slow share) the last store runs after 16 x 400 / 4 ms, and every other task of the pool (writes of the
// stores that run, hashes, Verify File) waits behind the looks. One look per folder (the others wait for its answer) would
// take 400 ms
void TstEngineClose::reviewColdStartLooksOncePerFolder()
{
#ifndef MX_PART_STORE_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (PartStore::setTestPathLookMs)");
#else
    Steps steps;
    LookMsFor look(400);
    QTemporaryDir dir;
    QThreadPool pool;
    pool.setMaxThreadCount(4);   // as the engine's (engine.cpp: threadPool.setMaxThreadCount(4))
    const QString folder = dir.filePath(QStringLiteral("cold/inc"));
    QVERIFY(QDir().mkpath(folder));
    const int opens = steps.opens.load();
    constexpr int kStores = 16;
    QElapsedTimer t;
    t.start();
    std::vector<engine::PartStore::Ptr> stores;
    for (int i = 0; i < kStores; ++i) {
        stores.emplace_back(new engine::PartStore(&pool, QDir(folder).filePath(QStringLiteral("%1.part").arg(i)), 1 << 20, false));
        stores.back()->open();
    }
    auto otherAt = std::make_shared<std::atomic<qint64>>(-1);
    pool.start([otherAt, t] { otherAt->store(t.elapsed()); });   // another task of the pool, queued after the stores were made
    QVERIFY(QTest::qWaitFor([&] { return steps.opens.load() >= opens + kStores; }, 30000));
    const qint64 allOpen = t.elapsed();
    QVERIFY(QTest::qWaitFor([&] { return otherAt->load() >= 0; }, 10000));
    qInfo("%d stores in one folder, a look of 400 ms, a pool of 4: all opened at %lld ms; a task queued after them started at %lld ms",
          kStores, allOpen, otherAt->load());
    QVERIFY2(allOpen < 1000, "the stores of one folder waited for one look each");
    QVERIFY2(otherAt->load() < 1000, "a task of the pool waited behind the looks of the stores' folder");
    stores.clear();
    QVERIFY(engine::PartStore::waitClosing(10000));
#endif
}

// [i77b-review] r3: the quit while a store's look has not answered (a share that does not): drain() and waitClosing() return
// at their time (the cap of the quit), the store's closing waits; once the look answers it runs and claims what it wrote
void TstEngineClose::reviewQuitWhileTheLookRuns()
{
#ifndef MX_PART_STORE_TEST_HOOKS
    QSKIP("needs a build with MX_TEST_HOOKS (PartStore::setTestPathLookMs)");
#else
    Steps steps;
    LookMsFor look(1500);
    QTemporaryDir dir;
    QThreadPool pool;
    const QString path = dir.filePath(QStringLiteral("quit/one.part"));
    QVERIFY(QDir().mkpath(QFileInfo(path).absolutePath()));
    engine::PartStore::Ptr ps(new engine::PartStore(&pool, path, 4 << 20, false));
    ps->open();
    ps->deliver(0, randomBytes(1 << 20, 70));
    QElapsedTimer t;
    t.start();
    const bool drained = ps->drain(300);
    const qint64 drainMs = t.elapsed();
    bool closed = false;
    engine::PartStore::Closed got;
    ps->close(engine::PartStore::Pending::Write, nullptr, [&](const engine::PartStore::Closed &c) {
        got = c;
        closed = true;
    });
    ps.reset();
    t.restart();
    const bool idle = engine::PartStore::waitClosing(300);
    const qint64 waitMs = t.elapsed();
    qInfo("while the look runs: drain(300) %d after %lld ms, waitClosing(300) %d after %lld ms", int(drained), drainMs, int(idle), waitMs);
    QVERIFY(!drained && !idle && !closed);
    QVERIFY2(drainMs < 300 + kBoundMs && waitMs < 300 + kBoundMs, "a wait for an unresolved store went past its time");
    QVERIFY2(engine::PartStore::waitClosing(15000), "the store did not close once its look answered");
    QVERIFY(closed);
    QCOMPARE(got.held.total(), qint64(1 << 20));
    QVERIFY(!got.failed);
#endif
}

// [i77b-review] r3, the window left open (a) is wider than "both run, logged": a store keyed while its folder was away looks
// again only at the start of an open. Here its open is slow (a share that comes back) and it was let go of with Remove
// (delete) meanwhile: a store of the same file through the folder's own spelling, made once the folder is back, runs at
// once (another key), and the old store's removal deletes the new store's file. The same-name rule (part files are named by
// their download: one name is one download) would order them if a store keyed from the nearest folder counted as unresolved
void TstEngineClose::reviewOlderAwayStoreDoesNotRemoveTheNewerFile()
{
#ifdef Q_OS_WIN
    QSKIP("symbolic links");
#else
    StepLog log;
    QTemporaryDir dir;
    QThreadPool pool;
    const QString real = dir.filePath(QStringLiteral("drive/inc"));   // away at first
    const QString alias = dir.filePath(QStringLiteral("alias"));
    QVERIFY(QFile::link(real, alias));
    const QString viaAlias = alias + QStringLiteral("/one.part"), viaReal = real + QStringLiteral("/one.part");
    log.holdFirstOpen = true;
    engine::PartStore::Ptr a(new engine::PartStore(&pool, viaAlias, 4 << 20, false));
    QTest::qWait(300);   // its folder looked at while away
    a->open();           // held in its step "open" (a share slow to answer)
    QVERIFY(QTest::qWaitFor([&] { return log.opens.load() == 1; }, 5000));
    QVERIFY(QDir().mkpath(real));   // back
    a->removeFile();                // Remove (delete) while its open waits
    a.reset();
    engine::PartStore::Ptr b(new engine::PartStore(&pool, viaReal, 4 << 20, false));   // taken up again, the folder's own spelling
    b->open();
    b->deliver(0, randomBytes(1 << 20, 71));
    const bool ranEarly = QTest::qWaitFor([&] { return log.opens.load() >= 2; }, 1500);
    const qint64 releasedAt = steadyMs();
    log.holdFirstOpen = false;   // the old store's open goes on, then its removal
    // (not pathBusy(viaAlias): the old store's second look cached its folder, so that spelling now finds the new store too)
    QVERIFY(QTest::qWaitFor([&] { return log.text().contains(QLatin1String("close")); }, 10000));   // the old store's removal
    QVERIFY(QTest::qWaitFor([&] { return log.opens.load() >= 2; }, 10000));
    QTest::qWait(300);
    qint64 bOpenAt = -1;
    int n = 0;
    for (const auto &s : log.all())
        if (s.first == QLatin1String("open") && ++n == 2) bOpenAt = s.second;
    const bool there = QFileInfo::exists(viaReal);
    qInfo("the new store opened %lld ms %s the old one went on; its file there after the old store's removal: %d (%s)",
          qAbs(bOpenAt - releasedAt), bOpenAt < releasedAt ? "before" : "after", int(there), qPrintable(log.text()));
    QVERIFY2(!ranEarly && bOpenAt >= releasedAt, "the new store ran while the old store of its file had not ended");
    QVERIFY2(there, "the part file of the new store was deleted by the removal of the old one");
    b.reset();
    QVERIFY(engine::PartStore::waitClosing(10000));
#endif
}

// [ordering] review r4: a store keyed while its folder was away whose open has already run (still away: it never looks again)
// and that is let go of once the folder is back (Remove (delete); its closing is slow here): a store of the same file through
// the folder's own spelling waits for its end all the same (one name is one download), so the old removal does not delete
// the new store's file
void TstEngineClose::awayStoreOpenedThenLetGoOrdersTheNewer()
{
#ifdef Q_OS_WIN
    QSKIP("symbolic links");
#else
    QTemporaryDir dir;
    QThreadPool pool;
    std::atomic<bool> holdClose{true};
    std::atomic<int> opens{0};
    std::atomic<qint64> closeLeftAt{0}, secondOpenAt{0};
    engine::PartStore::setTestHold([&](const QString &st, const std::atomic<bool> *) {
        if (st == QLatin1String("open") && opens.fetch_add(1) == 1) secondOpenAt = steadyMs();
        if (st == QLatin1String("close")) {
            for (int i = 0; i < 1000 && holdClose.load(); ++i) QThread::msleep(10);   // (10 s at most)
            if (!closeLeftAt.load()) closeLeftAt = steadyMs();
        }
    });
    struct NoHold {
        ~NoHold() { engine::PartStore::setTestHold({}); }
    } noHold;
    const QString real = dir.filePath(QStringLiteral("drive/inc"));   // away at first
    const QString alias = dir.filePath(QStringLiteral("alias"));
    QVERIFY(QFile::link(real, alias));
    const QString viaAlias = alias + QStringLiteral("/one.part"), viaReal = real + QStringLiteral("/one.part");
    engine::PartStore::Ptr a(new engine::PartStore(&pool, viaAlias, 4 << 20, false));
    a->open();   // runs while the folder is away (it looks again then: still away)
    QVERIFY(QTest::qWaitFor([&] { return opens.load() == 1; }, 5000));
    QTest::qWait(200);
    QVERIFY(QDir().mkpath(real));   // back
    a->removeFile();                // Remove (delete): its closing waits (held above)
    a.reset();
    engine::PartStore::Ptr b(new engine::PartStore(&pool, viaReal, 4 << 20, false));   // taken up, the folder's own spelling
    b->open();
    b->deliver(0, randomBytes(1 << 20, 72));
    const bool ranEarly = QTest::qWaitFor([&] { return opens.load() >= 2; }, 1500);
    holdClose = false;
    QVERIFY(QTest::qWaitFor([&] { return opens.load() >= 2; }, 10000));
    QVERIFY(b->drain(10000));
    QTest::qWait(200);
    const bool there = QFileInfo::exists(viaReal);
    qInfo("the new store opened %lld ms after the old one's closing went on; its file there after it: %d",
          secondOpenAt.load() - closeLeftAt.load(), int(there));
    QVERIFY2(!ranEarly && secondOpenAt.load() >= closeLeftAt.load(), "the new store ran while the old store of its file had not ended");
    QVERIFY2(there, "the part file of the new store was deleted by the removal of the old one");
    b.reset();
    QVERIFY(engine::PartStore::waitClosing(10000));
#endif
}

// [i77b-618] r5 (task A): a part file taken where the user says it is (Download::takeHeldAt, setRecheckOnOpen before its
// open): no reader is given what its record had verified until its open there checked it again (before: restore()
// published it at once, and the check came only after the open, behind the gate's look at a slow folder)
void TstEngineClose::takeOffersNothingBeforeItsCheck()
{
    QTemporaryDir dir;
    QThreadPool pool;
    const QByteArray data = randomBytes(100000, 77);
    const QString kept = dir.filePath(QStringLiteral("kept.part")), taken = dir.filePath(QStringLiteral("taken.part"));
    for (const QString &p : {kept, taken}) {
        QFile f(p);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(data) == data.size());
    }
    std::atomic<bool> go{false};
    engine::PartStore::setTestHold([&go](const QString &st, const std::atomic<bool> *) {
        if (st == QLatin1String("open"))
            while (!go) QThread::msleep(5);
    });
    const auto release = qScopeGuard([&go] {   // (a failed check: the opens go on, the stores can end)
        go = true;
        engine::PartStore::setTestHold({});
    });
    engine::PartStore::Ptr a(new engine::PartStore(&pool, kept, data.size(), false));
    engine::PartStore::Ptr b(new engine::PartStore(&pool, taken, data.size(), false));
    a->restore(engine::RangeSet(0, data.size()), engine::RangeSet(0, data.size()));
    b->restore(engine::RangeSet(0, data.size()), engine::RangeSet(0, data.size()));
    b->setRecheckOnOpen(true);
    a->open();
    b->open();
    QTest::qWait(300);   // both opens wait at the seam
    QCOMPARE(a->readVerified(0, 1000), data.left(1000));   // (the control: a store of its own record offers it)
    QVERIFY2(b->readVerified(0, 1000).isEmpty(), "the taken file was offered before its open checked it");
    go = true;
    // (no unit hashes: nothing can be checked now, the whole file is at the end; offered again after its open)
    QTRY_COMPARE_WITH_TIMEOUT(b->readVerified(0, 1000), data.left(1000), 5000);
    a.reset();
    b.reset();
    QVERIFY(engine::PartStore::waitClosing(10000));
}

QTEST_GUILESS_MAIN(TstEngineClose)
// [sls-618] a store let go of while it waits in the path gate (behind an older store of its file) outlives the pool it was
// made with: its engine ended without shutdown() (a test's kill, or after Close now). When the older store ends it is let
// run: on the shared pool its owner gave it at the pool's end (PartStore::poolGone), never on the pool that is gone. The
// pool's memory is zeroed after its end, as the SIGSEGV of the Soulseek engine test found it (QThreadPool::start on a
// pool whose d_ptr was null)
void TstEngineClose::heldStoreOutlivesItsPool()
{
    Steps steps;
    Store s(steps, 41);   // its sync runs (kSlowSyncMs)
    s.ps.reset();         // let go of: its end waits behind the sync
    alignas(QThreadPool) static unsigned char mem[sizeof(QThreadPool)];
    auto *gone = new (mem) QThreadPool;   // the pool of an engine that ends
    engine::PartStore::Ptr b(new engine::PartStore(gone, s.path, 4 << 20, false));
    b->open();
    b->deliver(0, randomBytes(1 << 20, 42));
    b.reset();            // let go of while held: its tasks wait in the gate
    QVERIFY(engine::PartStore::pathBusy(s.path));
    engine::PartStore::poolGone(gone);   // (the engine's end, after its downloads)
    gone->~QThreadPool();
    std::memset(mem, 0, sizeof mem);
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(s.path); }, 20000));
    QVERIFY(engine::PartStore::waitClosing(10000));
}

// [sls-618] the same through the engine (the Soulseek engine test's matrix: removed keeping its data while the part file's
// sync runs, the download again: its new store waits for the old one; then the engine is destroyed without shutdown() as a
// kill): the old store ends after the engine, the new one (let go of by the engine's end) runs its last tasks without
// the engine's pool, and the next engine takes the download up
void TstEngineClose::engineEndWithHeldStore()
{
    Steps steps;
    Running r(QStringLiteral("close-endheld"), 44);
    QVERIFY(r.start(steps));
    r.env.engine->removeDownload(r.id, FileRemoval::Keep);
    const QString again = r.env.engine->download(req(QStringLiteral("Sample Show close-endheld.avi"), r.data, r.src));
    QCOMPARE(again, r.id);   // the kept download comes back: its new store waits for the old one's sync
    QVERIFY(steps.syncRunning(kSlowSyncMs - 300));
    QVERIFY(engine::PartStore::pathBusy(r.part));
    r.env.engine.reset();    // killed: nothing tidied up
#ifdef MX_PART_STORE_TEST_HOOKS
    // the new store (let go of by the engine's end) is still held: the old one's end reaches the gate only through the event
    // loop (the engine's end waited for its sync). When it is let run, it runs on the shared pool
    const QList<QThreadPool *> pools = engine::PartStore::testGatePools();
    QVERIFY(!pools.isEmpty());
    for (QThreadPool *p : pools)
        QVERIFY2(p == QThreadPool::globalInstance(), "a store of the path gate outlives its engine on the engine's pool");
#endif
    QVERIFY(QTest::qWaitFor([&] { return !engine::PartStore::pathBusy(r.part); }, 20000));
    QVERIFY(engine::PartStore::waitClosing(10000));
    diskFast();
    r.env.engineUp();
    QVERIFY(r.env.engine->downloads().size() == 1 || r.env.engine->keptDownloads().size() == 1);
}

#include "tst_engine_close.moc"
