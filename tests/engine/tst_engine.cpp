// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine: PartFileStore / scheduler / lifecycle tests with fake plugins.
#include <QtCore/QDir>
#include <QtTest/QTest>

#include "core/dao.h"
#include "mx/file_fate.h"
#include <QtCore/QCborValue>
#include "engine_env.h"
#include "core/net_library.h"
#include "mxhash/ed2k.h"

using namespace mx;
using namespace mx::etest;

namespace {
constexpr qint64 P = hash::Ed2kHasher::PartSize;

DownloadRequest req(const QString &name, const QByteArray &data, const FileHashes &h, const QList<SearchSource> &src)
{
    DownloadRequest r;
    r.name = name;
    r.size = data.size();
    r.hashes = h;
    r.sources = src;
    return r;
}

// total bytes requested more than once across all sources
qint64 overlapBytes(const QList<SourceStats *> &srcs)
{
    QList<QPair<qint64, qint64>> all;
    for (SourceStats *s : srcs) all << s->requests;
    std::sort(all.begin(), all.end());
    qint64 over = 0, reach = -1;
    for (const auto &r : all) {
        const qint64 e = r.first + r.second;
        if (r.first < reach) over += qMin(reach, e) - r.first;
        reach = qMax(reach, e);
    }
    return over;
}

QList<SourceStats *> live(TestPlugin *p)
{
    QList<SourceStats *> l;
    for (const auto &s : p->stats) l << s.get();
    return l;
}
} // namespace

class TstEngine : public QObject {
    Q_OBJECT
private slots:
    void singleSource();
    void fiveSources();
    void slowSourceReplaced();
    void corruptWithPartHashes();
    void corruptWithoutFineHashes();
    void queuePauseResumeCancelPriority();
    void restartResumes();
    void partFolderAwayAtStart();   // [btaway-618]
    void partFolderOtherDriveAtStart();   // [btaway-618]
    void partDriveNotedAtFirstStart();    // [btaway-618]
    void partFolderAwayVerifyKeeps();     // [btaway-618] review
    void partGoneDuringVerifyKeeps();     // [btaway-618] round 3
    void partOnOtherDriveCheckedAgain();  // [btaway-618] round 3
    void partAwayDeleteWaitsForItsDrive_data();
    void partAwayDeleteWaitsForItsDrive();   // [btaway-618] round 3
    void heldDeleteSharedFolder_data();      // [btaway-618] review r3
    void heldDeleteSharedFolder();           // [btaway-618] review r3
    void partUnreadableUnitFetchedAgain();   // [btaway-618] review r3 (needs the seam MX_TEST_PART_READ_FAIL)
    void partUnreadableGoneKeeps();          // [btaway-618] review r3 (needs the seam MX_TEST_PART_READ_FAIL)
    void partOtherDriveDeleteTouchesNothing();   // [btaway-618] review
    void partTakenInAnotherFolder();         // [btaway-618] round 6: Change Destination on a held row
    void partTakenEmptyFolder();             // [btaway-618] round 6
    void partDeleteAfterTaken();             // [btaway-618] round 6
    void partMissingAmongOthersGoes();       // [i77b-618] r5 (the update test's s15)
    void partAllMissingWait_data();
    void partAllMissingWait();               // [i77b-618] r5
    void partSingleMissingByItsDrive_data();
    void partSingleMissingByItsDrive();      // [i77b-618] r5; [partfix-618] its noted drive tells gone from away
    void partOldRecordFolderMadeAgain();     // [i77b-618] r5: s15 as the engine sees it
    void partNotedNothingClaimedWaits();     // [i77b-618] r5
    void streamNotMadeThroughAwayFolder();   // [i77b-618] r5
    void finishedFileWaitsForIncoming_data();
    void finishedFileWaitsForIncoming();     // [i77b-618] r5
    void partIdentityOfAnotherKind_data();
    void partIdentityOfAnotherKind();        // [i77b-618] r5 (the review: "fsid:" noted, "uuid:" read)
    void killRestartLosesLittle();
    void unknownSizeHttp();
    void sequentialOnlySource();
    void misbehavingAndShortSources();
    void candidateConfirmed();
    void candidateRejected();
    void hashLinkMidDownload();
    void dedupeJoin();
    void collisionNamingAndLibrary();
    void collisionNamesWithPercent_data();   // [iss-13]
    void collisionNamesWithPercent();
    void diskErrorPauses();
    void partialSharing();
    void folderOffDownload();   // [net-611]
    void folderOffHashLinks();  // [net-611]
    void completionNotHashedTwice();
    void allSourcesFakeEndsInError();
    void unverifiedSourcesExplained();
    void statusTexts();
    // [engine-3] per-source hash sets + black box
    void sourceHashSetTrustedBlackBox();
    void sourceHashSetProvisionalCorrupt();
    void sourceHashSetProvisionalRefuted();
    void sourceHashSetWrongRootIgnored();
};

namespace {
struct SrcInfo { bool banned = false; int strikes = 0; qint64 verified = 0; };
SrcInfo srcInfo(const QVariantMap &dbg, const QString &needle)
{
    SrcInfo r;
    for (const QVariant &v : dbg.value(QStringLiteral("sources")).toList()) {
        const QVariantMap m = v.toMap();
        if (!m.value(QStringLiteral("key")).toString().contains(needle)) continue;
        r.banned = m.value(QStringLiteral("banned")).toBool();
        r.strikes = m.value(QStringLiteral("strikes")).toInt();
        r.verified = m.value(QStringLiteral("verified")).toLongLong();
    }
    return r;
}
} // namespace

void TstEngine::singleSource()
{
    Env env(QStringLiteral("single"));
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(3 * 1024 * 1024 + 17, 1);
    SourceConfig c;
    c.data = data;
    const SearchSource s = http->addSource(QStringLiteral("http://a/file.bin"), c);
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("file.bin"), data, hashesOf(data, 1), {s}));
    QVERIFY(!id.isEmpty());
    QVERIFY2(env.waitDone(id, 20000), qPrintable(env.info(id).statusText));
    const TransferInfo t = env.info(id);
    QCOMPARE(t.statusText, QStringLiteral("Complete"));
    QCOMPARE(t.done, t.size);
    QCOMPARE(readFile(t.savePath), data);
    QVERIFY(t.savePath.startsWith(env.root + QStringLiteral("/incoming/")));
    QCOMPARE(env.completed->size(), 1);
    QVERIFY(!QFile::exists(env.engine->incompleteDir() + QLatin1Char('/') + id + QStringLiteral(".part")));
    // ed2k + sha256 + tth computed at completion and kept in the identity
    QCOMPARE(t.hashes.ed2k.size(), 16);
    QCOMPARE(t.hashes.sha256.size(), 32);
}

void TstEngine::fiveSources()
{
    Env env(QStringLiteral("five"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(30 * 1000 * 1000 + 4321, 2);
    const FileHashes h = hashesOf(data, 2);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    QList<SearchSource> srcs;
    const int rates[5] = {4 << 20, 2 << 20, 1 << 20, 512 << 10, 0};
    for (int i = 0; i < 5; ++i) {
        SourceConfig c;
        c.data = data;
        c.bytesPerSec = rates[i];
        c.pref = 180 * 1024 * 2;
        c.maxPending = 1 + (i % 2);
        if (i == 4) c.avail = {{0, 15 * 1000 * 1000}};   // a partial source
        if (i == 3) c.avail = {{9 * 1000 * 1000, data.size()}};
        srcs << ed->addSource(QStringLiteral("ed2k://peer%1").arg(i), c, QStringLiteral("10.0.0.%1:4662").arg(i + 1));
    }
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("five.bin"), data, h, srcs));
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).sourcesActive >= 3; }, 10000), "sources did not start");
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QList<SourceStats *> l = live(ed);
    QVERIFY(l.size() >= 5);
    int contributing = 0;
    for (SourceStats *s : l) {
        if (s->served > 0) ++contributing;
        for (const auto &r : s->requests) {
            // availability respected
            bool inside = s->cfg.avail.isEmpty();
            for (const auto &a : s->cfg.avail) if (r.first >= a.first && r.first + r.second <= a.second) inside = true;
            QVERIFY2(inside, "request outside the source's availability");
            // never straddles an eD2k part
            QVERIFY(r.first / P == (r.first + r.second - 1) / P);
        }
    }
    QVERIFY(contributing >= 4);
    const qint64 over = overlapBytes(l);
    qInfo("double-assigned bytes: %lld of %lld (endgame only)", over, qint64(data.size()));
    // the endgame may ask for every request that is on its way a second time: the five sources hold
    // at most 1 + 2 + 1 + 2 + 1 = 7 requests of 360 KiB
    QVERIFY2(over <= data.size() * 3 / 100 + 7 * 360 * 1024, "chunks were double-assigned outside the endgame");
    const QVariantMap dbg = env.engine->debugInfo(id);
    QCOMPARE(dbg.value(QStringLiteral("scheme")).toInt(), 1);   // eD2k parts were used
}

void TstEngine::slowSourceReplaced()
{
    Env env(QStringLiteral("slow"));
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    // [safe-1] 12 MiB (was 6): the download outlasts the slow detection (slowForMs + slowHoldMs) even
    // on a fast run, so the slow source is always replaced, not just outrun (failed under load)
    const QByteArray data = randomBytes(12 * 1024 * 1024, 3);
    SourceConfig fast, slow;
    fast.data = slow.data = data;
    fast.bytesPerSec = 3 << 20;
    fast.maxPending = 1;
    slow.bytesPerSec = 1000;
    slow.maxPending = 1;
    const SearchSource sf = http->addSource(QStringLiteral("http://fast/x"), fast);
    const SearchSource ss = http->addSource(QStringLiteral("http://slow/x"), slow);
    env.engineUp();
    QElapsedTimer t;
    t.start();
    const QString id = env.engine->download(req(QStringLiteral("x.bin"), data, hashesOf(data, 1), {ss, sf}));
    // the limits are wide for a machine whose timers tick slowly (the test sources then serve at a
    // quarter of their nominal speed); left to the slow source its half would take hours
    QVERIFY2(env.waitDone(id, 90000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    SourceStats *slowSrc = http->source(QStringLiteral("http://slow/x"));
    QVERIFY(slowSrc);
    qInfo("done in %lld ms; slow source served %lld bytes, cancelled %d times", t.elapsed(), slowSrc->served, slowSrc->cancelCount);
    QVERIFY(slowSrc->cancelCount >= 1);
    QVERIFY(t.elapsed() < 60000);
}

void TstEngine::corruptWithPartHashes()
{
    Env env(QStringLiteral("corrupt-parts"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(25 * 1000 * 1000, 4);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig good, bad;
    good.data = bad.data = data;
    good.bytesPerSec = 3 << 20;
    bad.bytesPerSec = 8 << 20;
    // inside part 1 only, and all of it: whichever requests of part 1 the bad source gets (the two share the part
    // request by request, in an order that depends on the timing), what it sends there is wrong
    bad.corrupt = {{P + 1000, 2 * P - 1000}};
    const SearchSource sg = ed->addSource(QStringLiteral("ed2k://good"), good, QStringLiteral("1.1.1.1:4662"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://bad"), bad, QStringLiteral("2.2.2.2:4662"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("p.bin"), data, hashesOf(data, 2), {sg, sb}));
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    qint64 total = 0;
    for (SourceStats *s : live(ed)) total += s->served;
    const QVariantMap dbg = env.engine->debugInfo(id);
    qInfo("served %lld bytes for a %lld-byte file; banned=%d", total, qint64(data.size()), dbg.value(QStringLiteral("banned")).toInt());
    bool badBanned = false, goodBanned = false;
    for (const QVariant &v : dbg.value(QStringLiteral("sources")).toList()) {
        const QVariantMap m = v.toMap();
        if (m.value(QStringLiteral("key")).toString().contains(QLatin1String("2.2.2.2"))) badBanned = m.value(QStringLiteral("banned")).toBool();
        if (m.value(QStringLiteral("key")).toString().contains(QLatin1String("1.1.1.1"))) goodBanned = m.value(QStringLiteral("banned")).toBool();
    }
    QVERIFY(badBanned);
    QVERIFY(!goodBanned);
    // only the bad part (at most twice) was fetched again, never the whole file
    QVERIFY2(total <= data.size() + 3 * P, "more than the bad part was re-downloaded");
}

void TstEngine::corruptWithoutFineHashes()
{
    Env env(QStringLiteral("corrupt-whole"));
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(4 * 1024 * 1024 + 99, 5);
    SourceConfig good, bad;
    good.data = bad.data = data;
    good.bytesPerSec = 2 << 20;
    bad.bytesPerSec = 4 << 20;
    bad.corrupt = {{1000, 1001}};
    bad.avail = {};
    const SearchSource sg = http->addSource(QStringLiteral("http://good/f"), good);
    const SearchSource sb = http->addSource(QStringLiteral("http://bad/f"), bad);
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("w.bin"), data, hashesOf(data, 1 | 4), {sb, sg}));
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    qInfo("whole-file failures: %d, single-source mode: %d", dbg.value(QStringLiteral("wholeFileFailures")).toInt(),
          dbg.value(QStringLiteral("singleSource")).toBool());
    QVERIFY(dbg.value(QStringLiteral("wholeFileFailures")).toInt() >= 1);
    QVERIFY(dbg.value(QStringLiteral("singleSource")).toBool());
}

void TstEngine::queuePauseResumeCancelPriority()
{
    Env env(QStringLiteral("queue"));
    env.settings.setValue(QString(keys::transfers::MaxDownloads), 1);
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    QList<QByteArray> datas;
    QStringList ids;
    env.engineUp();
    for (int i = 0; i < 3; ++i) {
        datas << randomBytes(2 * 1024 * 1024, 10 + i);
        SourceConfig c;
        c.data = datas.last();
        c.bytesPerSec = 256 * 1024;
        const SearchSource s = http->addSource(QStringLiteral("http://q/%1").arg(i), c);
        ids << env.engine->download(req(QStringLiteral("q%1.bin").arg(i), datas.last(), hashesOf(datas.last(), 1), {s}));
    }
    QTRY_VERIFY_WITH_TIMEOUT(env.info(ids[0]).state != TransferState::Queued, 3000);
    QCOMPARE(env.info(ids[1]).statusText, QStringLiteral("Locally Queued"));
    QCOMPARE(env.info(ids[2]).state, TransferState::Queued);
    // priority: the third jumps the queue and takes the only slot
    env.engine->setPriority(ids[2], 1);
    QTRY_VERIFY_WITH_TIMEOUT(env.info(ids[2]).state != TransferState::Queued, 3000);
    QTRY_COMPARE_WITH_TIMEOUT(env.info(ids[0]).state, TransferState::Queued, 3000);
    // pause the running one → the next in order runs
    env.engine->pause(ids[2]);
    QCOMPARE(env.info(ids[2]).state, TransferState::Paused);
    QTRY_VERIFY_WITH_TIMEOUT(env.info(ids[0]).state != TransferState::Queued, 3000);
    // pauseAll / resumeAll
    env.engine->pauseAll();
    for (const QString &id : ids) QCOMPARE(env.info(id).state, TransferState::Paused);
    env.engine->resumeAll();
    QTRY_VERIFY_WITH_TIMEOUT(env.info(ids[2]).state != TransferState::Paused, 3000);
    // cancel with data → part file gone, row removed
    QSignalSpy removed(env.engine.get(), &TransferService::transferRemoved);
    QTRY_VERIFY_WITH_TIMEOUT(env.info(ids[2]).done > 0 || QFile::exists(env.engine->incompleteDir() + QLatin1Char('/') + ids[2] + QStringLiteral(".part")), 5000);
    env.engine->cancel(ids[2], true);
    QCOMPARE(removed.size(), 1);
    QVERIFY(env.engine->transfer(ids[2]).id.isEmpty());
    // [rare-604] the part file is deleted on a thread (del-1): wait for it to go, with a limit that fails
    const QString cancelledPart = env.engine->incompleteDir() + QLatin1Char('/') + ids[2] + QStringLiteral(".part");
    QVERIFY2(QTest::qWaitFor([&] { return !QFile::exists(cancelledPart); }, 10000), "the part file of the cancelled download stayed");
    // the rest completes one after the other; clearCompleted removes the rows, keeps the files
    QVERIFY(env.waitDone(ids[0], 30000));
    QVERIFY(env.waitDone(ids[1], 30000));
    const QString p0 = env.info(ids[0]).savePath;
    env.engine->clearCompleted();
    QVERIFY(env.engine->downloads().isEmpty());
    QCOMPARE(readFile(p0), datas[0]);
}

void TstEngine::restartResumes()
{
    Env env(QStringLiteral("restart"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 12345, 6);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://r"), c, QStringLiteral("3.3.3.3:4662"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("r.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= 2 * P; }, 20000));
    const qint64 verifiedBefore = env.info(id).done;
    env.engineDown(true);
    // second session: everything verified must not be requested again
    const int before = ed->stats.size();
    env.engineUp();
    QCOMPARE(env.engine->downloads().size(), 1);
    QVERIFY(env.info(id).done >= verifiedBefore);
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    for (int i = before; i < ed->stats.size(); ++i) {
        for (const auto &r : ed->stats[i]->requests)
            QVERIFY2(r.first >= verifiedBefore / P * P || r.first + r.second <= 0, "verified data was requested again");
    }
    // paused stays paused across a restart
    const QByteArray d2 = randomBytes(1 << 20, 7);
    SourceConfig c2;
    c2.data = d2;
    const SearchSource s2 = ed->addSource(QStringLiteral("ed2k://r2"), c2, QStringLiteral("4.4.4.4:4662"));
    DownloadRequest r2 = req(QStringLiteral("r2.bin"), d2, hashesOf(d2, 2), {s2});
    r2.startPaused = true;
    const QString id2 = env.engine->download(r2);
    env.engineDown(true);
    env.engineUp();
    QCOMPARE(env.info(id2).state, TransferState::Paused);
    QCOMPARE(env.info(id).state, TransferState::Completed);
}

// [btaway-618] the folder of the partial files is away at a start (a drive not mounted): the download waits for it, makes
// nothing at that place and keeps what it had; back, it goes on without fetching again what it had
void TstEngine::partFolderAwayAtStart()
{
    Env env(QStringLiteral("part-away"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 12345, 16);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://away"), c, QStringLiteral("3.3.3.5:4662"));
    env.engineUp();
    const QString inc = env.engine->incompleteDir();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S01E05.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= 2 * P; }, 20000));
    env.engineDown(true);
    const QString away = env.root + QStringLiteral("/incomplete-away");
    QVERIFY(QDir().rename(inc, away));
    const int before = ed->stats.size();
    env.engineUp();
    QCOMPARE(env.engine->downloads().size(), 1);
    const qint64 had = env.info(id).done;
    QVERIFY(had >= 2 * P);
    QTest::qWait(3000);
    qInfo("while away: %s, done %lld", qPrintable(QString(env.info(id).statusText)), env.info(id).done);
    QVERIFY2(!QFileInfo::exists(inc), "the folder of the partial files was made again at its place");
    QVERIFY2(QString(env.info(id).statusText).contains(QStringLiteral("Waiting for its folder")), qPrintable(QString(env.info(id).statusText)));
    QVERIFY2(env.info(id).done >= had, "what it had was dropped while its folder is away");
    QVERIFY(QDir().rename(away, inc));
    QVERIFY2(env.waitDone(id, 40000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    for (int i = before; i < ed->stats.size(); ++i)
        for (const auto &r : ed->stats[i]->requests)
            QVERIFY2(r.first >= had / P * P || r.first + r.second <= 0, "what it had was requested again");
}

namespace {
// [btaway-618] the engine state of a stored download, read and written while the engine is down
QVariantMap storedState(Database *db, const QString &id)
{
    for (const DownloadRecord &r : DownloadsDao(db).all())
        if (r.id == id) return QCborValue::fromCbor(r.engineState).toVariant().toMap();
    return {};
}
bool writeState(Database *db, const QString &id, const QVariantMap &m)
{
    DownloadsDao dao(db);
    for (DownloadRecord r : dao.all()) {
        if (r.id != id) continue;
        r.engineState = QCborValue::fromVariant(m).toCbor();
        return dao.upsert(r);
    }
    return false;
}
} // namespace

// [btaway-618] the folder of the partial files is there at a start but on another drive than the one its data was
// written on, without its file (the mount point of a drive not mounted, as the delete rules' rows model another drive
// in its place: the drive noted is not the one there now): it waits as for a folder not there, makes nothing there and
// keeps what it had; with its file back (the drive mounted) it goes on without fetching again what it had
void TstEngine::partFolderOtherDriveAtStart()
{
    Env env(QStringLiteral("part-other-drive"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 12345, 17);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://other"), c, QStringLiteral("3.3.3.6:4662"));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S01E06.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= 2 * P; }, 20000));
    env.engineDown(true);
    QVariantMap st = storedState(env.db.get(), id);
    qInfo() << "noted:" << st.value(QStringLiteral("partDrive")) << st.value(QStringLiteral("partDriveOf"));
    QCOMPARE(st.value(QStringLiteral("partDriveOf")).toString(), inc);
    QCOMPARE(st.value(QStringLiteral("partDrive")).toString(), mx::storageRootOf(inc + QStringLiteral("/.")));
    // the drive taken out: its mount point stays, empty; the drive noted is one mounted at that folder
    const QString away = env.root + QStringLiteral("/incomplete-drive");
    QVERIFY(QDir().rename(inc, away));
    QVERIFY(QDir().mkpath(inc));
    st.insert(QStringLiteral("partDrive"), inc + QStringLiteral("|uuid:0C7A-B618"));
    QVERIFY(writeState(env.db.get(), id, st));
    const int before = ed->stats.size();
    env.engineUp();
    const qint64 had = env.info(id).done;
    QVERIFY(had >= 2 * P);
    QTest::qWait(3000);
    qInfo("on the other drive: %s, done %lld", qPrintable(QString(env.info(id).statusText)), env.info(id).done);
    QVERIFY2(QDir(inc).isEmpty(), "a partial file was made on the other drive");
    QVERIFY2(QString(env.info(id).statusText).contains(QStringLiteral("Waiting for its folder")), qPrintable(QString(env.info(id).statusText)));
    QVERIFY2(env.info(id).done >= had, "what it had was dropped while its drive is away");
    QVERIFY(QDir().rmdir(inc));
    QVERIFY(QDir().rename(away, inc));   // its file at that path, still on another drive than the noted one
    // [btaway-618] round 6 (the stricter rule): the drive noted is away: it stays held, also with its file at that path
    const QString part = QDir(inc).filePath(QFileInfo(st.value(QStringLiteral("partPath")).toString()).fileName());
    const QByteArray was = readFile(part);
    QTest::qWait(12000);   // more than a look of its folder
    QVERIFY2(QString(env.info(id).statusText).contains(QStringLiteral("Waiting for its folder")), qPrintable(QString(env.info(id).statusText)));
    QCOMPARE(readFile(part), was);
    QVERIFY(env.info(id).waitingFolder == inc);
    // the way out: Change Destination to that very folder ("the files are here now"): what it had is checked, not fetched
    QVERIFY(env.engine->setDownloadTarget(id, inc));
    QVERIFY2(env.waitDone(id, 40000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    for (int i = before; i < ed->stats.size(); ++i)
        for (const auto &r : ed->stats[i]->requests)
            QVERIFY2(r.first >= had / P * P || r.first + r.second <= 0, "what it had was requested again");
}

// [btaway-618] a download of 6.17 (no drive noted): the first start that finds its partial file there notes its drive
void TstEngine::partDriveNotedAtFirstStart()
{
    Env env(QStringLiteral("part-drive-note"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 18);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://note"), c, QStringLiteral("3.3.3.7:4662"));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S01E07.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= P; }, 20000));
    env.engineDown(true);
    QVariantMap st = storedState(env.db.get(), id);
    st.remove(QStringLiteral("partDrive"));
    st.remove(QStringLiteral("partDriveOf"));
    QVERIFY(writeState(env.db.get(), id, st));
    env.engineUp();
    env.engine->pause(id);
    QTest::qWait(1500);
    env.engineDown(true);
    st = storedState(env.db.get(), id);
    QCOMPARE(st.value(QStringLiteral("partDriveOf")).toString(), inc);
    QCOMPARE(st.value(QStringLiteral("partDrive")).toString(), mx::storageRootOf(inc + QStringLiteral("/.")));
}

// [btaway-618] review: Verify File on a download that waits for its folder (the user tries to get it going): its folder
// cannot be read, so nothing is judged; what it had stays claimed and is not fetched again when the folder is back
void TstEngine::partFolderAwayVerifyKeeps()
{
    Env env(QStringLiteral("part-away-verify"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 12345, 19);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://awayv"), c, QStringLiteral("3.3.3.8:4662"));
    env.engineUp();
    const QString inc = env.engine->incompleteDir();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S01E09.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= 2 * P; }, 20000));
    env.engineDown(true);
    const QString away = env.root + QStringLiteral("/incomplete-away");
    QVERIFY(QDir().rename(inc, away));
    const int before = ed->stats.size();
    env.engineUp();
    const qint64 had = env.info(id).done;
    QVERIFY(had >= 2 * P);
    QVERIFY(QTest::qWaitFor([&] { return QString(env.info(id).statusText).contains(QStringLiteral("Waiting for its folder")); }, 5000));
    env.engine->verifyDownload(id);
    QTest::qWait(3000);
    qInfo("after Verify while away: %s, done %lld (had %lld)", qPrintable(QString(env.info(id).statusText)), env.info(id).done, had);
    QVERIFY2(!QFileInfo::exists(inc), "the folder of the partial files was made again at its place");
    // review finding (fixed in round 3): Verify File read the part file that is away and dropped every claim
    QVERIFY2(env.info(id).done >= had, "Verify File dropped what it had while its folder is away");
    QVERIFY(QDir().rename(away, inc));
    QVERIFY2(env.waitDone(id, 40000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    for (int i = before; i < ed->stats.size(); ++i)
        for (const auto &r : ed->stats[i]->requests)
            QVERIFY2(r.first >= had / P * P || r.first + r.second <= 0, "what it had was requested again");
}

// [btaway-618] round 3 (review): Remove with Delete Files of a download that waits because the drive of its folder is away:
// nothing is deleted now and the user is told so (the text of a delete whose drive is away); the delete waits written down
// as one of the last session does, and the next start with the drive there deletes the part file. "same session": the
// drive is back before that start; "over a restart": a start with the drive still away keeps it waiting. (A drive away
// is a folder whose parent cannot be looked into here: mx::fileFate tells "away", not "deleted"). Round 4: "through a
// link": its folder is reached through a link to the drive (dangling while the drive is away): the delete notes the place
// the link points to and is carried out at the next start; "expired": the delete is older than 7 days at that start: it
// is dropped, the part file stays, not shared, and the user is told where it is
void TstEngine::partAwayDeleteWaitsForItsDrive_data()
{
    QTest::addColumn<QString>("mode");
    QTest::newRow("same session") << QStringLiteral("same");
    QTest::newRow("over a restart") << QStringLiteral("restart");
    QTest::newRow("through a link") << QStringLiteral("link");
    QTest::newRow("expired") << QStringLiteral("expired");
}

void TstEngine::partAwayDeleteWaitsForItsDrive()
{
#ifdef Q_OS_WIN
    QSKIP("a folder that cannot be looked into is made with POSIX permissions");
#else
    QFETCH(QString, mode);
    const bool overRestart = mode == QLatin1String("restart");
    Env env(QStringLiteral("part-away-del-") + mode);
    const QString mnt = env.root + QStringLiteral("/mnt");
    const QString drive = mnt + QStringLiteral("/drive");
    const QString reach = mode == QLatin1String("link") ? env.root + QStringLiteral("/link") : drive;   // the way to the drive
    if (mode == QLatin1String("link")) {
        QVERIFY(QDir().mkpath(drive));
        QVERIFY(QFile::link(drive, reach));
    }
    env.settings.setValue(QString(keys::transfers::IncompleteDir), reach + QStringLiteral("/incomplete"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 23);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://awaydel"), c, QStringLiteral("3.3.3.11:4662"));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    QCOMPARE(inc, reach + QStringLiteral("/incomplete"));
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S01E14.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= 2 * P; }, 20000));
    env.engineDown(true);
    const QVariantMap st = storedState(env.db.get(), id);
    QVERIFY2(!st.value(QStringLiteral("partDrive")).toString().isEmpty(), "no drive noted");
    const QString partName = QFileInfo(st.value(QStringLiteral("partPath")).toString()).fileName();
    const QString away = env.root + QStringLiteral("/drive-away");
    const QString partAway = away + QStringLiteral("/incomplete/") + partName;
    const QString part = inc + QLatin1Char('/') + partName;
    auto driveAway = [&] {
        QVERIFY(QDir().rename(drive, away));
        QVERIFY(QFile::setPermissions(mnt, QFileDevice::WriteOwner | QFileDevice::ExeOwner));   // cannot be looked into
    };
    auto driveBack = [&] {
        QVERIFY(QFile::setPermissions(mnt, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(QDir().rename(away, drive));
    };
    const auto restore = qScopeGuard([&] { QFile::setPermissions(mnt, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner); });
    QVERIFY(QFileInfo::exists(part));
    driveAway();
    QVERIFY(QFileInfo::exists(partAway));
    env.engineUp();
    QVERIFY(QTest::qWaitFor([&] { return QString(env.info(id).statusText).contains(QStringLiteral("Waiting for its folder")); }, 5000));
    QSignalSpy told(env.engine.get(), &TransferService::downloadFilesDeleted);
    env.engine->removeDownload(id, FileRemoval::Delete);
    QVERIFY(QTest::qWaitFor([&] { return !told.isEmpty(); }, 10000));
    QVERIFY(told.first().at(3).toStringList().isEmpty());
    const QString why = told.first().at(5).toStringList().join(QLatin1Char('\n'));
    qInfo("told: %s", qPrintable(why));
    QVERIFY2(why.contains(QStringLiteral("its drive is not connected")), qPrintable(why));
    QVERIFY2(why.startsWith(QStringLiteral("\"Sample Show S01E14.bin\" was not deleted")), qPrintable(why));   // its name, not its folder
    QVERIFY(QString::fromUtf8(readFile(env.root + QStringLiteral("/pending-deletes.json"))).contains(id));
    if (mode == QLatin1String("expired")) {   // written 8 days ago
        env.engineDown(true);
        const QString journal = env.root + QStringLiteral("/pending-deletes.json");
        QVariantMap doc = QJsonDocument::fromJson(readFile(journal)).toVariant().toMap();
        QVariantList l = doc.value(QStringLiteral("deletes")).toList();
        QCOMPARE(l.size(), 1);
        QVariantMap e = l.first().toMap();
        const qint64 old = QDateTime::currentMSecsSinceEpoch() - 8LL * 24 * 3600 * 1000;
        e.insert(QStringLiteral("at"), old);
        e.insert(QStringLiteral("bornBy"), old);
        l[0] = e;
        doc.insert(QStringLiteral("deletes"), l);
        QFile f(journal);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument::fromVariant(doc).toJson(QJsonDocument::Compact));
        f.close();
        driveBack();
        env.engineUp();
        QSignalSpy left(env.engine.get(), &TransferService::downloadFilesLeft);
        QVERIFY2(QTest::qWaitFor([&] { return !left.isEmpty(); }, 10000), "the user was not told where its files stay");
        qInfo("left: %s: %s", qPrintable(left.first().at(2).toStringList().join(QLatin1Char('|'))), qPrintable(left.first().at(3).toString()));
        QCOMPARE(left.first().at(2).toStringList(), QStringList{inc});
        QVERIFY(QFileInfo::exists(part));
        // [mac-618] no wait: the user is told once the note is on the disk (keepUnproven, afterLists), so it is there now.
        // The looks at the file at this start (its samples, its drive) save the list again, and each save renames the list
        // to .old before the new one is in place: for the length of a sync there is only .old, which has the note too and
        // which a start would read then. So: the list, or .old while it is replaced (the list again: replaced meanwhile).
        // QTRY_VERIFY on the list alone was red whatever its timeout: it evaluates its expression again after its wait, and
        // a list seen at the first look and away at the next counted as a timeout, with no wait at all ("10050 ms would
        // have been sufficient", or no hint)
        const QString list = env.root + QStringLiteral("/withheld-files.json");
        QByteArray noted = readFile(list);
        if (noted.isEmpty()) noted = readFile(list + QStringLiteral(".old"));
        if (noted.isEmpty()) noted = readFile(list);
        QVERIFY2(noted.contains(partName.toUtf8()), qPrintable(QStringLiteral("told, and not noted as withheld: ") + QString::fromUtf8(noted)));
        env.engineDown(true);   // every save is on the disk: the list itself has it, and the part file is still there
        const QByteArray atEnd = readFile(list);
        QVERIFY2(atEnd.contains(partName.toUtf8()), qPrintable(QStringLiteral("not in the list after the end: ") + QString::fromUtf8(atEnd)));
        QVERIFY(QFileInfo::exists(part));
        return;
    }
    if (overRestart) {
        env.engineDown(true);
        env.engineUp();   // the drive is still away: it waits
        QTest::qWait(3000);
        QVERIFY2(QFileInfo::exists(partAway), "deleted while its drive was away");
        QVERIFY(QString::fromUtf8(readFile(env.root + QStringLiteral("/pending-deletes.json"))).contains(id));
    }
    driveBack();
    QTest::qWait(2000);
    QVERIFY2(QFileInfo::exists(part), "deleted in this session (a waiting delete is carried out at a start)");
    env.engineDown(true);
    env.engineUp();
    QVERIFY2(QTest::qWaitFor([&] { return !QFileInfo::exists(part); }, 15000), "the part file stayed once its drive was back");
    QTRY_VERIFY_WITH_TIMEOUT(!QString::fromUtf8(readFile(env.root + QStringLiteral("/pending-deletes.json"))).contains(id), 10000);
    env.engineDown(true);
#endif
}

// [btaway-618] review r3: Remove with Delete Files of one of two downloads whose part files share a folder on a drive that
// is away; the user's own file is in that folder too. The delete waits; at the next start with the drive there:
//   "carried out": only the deleted download's part file goes; the other download's part file and the user's file stay,
//      and the other download completes;
//   "expired": the delete is older than 7 days by then: nothing is deleted (its part file stays);
//   "no identity": the drive was noted without an identity (a share, FUSE) and the drive back has one (the row cannot
//      take the identity away from the drive there): nothing is deleted, the delete keeps waiting. (Both without one: a
//      later start keeps its files as unproven and tells the user, runDispose job.resumed: read, not run)
void TstEngine::heldDeleteSharedFolder_data()
{
    QTest::addColumn<QString>("mode");
    QTest::newRow("carried out") << QStringLiteral("carried out");
    QTest::newRow("expired") << QStringLiteral("expired");
    QTest::newRow("no identity") << QStringLiteral("no identity");
}

void TstEngine::heldDeleteSharedFolder()
{
#ifdef Q_OS_WIN
    QSKIP("a folder that cannot be looked into is made with POSIX permissions");
#else
    QFETCH(QString, mode);
    Env env(QStringLiteral("held-del-shared-") + QString(mode).replace(QLatin1Char(' '), QLatin1Char('-')));
    const QString mnt = env.root + QStringLiteral("/mnt");
    const QString drive = mnt + QStringLiteral("/drive");
    env.settings.setValue(QString(keys::transfers::IncompleteDir), drive + QStringLiteral("/incomplete"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray dataA = randomBytes(3 * P + 4321, 31), dataB = randomBytes(3 * P + 1234, 32);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(dataA)) << qMakePair(P, ed2kParts(dataB));
    SourceConfig ca, cb;
    ca.data = dataA;
    cb.data = dataB;
    ca.bytesPerSec = cb.bytesPerSec = 8 << 20;
    ca.pref = cb.pref = 512 * 1024;
    const SearchSource sa = ed->addSource(QStringLiteral("ed2k://shareda"), ca, QStringLiteral("3.3.3.21:4662"));
    const SearchSource sb = ed->addSource(QStringLiteral("ed2k://sharedb"), cb, QStringLiteral("3.3.3.22:4662"));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    const QString a = env.engine->download(req(QStringLiteral("Sample Show S02E01.bin"), dataA, hashesOf(dataA, 2), {sa}));
    const QString b = env.engine->download(req(QStringLiteral("Sample Show S02E02.bin"), dataB, hashesOf(dataB, 2), {sb}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(a).done >= 2 * P && env.info(b).done >= 2 * P; }, 30000));
    env.engine->pause(b);   // b stays partial
    QTest::qWait(500);
    env.engineDown(true);
    QVariantMap sta = storedState(env.db.get(), a);
    const QVariantMap stb = storedState(env.db.get(), b);
    QVERIFY2(!sta.value(QStringLiteral("partDrive")).toString().isEmpty(), "no drive noted");
    if (mode == QLatin1String("no identity")) {
        sta.insert(QStringLiteral("partDrive"), mx::normalizedRoot(sta.value(QStringLiteral("partDrive")).toString()));
        QVERIFY(writeState(env.db.get(), a, sta));
    }
    const QString partA = inc + QLatin1Char('/') + QFileInfo(sta.value(QStringLiteral("partPath")).toString()).fileName();
    const QString partB = inc + QLatin1Char('/') + QFileInfo(stb.value(QStringLiteral("partPath")).toString()).fileName();
    const QString users = inc + QStringLiteral("/my notes.txt");
    {
        QFile f(users);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("the user's own");
    }
    const QByteArray bHad = readFile(partB);
    QVERIFY(QFileInfo::exists(partA) && !bHad.isEmpty());
    const QString away = env.root + QStringLiteral("/drive-away");
    const auto restore = qScopeGuard([&] { QFile::setPermissions(mnt, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner); });
    QVERIFY(QDir().rename(drive, away));
    QVERIFY(QFile::setPermissions(mnt, QFileDevice::WriteOwner | QFileDevice::ExeOwner));   // cannot be looked into
    env.engineUp();
    QVERIFY(QTest::qWaitFor([&] { return QString(env.info(a).statusText).contains(QStringLiteral("Waiting for its folder")); }, 5000));
    QSignalSpy told(env.engine.get(), &TransferService::downloadFilesDeleted);
    env.engine->removeDownload(a, FileRemoval::Delete);
    QVERIFY(QTest::qWaitFor([&] { return !told.isEmpty(); }, 10000));
    QVERIFY(told.first().at(3).toStringList().isEmpty());
    env.engineDown(true);
    const QString pd = env.root + QStringLiteral("/pending-deletes.json");
    QVERIFY(QString::fromUtf8(readFile(pd)).contains(a));
    if (mode == QLatin1String("expired")) {   // the delete written 8 days ago
        QVariantMap doc = QJsonDocument::fromJson(readFile(pd)).toVariant().toMap();
        QVariantList l = doc.value(QStringLiteral("deletes")).toList();
        for (QVariant &v : l) {
            QVariantMap m = v.toMap();
            if (m.value(QStringLiteral("id")).toString() == a) m.insert(QStringLiteral("at"), QDateTime::currentMSecsSinceEpoch() - 8LL * 24 * 3600 * 1000);
            v = m;
        }
        doc.insert(QStringLiteral("deletes"), l);
        QFile f(pd);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument::fromVariant(doc).toJson(QJsonDocument::Compact));
    }
    QVERIFY(QFile::setPermissions(mnt, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    QVERIFY(QDir().rename(away, drive));
    env.engineUp();
    QSignalSpy leftSpy(env.engine.get(), &TransferService::downloadFilesLeft);
    if (mode == QLatin1String("no identity")) QTest::qWait(4000);   // it waits (the drive there has an identity, the noted none)
    else QTRY_VERIFY_WITH_TIMEOUT(!QString::fromUtf8(readFile(pd)).contains(a), 15000);
    QTest::qWait(1500);
    qInfo("%s: part file of the deleted one there %d, the other's %d, the user's file %d; told left %d",
          qPrintable(mode), int(QFileInfo::exists(partA)), int(QFileInfo::exists(partB)), int(QFileInfo::exists(users)), int(leftSpy.size()));
    QVERIFY2(QFileInfo::exists(users), "the user's file in that folder was deleted");
    QVERIFY2(QFileInfo::exists(partB), "the other download's part file was deleted");
    if (mode == QLatin1String("carried out")) QVERIFY2(!QFileInfo::exists(partA), "the deleted download's part file stayed");
    else QVERIFY2(QFileInfo::exists(partA), "deleted although the delete expired or its drive cannot be told");
    env.engine->resume(b);
    QVERIFY2(env.waitDone(b, 40000), qPrintable(env.info(b).statusText));
    QCOMPARE(readFile(env.info(b).savePath), dataB);
    env.engineDown(true);
#endif
}

// [btaway-618] round 3 (review): the part file is there, on another drive than the one its data was written on (a copy on
// another disk at the same place, a drive mounted over the noted one): its verified marks go, every unit is hashed again
// before it counts; a unit that differs (here one byte of a verified part) is fetched again; the drive there is noted
void TstEngine::partOnOtherDriveCheckedAgain()
{
    Env env(QStringLiteral("part-other-again"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 555, 22);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://again"), c, QStringLiteral("3.3.3.10:4662"));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S01E13.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= 2 * P; }, 20000));
    env.engine->pause(id);
    QTest::qWait(500);
    env.engineDown(true);
    QVariantMap st = storedState(env.db.get(), id);
    const QString part = QDir(inc).filePath(QFileInfo(st.value(QStringLiteral("partPath")).toString()).fileName());
    QVERIFY2(QFileInfo(part).size() >= 2 * P, qPrintable(part));
    {   // the copy on the other drive differs in one byte of the first part
        QFile f(part);
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(1000));
        const char x = char(data.at(1000) ^ 0x5a);
        QVERIFY(f.write(&x, 1) == 1);
    }
    const QString root = mx::storageRootOf(inc + QStringLiteral("/."));
    // [winrows-618] another drive: the kind of identity this system reads ("guid:" on Windows) with another value; one of
    // another kind cannot be told from the drive there, and its file is opened (partIdentityOfAnotherKind)
    const QString ident = mx::volumeIdentityOf(root);
    if (ident.isEmpty()) QSKIP("the drive of the test folder has no identity here");
    st.insert(QStringLiteral("partDrive"), mx::normalizedRoot(root) + QLatin1Char('|') + ident.left(ident.indexOf(QLatin1Char(':')) + 1)
                                               + QStringLiteral("0C7A-C0FE"));
    QVERIFY(writeState(env.db.get(), id, st));
    const int before = ed->stats.size();
    env.engineUp();
    // [btaway-618] round 6 (the stricter rule): its noted drive is away: held, though its file is at that path; Change
    // Destination to the same folder takes it there and checks again what it had
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).waitingFolder == inc; }, 5000));   // (paused: its status says so)
    QVERIFY(env.engine->setDownloadTarget(id, inc));
    env.engine->resume(id);
    QVERIFY2(env.waitDone(id, 40000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    bool refetched = false;
    for (int i = before; i < ed->stats.size(); ++i)
        for (const auto &r : ed->stats[i]->requests)
            refetched = refetched || (r.first <= 1000 && r.first + r.second > 1000);
    QVERIFY2(refetched, "the part that differs on the other drive was not fetched again");
}

namespace {
// [btaway-618] round 6: a part-file download with two of its parts, running, the engine down; its folder taken away (a
// drive not connected) to `away`; the engine up again: it waits for its folder
struct HeldPart {
    QString id, inc, partName;
    qint64 had = 0;
    int before = 0;
};
} // namespace

static bool heldPart(Env &env, TestPlugin *ed, const QByteArray &data, const QString &name, const QString &away, HeldPart &h)
{
    env.engineUp();
    h.inc = QDir::cleanPath(env.engine->incompleteDir());
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://") + name, c, QStringLiteral("3.3.3.40:4662"));
    h.id = env.engine->download(req(name, data, hashesOf(data, 2), {s}));
    if (!QTest::qWaitFor([&] { return env.info(h.id).done >= 2 * P; }, 20000)) {
        qWarning("not downloaded: %lld, %s", env.info(h.id).done, qPrintable(QString(env.info(h.id).statusText)));
        return false;
    }
    env.engineDown(true);   // running: the next start opens its part file (a paused one is opened when it runs again)
    h.partName = QFileInfo(storedState(env.db.get(), h.id).value(QStringLiteral("partPath")).toString()).fileName();
    if (!QDir().rename(h.inc, away)) return false;
    h.before = ed->stats.size();
    env.engineUp();
    h.had = env.info(h.id).done;
    const bool held = QTest::qWaitFor([&] { return env.info(h.id).waitingFolder == h.inc
                                                   && QString(env.info(h.id).statusText).contains(QStringLiteral("Waiting for its folder")); }, 5000);
    if (!held) qWarning("not held: \"%s\" (%s), %s", qPrintable(env.info(h.id).waitingFolder), qPrintable(h.inc), qPrintable(QString(env.info(h.id).statusText)));
    return held;
}

// [btaway-618] round 6: "the files are here now" for a part-file download: its drive away, the user copied its folder to
// another place and chooses it with Change Destination. Its part file is looked for there under its own name, opened
// there, what it had is checked again (not fetched), the finished file goes where it went ([i77b-618] r5); the folder of before, back later
// with a file at the part file's name, is never touched
void TstEngine::partTakenInAnotherFolder()
{
    Env env(QStringLiteral("part-taken"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 2468, 30);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    const QString now = env.root + QStringLiteral("/copied");
    HeldPart h;
    QVERIFY(heldPart(env, ed, data, QStringLiteral("Sample Show S01E30.bin"), now, h));
    QVERIFY(h.had >= 2 * P);
    {   // the copy differs in one byte of its second part: what it had is checked again there, that part fetched again
        QFile f(QDir(now).filePath(h.partName));
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(P + 1000));
        const char x = char(data.at(P + 1000) ^ 0x5a);
        QVERIFY(f.write(&x, 1) == 1);
    }
    QVERIFY(env.engine->setDownloadTarget(h.id, now));
    QTRY_VERIFY_WITH_TIMEOUT(env.info(h.id).waitingFolder.isEmpty(), 5000);
    // the folder of before comes back with a file at the part file's name (the user's): never touched
    QVERIFY(QDir().mkpath(h.inc));
    {
        QFile u(QDir(h.inc).filePath(h.partName));
        QVERIFY(u.open(QIODevice::WriteOnly) && u.write(QByteArray(1000, 'u')) == 1000);
    }
    QVERIFY2(env.waitDone(h.id, 40000), qPrintable(env.info(h.id).statusText));
    // [i77b-618] r5 (the review's decision): the take changes where the part file is, not where the finished file goes
    const QString incoming = QDir::cleanPath(env.engine->incomingDir());
    QVERIFY2(env.info(h.id).savePath.startsWith(incoming + QLatin1Char('/')), qPrintable(env.info(h.id).savePath));
    QCOMPARE(readFile(env.info(h.id).savePath), data);
    bool second = false;
    for (int i = h.before; i < ed->stats.size(); ++i)
        for (const auto &r : ed->stats[i]->requests) {
            QVERIFY2(r.first >= P, "its first part, as it was, was requested again");
            second = second || (r.first <= P + 1000 && r.first + r.second > P + 1000);
        }
    QVERIFY2(second, "the part that differs in the copy was not checked again (taken on trust)");
    QCOMPARE(readFile(QDir(h.inc).filePath(h.partName)), QByteArray(1000, 'u'));
}

// [btaway-618] round 6: Change Destination of a held part-file download to an empty folder: it starts there from nothing
// (what the record claimed is not taken on trust); the finished file goes where it went ([i77b-618] r5)
void TstEngine::partTakenEmptyFolder()
{
    Env env(QStringLiteral("part-taken-empty"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 1357, 31);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    HeldPart h;
    QVERIFY(heldPart(env, ed, data, QStringLiteral("Sample Show S01E31.bin"), env.root + QStringLiteral("/away"), h));
    const QString empty = env.root + QStringLiteral("/empty");
    QVERIFY(QDir().mkpath(empty));
    QVERIFY(env.engine->setDownloadTarget(h.id, empty));
    QVERIFY2(env.waitDone(h.id, 40000), qPrintable(env.info(h.id).statusText));
    QVERIFY2(env.info(h.id).savePath.startsWith(QDir::cleanPath(env.engine->incomingDir()) + QLatin1Char('/')), qPrintable(env.info(h.id).savePath));   // [i77b-618] r5
    QCOMPARE(readFile(env.info(h.id).savePath), data);
    bool fromStart = false;
    for (int i = h.before; i < ed->stats.size(); ++i)
        for (const auto &r : ed->stats[i]->requests)
            fromStart = fromStart || r.first == 0;
    QVERIFY2(fromStart, "what the record claimed was taken on trust");
    QVERIFY(QFileInfo::exists(env.root + QStringLiteral("/away/") + h.partName));   // the folder of before: as it was
}

// [btaway-618] round 6: after "the files are here now" the drive noted is the new folder's: Remove with Delete Files
// deletes the part file there; the copy in the folder of before (back again) is never deleted
void TstEngine::partDeleteAfterTaken()
{
    Env env(QStringLiteral("part-taken-del"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 32);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    const QString away = env.root + QStringLiteral("/away");
    const QString now = env.root + QStringLiteral("/copied");
    HeldPart h;
    QVERIFY(heldPart(env, ed, data, QStringLiteral("Sample Show S01E32.bin"), away, h));
    QVERIFY(QDir().mkpath(now));
    QVERIFY(QFile::copy(QDir(away).filePath(h.partName), QDir(now).filePath(h.partName)));
    QVERIFY(env.engine->setDownloadTarget(h.id, now));
    QTRY_VERIFY_WITH_TIMEOUT(env.info(h.id).waitingFolder.isEmpty(), 5000);
    env.engine->pause(h.id);   // it does not finish before the delete
    QTest::qWait(1500);   // opened there, its drive noted
    QVERIFY(QDir().rename(away, h.inc));   // the folder of before is back
    QSignalSpy told(env.engine.get(), &TransferService::downloadFilesDeleted);
    env.engine->removeDownload(h.id, FileRemoval::Delete);
    QVERIFY(QTest::qWaitFor([&] { return !told.isEmpty(); }, 10000));
    qInfo() << "deleted:" << told.first().at(3).toStringList() << "why not:" << told.first().at(5).toStringList();
    QVERIFY2(QTest::qWaitFor([&] { return !QFileInfo::exists(QDir(now).filePath(h.partName)); }, 10000), "the part file in the folder taken stayed");
    QVERIFY2(QFileInfo::exists(QDir(h.inc).filePath(h.partName)), "the copy in the folder of before was deleted");
}

namespace {
// [i77b-618] r5: a part-file download of `data` that holds two parts or more (verified when the source gives the part
// hashes), running; its id and its part file
struct Running2 {
    QString id, part, uri, addr;
    SourceConfig cfg;
};
// (its source stops after a bit more than two parts: it does not finish before the stop)
bool runTwoParts(Env &env, TestPlugin *ed, const QByteArray &data, const QString &name, const QString &addr, Running2 &r)
{
    SourceConfig &c = r.cfg;
    c.data = data;
    c.bytesPerSec = 4 << 20;
    c.pref = 512 * 1024;
    c.stallAfterBytes = true;
    c.stallAt = 2 * P + 1024 * 1024;
    r.uri = QStringLiteral("ed2k://") + name;
    r.addr = addr;
    const SearchSource s = ed->addSource(r.uri, c, addr);
    r.id = env.engine->download(req(name, data, hashesOf(data, 2), {s}));
    if (!QTest::qWaitFor([&] { return env.engine->debugInfo(r.id).value(QStringLiteral("writtenBytes")).toLongLong() >= 2 * P; }, 30000)) {
        qWarning("not downloaded: %s", qPrintable(QString(env.info(r.id).statusText)));
        return false;
    }
    return true;
}
// its source sends to the end from now on
void flowAgain(TestPlugin *ed, Running2 &r)
{
    r.cfg.stallAfterBytes = false;
    ed->addSource(r.uri, r.cfg, r.addr);
}
qint64 heldOf(Env &env, const QString &id) { return env.engine->debugInfo(id).value(QStringLiteral("writtenBytes")).toLongLong(); }
bool waitsForFolder(Env &env, const QString &id) { return QString(env.info(id).statusText).contains(QStringLiteral("Waiting for its folder")); }
bool requestedBelow(TestPlugin *ed, int from, const QString &uri, qint64 below)
{
    for (int i = from; i < ed->stats.size(); ++i)
        if (ed->stats[i]->uri == uri)
            for (const auto &q : ed->stats[i]->requests)
                if (q.first < below && q.second > 0) return true;
    return false;
}
} // namespace

// [i77b-618] r5: one part file deleted by hand in a folder where the part file of another download of the list is: the
// folder is the real one, its claims go (as before), it is fetched again from the start; the other goes on with its own
void TstEngine::partMissingAmongOthersGoes()
{
    Env env(QStringLiteral("part-missing-one"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray a = randomBytes(3 * P + 111, 51), b = randomBytes(3 * P + 222, 52);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(a)) << qMakePair(P, ed2kParts(b));
    env.engineUp();
    Running2 ra, rb;
    QVERIFY(runTwoParts(env, ed, a, QStringLiteral("Sample Show S02E01.bin"), QStringLiteral("3.3.3.51:4662"), ra));
    QVERIFY(runTwoParts(env, ed, b, QStringLiteral("Sample Show S02E02.bin"), QStringLiteral("3.3.3.52:4662"), rb));
    env.engineDown(true);
    flowAgain(ed, ra);
    flowAgain(ed, rb);
    const QString partA = storedState(env.db.get(), ra.id).value(QStringLiteral("partPath")).toString();
    const QString partB = storedState(env.db.get(), rb.id).value(QStringLiteral("partPath")).toString();
    QVERIFY(QFileInfo(partB).size() > 0);
    QVERIFY(QFile::remove(partA));
    const int before = ed->stats.size();
    env.engineUp();
    QVERIFY2(env.waitDone(ra.id, 40000), qPrintable(QString(env.info(ra.id).statusText)));
    QVERIFY2(env.waitDone(rb.id, 40000), qPrintable(QString(env.info(rb.id).statusText)));
    QCOMPARE(readFile(env.info(ra.id).savePath), a);
    QCOMPARE(readFile(env.info(rb.id).savePath), b);
    QVERIFY2(requestedBelow(ed, before, ra.uri, P), "the deleted part file's claims were kept");
    QVERIFY2(!requestedBelow(ed, before, rb.uri, P), "the other download fetched again what it had");
}

// [i77b-618] r5: every part file of the folder not there, the folder there (empty: made again at the place of a drive
// not mounted, the update test's s15), no drive noted (records of 6.17): nothing proves that they were deleted. Both wait for their folder, keep what they
// had (verified or not), make nothing there; back, they go on without fetching it again
void TstEngine::partAllMissingWait_data()
{
    QTest::addColumn<bool>("verified");
    QTest::newRow("verified") << true;
    QTest::newRow("not verified") << false;
}

void TstEngine::partAllMissingWait()
{
    QFETCH(bool, verified);
    Env env(QStringLiteral("part-all-missing"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray a = randomBytes(3 * P + 333, 53), b = randomBytes(3 * P + 444, 54);
    if (verified) ed->hashSetOnFind << qMakePair(P, ed2kParts(a)) << qMakePair(P, ed2kParts(b));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    Running2 ra, rb;
    QVERIFY(runTwoParts(env, ed, a, QStringLiteral("Sample Show S02E03.bin"), QStringLiteral("3.3.3.53:4662"), ra));
    QVERIFY(runTwoParts(env, ed, b, QStringLiteral("Sample Show S02E04.bin"), QStringLiteral("3.3.3.54:4662"), rb));
    if (verified) QTRY_VERIFY_WITH_TIMEOUT(env.engine->debugInfo(ra.id).value(QStringLiteral("verified")).toLongLong() >= P, 10000);
    env.engineDown(true);
    flowAgain(ed, ra);
    flowAgain(ed, rb);
    const QVariantMap sa = storedState(env.db.get(), ra.id);
    if (verified) QVERIFY(!sa.value(QStringLiteral("verified")).toList().isEmpty());
    // [partfix-618] records of 6.17 (no drive noted: the update test's s15). With the drive noted the folder made again
    // here is on that very drive (a test cannot take a drive away): its part files would be gone, not away
    for (const QString &id : {ra.id, rb.id}) {
        QVariantMap st = storedState(env.db.get(), id);
        st.remove(QStringLiteral("partDrive"));
        st.remove(QStringLiteral("partDriveOf"));
        QVERIFY(writeState(env.db.get(), id, st));
    }
    const QString stash = env.root + QStringLiteral("/stash");
    QVERIFY(QDir().rename(inc, stash));
    QVERIFY(QDir().mkpath(inc));   // the folder made again at its place, empty
    if (!verified) ed->hashSetOnFind << qMakePair(P, ed2kParts(a)) << qMakePair(P, ed2kParts(b));   // they come now
    const int before = ed->stats.size();
    env.engineUp();
    const qint64 hadA = heldOf(env, ra.id), hadB = heldOf(env, rb.id);
    QVERIFY(hadA >= 2 * P && hadB >= 2 * P);
    QTRY_VERIFY_WITH_TIMEOUT(waitsForFolder(env, ra.id) && waitsForFolder(env, rb.id), 5000);
    QTest::qWait(2000);
    QVERIFY2(QDir(inc).isEmpty(), "a part file was made in the folder made again");
    QCOMPARE(env.info(ra.id).waitingFolder, inc);
    QVERIFY(heldOf(env, ra.id) >= hadA && heldOf(env, rb.id) >= hadB);
    QVERIFY(QDir().rmdir(inc));
    QVERIFY(QDir().rename(stash, inc));   // the drive is back
    QVERIFY2(env.waitDone(ra.id, 60000), qPrintable(QString(env.info(ra.id).statusText)));
    QVERIFY2(env.waitDone(rb.id, 60000), qPrintable(QString(env.info(rb.id).statusText)));
    QCOMPARE(readFile(env.info(ra.id).savePath), a);
    QCOMPARE(readFile(env.info(rb.id).savePath), b);
    QVERIFY2(!requestedBelow(ed, before, ra.uri, 2 * P) && !requestedBelow(ed, before, rb.uri, 2 * P), "what they had was fetched again");
}

// [partfix-618] the only download, its part file deleted (the user, a cleaner, an antivirus) in its folder, which is there.
// Its drive noted as the program notes it, the same identity read now: the part file is gone, not away: it starts again
// from nothing at once (as 6.17 did), never "Waiting for its folder". Another identity noted (a drive at the same place
// that is not the one its data was written on): it waits, makes nothing there; the user's ways out act on the waiting
// row: Restart Download (from zero), or Change Destination to that folder ("the files are here": nothing there, it starts
// there from nothing)
void TstEngine::partSingleMissingByItsDrive_data()
{
    QTest::addColumn<bool>("sameDrive");
    QTest::addColumn<bool>("restart");
    QTest::addColumn<bool>("noNote");
    QTest::newRow("its drive: starts again") << true << false << false;
    QTest::newRow("another drive: Restart Download") << false << true << false;
    QTest::newRow("another drive: Change Destination") << false << false << false;
    // [winrows-618] no drive could be noted: one the system does not tell at all (storageRootOf empty, as wine's Z: below
    // its root), or a record of 6.17
    QTest::newRow("no drive noted: Restart Download") << false << true << true;
}

void TstEngine::partSingleMissingByItsDrive()
{
    QFETCH(bool, sameDrive);
    QFETCH(bool, restart);
    QFETCH(bool, noNote);
    Env env(QStringLiteral("part-single-missing"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 555, 55);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    Running2 r;
    QVERIFY(runTwoParts(env, ed, data, QStringLiteral("Sample Show S02E05.bin"), QStringLiteral("3.3.3.55:4662"), r));
    env.engineDown(true);
    flowAgain(ed, r);
    QVariantMap st = storedState(env.db.get(), r.id);
    const QString now = mx::storageRootOf(inc + QStringLiteral("/."));
    QCOMPARE(st.value(QStringLiteral("partDrive")).toString(), now);   // noted by the program at its first open
    if (noNote) {
        st.remove(QStringLiteral("partDrive"));
        st.remove(QStringLiteral("partDriveOf"));
        QVERIFY(writeState(env.db.get(), r.id, st));
    } else if (!sameDrive) {   // another drive of the same kind at the same place
        const QString id = mx::volumeIdentityOf(now);
        if (id.isEmpty()) QSKIP("the drive of the test folder has no identity here");
        const QString kind = id.left(id.indexOf(QLatin1Char(':')) + 1);
        st.insert(QStringLiteral("partDrive"), mx::normalizedRoot(now) + QLatin1Char('|') + kind + QStringLiteral("0C7A-B618"));
        QVERIFY(writeState(env.db.get(), r.id, st));
    }
    const QString part = st.value(QStringLiteral("partPath")).toString();
    QVERIFY(QFile::remove(part));
    const int before = ed->stats.size();
    env.engineUp();
    if (sameDrive) {
        const bool waited = QTest::qWaitFor([&] { return waitsForFolder(env, r.id); }, 3000);
        QVERIFY2(!waited, "a part file gone on its own drive waits for its folder");
    } else {
        QTRY_VERIFY_WITH_TIMEOUT(waitsForFolder(env, r.id), 5000);
        QTest::qWait(1500);
        QVERIFY2(!QFileInfo::exists(part), "its part file was made again on another drive");
        QVERIFY(heldOf(env, r.id) >= 2 * P);
        if (restart) {
            QString why;
            QVERIFY2(env.engine->canRestartDownload(r.id, &why), qPrintable(why));
            QVERIFY(env.engine->restartDownload(r.id));
        } else {
            QVERIFY(env.engine->setDownloadTarget(r.id, inc));
        }
    }
    QVERIFY2(env.waitDone(r.id, 40000), qPrintable(QString(env.info(r.id).statusText)));
    QCOMPARE(readFile(env.info(r.id).savePath), data);
    QVERIFY2(requestedBelow(ed, before, r.uri, P), "what the record claimed was taken on trust");
}

// [i77b-618] r5: the update test's s15 in the engine: a record of 6.17 (no drive noted), its folder away at the start and
// made again at its place (empty): it waits, keeps what it had, notes no drive there; back, it goes on, notes its drive
// and fetches nothing again
void TstEngine::partOldRecordFolderMadeAgain()
{
    Env env(QStringLiteral("part-old-record"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 666, 56);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    Running2 r;
    QVERIFY(runTwoParts(env, ed, data, QStringLiteral("Sample Show S02E06.bin"), QStringLiteral("3.3.3.56:4662"), r));
    env.engineDown(true);
    flowAgain(ed, r);
    QVariantMap st = storedState(env.db.get(), r.id);
    st.remove(QStringLiteral("partDrive"));
    st.remove(QStringLiteral("partDriveOf"));
    QVERIFY(writeState(env.db.get(), r.id, st));
    const QString away = env.root + QStringLiteral("/incomplete-away");
    QVERIFY(QDir().rename(inc, away));
    QVERIFY(QDir().mkpath(inc));
    const int before = ed->stats.size();
    env.engineUp();
    const qint64 had = heldOf(env, r.id);
    QVERIFY(had >= 2 * P);
    QTRY_VERIFY_WITH_TIMEOUT(waitsForFolder(env, r.id), 5000);
    QTest::qWait(1500);
    QVERIFY(heldOf(env, r.id) >= had);
    env.engineDown(true);
    st = storedState(env.db.get(), r.id);
    QVERIFY2(st.value(QStringLiteral("partDrive")).toString().isEmpty(), "a drive was noted for the folder made again");
    QVERIFY(engine::RangeSet::fromVariant(st.value(QStringLiteral("held")).toList(), -1).total() >= had);
    QVERIFY(QDir().rmdir(inc));
    QVERIFY(QDir().rename(away, inc));
    env.engineUp();
    QTRY_VERIFY_WITH_TIMEOUT(env.info(r.id).waitingFolder.isEmpty(), 5000);
    env.engine->pause(r.id);
    QTest::qWait(1500);
    env.engineDown(true);
    st = storedState(env.db.get(), r.id);
    QCOMPARE(st.value(QStringLiteral("partDriveOf")).toString(), inc);
    QCOMPARE(st.value(QStringLiteral("partDrive")).toString(), mx::storageRootOf(inc + QStringLiteral("/.")));
    env.engineUp();
    env.engine->resume(r.id);
    QVERIFY2(env.waitDone(r.id, 40000), qPrintable(QString(env.info(r.id).statusText)));
    QCOMPARE(readFile(env.info(r.id).savePath), data);
    QVERIFY2(!requestedBelow(ed, before, r.uri, 2 * P), "what it had was fetched again");
}

// [i77b-618] r5: a download with its drive noted and nothing claimed waits for a folder that is not there (nothing is made
// at the place of a drive not mounted); back, it goes on
void TstEngine::partNotedNothingClaimedWaits()
{
    Env env(QStringLiteral("part-noted-nothing"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(P / 2, 57);
    SourceConfig c;
    c.data = data;
    c.openDelayMs = 3600000;   // never answers
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://nothing"), c, QStringLiteral("3.3.3.57:4662"));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S02E07.bin"), data, hashesOf(data, 2), {s}));
    QTest::qWait(1500);   // its store opened: its drive noted
    env.engineDown(true);
    QCOMPARE(storedState(env.db.get(), id).value(QStringLiteral("partDriveOf")).toString(), inc);
    const QString away = env.root + QStringLiteral("/incomplete-away");
    QVERIFY(QDir().rename(inc, away));
    env.engineUp();
    QTRY_VERIFY_WITH_TIMEOUT(waitsForFolder(env, id), 5000);
    QTest::qWait(1500);
    QVERIFY2(!QFileInfo::exists(inc), "the folder was made at the place of its drive");
    QVERIFY(QDir().rename(away, inc));
    QTRY_VERIFY_WITH_TIMEOUT(!waitsForFolder(env, id), 15000);
}

// [i77b-618] r5: a stream is not started through an incomplete folder that is not there while a download of the list has
// its data in it (the folder would be made at the place of a drive not mounted)
void TstEngine::streamNotMadeThroughAwayFolder()
{
    Env env(QStringLiteral("stream-away"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 777, 58);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    HeldPart h;
    QVERIFY(heldPart(env, ed, data, QStringLiteral("Sample Show S02E08.bin"), env.root + QStringLiteral("/away"), h));
    const QByteArray clip = randomBytes(P / 4, 59);
    SourceConfig c;
    c.data = clip;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://clip"), c, QStringLiteral("3.3.3.58:4662"));
    env.engine->setNextStream(-1, env.engine->streamCacheRoot());
    const QString id = env.engine->download(req(QStringLiteral("Clip.mkv"), clip, hashesOf(clip, 2), {s}));
    env.engine->clearNextStream();
    QVERIFY2(id.isEmpty(), "a stream was started");
    QTest::qWait(500);
    QVERIFY2(!QFileInfo::exists(h.inc), "the incomplete folder was made at the place of its drive");
}

// [i77b-618] r5: the folder its finished file goes to, on the drive noted for it, is away when the download finishes:
// its mount point there (another drive), or not there with nothing of that drive there. Nothing is moved or made: it waits
// for its folder (Change Destination: another folder, the file goes there). Not there on its own drive (deleted): made
void TstEngine::finishedFileWaitsForIncoming_data()
{
    QTest::addColumn<int>("kind");
    QTest::newRow("its mount point there") << 0;
    QTest::newRow("not there, its drive not mounted") << 1;
    QTest::newRow("deleted on its drive") << 2;
}

void TstEngine::finishedFileWaitsForIncoming()
{
    QFETCH(int, kind);
    Env env(QStringLiteral("incoming-away"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 888, 60);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    env.engineUp();
    const QString incoming = QDir::cleanPath(env.engine->incomingDir());
    QVERIFY(QDir().mkpath(incoming));   // there when its store opens: its drive is noted
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 4 << 20;
    c.stallAfterBytes = true;
    c.stallAt = 2 * P + 4096;
    const QString uri = QStringLiteral("ed2k://incoming");
    const SearchSource s = ed->addSource(uri, c, QStringLiteral("3.3.3.60:4662"));
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S02E09.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return heldOf(env, id) >= 2 * P; }, 30000));
    env.engineDown(true);
    QVariantMap st = storedState(env.db.get(), id);
    QCOMPARE(st.value(QStringLiteral("targetDriveOf")).toString(), incoming);
    QCOMPARE(st.value(QStringLiteral("targetDrive")).toString(), mx::storageRootOf(incoming + QStringLiteral("/.")));
    if (kind != 2) {   // the drive noted is one mounted at the incoming folder, not mounted now
        st.insert(QStringLiteral("targetDrive"), incoming + QStringLiteral("|uuid:0C7A-B618"));
        QVERIFY(writeState(env.db.get(), id, st));
    }
    if (kind != 0) QVERIFY(QDir().rmdir(incoming));
    c.stallAfterBytes = false;
    ed->addSource(uri, c, QStringLiteral("3.3.3.60:4662"));
    env.engineUp();
    if (kind == 2) {
        QVERIFY2(env.waitDone(id, 40000), qPrintable(QString(env.info(id).statusText)));
        QVERIFY(env.info(id).savePath.startsWith(incoming + QLatin1Char('/')));
        QCOMPARE(readFile(env.info(id).savePath), data);
        return;
    }
    QVERIFY(QTest::qWaitFor([&] { return heldOf(env, id) >= data.size() || waitsForFolder(env, id); }, 40000));
    QTRY_VERIFY_WITH_TIMEOUT(waitsForFolder(env, id), 30000);
    QCOMPARE(env.info(id).waitingFolder, incoming);
    QTest::qWait(1500);
    QVERIFY(env.info(id).state != TransferState::Completed);
    if (kind == 0) QVERIFY2(QDir(incoming).isEmpty(), "the finished file was moved to the mount point");
    else QVERIFY2(!QFileInfo::exists(incoming), "the incoming folder was made at the place of its drive");
    const QString other = env.root + QStringLiteral("/other");
    QVERIFY(QDir().mkpath(other));
    QVERIFY(env.engine->setDownloadTarget(id, other));
    QVERIFY2(env.waitDone(id, 20000), qPrintable(QString(env.info(id).statusText)));
    QVERIFY2(env.info(id).savePath.startsWith(other + QLatin1Char('/')), qPrintable(env.info(id).savePath));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

// [i77b-618] r5 (the review): the drive noted with an identity of one kind ("fsid:", statvfs) and read now in another
// ("uuid:", /dev/disk/by-uuid; or none): it cannot be told, the rule before the stricter one holds: its part file there
// releases it (and the note is written again in the kind read now); not there (another part file there proves the folder),
// it waits for its drive
void TstEngine::partIdentityOfAnotherKind_data()
{
    QTest::addColumn<bool>("fileThere");
    QTest::newRow("its part file there") << true;
    QTest::newRow("its part file not there") << false;
}

void TstEngine::partIdentityOfAnotherKind()
{
    QFETCH(bool, fileThere);
    Env env(QStringLiteral("part-id-kind"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray a = randomBytes(3 * P + 999, 61), b = randomBytes(3 * P + 1999, 62);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(a)) << qMakePair(P, ed2kParts(b));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    Running2 ra, rb;
    QVERIFY(runTwoParts(env, ed, a, QStringLiteral("Sample Show S02E10.bin"), QStringLiteral("3.3.3.61:4662"), ra));
    if (!fileThere) QVERIFY(runTwoParts(env, ed, b, QStringLiteral("Sample Show S02E11.bin"), QStringLiteral("3.3.3.62:4662"), rb));
    env.engineDown(true);
    flowAgain(ed, ra);
    if (!fileThere) flowAgain(ed, rb);
    const QString now = mx::storageRootOf(inc + QStringLiteral("/."));
    const bool uuidNow = mx::volumeIdentityOf(now).startsWith(QLatin1String("uuid:"));
    const QString noted = mx::normalizedRoot(now) + (uuidNow ? QStringLiteral("|fsid:5eed618") : QStringLiteral("|uuid:0C7A-B618"));
    qInfo() << "read now:" << now << "noted:" << noted;
    QVariantMap st = storedState(env.db.get(), ra.id);
    st.insert(QStringLiteral("partDrive"), noted);
    st.insert(QStringLiteral("partDriveOf"), inc);
    QVERIFY(writeState(env.db.get(), ra.id, st));
    const QString part = st.value(QStringLiteral("partPath")).toString();
    const QString stash = env.root + QStringLiteral("/stash.part");
    if (!fileThere) QVERIFY(QFile::rename(part, stash));
    const int before = ed->stats.size();
    env.engineUp();
    if (!fileThere) {
        QTRY_VERIFY_WITH_TIMEOUT(waitsForFolder(env, ra.id), 5000);
        QTest::qWait(1500);
        QVERIFY2(!QFileInfo::exists(part), "a part file was made where its drive cannot be told");
        QVERIFY(heldOf(env, ra.id) >= 2 * P);
        QVERIFY(!waitsForFolder(env, rb.id));
        return;
    }
    QTest::qWait(1500);
    QVERIFY2(!waitsForFolder(env, ra.id), qPrintable(QString(env.info(ra.id).statusText)));
    env.engine->pause(ra.id);
    QTest::qWait(1000);
    env.engineDown(true);
    QCOMPARE(storedState(env.db.get(), ra.id).value(QStringLiteral("partDrive")).toString(), now);   // noted in the kind read now
    env.engineUp();
    env.engine->resume(ra.id);
    QVERIFY2(env.waitDone(ra.id, 40000), qPrintable(QString(env.info(ra.id).statusText)));
    QCOMPARE(readFile(env.info(ra.id).savePath), a);
    QVERIFY2(!requestedBelow(ed, before, ra.uri, 2 * P), "what it had was fetched again");
}

// [btaway-618] round 3: the folder of the partial file goes away while Verify File reads it (a drive pulled, a share gone):
// the blocks that cannot be read are not damaged ones: the check ends, nothing of what it had is dropped or fetched again
void TstEngine::partGoneDuringVerifyKeeps()
{
    Env env(QStringLiteral("part-gone-verify"));
    env.tuning.verifyBlockPauseMs = 1500;   // each part takes a while to check
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(4 * P + 777, 21);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://gonev"), c, QStringLiteral("3.3.3.9:4662"));
    env.engineUp();
    const QString inc = env.engine->incompleteDir();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S01E10.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= 3 * P; }, 20000));
    env.engine->pause(id);
    QTest::qWait(500);
    const qint64 had = env.info(id).done;
    const int before = ed->stats.size();
    QSignalSpy notices(env.engine.get(), &TransferService::downloadNotice);
    QVERIFY(env.engine->verifyDownload(id));
    QTest::qWait(700);   // the first part is being checked
    const QString away = env.root + QStringLiteral("/incomplete-gone");
    QVERIFY(QDir().rename(inc, away));
    QVERIFY(QTest::qWaitFor([&] { return !notices.isEmpty(); }, 20000));
    const QString text = notices.last().at(1).toString();
    qInfo("the check: %s; done %lld (had %lld)", qPrintable(text), env.info(id).done, had);
    QVERIFY2(text.contains(QStringLiteral("Nothing was changed")), qPrintable(text));
    QVERIFY2(env.info(id).done >= had, "the blocks that could not be read were dropped");
    QVERIFY(QDir().rename(away, inc));
    env.engine->resume(id);
    QVERIFY2(env.waitDone(id, 40000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    for (int i = before; i < ed->stats.size(); ++i)
        for (const auto &r : ed->stats[i]->requests)
            QVERIFY2(r.first >= had / P * P || r.first + r.second <= 0, "what it had was requested again");
}

// [btaway-618] review r3: a complete part of the part file cannot be read while the file, its folder and its drive are
// there (a bad sector; the seam MX_TEST_PART_READ_FAIL makes the read fail once): damage of the disk, as before round 3:
// the part is fetched again (the write over it heals a bad sector), nobody is blamed (the only source stays), the download
// completes; it does not stop in error
void TstEngine::partUnreadableUnitFetchedAgain()
{
    Env env(QStringLiteral("part-unreadable"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 999, 41);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://unread"), c, QStringLiteral("3.3.3.31:4662"));
    qputenv("MX_TEST_PART_READ_FAIL", "0:eio-" + QByteArray::number(QDateTime::currentMSecsSinceEpoch()));
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_PART_READ_FAIL"); });
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S03E01.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).state == TransferState::Completed || env.info(id).state == TransferState::Error; }, 40000),
             qPrintable(env.info(id).statusText));
    qInfo("state %d: %s", int(env.info(id).state), qPrintable(QString(env.info(id).statusText)));
    QVERIFY2(env.info(id).state == TransferState::Completed, qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    int asked0 = 0;   // the first part was asked for again
    for (int i = 0; i < ed->stats.size(); ++i)
        for (const auto &r : ed->stats[i]->requests)
            if (r.first < P && r.first + r.second > 0) ++asked0;
    qInfo("requests in the first part: %d", asked0);
    QVERIFY2(asked0 > int((P + c.pref - 1) / c.pref), "the part that could not be read was not fetched again");
    env.engineDown(true);
}

// [btaway-618] review r3: a complete part cannot be read and the folder of the part file is not there (a drive pulled
// during the download; the seam makes the read fail, the folder is renamed): its bytes stay claimed, the store stops;
// with the folder back, Resume completes the download without fetching what it had again
void TstEngine::partUnreadableGoneKeeps()
{
    Env env(QStringLiteral("part-unreadable-gone"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 888, 42);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 1 << 20;   // [btaway-618] round 4: the stop comes long before the end (not the last check's)
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://unreadgone"), c, QStringLiteral("3.3.3.32:4662"));
    // the first check of a part reads after 6 s, and its read fails
    qputenv("MX_TEST_PART_READ_FAIL", "any:gone-" + QByteArray::number(QDateTime::currentMSecsSinceEpoch()) + ":6000");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_PART_READ_FAIL"); });
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S03E02.bin"), data, hashesOf(data, 2), {s}));
    QString part;
    QVERIFY(QTest::qWaitFor([&] {
        const QStringList l = QDir(inc).entryList({QStringLiteral("*.part")}, QDir::Files);
        part = l.isEmpty() ? QString() : inc + QLatin1Char('/') + l.first();
        return !part.isEmpty() && QFileInfo(part).size() >= P;
    }, 20000));
    const QString away = env.root + QStringLiteral("/incomplete-pulled");
    QVERIFY(QDir().rename(inc, away));   // its open file is still written to (Linux)
    QList<int> before;   // what each connection had asked for by then
    for (int i = 0; i < ed->stats.size(); ++i) before << int(ed->stats[i]->requests.size());
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).state == TransferState::Error || !QString(env.info(id).statusText).startsWith(QStringLiteral("Transferring")); }, 30000),
             qPrintable(env.info(id).statusText));
    QTest::qWait(500);
    qInfo("stopped: state %d, %s; %lld of %lld bytes served", int(env.info(id).state), qPrintable(QString(env.info(id).statusText)),
          ed->served(QStringLiteral("ed2k://unreadgone")), qint64(data.size()));
    QVERIFY2(ed->served(QStringLiteral("ed2k://unreadgone")) < data.size(), "it did not stop when the read failed");
    QVERIFY2(QString(env.info(id).statusText).contains(QStringLiteral("Cannot read the downloaded file")), qPrintable(env.info(id).statusText));
    // [puk-618] today's rule: Resume replaces the store that stopped, and the new one claims what the old one had synced by
    // then. Bytes whose sync had not come back yet are fetched again (nothing is lost or written wrong): a Resume at once
    // fetched up to 6.8 MB of the 16 MB written here again, because the seam keeps the failed check on the store's queue for
    // 6 s and the syncs of that time wait behind it (in real use about one sync, 1 s of transfer). The row is about what
    // the download had: it waits until those syncs have come back, then nothing it had may be requested again
    const QVariantMap atStop = env.engine->debugInfo(id);
    QVERIFY2(QTest::qWaitFor([&] {
        const QVariantMap m = env.engine->debugInfo(id);
        return m.value(QStringLiteral("syncedBytes")).toLongLong() >= m.value(QStringLiteral("writtenBytes")).toLongLong();
    }, 30000), "the syncs of the stopped store did not come back");
    qInfo("at the stop: %lld bytes written, %lld synced; before Resume: %lld synced",
          atStop.value(QStringLiteral("writtenBytes")).toLongLong(), atStop.value(QStringLiteral("syncedBytes")).toLongLong(),
          env.engine->debugInfo(id).value(QStringLiteral("syncedBytes")).toLongLong());
    env.engine->pause(id);
    QTest::qWait(500);
    QVERIFY(QDir().rename(away, inc));
    env.engine->resume(id);
    QVERIFY2(env.waitDone(id, 40000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    int again = 0;
    for (int i = 0; i < ed->stats.size(); ++i)
        for (int k = int(before.value(i)); k < ed->stats[i]->requests.size(); ++k) {
            const auto &r = ed->stats[i]->requests.at(k);
            if (r.first < P && r.first + r.second > 0) ++again;
        }
    qInfo("requests in the first part after it could not be read: %d", again);
    QVERIFY2(again == 0, "the part it kept was requested again");
    env.engineDown(true);
}

// [btaway-618] review: Remove with Delete Files of a download that waits because another drive is at the place of its
// folder: nothing on that other drive is deleted (a file there at the part file's name is not ours), and the part file
// on the real drive is not touched either (it is away)
void TstEngine::partOtherDriveDeleteTouchesNothing()
{
    Env env(QStringLiteral("part-other-del"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P + 4321, 20);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 8 << 20;
    c.pref = 512 * 1024;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://otherdel"), c, QStringLiteral("3.3.3.9:4662"));
    env.engineUp();
    const QString inc = QDir::cleanPath(env.engine->incompleteDir());
    const QString id = env.engine->download(req(QStringLiteral("Sample Show S01E10.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= 2 * P; }, 20000));
    env.engineDown(true);
    QVariantMap st = storedState(env.db.get(), id);
    const QString part = st.value(QStringLiteral("partPath")).toString().isEmpty()
                             ? QDir(inc).filePath(id + QStringLiteral(".part"))
                             : st.value(QStringLiteral("partPath")).toString();
    const QString away = env.root + QStringLiteral("/incomplete-drive");
    QVERIFY(QDir().rename(inc, away));
    QVERIFY(QDir().mkpath(inc));
    // a file of the other drive's own beside where the part file would be (a user's file in that folder)
    const QString usersFile = QDir(inc).filePath(QStringLiteral("notes.txt"));
    {
        QFile f(usersFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("the user's");
    }
    st.insert(QStringLiteral("partDrive"), inc + QStringLiteral("|uuid:0C7A-B618"));
    QVERIFY(writeState(env.db.get(), id, st));
    env.engineUp();
    QVERIFY(QTest::qWaitFor([&] { return QString(env.info(id).statusText).contains(QStringLiteral("Waiting for its folder")); }, 5000));
    // [btaway-618] round 3: a file of the other drive at the part file's name, put there after the download held
    const QString atPartName = QDir(inc).filePath(QFileInfo(part).fileName());
    {
        QFile f(atPartName);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(randomBytes(2 * P, 33));
    }
    QSignalSpy told(env.engine.get(), &TransferService::downloadFilesDeleted);
    env.engine->removeDownload(id, FileRemoval::Delete);
    QTest::qWait(3000);
    QVERIFY2(QFileInfo::exists(atPartName), "the file at the part file's name on the other drive was deleted");
    QVERIFY2(!told.isEmpty() && told.first().at(5).toStringList().join(QString()).contains(QStringLiteral("another drive is in its place")),
             "the user was not told that nothing was deleted");
    QVERIFY2(QFileInfo::exists(usersFile), "a file on the other drive was deleted");
    QVERIFY2(QFileInfo::exists(inc), "the folder on the other drive was deleted");
    QVERIFY2(QFileInfo::exists(QDir(away).filePath(QFileInfo(part).fileName())), "the part file on the real drive went");
    env.engineDown(true);
}

void TstEngine::killRestartLosesLittle()
{
    Env env(QStringLiteral("kill"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(4 * P, 8);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 6 << 20;
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://k"), c, QStringLiteral("5.5.5.5:4662"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("k.bin"), data, hashesOf(data, 2), {s}));
    QVERIFY(QTest::qWaitFor([&] { return env.info(id).done >= 2 * P; }, 30000));
    QTest::qWait(env.tuning.persistIntervalMs * 3);
    const qint64 doneAtKill = env.info(id).done;
    env.engineDown(false);   // no shutdown(): like a crash
    env.engineUp();
    const qint64 restored = env.info(id).done;
    qInfo("verified at kill: %lld, restored: %lld", doneAtKill, restored);
    QVERIFY(restored >= doneAtKill - P);
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
}

void TstEngine::unknownSizeHttp()
{
    Env env(QStringLiteral("unknown"));
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(1500 * 1000 + 3, 9);
    // (a) the server reports the length once connected
    SourceConfig c;
    c.data = data;
    c.extra.insert(QStringLiteral("size"), data.size());
    c.extra.insert(QStringLiteral("fileName"), QStringLiteral("real name.iso"));
    c.extra.insert(QStringLiteral("supportsRanges"), true);
    http->addSource(QStringLiteral("http://srv/download?id=1"), c);
    // (b) no length at all: sequential until EOF
    SourceConfig u;
    u.data = data;
    u.unknownLength = true;
    u.sequentialOnly = true;
    http->addSource(QStringLiteral("http://srv/stream"), u);
    env.engineUp();
    const QString a = env.engine->downloadUri(QStringLiteral("http://srv/download?id=1"));
    QVERIFY2(env.waitDone(a, 20000), qPrintable(env.info(a).statusText));
    QCOMPARE(env.info(a).size, qint64(data.size()));
    QCOMPARE(env.info(a).name, QStringLiteral("real name.iso"));
    QCOMPARE(readFile(env.info(a).savePath), data);
    const QString b = env.engine->downloadUri(QStringLiteral("http://srv/stream"));
    QVERIFY2(env.waitDone(b, 20000), qPrintable(env.info(b).statusText));
    QCOMPARE(env.info(b).size, qint64(data.size()));
    QCOMPARE(readFile(env.info(b).savePath), data);
}

void TstEngine::sequentialOnlySource()
{
    Env env(QStringLiteral("seq"));
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(5 * 1024 * 1024, 11);
    SourceConfig seq, ranged;
    seq.data = ranged.data = data;
    seq.sequentialOnly = true;
    seq.bytesPerSec = 2 << 20;
    ranged.bytesPerSec = 1 << 20;
    const SearchSource s1 = http->addSource(QStringLiteral("http://seq/f"), seq);
    const SearchSource s2 = http->addSource(QStringLiteral("http://ranged/f"), ranged);
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("s.bin"), data, hashesOf(data, 1), {s1, s2}));
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    for (const auto &r : http->source(QStringLiteral("http://seq/f"))->requests) QCOMPARE(r.first, qint64(0));
}

void TstEngine::misbehavingAndShortSources()
{
    Env env(QStringLiteral("misbehave"));
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(3 * 1024 * 1024, 12);
    SourceConfig evil, shorty;
    evil.data = shorty.data = data;
    evil.misbehave = true;
    shorty.shortRequests = true;
    shorty.bytesPerSec = 2 << 20;
    const SearchSource se = http->addSource(QStringLiteral("http://evil/f"), evil);
    const SearchSource ss = http->addSource(QStringLiteral("http://short/f"), shorty);
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("m.bin"), data, hashesOf(data, 1), {se, ss}));
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    qint64 verified = 0;
    for (const QVariant &v : dbg.value(QStringLiteral("sources")).toList()) {
        const QVariantMap m = v.toMap();
        verified += m.value(QStringLiteral("verified")).toLongLong();
        if (m.value(QStringLiteral("key")).toString().contains(QLatin1String("evil")))
            QVERIFY(m.value(QStringLiteral("strikes")).toInt() >= 1);
    }
    // [engine-4] no fine units: the whole-file check credits every accepted byte exactly once (the
    // misplaced first chunks of "evil" were never accepted)
    QCOMPARE(verified, qint64(data.size()));
}

void TstEngine::candidateConfirmed()
{
    Env env(QStringLiteral("cand-ok"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    const QByteArray data = randomBytes(6 * 1000 * 1000, 13);   // single eD2k part: fine unit
    const FileHashes ed2k = hashesOf(data, 2), sha1 = hashesOf(data, 1);
    SourceConfig slowTrusted, cand;
    slowTrusted.data = cand.data = data;
    slowTrusted.bytesPerSec = 200 * 1024;
    cand.bytesPerSec = 4 << 20;
    const SearchSource st = ed->addSource(QStringLiteral("ed2k://t"), slowTrusted, QStringLiteral("6.6.6.6:4662"));
    SearchSource sc = gn->addSource(QStringLiteral("gnut://c"), cand, QStringLiteral("7.7.7.7:6346"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), sha1.toVariant());
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("c.bin"), data, ed2k, {st, sc}));
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QCOMPARE(env.info(id).hashes.sha1, sha1.sha1);      // the link was confirmed and merged
    bool published = false;
    for (const FileHashes &h : ov->publishedLinks) if (h.sha1 == sha1.sha1 && h.ed2k == ed2k.ed2k) published = true;
    QVERIFY(published);
    QVERIFY(gn->source(QStringLiteral("gnut://c"))->served > 0);
    HashLinksDao links(env.db.get());
    QVERIFY(links.expand(ed2k).sha1 == sha1.sha1);
}

void TstEngine::candidateRejected()
{
    Env env(QStringLiteral("cand-bad"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(5 * 1000 * 1000, 14);
    const QByteArray other = randomBytes(5 * 1000 * 1000, 15);    // same size + name, different file
    SourceConfig trusted, cand;
    trusted.data = data;
    trusted.bytesPerSec = 1 << 20;
    cand.data = other;
    cand.bytesPerSec = 8 << 20;
    const SearchSource st = ed->addSource(QStringLiteral("ed2k://t"), trusted, QStringLiteral("8.8.8.8:4662"));
    SearchSource sc = gn->addSource(QStringLiteral("gnut://other"), cand, QStringLiteral("9.9.9.9:6346"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), hashesOf(other, 1).toVariant());
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("c.bin"), data, hashesOf(data, 2), {st, sc}));
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(env.info(id).hashes.sha1 != hashesOf(other, 1).sha1);
    const QVariantMap dbg = env.engine->debugInfo(id);
    QVERIFY(dbg.value(QStringLiteral("banned")).toInt() >= 1);
}

void TstEngine::hashLinkMidDownload()
{
    Env env(QStringLiteral("hashlink"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    const QByteArray data = randomBytes(8 * 1000 * 1000, 16);
    const FileHashes ed2k = hashesOf(data, 2), sha1 = hashesOf(data, 1);
    SourceConfig slow, fast;
    slow.data = fast.data = data;
    slow.bytesPerSec = 300 * 1024;
    fast.bytesPerSec = 4 << 20;
    const SearchSource s1 = ed->addSource(QStringLiteral("ed2k://slow"), slow, QStringLiteral("11.0.0.1:4662"));
    gn->onFind << gn->addSource(QStringLiteral("gnut://fast"), fast, QStringLiteral("12.0.0.1:6346"));
    gn->findFilter = [](const FileHashes &h) { return !h.sha1.isEmpty(); };
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("h.bin"), data, ed2k, {s1}));
    QTRY_VERIFY_WITH_TIMEOUT(!ov->hashLinkLookups.isEmpty(), 3000);
    QTest::qWait(500);
    QVERIFY(gn->source(QStringLiteral("gnut://fast")) == nullptr);   // nothing usable for Gnutella yet
    FileHashes all = ed2k;
    all.sha1 = sha1.sha1;
    ov->emitHashLinks(ed2k, all, data.size());
    // the new kind is passed to Gnutella immediately; its sources join (hinted, verified by eD2k)
    QTRY_VERIFY_WITH_TIMEOUT(gn->findCalls.size() >= 2 && gn->findCalls.last().first.sha1 == sha1.sha1, 3000);
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    QVERIFY(gn->source(QStringLiteral("gnut://fast")));
    QVERIFY(gn->source(QStringLiteral("gnut://fast"))->served > 0);
    QCOMPARE(env.info(id).hashes.sha1, sha1.sha1);
}

void TstEngine::dedupeJoin()
{
    Env env(QStringLiteral("dedupe"));
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(2 * 1024 * 1024, 17);
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 512 * 1024;
    const SearchSource a = http->addSource(QStringLiteral("http://a/d"), c);
    const SearchSource b = http->addSource(QStringLiteral("http://b/d"), c);
    env.engineUp();
    const QString id1 = env.engine->download(req(QStringLiteral("d.bin"), data, hashesOf(data, 1), {a}));
    FileHashes more = hashesOf(data, 1 | 2);
    const QString id2 = env.engine->download(req(QStringLiteral("d (copy).bin"), data, more, {b}));
    QCOMPARE(id2, id1);
    QCOMPARE(env.engine->downloads().size(), 1);
    QCOMPARE(env.info(id1).hashes.ed2k, more.ed2k);
    QCOMPARE(env.engine->knownSourceCount(), 2);
    QVERIFY(env.waitDone(id1, 20000));
    // once complete, the same request reports the finished download
    QCOMPARE(env.engine->download(req(QStringLiteral("d.bin"), data, hashesOf(data, 1), {a})), id1);
    QCOMPARE(env.engine->downloads().size(), 1);
}

// [iss-13] the free name of a finished download whose name is taken: "name (1).ext" also when the name holds what
// QString::arg reads as a place (in 5.15 "Report %1 final" became "Report 1 final (%2)")
void TstEngine::collisionNamesWithPercent_data()
{
    QTest::addColumn<QString>("name");
    QTest::addColumn<QString>("expected");
    QTest::newRow("plain") << QStringLiteral("ubuntu-24.04.iso") << QStringLiteral("ubuntu-24.04 (1).iso");
    QTest::newRow("percent 1") << QStringLiteral("Report %1 final.iso") << QStringLiteral("Report %1 final (1).iso");
    QTest::newRow("percent 2") << QStringLiteral("a %2 b.iso") << QStringLiteral("a %2 b (1).iso");
    QTest::newRow("double percent") << QStringLiteral("100%% done.iso") << QStringLiteral("100%% done (1).iso");
    QTest::newRow("percent L1") << QStringLiteral("%L1 x.iso") << QStringLiteral("%L1 x (1).iso");
    QTest::newRow("percent") << QStringLiteral("50% off.iso") << QStringLiteral("50% off (1).iso");
    QTest::newRow("no extension") << QStringLiteral("Report %1") << QStringLiteral("Report %1 (1)");
}

void TstEngine::collisionNamesWithPercent()
{
    QFETCH(QString, name);
    QFETCH(QString, expected);
    Env env(QStringLiteral("collide-pct"));
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(64 << 10, 19);
    QDir().mkpath(env.root + QStringLiteral("/incoming"));
    {
        QFile f(env.root + QStringLiteral("/incoming/") + name);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("the user's own file");
    }
    SourceConfig c;
    c.data = data;
    const SearchSource s = http->addSource(QStringLiteral("http://x/file.iso"), c);
    env.engineUp();
    const QString id = env.engine->download(req(name, data, hashesOf(data, 1), {s}));
    QVERIFY(env.waitDone(id, 20000));
    QCOMPARE(env.info(id).savePath, env.root + QStringLiteral("/incoming/") + expected);
    QCOMPARE(readFile(env.info(id).savePath), data);
    env.engineDown(true);
}

void TstEngine::collisionNamingAndLibrary()
{
    Env env(QStringLiteral("collide"), /*library*/ true);
    env.settings.setValue(QString(keys::transfers::ShareCompleted), true);
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(1 << 20, 18);
    QDir().mkpath(env.root + QStringLiteral("/incoming"));
    {
        QFile f(env.root + QStringLiteral("/incoming/song.mp3"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("not the same file");
    }
    SourceConfig c;
    c.data = data;
    const SearchSource s = http->addSource(QStringLiteral("http://x/song.mp3"), c);
    env.engineUp();
    QSignalSpy hashed(env.library.get(), &Library::fileHashed);
    const QString id = env.engine->download(req(QStringLiteral("song.mp3"), data, hashesOf(data, 1), {s}));
    QVERIFY(env.waitDone(id, 20000));
    QCOMPARE(env.info(id).savePath, env.root + QStringLiteral("/incoming/song (1).mp3"));
    QCOMPARE(readFile(env.info(id).savePath), data);
    // handed to the library: hashed and findable by hash (shared)
    QTRY_VERIFY_WITH_TIMEOUT(hashed.size() >= 1, 10000);
    SharedFile f;
    QTRY_VERIFY_WITH_TIMEOUT(env.library->findByHash(hashesOf(data, 1), &f), 10000);
    QCOMPARE(f.path, env.info(id).savePath);
    // a new request for a file that is in the library is reported complete, not downloaded
    env.engine->clearCompleted();
    const QString again = env.engine->download(req(QStringLiteral("song.mp3"), data, hashesOf(data, 1), {s}));
    QCOMPARE(env.info(again).state, TransferState::Completed);
    QCOMPARE(env.info(again).savePath, f.path);
}

void TstEngine::diskErrorPauses()
{
    Env env(QStringLiteral("diskerr"));
    // the incomplete "directory" is a file → the part file cannot be created
    {
        QFile f(env.root + QStringLiteral("/blocked"));
        QVERIFY(f.open(QIODevice::WriteOnly));
    }
    env.settings.setValue(QString(keys::transfers::IncompleteDir), env.root + QStringLiteral("/blocked"));
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(1 << 20, 19);
    SourceConfig c;
    c.data = data;
    const SearchSource s = http->addSource(QStringLiteral("http://e/f"), c);
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("e.bin"), data, hashesOf(data, 1), {s}));
    QVERIFY(env.waitState(id, TransferState::Paused, 5000));
    QVERIFY(!env.info(id).errorText.isEmpty());
    QVERIFY(env.info(id).statusText.startsWith(QLatin1String("Paused (")));
    // fix the problem, resume → completes
    env.settings.setValue(QString(keys::transfers::IncompleteDir), env.root + QStringLiteral("/inc2"));
    env.engine->retry(id);
    QVERIFY2(env.waitDone(id, 20000), qPrintable(env.info(id).statusText));
}

void TstEngine::statusTexts()
{
    Env env(QStringLiteral("status"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(1 << 20, 20);
    env.engineUp();
    // no sources: finding sources (and every CanFindSources plugin was asked)
    const QString id = env.engine->download(req(QStringLiteral("st.bin"), data, hashesOf(data, 2), {}));
    // [engine-4] the status says what discovery does: "Finding sources... - none known yet, asking ed2k"
    QTRY_VERIFY_WITH_TIMEOUT(env.info(id).statusText.startsWith(QLatin1String("Finding sources... - none known yet")), 3000);
    QVERIFY2(env.info(id).statusText.contains(QLatin1String("asking ed2k")), qPrintable(env.info(id).statusText));
    QVERIFY(ed->findSourcesCalls.contains(id));
    // a queued source: "Remotely Queued (7)"
    SourceConfig c;
    c.data = data;
    c.queuedMs = 1500;
    c.bytesPerSec = 256 * 1024;
    ed->emitSources(id, {ed->addSource(QStringLiteral("ed2k://q"), c, QStringLiteral("13.0.0.1:4662"))});
    QTRY_COMPARE_WITH_TIMEOUT(env.info(id).statusText, QStringLiteral("Remotely Queued (7)"), 3000);
    QTRY_COMPARE_WITH_TIMEOUT(env.info(id).state, TransferState::Transferring, 5000);
    const TransferInfo t = env.info(id);
    QVERIFY(t.rateDownBps > 0);
    QVERIFY(t.networks.contains(Net::ED2K));
    QCOMPARE(t.sources.size(), 1);
    QVERIFY(!t.pieceMap.isEmpty() && t.pieceMap.size() <= 512);
    QVERIFY(env.waitDone(id, 20000));
    QVERIFY(ed->stoppedFindSources.contains(id));
}

void TstEngine::partialSharing()
{
    Env env(QStringLiteral("partial"), /*library*/ true);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(3 * P, 21);
    ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 4 << 20;
    c.avail = {{0, P + 5}};                 // only the first part exists anywhere: stays incomplete
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://partial"), c, QStringLiteral("14.0.0.1:4662"));
    env.engineUp();
    const FileHashes h = hashesOf(data, 2);
    const QString id = env.engine->download(req(QStringLiteral("partial.bin"), data, h, {s}));
    QTRY_VERIFY_WITH_TIMEOUT(env.info(id).done >= P, 20000);
    // plugins (eD2k upload) can now find and read the verified part through LibraryAccess
    SharedFile f;
    QTRY_VERIFY_WITH_TIMEOUT(env.library->findByHash(h, &f), 5000);
    QCOMPARE(f.size, qint64(data.size()));
    QCOMPARE(env.library->read(h, 1000, 4096), data.mid(1000, 4096));
    QVERIFY(env.library->read(h, P + 10, 100).isEmpty());   // not verified → not served
    env.settings.setValue(QString(keys::library::ShareIncomplete), false);
    QTRY_VERIFY_WITH_TIMEOUT(!env.library->findByHash(h, &f), 5000);
}

// [net-611] a download into a folder whose networks are switched off (Shared Files): what it has verified is not offered
// on them, the hash links it confirms are not published there; switched on again, its parts are offered at once
void TstEngine::folderOffDownload()
{
    Env env(QStringLiteral("folder-off"), /*library*/ true);
    env.settings.setValue(QString(keys::transfers::ShareCompleted), true);   // the incoming folder is shared
    const QString incoming = env.root + QStringLiteral("/incoming");
    QDir().mkpath(incoming);
    env.library->setFolderNet({incoming}, Net::Overlay, false);
    env.library->setFolderNet({incoming}, Net::Soulseek, false);
    QCOMPARE(env.library->folderNets().size(), 1);
    // a partial download (only its first part exists anywhere)
    {
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
        const QByteArray data = randomBytes(3 * P, 31);
        ed->hashSetOnFind << qMakePair(P, ed2kParts(data));
        SourceConfig c;
        c.data = data;
        c.bytesPerSec = 4 << 20;
        c.avail = {{0, P + 5}};
        const SearchSource s = ed->addSource(QStringLiteral("ed2k://partial-off"), c, QStringLiteral("14.0.0.2:4662"));
        env.engineUp();
        const FileHashes h = hashesOf(data, 2);
        const QString id = env.engine->download(req(QStringLiteral("partial-off.bin"), data, h, {s}));
        QTRY_VERIFY_WITH_TIMEOUT(env.info(id).done >= P, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(env.library->findByHash(h, nullptr), 5000);   // the whole library: yes
        NetLibrary slsk(env.library.get(), Net::Soulseek), gnut(env.library.get(), Net::Gnutella);
        QVERIFY(gnut.findByHash(h, nullptr));
        QCOMPARE(gnut.read(h, 1000, 64), data.mid(1000, 64));
        QVERIFY(!slsk.findByHash(h, nullptr));
        QVERIFY(slsk.read(h, 1000, 64).isEmpty());
        QList<QPair<qint64, qint64>> have;
        QVERIFY(!slsk.partialRanges(h, &have));
        QVERIFY(slsk.partialShares().isEmpty());
        QCOMPARE(gnut.partialShares().size(), 1);
        // switched on again for Soulseek, and off: at once (not at the engine's next round over its downloads)
        env.library->setFolderNet({incoming}, Net::Soulseek, true);
        QVERIFY(slsk.findByHash(h, nullptr));
        env.library->setFolderNet({incoming}, Net::Soulseek, false);
        QVERIFY(!slsk.findByHash(h, nullptr));
        env.engine->cancel(id);
    }
}

// [net-611] the hash links a download into such a folder confirms: published on the networks that are on for it only
void TstEngine::folderOffHashLinks()
{
    Env env(QStringLiteral("folder-off-links"), /*library*/ true);
    env.settings.setValue(QString(keys::transfers::ShareCompleted), true);
    const QString incoming = env.root + QStringLiteral("/incoming");
    QDir().mkpath(incoming);
    env.library->setFolderNet({incoming}, Net::Overlay, false);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources | NetworkPlugin::CanHashLinks);
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanHashLinks);
    const QByteArray data = randomBytes(6 * 1000 * 1000, 32);
    const FileHashes ed2k = hashesOf(data, 2), sha1 = hashesOf(data, 1);
    SourceConfig slowTrusted, cand;
    slowTrusted.data = cand.data = data;
    slowTrusted.bytesPerSec = 200 * 1024;
    cand.bytesPerSec = 4 << 20;
    const SearchSource st = ed->addSource(QStringLiteral("ed2k://t-off"), slowTrusted, QStringLiteral("6.6.6.7:4662"));
    SearchSource sc = gn->addSource(QStringLiteral("gnut://c-off"), cand, QStringLiteral("7.7.7.8:6346"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), sha1.toVariant());
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("links-off.bin"), data, ed2k, {st, sc}));
    QVERIFY2(env.waitDone(id, 30000), qPrintable(env.info(id).statusText));
    QCOMPARE(env.info(id).hashes.sha1, sha1.sha1);   // the link was confirmed
    auto published = [&](const test::FakePlugin *p) {
        for (const FileHashes &h : p->publishedLinks) if (h.sha1 == sha1.sha1 && h.ed2k == ed2k.ed2k) return true;
        return false;
    };
    QVERIFY(published(ed));    // on for the folder
    QVERIFY(!published(ov));   // switched off for it
}

void TstEngine::completionNotHashedTwice()
{
    Env env(QStringLiteral("hash-once"), /*library*/ true);
    env.settings.setValue(QString(keys::transfers::ShareCompleted), true);
    auto *http = env.addPlugin(Net::Http, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(12 * 1000 * 1000, 22);   // multi-part, no hash set: final pass
    SourceConfig c;
    c.data = data;
    const SearchSource s = http->addSource(QStringLiteral("http://once/big.bin"), c);
    env.engineUp();
    QVERIFY(env.library->waitIdle(5000));
    const int before = env.library->hashRuns();
    QSignalSpy hashed(env.library.get(), &Library::fileHashed);
    const QString id = env.engine->download(req(QStringLiteral("big.bin"), data, hashesOf(data, 1), {s}));
    QVERIFY(env.waitDone(id, 30000));
    QTRY_VERIFY_WITH_TIMEOUT(hashed.size() >= 1, 10000);
    SharedFile f;
    QVERIFY(env.library->findByHash(hashesOf(data, 2), &f));           // indexed with all kinds
    QCOMPARE(f.hashes.tth.size(), 24);
    QVERIFY(!env.library->ed2kPartHashes(f.hashes).isEmpty());
    // a full rescan of the (shared) incoming dir hits the cache as well
    env.library->rescan();
    QVERIFY(env.library->waitIdle(10000));
    QTest::qWait(300);
    qInfo("library hash runs: before %d, after completion + rescan %d", before, env.library->hashRuns());
    QCOMPARE(env.library->hashRuns(), before);
    QVERIFY(env.library->findByHash(hashesOf(data, 1), &f));
}

void TstEngine::allSourcesFakeEndsInError()
{
    Env env(QStringLiteral("all-fake"));
    env.settings.setValue(QString(keys::transfers::AutoRetry), true);
    env.settings.setValue(QString(keys::transfers::RetryIntervalSec), 5);
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(2 * 1000 * 1000, 23);        // single eD2k part: fine unit
    SourceConfig fake;
    fake.data = randomBytes(2 * 1000 * 1000, 24);                    // "bridge" entry: some other file
    const SearchSource s = ed->addSource(QStringLiteral("ed2k://fake"), fake, QStringLiteral("40.0.0.1:4662"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("fake.iso"), data, hashesOf(data, 2), {s}));
    QVERIFY2(env.waitState(id, TransferState::Error, 20000), qPrintable(env.info(id).statusText));
    qInfo("status: %s", qPrintable(env.info(id).statusText));
    QVERIFY(env.info(id).statusText.startsWith(QLatin1String("File Mismatch")));
    QTest::qWait(7000);                                               // auto-retry must not revive it
    QCOMPARE(env.info(id).state, TransferState::Error);
    // a restart keeps the verdict
    env.engineDown(true);
    env.engineUp();
    QTest::qWait(1500);
    QCOMPARE(env.info(id).state, TransferState::Error);
}

void TstEngine::unverifiedSourcesExplained()
{
    Env env(QStringLiteral("unverified"));
    auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(12 * 1000 * 1000, 25);
    SourceConfig c;
    c.data = data;
    SearchSource sc = gn->addSource(QStringLiteral("gnut://cand"), c, QStringLiteral("41.0.0.1:6346"));
    sc.extra.insert(QStringLiteral("candidate"), true);
    sc.extra.insert(QStringLiteral("hashes"), hashesOf(data, 2).toVariant());
    env.engineUp();
    // whole-file identity only (SHA-1): the candidate's data could not be checked before the end
    const QString id = env.engine->download(req(QStringLiteral("u.bin"), data, hashesOf(data, 1), {sc}));
    QTRY_VERIFY_WITH_TIMEOUT(env.info(id).statusText.startsWith(
                                 QLatin1String("Finding sources... (1 unverified source waits for a part hash set) - 1 known (Gnut 1)")), 3000);
    const TransferInfo t = env.info(id);
    QCOMPARE(t.sources.size(), 1);
    QCOMPARE(t.sources.first().statusText, QStringLiteral("Not used yet: unverified (needs a part hash set)"));
    QVERIFY(gn->stats.isEmpty());                                     // never opened
}

QTEST_GUILESS_MAIN(TstEngine)
#include "tst_engine.moc"

// ============================================================================ [engine-3]
// A trusted ed2k identity; the part hash set comes from the SOURCES (as from the overlay), no
// network-level hashSetLearned. carol corrupts part 1: only that part is fetched again, carol is
// proven guilty by the black box and banned, alice keeps no strike.
void TstEngine::sourceHashSetTrustedBlackBox()
{
    Env env(QStringLiteral("src-hs-trusted"));
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(4 * P + 12345, 41);
    SourceConfig a, c;
    a.data = c.data = data;
    a.bytesPerSec = c.bytesPerSec = 8 << 20;
    a.pref = c.pref = 1 << 20;
    a.hashSet = c.hashSet = ed2kParts(data);
    c.corrupt = {{P, 2 * P}};   // every byte carol serves in part 1 is bad
    // [mac-617] and part 1 is all she has: with good parts of hers too her bad bytes could stay under the third of
    // what she served that the black box bans at (macOS run 5: 24 % and 21 %, a strike, not a ban)
    c.avail = {{P, 2 * P}};
    const SearchSource sa = ov->addSource(QStringLiteral("ovl://alice"), a, QStringLiteral("alice"));
    const SearchSource sc = ov->addSource(QStringLiteral("ovl://carol"), c, QStringLiteral("carol"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("hs.bin"), data, hashesOf(data, 1 | 2), {sa, sc}));
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    const qint64 total = ov->served(QStringLiteral("ovl://alice")) + ov->served(QStringLiteral("ovl://carol"));
    const SrcInfo al = srcInfo(dbg, QStringLiteral("alice")), ca = srcInfo(dbg, QStringLiteral("carol"));
    qInfo("served %lld for %lld bytes (+%lld); unit failures %d, failed bytes %lld; carol banned %d, alice strikes %d; set from %s",
          total, qint64(data.size()), total - data.size(), dbg.value(QStringLiteral("unitFailures")).toInt(),
          dbg.value(QStringLiteral("failedUnitBytes")).toLongLong(), ca.banned, al.strikes,
          qPrintable(dbg.value(QStringLiteral("hashSetProvider")).toString()));
    QVERIFY(!dbg.value(QStringLiteral("hashSetProvider")).toString().isEmpty());
    QVERIFY(!dbg.value(QStringLiteral("hashSetProvisional")).toBool());
    QVERIFY(dbg.value(QStringLiteral("unitFailures")).toInt() >= 1);
    QVERIFY(ca.banned);
    QVERIFY(!al.banned);
    QCOMPARE(al.strikes, 0);
    // the bad part twice (once more from each of the two), and at most a request that was on its way
    QVERIFY2(total <= data.size() + 2 * P + a.pref, "more than the bad part was fetched again");
    QVERIFY(dbg.value(QStringLiteral("failedUnitBytes")).toLongLong() <= 2 * P);
}

// Only a SHA-1 is trusted (no ed2k hash): the sources' set is used provisionally, still locates the
// bad part, and the final SHA-1 check confirms it.
void TstEngine::sourceHashSetProvisionalCorrupt()
{
    Env env(QStringLiteral("src-hs-prov"));
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(3 * P + 999, 42);
    SourceConfig a, c;
    a.data = c.data = data;
    a.bytesPerSec = c.bytesPerSec = 8 << 20;
    a.pref = c.pref = 1 << 20;
    a.hashSet = c.hashSet = ed2kParts(data);
    c.corrupt = {{2 * P, 3 * P}};
    const SearchSource sa = ov->addSource(QStringLiteral("ovl://alice"), a, QStringLiteral("alice"));
    const SearchSource sc = ov->addSource(QStringLiteral("ovl://carol"), c, QStringLiteral("carol"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("hp.bin"), data, hashesOf(data, 1), {sa, sc}));
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    const qint64 total = ov->served(QStringLiteral("ovl://alice")) + ov->served(QStringLiteral("ovl://carol"));
    qInfo("provisional: served %lld for %lld bytes; unit failures %d; whole-file failures %d", total, qint64(data.size()),
          dbg.value(QStringLiteral("unitFailures")).toInt(), dbg.value(QStringLiteral("wholeFileFailures")).toInt());
    QVERIFY(dbg.value(QStringLiteral("unitFailures")).toInt() >= 1);
    QCOMPARE(dbg.value(QStringLiteral("wholeFileFailures")).toInt(), 0);
    QVERIFY(srcInfo(dbg, QStringLiteral("carol")).banned);
    QVERIFY(!srcInfo(dbg, QStringLiteral("alice")).banned);
    // the bad part twice (once more from each of the two), and at most a request that was on its way
    QVERIFY2(total <= data.size() + 2 * P + a.pref, qPrintable(QString::number(total)));
    QCOMPARE(env.info(id).hashes.ed2k, hashesOf(data, 2).ed2k);   // learned from the final pass
}

// Only a SHA-1 is trusted; mallory serves ANOTHER file of the same size together with that file's
// (self-consistent) part hash set. Every part matches the provisional set, the final SHA-1 does
// not: the set is dropped, mallory banned, and the good source (queued until then) completes.
void TstEngine::sourceHashSetProvisionalRefuted()
{
    Env env(QStringLiteral("src-hs-refuted"));
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(2 * P + 777, 43);
    const QByteArray other = randomBytes(data.size(), 44);
    SourceConfig m, g;
    m.data = other;
    m.hashSet = ed2kParts(other);
    m.pref = g.pref = 1 << 20;
    g.data = data;
    g.queuedMs = 4000;
    const SearchSource sm = ov->addSource(QStringLiteral("ovl://mallory"), m, QStringLiteral("mallory"));
    const SearchSource sg = ov->addSource(QStringLiteral("ovl://good"), g, QStringLiteral("good"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("hr.bin"), data, hashesOf(data, 1), {sm, sg}));
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    qInfo("refuted: whole-file failures %d, mallory banned %d, provisional now %d", dbg.value(QStringLiteral("wholeFileFailures")).toInt(),
          srcInfo(dbg, QStringLiteral("mallory")).banned, dbg.value(QStringLiteral("hashSetProvisional")).toBool());
    QCOMPARE(dbg.value(QStringLiteral("wholeFileFailures")).toInt(), 1);
    QVERIFY(srcInfo(dbg, QStringLiteral("mallory")).banned);
    QVERIFY(!srcInfo(dbg, QStringLiteral("good")).banned);
    QVERIFY(!dbg.value(QStringLiteral("hashSetProvisional")).toBool());
}

// A trusted ed2k identity; "liar" sends a set that does not reduce to it, but right bytes (a 5.2
// node sharing a file it is still downloading did exactly that). [up-1] The set is dropped and never
// asked for again, the source is NOT banned for it and its bytes are used (they verify).
void TstEngine::sourceHashSetWrongRootIgnored()
{
    Env env(QStringLiteral("src-hs-wrong"));
    auto *ov = env.addPlugin(Net::Overlay, NetworkPlugin::CanFetchRanges);
    const QByteArray data = randomBytes(2 * P + 5, 45);
    SourceConfig l, g;
    l.data = g.data = data;
    l.hashSet = ed2kParts(randomBytes(data.size(), 46));
    l.bytesPerSec = g.bytesPerSec = 4 << 20;
    g.hashSet = ed2kParts(data);
    g.queuedMs = 1500;   // the liar's set comes first
    const SearchSource sl = ov->addSource(QStringLiteral("ovl://liar"), l, QStringLiteral("liar"));
    const SearchSource sg = ov->addSource(QStringLiteral("ovl://good"), g, QStringLiteral("good"));
    env.engineUp();
    const QString id = env.engine->download(req(QStringLiteral("hw.bin"), data, hashesOf(data, 2), {sl, sg}));
    QVERIFY2(env.waitDone(id, 60000), qPrintable(env.info(id).statusText));
    QCOMPARE(readFile(env.info(id).savePath), data);
    const QVariantMap dbg = env.engine->debugInfo(id);
    const SrcInfo li = srcInfo(dbg, QStringLiteral("liar"));
    qInfo("wrong set: liar banned %d strikes %d served %lld; unit failures %d", li.banned, li.strikes,
          ov->served(QStringLiteral("ovl://liar")), dbg.value(QStringLiteral("unitFailures")).toInt());
    QVERIFY(!li.banned);
    QCOMPARE(li.strikes, 0);
    QVERIFY(!srcInfo(dbg, QStringLiteral("good")).banned);
    QVERIFY(ov->served(QStringLiteral("ovl://liar")) > 0);   // still used
    QCOMPARE(dbg.value(QStringLiteral("unitFailures")).toInt(), 0);
    QVERIFY(!dbg.value(QStringLiteral("hashSetProvider")).toString().contains(QLatin1String("liar")));
}
