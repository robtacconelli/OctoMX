// SPDX-License-Identifier: GPL-3.0-or-later
// [frag-611] BitTorrent plugin: unwanted files of a torrent dropped while it downloads (bt_drop.cpp), with real libtorrent
// sessions on 127.0.0.1. Generated content, invented names. A torrent of three files, "Sample Show/a.bin", "b.bin",
// "c.bin", 64 KiB pieces, none of the edges on a piece's edge. The seeder holds a and b only, so the downloader can never
// finish c: it downloads a and b, then wants a and c, and b goes while it still downloads. The test plays the engine's
// part: when the snapshot releases files (a new dropSerial) it deletes them and calls dropFilesDone().
//   * dropWhileRunning: no check of the whole torrent, the piece a shares with b is back (a unchanged, its time too), the
//     pieces of b are no longer claimed (a check agrees), b is not made again, the sidecar and the note are gone, the
//     torrent finishes when c comes and after a restart everything is the same;
//   * crashAt (MX_TEST_DROP_CRASH_AT in a child process): a stop at each step of the drop; the next start either finds
//     nothing changed or takes the drop up, and the end is the same;
//   * badEdit (MX_TEST_DROP_BAD_EDIT): resume data edited wrongly is found before it is used: the files are released as
//     they are and the whole torrent is checked (with MX_TEST_DROP_NO_CHECK as well the row fails: the check matters);
//   * refusals: a private torrent and a file libtorrent did not make are not dropped while it runs (nothing changes).
//   * stayingBlocksKnown [stay-612]: c downloads while b goes; the synced writes of the drop take 3 s
//     (MX_TEST_DROP_SLOW_SYNC_MS), blocks of c come meanwhile: the torrent that comes back knows them (the seeder sends
//     nothing twice; before, about 12 blocks were fetched again) and a check agrees with what it claims.
//   * writtenBackKeepsOrigin [stay-612]: the piece written back after the check of a finished torrent is libtorrent's
//     write into the wanted file (MX_TEST_DROP_LOOK_AFTER_PUT)
//   * seedClosedBeforeDrop [flakes-618]: the seeder whose connection ended before the drop is known again when the
//     torrent is back, through its resume data ([lt4-618] which left it out before the patch -trust-points)
// [load-612] The bounds of the waits do not count the time the program's threads wait for the disk to confirm synced
// writes (sync_waits.h, Linux): on a busy disk one sync took seconds and a 10 s bound ran out while nothing else was late.
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QDateTime>
#include <QtCore/QElapsedTimer>
#include <QtCore/QProcess>
#include <QtCore/QScopeGuard>
#include <QtCore/QDirIterator>
#include <QtCore/QThread>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>
#include <atomic>
#include <functional>

#include <cstdio>
#include <cstring>
#ifdef Q_OS_LINUX
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#endif
#ifdef Q_OS_WIN
#include <windows.h>   // CreateSymbolicLinkW
#endif

#include "bt_test_util.h"
#include "mx/file_fate.h"
#include "sync_waits.h"   // [load-612] the syncs of this program (Linux), one source file only
#include "bt_common.h"
#include "bt_plugin_impl.h"   // [btfix10-618] setI2pSwitchDelay
#include "mx/file_identity.h"

#include <libtorrent/load_torrent.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/write_resume_data.hpp>

#ifdef MX_HAVE_CORE   // [frag-611] a scan of the library (partialNameTaken)
#include "core/database.h"
#include "core/library.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "mx/types.h"
#include "core/engine/disposer.h"
#endif

using namespace bttest;

namespace {
constexpr int kPiece = 64 * 1024;
const QString kTop = QStringLiteral("Sample Show");
QString slashed(const QString &p) { return QDir::fromNativeSeparators(p); }   // [btfix11-618] a snapshot's paths under Windows

// [load-612] waits until done() holds; the bound (ms) does not count the time a thread of the program waited for a sync
// (the most one thread waited since the start of the wait)
bool waitFor(const std::function<bool()> &done, int ms)
{
    const syncwaits::Count from = syncwaits::now();
    QElapsedTimer t;
    t.start();
    while (!done()) {
        if (t.elapsed() - syncwaits::mostOneThreadMs(from, syncwaits::now()) >= ms) return done();
        QTest::qWait(10);
    }
    return true;
}

// a file of a torrent equals its source. A piece counts as had once its hash is right: its blocks may still wait in
// libtorrent's memory to be written (a busy disk), so a file read right after "done" or "finished" can lack its last
// pieces for a moment (zeros, never other data). Waited for, and said when it came late; what never comes is a failure
void writtenBy(const QString &file, const QString &source, int line)
{
    if (sha1File(file) == sha1File(source)) return;
    QElapsedTimer t;
    t.start();
    const bool came = waitFor([&] { return sha1File(file) == sha1File(source); }, 30000);
    qInfo("line %d: %s was read before its last writes: %s after %lld ms", line, qPrintable(QFileInfo(file).fileName()),
          came ? "whole" : "still not whole", t.elapsed());
}
#define COMPARE_WRITTEN(file, source)               \
    do {                                            \
        writtenBy((file), (source), __LINE__);      \
        QCOMPARE(sha1File(file), sha1File(source)); \
    } while (false)

struct Pack {
    QString root, src, seedDir, dl, sProfile, dProfile, id;
    QString bName = QStringLiteral("b.bin");   // [frag-611] the second file's name (longName: one the aside name does not fit)
    QByteArray tor;
    QString file(const QString &dir, const QString &name) const { return dir + QLatin1Char('/') + kTop + QLatin1Char('/') + name; }
};

// bZeroHead: b begins with that many zero bytes ([btaway-618] round 8: as every ISO image begins)
void zeroHead(const QString &path, qint64 n)
{
    QFile f(path);
    if (n > 0 && f.open(QIODevice::ReadWrite))
        f.write(QByteArray(int(n), '\0'));
}
Pack makePack(const QString &name, const QString &bName = QStringLiteral("b.bin"), qint64 bZeroHead = 0, qint64 bSize = 9 * kPiece + 777)
{
    Pack p;
    p.bName = bName;
    p.root = freshDir(name);
    p.src = p.root + QStringLiteral("/src");
    makeFile(p.file(p.src, QStringLiteral("a.bin")), 3 * kPiece + 5000, 11);
    makeFile(p.file(p.src, bName), bSize, 12);
    zeroHead(p.file(p.src, bName), bZeroHead);
    makeFile(p.file(p.src, QStringLiteral("c.bin")), 5 * kPiece + 31, 13);
    p.tor = makeTorrent(p.src + QLatin1Char('/') + kTop, kPiece);
    p.id = infoHashOf(p.tor);
    p.seedDir = p.root + QStringLiteral("/seed");
    for (const QString &f : {QStringLiteral("a.bin"), bName, QStringLiteral("c.bin")}) {
        QDir().mkpath(p.seedDir + QLatin1Char('/') + kTop);
        QFile::copy(p.file(p.src, f), p.file(p.seedDir, f));
    }
    p.dl = p.root + QStringLiteral("/dl");
    p.sProfile = p.root + QStringLiteral("/s");
    p.dProfile = p.root + QStringLiteral("/d");
    return p;
}

void dump(Node &n, const QString &id, const char *who)
{
    const mx::TorrentSnapshot x = n.snap(id);
    QString bits;
    for (int i = 0; i < x.have.size(); ++i) bits += x.have.testBit(i) ? QLatin1Char('1') : QLatin1Char('0');
    qWarning("%s: have %s, state %d \"%s\", peers %d seeds %d, finished %d", who, qPrintable(bits), int(x.state), qPrintable(QString(x.statusText)),
             x.peers, x.seeds, int(x.finished));
    for (const mx::TorrentFile &f : x.files) qWarning("  %s prio %d done %lld of %lld", qPrintable(f.path), f.priority, f.done, f.size);
}

QString sidecar(const Pack &p) { return p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".dropedges"); }

QVariantMap record(const Pack &p)
{
    QFile f(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".json"));
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object().toVariantMap();
}

// [load-612] the record notes an origin for each of the files (looked at every 2 s, after a flush)
bool waitOrigins(const Pack &p, const QList<int> &files, int ms = 30000)
{
    return waitFor([&] {
        const QVariantMap o = record(p).value(QStringLiteral("origins")).toMap();
        for (int i : files)
            if (!o.contains(QString::number(i))) return false;
        return true;
    }, ms);
}

// the pieces of file i of the snapshot: [first, last]
QPair<int, int> piecesOf(const mx::TorrentSnapshot &s, int i)
{
    const mx::TorrentFile &f = s.files.at(i);
    return {int(f.offset / s.pieceLength), int((f.offset + f.size - 1) / s.pieceLength)};
}

bool waitIdle(Node &n, const QString &id, int ms = 30000)
{
    return waitFor([&] {
        const mx::TorrentSnapshot s = n.snap(id);
        return s.hasMetadata && s.state != mx::TransferState::Verifying && !s.dropRunning;
    }, ms);
}

// the engine's part: the next answer of the backend (a dropSerial above `after`); released files are deleted
struct Answer {
    bool got = false;
    QList<int> released;
    qint64 serial = 0;
};
Answer playEngine(Node &n, const Pack &p, qint64 after, int ms = 30000)
{
    Answer a;
    if (!waitFor([&] { return n.snap(p.id).dropSerial > after; }, ms)) return a;
    const mx::TorrentSnapshot s = n.snap(p.id);
    a.got = true;
    a.serial = s.dropSerial;
    a.released = s.dropReleased;
    if (a.released.isEmpty()) return a;
    for (int i : std::as_const(a.released)) QFile::remove(QDir(s.savePath).filePath(s.files.at(i).path));
    n.be->dropFilesDone(p.id, true);
    return a;
}

// downloader: a and b downloaded from the seeder, then the seeder loses c (it can never finish c), and it wants a and
// c (b unticked)
void downloadAB(Node &s, const Pack &p)
{
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QString err;
    QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 1}, &err), p.id);
    d.ctl->addPeer(p.id, s.endpoint());
    const bool got = waitFor([&] { return d.snap(p.id).finished; }, 60000);
    if (!got) {
        const mx::TorrentSnapshot x = d.snap(p.id), y = s.snap(p.id);
        qWarning("d: have %d of %d, state %d, peers %d seeds %d, status %s; s: have %d", int(x.have.count(true)), x.numPieces, int(x.state),
                 x.peers, x.seeds, qPrintable(QString(x.statusText)), int(y.have.count(true)));
        for (const mx::TorrentFile &f : x.files) qWarning("  %s prio %d done %lld of %lld", qPrintable(f.path), f.priority, f.done, f.size);
    }
    QVERIFY2(got, "a and b downloaded");
    QVERIFY(QFile::remove(p.file(p.seedDir, QStringLiteral("c.bin"))));
    const int checks = s.snap(p.id).checksDone;
    s.be->recheck(p.id);
    QVERIFY(waitFor([&] { return s.snap(p.id).checksDone > checks && s.snap(p.id).state != mx::TransferState::Verifying; }, 30000));
    QVERIFY(!s.snap(p.id).finished);
    d.be->setWantedFiles(p.id, {0, 2});
    // [load-612] measured on a busy machine: 0.3 to 9.2 s until the snapshot shows it (10 s was the bound); the bound only
    // catches a wish that is never applied
    QVERIFY(waitFor([&] { return !d.snap(p.id).finished; }, 30000));
    // [load-612] was a wait of 2.5 s: a and b, and c (the piece it shares with b is written into it when it is wanted;
    // quitWhileAside and neighbourKeepsOrigin look at its origin)
    QVERIFY2(waitOrigins(p, {0, 1, 2}), "a, b and c have an origin");
    d.destroy();
}

Node *startSeeder(std::unique_ptr<Node> &s, const Pack &p)
{
    s = std::make_unique<Node>(p.sProfile);
    s->create();
    if (!s->start()) return nullptr;
    QString err;
    if (s->be->addTorrent(QString(), p.tor, p.seedDir, false, {}, &err) != p.id) return nullptr;
    if (!waitFor([&] { const mx::TorrentSnapshot x = s->snap(p.id); return x.hasMetadata && x.state != mx::TransferState::Verifying && x.have.count(true) > 0; }, 30000))
        return nullptr;
    return s.get();
}

// what must hold after a drop of b: a is whole and had (its time unchanged), b is gone and none of its own pieces is
// claimed, the piece a shares with b is had, the sidecar and the note are gone; a check agrees with what is claimed
void checkDropped(Node &d, const Pack &p, const QDateTime &aTime, int checksBefore, int checksExpected)
{
    QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
    const mx::TorrentSnapshot s = d.snap(p.id);
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    if (aTime.isValid()) QCOMPARE(QFileInfo(p.file(p.dl, QStringLiteral("a.bin"))).lastModified(), aTime);
    const auto [a0, a1] = piecesOf(s, 0);
    const auto [b0, b1] = piecesOf(s, 1);
    for (int q = a0; q <= a1; ++q) QVERIFY2(s.have.testBit(q), qPrintable(QStringLiteral("piece %1 of a").arg(q)));
    for (int q = a1 + 1; q < b1; ++q) QVERIFY2(!s.have.testBit(q), qPrintable(QStringLiteral("piece %1 of b claimed").arg(q)));
    QCOMPARE(b0, a1);   // the shared pieces, back
    QVERIFY2(s.have.testBit(b1), "the piece b shares with c");
    QVERIFY(!QFileInfo::exists(sidecar(p)));
    QVERIFY(!record(p).contains(QStringLiteral("drop")));
    QCOMPARE(s.checksDone - checksBefore, checksExpected);
    // a check finds what is claimed: nothing more, nothing less
    const QBitArray claimed = s.have;
    d.be->recheck(p.id);
    const bool checked = waitFor([&] { return d.snap(p.id).checksDone > s.checksDone && d.snap(p.id).state != mx::TransferState::Verifying; }, 60000);
    if (!checked)
        qWarning("not checked: checksDone %d (before %d), state %d \"%s\"", d.snap(p.id).checksDone, s.checksDone, int(d.snap(p.id).state),
                 qPrintable(QString(d.snap(p.id).statusText)));
    QVERIFY(checked);
    QCOMPARE(d.snap(p.id).have, claimed);
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
}

// child mode: the drop with MX_TEST_DROP_CRASH_AT set (the seam ends the process), the engine's part played
int runChild(const QString &profile, const QString &id)
{
    Node d(profile);
    d.create();
    if (!d.start()) return 2;
    if (!waitFor([&] { const mx::TorrentSnapshot s = d.snap(id); return s.hasMetadata && s.state != mx::TransferState::Verifying; }, 30000)) return 4;
    QTest::qWait(500);
    d.be->dropFiles(id, {1});
    Pack p;
    p.id = id;
    p.dProfile = profile;
    const Answer a = playEngine(d, p, 0, 30000);
    QTest::qWait(10000);   // the seam ends the process long before
    return a.got ? 6 : 5;
}
// [frag-611] the review's helpers
QStringList asideFiles(const Pack &p)
{
    return QDir(p.dl + QLatin1Char('/') + kTop).entryList({QStringLiteral("b.bin.octomx-*"), QStringLiteral(".b.bin.octomx-*")}, QDir::Files | QDir::Hidden);
}
QString asidePath(const Pack &p)
{
    const QStringList l = asideFiles(p);
    return l.isEmpty() ? QString() : p.dl + QLatin1Char('/') + kTop + QLatin1Char('/') + l.first();
}
QVariantMap asideNote(const Pack &p) { return record(p).value(QStringLiteral("drop")).toMap().value(QStringLiteral("aside")).toMap(); }
// the engine's part, but nothing is deleted (as the real engine does for a file that is not libtorrent's)
Answer playEngineKeep(Node &n, const Pack &p, qint64 after, int ms = 30000)
{
    Answer a;
    if (!waitFor([&] { return n.snap(p.id).dropSerial > after; }, ms)) return a;
    const mx::TorrentSnapshot s = n.snap(p.id);
    a.got = true;
    a.serial = s.dropSerial;
    a.released = s.dropReleased;
    if (!a.released.isEmpty()) n.be->dropFilesDone(p.id, false);
    return a;
}
bool crashChild(const Pack &p, int step)
{
    QProcess child;
    child.setProcessChannelMode(QProcess::ForwardedChannels);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("MX_TEST_DROP_CRASH_AT"), QString::number(step));
    child.setProcessEnvironment(env);
    child.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--child"), p.dProfile, p.id});
    if (!child.waitForStarted()) return false;
    if (!waitFor([&] { return child.state() == QProcess::NotRunning; }, 90000)) return false;
    return child.exitCode() == 3;
}
// a tight look (no events) for the aside file, then `act`: the step between the removal and libtorrent's check
bool whenAside(const Pack &p, int ms, const std::function<void()> &act)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        if (!asideFiles(p).isEmpty()) {
            act();
            return true;
        }
        QThread::usleep(200);
    }
    return false;
}
// the downloader of a pack with a and b downloaded, running with the seeder as its peer
bool startDownloader(Node &d, Node &s, const Pack &p)
{
    d.create();
    if (!d.start()) return false;
    d.ctl->addPeer(p.id, s.endpoint());
    return waitIdle(d, p.id);
}
void writeInto(const QString &path, const QByteArray &bytes, qint64 at = 100)
{
    QFile f(path);
    if (f.open(QIODevice::ReadWrite) && f.seek(at)) f.write(bytes);
}
QString contentAt(const mx::TorrentSnapshot &s, int i, QVariantMap *origin = nullptr)
{
    for (const mx::TorrentFileContent &c : s.dropContent)
        if (c.index == i) {
            if (origin) *origin = c.origin;
            return c.at;
        }
    return {};
}
// [load-612] when the worker said that the drop began and that it paused the torrent for it, on the tracker's clock (the
// log is written on the worker's thread)
std::atomic<const QElapsedTimer *> g_markClock{nullptr};
std::atomic<qint64> g_dropAt{-1}, g_pausedAt{-1};
QtMessageHandler g_prevHandler = nullptr;
void markHandler(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    if (const QElapsedTimer *clock = g_markClock.load()) {
        qint64 none = -1;
        if (msg.contains(QLatin1String("unwanted files while it runs:"))) g_dropAt.compare_exchange_strong(none, clock->elapsed());
        none = -1;
        if (msg.contains(QLatin1String("paused for the drop:"))) g_pausedAt.compare_exchange_strong(none, clock->elapsed());
    }
    if (g_prevHandler) g_prevHandler(type, ctx, msg);
}
} // namespace

class TstBtDrop : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        mx::registerMetaTypes();
        g_prevHandler = qInstallMessageHandler(markHandler);   // [load-612]
    }
    void dropWhileRunning();
    void crashAt_data();
    void crashAt();
    void badEdit();
    void refusals();
    void heldByAnotherProgram();
    void nameTaken();
    void longName();
    // [frag-611] the review of step 2 (rows of tst_bt_rev2drop, taken over), and a row for each of its points
    void putBackBlockedAtStart();   // D1
    void driveAwayAtStart();        // D2
    void downloadAwayAtStart();     // [btaway-618]
    void untickedNameHeldAtStart(); // [btaway-618]
    void otherDriveAtStart();       // [btaway-618] round 2
    void dataDriveNotedAtFirstStart();
    void removedWhileHeld();
    void pausedWhileHeld();
    void heldOverTwoStarts();
    void startTimerWhileHeld();
    void driveMountedOverAtStart();
    void hungLookHoldsOnlyItsFolder();   // [btaway-618] round 3
    void heldLooksAtMost();              // [btaway-618] round 4
    void tickedWhileHeldMeetsUsersFile();   // [btaway-618] round 3
    void untickedWhileHeldMeetsUsersFile(); // [btaway-618] round 3
    void untickedUnfinishedWhileHeld_data();
    void untickedUnfinishedWhileHeld();     // [btaway-618] review r3
    void finishedOneFileGoneNoFetch();      // [btaway-618] round 6: the general rule
    void spanningFileGone_data();           // [btfix10-618] (1)
    void spanningFileGone();
    void goneNeighbourJudged_data();        // [btfix11-618] the reviewer's HIGH: an excuse never gives a file to the torrent
    void goneNeighbourJudged();
    void finishedFileReplacedNotWritten();  // [btaway-618] round 6
    void finishedFileTruncatedNoFetch();    // [btaway-618] round 6
    void finishedRecheckFetches();          // [btaway-618] round 6: the user's Verify fetches, as before
    void replacedWhileRunningHeld();        // [btaway-618] round 6: the known gap, pinned
    void reviewKeptChangedTickedWrites();   // [btaway-618] review r4: ticking another file of a kept-as-changed torrent
    void keptChangedUntickCheckRetick();    // [btaway-618] round 8d: the reviewer's variant
    void zeroPercentHeldDriveAway();        // [btaway-618] round 6: sweep item 4
    void cutMoveToDriveAway();              // [btaway-618] round 6: sweep item 3
    void heldTakenInAnotherFolder();        // [btaway-618] round 6: Change Destination on a held row
    void heldTakenUsersFileAtName();        // [btaway-618] round 6
    void heldTakenEmptyFolder();            // [btaway-618] round 6
    void heldTakenSomeThere();              // [btaway-618] round 6
    void heldTakenOverRestart();            // [btaway-618] round 6
    void takeMarkIgnoredAtStart_data();
    void takeMarkIgnoredAtStart();          // [btaway-618] 6.18: no take of a torrent (mx::kTorrentTakeOff)
    void damagedRecordChecked_data();
    void damagedRecordChecked();            // [btaway-618] review item 5
    void reviewNoResumeOtherDriveForeign(); // [btaway-618] round 8 review (the reviewer's rows)
    void reviewUntickedNeighbourNotProven();// [btaway-618] round 8 review
    void noResumeOtherKindOurFiles();       // [btaway-618] round 8: the proof without claims
    void noResumeSameDrive();               // [btaway-618] round 8
    void zeroClaimsOurFiles();              // [btaway-618] round 8 (the review of the fix): files there, no piece claimed
    void zeroFilledNeverProven();           // [btaway-618] round 8: another program's preallocated files
    void longerFileFreeName();              // [btaway-618] round 8: a file longer than the torrent's proved nothing
    void isoHeadMiddleForeign();            // [btaway-618] round 8: zeros are never proof (a boundary piece)
    void verifyAfterRightFiles();           // [btaway-618] round 8: the way out of a hold whose files did not prove
    void linkAtNameFreeName();              // [btaway-618] round 8: a link at a file's name is never proof
    void reviewHeaderBytesProveForeign();   // [btaway-618] r8b review (the reviewer's rows)
    void reviewZeroManyFilesCannotTell();   // [btaway-618] r8b review
    void ruleBShares_data();
    void ruleBShares();                     // [btaway-618] r8b review, rule (b)
    void proofFileReplacedAfterRead();      // [btaway-618] r8b review (M1)
    void proofChangedThreeTimes();          // [btaway-618] r8b review (M1)
    void proofDriveChangedDuringRead();     // [btaway-618] r8b review (the surviving mutant)
    void reviewZeroFinishedLostResume();    // [btaway-618] r8b review (H2)
    void proofFileReplacedDuringRead_data();
    void proofFileReplacedDuringRead();     // [btaway-618] round 8c (the reviewer's look: pins before the read)
    void proofFileAppearsDuringRead();      // [btaway-618] round 8c
    void cutBeforeRename();                 // [btaway-618] review item 5
    void sameDriveOtherIdentityKind();      // [btaway-618] review item 4 (the reviewer's row, extended)
    void devTakeMarkInFolderTaken();        // [btaway-618] round 7 review (the reviewer's rows)
    void otherDriveOtherKindWithNames();    // [btaway-618] round 7 review
    void otherKindOnePieceWrong();          // [btaway-618] round 8: the proof of a held torrent's pieces
    void otherDriveSameKindOurFiles();      // [btaway-618] round 8
    void otherDriveSameKindForeign();       // [btaway-618] round 8
    void otherDriveForeignFileNoClaims();   // [btaway-618] round 8 (the review of the fix): a file with no claimed piece
    void heldFolderI2pSwitchWritesNothing();   // [btfix10-618] (0) the reviewer's road
    void wishKeptWithoutResume();           // [btaway-618] round 6
    void heldTakenUsersFileVariants_data(); // [btaway-618] review r6 (the reviewer's row)
    void heldTakenUsersFileVariants();      // [btaway-618] review r6
    void heldTakenInProgressOwn();          // [btaway-618] review r6
    void heldTakenStrayBlockRefused();      // [btaway-618] review r6
    void heldTakeLookOvertakesJudge();      // [btaway-618] review r6 (the reviewer's row)
    void heldTakeRestartDuringJudge();      // [btaway-618] review r6
    void heldTakeResumeDuringJudge();       // [btaway-618] review r6
    void heldTakeSecondTakeDuringJudge();   // [btaway-618] review r6
    void heldTakenOverRestartUsersFile();   // [btaway-618] review r6 (the reviewer's row)
    void heldTakeKilled_data();
    void heldTakeKilled();                  // [btaway-618] review r6
    void heldTakeFolderGoneDuringJudge();     // [btaway-618] review r6 recheck (the reviewer's rows)
    void heldTakenOtherBlocksOfListedPiece(); // [btaway-618] review r6 recheck
    void heldTakenZeroFileOfAnotherProgram(); // [btaway-618] review r6 recheck
    void heldTakenShortFileInListedBlocks();  // [btaway-618] review r6 recheck
    void heldTakenUntickedNeighbour();        // [btaway-618] review r6 recheck
    void heldTakenNoInnerPieceRefused();      // [btaway-618] review r6 re-check
    void heldTakeJudgeLongerThanLook();       // [btaway-618] review r6 re-check
    void heldTakeStaleAnswerDropped();        // [btaway-618] review r6 re-check
    void heldTakeFifoAtNames();               // [btaway-618] review r6 re-check
    void untickedOwnFileKeepsItsName();      // [btaway-618] review
    void untickedOwnFileWithoutOrigin();
    void untickedOwnFileWrittenOverNotTaken();   // [btfix11-618]     // [btaway-618] review
    void freeNameNotAnotherFilesName();      // [btaway-618] review
    void untickedLeftoverJudged_data();      // [btaway-618] round 5
    void untickedLeftoverJudged();
    void removedWhileAside();       // D4
    void removedWithDeleteWhileAside();
    void removedAtStartWhileAside();
    void tickedWhileAside();
    void tickedAtStartWhileAside();
    void movedWhileAside();
    void quitWhileAside();
    void damagedSidecar();          // D3
    void writtenWhileAside();       // D5
    void writtenAtStartWhileAside();
    void neighbourKeepsOrigin();    // D6
    void partialNameTaken_data();   // the review of 385e34e: an incomplete file never gets a visible name
    void partialNameTaken();
    void finishedNothingOnDisk();   // [drop-612] 1: a drop of a finished torrent with none of the files on the disk is answered
    void latePieceInContent_data();   // [drop-612] 3: a whole piece the last resume data does not tell of
    void latePieceInContent();
    void lateEdgeWrittenBack();   // [drop3-612] an edge piece completed after the edges were read is written back
    void trackerStopBeforeStart_data();   // [drop-612] 4: the tracker has the stop before the start
    void trackerStopBeforeStart();
    void stayingBlocksKnown();   // [stay-612] blocks of a file that stays, come after the resume data of the drop
    void writtenBackKeepsOrigin();   // [stay-612] the piece written back after the check is libtorrent's write into b
    void seedClosedBeforeDrop();   // [flakes-618] r2 the seed whose connection ended before the drop is known when it is back
};

void TstBtDrop::dropWhileRunning()
{
    const Pack p = makePack(QStringLiteral("drop1"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;

    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitIdle(d, p.id));
    QVERIFY(waitFor([&] { return d.snap(p.id).peers + d.snap(p.id).seeds > 0; }, 20000));
    const QDateTime aTime = QFileInfo(p.file(p.dl, QStringLiteral("a.bin"))).lastModified();
    const mx::TorrentSnapshot before = d.snap(p.id);
    const int finishedBefore = int(d.finished.count(p.id));
    QVERIFY(!before.finished);
    QVERIFY(QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));

    d.be->dropFiles(p.id, {1});
    // while it runs nothing is shown as lost: the shared piece stays had in every snapshot
    const auto [a0, a1] = piecesOf(before, 0);
    bool lostShown = false;
    QElapsedTimer t;
    t.start();
    while (d.snap(p.id).dropSerial <= before.dropSerial && t.elapsed() < 30000) {
        lostShown = lostShown || !d.snap(p.id).have.testBit(a1);
        QTest::qWait(5);
    }
    const Answer a = playEngine(d, p, before.dropSerial, 1000);
    QVERIFY(a.got);
    QCOMPARE(a.released, QList<int>{1});
    while (d.snap(p.id).dropRunning && t.elapsed() < 60000) {
        lostShown = lostShown || !d.snap(p.id).have.testBit(a1);
        QTest::qWait(5);
    }
    QVERIFY2(!lostShown, "the piece a shares with b was shown as missing");
    QCOMPARE(int(d.finished.count(p.id)), finishedBefore);
    // the seeder is a peer again by itself (the resume data keeps the peers; it left the session for a moment)
    QElapsedTimer back;
    back.start();
    const bool talk = waitFor([&] { return d.snap(p.id).peers + d.snap(p.id).seeds > 0; }, 20000);
    qInfo("peer again after %lld ms (from the end of the drop)", back.elapsed());
    if (!talk) dump(d, p.id, "d");
    QVERIFY2(talk, "the seeder did not come back");
    checkDropped(d, p, aTime, before.checksDone, 0);
    if (QTest::currentTestFailed()) return;

    // c comes: the torrent finishes, b is not made again
    // [load-612] from a second seeder with every file, on another port. Before, the seeder was paused for c to be put in
    // its folder (Windows: libtorrent holds a file open) and resumed: the pause closed its connection to d, and libtorrent
    // dials a peer it was connected to again only after min_reconnect_time (60 s, longer after a failed dial; addPeer does
    // not shorten it). The test waited 60 s: c came after 57.9 and 60.4 s on a busy machine, and not at all when a dial
    // failed meanwhile ("not finished with c", the seeder's three files at 100 %, d's c at the bytes of its edge piece)
    const QString seed2 = p.root + QStringLiteral("/seed2");
    for (const QString &f : {QStringLiteral("a.bin"), p.bName, QStringLiteral("c.bin")}) {
        QDir().mkpath(seed2 + QLatin1Char('/') + kTop);
        QVERIFY(QFile::copy(p.file(p.src, f), p.file(seed2, f)));
    }
    Node s2(p.root + QStringLiteral("/s2"));
    s2.create();
    QVERIFY(s2.start());
    QString err2;
    QCOMPARE(s2.be->addTorrent(QString(), p.tor, seed2, false, {}, &err2), p.id);
    QVERIFY(waitFor([&] { return s2.snap(p.id).finished; }, 60000));
    d.ctl->addPeer(p.id, s2.endpoint());
    QElapsedTimer cTime;
    cTime.start();
    if (!waitFor([&] { return d.snap(p.id).finished; }, 60000)) {
        dump(d, p.id, "d");
        dump(s2, p.id, "s2");
        QFAIL("not finished with c");
    }
    qInfo("c came from the second seeder in %lld ms", cTime.elapsed());
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
    const QBitArray have = d.snap(p.id).have;
    d.destroy();

    Node d2(p.dProfile);
    d2.create();
    QVERIFY(d2.start());
    QVERIFY(waitFor([&] { return d2.snap(p.id).finished; }, 30000));
    QCOMPARE(d2.snap(p.id).have, have);
    QCOMPARE(d2.snap(p.id).checksDone, 0);
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
}

void TstBtDrop::crashAt_data()
{
    QTest::addColumn<int>("step");
    QTest::addColumn<bool>("takenUp");
    QTest::newRow("sidecarWritten") << 1 << false;
    QTest::newRow("noteWritten") << 2 << false;
    QTest::newRow("resumeEdited") << 3 << true;
    QTest::newRow("backInSession") << 4 << true;
    QTest::newRow("afterDelete") << 5 << true;
}

void TstBtDrop::crashAt()
{
    QFETCH(int, step);
    QFETCH(bool, takenUp);
    const Pack p = makePack(QStringLiteral("drop-crash%1").arg(step));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    const QDateTime aTime = QFileInfo(p.file(p.dl, QStringLiteral("a.bin"))).lastModified();

    QProcess child;
    child.setProcessChannelMode(QProcess::ForwardedChannels);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    env.insert(QStringLiteral("MX_TEST_DROP_CRASH_AT"), QString::number(step));
    child.setProcessEnvironment(env);
    child.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--child"), p.dProfile, p.id});
    QVERIFY(child.waitForStarted());
    QVERIFY(waitFor([&] { return child.state() == QProcess::NotRunning; }, 90000));
    QCOMPARE(child.exitCode(), 3);   // the seam, not the end of the child
    // b: there before the delete (at step 4 under another name in its folder while libtorrent came back)
    const QStringList bs = QDir(p.dl + QLatin1Char('/') + kTop).entryList({QStringLiteral("b.bin*"), QStringLiteral(".b.bin*")}, QDir::Files | QDir::Hidden);
    QCOMPARE(bs.size(), step < 5 ? 1 : 0);
    QCOMPARE(bs.value(0) == QLatin1String("b.bin"), step != 4 && step < 5);

    qInfo("a's time: after the download %s, after the child %s", qPrintable(aTime.toString(Qt::ISODateWithMs)),
          qPrintable(QFileInfo(p.file(p.dl, QStringLiteral("a.bin"))).lastModified().toString(Qt::ISODateWithMs)));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    if (takenUp) {
        // the next start takes the drop up: the release again (b already gone after the delete), then the pieces back
        const Answer a = playEngine(d, p, 0, 30000);
        QVERIFY2(a.got && a.released == QList<int>{1}, "released again at the start");
        checkDropped(d, p, aTime, 0, 0);
        return;
    }
    // nothing had changed: everything as before, the note and the sidecar gone; then the drop runs again
    QVERIFY(waitIdle(d, p.id));
    QVERIFY(!QFileInfo::exists(sidecar(p)));
    QVERIFY(!record(p).contains(QStringLiteral("drop")));
    const mx::TorrentSnapshot again = d.snap(p.id);
    const auto [b0, b1] = piecesOf(again, 1);
    for (int q = b0; q <= b1 - 1; ++q) QVERIFY2(again.have.testBit(q), "b's pieces still had");
    QCOMPARE(again.checksDone, 0);
    QTest::qWait(500);
    qInfo("a's time before the drop again %s", qPrintable(QFileInfo(p.file(p.dl, QStringLiteral("a.bin"))).lastModified().toString(Qt::ISODateWithMs)));
    d.be->dropFiles(p.id, {1});
    const Answer a = playEngine(d, p, again.dropSerial, 30000);
    QVERIFY(a.got && a.released == QList<int>{1});
    checkDropped(d, p, aTime, 0, 0);
}

void TstBtDrop::badEdit()
{
    const Pack p = makePack(QStringLiteral("drop-bad"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitIdle(d, p.id));
    const mx::TorrentSnapshot before = d.snap(p.id);
    qputenv("MX_TEST_DROP_BAD_EDIT", "1");
    d.be->dropFiles(p.id, {1});
    const Answer a = playEngine(d, p, before.dropSerial, 30000);
    qunsetenv("MX_TEST_DROP_BAD_EDIT");
    QVERIFY(a.got && a.released == QList<int>{1});
    // the safe way: the whole torrent is checked once, then the shared piece comes back from the sidecar
    const bool unchecked = qEnvironmentVariableIsSet("MX_TEST_DROP_NO_CHECK");
    checkDropped(d, p, QDateTime(), before.checksDone, unchecked ? 0 : 1);
}

void TstBtDrop::refusals()
{
    const Pack p = makePack(QStringLiteral("drop-refused"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    // b without an origin (as if it had been on the disk before): it is not dropped while it runs
    {
        QFile f(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".json"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVariantMap m = QJsonDocument::fromJson(f.readAll()).object().toVariantMap();
        f.close();
        QVariantMap o = m.value(QStringLiteral("origins")).toMap();
        o.remove(QStringLiteral("1"));
        m.insert(QStringLiteral("origins"), o);
        QVariantList absent = m.value(QStringLiteral("absent")).toList();
        absent.removeAll(QVariant(1));
        m.insert(QStringLiteral("absent"), absent);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(QJsonObject::fromVariantMap(m)).toJson());
    }
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitIdle(d, p.id));
    const mx::TorrentSnapshot before = d.snap(p.id);
    d.be->dropFiles(p.id, {1});
    const Answer a = playEngine(d, p, before.dropSerial, 30000);
    QVERIFY(a.got);   // answered: nothing now
    QVERIFY(a.released.isEmpty());
    QVERIFY(QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
    QCOMPARE(d.snap(p.id).have, before.have);
    QVERIFY(!QFileInfo::exists(sidecar(p)));
    QVERIFY(!record(p).contains(QStringLiteral("drop")));
}


// another program holds b open while it is to be deleted (Windows: without sharing the delete, as most programs open a
// file; on Linux and macOS an open file can be deleted, there it goes as usual). The engine cannot delete it and says
// so (dropFilesDone(false)): b stays as it is, the pieces a shares with it are written back, nothing of b is claimed,
// no sidecar or note is left, and the torrent goes on
void TstBtDrop::heldByAnotherProgram()
{
    const Pack p = makePack(QStringLiteral("drop5"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitIdle(d, p.id));
    const mx::TorrentSnapshot before = d.snap(p.id);
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const QByteArray bBytes = [&] { QFile f(b); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }();
    QFile other(b);   // the other program
    QVERIFY(other.open(QIODevice::ReadOnly));
    d.be->dropFiles(p.id, {1});
    QVERIFY(waitFor([&] { return d.snap(p.id).dropSerial > before.dropSerial; }, 30000));
    const mx::TorrentSnapshot rel = d.snap(p.id);
    QCOMPARE(rel.dropReleased, QList<int>{1});
    const bool removed = QFile::remove(b);   // the engine's delete (removeIfProven fails the same way on Windows)
    qInfo("the delete while another program holds the file: %s", removed ? "done" : "refused");
#ifdef Q_OS_WIN
    QVERIFY2(!removed, "Windows deleted a file another program holds open");
#else
    QVERIFY(removed);
#endif
    d.be->dropFilesDone(p.id, removed);
    QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
    other.close();
    const mx::TorrentSnapshot after = d.snap(p.id);
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    const auto [a0, a1] = piecesOf(after, 0);
    const auto [b0, b1] = piecesOf(after, 1);
    for (int q = a0; q <= a1; ++q) QVERIFY2(after.have.testBit(q), qPrintable(QStringLiteral("piece %1 of a").arg(q)));
    // gone: none of b's own pieces is claimed. Kept (Windows: it could not be set aside while libtorrent came back, so the
    // whole torrent was checked after the delete, the safe way): the check found b as it was, its pieces are had again
    for (int q = a1 + 1; q < b1; ++q)
        QVERIFY2(after.have.testBit(q) == !removed, qPrintable(QStringLiteral("piece %1 of b: had %2").arg(q).arg(after.have.testBit(q))));
    QCOMPARE(after.checksDone > before.checksDone, !removed);
    QCOMPARE(b0, a1);
    QVERIFY(!QFileInfo::exists(sidecar(p)));
    QVERIFY(!record(p).contains(QStringLiteral("drop")));
    if (!removed) {   // b as the other program saw it
        QFile f(b);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), bBytes);
    }
    QVERIFY(waitFor([&] { return d.snap(p.id).peers + d.snap(p.id).seeds > 0; }, 20000));
}


int main(int argc, char **argv)
{
    if (argc >= 4 && std::strcmp(argv[1], "--child") == 0) {
        QCoreApplication app(argc, argv);
        mx::registerMetaTypes();
        return runChild(QString::fromLocal8Bit(argv[2]), QString::fromLocal8Bit(argv[3]));
    }
    QCoreApplication app(argc, argv);
    TstBtDrop tc;
    return QTest::qExec(&tc, argc, argv);
}


// [frag-611] a file is set aside under a hidden name while libtorrent comes back; meanwhile somebody makes a new file under
// its name (the seam MX_TEST_DROP_NAME_TAKEN writes it right before the put back). The file that goes is not put back
// over it: it stays where it is, the engine is told that place (TorrentFileContent::at) and decides it there; the new
// file under the name is never touched; nothing is left under the hidden name when the engine took it; the record keeps
// the place until the engine answered
void TstBtDrop::nameTaken()
{
    const Pack p = makePack(QStringLiteral("drop-taken"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    qputenv("MX_TEST_DROP_NAME_TAKEN", "1");
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitIdle(d, p.id));
    const mx::TorrentSnapshot before = d.snap(p.id);
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const mx::FileIdentity bId = mx::fileIdentityOf(b);
    const auto readAll = [](const QString &path) { QFile f(path); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
    d.be->dropFiles(p.id, {1});
    const bool got = waitFor([&] { return d.snap(p.id).dropSerial > before.dropSerial; }, 30000);
    qunsetenv("MX_TEST_DROP_NAME_TAKEN");
    QVERIFY(got);
    const mx::TorrentSnapshot rel = d.snap(p.id);
    QCOMPARE(rel.dropReleased, QList<int>{1});
    QString at;
    for (const mx::TorrentFileContent &c : rel.dropContent)
        if (c.index == 1) at = c.at;
    qInfo("b is at %s", qPrintable(QFileInfo(at).fileName()));
    QVERIFY2(!at.isEmpty() && QFileInfo(at).fileName().startsWith(QLatin1Char('.')) && QFileInfo(at).fileName().contains(QStringLiteral(".octomx-")),
             "the place of b set aside is not told");
    QVERIFY2(mx::fileIdentityOf(at).sameFile(bId), "the file at the place told is not b");
    QCOMPARE(readAll(b), QByteArray("the user's new file"));
    QVERIFY2(record(p).value(QStringLiteral("drop")).toMap().value(QStringLiteral("content")).toList().value(0).toMap().value(QStringLiteral("at")).toString() == at,
             "the record does not keep the place");
    // the engine: b goes from where it is
    QVERIFY(QFile::remove(at));
    d.be->dropFilesDone(p.id, true);
    QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
    QCOMPARE(readAll(b), QByteArray("the user's new file"));
    const QStringList left = QDir(QFileInfo(b).absolutePath()).entryList(QDir::Files | QDir::Hidden);
    for (const QString &n : left) QVERIFY2(!n.contains(QStringLiteral(".octomx-")), qPrintable(QStringLiteral("left: ") + n));
    QVERIFY(!record(p).contains(QStringLiteral("drop")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
}

// [frag-611] b's name is so long (240 characters) that its aside name (".<name>.octomx-<mark8>", 257) does not fit a
// file system's limit of 255: the rename fails, and the safe way follows (b is released as it is, the whole torrent is
// checked after the delete); nothing is left under another name
void TstBtDrop::longName()
{
    QString bName = QStringLiteral("b Sample Show long ");   // after "a.bin" and before "c.bin": file 1 of the torrent
    while (bName.size() < 236) bName += QLatin1Char('x');
    bName += QStringLiteral(".bin");
    QCOMPARE(bName.size(), 240);
    const Pack p = makePack(QStringLiteral("drop-long"), bName);
    QCOMPARE(QString::fromStdString(std::string(lt::load_torrent_buffer(lt::span<const char>(p.tor.constData(), p.tor.size())).ti->layout().file_name(lt::file_index_t(1)))),
             bName);
    QVERIFY2(QFileInfo::exists(p.file(p.src, bName)), "this file system does not take a name of 240 characters");
    {   // a file system that takes the aside name (257 characters) too: nothing to test here
        QFile probe(p.file(p.src, QLatin1Char('.') + bName + QStringLiteral(".octomx-12345678")));
        if (probe.open(QIODevice::WriteOnly)) {
            probe.remove();
            QSKIP("this file system takes a name of 257 characters");
        }
    }
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitIdle(d, p.id));
    const mx::TorrentSnapshot before = d.snap(p.id);
    const QString b = p.file(p.dl, bName);
    QVERIFY(QFileInfo::exists(b));
    d.be->dropFiles(p.id, {1});
    QVERIFY(waitFor([&] { return d.snap(p.id).dropSerial > before.dropSerial; }, 30000));
    const mx::TorrentSnapshot rel = d.snap(p.id);
    QCOMPARE(rel.dropReleased, QList<int>{1});
    QVERIFY2(QFileInfo::exists(b), "b is not under its name at the release");
    QVERIFY2(record(p).value(QStringLiteral("drop")).toMap().value(QStringLiteral("check")).toBool(), "no check of the whole torrent is noted");
    QVERIFY(QFile::remove(b));   // the engine's delete
    d.be->dropFilesDone(p.id, true);
    QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
    const mx::TorrentSnapshot after = d.snap(p.id);
    QVERIFY2(after.checksDone > before.checksDone, "the whole torrent was not checked");
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    const auto [a0, a1] = piecesOf(after, 0);
    for (int q = a0; q <= a1; ++q) QVERIFY2(after.have.testBit(q), qPrintable(QStringLiteral("piece %1 of a").arg(q)));
    for (const QString &n : QDir(QFileInfo(b).absolutePath()).entryList(QDir::Files | QDir::Hidden))
        QVERIFY2(!n.contains(QStringLiteral(".octomx-")), qPrintable(QStringLiteral("left: ") + n.left(40)));
    QVERIFY(!QFileInfo::exists(b));
    QVERIFY(!record(p).contains(QStringLiteral("drop")));
}

// [frag-611] review D1: a kill while b is aside; before the next start a file of the user's at b's name (the user put a
// copy there). b's data is b (its hidden name) and stays the drop's: decided where it is; the engine keeps it here, so it
// gets a free name of its own beside the user's file. Nothing is written into the user's file by OctoMX (the piece a
// shares with b is fetched again, not written back); the add says that libtorrent itself may write into it
void TstBtDrop::putBackBlockedAtStart()
{
    const Pack p = makePack(QStringLiteral("rv-putback"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    QVERIFY(crashChild(p, 4));
    QCOMPARE(asideFiles(p).size(), 1);
    const QString hidden = asidePath(p);
    const mx::FileIdentity bId = mx::fileIdentityOf(hidden);
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    makeFile(b, 9 * kPiece + 777, 99);   // the user's own, same size, other bytes
    const QByteArray mine = sha1File(b);
    // [btaway-618] the seeder stays (as trackers, the DHT or PEX give one in real use): the piece a shares with b comes,
    // and nothing of it may reach the user's file at b's name
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    const Answer a = playEngineKeep(d, p, 0, 60000);
    QVERIFY2(a.got, "no answer");
    QCOMPARE(a.released, QList<int>{1});
    QVERIFY(waitIdle(d, p.id, 90000));
    QTest::qWait(1000);
    qInfo() << "aside now:" << asideFiles(p) << "noted:" << asideNote(p).size() << "drop note:" << record(p).contains(QStringLiteral("drop"));
    QVERIFY2(sha1File(b) == mine, "the user's file at b's name was written into");
    QVERIFY2(asideFiles(p).isEmpty(), "b is left under its hidden name");
    const QString kept = p.file(p.dl, QStringLiteral("b (2).bin"));
    QVERIFY2(mx::fileIdentityOf(kept).sameFile(bId), "b, kept, is not under a free name beside the user's file");
    QVERIFY(!record(p).contains(QStringLiteral("drop")));
}

// [frag-611] review D2: a kill while b is aside; the drive (here: the download folder) is away at the next start, back
// later in the same run: the drop waits (its note and b's entry stay), then it is taken up and ends
void TstBtDrop::driveAwayAtStart()
{
    const Pack p = makePack(QStringLiteral("rv-away"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    QVERIFY(crashChild(p, 4));
    QCOMPARE(asideFiles(p).size(), 1);
    // [btaway-618] the seeder stays (as trackers, the DHT or PEX give one in real use): nothing may be fetched into a new
    // download folder at the place of the one that is away
    const QString away = p.root + QStringLiteral("/dl-away");
    QVERIFY(QDir().rename(p.dl, away));
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QTest::qWait(6000);
        qInfo() << "drive away: drop note" << record(p).contains(QStringLiteral("drop")) << "aside noted" << asideNote(p).size();
        QVERIFY2(asideNote(p).size() == 1, "b's entry is gone while its folder is away");
        QVERIFY2(!QFileInfo::exists(p.dl), "a new download folder was made at the place of the one that is away");   // [btaway-618]
        d.destroy();
    }
    QVERIFY(QDir().rename(away, p.dl));
    // away at the start, back while it runs
    QVERIFY(QDir().rename(p.dl, away));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QTest::qWait(4000);
    QVERIFY2(asideNote(p).size() == 1, "b's entry is gone while its folder is away");
    QVERIFY2(!QFileInfo::exists(p.dl), "a new download folder was made at the place of the one that is away");   // [btaway-618]
    QVERIFY(QDir().rename(away, p.dl));
    const Answer a = playEngine(d, p, d.snap(p.id).dropSerial, 30000);
    qInfo() << "answer with the drive back:" << a.got << a.released;
    QVERIFY2(a.got && a.released == QList<int>{1}, "b not released when its folder is back");
    QVERIFY(waitIdle(d, p.id, 60000));
    QVERIFY(waitFor([&] { return !record(p).contains(QStringLiteral("drop")); }, 30000));
    QVERIFY2(asideFiles(p).isEmpty(), "an aside file left");
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
}

// [btaway-618] a download whose folder is away at a start (a drive not mounted), a peer there: it waits, nothing is made at
// that place, and back it is taken up as it was (no check of it, nothing downloaded again)
void TstBtDrop::downloadAwayAtStart()
{
    const Pack p = makePack(QStringLiteral("away-plain"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 60000));
        d.destroy();
    }
    const QString away = p.root + QStringLiteral("/dl-away");
    QVERIFY(QDir().rename(p.dl, away));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QTest::qWait(5000);
    qInfo() << "held:" << d.snap(p.id).folderWaiting.size() << "checks" << d.snap(p.id).checksDone;
    QVERIFY2(!QFileInfo::exists(p.dl), "a new download folder was made at the place of the one that is away");
    QVERIFY2(!d.snap(p.id).folderWaiting.isEmpty(), "the snapshot does not say that it waits for its folder");
    QVERIFY(QDir().rename(away, p.dl));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up when its folder is back");
    QCOMPARE(d.snap(p.id).checksDone, 0);
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        COMPARE_WRITTEN(p.file(p.dl, f), p.file(p.src, f));
}

// [btaway-618] a file unticked (b), nothing of the torrent downloaded yet; while OctoMX is closed the user puts a file of
// their own at b's name. At the next start, with a peer, a and c are downloaded: the pieces they share with b must not
// reach the user's file
void TstBtDrop::untickedNameHeldAtStart()
{
    const Pack p = makePack(QStringLiteral("unticked-held"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 2}, &err), p.id);
        QVERIFY(waitFor([&] { return d.snap(p.id).hasMetadata; }, 10000));
        QTest::qWait(1500);
        d.destroy();
    }
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    makeFile(b, 9 * kPiece + 777, 98);   // the user's own, same size, other bytes
    const QByteArray mine = sha1File(b);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] {
        const mx::TorrentSnapshot x = d.snap(p.id);
        return x.files.size() == 3 && x.files.at(0).done == x.files.at(0).size && x.files.at(2).done == x.files.at(2).size;
    }, 60000), "a and c not downloaded");
    QTest::qWait(1000);
    QVERIFY2(sha1File(b) == mine, "the user's file at the name of an unticked file was written into");
    const QString freeB = p.file(p.dl, QStringLiteral("b (2).bin"));   // the torrent's b: under a free name, never made (unwanted)
    QVERIFY2(d.snap(p.id).files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(d.snap(p.id).files.at(1).path));
    QVERIFY(!QFileInfo::exists(freeB));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
    // ticked later: downloaded under the free name, the user's file stays as it is
    d.be->setWantedFiles(p.id, {0, 1, 2});
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.files.at(1).done == x.files.at(1).size && x.finished; }, 60000),
             "b not downloaded once ticked");
    QTest::qWait(1000);
    COMPARE_WRITTEN(freeB, p.file(p.src, QStringLiteral("b.bin")));
    QVERIFY2(sha1File(b) == mine, "the user's file was written into once b was ticked");
}

namespace {
// [btaway-618] the record written over while the downloader is closed
bool editRecord(const Pack &p, const std::function<void(QVariantMap &)> &edit)
{
    QFile f(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".json"));
    if (!f.open(QIODevice::ReadOnly)) return false;
    QVariantMap m = QJsonDocument::fromJson(f.readAll()).object().toVariantMap();
    f.close();
    edit(m);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return f.write(QJsonDocument(QJsonObject::fromVariantMap(m)).toJson()) > 0;
}
QByteArray rawFile(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}
// a torrent downloaded whole into p.dl by a downloader that is closed afterwards
bool downloadWhole(Node *s, const Pack &p)
{
    Node d(p.dProfile);
    d.create();
    if (!d.start()) return false;
    QString err;
    if (d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err) != p.id) return false;
    d.ctl->addPeer(p.id, s->endpoint());
    const bool done = waitFor([&] { return d.snap(p.id).finished; }, 60000);
    QTest::qWait(1500);   // the drive of its data noted (a tick after its data came)
    d.destroy();
    return done;
}
} // namespace

// [btaway-618] round 2: the save path is there at a start but on another drive than the one its data was written on,
// without its files: the mount point of a drive not mounted (or a folder made again there, another stick at the same
// letter). Modelled as the delete rules' rows model another drive in its place: the drive noted is not the one there
// now. It waits, nothing is made there; with its files back (the drive mounted) it is taken up (its files checked in
// full: they are on another drive than the noted one, driveMountedOverAtStart) and the drive there is noted
void TstBtDrop::otherDriveAtStart()
{
    const Pack p = makePack(QStringLiteral("held-other-drive"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString dl = QDir::cleanPath(p.dl);
    qInfo() << "noted:" << record(p).value(QStringLiteral("dataDrive")) << record(p).value(QStringLiteral("dataDriveOf"));
    QCOMPARE(record(p).value(QStringLiteral("dataDriveOf")).toString(), dl);   // noted while it ran
    QCOMPARE(record(p).value(QStringLiteral("dataDrive")).toString(), mx::storageRootOf(dl + QStringLiteral("/.")));
    const QString away = p.root + QStringLiteral("/dl-drive");
    QVERIFY(QDir().rename(p.dl, away));
    QVERIFY(QDir().mkpath(p.dl));   // the mount point, empty
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), dl + QStringLiteral("|uuid:0C7A-B618")); }));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QTest::qWait(5000);
    qInfo() << "held:" << d.snap(p.id).folderWaiting << "checks" << d.snap(p.id).checksDone;
    QVERIFY2(QDir(p.dl).isEmpty(), "files were made on the other drive");
    QVERIFY2(!d.snap(p.id).folderWaiting.isEmpty(), "the snapshot does not say that it waits for its folder");
    QVERIFY(QDir().rmdir(p.dl));
    QVERIFY(QDir().rename(away, p.dl));   // its files at that path, still on another drive than the noted one
    // [btaway-618] round 6 (the stricter rule): the drive noted is away: it stays held, also with files at that path (they
    // may be a copy that would go its own way); nothing is checked or written there
    const QByteArray had = sha1File(p.file(p.dl, QStringLiteral("a.bin")));
    const qint64 sentBefore = s->snap(p.id).uploadedSession;
    QTest::qWait(7000);   // more than a look of the held folders
    QVERIFY2(!d.snap(p.id).folderWaiting.isEmpty(), "taken up while the drive noted is away");
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("a.bin"))), had);
    // the way out: Change Destination to the very same folder ("the files are here now"): checked in full there, nothing
    // fetched (they are whole), the drive there noted
    QVERIFY(d.be->takeHeldAt(p.id, p.dl));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up after Change Destination");
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        COMPARE_WRITTEN(p.file(p.dl, f), p.file(p.src, f));
    QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("dataDrive")).toString() == mx::storageRootOf(dl + QStringLiteral("/.")); }, 10000));
    QVERIFY(waitFor([&] { return !record(p).value(QStringLiteral("fullCheck")).toBool(); }, 10000));
    qInfo() << "the seeder sent" << s->snap(p.id).uploadedSession - sentBefore;
    QCOMPARE(s->snap(p.id).uploadedSession, sentBefore);
}

namespace {
// [btaway-618] round 6: a download with data on record and unfinished, that knows no peer: a.bin put in its folder
// before it is added (found by its check), b and c not there
bool partlyThere(const Pack &p)
{
    QDir().mkpath(p.dl + QLatin1Char('/') + kTop);
    if (!QFile::copy(p.file(p.src, QStringLiteral("a.bin")), p.file(p.dl, QStringLiteral("a.bin")))) return false;
    Node d(p.dProfile);
    d.create();
    if (!d.start()) return false;
    QString err;
    if (d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err) != p.id) return false;
    const bool had = waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.files.at(0).done >= 3 * kPiece && x.state != mx::TransferState::Verifying; }, 30000);
    QTest::qWait(2500);   // the drive of its data noted, its resume data written
    const bool unfinished = !d.snap(p.id).finished;
    d.destroy();
    return had && unfinished;
}
// what a seeder has sent in its session, once its count stands still (its status comes once a second)
qint64 sentSettled(Node &s, const QString &id)
{
    qint64 v = -1;
    for (int k = 0; k < 20; ++k) {
        const qint64 x = s.snap(id).uploadedSession;
        if (x == v && x > 0) return x;
        v = x;
        QTest::qWait(1000);
    }
    return v;
}
// [btaway-618] round 6: the seeder sent nothing more in the next ms
bool sentNothingSince(Node &s, const QString &id, qint64 before, int ms)
{
    QTest::qWait(ms);
    const qint64 now = s.snap(id).uploadedSession;
    qInfo() << "the seeder sent" << now - before << "bytes since";
    return now == before;
}
// the downloader's folder taken away (a drive not connected): a start holds it
bool startHeld(Node &d, const Pack &p)
{
    d.create();
    if (!d.start()) return false;
    return waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 15000);
}
} // namespace

// [btaway-618] round 6: "the files are here now". A finished download whose drive is away; the user copied its folder to
// another place and chooses it with Change Destination: its files are taken there (checked in full, nothing on trust,
// nothing fetched: they are whole), the record goes there with its drive; the folder of before, back later with a file
// of the user's at a torrent name, is never touched
void TstBtDrop::heldTakenInAnotherFolder()
{
    const Pack p = makePack(QStringLiteral("held-take-other"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, away));
    const qint64 sentBefore = sentSettled(*s, p.id);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(QDir().rename(away, now));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    const mx::TorrentSnapshot x = d.snap(p.id);
    QVERIFY2(QDir::cleanPath(x.savePath).startsWith(QDir::cleanPath(now)), qPrintable(x.savePath));
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        COMPARE_WRITTEN(p.file(now, f), p.file(p.src, f));
    QVERIFY(waitFor([&] { return !record(p).value(QStringLiteral("fullCheck")).toBool(); }, 10000));
    QCOMPARE(QDir::cleanPath(record(p).value(QStringLiteral("savePath")).toString()), QDir::cleanPath(now));
    QCOMPARE(record(p).value(QStringLiteral("dataDriveOf")).toString(), QDir::cleanPath(now));
    QCOMPARE(record(p).value(QStringLiteral("dataDrive")).toString(), mx::storageRootOf(QDir::cleanPath(now) + QStringLiteral("/.")));
    QCOMPARE(s->snap(p.id).uploadedSession, sentBefore);   // checked, not fetched
    // the folder of before comes back, a file of the user's at a torrent name: it is not touched
    makeFile(p.file(p.dl, QStringLiteral("a.bin")), 3 * kPiece + 5000, 77);
    const QByteArray mine = sha1File(p.file(p.dl, QStringLiteral("a.bin")));
    QTest::qWait(7000);
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("a.bin"))), mine);
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
    d.destroy();
    Node e(p.dProfile);   // the next start: there
    e.create();
    QVERIFY(e.start());
    QVERIFY(waitFor([&] { const mx::TorrentSnapshot y = e.snap(p.id); return y.folderWaiting.isEmpty() && y.finished && y.state != mx::TransferState::Verifying; }, 30000));
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("a.bin"))), mine);
}

// [btaway-618] round 6: in the folder chosen, a file at a torrent name is the user's (same size, other bytes): every file
// there is judged before anything is written; the user's keeps its name and is never written into, the torrent's takes
// a free name beside it; the torrent's own files there are counted
void TstBtDrop::heldTakenUsersFileAtName()
{
    const Pack p = makePack(QStringLiteral("held-take-users"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, away));
    QVERIFY(QDir().mkpath(now + QLatin1Char('/') + kTop));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("a.bin")), p.file(now, QStringLiteral("a.bin"))));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("c.bin")), p.file(now, QStringLiteral("c.bin"))));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    makeFile(b, 9 * kPiece + 777, 99);   // the user's own
    const QByteArray mine = sha1File(b);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    // [btaway-618] round 6 (the general rule): a finished torrent: what the check finds missing (b, and the pieces a and c
    // share with it) is not fetched by itself
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying
                                                                       && x.filesMissing; }, 40000), "not taken up in the folder chosen");
    QTest::qWait(1000);
    mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "taken:" << x.files.at(1).path << "done" << x.files.at(0).done << x.files.at(1).done << x.files.at(2).done;
    QVERIFY2(x.files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(x.files.at(1).path));
    // (a and c are judged somebody else's too: their edge pieces share bytes with the user's b; they take free names)
    QCOMPARE(sha1File(b), mine);
    QVERIFY(record(p).value(QStringLiteral("names")).toMap().contains(QStringLiteral("1")));
    // [btaway-618] round 6 (the general rule): finished, its b missing now: nothing fetched by itself, the user's Resume
    // fetches it from a peer into the free name; the user's file stays as it is
    const qint64 before = sentSettled(*s, p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(sentNothingSince(*s, p.id, before, 8000), "fetched by itself");
    QVERIFY(d.snap(p.id).filesMissing);
    QVERIFY(!QFileInfo::exists(p.file(now, QStringLiteral("b (2).bin"))));
    d.be->setSeedingPaused(p.id, false);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "the torrent's b not downloaded");
    QTest::qWait(1000);
    COMPARE_WRITTEN(p.file(now, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
    QCOMPARE(sha1File(b), mine);
}

// [btaway-618] review r6: as heldTakenUsersFileAtName, with other files of the user's at b's name in the folder chosen
// ("Nothing is moved or copied, and files that do not belong to this download are not touched"):
//   "longer": the torrent's b and more bytes after it (the user's longer cut): not the torrent's, never written into;
//   "same first pieces": the size of the torrent's b, its first two pieces the torrent's and the rest the user's (another
//      cut of the same film, an edit of the file): bytes the torrent cannot account for, so not the torrent's: it keeps
//      its name and its bytes, the torrent's b takes a free name and is fetched there
// (the reviewer's row, taken into this tree; its XFAIL is gone with the fix)
void TstBtDrop::heldTakenUsersFileVariants_data()
{
    QTest::addColumn<QString>("kind");
    QTest::newRow("longer") << QStringLiteral("longer");
    QTest::newRow("same first pieces") << QStringLiteral("same first pieces");
}

void TstBtDrop::heldTakenUsersFileVariants()
{
    QFETCH(QString, kind);
    const Pack p = makePack(QStringLiteral("held-take-users-") + QString(kind).replace(QLatin1Char(' '), QLatin1Char('-')));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, away));
    QVERIFY(QDir().mkpath(now + QLatin1Char('/') + kTop));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("a.bin")), p.file(now, QStringLiteral("a.bin"))));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("c.bin")), p.file(now, QStringLiteral("c.bin"))));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    {
        QFile src(p.file(p.src, QStringLiteral("b.bin")));
        QVERIFY(src.open(QIODevice::ReadOnly));
        QByteArray bytes = src.readAll();
        if (kind == QLatin1String("longer")) {
            bytes.append(QByteArray(4321, 'x'));
        } else {
            for (qsizetype k = 2 * kPiece; k < bytes.size(); ++k) bytes[k] = char((k * 31 + 7) & 0xff);
        }
        QFile f(b);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(bytes), bytes.size());
    }
    const QByteArray mine = sha1File(b);
    const qint64 mineSize = QFileInfo(b).size();
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    QVERIFY2(d.snap(p.id).files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(d.snap(p.id).files.at(1).path));
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "the torrent's b not downloaded");
    QTest::qWait(1000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << kind << ": the torrent's b is" << x.files.at(1).path << "; the user's file" << QFileInfo(b).size() << "bytes (was" << mineSize << ")";
    QVERIFY2(sha1File(b) == mine && QFileInfo(b).size() == mineSize, "the user's file at the torrent's name was written into");
    COMPARE_WRITTEN(p.file(now, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
}

namespace {
// [btaway-618] review r6: the pieces inside b (a is 3 pieces + 5000 bytes: b begins in piece 3, shared with a)
constexpr qint64 kASize = 3 * kPiece + 5000;
constexpr int kHalfPiece = 5;    // half written: blocks 0 and 1, as its resume data lists them
constexpr int kEmptyPiece = 7;   // not written: zeros
qint64 inB(int piece) { return qint64(piece) * kPiece - kASize; }
// the downloaded torrent made "in progress" as a stop leaves one: piece 5 half written (its resume data lists blocks 0
// and 1 of it as written, its blocks 2 and 3 are zeros), piece 7 not written (zeros); neither had. A stray block of
// bytes in piece 7 (stray): bytes the torrent never wrote
bool makeInProgress(const Pack &p, bool stray)
{
    const QString resume = p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume");
    QFile f(resume);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray raw = f.readAll();
    f.close();
    lt::error_code ec;
    lt::add_torrent_params rp = lt::read_resume_data(lt::span<char const>(raw.constData(), raw.size()), ec);
    if (ec || rp.have_pieces.size() <= kEmptyPiece) return false;
    rp.have_pieces.clear_bit(lt::piece_index_t(kHalfPiece));
    rp.have_pieces.clear_bit(lt::piece_index_t(kEmptyPiece));
    rp.verified_pieces.clear();
    rp.flags &= ~lt::torrent_flags::seed_mode;
    lt::bitfield blocks(kPiece / lt::default_block_size, false);
    blocks.set_bit(0);
    blocks.set_bit(1);
    rp.unfinished_pieces[lt::piece_index_t(kHalfPiece)] = blocks;
    const std::vector<char> out = lt::write_resume_data_buf(rp);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(out.data(), qint64(out.size())) != qint64(out.size())) return false;
    f.close();
    QFile b(p.file(p.dl, QStringLiteral("b.bin")));
    if (!b.open(QIODevice::ReadWrite)) return false;
    const QByteArray zeros(kPiece, '\0');
    if (!b.seek(inB(kHalfPiece) + 2 * lt::default_block_size) || b.write(zeros.constData(), 2 * lt::default_block_size) != 2 * lt::default_block_size) return false;
    if (!b.seek(inB(kEmptyPiece)) || b.write(zeros) != kPiece) return false;
    if (stray && (!b.seek(inB(kEmptyPiece) + lt::default_block_size + 100) || b.write(QByteArray(1000, 'Z')) != 1000)) return false;
    // [btaway-618] round 6: a download in progress, not a finished one (Record::complete)
    return editRecord(p, [](QVariantMap &m) { m.insert(QStringLiteral("complete"), false); });
}
} // namespace

// [btaway-618] review r6: Change Destination of a held download that was in progress (pieces not whole, their blocks as
// its resume data lists them): its own file is taken (judged the torrent's: every byte its pieces, zeros, or the blocks
// listed), it goes on there; nothing it had whole is fetched again (what a full check cannot count, the blocks of a piece
// not whole, may be)
void TstBtDrop::heldTakenInProgressOwn()
{
    const Pack p = makePack(QStringLiteral("held-take-progress"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(makeInProgress(p, false));
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, now));
    const qint64 before = sentSettled(*s, p.id);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    QVERIFY2(!d.snap(p.id).files.at(1).path.endsWith(QStringLiteral("b (2).bin")), "its own file in progress was refused");
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "not finished there");
    QTest::qWait(1000);
    COMPARE_WRITTEN(p.file(now, QStringLiteral("b.bin")), p.file(p.src, QStringLiteral("b.bin")));
    QVERIFY(!QFileInfo::exists(p.file(now, QStringLiteral("b (2).bin"))));
    const qint64 sent = s->snap(p.id).uploadedSession - before;
    qInfo() << "the seeder sent" << sent << "bytes for the two pieces it lacked";
    QVERIFY2(sent <= 2 * kPiece + lt::default_block_size, "more than the pieces it lacked was fetched");
}

// [btaway-618] review r6: the same with one stray block of bytes the torrent never wrote (not its piece, not zeros, not a
// block its resume data lists): somebody else's. It keeps its name and its bytes, the torrent's b takes a free name and
// is fetched whole there, nothing of it is noted as the torrent's; Remove with Delete Files afterwards deletes the
// torrent's "b (2).bin", never b.bin
void TstBtDrop::heldTakenStrayBlockRefused()
{
    const Pack p = makePack(QStringLiteral("held-take-stray"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(makeInProgress(p, true));
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, now));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    const QByteArray mine = sha1File(b);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    QVERIFY2(d.snap(p.id).files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(d.snap(p.id).files.at(1).path));
    QVERIFY(!record(p).value(QStringLiteral("leftOwn")).toMap().contains(QStringLiteral("1")));
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "the torrent's b not downloaded");
    QTest::qWait(1000);
    COMPARE_WRITTEN(p.file(now, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
    QCOMPARE(sha1File(b), mine);
    d.be->removeTorrent(p.id, true);
    QVERIFY2(waitFor([&] { return !QFileInfo::exists(p.file(now, QStringLiteral("b (2).bin"))); }, 20000), "the torrent's b (2).bin was not deleted");
    QTest::qWait(1000);
    QVERIFY2(QFileInfo::exists(b), "the user's b.bin was deleted");
    QCOMPARE(sha1File(b), mine);
}

namespace {
// [btaway-618] review r6: a take whose judge is held (the seam MX_TEST_JUDGE_HOLD, for the folder `now` alone): the user's
// own file at b's name in the folder chosen; a whole a and c there. (Review r6 re-check: a FIFO at a name no longer holds
// a judge: it is never opened)
QString judgeHold(const Pack &p) { return p.root + QStringLiteral("/judge-hold"); }
bool takeWithHeldJudge(const Pack &p, const QString &now, QByteArray *mine)
{
    const QString away = p.root + QStringLiteral("/dl-away");
    if (!QDir().rename(p.dl, away) || !QDir().mkpath(now + QLatin1Char('/') + kTop)) return false;
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("c.bin")})
        if (!QFile::copy(p.file(away, f), p.file(now, f))) return false;
    const QString b = p.file(now, QStringLiteral("b.bin"));
    makeFile(b, 9 * kPiece + 777, 99);   // the user's own
    *mine = sha1File(b);
    makeFile(judgeHold(p) + QLatin1Char('.') + QFileInfo(now).fileName(), 4, 1);
    qputenv("MX_TEST_JUDGE_HOLD", QFile::encodeName(judgeHold(p)));
    return true;
}
// let the judge of the take into `now` go
bool letJudgeGo(const Pack &p, const QString &now)
{
    return QFile::remove(judgeHold(p) + QLatin1Char('.') + QFileInfo(now).fileName());
}
} // namespace

// [btaway-618] review r6 (the reviewer's row, taken into this tree; its XFAIL is gone with the fix): Change Destination on
// a held torrent: the files in the folder chosen must be judged before it is added. The look at held folders also looks
// at the new folder (folderWait is the new folder) and finds it there on its drive: it must not add the torrent while the
// judge runs (lookHeldFolders passes over a torrent in m_judges; releaseTorrent refuses a take that is not judged). The
// judge is held by a FIFO at c's name; the user's own file is at b's name
void TstBtDrop::heldTakeLookOvertakesJudge()
{
    const Pack p = makePack(QStringLiteral("held-take-race"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString now = p.root + QStringLiteral("/copied");
    QByteArray mine;
    QVERIFY(takeWithHeldJudge(p, now, &mine));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    // the judge waits at c; nothing may add the torrent meanwhile (a look at held folders every 10 s)
    const bool added = waitFor([&] { return d.snap(p.id).folderWaiting.isEmpty(); }, 15000);
    qInfo() << "added while its files were not judged yet:" << added;
    QVERIFY(letJudgeGo(p, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3; }, 20000), "not added after the judge");
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    (void)waitFor([&] { return d.snap(p.id).finished; }, 40000);
    QTest::qWait(1000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "finished" << x.finished << "; b is" << x.files.at(1).path << "; the user's b written into:" << (sha1File(b) != mine);
    QVERIFY2(!added && sha1File(b) == mine, "the torrent was added in the folder chosen before its files were judged");
    QVERIFY2(x.files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(x.files.at(1).path));
}

// [btaway-618] review r6: OctoMX closed while the files of a take are judged (the judge held): the next start holds it in
// the folder taken and judges again (Record::takePending); never added unjudged: the user's b keeps its bytes, the
// torrent's b takes a free name
void TstBtDrop::heldTakeRestartDuringJudge()
{
    if (mx::kTorrentTakeOff)
        QSKIP("[btaway-618] 6.18: a start ignores a take's mark (mx::kTorrentTakeOff; takeMarkIgnoredAtStart)");
    const Pack p = makePack(QStringLiteral("held-take-restart-judge"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString now = p.root + QStringLiteral("/copied");
    QByteArray mine;
    QVERIFY(takeWithHeldJudge(p, now, &mine));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    {
        Node d(p.dProfile);
        QVERIFY(startHeld(d, p));
        QVERIFY(d.be->takeHeldAt(p.id, now));
        QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("takePending")).toBool(); }, 5000));
        QTest::qWait(2000);
        d.destroy();
    }
    QVERIFY(letJudgeGo(p, now));   // (the judge of the closed session ends on its own)
    QVERIFY(record(p).value(QStringLiteral("takePending")).toBool());
    QVERIFY(!record(p).value(QStringLiteral("names")).toMap().contains(QStringLiteral("1")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY2(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 5000), "not held at the start");
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3; }, 30000), "not judged again");
    QVERIFY2(d.snap(p.id).files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(d.snap(p.id).files.at(1).path));
    QVERIFY(!record(p).value(QStringLiteral("takePending")).toBool());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "the torrent's b not downloaded");
    QTest::qWait(1000);
    QCOMPARE(sha1File(b), mine);
    COMPARE_WRITTEN(p.file(now, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
}

// [btaway-618] review r6: Resume and Verify on the row while the files of a take are judged: kept for after the add, the
// torrent is not added before the judge answers
void TstBtDrop::heldTakeResumeDuringJudge()
{
    const Pack p = makePack(QStringLiteral("held-take-resume-judge"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString now = p.root + QStringLiteral("/copied");
    QByteArray mine;
    QVERIFY(takeWithHeldJudge(p, now, &mine));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QTest::qWait(500);
    d.be->resumeTorrent(p.id);
    d.be->recheck(p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(!waitFor([&] { return d.snap(p.id).folderWaiting.isEmpty(); }, 12000), "added by Resume or Verify before its files were judged");
    QVERIFY(letJudgeGo(p, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3; }, 20000), "not added after the judge");
    QVERIFY2(d.snap(p.id).files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(d.snap(p.id).files.at(1).path));
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "the torrent's b not downloaded");
    QTest::qWait(1000);
    QCOMPARE(sha1File(b), mine);
}

// [btaway-618] review r6: a second Change Destination while the files of the first are judged: the first judge's answer
// is dropped; the torrent goes to the second folder, judged there; the first folder is never touched
void TstBtDrop::heldTakeSecondTakeDuringJudge()
{
    const Pack p = makePack(QStringLiteral("held-take-second"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString first = p.root + QStringLiteral("/first");
    QByteArray mine;
    QVERIFY(takeWithHeldJudge(p, first, &mine));
    const QString second = p.root + QStringLiteral("/second");   // a whole copy, the user's own file at b's name too
    QVERIFY(QDir().mkpath(second + QLatin1Char('/') + kTop));
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("c.bin")})
        QVERIFY(QFile::copy(p.file(p.root + QStringLiteral("/dl-away"), f), p.file(second, f)));
    makeFile(p.file(second, QStringLiteral("b.bin")), 9 * kPiece + 777, 98);
    const QByteArray mine2 = sha1File(p.file(second, QStringLiteral("b.bin")));
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, first));
    QTest::qWait(1000);
    QVERIFY(d.be->takeHeldAt(p.id, second));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3; }, 20000), "not added after the second judge");
    QVERIFY2(QDir::cleanPath(d.snap(p.id).savePath).startsWith(QDir::cleanPath(second)), qPrintable(d.snap(p.id).savePath));
    QVERIFY2(d.snap(p.id).files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(d.snap(p.id).files.at(1).path));
    QVERIFY(letJudgeGo(p, first));   // the first judge answers now: dropped
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "not downloaded in the second folder");
    QTest::qWait(1000);
    QCOMPARE(sha1File(p.file(second, QStringLiteral("b.bin"))), mine2);
    QCOMPARE(sha1File(p.file(first, QStringLiteral("b.bin"))), mine);
    QVERIFY(!QFileInfo::exists(p.file(first, QStringLiteral("b (2).bin"))));
    QVERIFY(QDir::cleanPath(d.snap(p.id).savePath).startsWith(QDir::cleanPath(second)));
}

#ifdef Q_OS_LINUX
namespace {
// [btaway-618] review r6: what a kill leaves: the profile's files as they are at this moment (copied while it runs), put
// back after the close (whatever the close wrote is gone, as after a kill)
bool copyTree(const QString &from, const QString &to)
{
    QDirIterator it(from, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString f = it.next();
        const QString dst = to + f.mid(from.size());
        if (!QDir().mkpath(QFileInfo(dst).absolutePath()) || !QFile::copy(f, dst))
            return false;
    }
    return true;
}
} // namespace
#endif

// [btaway-618] review r6 (the reviewer's row, taken into this tree; its XFAIL is gone with the fix): OctoMX closed right
// after Change Destination with the user's own file at b's name (wanted) in the folder chosen: the take's write holds
// takePending with the new folder, the drive is noted only with the judge's answer: the next start holds it and judges
// again; the user's b is never written into
void TstBtDrop::heldTakenOverRestartUsersFile()
{
    if (mx::kTorrentTakeOff)
        QSKIP("[btaway-618] 6.18: a start ignores a take's mark (mx::kTorrentTakeOff; takeMarkIgnoredAtStart)");
    const Pack p = makePack(QStringLiteral("held-take-restart-users"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, away));
    QVERIFY(QDir().mkpath(now + QLatin1Char('/') + kTop));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("a.bin")), p.file(now, QStringLiteral("a.bin"))));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("c.bin")), p.file(now, QStringLiteral("c.bin"))));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    makeFile(b, 9 * kPiece + 777, 99);   // the user's own
    const QByteArray mine = sha1File(b);
    {
        Node d(p.dProfile);
        QVERIFY(startHeld(d, p));
        QVERIFY(d.be->takeHeldAt(p.id, now));
        QVERIFY(waitFor([&] { return QDir::cleanPath(record(p).value(QStringLiteral("savePath")).toString()) == QDir::cleanPath(now); }, 5000));
        d.destroy();
    }
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished; }, 60000), "not taken up at the next start");
    QTest::qWait(1000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "after the start: b is" << x.files.at(1).path << "; the user's b written into:" << (sha1File(b) != mine);
    QCOMPARE(sha1File(b), mine);
    QVERIFY2(x.files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(x.files.at(1).path));
}

void TstBtDrop::heldTakeKilled_data()
{
    QTest::addColumn<int>("at");
    QTest::newRow("after the take's write") << 0;   // the judge not started yet (MX_TEST_JUDGE_HOLD)
    QTest::newRow("during the judge") << 1;         // the judge reading (a FIFO at c's name)
    QTest::newRow("after the judge's write") << 2;  // its answer written, not added yet
}

// [btaway-618] review r6: OctoMX killed at each point of a take (the profile's files as they were at that moment), with the
// user's own file at b's name (wanted) in the folder chosen: the next start finds either "taken: judge again" or "judged,
// with its answer", never the new folder on its drive without either: the user's b is never written into (sha1)
void TstBtDrop::heldTakeKilled()
{
    if (mx::kTorrentTakeOff)
        QSKIP("[btaway-618] 6.18: a start ignores a take's mark (mx::kTorrentTakeOff; takeMarkIgnoredAtStart)");
#ifndef Q_OS_LINUX
    QSKIP("the profile copied while it runs (Linux)");
#else
    QFETCH(int, at);
    const Pack p = makePack(QStringLiteral("held-take-killed-%1").arg(at));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString now = p.root + QStringLiteral("/copied");
    QByteArray mine;
    QVERIFY(takeWithHeldJudge(p, now, &mine));   // the judge held before it reads
    const QString b = p.file(now, QStringLiteral("b.bin"));
    if (at == 1) {   // the judge started, slow (MX_TEST_JUDGE_SLOW_MS)
        QVERIFY(letJudgeGo(p, now));
        qputenv("MX_TEST_JUDGE_SLOW_MS", "30000");
    } else if (at == 2) {
        QVERIFY(letJudgeGo(p, now));
    }
    const auto unhold = qScopeGuard([&] { qunsetenv("MX_TEST_JUDGE_HOLD"); qunsetenv("MX_TEST_JUDGE_SLOW_MS"); letJudgeGo(p, now); });
    const QString killed = p.root + QStringLiteral("/profile-at-kill");
    {
        Node d(p.dProfile);
        QVERIFY(startHeld(d, p));
        QVERIFY(d.be->takeHeldAt(p.id, now));
        if (at < 2) {
            QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("takePending")).toBool(); }, 5000));
            QTest::qWait(500);
        } else {
            QVERIFY(waitFor([&] { const QVariantMap r = record(p); return QDir::cleanPath(r.value(QStringLiteral("savePath")).toString()) == QDir::cleanPath(now)
                                                                      && !r.value(QStringLiteral("takePending")).toBool(); }, 10000));
        }
        QVERIFY(copyTree(p.dProfile, killed));
        const QVariantMap r = record(p);
        qInfo() << "killed with: takePending" << r.value(QStringLiteral("takePending")).toBool() << "names" << r.value(QStringLiteral("names"))
                << "dataDriveOf" << r.value(QStringLiteral("dataDriveOf")).toString().endsWith(QStringLiteral("/copied"));
        if (at < 2)
            QVERIFY(r.value(QStringLiteral("dataDriveOf")).toString() != QDir::cleanPath(now));   // its drive is not noted before the answer
        d.destroy();
    }
    QVERIFY(QDir(p.dProfile).removeRecursively());
    QVERIFY(copyTree(killed, p.dProfile));
    qunsetenv("MX_TEST_JUDGE_SLOW_MS");
    letJudgeGo(p, now);   // (the judge of the killed session ends on its own)
    QCOMPARE(sha1File(b), mine);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3; }, 30000), "not taken up at the next start");
    QVERIFY2(d.snap(p.id).files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(d.snap(p.id).files.at(1).path));
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "the torrent's b not downloaded");
    QTest::qWait(1000);
    QCOMPARE(sha1File(b), mine);
    QVERIFY(!record(p).value(QStringLiteral("takePending")).toBool());
    QCOMPARE(QDir::cleanPath(record(p).value(QStringLiteral("dataDriveOf")).toString()), QDir::cleanPath(now));
#endif
}

// [btaway-618] review r6 recheck (the reviewer's row): the folder taken goes away while its files are judged (the stick
// pulled out again, the share gone): the judge finds none of its files there. Its answer must not add the torrent into a
// folder that is not there (libtorrent would make it again at that place: the mount point, and fetch everything into it,
// what the hold is for); it waits for that folder as before
void TstBtDrop::heldTakeFolderGoneDuringJudge()
{
    const Pack p = makePack(QStringLiteral("held-take-gone-judge"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, away));
    QVERIFY(QDir().mkpath(now + QLatin1Char('/') + kTop));
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        QVERIFY(QFile::copy(p.file(away, f), p.file(now, f)));
    const QString hold = p.root + QStringLiteral("/judge-hold");
    makeFile(hold, 4, 1);
    qputenv("MX_TEST_JUDGE_HOLD", QFile::encodeName(hold));
    const auto unhold = qScopeGuard([&] { qunsetenv("MX_TEST_JUDGE_HOLD"); QFile::remove(hold); });
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("takePending")).toBool(); }, 5000));
    const QString gone = p.root + QStringLiteral("/copied-gone");
    QVERIFY(QDir().rename(now, gone));   // the folder taken goes away during the judge
    QFile::remove(hold);                 // the judge reads now: nothing there
    QTest::qWait(12000);                 // its answer, and a look at held folders
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QTest::qWait(10000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "after the judge: waiting for" << x.folderWaiting << "; the folder taken made again:" << QFileInfo::exists(now)
            << "; files there:" << QFileInfo::exists(p.file(now, QStringLiteral("b.bin"))) << "; record dataDrive"
            << record(p).value(QStringLiteral("dataDrive")).toString() << "takePending" << record(p).value(QStringLiteral("takePending")).toBool();
    QVERIFY2(!QFileInfo::exists(now), "the folder taken, gone during the judge, was made again at its place");
    QVERIFY2(!x.folderWaiting.isEmpty(), "added while the folder taken is not there");
    QVERIFY(record(p).value(QStringLiteral("takePending")).toBool());
    QVERIFY(QDir::cleanPath(record(p).value(QStringLiteral("dataDriveOf")).toString()) != QDir::cleanPath(now));
    // [btaway-618] review r6 re-check: the folder back on its drive: judged again, then added there
    QVERIFY(QDir().rename(gone, now));
    if (mx::kTorrentTakeOff) {   // [btaway-618] 6.18: the look starts no judge: it stays held (never added unjudged)
        QTest::qWait(15000);
        QVERIFY2(!d.snap(p.id).folderWaiting.isEmpty(), "added without its judge");
        return;
    }
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot y = d.snap(p.id); return y.folderWaiting.isEmpty() && y.files.size() == 3; }, 40000),
             "not judged again and added once the folder taken was back");
    QVERIFY(!record(p).value(QStringLiteral("takePending")).toBool());
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "not seeding from the folder taken");
}

// [btaway-618] review r6 recheck (the reviewer's row): as heldTakenStrayBlockRefused, the bytes the torrent never wrote in
// a block of the piece its resume data lists as half written (piece 5: blocks 0 and 1 listed, the stray in block 2):
// rule (b) explains only the listed blocks: somebody else's, never written into, not in leftOwn
void TstBtDrop::heldTakenOtherBlocksOfListedPiece()
{
    const Pack p = makePack(QStringLiteral("held-take-otherblocks"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(makeInProgress(p, false));
    {
        QFile f(p.file(p.dl, QStringLiteral("b.bin")));
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.seek(inB(kHalfPiece) + 2 * lt::default_block_size + 100));
        QCOMPARE(f.write(QByteArray(1000, 'Q')), qint64(1000));
    }
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, now));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    const QByteArray mine = sha1File(b);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    QVERIFY2(d.snap(p.id).files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(d.snap(p.id).files.at(1).path));
    QVERIFY(!record(p).value(QStringLiteral("leftOwn")).toMap().contains(QStringLiteral("1")));
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "the torrent's b not downloaded");
    QTest::qWait(1000);
    QCOMPARE(sha1File(b), mine);
}

// [btaway-618] review r6 recheck (the reviewer's row): at b's name in the folder chosen, a file of nothing but zeros of
// b's size that the torrent never wrote (another program's preallocated download, a placeholder): no piece of it hashes
// right and its resume data claims nothing in it. With no proof that it is the torrent's it should be taken as not
// there (the torrent's b at a free name), never written into, and never deleted by Remove with Delete Files
void TstBtDrop::heldTakenZeroFileOfAnotherProgram()
{
    const Pack p = makePack(QStringLiteral("held-take-zeros"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, away));
    QVERIFY(QDir().mkpath(now + QLatin1Char('/') + kTop));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("a.bin")), p.file(now, QStringLiteral("a.bin"))));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("c.bin")), p.file(now, QStringLiteral("c.bin"))));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    {
        QFile f(b);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QVERIFY(f.resize(9 * kPiece + 777));   // another program's: preallocated, sparse
    }
    const QByteArray zeros = sha1File(b);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    const QString bPath = d.snap(p.id).files.at(1).path;
    const bool own = record(p).value(QStringLiteral("leftOwn")).toMap().contains(QStringLiteral("1"));
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "the torrent's b not downloaded");
    QTest::qWait(1000);
    const bool written = sha1File(b) != zeros;
    d.be->removeTorrent(p.id, true);
    QTest::qWait(5000);
    const bool deleted = !QFileInfo::exists(b);
    qInfo() << "the zero file: the torrent's b is" << bPath << "; noted as the torrent's (leftOwn):" << own << "; written into:" << written
            << "; deleted by Remove with Delete Files:" << deleted;
    QVERIFY2(bPath.endsWith(QStringLiteral("b (2).bin")) && !written && !deleted,
             "a zero file the torrent never wrote was taken for the torrent's (written into, deleted with it)");
}

// [btaway-618] review r6 recheck (the reviewer's row): the cost of the rule "every byte accounted for" for a download with a
// file unticked (b: a and c downloaded, b's shares of the pieces it shares with a and c in the part file). Its whole
// folder is where the user says, part file and all: a and c are its own and whole. Their edge pieces cannot be hashed
// (b is not there), so each is refused as somebody else's and fetched whole again under a free name beside itself
void TstBtDrop::heldTakenUntickedNeighbour()
{
    const Pack p = makePack(QStringLiteral("held-take-unticked"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 2}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.finished; }, 60000));
        QTest::qWait(2500);
        d.destroy();
    }
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, now));   // the whole folder, part file and all
    const qint64 before = sentSettled(*s, p.id);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    (void)waitFor([&] { return d.snap(p.id).finished; }, 60000);
    QTest::qWait(1000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    const qint64 sent = sentSettled(*s, p.id) - before;
    qInfo() << "unticked neighbour: a is" << x.files.at(0).path << "; c is" << x.files.at(2).path << "; fetched again" << sent << "bytes";
    QVERIFY2(!x.files.at(0).path.endsWith(QStringLiteral("a (2).bin")) && !x.files.at(2).path.endsWith(QStringLiteral("c (2).bin")),
             "its own whole files were refused for an edge piece shared with an unticked file");
    QVERIFY2(sent <= 2 * kPiece, "its own whole files were fetched again");
}

namespace {
// [btaway-618] review r6 recheck: the downloaded torrent's resume data made to list `piece` as not whole, with `blocks`
// written (as a stop in the middle of that piece leaves it)
bool listUnfinished(const Pack &p, int piece, const QList<int> &blocks)
{
    const QString resume = p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume");
    QFile f(resume);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray raw = f.readAll();
    f.close();
    lt::error_code ec;
    lt::add_torrent_params rp = lt::read_resume_data(lt::span<char const>(raw.constData(), raw.size()), ec);
    if (ec || rp.have_pieces.size() <= piece) return false;
    rp.have_pieces.clear_bit(lt::piece_index_t(piece));
    rp.verified_pieces.clear();
    rp.flags &= ~lt::torrent_flags::seed_mode;
    lt::bitfield bits(kPiece / lt::default_block_size, false);
    for (int k : blocks) bits.set_bit(k);
    rp.unfinished_pieces[lt::piece_index_t(piece)] = bits;
    const std::vector<char> out = lt::write_resume_data_buf(rp);
    return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(out.data(), qint64(out.size())) == qint64(out.size());
}
} // namespace

// [btaway-618] review r6 recheck (the reviewer's row): the weakest file rule (b) takes. Its last resume data lists piece 3
// (a's last 5000 bytes, then b's first 60536) as not whole with blocks 0 to 2 written; at b's name in the folder chosen
// the user's own short file (40000 bytes of their own: a subtitle, a note, of the torrent file's name). Every byte of it
// lies in a block the resume data lists: taken for the torrent's without one byte checked; the check after fails piece 3
// and the fetch writes the torrent's b over the user's file
void TstBtDrop::heldTakenShortFileInListedBlocks()
{
    const Pack p = makePack(QStringLiteral("held-take-listed"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(listUnfinished(p, 3, {0, 1, 2}));
    QVERIFY(QFile::remove(p.file(p.dl, QStringLiteral("b.bin"))));
    makeFile(p.file(p.dl, QStringLiteral("b.bin")), 40000, 55);   // the user's own
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, now));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    const QByteArray mine = sha1File(b);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    const QString bPath = d.snap(p.id).files.at(1).path;
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "the torrent's b not downloaded");
    QTest::qWait(1000);
    qInfo() << "the user's short file: the torrent's b is" << bPath << "; the user's file written into:" << (sha1File(b) != mine)
            << "; its size now" << QFileInfo(b).size();
    QVERIFY2(sha1File(b) == mine, "a file of the user's taken for the torrent's on its resume data's word alone was written into");
}

// [btaway-618] review r6 re-check: a judge longer than one look at held folders (10 s; MX_TEST_JUDGE_SLOW_MS: 15 s): the
// look passes over a torrent whose judge runs (m_judges): it is judged once and added; never started again for ever
void TstBtDrop::heldTakeJudgeLongerThanLook()
{
    const Pack p = makePack(QStringLiteral("held-take-slow"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString now = p.root + QStringLiteral("/copied");
    QByteArray mine;
    QVERIFY(takeWithHeldJudge(p, now, &mine));
    QVERIFY(letJudgeGo(p, now));
    qputenv("MX_TEST_JUDGE_SLOW_MS", "15000");
    const auto unslow = qScopeGuard([] { qunsetenv("MX_TEST_JUDGE_SLOW_MS"); });
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3; }, 45000),
             "a judge longer than a look was started again (never answered)");
    QVERIFY2(d.snap(p.id).files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(d.snap(p.id).files.at(1).path));
    QCOMPARE(sha1File(p.file(now, QStringLiteral("b.bin"))), mine);
}

// [btaway-618] review r6 re-check: Remove (files kept) while the files of a take are judged, then the same torrent added
// again elsewhere: the old judge's answer is dropped (removeTorrent forgets it; takeJudged takes only the answer of the
// take now: Torrent::takeGen): nothing of the folder taken is noted for the new add, which stays where it was added
void TstBtDrop::heldTakeStaleAnswerDropped()
{
    const Pack p = makePack(QStringLiteral("held-take-stale"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString now = p.root + QStringLiteral("/copied");
    QByteArray mine;
    QVERIFY(takeWithHeldJudge(p, now, &mine));
    const auto unhold = qScopeGuard([&] { letJudgeGo(p, now); qunsetenv("MX_TEST_JUDGE_HOLD"); });
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QTest::qWait(1000);
    d.be->removeTorrent(p.id, false);
    QVERIFY(waitFor([&] { return d.snap(p.id).id.isEmpty(); }, 10000));
    const QString other = p.root + QStringLiteral("/elsewhere");
    QVERIFY(QDir().mkpath(other));
    QString err;
    QCOMPARE(d.be->addTorrent(QString(), p.tor, other, false, {}, &err), p.id);
    QVERIFY(letJudgeGo(p, now));
    QTest::qWait(3000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "the add after the removal:" << x.savePath << "; leftOwn" << record(p).value(QStringLiteral("leftOwn")) << "; names" << record(p).value(QStringLiteral("names"));
    QVERIFY2(QDir::cleanPath(x.savePath) == QDir::cleanPath(other), qPrintable(x.savePath));
    QVERIFY(record(p).value(QStringLiteral("leftOwn")).toMap().isEmpty());
    QVERIFY(!record(p).value(QStringLiteral("names")).toMap().contains(QStringLiteral("1")));
    QCOMPARE(sha1File(p.file(now, QStringLiteral("b.bin"))), mine);
}

// [btaway-618] review r6 re-check: a FIFO at b's name and one at c's in the folder chosen (a device, a pipe: never opened,
// they would hold the judge for ever): the judge answers at once: b and c are not the torrent's (free names), a is
void TstBtDrop::heldTakeFifoAtNames()
{
#ifndef Q_OS_LINUX
    QSKIP("a FIFO");
#else
    const Pack p = makePack(QStringLiteral("held-take-fifo"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, away));
    QVERIFY(QDir().mkpath(now + QLatin1Char('/') + kTop));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("a.bin")), p.file(now, QStringLiteral("a.bin"))));
    for (const QString &f : {QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        QVERIFY(::mkfifo(QFile::encodeName(p.file(now, f)).constData(), 0600) == 0);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3; }, 20000),
             "the judge held by a FIFO");
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "FIFOs: a" << x.files.at(0).path << "b" << x.files.at(1).path << "c" << x.files.at(2).path;
    QVERIFY2(slashed(x.files.at(0).path).endsWith(QStringLiteral("/a.bin")), qPrintable(x.files.at(0).path));
    QVERIFY2(x.files.at(1).path.endsWith(QStringLiteral("b (2).bin")), qPrintable(x.files.at(1).path));
    QVERIFY2(x.files.at(2).path.endsWith(QStringLiteral("c (2).bin")), qPrintable(x.files.at(2).path));
    QFileInfo fb(p.file(now, QStringLiteral("b.bin")));
    QVERIFY(fb.exists() && !fb.isFile());   // still the FIFO
#endif
}

// [btaway-618] round 6: an unfinished download, Change Destination to an empty folder: it starts there from nothing (what
// the record had is not taken on trust), the folder of before is never touched when it comes back
void TstBtDrop::heldTakenEmptyFolder()
{
    const Pack p = makePack(QStringLiteral("held-take-empty"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(partlyThere(p));
    const QString away = p.root + QStringLiteral("/dl-away");
    const QString now = p.root + QStringLiteral("/empty");
    QVERIFY(QDir().rename(p.dl, away));
    QVERIFY(QDir().mkpath(now));
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    QTest::qWait(1000);
    QCOMPARE(d.snap(p.id).files.at(0).done, 0);   // nothing on trust
    QVERIFY(QDir().rename(away, p.dl));   // the folder of before is back
    const QByteArray had = sha1File(p.file(p.dl, QStringLiteral("a.bin")));
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "not downloaded in the folder chosen");
    QTest::qWait(1000);
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        COMPARE_WRITTEN(p.file(now, f), p.file(p.src, f));
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("a.bin"))), had);
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("c.bin"))));
}

// [btaway-618] round 6: an unfinished download, some of its files in the folder chosen (its own a, a whole c the user had
// from elsewhere), b not there. Review r6 re-check (the edge rule): a's last piece and c's first are shared with b, which
// is not there, and cannot be judged; every piece wholly inside a and c hashes right: they are the torrent's (their names
// kept); their edge shares are checked after the add and fetched if they fail (here they are right: nothing of a or c
// is fetched again beyond those edge pieces)
void TstBtDrop::heldTakenSomeThere()
{
    const Pack p = makePack(QStringLiteral("held-take-some"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(partlyThere(p));
    const QString now = p.root + QStringLiteral("/moved");
    QVERIFY(QDir().rename(p.dl, now));
    QVERIFY(QFile::copy(p.file(p.src, QStringLiteral("c.bin")), p.file(now, QStringLiteral("c.bin"))));
    const QByteArray a0 = sha1File(p.file(now, QStringLiteral("a.bin"))), c0 = sha1File(p.file(now, QStringLiteral("c.bin")));
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    const mx::TorrentSnapshot x = d.snap(p.id);
    QVERIFY2(slashed(x.files.at(0).path).endsWith(QStringLiteral("/a.bin")), qPrintable(x.files.at(0).path));
    QVERIFY2(slashed(x.files.at(2).path).endsWith(QStringLiteral("/c.bin")), qPrintable(x.files.at(2).path));
    QVERIFY(x.files.at(0).done >= x.files.at(0).size - kPiece && x.files.at(2).done >= x.files.at(2).size - kPiece);
    const qint64 before = sentSettled(*s, p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "not downloaded");
    QTest::qWait(500);
    const qint64 sent = sentSettled(*s, p.id) - qMax<qint64>(0, before);
    qInfo() << "some there: sent" << sent << "bytes; b is" << (9 * kPiece + 777);
    QVERIFY2(sent <= 9 * kPiece + 777 + 2 * kPiece, "a or c fetched again beyond their edge pieces");
    COMPARE_WRITTEN(p.file(now, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    COMPARE_WRITTEN(p.file(now, QStringLiteral("b.bin")), p.file(p.src, QStringLiteral("b.bin")));
    COMPARE_WRITTEN(p.file(now, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
    QVERIFY(!QFileInfo::exists(p.file(now, QStringLiteral("a (2).bin"))) && !QFileInfo::exists(p.file(now, QStringLiteral("c (2).bin"))));
    Q_UNUSED(a0);
    Q_UNUSED(c0);
}

// [btaway-618] review r6 re-check (the edge rule's other side): as heldTakenSomeThere, with the user's own file of a's size
// at a's name (no piece wholly inside it hashes right) and b not there: its edge piece cannot be judged, its inner pieces
// are wrong: not the torrent's: it keeps its name and bytes, the torrent's a takes a free name
void TstBtDrop::heldTakenNoInnerPieceRefused()
{
    const Pack p = makePack(QStringLiteral("held-take-noinner"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(partlyThere(p));
    const QString now = p.root + QStringLiteral("/moved");
    QVERIFY(QDir().rename(p.dl, now));
    const QString a = p.file(now, QStringLiteral("a.bin"));
    QVERIFY(QFile::remove(a));
    makeFile(a, 3 * kPiece + 5000, 71);   // the user's own, a's size
    const QByteArray mine = sha1File(a);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QVERIFY(d.be->takeHeldAt(p.id, now));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up in the folder chosen");
    QVERIFY2(d.snap(p.id).files.at(0).path.endsWith(QStringLiteral("a (2).bin")), qPrintable(d.snap(p.id).files.at(0).path));
    QVERIFY(!record(p).value(QStringLiteral("leftOwn")).toMap().contains(QStringLiteral("0")));
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "not downloaded");
    QTest::qWait(500);
    QCOMPARE(sha1File(a), mine);
}

// [btaway-618] round 6: OctoMX closed right after Change Destination (before the files were judged): the next start goes
// on in the folder chosen (written before anything else), with its full check. Review r6: the files there are judged
// again at that start (Record::takePending): a, damaged in one piece, is not proven the torrent's (a copy of its own
// file damaged is fetched again under a free name, not repaired in place): it keeps its bytes, the torrent's a is
// "a (2).bin"
void TstBtDrop::heldTakenOverRestart()
{
    if (mx::kTorrentTakeOff)
        QSKIP("[btaway-618] 6.18: a start ignores a take's mark (mx::kTorrentTakeOff; takeMarkIgnoredAtStart)");
    const Pack p = makePack(QStringLiteral("held-take-restart"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    sp.reset();   // nothing to repair it from: what the check finds is what is seen
    {   // a piece of a differs in the copy: found by the full check
        QFile f(p.file(p.dl, QStringLiteral("a.bin")));
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(kPiece + 100));
        QVERIFY(f.write(QByteArray(64, 'x')) == 64);
    }
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, now));
    const QByteArray damaged = sha1File(p.file(now, QStringLiteral("a.bin")));
    {
        Node d(p.dProfile);
        QVERIFY(startHeld(d, p));
        QVERIFY(d.be->takeHeldAt(p.id, now));
        d.destroy();
    }
    QCOMPARE(QDir::cleanPath(record(p).value(QStringLiteral("savePath")).toString()), QDir::cleanPath(now));
    QVERIFY(record(p).value(QStringLiteral("fullCheck")).toBool());
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not taken up at the next start");
    QTest::qWait(1000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "after the start: a" << x.files.at(0).path << "done" << x.files.at(0).done << "of" << x.files.at(0).size << "finished" << x.finished;
    QVERIFY2(x.files.at(0).done < x.files.at(0).size, "the piece that differs was taken on trust");
    QVERIFY2(x.files.at(0).path.endsWith(QStringLiteral("a (2).bin")), qPrintable(x.files.at(0).path));   // judged (again) at the start
    QCOMPARE(sha1File(p.file(now, QStringLiteral("a.bin"))), damaged);
    QVERIFY(x.files.at(1).done >= x.files.at(1).size - kPiece);   // (the piece b shares with the torrent's a)
    QVERIFY(!record(p).value(QStringLiteral("takePending")).toBool());
}

// [btaway-618] 6.18 (mx::kTorrentTakeOff): a record with a take's mark (only a development build writes one) at a start:
// the mark is ignored and cleared, no judge; the ordinary path for the folder in its record: there, it is added and checked
// in full (the piece that differs is found; nothing is renamed: no judge); not there, it is held until it is back
void TstBtDrop::takeMarkIgnoredAtStart_data()
{
    QTest::addColumn<bool>("there");
    QTest::newRow("its folder there") << true;
    QTest::newRow("its folder not there") << false;
}

void TstBtDrop::takeMarkIgnoredAtStart()
{
    QFETCH(bool, there);
    const Pack p = makePack(QStringLiteral("take-mark-%1").arg(int(there)));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    sp.reset();
    {   // a piece of a differs: only a full check finds it
        QFile f(p.file(p.dl, QStringLiteral("a.bin")));
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(kPiece + 100));
        QVERIFY(f.write(QByteArray(64, 'x')) == 64);
    }
    QVERIFY(editRecord(p, [](QVariantMap &m) {
        m.insert(QStringLiteral("takePending"), true);
        m.insert(QStringLiteral("fullCheck"), true);
        // [btaway-618] round 8: not finished (a finished one's changed file is judged at the start: r6b's rule)
        m.insert(QStringLiteral("complete"), false);
    }));
    const QString away = p.root + QStringLiteral("/dl-away");
    if (!there) QVERIFY(QDir().rename(p.dl, away));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY2(waitFor([&] { return !record(p).value(QStringLiteral("takePending")).toBool(); }, 5000), "the mark stayed");
    if (!there) {
        QTest::qWait(3000);
        QCOMPARE(QDir::cleanPath(d.snap(p.id).folderWaiting), QDir::cleanPath(p.dl));
        QVERIFY(!d.snap(p.id).takePending);
        QVERIFY(!QFileInfo::exists(p.dl));   // nothing made there
        QVERIFY(QDir().rename(away, p.dl));
    }
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not added");
    QTest::qWait(1000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "a" << x.files.at(0).path << "done" << x.files.at(0).done << "of" << x.files.at(0).size;
    QVERIFY2(slashed(x.files.at(0).path).endsWith(QStringLiteral("/a.bin")), qPrintable(x.files.at(0).path));   // no judge, no free name
    QVERIFY2(x.files.at(0).done < x.files.at(0).size, "the piece that differs was taken on trust (no full check)");
    QVERIFY(!x.takePending);
}

// [btaway-618] review item 5: a record that is there and is no record (empty, zeroed or cut short: a cut while it was
// written) with resume data: restored from its resume data with a new record and nothing of the resume data taken on
// trust: checked in full (a piece that differs on the disk is found), a record that reads again; its files untouched
void TstBtDrop::damagedRecordChecked_data()
{
    QTest::addColumn<int>("how");
    QTest::newRow("empty") << 0;
    QTest::newRow("zeroed") << 1;
    QTest::newRow("cut short") << 2;
}

void TstBtDrop::damagedRecordChecked()
{
    QFETCH(int, how);
    const Pack p = makePack(QStringLiteral("damaged-record-%1").arg(how));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    sp.reset();
    {   // a piece of a differs (zeroed by a disk that lied): only a full check finds it
        QFile f(p.file(p.dl, QStringLiteral("a.bin")));
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(kPiece + 100));
        QVERIFY(f.write(QByteArray(64, '\0')) == 64);
    }
    const QString dir = p.dProfile + QStringLiteral("/bt/torrents/") + p.id;
    QFile rf(dir + QStringLiteral(".json"));
    QVERIFY(rf.open(QIODevice::ReadOnly));
    const QByteArray was = rf.readAll();
    rf.close();
    const QByteArray bad = how == 0 ? QByteArray() : how == 1 ? QByteArray(was.size(), '\0') : was.left(was.size() / 2);
    QVERIFY(rf.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(rf.write(bad), qint64(bad.size()));
    rf.close();
    const QByteArray c = sha1File(p.file(p.dl, QStringLiteral("c.bin")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.state != mx::TransferState::Verifying; }, 40000),
             "not restored");
    QTest::qWait(1000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "a done" << x.files.at(0).done << "of" << x.files.at(0).size << "; finished" << x.finished;
    QVERIFY2(!x.finished && x.files.at(0).done < x.files.at(0).size, "its resume data was taken on trust");
    QCOMPARE(x.files.at(2).done, x.files.at(2).size);   // what is whole is counted
    QVERIFY2(!record(p).isEmpty() && record(p).value(QStringLiteral("id")).toString() == p.id, "no record that reads again");
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("c.bin"))), c);
    // its record may have said "no row": with a peer that has it all, nothing is fetched by itself; its row's Resume fetches
    s = startSeeder(sp, p);
    QVERIFY(s);
    d.ctl->addPeer(p.id, s->endpoint());
    QTest::qWait(6000);
    QVERIFY2(d.snap(p.id).files.at(0).done < d.snap(p.id).files.at(0).size, "fetched by itself without its row");
    d.be->resumeTorrent(p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "its row's Resume did not fetch what it lacks");
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
}

// [btaway-618] review item 5: a write without a sync is no longer done in place: a cut between the write of the new file
// and its rename (MX_TEST_STOP_BEFORE_RENAME) leaves the old file whole; the next write puts the new one in its place
void TstBtDrop::cutBeforeRename()
{
    const QString root = freshDir(QStringLiteral("cut-before-rename"));
    const QString f = root + QStringLiteral("/rec.json");
    QVERIFY(mx::bt::writeFileAtomic(f, QByteArray("{\"old\": true}"), nullptr, true));
    qputenv("MX_TEST_STOP_BEFORE_RENAME", "/rec.json");
    const bool wrote = mx::bt::writeFileAtomic(f, QByteArray("{\"new\": true}"), nullptr, false);
    qunsetenv("MX_TEST_STOP_BEFORE_RENAME");
    QVERIFY(wrote);
    QFile in(f);
    QVERIFY(in.open(QIODevice::ReadOnly));
    QCOMPARE(in.readAll(), QByteArray("{\"old\": true}"));   // the old one, whole
    in.close();
    QCOMPARE(QDir(root).entryList(QDir::Files).size(), 2);   // and the new one beside it (left by the cut)
    QVERIFY(mx::bt::writeFileAtomic(f, QByteArray("{\"new\": true}"), nullptr, false));
    QVERIFY(in.open(QIODevice::ReadOnly));
    QCOMPARE(in.readAll(), QByteArray("{\"new\": true}"));
}

// [btaway-618] review item 4 (the reviewer's row, extended): the same drive noted by another kind of identity than it reads
// now ("fsid:" against "uuid:": a sandbox, a container, udev late): they cannot be told apart (mx::compareIdentities:
// CannotTell). Round 8: its files there: the pieces it had are read (the proof), every one hashes right: released, the
// note written again in the kind read now. Its files not there: it waits
void TstBtDrop::sameDriveOtherIdentityKind()
{
    const Pack p = makePack(QStringLiteral("held-id-kind"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    sp.reset();
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + (kind == QLatin1String("uuid") ? QStringLiteral("|fsid:5eed618") : QStringLiteral("|uuid:5EED-0618"));
    qInfo() << "noted" << noted << "; noted again as" << other;
    QVERIFY(mx::compareIdentities(other, noted) == mx::IdentityMatch::CannotTell);
    // its files not there (the folder there, empty): it waits
    const QString away = p.root + QStringLiteral("/dl-away");
    QVERIFY(QDir().rename(p.dl, away));
    QVERIFY(QDir().mkpath(p.dl));
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QTest::qWait(4000);
        QVERIFY2(!d.snap(p.id).folderWaiting.isEmpty(), "released with none of its files there");
        d.destroy();
    }
    QCOMPARE(record(p).value(QStringLiteral("dataDrive")).toString(), other);
    // its files there: released, checked in full, noted in the kind read now
    QVERIFY(QDir(p.dl).removeRecursively());
    QVERIFY(QDir().rename(away, p.dl));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 40000),
             "the same drive, with its files there, is held as another drive");
    QVERIFY2(waitFor([&] { return record(p).value(QStringLiteral("dataDrive")).toString() == noted; }, 10000),
             qPrintable(record(p).value(QStringLiteral("dataDrive")).toString()));
}

namespace {
// [btaway-618] round 8: a start of the downloader with a seeder there: held for its folder after the proof of its pieces
// (the log line), nothing sent by the seeder, nothing in the session, the note as it was
bool heldAfterProof(const Pack &p, Node &s, const QString &note, const char *answer = "are not its data")
{
    // the proof ran and said so (a row that only waited would pass without it)
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QString::fromLatin1(answer)));
    const qint64 before = sentSettled(s, p.id);
    Node d(p.dProfile);
    d.create();
    if (!d.start()) return false;
    d.ctl->addPeer(p.id, s.endpoint());
    d.be->resumeTorrent(p.id);
    if (!waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 10000)) { qWarning("not held"); return false; }
    QTest::qWait(8000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    const qint64 sent = s.snap(p.id).uploadedSession - before;
    qInfo() << "held after the proof: waiting for" << x.folderWaiting << "; sent by the seeder" << sent << "; note" << record(p).value(QStringLiteral("dataDrive")).toString();
    const bool ok = !x.folderWaiting.isEmpty() && sent == 0 && record(p).value(QStringLiteral("dataDrive")).toString() == note
                    && x.folderNotProven && !x.folderProving;   // round 8: its row's tip says so
    d.destroy();
    return ok;
}
} // namespace

namespace {
// [btaway-618] round 8: the downloaded torrent's resume data claims no piece with bytes of b (pieces 3 to 12): what a
// download that fetched a and c first leaves
bool claimOnly(const Pack &p, const std::function<bool(int)> &keep);
bool claimNothingOfB(const Pack &p)
{
    return claimOnly(p, [](int k) { return k < 3 || k > 12; });
}
// the resume data claims only the pieces `keep` says (a download in progress: Record::complete false)
bool claimOnly(const Pack &p, const std::function<bool(int)> &keep)
{
    const QString resume = p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume");
    QFile f(resume);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray raw = f.readAll();
    f.close();
    lt::error_code ec;
    lt::add_torrent_params rp = lt::read_resume_data(lt::span<char const>(raw.constData(), raw.size()), ec);
    if (ec || rp.have_pieces.size() <= 12) return false;
    for (int k = 0; k < rp.have_pieces.size(); ++k)
        if (!keep(k))
            rp.have_pieces.clear_bit(lt::piece_index_t(k));
    rp.verified_pieces.clear();
    rp.unfinished_pieces.clear();
    rp.flags &= ~lt::torrent_flags::seed_mode;
    const std::vector<char> out = lt::write_resume_data_buf(rp);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(out.data(), qint64(out.size())) != qint64(out.size())) return false;
    f.close();
    return editRecord(p, [](QVariantMap &m) { m.insert(QStringLiteral("complete"), false); });   // a download in progress (round 6)
}
} // namespace

// [btaway-618] round 7 review (the reviewer's row): the record a development build's take left when OctoMX closed before
// the judge answered (the take still runs here through the backend: the worker's takeHeldAt is not behind the switch).
// That record already holds the folder taken (savePath), takePending and fullCheck; at b's name in that folder the user's
// own file, which the judge would have refused. A start of 6.18 clears the mark and "takes the ordinary path for the folder
// in its record": the folder taken, there: added, checked in full, and what fails is fetched into the user's file
void TstBtDrop::devTakeMarkInFolderTaken()
{
    const Pack p = makePack(QStringLiteral("dev-take-mark"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    const QString now = p.root + QStringLiteral("/copied");
    QVERIFY(QDir().rename(p.dl, away));
    QVERIFY(QDir().mkpath(now + QLatin1Char('/') + kTop));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("a.bin")), p.file(now, QStringLiteral("a.bin"))));
    QVERIFY(QFile::copy(p.file(away, QStringLiteral("c.bin")), p.file(now, QStringLiteral("c.bin"))));
    const QString b = p.file(now, QStringLiteral("b.bin"));
    makeFile(b, 9 * kPiece + 777, 99);   // the user's own, b's size
    const QByteArray mine = sha1File(b);
    const QString hold = p.root + QStringLiteral("/judge-hold");
    makeFile(hold, 4, 1);
    qputenv("MX_TEST_JUDGE_HOLD", QFile::encodeName(hold));
    const auto unhold = qScopeGuard([&] { qunsetenv("MX_TEST_JUDGE_HOLD"); QFile::remove(hold); });
    {
        Node d(p.dProfile);
        QVERIFY(startHeld(d, p));
        QVERIFY(d.be->takeHeldAt(p.id, now));   // as a development build's Change Destination did
        QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("takePending")).toBool(); }, 5000));
        QTest::qWait(500);
        d.destroy();
    }
    qunsetenv("MX_TEST_JUDGE_HOLD");
    QFile::remove(hold);
    const QVariantMap r = record(p);
    qInfo() << "the record left: savePath" << r.value(QStringLiteral("savePath")).toString().endsWith(QStringLiteral("/copied"))
            << "takePending" << r.value(QStringLiteral("takePending")).toBool() << "fullCheck" << r.value(QStringLiteral("fullCheck")).toBool();
    QCOMPARE(sha1File(b), mine);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    // [btaway-618] round 8: a take that never happened: back in its folder of before the take (away: it waits for it),
    // the mark cleared, fullCheck kept; nothing is added at the folder taken
    QVERIFY(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 10000));
    QTest::qWait(6000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "after a 6.18 start: waiting for" << x.folderWaiting << "; save" << x.savePath << "; b is" << (x.files.size() == 3 ? x.files.at(1).path : QString())
            << "; the user's b written into:" << (sha1File(b) != mine);
    QVERIFY2(sha1File(b) == mine, "the user's file at a torrent name in the folder of a take never judged was written into");
    QCOMPARE(QDir::cleanPath(x.folderWaiting), QDir::cleanPath(p.dl));
    const QVariantMap after = record(p);
    QCOMPARE(QDir::cleanPath(after.value(QStringLiteral("savePath")).toString()), QDir::cleanPath(p.dl));
    QVERIFY(!after.value(QStringLiteral("takePending")).toBool());
    QVERIFY(after.value(QStringLiteral("fullCheck")).toBool());
    QCOMPARE(after.value(QStringLiteral("dataDrive")).toString(), r.value(QStringLiteral("dataDrive")).toString());
    QVERIFY(!QFileInfo::exists(p.file(now, QStringLiteral("b (2).bin"))));
}

// [btaway-618] round 7 review (the reviewer's row): "CannotTell with its files there releases" when the drive at the
// noted place is ANOTHER drive. The record notes the drive by one kind ("fsid:" of a drive that is not this one; on
// Windows every note of before 6.18: "guid:"), the drive there now reads in another ("uuid:"; "serial:"): CannotTell. At
// the torrent's names on it, the files of somebody else (same names, same sizes, other bytes: another stick at the same
// letter with the same folders). "Its files there" is told by names alone: released, checked in full, and every piece
// that fails is fetched into those files
void TstBtDrop::otherDriveOtherKindWithNames()
{
    const Pack p = makePack(QStringLiteral("other-drive-kind"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    // another drive, noted in the other kind
    const QString other = mx::normalizedRoot(noted) + (kind == QLatin1String("uuid") ? QStringLiteral("|fsid:0badd71e") : QStringLiteral("|uuid:0BAD-D71E"));
    QVERIFY(mx::compareIdentities(other, noted) == mx::IdentityMatch::CannotTell);
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    // the other drive's files at the torrent's names (same sizes, other bytes)
    makeFile(p.file(p.dl, QStringLiteral("a.bin")), 3 * kPiece + 5000, 81);
    makeFile(p.file(p.dl, QStringLiteral("b.bin")), 9 * kPiece + 777, 82);
    makeFile(p.file(p.dl, QStringLiteral("c.bin")), 5 * kPiece + 31, 83);
    const QByteArray a0 = sha1File(p.file(p.dl, QStringLiteral("a.bin"))), b0 = sha1File(p.file(p.dl, QStringLiteral("b.bin")));
    QVERIFY(heldAfterProof(p, *s, other));
    QVERIFY2(sha1File(p.file(p.dl, QStringLiteral("a.bin"))) == a0 && sha1File(p.file(p.dl, QStringLiteral("b.bin"))) == b0,
             "the files of another drive at the torrent's names were written into (CannotTell released it)");
}

// [btaway-618] round 8: the same drive read in another kind (CannotTell), its own files there, but one piece it had is
// wrong now (a byte changed): not proven: held, nothing fetched or written
void TstBtDrop::otherKindOnePieceWrong()
{
    const Pack p = makePack(QStringLiteral("other-kind-wrong"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + (kind == QLatin1String("uuid") ? QStringLiteral("|fsid:5eed618") : QStringLiteral("|uuid:5EED-0618"));
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    {
        QFile f(p.file(p.dl, QStringLiteral("b.bin")));
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(4 * kPiece + 10));
        QVERIFY(f.write("Z", 1) == 1);
    }
    const QByteArray b0 = sha1File(p.file(p.dl, QStringLiteral("b.bin")));
    QVERIFY(heldAfterProof(p, *s, other));
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("b.bin"))), b0);
}

// [btaway-618] round 8: another value of the same kind (Different: on Windows the same stick named anew on another
// computer or after a reinstall), the torrent's real files there, a download in progress: proven, released, the note
// written in what is read now, it goes on
void TstBtDrop::otherDriveSameKindOurFiles()
{
    const Pack p = makePack(QStringLiteral("other-drive-ours"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(makeInProgress(p, false));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(mx::compareIdentities(other, noted) == mx::IdentityMatch::Different);
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 40000),
             "its own files on a drive noted by another value: not proven, or the download did not go on");
    QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("dataDrive")).toString() == noted; }, 10000));
    QTest::qWait(500);
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("b.bin")), p.file(p.src, QStringLiteral("b.bin")));
}

// [btaway-618] round 8: another value of the same kind (Different), another drive's files at the torrent's names (same
// sizes, other bytes): held, 0 bytes written, the note kept
void TstBtDrop::otherDriveSameKindForeign()
{
    const Pack p = makePack(QStringLiteral("other-drive-foreign"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(mx::compareIdentities(other, noted) == mx::IdentityMatch::Different);
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    makeFile(p.file(p.dl, QStringLiteral("a.bin")), 3 * kPiece + 5000, 71);
    makeFile(p.file(p.dl, QStringLiteral("b.bin")), 9 * kPiece + 777, 72);
    makeFile(p.file(p.dl, QStringLiteral("c.bin")), 5 * kPiece + 31, 73);
    const QByteArray a0 = sha1File(p.file(p.dl, QStringLiteral("a.bin"))), b0 = sha1File(p.file(p.dl, QStringLiteral("b.bin"))),
                     c0 = sha1File(p.file(p.dl, QStringLiteral("c.bin")));
    QVERIFY(heldAfterProof(p, *s, other));
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("a.bin"))), a0);
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("b.bin"))), b0);
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("c.bin"))), c0);
}

// [btfix10-618] (0) an unfinished torrent held for its folder (another drive noted; somebody else's files at its names, of
// the same sizes: not proven) that the user switches to I2P "only", and back. The move must not add it anywhere as if its
// folder were its own: nothing is written into those files (the switch is refused while it waits for its folder)
void TstBtDrop::heldFolderI2pSwitchWritesNothing()
{
    const Pack p = makePack(QStringLiteral("held-i2p-switch"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [](int k) { return k < 3; }));   // a download in progress (pieces of a only)
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    makeFile(p.file(p.dl, QStringLiteral("a.bin")), 3 * kPiece + 5000, 81);
    makeFile(p.file(p.dl, QStringLiteral("b.bin")), 9 * kPiece + 777, 82);
    makeFile(p.file(p.dl, QStringLiteral("c.bin")), 5 * kPiece + 31, 83);
    const QByteArray a0 = sha1File(p.file(p.dl, QStringLiteral("a.bin"))), b0 = sha1File(p.file(p.dl, QStringLiteral("b.bin"))),
                     c0 = sha1File(p.file(p.dl, QStringLiteral("c.bin")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("are not its data")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    static_cast<mx::bt::BtPlugin *>(d.plugin.get())->setI2pSwitchDelay(0, 0);
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return !x.folderWaiting.isEmpty() && x.folderNotProven; }, 30000),
             "not held after the proof");
    const bool only = d.be->setTorrentI2pMode(p.id, mx::I2pMode::Only);
    qInfo("the switch to \"only\" of a torrent held for its folder: %s", only ? "done" : "refused");
    if (only) {   // and back to the normal network, where the seed is
        QTest::qWait(3000);
        QVERIFY(d.be->setTorrentI2pMode(p.id, mx::I2pMode::Off));
        QVERIFY(waitFor([&] { return d.be->torrentI2pMode(p.id) == mx::I2pMode::Off && !d.snap(p.id).id.isEmpty(); }, 20000));
        QTest::qWait(2000);
        d.ctl->addPeer(p.id, s->endpoint());
    }
    QTest::qWait(12000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo("after: waiting for '%s', done %lld, finished %d", qPrintable(x.folderWaiting), x.totalDone, int(x.finished));
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("a.bin"))), a0);
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("b.bin"))), b0);
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("c.bin"))), c0);
    QVERIFY2(!only, "the switch of a torrent held for its folder was not refused");
    QVERIFY(!x.folderWaiting.isEmpty());
}

// [btaway-618] round 8 (the review of the fix): another drive noted (Different), the torrent's own a and c there, and at
// b's name a file of somebody else's of b's size; the record claims no piece with bytes of b. The pieces it had (all in a
// and c) hash right: proven, released; b proved nothing: it is never written into, the torrent's b is fetched as
// "b (2).bin"
void TstBtDrop::otherDriveForeignFileNoClaims()
{
    const Pack p = makePack(QStringLiteral("other-drive-noclaim"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimNothingOfB(p));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    makeFile(b, 9 * kPiece + 777, 74);
    const QByteArray theirs = sha1File(b);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 60000),
             "not proven by a and c, or b not fetched under a free name");
    QTest::qWait(500);
    QCOMPARE(sha1File(b), theirs);
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
    QCOMPARE(record(p).value(QStringLiteral("dataDrive")).toString(), noted);
}

// [btaway-618] round 8 review (the reviewer's row): as otherDriveSameKindForeign (the noted drive is not the one there:
// Different; somebody else's files at the torrent's names, same sizes, other bytes), but the torrent's resume data is
// gone (a cut, a damaged file, Record::resumeForeign; the record itself is whole and holds the drive note). The hold is
// decided only "with data on record as its resume data says" (restoreRecord: haveResume && ...): without resume data it is
// not held at all, never proven, added at that place, checked, and every piece is fetched into the other drive's files
void TstBtDrop::reviewNoResumeOtherDriveForeign()
{
    const Pack p = makePack(QStringLiteral("rv-noresume-foreign"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(mx::compareIdentities(other, noted) == mx::IdentityMatch::Different);
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    QVERIFY(QFile::remove(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("none of them holds")));   // the proof ran: nothing proven
    makeFile(p.file(p.dl, QStringLiteral("a.bin")), 3 * kPiece + 5000, 61);
    makeFile(p.file(p.dl, QStringLiteral("b.bin")), 9 * kPiece + 777, 62);
    makeFile(p.file(p.dl, QStringLiteral("c.bin")), 5 * kPiece + 31, 63);
    const QByteArray a0 = sha1File(p.file(p.dl, QStringLiteral("a.bin"))), b0 = sha1File(p.file(p.dl, QStringLiteral("b.bin"))),
                     c0 = sha1File(p.file(p.dl, QStringLiteral("c.bin")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.finished && x.state != mx::TransferState::Verifying; }, 30000);
    QTest::qWait(1500);
    const mx::TorrentSnapshot x = d.snap(p.id);
    const bool written = sha1File(p.file(p.dl, QStringLiteral("a.bin"))) != a0 || sha1File(p.file(p.dl, QStringLiteral("b.bin"))) != b0
                         || sha1File(p.file(p.dl, QStringLiteral("c.bin"))) != c0;
    qInfo() << "no resume data, another drive noted: waiting for" << x.folderWaiting << "; finished" << x.finished
            << "; the other drive's files written into:" << written << "; note now" << record(p).value(QStringLiteral("dataDrive")).toString();
    // round 8: the hold goes by the note; the proof without claims reads the files: none is the torrent's: held
    QVERIFY2(!written, "the files of another drive at the torrent's names were written into (no resume data: never held)");
    QVERIFY2(!x.folderWaiting.isEmpty(), "not held although the noted drive is not the one there");
    QCOMPARE(record(p).value(QStringLiteral("dataDrive")).toString(), other);
}

// [btaway-618] round 8: no resume data, the same drive read in another kind (CannotTell), its own files there: the proof
// without claims finds them its own: released, checked in full (as without resume data), the note in the kind read now
void TstBtDrop::noResumeOtherKindOurFiles()
{
    const Pack p = makePack(QStringLiteral("noresume-ours"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + (kind == QLatin1String("uuid") ? QStringLiteral("|fsid:5eed618") : QStringLiteral("|uuid:5EED-0618"));
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    QVERIFY(QFile::remove(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 60000),
             "its own files without resume data: not proven");
    QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("dataDrive")).toString() == noted; }, 10000));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("b.bin")), p.file(p.src, QStringLiteral("b.bin")));
}

// [btaway-618] round 8: no resume data, the noted drive there (Same): added as before, no proof read
void TstBtDrop::noResumeSameDrive()
{
    const Pack p = makePack(QStringLiteral("noresume-same"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    if (mx::volumeIdentityOf(noted).isEmpty()) QSKIP("no identity read for this drive here");
    QVERIFY(QFile::remove(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume")));
    QTest::failOnWarning(QRegularExpression(QStringLiteral("none of them holds|are not its data")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 60000),
             "not added as before");
    QCOMPARE(record(p).value(QStringLiteral("dataDrive")).toString(), noted);
}

// [btaway-618] round 8 review (the reviewer's row): an honest user. A finished download with b unticked from the start
// (its share of the two edge pieces is in libtorrent's part file, nothing at b's name); the same drive read in another
// kind of identity (CannotTell: "fsid:" against "uuid:"), its own files there. The proof reads b's share of the edge pieces
// from b's name (not from the part file): nothing there, "cannot all be read": held for the session, though every byte it
// has is right there
void TstBtDrop::reviewUntickedNeighbourNotProven()
{
    const Pack p = makePack(QStringLiteral("rv-unticked-proof"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 2}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 60000));
        QTest::qWait(2500);   // its drive noted, its resume data written
        d.destroy();
    }
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + (kind == QLatin1String("uuid") ? QStringLiteral("|fsid:5eed618") : QStringLiteral("|uuid:5EED-0618"));
    QVERIFY(mx::compareIdentities(other, noted) == mx::IdentityMatch::CannotTell);
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    const bool released = waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 30000);
    qInfo() << "unticked neighbour, the same drive read in another kind: released" << released << "; note" << record(p).value(QStringLiteral("dataDrive")).toString();
    QVERIFY2(released, "its own files, the same drive read in another kind: not proven (an unticked neighbour)");
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
}

// [btaway-618] round 8: another drive noted (Different), its own a and c there; at b's name a link to a file elsewhere
// that holds the torrent's b (no piece claimed touches b). A link is never proof and never written through: b takes a free
// name, the link and the file it points to stay as they are; a and c prove it, it is added and completes
void TstBtDrop::linkAtNameFreeName()
{
    const Pack p = makePack(QStringLiteral("link-at-name"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [](int k) { return k <= 2 || k >= 13; }));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    const QString b = p.file(p.dl, QStringLiteral("b.bin")), target = p.root + QStringLiteral("/elsewhere-b.bin");
    QVERIFY(QFile::rename(b, target));
#ifdef Q_OS_WIN
    // (QFile::link makes a shell shortcut there, a plain file; a real one needs the right to make links or the developer mode)
    CreateSymbolicLinkW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(b).utf16()), reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(target).utf16()),
                        0x2 /* SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE */);
    if (!QFileInfo(b).isSymLink()) QSKIP("no symbolic link can be made here");
#else
    QVERIFY(QFile::link(target, b));
#endif
    const QByteArray theirs = sha1File(target);
    const qint64 size = QFileInfo(target).size();
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("file 1 sits at its name and proved nothing")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 60000),
             "not proven by a and c, or b not fetched under a free name");
    QTest::qWait(500);
    QVERIFY(QFileInfo(b).isSymLink());
    QCOMPARE(sha1File(target), theirs);
    QCOMPARE(QFileInfo(target).size(), size);
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
}

// [btaway-618] round 8 (the way out): held, somebody else's files at its names (another drive noted): the proof says
// they are not its data. Resume does nothing (it is not queued for ever either); the user puts the right files there and
// chooses Verify File: they are read again, proven its own, and it is added
void TstBtDrop::verifyAfterRightFiles()
{
    const Pack p = makePack(QStringLiteral("verify-way-out"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    const QStringList names = {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")};
    for (const QString &n : names)
        QVERIFY(QFile::rename(p.file(p.dl, n), p.root + QStringLiteral("/kept-") + n));   // kept for later
    makeFile(p.file(p.dl, QStringLiteral("a.bin")), 3 * kPiece + 5000, 81);
    makeFile(p.file(p.dl, QStringLiteral("b.bin")), 9 * kPiece + 777, 82);
    makeFile(p.file(p.dl, QStringLiteral("c.bin")), 5 * kPiece + 31, 83);
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("are not its data")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitFor([&] { return d.snap(p.id).folderNotProven; }, 30000));
    d.be->resumeTorrent(p.id);
    QTest::qWait(1500);
    QVERIFY(!d.snap(p.id).folderWaiting.isEmpty());
    for (const QString &n : names) {
        QVERIFY(QFile::remove(p.file(p.dl, n)));
        QVERIFY(QFile::rename(p.root + QStringLiteral("/kept-") + n, p.file(p.dl, n)));
    }
    d.be->recheck(p.id);
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 60000),
             "Verify File on a held torrent did not read its files again");
    QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("dataDrive")).toString() == noted; }, 10000));
    for (const QString &n : names)
        COMPARE_WRITTEN(p.file(p.dl, n), p.file(p.src, n));
}

// [btaway-618] round 8 (the review of the fix): its own files there, a resume data that claims no piece (a download that
// had not counted any), the same drive read in another kind: the proof without claims finds them its own: released,
// checked in full, it goes on and completes
void TstBtDrop::zeroClaimsOurFiles()
{
    const Pack p = makePack(QStringLiteral("zero-claims-ours"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [](int) { return false; }));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + (kind == QLatin1String("uuid") ? QStringLiteral("|fsid:5eed618") : QStringLiteral("|uuid:5EED-0618"));
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    QTest::ignoreMessage(QtInfoMsg, QRegularExpression(QStringLiteral("are its own \\( 3 files; 0 pieces on record")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 60000),
             "its own files with no piece claimed: not proven, or not completed");
    QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("dataDrive")).toString() == noted; }, 10000));
}

// [btaway-618] round 8: no resume data, another drive noted, at the torrent's names files of zeros of the right sizes
// (another program's preallocated downloads): zeros are never proof: held, nothing written, sizes and bytes as they were
void TstBtDrop::zeroFilledNeverProven()
{
    const Pack p = makePack(QStringLiteral("zero-filled"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    QVERIFY(QFile::remove(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume")));
    const QList<QPair<QString, qint64>> files = {{QStringLiteral("a.bin"), 3 * kPiece + 5000}, {QStringLiteral("b.bin"), 9 * kPiece + 777},
                                                 {QStringLiteral("c.bin"), 5 * kPiece + 31}};
    for (const auto &f : files) {
        QFile z(p.file(p.dl, f.first));
        QVERIFY(z.open(QIODevice::WriteOnly | QIODevice::Truncate) && z.resize(f.second));
    }
    QVERIFY(heldAfterProof(p, *s, other, "none of them holds"));
    for (const auto &f : files) {
        const QByteArray b = rawFile(p.file(p.dl, f.first));
        QCOMPARE(qint64(b.size()), f.second);
        QCOMPARE(qint64(b.count('\0')), f.second);
    }
}

// [btaway-618] round 8: another drive noted (Different), its own a and c there, at b's name its own b with more bytes
// after it (longer than the torrent's file): b proved nothing: never written into (content and size), the torrent's b is
// fetched as "b (2).bin"; the claimed pieces that touch b are taken off its record (its edge pieces fetched again)
void TstBtDrop::longerFileFreeName()
{
    const Pack p = makePack(QStringLiteral("longer-free"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [](int) { return true; }));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    {
        QFile f(b);
        QVERIFY(f.open(QIODevice::Append) && f.write(QByteArray(1000, 'L')) == 1000);
    }
    const QByteArray theirs = sha1File(b);
    const qint64 size = QFileInfo(b).size();
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("file 1 sits at its name and proved nothing")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 60000),
             "not proven by a and c, or b not fetched under a free name");
    QTest::qWait(500);
    QCOMPARE(sha1File(b), theirs);
    QCOMPARE(QFileInfo(b).size(), size);
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
}

// [btaway-618] round 8: the review's ISO case. The torrent's b begins with two pieces of zeros (as every ISO image does);
// at b's name another image of b's size with the same zero head (another drive, Different); the record claims a, c and
// the boundary piece 3 (a's tail, b's zero head), not b's other pieces. Piece 3 hashes right with the other image, but b's
// share of it is zeros: no proof for b; b proved nothing: never written into (content and size), piece 3 is taken off the
// record, the torrent's b is fetched as "b (2).bin", and every file ends right
void TstBtDrop::isoHeadMiddleForeign()
{
    const Pack p = makePack(QStringLiteral("iso-head"), QStringLiteral("b.bin"), 2 * kPiece);
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [](int k) { return k <= 3 || k >= 13; }));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    makeFile(b, 9 * kPiece + 777, 75);
    zeroHead(b, 2 * kPiece);
    const QByteArray theirs = sha1File(b);
    const qint64 size = QFileInfo(b).size();
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("file 1 sits at its name and proved nothing")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 60000),
             "not proven by a and c, or b not fetched under a free name");
    QTest::qWait(500);
    QCOMPARE(sha1File(b), theirs);
    QCOMPARE(QFileInfo(b).size(), size);
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
}

// [btaway-618] round 6: the files wanted survive the resume data: a download whose resume data is lost (a power cut, a
// restored profile) starts with the files the user wanted, not with every file: an unticked name with a file of the
// user's there is not taken
void TstBtDrop::wishKeptWithoutResume()
{
    const Pack p = makePack(QStringLiteral("wish-kept"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    const QString resume = p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume");
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 2}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 60000));
        QVERIFY(waitFor([&] { return QFileInfo(resume).size() > 0 && !record(p).contains(QStringLiteral("wantFiles")); }, 20000));
        d.destroy();
    }
    qInfo() << "the record's wish:" << record(p).value(QStringLiteral("wish"));
    QCOMPARE(record(p).value(QStringLiteral("wish")).toList().size(), 2);
    QVERIFY(QFile::remove(resume));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    makeFile(b, 9 * kPiece + 777, 97);
    const QByteArray mine = sha1File(b);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.finished && x.state != mx::TransferState::Verifying; }, 60000));
    QTest::qWait(1500);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "priorities:" << x.files.at(0).priority << x.files.at(1).priority << x.files.at(2).priority << x.files.at(1).path;
    QCOMPARE(x.files.at(1).priority, 0);
    QVERIFY(x.files.at(0).priority > 0 && x.files.at(2).priority > 0);
    QCOMPARE(sha1File(b), mine);
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
}

// ---- [btaway-618] round 6, the general rule: a finished torrent with a row never fetches by itself ----

// multi-file, b deleted while OctoMX is closed: at the start nothing is fetched (the seeder is there), b does not appear,
// the snapshot says its files are missing; it seeds what it has (a node that knows only it gets whole pieces of a and c);
// the user's Resume fetches b
void TstBtDrop::finishedOneFileGoneNoFetch()
{
    const Pack p = makePack(QStringLiteral("gr-gone"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    QVERIFY(QFile::remove(b));
    const qint64 before = sentSettled(*s, p.id);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.filesMissing; }, 30000));
    QVERIFY2(sentNothingSince(*s, p.id, before, 12000), "the finished torrent fetched by itself");
    QVERIFY2(!QFileInfo::exists(b), "b appeared");
    QVERIFY(d.snap(p.id).filesMissing);
    QVERIFY(d.snap(p.id).have.count(true) > 0);
    // it seeds what it has: a node that knows only it (the seeder gone)
    sp.reset();
    const QString eDir = p.root + QStringLiteral("/e-dl");
    Node e(p.root + QStringLiteral("/e"));
    e.create();
    QVERIFY(e.start());
    QString err;
    QCOMPARE(e.be->addTorrent(QString(), p.tor, eDir, false, {0, 2}, &err), p.id);
    e.ctl->addPeer(p.id, d.endpoint());
    QVERIFY2(waitFor([&] { return e.snap(p.id).totalDone >= 3 * kPiece; }, 30000), "it does not seed what it has");
    e.destroy();
    // the user's Resume: b is fetched (from a seeder there again)
    Node *s2 = startSeeder(sp, p);
    QVERIFY(s2);
    d.ctl->addPeer(p.id, s2->endpoint());
    d.be->setSeedingPaused(p.id, false);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished && !d.snap(p.id).filesMissing; }, 60000), "Resume did not fetch b");
    QTest::qWait(500);
    COMPARE_WRITTEN(b, p.file(p.src, QStringLiteral("b.bin")));
}

// [btfix10-618] (1) a finished torrent whose files are not whole pieces (the pieces at their borders hold bytes of two
// files), one file deleted while OctoMX is closed and the times of the others later than noted (so they are judged).
// [btfix11-618] the reviewer's rule: a file whose time changed and whose edge pieces cannot be checked (the file beside it
// is gone) is not proven the torrent's, whatever its inner pieces say (an edit at its start or end sits exactly there):
// kept as changed, nothing written into it, Resume refused (Verify File repairs). Untouched neighbours (their times as
// noted) are not judged at all: goneNeighbourJudged r4, r5
void TstBtDrop::spanningFileGone_data()
{
    QTest::addColumn<QString>("gone");
    QTest::addColumn<bool>("neighbourChanged");
    QTest::addColumn<bool>("tiny");   // b: 3000 bytes inside the piece a and c share too
    QTest::newRow("middle") << QStringLiteral("b.bin") << false << false;
    QTest::newRow("first") << QStringLiteral("a.bin") << false << false;
    QTest::newRow("last") << QStringLiteral("c.bin") << false << false;
    QTest::newRow("middle, a changed in a piece of its own") << QStringLiteral("b.bin") << true << false;
    QTest::newRow("tiny file, a neighbour gone") << QStringLiteral("c.bin") << false << true;
}

void TstBtDrop::spanningFileGone()
{
    QFETCH(QString, gone);
    QFETCH(bool, neighbourChanged);
    QFETCH(bool, tiny);
    const Pack p = makePack(QStringLiteral("span-gone-") + gone.left(1) + (neighbourChanged ? QStringLiteral("-x") : QString()) + (tiny ? QStringLiteral("-t") : QString()),
                            QStringLiteral("b.bin"), 0, tiny ? 3000 : 9 * kPiece + 777);
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 60000));
        // what each file was when it finished (a change is told from it at the next start)
        QVERIFY2(waitFor([&] { return record(p).value(QStringLiteral("origins")).toMap().size() == 3 && record(p).value(QStringLiteral("complete")).toBool(); }, 20000),
                 "the origins were not noted");
        QTest::qWait(1500);
        d.destroy();
    }
    QVERIFY(QFile::remove(p.file(p.dl, gone)));
    // the files left are judged at the start: their times are later than noted (a quit before the note of their last
    // write was refreshed: the program the user ran)
    for (const QString &n : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")}) {
        if (n == gone) continue;
        QFile t(p.file(p.dl, n));
        QVERIFY(t.open(QIODevice::ReadWrite) && t.setFileTime(QDateTime::currentDateTime().addSecs(30), QFileDevice::FileModificationTime));
    }
    if (neighbourChanged) {   // a: bytes of its piece 1 (wholly a's) changed, the size stays
        QFile f(p.file(p.dl, QStringLiteral("a.bin")));
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(kPiece + 100));
        QCOMPARE(f.write(QByteArray(1000, 'u')), qint64(1000));
    }
    QHash<QString, QByteArray> kept;
    for (const QString &n : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        if (n != gone) kept.insert(n, sha1File(p.file(p.dl, n)));
    const qint64 before = sentSettled(*s, p.id);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.state != mx::TransferState::Verifying && !x.checkPending
                                                                       && (x.filesMissing || x.filesChangedKept); }, 30000), "no state after the start");
    QTest::qWait(1000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo("after the start: filesMissing %d filesChangedKept %d '%s'", int(x.filesMissing), int(x.filesChangedKept), qPrintable(x.statusText));
    QVERIFY2(sentNothingSince(*s, p.id, before, 8000), "the finished torrent fetched by itself");
    for (auto it = kept.cbegin(); it != kept.cend(); ++it) QCOMPARE(sha1File(p.file(p.dl, it.key())), it.value());
    QVERIFY(!QFileInfo::exists(p.file(p.dl, gone)));
    QVERIFY2(d.snap(p.id).filesChangedKept, neighbourChanged ? "a really changed neighbour is not kept as changed"
                                                             : "a changed file beside the gone one was taken for the torrent's on unchecked edges");
    // the user's Resume: refused while a file of it is kept as changed (nothing written into the files there)
    d.be->setSeedingPaused(p.id, false);
    d.be->resumeTorrent(p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(sentNothingSince(*s, p.id, before, 8000), "resumed without a check: it fetched");
    for (auto it = kept.cbegin(); it != kept.cend(); ++it) QCOMPARE(sha1File(p.file(p.dl, it.key())), it.value());
    QVERIFY(d.snap(p.id).filesChangedKept);
}

namespace {
std::atomic<int> g_judged{0};   // [btfix11-618] files judged at a start (judgeChangedAtStart's lines)
QtMessageHandler g_prevJudged = nullptr;
void countJudged(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    if (msg.contains(QLatin1String("changed while OctoMX did not run"))) ++g_judged;
    if (g_prevJudged) g_prevJudged(type, ctx, msg);
}
} // namespace

// [btfix11-618] the reviewer's HIGH and its rule: an excuse (a piece shared with a file that is gone, or at another size)
// may only make the judgement safer for the user's data: a file is the torrent's (may be written into) only by a positive
// proof with every piece of it judged. Each row compares the user's files byte for byte at the end:
//   r1  a gone, b replaced by the user's 1 KB file: no proof, another size: the free name (b untouched, the torrent's b is
//       "b (2).bin"); Resume fetches into that, b stays as the user left it
//   r2  a gone, a tiny b (wholly in a piece shared with a) replaced by other bytes of its size: kept as changed, Resume refused
//   r3  c grown (a tag edit), b's last 100 bytes edited (its piece shared with c): kept as changed (a resized neighbour is no
//       excuse), c's file takes a free name; Resume refused
//   r4  a gone, b untouched (time as noted): not judged at all; T4 (its files not all there), Resume fetches a and the
//       piece at its edge only
//   r5  a gone, a tiny b untouched: the same (not judged)
//   r5b a gone, a tiny b whose time is later: it cannot be proven (its one piece is shared with the gone file): kept as
//       changed; the user's Verify File then repairs: a is fetched too, b's bytes are the torrent's (they were)
//   r6  a gone, b's first 100 bytes edited (its piece shared with a): inner pieces right, but the edge cannot be checked:
//       kept as changed, Resume refused
//   r6b a gone, b edited inside a piece of its own: kept as changed (as before)
void TstBtDrop::goneNeighbourJudged_data()
{
    QTest::addColumn<QString>("edit");
    QTest::addColumn<bool>("tiny");
    QTest::newRow("r1 a gone, b replaced by 1 KB") << QStringLiteral("short") << false;
    QTest::newRow("r2 a gone, tiny b replaced at its size") << QStringLiteral("replace") << true;
    QTest::newRow("r3 c grown, b's last 100 bytes edited") << QStringLiteral("tail") << false;
    QTest::newRow("r4 a gone, b untouched") << QStringLiteral("none") << false;
    QTest::newRow("r5 a gone, tiny b untouched") << QStringLiteral("none") << true;
    QTest::newRow("r5b a gone, tiny b's time later") << QStringLiteral("time") << true;
    QTest::newRow("r6 a gone, b's first 100 bytes edited") << QStringLiteral("head") << false;
    QTest::newRow("r6b a gone, b edited in a piece of its own") << QStringLiteral("inner") << false;
}

void TstBtDrop::goneNeighbourJudged()
{
    QFETCH(QString, edit);
    QFETCH(bool, tiny);
    const qint64 bSize = tiny ? 3000 : 9 * kPiece + 777;
    const Pack p = makePack(QStringLiteral("gone-nb-") + edit + (tiny ? QStringLiteral("-t") : QString()), QStringLiteral("b.bin"), 0, bSize);
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 60000));
        QVERIFY2(waitFor([&] { return record(p).value(QStringLiteral("origins")).toMap().size() == 3 && record(p).value(QStringLiteral("complete")).toBool(); }, 20000),
                 "the origins were not noted");
        QTest::qWait(1500);
        d.destroy();
    }
    const QString a = p.file(p.dl, QStringLiteral("a.bin")), b = p.file(p.dl, QStringLiteral("b.bin")), c = p.file(p.dl, QStringLiteral("c.bin"));
    const auto writeAt = [](const QString &f, qint64 at, const QByteArray &bytes) {
        QFile x(f);
        return x.open(QIODevice::ReadWrite) && x.seek(at) && x.write(bytes) == bytes.size();
    };
    if (edit != QLatin1String("tail"))
        QVERIFY(QFile::remove(a));
    if (edit == QLatin1String("short") || edit == QLatin1String("replace")) {
        QVERIFY(QFile::remove(b));
        makeFile(b, edit == QLatin1String("short") ? 1024 : bSize, 97);   // the user's own
    } else if (edit == QLatin1String("tail")) {
        QFile x(c);   // c grown (a tag written at its end)
        QVERIFY(x.open(QIODevice::Append) && x.write(QByteArray(5000, 't')) == 5000);
        x.close();
        QVERIFY(writeAt(b, bSize - 100, QByteArray(100, 'u')));
    } else if (edit == QLatin1String("head")) {
        QVERIFY(writeAt(b, 0, QByteArray(100, 'u')));
    } else if (edit == QLatin1String("inner")) {
        QVERIFY(writeAt(b, 2 * kPiece + 100, QByteArray(100, 'u')));   // a piece wholly b's
    } else if (edit == QLatin1String("time")) {
        QFile x(b);
        QVERIFY(x.open(QIODevice::ReadWrite) && x.setFileTime(QDateTime::currentDateTime().addSecs(30), QFileDevice::FileModificationTime));
    }
    const QByteArray bBefore = sha1File(b), cBefore = sha1File(c);
    const qint64 bLen = QFileInfo(b).size();
    const bool keptExpected = edit != QLatin1String("short") && edit != QLatin1String("none");
    g_judged = 0;
    g_prevJudged = qInstallMessageHandler(countJudged);
    struct Handler { ~Handler() { qInstallMessageHandler(g_prevJudged); } } handler;
    const qint64 before = sentSettled(*s, p.id);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.state != mx::TransferState::Verifying && !x.checkPending
                                                                       && (x.filesMissing || x.filesChangedKept); }, 30000), "no state after the start");
    QTest::qWait(1000);
    {
        const mx::TorrentSnapshot x = d.snap(p.id);
        qInfo("after the start: judged %d, filesMissing %d filesChangedKept %d '%s'; b's file %s, c's file %s", g_judged.load(), int(x.filesMissing),
              int(x.filesChangedKept), qPrintable(x.statusText), qPrintable(QFileInfo(x.files.at(1).path).fileName()),
              qPrintable(QFileInfo(x.files.at(2).path).fileName()));
    }
    QVERIFY2(sentNothingSince(*s, p.id, before, 6000), "the finished torrent fetched by itself");
    QCOMPARE(sha1File(b), bBefore);
    QCOMPARE(sha1File(c), cBefore);
    const mx::TorrentSnapshot x = d.snap(p.id);
    QCOMPARE(bool(x.filesChangedKept), keptExpected);
    if (edit == QLatin1String("none")) {   // the plain case: untouched files are not judged
        QCOMPARE(g_judged.load(), 0);
        QVERIFY(x.filesMissing);
    }
    if (edit == QLatin1String("short"))
        QVERIFY2(slashed(x.files.at(1).path).endsWith(QStringLiteral("/b (2).bin")), qPrintable(x.files.at(1).path));
    else
        QVERIFY(slashed(x.files.at(1).path).endsWith(QStringLiteral("/b.bin")));
    if (edit == QLatin1String("tail"))
        QVERIFY2(slashed(x.files.at(2).path).endsWith(QStringLiteral("/c (2).bin")), qPrintable(x.files.at(2).path));
    // the user's Resume
    d.be->setSeedingPaused(p.id, false);
    d.be->resumeTorrent(p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    if (keptExpected) {
        QVERIFY2(sentNothingSince(*s, p.id, before, 8000), "resumed without a check: it fetched");
        QCOMPARE(sha1File(b), bBefore);
        QCOMPARE(sha1File(c), cBefore);
        QVERIFY(d.snap(p.id).filesChangedKept);
        if (edit != QLatin1String("time"))
            return;
        // r5b: the user's Verify File (asked first by the engine) repairs: what does it fetch?
        d.be->recheck(p.id, mx::TorrentBackend::RecheckMayRepair);   // (a check that may repair, as replacedWhileRunningHeld)
        int tick = 0;
        QElapsedTimer took;
        took.start();
        // (longer than libtorrent's waits before it dials a source again, 60 s and 120 s: a slow repair is told from none)
        const bool repaired = waitFor([&] {
            if (tick++ % 40 == 0) d.ctl->addPeer(p.id, s->endpoint());
            return d.snap(p.id).finished && !d.snap(p.id).filesMissing && QFileInfo::exists(a);
        }, 150000);
        qInfo("Verify File took %lld ms", took.elapsed());
        if (!repaired) {
            dump(d, p.id, "the torrent");
            dump(*s, p.id, "the seeder");
        }
        qInfo("after Verify File: repaired %d, a there %d, filesChangedKept %d; the seeder sent %lld bytes", int(repaired), int(QFileInfo::exists(a)),
              int(d.snap(p.id).filesChangedKept), s->snap(p.id).uploadedSession - before);
        QVERIFY(repaired);
        QTest::qWait(500);
        for (const QString &n : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
            COMPARE_WRITTEN(p.file(p.dl, n), p.file(p.src, n));
        QVERIFY(!d.snap(p.id).filesChangedKept);
        return;
    }
    int tick = 0;
    QVERIFY2(waitFor([&] {
        if (tick++ % 40 == 0) d.ctl->addPeer(p.id, s->endpoint());
        return d.snap(p.id).finished && !d.snap(p.id).filesMissing;
    }, 60000), "Resume did not fetch what is missing");
    QVERIFY(waitFor([&] { return s->snap(p.id).uploadedSession > before; }, 10000));   // (its snapshot comes a little later)
    const qint64 sent = sentSettled(*s, p.id) - before;
    qInfo("after Resume: the seeder sent %lld bytes (a: %lld)", sent, qint64(3 * kPiece + 5000));
    COMPARE_WRITTEN(a, p.file(p.src, QStringLiteral("a.bin")));
    QCOMPARE(sha1File(c), cBefore);
    if (edit == QLatin1String("short")) {   // the user's file as it was; the torrent's b beside it
        QCOMPARE(sha1File(b), bBefore);
        QCOMPARE(QFileInfo(b).size(), bLen);
        COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
    } else {   // r4, r5: only a and the piece at its edge
        QCOMPARE(sha1File(b), bBefore);
        QVERIFY2(sent <= 4 * kPiece + kPiece / 2, "more than a's pieces fetched");
    }
}

// b replaced by a file of the user's (same size, other bytes) while OctoMX is closed: judged before the add (round 5's
// look), the user's file is never written into and nothing is fetched by itself. Round 8c: it keeps its name (the free
// name is for a file of another size), and Resume without a check asked for fetches nothing
void TstBtDrop::finishedFileReplacedNotWritten()
{
    const Pack p = makePack(QStringLiteral("gr-replaced"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    qInfo() << "origins noted:" << record(p).value(QStringLiteral("origins")).toMap().keys();
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    QVERIFY(QFile::remove(b));
    makeFile(b, 9 * kPiece + 777, 96);   // the user's own, another file at b's name
    const QByteArray mine = sha1File(b);
    const qint64 before = sentSettled(*s, p.id);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { return d.snap(p.id).filesMissing; }, 30000), "its files are not said to be missing");
    QVERIFY2(sentNothingSince(*s, p.id, before, 12000), "the finished torrent fetched by itself");
    QCOMPARE(sha1File(b), mine);
    // [btaway-618] round 8c: a plain file of the same size keeps its name (checked in full, held); Resume without a check
    // asked for writes nothing into it (the free name stays for a file of another size, a link, a torrent without a row)
    QVERIFY2(slashed(d.snap(p.id).files.at(1).path).endsWith(QStringLiteral("/b.bin")), qPrintable(d.snap(p.id).files.at(1).path));
    QVERIFY(d.snap(p.id).filesChangedKept);
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b (2).bin"))));
    d.be->setSeedingPaused(p.id, false);
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(sentNothingSince(*s, p.id, before, 8000), "resumed without a check: it fetched");
    QCOMPARE(sha1File(b), mine);
    QVERIFY(d.snap(p.id).filesMissing && !d.snap(p.id).finished);
}

// a truncated while OctoMX is closed: nothing fetched, a is not written to (its size stays)
void TstBtDrop::finishedFileTruncatedNoFetch()
{
    const Pack p = makePack(QStringLiteral("gr-short"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString a = p.file(p.dl, QStringLiteral("a.bin"));
    QVERIFY(QFile::resize(a, 2 * kPiece));
    const qint64 before = sentSettled(*s, p.id);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { return d.snap(p.id).filesMissing; }, 30000), "its files are not said to be missing");
    QVERIFY2(sentNothingSince(*s, p.id, before, 12000), "the finished torrent fetched by itself");
    QCOMPARE(QFileInfo(a).size(), qint64(2 * kPiece));
    QVERIFY(d.snap(p.id).files.at(1).done >= d.snap(p.id).files.at(1).size - kPiece);   // (the piece it shares with a)
    QCOMPARE(d.snap(p.id).files.at(2).done, d.snap(p.id).files.at(2).size);
}

// a byte of a changed while it runs, the user's Verify (recheck): the piece is found missing and fetched again, as before
// (a check the user or the engine asks for is not held: the coordinator's rule with the crash rule)
void TstBtDrop::finishedRecheckFetches()
{
    const Pack p = makePack(QStringLiteral("gr-recheck"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.finished && x.state != mx::TransferState::Verifying; }, 30000));
    QVERIFY(!d.snap(p.id).filesMissing);
    {
        QFile f(p.file(p.dl, QStringLiteral("a.bin")));
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(kPiece + 10));
        QVERIFY(f.write("Z", 1) == 1);
    }
    const QByteArray changed = sha1File(p.file(p.dl, QStringLiteral("a.bin")));
    const qint64 before = sentSettled(*s, p.id);
    d.be->recheck(p.id);
    QVERIFY(changed != sha1File(p.file(p.src, QStringLiteral("a.bin"))));
    // (two finished ones hang up; libtorrent dials that peer again after min_reconnect_time, 60 s)
    QVERIFY2(waitFor([&] { return sha1File(p.file(p.dl, QStringLiteral("a.bin"))) == sha1File(p.file(p.src, QStringLiteral("a.bin"))) && d.snap(p.id).finished
                                  && !d.snap(p.id).filesMissing; }, 150000), "the user's Verify did not repair it");
    QVERIFY(waitFor([&] { return s->snap(p.id).uploadedSession > before; }, 10000));   // (its snapshot comes a little later)
    QTest::qWait(500);
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
}

namespace {
// [btaway-618] round 8c: the full reads of a changed file at a start (judgeChangedAtStart's line)
std::atomic<int> g_changedReads{0};
QtMessageHandler g_prevReads = nullptr;
void countChangedReads(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    if (msg.contains(QLatin1String("changed while OctoMX did not run ("))) ++g_changedReads;
    if (g_prevReads) g_prevReads(type, ctx, msg);
}
} // namespace

// the known gap, pinned: b replaced by the user's file (the same size) while OctoMX runs; nothing written into it then.
// [btaway-618] round 8c: at the next start it is judged (another file at b's name, of b's size, a plain file): it keeps
// its name, is checked in full and held; the backend's resume (its row runs it, the user resumed it) without a check asked
// for writes nothing into it and fetches nothing; a second start does not read it in full again; a check asked for (the
// user's Verify File) repairs it in place, the user's explicit act
void TstBtDrop::replacedWhileRunningHeld()
{
    const Pack p = makePack(QStringLiteral("gr-gap"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    QByteArray mine;
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.finished && x.state != mx::TransferState::Verifying; }, 30000));
        const QString tmp = p.root + QStringLiteral("/users-b.bin");
        makeFile(tmp, 9 * kPiece + 777, 95);
        mine = sha1File(tmp);
        QVERIFY(QFile::remove(b));
        QVERIFY(QFile::rename(tmp, b));
        // (no Verify here: a check the user asks for fetches what it finds missing, into the file at b's name: the gap,
        // told in docs/status)
        QTest::qWait(3000);
        QCOMPARE(sha1File(b), mine);
        d.destroy();
    }
    QCOMPARE(sha1File(b), mine);
    g_changedReads = 0;
    g_prevReads = qInstallMessageHandler(countChangedReads);
    struct Handler { ~Handler() { qInstallMessageHandler(g_prevReads); } } handler;
    qint64 before = sentSettled(*s, p.id);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.filesMissing && x.state != mx::TransferState::Verifying; }, 30000));
        QVERIFY2(slashed(d.snap(p.id).files.at(1).path).endsWith(QStringLiteral("/b.bin")), qPrintable(d.snap(p.id).files.at(1).path));
        QVERIFY(d.snap(p.id).filesChangedKept);
        QCOMPARE(g_changedReads.load(), 1);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY2(sentNothingSince(*s, p.id, before, 5000), "the held torrent fetched");
        d.be->resumeTorrent(p.id);
        d.be->setSeedingPaused(p.id, false);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY2(sentNothingSince(*s, p.id, before, 8000), "resumed without a check: it fetched");
        QCOMPARE(sha1File(b), mine);
        QVERIFY(d.snap(p.id).filesChangedKept);
        d.destroy();
    }
    QCOMPARE(sha1File(b), mine);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.filesChangedKept && x.state != mx::TransferState::Verifying; }, 30000));
    QTest::qWait(2000);
    QCOMPARE(g_changedReads.load(), 1);   // not read in full again
    QVERIFY(slashed(d.snap(p.id).files.at(1).path).endsWith(QStringLiteral("/b.bin")));
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(sentNothingSince(*s, p.id, before, 5000), "fetched at the second start");
    QCOMPARE(sha1File(b), mine);
    d.be->recheck(p.id, mx::TorrentBackend::RecheckMayRepair);   // the user's Verify File (a check that may repair)
    int tick = 0;
    QVERIFY2(waitFor([&] {
        if (tick++ % 40 == 0) d.ctl->addPeer(p.id, s->endpoint());
        return sha1File(b) == sha1File(p.file(p.src, QStringLiteral("b.bin"))) && d.snap(p.id).finished;
    }, 60000), "the check asked for did not repair it in place");
    QTest::qWait(1000);
    QVERIFY(!d.snap(p.id).filesChangedKept);
}

// [btaway-618] review r4: a finished torrent of which only a and b were wanted; b replaced by the user's file (same size)
// while OctoMX is closed: judged at the start, kept at its name, held (Record::changedKept). The user ticks c (Select
// Files, or a request for c widens the row: Download::widen -> setWantedFiles) without any check asked for:
// applyWanted ends the hold (endUploadHold "a file it lacks was ticked") without letFetch's changedKept refusal, and
// the pieces the full check found wrong in b were fetched and written into the user's file. Round 8d: every end of the
// hold goes through endUploadHold's gate (a file kept at its name, no check asked for: it stays held), so nothing is
// written into b (the engine also refuses Select Files and a request that would widen such a row)
void TstBtDrop::reviewKeptChangedTickedWrites()
{
    const Pack p = makePack(QStringLiteral("rv-kept-ticked"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 1}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 60000));
        QTest::qWait(1500);
        d.destroy();
    }
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    QVERIFY(QFile::remove(b));
    makeFile(b, 9 * kPiece + 777, 96);   // the user's own, same size
    const QByteArray mine = sha1File(b);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.filesChangedKept && x.state != mx::TransferState::Verifying; }, 30000));
    QVERIFY(slashed(d.snap(p.id).files.at(1).path).endsWith(QStringLiteral("/b.bin")));
    d.ctl->addPeer(p.id, s->endpoint());
    QTest::qWait(3000);
    QCOMPARE(sha1File(b), mine);   // held: nothing written yet
    d.be->setWantedFiles(p.id, {0, 1, 2});   // the user ticks c; no Verify File
    d.be->resumeTorrent(p.id);               // the row (Queued again after widen) runs it
    int tick = 0;
    const bool c = waitFor([&] {
        if (tick++ % 40 == 0) d.ctl->addPeer(p.id, s->endpoint());
        return d.snap(p.id).files.at(2).done == d.snap(p.id).files.at(2).size;
    }, 60000);
    qInfo() << "c fetched:" << c;
    QTest::qWait(2000);
    QCOMPARE(sha1File(b), mine);
    QVERIFY(d.snap(p.id).filesChangedKept);
}

// [btaway-618] round 8d (the reviewer's variant): b changed while OctoMX was closed and kept at its name; the user unticks
// b, a check that may repair finds what is wanted whole (the hold ends), then b is ticked again: Record::changedKept still
// holds b (it was never found right), so the torrent is held again before b is wanted and nothing is written into b
void TstBtDrop::keptChangedUntickCheckRetick()
{
    const Pack p = makePack(QStringLiteral("kc-retick"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    {   // the user's change in the middle of b (its pieces shared with a and c stay right: unticked, the rest is whole)
        QFile f(b);
        QVERIFY(f.open(QIODevice::ReadWrite) && f.seek(3 * kPiece));
        QByteArray mid(3 * kPiece, '\0');
        for (int k = 0; k < mid.size(); ++k) mid[k] = char('a' + (k * 7) % 26);
        QCOMPARE(f.write(mid), qint64(mid.size()));
    }
    const QByteArray mine = sha1File(b);
    const qint64 before = sentSettled(*s, p.id);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.filesChangedKept && x.state != mx::TransferState::Verifying; }, 30000));
    d.be->setWantedFiles(p.id, {0, 2});   // b unticked
    QVERIFY(waitFor([&] { return d.snap(p.id).files.at(1).priority == 0; }, 10000));
    const int checks = d.snap(p.id).checksDone;
    d.be->recheck(p.id, mx::TorrentBackend::RecheckMayRepair | mx::TorrentBackend::RecheckNothingFetched);   // Verify File
    QVERIFY(waitFor([&] { return d.snap(p.id).checksDone > checks && d.snap(p.id).state != mx::TransferState::Verifying; }, 30000));
    QVERIFY(waitFor([&] { return !d.snap(p.id).filesMissing; }, 10000));   // what is wanted is whole
    d.be->resumeTorrent(p.id);   // the row seeds again (found intact)
    QTest::qWait(1000);
    d.be->setWantedFiles(p.id, {0, 1, 2});   // b ticked again, no check
    d.be->resumeTorrent(p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(sentNothingSince(*s, p.id, before, 8000), "b ticked again: it fetched");
    QCOMPARE(sha1File(b), mine);
    QVERIFY(d.snap(p.id).filesChangedKept);
}

// [btaway-618] round 6 (sweep item 4): a torrent at 0 % has its drive noted once its folder is there; a later start with
// that drive away holds it (nothing is made at that place, nothing fetched though a seeder is there); Change Destination
// takes it there and it downloads
void TstBtDrop::zeroPercentHeldDriveAway()
{
    const Pack p = makePack(QStringLiteral("zero-held"));
    QVERIFY(QDir().mkpath(p.dl));
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err), p.id);
        QVERIFY2(waitFor([&] { return !record(p).value(QStringLiteral("dataDrive")).toString().isEmpty(); }, 15000), "no drive noted at 0 %");
        QCOMPARE(record(p).value(QStringLiteral("dataDriveOf")).toString(), QDir::cleanPath(p.dl));
        QCOMPARE(d.snap(p.id).totalDone, qint64(0));
        d.destroy();
    }
    // another drive, in the kind of identity read here (Linux a uuid, Windows a volume serial: another kind tells nothing)
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0c7a0618")); }));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    Node d(p.dProfile);
    QVERIFY(startHeld(d, p));
    QCOMPARE(d.snap(p.id).folderWaiting, QDir::cleanPath(p.dl));
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(sentNothingSince(*s, p.id, 0, 6000), "fetched while its drive is away");
    QVERIFY2(QDir(p.dl).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).isEmpty(), "something was made at that place");
    QVERIFY(d.be->takeHeldAt(p.id, p.dl));
    QVERIFY(waitFor([&] { return d.snap(p.id).folderWaiting.isEmpty(); }, 20000));
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "not downloaded after Change Destination");
    QTest::qWait(500);
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        COMPARE_WRITTEN(p.file(p.dl, f), p.file(p.src, f));
}

// [btaway-618] round 6 (sweep item 3): a Change Destination that a stop cut before the move began, and the drive it goes
// to is away at the next start (the mount point's own folder there, empty): it waits where it is, paused, with the
// reason; nothing is made at that place. The drive there again: the move goes on
void TstBtDrop::cutMoveToDriveAway()
{
    const Pack p = makePack(QStringLiteral("cut-to-away"));
    {
        std::unique_ptr<Node> sp;
        Node *s = startSeeder(sp, p);
        QVERIFY(s);
        QVERIFY(downloadWhole(s, p));
    }
    const QString dest = p.root + QStringLiteral("/dest");
    QVERIFY(QDir().mkpath(dest));
    const QString root = mx::storageRootOf(dest + QStringLiteral("/."));
    QVERIFY(editRecord(p, [&](QVariantMap &m) {
        m.insert(QStringLiteral("movingTo"), dest);
        m.insert(QStringLiteral("movingSince"), QDateTime::currentMSecsSinceEpoch());
        m.insert(QStringLiteral("movingOwn"), QVariantMap());
        m.insert(QStringLiteral("movingToRoot"), mx::normalizedRoot(root) + QStringLiteral("|uuid:0C7A-0619"));
    }));
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QVERIFY2(waitFor([&] { return d.snap(p.id).cutWaiting; }, 15000), "the cut move does not wait for the drive it goes to");
        QTest::qWait(3000);
        const mx::TorrentSnapshot x = d.snap(p.id);
        QVERIFY(x.paused);
        QVERIFY2(x.cutWhy.contains(QDir::toNativeSeparators(dest)), qPrintable(x.cutWhy));
        QVERIFY2(QDir(dest).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden).isEmpty(), "something was made at that place");
        for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
            COMPARE_WRITTEN(p.file(p.dl, f), p.file(p.src, f));
        d.destroy();
    }
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("movingToRoot"), root); }));   // the drive there again
    Node e(p.dProfile);
    e.create();
    QVERIFY(e.start());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = e.snap(p.id); return QDir::cleanPath(x.savePath) == QDir::cleanPath(dest) && x.finished
                                                                   && x.state != mx::TransferState::Verifying; }, 40000), "the move did not go on");
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        COMPARE_WRITTEN(p.file(dest, f), p.file(p.src, f));
}

// [btaway-618] round 2: a record of 6.17 (no drive noted): the first start that finds its files there notes their drive
void TstBtDrop::dataDriveNotedAtFirstStart()
{
    const Pack p = makePack(QStringLiteral("held-note-617"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(editRecord(p, [](QVariantMap &m) { m.remove(QStringLiteral("dataDrive")); m.remove(QStringLiteral("dataDriveOf")); }));
    QVERIFY(!record(p).contains(QStringLiteral("dataDrive")));
    sp.reset();   // no peer: the note comes from the start, not from data that came
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 20000));
    const QString dl = QDir::cleanPath(p.dl);
    QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("dataDriveOf")).toString() == dl; }, 10000));
    QCOMPARE(record(p).value(QStringLiteral("dataDrive")).toString(), mx::storageRootOf(dl + QStringLiteral("/.")));
}

// [btaway-618] round 2: Remove while it waits for its folder: nothing is deleted or made at a path that is not there, the
// record goes; the drive back, its files are there as they were
void TstBtDrop::removedWhileHeld()
{
    const Pack p = makePack(QStringLiteral("held-removed"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    QVERIFY(QDir().rename(p.dl, away));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 10000));
    d.be->removeTorrent(p.id, false);
    QVERIFY2(waitFor([&] { return !QFileInfo::exists(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".json")); }, 10000),
             "its record stays");
    QTest::qWait(1500);
    QVERIFY2(!QFileInfo::exists(p.dl), "its folder was made");
    QVERIFY(QDir().rename(away, p.dl));
    QTest::qWait(12000);   // a look at held folders (every 10 s) would find it now
    QVERIFY(!QFileInfo::exists(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".json")));
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        COMPARE_WRITTEN(p.file(p.dl, f), p.file(p.src, f));
}

// [btaway-618] round 2: Pause (or Resume) while it waits for its folder: back, it comes paused (running); Resume runs it.
// The worker keeps them as for any torrent not in the session yet (Worker::defer: done once it is added)
void TstBtDrop::pausedWhileHeld()
{
    const Pack p = makePack(QStringLiteral("held-paused"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    for (const bool pause : {true, false}) {
        QVERIFY(QDir().rename(p.dl, away));
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QVERIFY(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 10000));
        qInfo() << "held, paused:" << d.snap(p.id).paused << "; asked:" << (pause ? "Pause" : "Resume");
        if (pause) {
            d.be->resumeTorrent(p.id);
            d.be->pauseTorrent(p.id);
        } else {
            d.be->pauseTorrent(p.id);
            d.be->resumeTorrent(p.id);
        }
        QTest::qWait(1000);
        QVERIFY(!QFileInfo::exists(p.dl));
        QVERIFY(QDir().rename(away, p.dl));
        QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished; }, 40000), "not back");
        QTest::qWait(2000);
        qInfo() << "back, paused:" << d.snap(p.id).paused;
        QVERIFY2(d.snap(p.id).paused == pause, pause ? "paused while it waited, it runs once back" : "resumed while it waited, it is paused once back");
        if (pause) {
            d.be->resumeTorrent(p.id);
            QVERIFY2(waitFor([&] { return !d.snap(p.id).paused; }, 10000), "Resume does not run it");
        }
        QCOMPARE(d.snap(p.id).checksDone, 0);
    }
}

// [btaway-618] round 2: closed and started again twice while it waits: its record and its resume data stay byte for byte
void TstBtDrop::heldOverTwoStarts()
{
    const Pack p = makePack(QStringLiteral("held-twice"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString away = p.root + QStringLiteral("/dl-away");
    QVERIFY(QDir().rename(p.dl, away));
    const QString rec = p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".json");
    const QString res = p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume");
    const QByteArray rec0 = rawFile(rec), res0 = rawFile(res);
    QVERIFY(!rec0.isEmpty());
    qInfo() << "resume data:" << res0.size() << "bytes";
    for (int round = 0; round < 2; ++round) {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 10000));
        QTest::qWait(3000);
        d.destroy();
        QVERIFY2(rawFile(rec) == rec0, qPrintable(QStringLiteral("its record changed (start %1)").arg(round + 1)));
        QVERIFY2(rawFile(res) == res0, qPrintable(QStringLiteral("its resume data changed (start %1)").arg(round + 1)));
        QVERIFY(!QFileInfo::exists(p.dl));
    }
    QVERIFY(QDir().rename(away, p.dl));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished; }, 20000), "not taken up");
    QCOMPARE(d.snap(p.id).checksDone, 0);
}

// [btaway-618] round 2: its files found on another drive than the one its data was noted on, mounted over the noted
// place (6.17 made the folder again below a mount point and downloaded there; the drive with the files of before is
// mounted over it). Round 8: not the noted drive: the pieces it had are read first (the proof). Here a piece of a.bin
// differs from what the resume data says: not proven, held, nothing fetched or written. With that piece as it was (the
// next session): proven, released, the drive noted as read now
void TstBtDrop::driveMountedOverAtStart()
{
    const Pack p = makePack(QStringLiteral("held-mounted-over"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    {
        QFile f(p.file(p.dl, QStringLiteral("a.bin")));
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.seek(kPiece + 100));
        QVERIFY(f.write(QByteArray(64, 'x')) == 64);
    }
    const QByteArray changed = sha1File(p.file(p.dl, QStringLiteral("a.bin")));
    QVERIFY(changed != sha1File(p.file(p.src, QStringLiteral("a.bin"))));
    const QString noted = QStringLiteral("/|uuid:0C7A-0617");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), noted); }));
    QVERIFY(heldAfterProof(p, *s, noted));
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("a.bin"))), changed);
    QVERIFY(QFile::remove(p.file(p.dl, QStringLiteral("a.bin"))));
    QVERIFY(QFile::copy(p.file(p.src, QStringLiteral("a.bin")), p.file(p.dl, QStringLiteral("a.bin"))));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 60000),
             "its own files on the drive mounted over the place: not proven");
    QVERIFY(waitFor([&] { return record(p).value(QStringLiteral("dataDrive")).toString() == mx::storageRootOf(QDir::cleanPath(p.dl) + QStringLiteral("/.")); }, 10000));
}

// [btaway-618] review: a file of the torrent's own that the user unticks after it was downloaded stays the torrent's: at
// the next starts it keeps its name (no "b (2).bin"), nothing is checked again, the file is as it was
void TstBtDrop::untickedOwnFileKeepsItsName()
{
    const Pack p = makePack(QStringLiteral("unticked-own"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const QByteArray had = sha1File(b);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 20000));
        QVERIFY2(waitOrigins(p, {0, 1, 2}), "the origins of its files are not noted");
        d.be->setWantedFiles(p.id, {0, 2});
        QVERIFY(waitFor([&] { return d.snap(p.id).files.size() == 3 && d.snap(p.id).files.at(1).priority == 0; }, 10000));
        QTest::qWait(2500);
        d.destroy();
    }
    for (int round = 0; round < 2; ++round) {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { return d.snap(p.id).files.size() == 3 && d.snap(p.id).finished; }, 20000));
        QTest::qWait(2000);
        const mx::TorrentSnapshot x = d.snap(p.id);
        qInfo() << "start" << round + 1 << ": b is" << x.files.at(1).path << "checks" << x.checksDone << "error" << x.errorText;
        QVERIFY2(slashed(x.files.at(1).path).endsWith(QStringLiteral("/b.bin")), qPrintable(x.files.at(1).path));
        QVERIFY2(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b (2).bin"))), "a second copy of b was made");
        QVERIFY2(!record(p).value(QStringLiteral("names")).toMap().contains(QStringLiteral("1")), "b took another name");
        QVERIFY(x.errorText.isEmpty());
        QCOMPARE(sha1File(b), had);
        d.destroy();
    }
}

// [btaway-618] review: the same with a record that notes no origins (a record before 6.11, a file system without birth
// times: ext4 before statx, FAT/exFAT, NFS): the torrent's own b is taken for somebody else's. It gets a free name once
// (stable over the next starts: no "(3)"), the file at b's name is not touched, a and c stay whole, and the torrent does
// not end in an error with a peer asking for the pieces b shares with them. (Round 5: b's content proves it the
// torrent's, every piece hashes right: it keeps its name; what this row checks holds either way)
void TstBtDrop::untickedOwnFileWithoutOrigin()
{
    const Pack p = makePack(QStringLiteral("unticked-own-noorigin"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const QByteArray had = sha1File(b);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 20000));
        d.be->setWantedFiles(p.id, {0, 2});
        QVERIFY(waitFor([&] { return d.snap(p.id).files.size() == 3 && d.snap(p.id).files.at(1).priority == 0; }, 10000));
        QTest::qWait(2500);
        d.destroy();
    }
    QVERIFY(editRecord(p, [](QVariantMap &m) { m.remove(QStringLiteral("absent")); m.remove(QStringLiteral("origins")); }));
    for (int round = 0; round < 3; ++round) {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        d.ctl->addPeer(p.id, s->endpoint());
        QTest::qWait(8000);
        const mx::TorrentSnapshot x = d.snap(p.id);
        qInfo() << "start" << round + 1 << ": b is" << x.files.at(1).path << "checks" << x.checksDone << "state" << int(x.state)
                << "finished" << x.finished << "error" << x.errorText << "a" << x.files.at(0).done << "/" << x.files.at(0).size
                << "c" << x.files.at(2).done << "/" << x.files.at(2).size;
        QCOMPARE(sha1File(b), had);
        QVERIFY2(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b (3).bin"))), "a third copy of b");
        QVERIFY2(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b (2).bin"))), "b (2) was made though b is not wanted");
        QVERIFY2(x.errorText.isEmpty(), qPrintable(x.errorText));
        COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
        COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
        QVERIFY2(x.files.at(0).done == x.files.at(0).size && x.files.at(2).done == x.files.at(2).size, "a or c not whole any more");
        d.destroy();
    }
    // a peer that wants all of it asks this one (not the seeder) for the pieces b holds: they are read from where the
    // torrent's b is now
    sp.reset();
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 20000));
    const QString lProfile = p.root + QStringLiteral("/leecher-profile"), lDir = p.root + QStringLiteral("/leecher");
    Node l(lProfile);
    l.create();
    QVERIFY(l.start());
    QString err;
    QCOMPARE(l.be->addTorrent(QString(), p.tor, lDir, false, {}, &err), p.id);
    l.ctl->addPeer(p.id, d.endpoint());
    QTest::qWait(15000);
    const mx::TorrentSnapshot x = d.snap(p.id), y = l.snap(p.id);
    qInfo() << "with a peer: this one's error" << x.errorText << "state" << int(x.state) << "paused" << x.paused
            << "; the peer has" << y.totalDone << "of" << y.totalSize << "b" << (y.files.size() == 3 ? y.files.at(1).done : -1);
    QVERIFY2(x.errorText.isEmpty(), qPrintable(x.errorText));
}

// [btfix11-618] review: b is not wanted and was found to be the torrent's own by its content (noted: Record::leftOwn); then the
// user writes a file of their own over it in place (the same inode or file ID and birth time) while OctoMX is closed and c,
// which shares a piece with b, is deleted: Resume fetches c again, and b's share of that piece was written into the user's file
void TstBtDrop::untickedOwnFileWrittenOverNotTaken()
{
    const Pack p = makePack(QStringLiteral("unticked-own-over"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 60000));
        d.be->setWantedFiles(p.id, {0, 2});
        QVERIFY(waitFor([&] { return d.snap(p.id).files.at(1).priority == 0; }, 10000));
        QTest::qWait(2500);
        d.destroy();
    }
    QVERIFY(editRecord(p, [](QVariantMap &m) { m.remove(QStringLiteral("absent")); m.remove(QStringLiteral("origins")); }));
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 20000));
        QTest::qWait(1500);
        d.destroy();
    }
    qInfo() << "noted as its own by its content:" << record(p).value(QStringLiteral("leftOwn")).toMap().keys();
    QVERIFY(record(p).value(QStringLiteral("leftOwn")).toMap().contains(QStringLiteral("1")));
    makeFile(b, 2 * kPiece + 3, 97);   // over it: the same file for the disk
    QVERIFY(QFile::remove(p.file(p.dl, QStringLiteral("c.bin"))));   // c is fetched again: its first piece has b's end
    const QByteArray mine = sha1File(b);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitFor([&] { return d.snap(p.id).filesMissing; }, 30000));
    d.be->setSeedingPaused(p.id, false);   // the user's Resume: it fetches what is missing
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.files.at(2).done == x.files.at(2).size; }, 60000),
             "c was not fetched");
    QTest::qWait(3000);
    qInfo() << "the user's file:" << QFileInfo(b).size() << "bytes, the torrent's b is" << d.snap(p.id).files.at(1).path;
    QVERIFY2(sha1File(b) == mine, "the user's file was written into");
    QVERIFY(slashed(d.snap(p.id).files.at(1).path).endsWith(QStringLiteral("/b (2).bin")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
}

// [btaway-618] round 5: b is not wanted (a and c downloaded), the record notes no origins (a record of 6.10, a file
// system without birth times) and a file is at b's name. Whose it is is told by its content (leftoverIsOwn in
// bt_worker.cpp). "boundary blocks": what an earlier version left, b's share of the pieces it shares with a and c (the
// torrent's bytes) and zeros elsewhere; "zeros": libtorrent made it and wrote nothing (6.11's "file too short"), the
// pieces b shares not had (the resume data says so: here those bits are taken away); "zeros, shorter": the same, not
// sized yet. Each is the torrent's: it keeps its name, the decision is noted (Record::leftOwn) and b ticked later is
// downloaded into it, whole. The user's: "the user's, same length" (other bytes), "zeros, longer" (as "zeros", one byte
// longer than b), "a byte in a hole" (one byte the torrent cannot account for, between the shared pieces), "a byte in a
// shared piece" (that piece no longer hashes right), "zeros where it has pieces" (the resume data has the shared pieces:
// libtorrent would read b's share of them from this file, zeros, not from its part file): b takes a free name, the file
// at b's name is never touched, b ticked later is downloaded under the free name
void TstBtDrop::untickedLeftoverJudged_data()
{
    QTest::addColumn<QString>("mode");
    QTest::addColumn<bool>("ours");
    QTest::newRow("boundary blocks") << QStringLiteral("boundary") << true;
    // [btaway-618] review r6 re-check: zeros prove nothing (no piece with bytes of it hashes right): not the torrent's, it
    // keeps its name and the torrent's b takes a free name (the cost: a file libtorrent made and never wrote stays)
    QTest::newRow("zeros") << QStringLiteral("zeros") << false;
    QTest::newRow("zeros, shorter") << QStringLiteral("short") << false;
    QTest::newRow("the user's, same length") << QStringLiteral("users") << false;
    QTest::newRow("zeros, longer") << QStringLiteral("long") << false;
    QTest::newRow("a byte in a hole") << QStringLiteral("hole") << false;
    QTest::newRow("a byte in a shared piece") << QStringLiteral("shared") << false;
    QTest::newRow("zeros where it has pieces") << QStringLiteral("zerosHad") << false;
    // [btaway-618] review r6 recheck (the reviewer's row): the resume data lists the piece b shares with a as not whole,
    // blocks 0 to 2 written (by the torrent: into its part file, b was not on the disk); at b's name the user's own short
    // file (40000 bytes, all inside those blocks). Rule (b) takes the listed blocks for the torrent's bytes in this file
    QTest::newRow("the user's short file in listed blocks") << QStringLiteral("listed") << false;
}

void TstBtDrop::untickedLeftoverJudged()
{
    QFETCH(QString, mode);
    QFETCH(bool, ours);
    const Pack p = makePack(QStringLiteral("leftover-") + mode);
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 2}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.finished; }, 60000));
        QTest::qWait(1500);
        d.destroy();
    }
    QVERIFY(editRecord(p, [](QVariantMap &m) { m.remove(QStringLiteral("absent")); m.remove(QStringLiteral("origins")); }));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const QString b2 = p.file(p.dl, QStringLiteral("b (2).bin"));
    QVERIFY2(!QFileInfo::exists(b), "b is on the disk though it was never wanted");
    QByteArray src;
    {
        QFile f(p.file(p.src, QStringLiteral("b.bin")));
        QVERIFY(f.open(QIODevice::ReadOnly));
        src = f.readAll();
    }
    const qint64 aSize = 3 * kPiece + 5000;
    const qint64 head = kPiece - aSize % kPiece;                  // b's share of the piece it shares with a
    const qint64 tail = (aSize + src.size()) % kPiece;          // and of the one it shares with c
    if (mode == QLatin1String("zeros") || mode == QLatin1String("short") || mode == QLatin1String("long")) {   // the pieces b shares are not had
        const QString resume = p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume");
        QFile f(resume);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray raw = f.readAll();
        f.close();
        lt::error_code ec;
        lt::add_torrent_params rp = lt::read_resume_data(lt::span<char const>(raw.constData(), raw.size()), ec);
        QVERIFY2(!ec, ec.message().c_str());
        for (const qint64 piece : {aSize / kPiece, (aSize + src.size() - 1) / kPiece})
            if (piece < rp.have_pieces.size()) rp.have_pieces.clear_bit(lt::piece_index_t(int(piece)));
        const std::vector<char> out = lt::write_resume_data_buf(rp);
        QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(f.write(out.data(), qint64(out.size())), qint64(out.size()));
        f.close();
        // [btaway-618] round 8: so it is not finished (a finished torrent that lacks pieces waits for the user's Resume)
        QVERIFY(editRecord(p, [](QVariantMap &m) { m.insert(QStringLiteral("complete"), false); }));
    }
    if (mode == QLatin1String("listed"))
        QVERIFY(listUnfinished(p, int(aSize / kPiece), {0, 1, 2}));
    QByteArray file(src.size(), '\0');
    if (mode == QLatin1String("boundary") || mode == QLatin1String("hole") || mode == QLatin1String("shared")) {
        file.replace(0, int(head), src.left(int(head)));
        file.replace(int(src.size() - tail), int(tail), src.right(int(tail)));
    }
    if (mode == QLatin1String("short")) file.truncate(2 * kPiece);
    if (mode == QLatin1String("long")) file.append('\0');
    if (mode == QLatin1String("hole")) file[int(4 * kPiece + 99)] = 'x';
    if (mode == QLatin1String("shared")) file[int(head / 2)] = char(file.at(int(head / 2)) ^ 0x5a);
    if (mode == QLatin1String("listed")) {
        makeFile(b, 40000, 99);   // the user's own, short
    } else if (mode == QLatin1String("users")) {
        makeFile(b, src.size(), 99);   // the user's own, of b's length
    } else {
        QFile f(b);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(file), qint64(file.size()));
    }
    const QByteArray before = sha1File(b);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    const bool fin = waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.finished; }, mode == QLatin1String("listed") ? 60000 : 20000);
    if (mode != QLatin1String("listed"))   // (review r6 recheck: the listed row is looked at whatever came)
        QVERIFY(fin);
    QTest::qWait(1000);
    const QVariantMap rec = record(p);
    qInfo() << "b is" << d.snap(p.id).files.at(1).path << "; names" << rec.value(QStringLiteral("names")) << "; leftOwn" << rec.value(QStringLiteral("leftOwn"))
            << "; the file at b's name written into:" << (sha1File(b) != before);
    QCOMPARE(rec.value(QStringLiteral("names")).toMap().contains(QStringLiteral("1")), !ours);
    QCOMPARE(rec.value(QStringLiteral("leftOwn")).toMap().contains(QStringLiteral("1")), ours);
    if (!ours) QVERIFY2(sha1File(b) == before, "the user's file was written into");
    d.be->setWantedFiles(p.id, {0, 1, 2});
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.files.at(1).priority > 0 && x.finished; }, 60000),
             "b not downloaded once ticked");
    QTest::qWait(1000);
    qInfo() << "b ticked: it is" << d.snap(p.id).files.at(1).path << "error" << d.snap(p.id).errorText;
    QVERIFY(d.snap(p.id).errorText.isEmpty());
    COMPARE_WRITTEN(ours ? b : b2, p.file(p.src, QStringLiteral("b.bin")));
    if (ours)
        QVERIFY2(!QFileInfo::exists(b2), "a second copy of b");
    else
        QVERIFY2(sha1File(b) == before, "the user's file was written into");
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
}

// [btaway-618] review: the free name of an unwanted file must not be the name of another file of the same torrent. Here
// the torrent holds "b.bin" (not wanted, the user's file is at its name) and "b (2).bin" (wanted, not on the disk yet):
// "b (2).bin" is not free, b takes another name; "b (2).bin" is downloaded whole and only with its own bytes
void TstBtDrop::freeNameNotAnotherFilesName()
{
    Pack p;
    p.root = freshDir(QStringLiteral("free-name-taken"));
    p.src = p.root + QStringLiteral("/src");
    const QString b2 = QStringLiteral("b (2).bin");
    makeFile(p.file(p.src, QStringLiteral("a.bin")), 3 * kPiece + 5000, 21);
    makeFile(p.file(p.src, b2), 2 * kPiece + 333, 22);
    makeFile(p.file(p.src, QStringLiteral("b.bin")), 4 * kPiece + 777, 23);
    makeFile(p.file(p.src, QStringLiteral("c.bin")), 5 * kPiece + 31, 24);
    p.tor = makeTorrent(p.src + QLatin1Char('/') + kTop, kPiece);
    p.id = infoHashOf(p.tor);
    p.seedDir = p.root + QStringLiteral("/seed");
    for (const QString &f : {QStringLiteral("a.bin"), b2, QStringLiteral("b.bin"), QStringLiteral("c.bin")}) {
        QDir().mkpath(p.seedDir + QLatin1Char('/') + kTop);
        QFile::copy(p.file(p.src, f), p.file(p.seedDir, f));
    }
    p.dl = p.root + QStringLiteral("/dl");
    p.sProfile = p.root + QStringLiteral("/s");
    p.dProfile = p.root + QStringLiteral("/d");
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    int bIndex = -1, b2Index = -1;
    QList<int> want;
    {
        lt::error_code ec;
        const lt::add_torrent_params atp = lt::load_torrent_buffer(lt::span<char const>(p.tor.constData(), p.tor.size()), ec, lt::load_torrent_limits{});
        QVERIFY(!ec && atp.ti);
        const lt::file_storage &fs = atp.ti->layout();
        for (int i = 0; i < fs.num_files(); ++i) {
            const QString path = QString::fromStdString(fs.file_path(lt::file_index_t(i)));
            if (fs.pad_file_at(lt::file_index_t(i))) continue;
            if (path.endsWith(QStringLiteral("b.bin")) && !path.endsWith(QStringLiteral("(2).bin"))) bIndex = i;
            else want << i;
            if (path.endsWith(QStringLiteral("b (2).bin"))) b2Index = i;
        }
    }
    QVERIFY(bIndex >= 0 && b2Index >= 0);
    qInfo() << "b is file" << bIndex << ", b (2) is file" << b2Index << "; wanted" << want;
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, want, &err), p.id);
        QVERIFY(waitFor([&] { return d.snap(p.id).hasMetadata; }, 10000));
        QTest::qWait(1500);
        d.destroy();
    }
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    makeFile(b, 4 * kPiece + 777, 97);   // the user's own
    const QByteArray mine = sha1File(b);
    QVERIFY(!QFileInfo::exists(p.file(p.dl, b2)));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitFor([&] { return d.snap(p.id).files.size() == 4; }, 10000));
    const mx::TorrentSnapshot y = d.snap(p.id);
    qInfo() << "b is" << y.files.at(bIndex).path << "; b (2) is" << y.files.at(b2Index).path;
    // review finding (fixed in round 3): the free name never is the name of another file of the torrent
    QVERIFY2(y.files.at(bIndex).path != y.files.at(b2Index).path, "two files of the torrent at one name");
    const bool got = waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 4 && x.files.at(b2Index).done == x.files.at(b2Index).size; }, 60000);
    qInfo() << "b (2) had whole" << got << d.snap(p.id).files.at(b2Index).done << "of" << d.snap(p.id).files.at(b2Index).size << "; on the disk"
            << QFileInfo(p.file(p.dl, b2)).size() << "; state" << int(d.snap(p.id).state) << d.snap(p.id).errorText;
    QVERIFY2(got, "b (2) was not downloaded in 60 s");
    QTest::qWait(1000);
    QCOMPARE(sha1File(b), mine);
    COMPARE_WRITTEN(p.file(p.dl, b2), p.file(p.src, b2));
    // b ticked later: downloaded under its free name, beside "b (2).bin", which keeps its own bytes
    d.be->setWantedFiles(p.id, {0, 1, 2, 3});
    const bool done = waitFor([&] { return d.snap(p.id).finished; }, 30000);
    QTest::qWait(1000);
    const mx::TorrentSnapshot z = d.snap(p.id);
    qInfo() << "b ticked: finished" << done << "b" << z.files.at(bIndex).path << z.files.at(bIndex).done << "/" << z.files.at(bIndex).size
            << "; b (2)" << z.files.at(b2Index).done << "/" << z.files.at(b2Index).size << "error" << z.errorText
            << "; b (2).bin on the disk" << QFileInfo(p.file(p.dl, b2)).size() << "bytes";
    QCOMPARE(sha1File(b), mine);
    COMPARE_WRITTEN(p.file(p.dl, b2), p.file(p.src, b2));
}

// [btaway-618] round 3 (review): b, not wanted, is ticked (Select Files) while the download waits for its folder, and
// the user's own file is at b's name in that folder. When the folder is back the user's file is never written into:
// b is downloaded under a free name beside it (as a tick of a file the torrent did not make, never asked about for a
// download that exists: the [ask-612] question is a new download's)
void TstBtDrop::tickedWhileHeldMeetsUsersFile()
{
    const Pack p = makePack(QStringLiteral("held-ticked"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 2}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.finished; }, 60000));
        QTest::qWait(1500);
        d.destroy();
    }
    const QString away = p.root + QStringLiteral("/dl-away");
    QVERIFY(QDir().rename(p.dl, away));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const QString bAway = p.file(away, QStringLiteral("b.bin"));
    makeFile(bAway, 9 * kPiece + 777, 96);   // the user's own, in the folder that is away
    const QByteArray mine = sha1File(bAway);
    QVERIFY(!mine.isEmpty());
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 10000));
    d.be->setWantedFiles(p.id, {0, 1, 2});
    QTest::qWait(500);
    QVERIFY(QDir().rename(away, p.dl));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3
                                                                       && x.files.at(1).priority > 0 && x.files.at(1).done == x.files.at(1).size; }, 60000),
             "b not downloaded once its folder is back");
    QTest::qWait(1000);
    qInfo() << "b is" << d.snap(p.id).files.at(1).path;
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
    QVERIFY2(sha1File(b) == mine, "the user's file at b's name was written into");   // (once every write is in its file)
}

// [btaway-618] round 3 (review): the user's own file is at b's name in the folder that is away (b, downloaded, is gone),
// and b is unticked (Select Files) while the download waits. The add wants what the user chose then: b is not wanted, so
// the user's file is never written into (before: b was still wanted at the add, its pieces failed the check and were
// fetched again, and their edges went into the user's file once the untick came)
void TstBtDrop::untickedWhileHeldMeetsUsersFile()
{
    const Pack p = makePack(QStringLiteral("held-unticked"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.finished; }, 60000));
        QTest::qWait(1500);
        d.destroy();
    }
    const QString away = p.root + QStringLiteral("/dl-away");
    QVERIFY(QDir().rename(p.dl, away));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const QString bAway = p.file(away, QStringLiteral("b.bin"));
    QVERIFY(QFile::remove(bAway));
    makeFile(bAway, 2 * kPiece + 3, 97);   // the user's own file at b's name
    const QByteArray mine = sha1File(bAway);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 10000));
    d.be->setWantedFiles(p.id, {0, 2});
    QTest::qWait(500);
    QVERIFY(QDir().rename(away, p.dl));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.files.size() == 3 && x.finished
                                                                       && x.files.at(1).priority <= 0; }, 60000),
             "not running again once its folder is back");
    QTest::qWait(3000);
    QVERIFY2(sha1File(b) == mine, "the user's file at the name of the file unticked while it waited was written into");
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
}

// [btaway-618] review r3: as untickedWhileHeldMeetsUsersFile, for a download that is not finished: b is wanted and not
// downloaded yet (no peer), the user's own file is at b's name in the folder that is away, b is unticked and c ticked
// while it waits. c's first piece is shared with b: when c is fetched, that piece's share of b must not go into the user's
// file (the add must want what the user chose then: Worker::sessionAdd, the wish applied before the free-name pass)
// [btfix11-618] "written in place": the user's file has the inode (file ID) and the birth time of the torrent's (a copy over
// it, an editor that keeps the file): only its change time tells. Found under wine, where a new file gets the inode of the
// one deleted and no birth time tells the two apart
void TstBtDrop::untickedUnfinishedWhileHeld_data()
{
    QTest::addColumn<bool>("inPlace");
    QTest::newRow("another file") << false;
    QTest::newRow("written in place") << true;
}

void TstBtDrop::untickedUnfinishedWhileHeld()
{
    QFETCH(bool, inPlace);
    const Pack p = makePack(QStringLiteral("held-unticked-unf"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0}, &err), p.id);
        d.ctl->addPeer(p.id, s->endpoint());
        QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.files.at(0).done == x.files.at(0).size; }, 60000));
        sp.reset();   // no peer from now on: b is wanted and nothing of it comes
        QTest::qWait(1000);
        d.be->setWantedFiles(p.id, {0, 1});
        QVERIFY(waitFor([&] { return d.snap(p.id).files.at(1).priority > 0; }, 10000));
        QTest::qWait(1500);
        d.destroy();
    }
    const QString away = p.root + QStringLiteral("/dl-away");
    QVERIFY(QDir().rename(p.dl, away));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const QString bAway = p.file(away, QStringLiteral("b.bin"));
    qInfo("b there before the user's file: %d (%lld bytes)", int(QFileInfo::exists(bAway)), QFileInfo(bAway).size());
    if (!inPlace)
        QFile::remove(bAway);
    makeFile(bAway, 2 * kPiece + 3, 98);   // the user's own file at b's name
    const QByteArray mine = sha1File(bAway);
    s = startSeeder(sp, p);
    QVERIFY(s);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 10000));
    d.be->setWantedFiles(p.id, {0, 2});
    QTest::qWait(500);
    QVERIFY(QDir().rename(away, p.dl));
    QVERIFY2(waitFor([&] { return d.snap(p.id).folderWaiting.isEmpty(); }, 30000), "not added once its folder is back");
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.size() == 3 && x.files.at(2).done == x.files.at(2).size; }, 60000),
             "c was not fetched");
    QTest::qWait(3000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    for (const mx::TorrentFile &f : x.files) qInfo("  %s prio %d done %lld of %lld", qPrintable(f.path), f.priority, f.done, f.size);
    qInfo("the user's file: %lld bytes (was %lld)", QFileInfo(b).size(), qint64(2 * kPiece + 3));
    QVERIFY2(sha1File(b) == mine, "the user's file at the name of the file unticked while it waited was written into");
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
}

// [btaway-618] round 3 (review): the look at one held folder never comes back (a hard-mounted NFS share, a dead SMB
// share): another held download in another folder is still added when its folder is back; the hung one stays held
void TstBtDrop::hungLookHoldsOnlyItsFolder()
{
    const Pack p = makePack(QStringLiteral("held-hang"));
    const Pack q = makePack(QStringLiteral("held-free"), QStringLiteral("b other.bin"));   // another torrent
    std::unique_ptr<Node> sp, sq;
    Node *s = startSeeder(sp, p);
    Node *s2 = startSeeder(sq, q);
    QVERIFY(s && s2);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err), p.id);
        QCOMPARE(d.be->addTorrent(QString(), q.tor, q.dl, false, {}, &err), q.id);
        d.ctl->addPeer(p.id, s->endpoint());
        d.ctl->addPeer(q.id, s2->endpoint());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished && d.snap(q.id).finished; }, 60000));
        QTest::qWait(1500);
        d.destroy();
    }
    QVERIFY(QDir().rename(p.dl, p.root + QStringLiteral("/dl-away")));
    QVERIFY(QDir().rename(q.dl, q.root + QStringLiteral("/dl-away")));
    qputenv("MX_TEST_HELD_LOOK_HANG", "held-hang");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_HELD_LOOK_HANG"); });
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty() && !d.snap(q.id).folderWaiting.isEmpty(); }, 10000));
    QTest::qWait(12000);   // the first looks are done: the hung one is still out
    QVERIFY(!d.snap(q.id).folderWaiting.isEmpty());
    QVERIFY(QDir().rename(p.root + QStringLiteral("/dl-away"), p.dl));
    QVERIFY(QDir().rename(q.root + QStringLiteral("/dl-away"), q.dl));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(q.id); return x.folderWaiting.isEmpty() && x.finished; }, 40000),
             "the other held download waits for the hung look");
    QCOMPARE(d.snap(q.id).checksDone, 0);
    QTest::qWait(12000);   // more looks came: none for the hung folder
    QVERIFY2(!d.snap(p.id).folderWaiting.isEmpty(), "the download of the hung look was added");
}

// [btaway-618] round 4: at most so many looks are out at a time (4; 1 here, MX_TEST_HELD_LOOK_MAX): the look at one folder
// hangs and keeps its place; the other held download is not looked at again, though its folder is back (it would be
// with a free place: hungLookHoldsOnlyItsFolder)
void TstBtDrop::heldLooksAtMost()
{
    const Pack p = makePack(QStringLiteral("held-cap-hang"));
    const Pack q = makePack(QStringLiteral("held-cap-free"), QStringLiteral("b other.bin"));   // another torrent
    std::unique_ptr<Node> sp, sq;
    Node *s = startSeeder(sp, p);
    Node *s2 = startSeeder(sq, q);
    QVERIFY(s && s2);
    {
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err), p.id);
        QCOMPARE(d.be->addTorrent(QString(), q.tor, q.dl, false, {}, &err), q.id);
        d.ctl->addPeer(p.id, s->endpoint());
        d.ctl->addPeer(q.id, s2->endpoint());
        QVERIFY(waitFor([&] { return d.snap(p.id).finished && d.snap(q.id).finished; }, 60000));
        QTest::qWait(1500);
        d.destroy();
    }
    QVERIFY(QDir().rename(p.dl, p.root + QStringLiteral("/dl-away")));
    QVERIFY(QDir().rename(q.dl, q.root + QStringLiteral("/dl-away")));
    qputenv("MX_TEST_HELD_LOOK_HANG", "-hang");
    qputenv("MX_TEST_HELD_LOOK_MAX", "1");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_HELD_LOOK_HANG"); qunsetenv("MX_TEST_HELD_LOOK_MAX"); });
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty() && !d.snap(q.id).folderWaiting.isEmpty(); }, 10000));
    QTest::qWait(12000);   // the first looks are done: the hung one is still out
    QVERIFY(!d.snap(q.id).folderWaiting.isEmpty());
    QVERIFY(QDir().rename(p.root + QStringLiteral("/dl-away"), p.dl));
    QVERIFY(QDir().rename(q.root + QStringLiteral("/dl-away"), q.dl));
    QTest::qWait(15000);   // looks are due: the one place is the hung look's
    QVERIFY2(!d.snap(q.id).folderWaiting.isEmpty(), "a look beyond the limit was started");
    QVERIFY2(!d.snap(p.id).folderWaiting.isEmpty(), "the download of the hung look was added");
}

// [btaway-618] round 2: one that also waits for a start time ([i2p-1] startAfter) is not released by that timer while its
// folder is away: every release passes the look at its folder
void TstBtDrop::startTimerWhileHeld()
{
    const Pack p = makePack(QStringLiteral("held-timer"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(editRecord(p, [](QVariantMap &m) { m.insert(QStringLiteral("startAfter"), QDateTime::currentMSecsSinceEpoch() + 2000); }));
    const QString away = p.root + QStringLiteral("/dl-away");
    QVERIFY(QDir().rename(p.dl, away));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QTest::qWait(6000);   // the start time is past
    QVERIFY2(!QFileInfo::exists(p.dl), "released by its start timer: its folder was made");
    QVERIFY(!d.snap(p.id).folderWaiting.isEmpty());
    QVERIFY(QDir().rename(away, p.dl));
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished; }, 40000), "not taken up");
    QCOMPARE(d.snap(p.id).checksDone, 0);
}

// [frag-611] review D4: the row is removed (files kept) right while b is aside: b under its name again
void TstBtDrop::removedWhileAside()
{
    qputenv("MX_TEST_DROP_HOLD_ASIDE_MS", "1500");   // the files stay aside 1.5 s
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_HOLD_ASIDE_MS"); });
    const Pack p = makePack(QStringLiteral("rv-removed"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    Node d(p.dProfile);
    QVERIFY(startDownloader(d, *s, p));
    const QByteArray bBefore = sha1File(p.file(p.dl, QStringLiteral("b.bin")));
    d.be->dropFiles(p.id, {1});
    QVERIFY2(whenAside(p, 30000, [&] { d.be->removeTorrent(p.id, false); }), "b was never aside");
    QVERIFY(waitFor([&] { return !d.be->torrents().contains(p.id); }, 20000));
    QVERIFY2(waitFor([&] { return asideFiles(p).isEmpty(); }, 15000), "b is left under the aside name with nothing that knows it");
    QTest::qWait(1000);
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("b.bin"))), bBefore);
    QVERIFY(!QFileInfo::exists(sidecar(p)));
}

// [frag-611] review D4: removed with its files right while b is aside: nothing of it is left
void TstBtDrop::removedWithDeleteWhileAside()
{
    qputenv("MX_TEST_DROP_HOLD_ASIDE_MS", "1500");   // the files stay aside 1.5 s
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_HOLD_ASIDE_MS"); });
    const Pack p = makePack(QStringLiteral("rv-removed-del"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    Node d(p.dProfile);
    QVERIFY(startDownloader(d, *s, p));
    d.be->dropFiles(p.id, {1});
    // back in the session, b not yet put back (the files stay aside 1.5 s)
    QVERIFY2(whenAside(p, 30000, [&] { QTest::qWait(500); d.be->removeTorrent(p.id, true); }), "b was never aside");
    QVERIFY(waitFor([&] { return !d.be->torrents().contains(p.id); }, 20000));
    QVERIFY2(waitFor([&] { return asideFiles(p).isEmpty() && !QFileInfo::exists(p.file(p.dl, QStringLiteral("a.bin"))); }, 15000), "files left");
    const QStringList left = QDir(p.dl + QLatin1Char('/') + kTop).entryList(QDir::Files | QDir::Hidden);
    qInfo() << "left:" << left;
    QVERIFY2(asideFiles(p).isEmpty(), "b is left under the aside name");
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("a.bin"))));
}

// [frag-611] review D4: a kill while b is aside, then at the next start the row is removed (files kept) at once
void TstBtDrop::removedAtStartWhileAside()
{
    qputenv("MX_TEST_DROP_HOLD_ASIDE_MS", "1500");   // the files stay aside 1.5 s after the start
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_HOLD_ASIDE_MS"); });
    const Pack p = makePack(QStringLiteral("rv-removed2"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    QVERIFY(crashChild(p, 4));
    QCOMPARE(asideFiles(p).size(), 1);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.be->removeTorrent(p.id, false);
    QVERIFY(waitFor([&] { return !d.be->torrents().contains(p.id); }, 20000));
    QVERIFY2(waitFor([&] { return asideFiles(p).isEmpty(); }, 15000), "b is left under the aside name with nothing that knows it");
    QTest::qWait(1000);
    QVERIFY(QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
}

// [frag-611] review D4: b is ticked again right while it is aside: the wish after the put back, b whole on the disk
void TstBtDrop::tickedWhileAside()
{
    qputenv("MX_TEST_DROP_HOLD_ASIDE_MS", "1500");   // the files stay aside 1.5 s
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_HOLD_ASIDE_MS"); });
    const Pack p = makePack(QStringLiteral("rv-tick"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    Node d(p.dProfile);
    QVERIFY(startDownloader(d, *s, p));
    const mx::TorrentSnapshot before = d.snap(p.id);
    d.be->dropFiles(p.id, {1});
    // back in the session, b not yet put back (the files stay aside 1.5 s)
    QVERIFY2(whenAside(p, 30000, [&] { QTest::qWait(500); d.be->setWantedFiles(p.id, {0, 1, 2}); }), "b was never aside");
    const Answer a = playEngineKeep(d, p, before.dropSerial, 30000);   // the engine: wanted again, it stays
    qInfo() << "answer" << a.got << a.released;
    QVERIFY(waitIdle(d, p.id, 90000));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const bool whole = waitFor([&] { return sha1File(b) == sha1File(p.file(p.src, QStringLiteral("b.bin"))); }, 30000);
    QVERIFY2(asideFiles(p).isEmpty(), "b's data left under the aside name");
    QVERIFY2(whole, "b, ticked again, is not whole on the disk");
    const QStringList files = QDir(p.dl + QLatin1Char('/') + kTop).entryList(QDir::Files | QDir::Hidden, QDir::Name);
    QCOMPARE(files, (QStringList{QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")}));
}

// [frag-611] review D4: a kill while b is aside, then at the next start b is ticked again at once
void TstBtDrop::tickedAtStartWhileAside()
{
    qputenv("MX_TEST_DROP_HOLD_ASIDE_MS", "1500");   // the files stay aside 1.5 s after the start
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_HOLD_ASIDE_MS"); });
    const Pack p = makePack(QStringLiteral("rv-tick2"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    QVERIFY(crashChild(p, 4));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.be->setWantedFiles(p.id, {0, 1, 2});
    d.ctl->addPeer(p.id, s->endpoint());
    const Answer a = playEngineKeep(d, p, 0, 30000);
    qInfo() << "answer" << a.got << a.released;
    waitIdle(d, p.id, 90000);
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const bool whole = waitFor([&] { return sha1File(b) == sha1File(p.file(p.src, QStringLiteral("b.bin"))); }, 30000);
    QVERIFY2(asideFiles(p).isEmpty(), "b's data left under the aside name");
    QVERIFY2(whole, "b, ticked again, is not whole on the disk");
    const QStringList files = QDir(p.dl + QLatin1Char('/') + kTop).entryList(QDir::Files | QDir::Hidden, QDir::Name);
    QCOMPARE(files, (QStringList{QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")}));
}

// [frag-611] review D4: a move to another folder asked while b is aside: after the drop (b gone), nothing left behind
void TstBtDrop::movedWhileAside()
{
    qputenv("MX_TEST_DROP_HOLD_ASIDE_MS", "1500");   // the files stay aside 1.5 s
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_HOLD_ASIDE_MS"); });
    const Pack p = makePack(QStringLiteral("rv-moved"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    Node d(p.dProfile);
    QVERIFY(startDownloader(d, *s, p));
    const mx::TorrentSnapshot before = d.snap(p.id);
    const QString to = p.root + QStringLiteral("/moved");
    QVERIFY(QDir().mkpath(to));
    d.be->dropFiles(p.id, {1});
    QVERIFY2(whenAside(p, 30000, [&] { d.be->moveStorage(p.id, to); }), "b was never aside");
    const Answer a = playEngine(d, p, before.dropSerial, 30000);
    QVERIFY(a.got);
    QCOMPARE(a.released, QList<int>{1});
    QVERIFY(waitIdle(d, p.id, 60000));
    QVERIFY2(waitFor([&] { return QFileInfo::exists(to + QLatin1Char('/') + kTop + QStringLiteral("/a.bin")); }, 30000), "not moved");
    QTest::qWait(2000);
    const QStringList oldLeft = QDir(p.dl + QLatin1Char('/') + kTop).entryList(QDir::Files | QDir::Hidden);
    const QStringList newLeft = QDir(to + QLatin1Char('/') + kTop).entryList(QDir::Files | QDir::Hidden);
    qInfo() << "old folder:" << oldLeft << "new folder:" << newLeft;
    QVERIFY2(oldLeft.isEmpty(), "files left in the old folder");
    QVERIFY(!newLeft.contains(QStringLiteral("b.bin")));
    for (const QString &n : newLeft) QVERIFY2(!n.contains(QStringLiteral(".octomx-")), qPrintable(n));
    COMPARE_WRITTEN(to + QLatin1Char('/') + kTop + QStringLiteral("/a.bin"), p.file(p.src, QStringLiteral("a.bin")));
}

// [frag-611] review D4: the program quits while b is aside: the next start takes the drop up and ends it
void TstBtDrop::quitWhileAside()
{
    qputenv("MX_TEST_DROP_HOLD_ASIDE_MS", "1500");   // the files stay aside 1.5 s
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_HOLD_ASIDE_MS"); });
    const Pack p = makePack(QStringLiteral("rv-quit"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    {
        Node d(p.dProfile);
        QVERIFY(startDownloader(d, *s, p));
        d.be->dropFiles(p.id, {1});
        QVERIFY2(whenAside(p, 30000, [&] { d.destroy(); }), "b was never aside");
    }
    qInfo() << "after the quit: aside" << asideFiles(p) << "noted" << asideNote(p).size();
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    const Answer a = playEngine(d, p, 0, 30000);
    QVERIFY(a.got);
    QCOMPARE(a.released, QList<int>{1});
    QVERIFY(waitIdle(d, p.id, 60000));
    QVERIFY(waitFor([&] { return !record(p).contains(QStringLiteral("drop")); }, 30000));
    QVERIFY2(asideFiles(p).isEmpty(), "b left under the aside name");
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    // the neighbours the pieces were written back into keep their origins (D6)
    const QVariantMap o = record(p).value(QStringLiteral("origins")).toMap();
    QVERIFY2(o.contains(QStringLiteral("0")) && o.contains(QStringLiteral("2")), qPrintable(QStringLiteral("origins left: ") + o.keys().join(u' ')));
}

// [frag-611] review D3: the sidecar damaged on the disk before its pieces are written back (a kill after the delete), no
// seed at the start: the complete file a, which shares the piece, stays whole (nothing written, the safe way)
void TstBtDrop::damagedSidecar()
{
    const Pack p = makePack(QStringLiteral("rv-sidecar"));
    {
        std::unique_ptr<Node> sp;
        Node *s = startSeeder(sp, p);
        QVERIFY(s);
        downloadAB(*s, p);
        if (QTest::currentTestFailed()) return;
        QVERIFY(crashChild(p, 5));
    }   // the seeder is gone
    QVERIFY(QFileInfo::exists(sidecar(p)));
    writeInto(sidecar(p), QByteArray(64, char(0x7e)), 10);
    const QByteArray aWhole = sha1File(p.file(p.src, QStringLiteral("a.bin")));
    QCOMPARE(sha1File(p.file(p.dl, QStringLiteral("a.bin"))), aWhole);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    playEngine(d, p, 0, 30000);
    QVERIFY(waitIdle(d, p.id, 90000));
    QTest::qWait(1000);
    QVERIFY2(sha1File(p.file(p.dl, QStringLiteral("a.bin"))) == aWhole, "the complete file a was written with the damaged bytes of the sidecar");
    QVERIFY(!record(p).contains(QStringLiteral("drop")));
}

// [frag-611] review D5: somebody writes into b while it is aside: b is not taken as libtorrent's any more
void TstBtDrop::writtenWhileAside()
{
    qputenv("MX_TEST_DROP_HOLD_ASIDE_MS", "1500");   // the files stay aside 1.5 s
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_HOLD_ASIDE_MS"); });
    const Pack p = makePack(QStringLiteral("rv-written"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    Node d(p.dProfile);
    QVERIFY(startDownloader(d, *s, p));
    const mx::TorrentSnapshot before = d.snap(p.id);
    d.be->dropFiles(p.id, {1});
    QVERIFY2(whenAside(p, 30000, [&] { QThread::msleep(20); writeInto(asidePath(p), "somebody else's bytes"); }), "b was never aside");
    QVERIFY(waitFor([&] { return d.snap(p.id).dropSerial > before.dropSerial; }, 30000));
    QVariantMap origin;
    contentAt(d.snap(p.id), 1, &origin);
    QVERIFY2(origin.isEmpty(), "b, written by somebody else while aside, is still taken as libtorrent's");
    d.be->dropFilesDone(p.id, false);
    QVERIFY(waitIdle(d, p.id, 60000));
}

// [frag-611] review D5: a kill while b is aside; somebody writes into it before the next start
void TstBtDrop::writtenAtStartWhileAside()
{
    const Pack p = makePack(QStringLiteral("rv-written2"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    QVERIFY(crashChild(p, 4));
    QCOMPARE(asideFiles(p).size(), 1);
    QTest::qWait(20);
    writeInto(asidePath(p), "somebody else's bytes");
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QVERIFY(waitFor([&] { return d.snap(p.id).dropSerial > 0; }, 30000));
    QVariantMap origin;
    contentAt(d.snap(p.id), 1, &origin);
    QVERIFY2(origin.isEmpty(), "b, written by somebody else while aside, is still taken as libtorrent's");
    d.be->dropFilesDone(p.id, false);
    QVERIFY(waitIdle(d, p.id, 60000));
}

// [frag-611] review D6: the piece b shares with c (wanted, not complete, nothing comes for it) is written back into c:
// that write is OctoMX's own, c keeps its origin with the change time of that write
void TstBtDrop::neighbourKeepsOrigin()
{
    const Pack p = makePack(QStringLiteral("rv-neighbour"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    Node d(p.dProfile);
    QVERIFY(startDownloader(d, *s, p));
    QVERIFY2(record(p).value(QStringLiteral("origins")).toMap().contains(QStringLiteral("2")), "c has no origin before");
    const mx::TorrentSnapshot before = d.snap(p.id);
    d.be->dropFiles(p.id, {1});
    const Answer a = playEngine(d, p, before.dropSerial, 30000);
    QVERIFY(a.got);
    QVERIFY(waitIdle(d, p.id, 60000));
    QTest::qWait(3000);   // looks of the files meanwhile
    const QVariantMap o = record(p).value(QStringLiteral("origins")).toMap();
    QVERIFY2(o.contains(QStringLiteral("2")), "c lost its origin");
    const qint64 noted = o.value(QStringLiteral("2")).toMap().value(QStringLiteral("changed")).toString().toLongLong();
    const qint64 now = mx::fileIdentityOf(p.file(p.dl, QStringLiteral("c.bin"))).changed;
    qInfo("c: noted %lld, now %lld", noted, now);
    QVERIFY2(noted == now, "the write back into c is not noted as OctoMX's own");
}

// [frag-611] the review of 385e34e: b only partly received (whole pieces and blocks of a piece not had yet), dropped,
// its name taken (at the next start after a kill while it was aside, or by the seam right before the put back), the
// engine keeps it. It stays under its hidden name: a visible free name ("b (2).bin") would let the library hash and
// offer an incomplete file. OctoMX writes nothing into the user's file, the drop ends, and a scan of the folder with every type and
// hidden files shared does not list it
void TstBtDrop::partialNameTaken_data()
{
    QTest::addColumn<bool>("atStart");
    QTest::newRow("atStart") << true;
    QTest::newRow("seam") << false;
}

void TstBtDrop::partialNameTaken()
{
    QFETCH(bool, atStart);
    const Pack p = makePack(atStart ? QStringLiteral("drop-partial-start") : QStringLiteral("drop-partial-seam"));
    QVERIFY(QFile::remove(p.file(p.seedDir, QStringLiteral("c.bin"))));   // the seeder never has c: the download runs on
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const QByteArray src = [&] { QFile f(p.file(p.src, QStringLiteral("b.bin"))); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); }();
    // a first and whole: the piece a shares with b is had before the drop, so nothing of it is fetched afterwards (a
    // piece fetched for a neighbour writes its share into the file under b's name, as libtorrent does for any file it
    // finds there; the status file's D1). Then b at 16 kB/s, held at once (100 B/s) when it has a whole piece of its own
    // and the first block of a piece it does not have is on the disk (sparse: what was not written reads as zeros)
    auto d = std::make_unique<Node>(p.dProfile, /*limitLan*/ true);
    d->create();
    QVERIFY(d->start());
    d->ctl->setRateLimits(16 * 1024, 0);
    QString err;
    QCOMPARE(d->be->addTorrent(QString(), p.tor, p.dl, false, {0}, &err), p.id);
    d->ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d->snap(p.id); return x.files.size() > 1 && x.files.value(0).done == x.files.value(0).size; }, 90000), "a did not complete");
    d->be->setWantedFiles(p.id, {0, 1});
    const qint64 bOff = 3 * kPiece + 5000, bSize = 9 * kPiece + 777;
    QString seen;
    const auto partial = [&] {
        const mx::TorrentSnapshot x = d->snap(p.id);
        seen.clear();
        for (int q = 0; q < x.have.size(); ++q) seen += x.have.testBit(q) ? QLatin1Char('1') : QLatin1Char('0');
        seen += QStringLiteral(" b done %1").arg(x.files.value(1).done);
        const int b0 = int(bOff / kPiece), b1 = int((bOff + bSize - 1) / kPiece);
        bool whole = false, block = false;
        QFile f(b);
        if (!f.open(QIODevice::ReadOnly)) return false;
        for (int q = b0 + 1; q < b1; ++q) {   // the pieces inside b
            if (x.have.testBit(q)) {
                whole = true;
                continue;
            }
            const qint64 at = qint64(q) * kPiece - bOff;
            if (f.seek(at) && f.read(16 * 1024) == src.mid(at, 16 * 1024)) block = true;
        }
        return whole && block;
    };
    QVERIFY2(waitFor(partial, 90000), qPrintable(QStringLiteral("b has no whole piece and no block of another one: ") + seen));
    d->ctl->setRateLimits(100, 0);
    d->be->setWantedFiles(p.id, {0, 2});   // b unticked, c wanted (it never comes: the drop is one while it runs)
    QVERIFY2(waitFor([&] { return record(p).value(QStringLiteral("origins")).toMap().contains(QStringLiteral("1")); }, 20000), "b has no origin");
    QVERIFY(waitFor([&] { return d->snap(p.id).files.value(1).priority == 0; }, 10000));
    const mx::FileIdentity bId = mx::fileIdentityOf(b);
    QByteArray mine;
    mx::TorrentSnapshot rel;
    std::unique_ptr<Node> d2;
    if (atStart) {
        d.reset();   // a stop; then the drop in a child that is killed while b is aside
        QVERIFY(crashChild(p, 4));
        QCOMPARE(asideFiles(p).size(), 1);
        makeFile(b, bSize, 99);   // the user's own, under b's name
        mine = sha1File(b);
        d2 = std::make_unique<Node>(p.dProfile);
        d2->create();
        QVERIFY(d2->start());
        QVERIFY(waitFor([&] { return d2->snap(p.id).dropSerial > 0; }, 60000));
        rel = d2->snap(p.id);
    } else {
        qputenv("MX_TEST_DROP_NAME_TAKEN", "1");
        const qint64 serial = d->snap(p.id).dropSerial;
        d->be->dropFiles(p.id, {1});
        const bool got = waitFor([&] { return d->snap(p.id).dropSerial > serial; }, 30000);
        qunsetenv("MX_TEST_DROP_NAME_TAKEN");
        QVERIFY(got);
        mine = sha1File(b);
        rel = d->snap(p.id);
    }
    Node &n = atStart ? *d2 : *d;
    QCOMPARE(rel.dropReleased, QList<int>{1});
    qint64 verified = 0;
    int blocks = 0;
    QString at;
    for (const mx::TorrentFileContent &c : rel.dropContent)
        if (c.index == 1) {
            at = c.at;
            for (const mx::TorrentContentPart &cp : c.parts) {
                verified += cp.written ? 0 : cp.length;
                blocks += cp.written ? 1 : 0;
            }
        }
    qInfo("b: %lld of %lld bytes verified, %d parts in blocks, decided at %s", verified, bSize, blocks, qPrintable(QFileInfo(at).fileName()));
    QVERIFY2(verified >= kPiece && verified < bSize, "b is not partly had");
    QVERIFY2(!at.isEmpty() && mx::fileIdentityOf(at).sameFile(bId),
             qPrintable(QStringLiteral("b is not decided where it is: at %1, id %2, b's id %3").arg(at, QString::fromLatin1(mx::fileIdentityOf(at).id.toHex()),
                                                                                                QString::fromLatin1(bId.id.toHex()))));
    n.be->dropFilesDone(p.id, false);   // the engine keeps it
    QVERIFY2(waitIdle(n, p.id, 60000), "the drop did not end");
    QVERIFY(waitFor([&] { return !record(p).contains(QStringLiteral("drop")); }, 20000));
    QTest::qWait(1000);
    const QString dir = p.dl + QLatin1Char('/') + kTop;
    const QStringList files = QDir(dir).entryList(QDir::Files | QDir::Hidden, QDir::Name);
    qInfo() << "folder:" << files;
    QVERIFY2(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b (2).bin"))), "the incomplete b got a visible name");
    QCOMPARE(asideFiles(p).size(), 1);
    QVERIFY2(mx::fileIdentityOf(asidePath(p)).sameFile(bId), "the file under the hidden name is not b");
#ifdef MX_HAVE_CORE
    // the library: every type, hidden files too; a.bin is listed, b's data under its hidden name is not
    mx::SimpleSettings settings;
    settings.setValue(mx::keys::library::WatchFolders, false);
    settings.setValue(mx::keys::library::SharedTypes, mx::sharedTypeIds());
    settings.setValue(mx::keys::library::ShareUnlistedTypes, true);
    settings.setValue(mx::keys::library::ShareHidden, true);
    mx::Database db;
    QVERIFY(db.open(p.root + QStringLiteral("/library.db")));
    auto lib = std::make_unique<mx::Library>(&settings, &db);
    lib->addFolder(dir, true);
    lib->start();
    QVERIFY(lib->waitIdle(60000));
    QStringList shared;
    for (const mx::SharedFile &f : lib->sharedFiles()) shared << f.name;
    shared.sort();
    qInfo() << "shared:" << shared;
    QVERIFY2(shared.contains(QStringLiteral("a.bin")), "the scan did not run");
    for (const QString &f : std::as_const(shared))
        QVERIFY2(!f.contains(QStringLiteral(".octomx-")) && f != QLatin1String("b (2).bin"), qPrintable(QStringLiteral("shared: ") + f));
    lib.reset();
#endif
    // the user's file last. At the start the piece b shares with a, held for the drop and not written back into the taken
    // name, is fetched again for a, and libtorrent writes its share for b into the file it finds under b's name (its rule
    // for any file there; the README says so). Nothing beyond that share may change, nor the size
    if (atStart) {
        const QString ref = p.root + QStringLiteral("/ref.bin");
        makeFile(ref, bSize, 99);
        QCOMPARE(sha1File(ref), mine);
        QFile x(b), y(ref);
        QVERIFY(x.open(QIODevice::ReadOnly) && y.open(QIODevice::ReadOnly));
        const QByteArray bx = x.readAll(), by = y.readAll();
        const qint64 share = 4 * kPiece - bOff;
        QCOMPARE(bx.size(), by.size());
        QVERIFY2(bx.mid(share) == by.mid(share), "the user's file changed beyond the share of the piece fetched for a");
        return;
    }
    QCOMPARE(sha1File(b), mine);
}

// [drop-612] 1: a finished torrent asked to drop files of which none is on the disk (the shared piece of b went into the
// part file; a file deleted meanwhile) answers "nothing now" (a new dropSerial, nothing released). Before, it did not
// answer: the engine took the drop for open and asked nothing more for 10 minutes
void TstBtDrop::finishedNothingOnDisk()
{
    const Pack p = makePack(QStringLiteral("drop-none"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QString err;
    QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0}, &err), p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "a downloaded");
    QVERIFY(waitIdle(d, p.id));
    QVERIFY(!QFileInfo::exists(p.file(p.dl, p.bName)));
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("c.bin"))));
    const mx::TorrentSnapshot before = d.snap(p.id);
    d.be->dropFiles(p.id, {1, 2});
    const Answer a = playEngine(d, p, before.dropSerial, 10000);
    QVERIFY2(a.got, "no answer");
    QVERIFY(a.released.isEmpty());
    QVERIFY(!d.snap(p.id).dropRunning);
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
}

// [drop-612] 3: a whole piece of b that came after the resume data the drop edits (blocks asked for before the holds,
// written before the torrent left the session; MX_TEST_DROP_LATE_PIECE leaves one out of that resume data's account) is
// on the disk with the torrent's bytes. The content the engine checks must account for it, or b stays for good ("data
// where the torrent has none"). The engine's own content rule decides here (engine::contentFits)
//   theTorrents: b goes; otherBytes: 16 other bytes in that piece on the disk (written after the resume data): the
//   piece adds nothing, b stays ("data where the torrent has none") and the drop ends with b as it is
//   handleGone [load-612]: otherBytes, and libtorrent has released the torrent that left when the rule looks at b (its
//   calls throw; MX_TEST_DROP_HANDLE_GONE): the drop goes on (seen once on a busy machine: no answer in 30 s, and the
//   torrent stayed out of the session)
void TstBtDrop::latePieceInContent_data()
{
    QTest::addColumn<int>("mode");
    QTest::newRow("theTorrents") << 1;
    QTest::newRow("otherBytes") << 2;
    QTest::newRow("handleGone") << 3;
}

void TstBtDrop::latePieceInContent()
{
#ifndef MX_HAVE_CORE
    QSKIP("needs the engine's content rule (mxcore)");
#else
    QFETCH(int, mode);
    const Pack p = makePack(QStringLiteral("drop-late%1").arg(mode));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    qputenv("MX_TEST_DROP_LATE_PIECE", QByteArray::number(qMin(mode, 2)));
    if (mode == 3) qputenv("MX_TEST_DROP_HANDLE_GONE", "1");
    const auto unset = qScopeGuard([] {
        qunsetenv("MX_TEST_DROP_LATE_PIECE");
        qunsetenv("MX_TEST_DROP_HANDLE_GONE");
    });
    Node d(p.dProfile);
    QVERIFY(startDownloader(d, *s, p));
    const QDateTime aTime = QFileInfo(p.file(p.dl, QStringLiteral("a.bin"))).lastModified();
    const mx::TorrentSnapshot before = d.snap(p.id);
    QVERIFY(!before.finished);
    d.be->dropFiles(p.id, {1});
    QVERIFY2(waitFor([&] { return d.snap(p.id).dropSerial > before.dropSerial; }, 30000), "no answer to the drop");
    const mx::TorrentSnapshot x = d.snap(p.id);
    QCOMPARE(x.dropReleased, QList<int>{1});
    const QString b = QDir(x.savePath).filePath(x.files.at(1).path);
    mx::engine::ContentRule rule;
    rule.maxSize = x.files.at(1).size;
    bool known = false;
    for (const mx::TorrentFileContent &c : x.dropContent)
        if (c.index == 1 && c.known) {
            known = true;
            for (const mx::TorrentContentPart &cp : c.parts) rule.parts << mx::engine::ContentPart{cp.offset, cp.length, cp.sha1, cp.bytes, cp.written};
            rule.origin = mx::FileIdentity::fromVariant(c.origin);
        }
    QVERIFY2(known, "no content of b");
    QFile f(b);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QString why;
    const bool fits = mx::engine::contentFits([&](qint64 at, char *buf, qint64 n) { return f.seek(at) && f.read(buf, n) == n; }, f.size(), rule,
                                              nullptr, &why);
    f.close();
    if (mode >= 2) {
        QVERIFY2(!fits, "b with other bytes in a piece would go");
        QCOMPARE(why, QStringLiteral("data where the torrent has none"));
        d.be->dropFilesDone(p.id, false);
        QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
        QVERIFY(QFileInfo::exists(b));
        return;
    }
    QVERIFY2(fits, qPrintable(QStringLiteral("b would stay: ") + why));
    QVERIFY(QFile::remove(b));
    d.be->dropFilesDone(p.id, true);
    checkDropped(d, p, aTime, before.checksDone, 0);
#endif
}

// [drop3-612] the piece b shares with a, completed by libtorrent after the edges were read (blocks asked for before the
// holds; MX_TEST_DROP_LATE_EDGE takes it for one not had then): the torrent that comes back cannot check it (b is set
// aside), and it was fetched again from a source that may not come back for a long time (engine_widen_files
// untickedFragmentsGo(late): 14649 bytes of a wanted file missing for 120 s, "Finding sources"). Here no source is left
// when the drop runs: a is whole again from the drop alone
void TstBtDrop::lateEdgeWrittenBack()
{
    const Pack p = makePack(QStringLiteral("drop-lateedge"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    qputenv("MX_TEST_DROP_LATE_EDGE", "1");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_LATE_EDGE"); });
    Node d(p.dProfile);
    QVERIFY(startDownloader(d, *s, p));
    const mx::TorrentSnapshot before = d.snap(p.id);
    QCOMPARE(before.files.at(0).done, before.files.at(0).size);
    sp.reset();   // the only source is gone
    d.be->dropFiles(p.id, {1});
    const Answer a = playEngine(d, p, before.dropSerial);
    QVERIFY2(a.got, "no answer to the drop");
    QCOMPARE(a.released, QList<int>{1});
    QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
    const bool whole = waitFor([&] {
        const mx::TorrentSnapshot x = d.snap(p.id);
        return x.files.at(0).done == x.files.at(0).size && x.state != mx::TransferState::Verifying;
    }, 30000);
    if (!whole) dump(d, p.id, "d");
    QVERIFY2(whole, "a is not whole after the drop without a source");
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("a.bin")), p.file(p.src, QStringLiteral("a.bin")));
    QVERIFY(!QFileInfo::exists(p.file(p.dl, p.bName)));
}

// [drop-612] an HTTP tracker on 127.0.0.1 that answers a "stopped" only after holdStopMs, and notes when each ask came and
// when it was answered (ms of its own clock)
namespace {
class SlowStopTracker : public QTcpServer {
public:
    struct Ask { QString event; qint64 left = -1, cameMs = -1, answeredMs = -1; };
    QList<Ask> asks;
    int holdStopMs = 700;
    QElapsedTimer clock;
    SlowStopTracker()
    {
        clock.start();
        listen(QHostAddress::LocalHost);
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = nextPendingConnection()) {
                connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
                connect(s, &QTcpSocket::readyRead, this, [this, s] {
                    const QByteArray q = s->property("q").toByteArray() + s->readAll();
                    s->setProperty("q", q);
                    if (!q.contains("\r\n\r\n") || s->property("answered").toBool()) return;
                    s->setProperty("answered", true);
                    const QString line = QString::fromLatin1(q).section(QLatin1Char('\n'), 0, 0);
                    auto arg = [&line](const char *k) {
                        return line.section(QStringLiteral("%1=").arg(QLatin1String(k)), 1).section(QLatin1Char('&'), 0, 0).section(QLatin1Char(' '), 0, 0);
                    };
                    Ask a;
                    a.event = arg("event");
                    a.left = arg("left").toLongLong();
                    a.cameMs = clock.elapsed();
                    const int i = int(asks.size());
                    asks << a;
                    QPointer<QTcpSocket> ps(s);
                    QTimer::singleShot(a.event == QLatin1String("stopped") ? holdStopMs : 0, this, [this, ps, i] {
                        if (!ps) return;
                        const QByteArray body = "d8:intervali1800e5:peers0:e";
                        ps->write("HTTP/1.0 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
                        ps->disconnectFromHost();
                        asks[i].answeredMs = clock.elapsed();
                    });
                });
            }
        });
    }
    QString url() const { return QStringLiteral("http://127.0.0.1:%1/announce").arg(serverPort()); }
    QString text() const
    {
        QStringList o;
        for (const Ask &a : asks)
            o << QStringLiteral("[%1 left %2 came %3 answered %4]").arg(a.event.isEmpty() ? QStringLiteral("-") : a.event).arg(a.left).arg(a.cameMs).arg(a.answeredMs);
        return o.join(QLatin1Char(' '));
    }
};
} // namespace

// [drop-612] 4: a drop while it runs takes the torrent out of the session and back. Its tracker must have handled the
// "stopped" before the "started" of the torrent that came back reaches it: a tracker that keys peers by address and port
// would drop us on a late "stopped" until the next announce (often 30 minutes). Here the tracker answers a "stopped"
// 700 ms late; the "started" must come after that answer. slowStop: the tracker answers 1500 ms late, after libtorrent's
// time limit for a stop (1 s): the "started" comes 2 s after the stop or later (the tracker may still take the stop).
// lateStop [drop3-612]: slowStop, and the pause leaves 600 ms after the drop asked for it (MX_TEST_DROP_PAUSE_LATE; a busy
// machine: in a full run the start came 1.6 s after the stop, the 2 s were counted from the ask)
void TstBtDrop::trackerStopBeforeStart_data()
{
    QTest::addColumn<int>("holdStopMs");
    QTest::addColumn<int>("pauseLateMs");
    QTest::newRow("answered") << 700 << 0;
    QTest::newRow("slowStop") << 1500 << 0;
    QTest::newRow("lateStop") << 1500 << 600;
}

void TstBtDrop::trackerStopBeforeStart()
{
    QFETCH(int, holdStopMs);
    QFETCH(int, pauseLateMs);
    SlowStopTracker tracker;
    tracker.holdStopMs = holdStopMs;
    QVERIFY(tracker.isListening());
    Pack p = makePack(QStringLiteral("drop-tracker%1").arg(holdStopMs));
    {
        lt::create_torrent ct(mxtest::torrentFiles(QDir::toNativeSeparators(p.src + QLatin1Char('/') + kTop).toStdString()), kPiece, lt::create_torrent::v1_only);
        lt::set_piece_hashes(ct, QDir::toNativeSeparators(p.src).toStdString());
        ct.add_tracker(tracker.url().toStdString());
        std::vector<char> out;
        lt::bencode(std::back_inserter(out), ct.generate());
        p.tor = QByteArray(out.data(), int(out.size()));
        QCOMPARE(infoHashOf(p.tor), p.id);
    }
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    downloadAB(*s, p);
    if (QTest::currentTestFailed()) return;
    const int asked = int(tracker.asks.size());
    Node d(p.dProfile);
    QVERIFY(startDownloader(d, *s, p));
    QVERIFY2(waitFor([&] {
        for (int i = asked; i < tracker.asks.size(); ++i)
            if (tracker.asks.at(i).left > 0 && tracker.asks.at(i).event == QLatin1String("started")) return true;
        return false;
    }, 30000), qPrintable(QStringLiteral("the tracker did not hear the start: ") + tracker.text()));
    // [load-612] libtorrent has the tracker's answer to a start (start_sent; after a check at the start it sends one
    // again): the drop waits for the stop of a start that was answered
    QVERIFY2(waitFor([&] {
        const mx::TorrentDiag dg = d.be->torrentDiagnostics(p.id);
        return !dg.trackers.isEmpty() && dg.trackers.first().working && !dg.trackers.first().updating;
    }, 30000), "the start was not answered");
    // [load-612] the asks are told apart by when the worker said it began the drop and paused the torrent for it (before,
    // by the asks counted 500 ms after the start was heard: on a busy machine libtorrent's second start after the check at
    // the start came later and was taken for the start of the torrent that came back, "the start came first")
    g_dropAt = -1;
    g_pausedAt = -1;
    g_markClock = &tracker.clock;
    const auto unmark = qScopeGuard([] { g_markClock = nullptr; });
    const mx::TorrentSnapshot x = d.snap(p.id);
    if (pauseLateMs > 0) qputenv("MX_TEST_DROP_PAUSE_LATE", QByteArray::number(pauseLateMs));
    const auto unlate = qScopeGuard([] { qunsetenv("MX_TEST_DROP_PAUSE_LATE"); });
    d.be->dropFiles(p.id, {1});
    const Answer a = playEngine(d, p, x.dropSerial, 30000);
    QVERIFY(a.got);
    QCOMPARE(a.released, QList<int>{1});
    // the stop of the torrent that leaves: the first after the drop began; the start of the one that comes back: the first
    // after the pause (libtorrent sends no start for a tracker that has answered one until the torrent stops announcing)
    int stopped = -1, started = -1;
    const bool both = waitFor([&] {
        const qint64 dropAt = g_dropAt, pausedAt = g_pausedAt;
        if (dropAt >= 0 && pausedAt < 0 && !d.snap(p.id).dropRunning) return true;   // no stop to wait for (below)
        if (dropAt < 0 || pausedAt < 0) return false;
        for (int i = 0; i < tracker.asks.size(); ++i) {
            const SlowStopTracker::Ask &k = tracker.asks.at(i);
            if (k.left <= 0) continue;   // the seeder's
            if (stopped < 0 && k.event == QLatin1String("stopped") && k.cameMs >= dropAt) stopped = i;
            else if (started < 0 && k.event == QLatin1String("started") && k.cameMs > pausedAt) started = i;
        }
        return stopped >= 0 && started >= 0 && (holdStopMs > 1000 || tracker.asks.at(stopped).answeredMs >= 0);
    }, 30000);
    qInfo("tracker: %s; the drop began at %lld, paused at %lld", qPrintable(tracker.text()), qint64(g_dropAt), qint64(g_pausedAt));
    if (g_dropAt >= 0 && g_pausedAt < 0 && both) {
        // libtorrent had no answer to a start when the drop paused the torrent (the tracker diagnostics are 5 s old at
        // most): it sends no stop then, and there is nothing to wait for. The order is not tested in this run
        qWarning("the drop had no stop to wait for (no answered start when it paused): the order is not tested in this run");
        QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
        QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
        return;
    }
    QVERIFY2(both, "no stop and start");
    QVERIFY2(started > stopped, "the start came first");
    if (holdStopMs > 1000)
        QVERIFY2(tracker.asks.at(started).cameMs - tracker.asks.at(stopped).cameMs >= 1900, "the start came less than 2 s after a stop that was not answered");
    else
        QVERIFY2(tracker.asks.at(started).cameMs >= tracker.asks.at(stopped).answeredMs, "the start came before the stop was answered");
    QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b.bin"))));
}

// [stay-612] the seeder has every file; the downloader has a and b, then wants a and c at 50 KB/s and b goes while c
// downloads. The drop's synced writes take 3 s: c gets blocks meanwhile, after the resume data the drop edits
void TstBtDrop::stayingBlocksKnown()
{
    const Pack p = makePack(QStringLiteral("drop-stay"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    Node d(p.dProfile, true);   // its limits apply on the loopback
    d.create();
    QVERIFY(d.start());
    QString err;
    QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 1}, &err), p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 60000));
    QVERIFY(waitIdle(d, p.id));
    QVERIFY2(waitOrigins(p, {1}), "b has an origin");   // [load-612] was a wait of 2.5 s
    qputenv("MX_TEST_DROP_SLOW_SYNC_MS", "3000");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_SLOW_SYNC_MS"); });
    d.ctl->setRateLimits(50 * 1000, 0);
    d.be->setWantedFiles(p.id, {0, 2});
    QVERIFY(waitFor([&] { return !d.snap(p.id).finished; }, 10000));
    QTest::qWait(1000);
    const mx::TorrentSnapshot before = d.snap(p.id);
    d.be->dropFiles(p.id, {1});
    const Answer a = playEngine(d, p, before.dropSerial, 30000);
    QVERIFY2(a.got && a.released == QList<int>{1}, "b released");
    QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
    d.ctl->setRateLimits(0, 0);
    QVERIFY2(waitFor([&] { return d.snap(p.id).finished; }, 60000), "c complete");
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
    QTest::qWait(1500);   // the seeder's counts
    const qint64 total = QFileInfo(p.file(p.src, QStringLiteral("a.bin"))).size() + QFileInfo(p.file(p.src, p.bName)).size()
                         + QFileInfo(p.file(p.src, QStringLiteral("c.bin"))).size();
    const qint64 sent = s->snap(p.id).uploadedBytes;
    qInfo("the seeder sent %lld bytes for a torrent of %lld", sent, total);
    QVERIFY2(sent <= total + kPiece, qPrintable(QStringLiteral("%1 bytes sent twice").arg(sent - total)));
    // what it claims is on the disk
    const mx::TorrentSnapshot x = d.snap(p.id);
    d.be->recheck(p.id);
    QVERIFY(waitFor([&] { return d.snap(p.id).checksDone > x.checksDone && d.snap(p.id).state != mx::TransferState::Verifying; }, 60000));
    QCOMPARE(d.snap(p.id).have, x.have);
}

// [stay-612] a finished torrent, c unticked and dropped: the piece b shares with c is read, c goes, the check takes the
// piece, and it is written back (add_piece) into b. That write is libtorrent's (OctoMX asked for it): b keeps its origin
// and the change time noted is the one after the write. MX_TEST_DROP_LOOK_AFTER_PUT: the rule looks at b 1 s after the
// write back (as a look that saw b's count the same before and after it does; once in 30 runs of tst_engine_widen's
// twice row: "file 1 was changed by another program")
void TstBtDrop::writtenBackKeepsOrigin()
{
    const Pack p = makePack(QStringLiteral("drop-putback"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QString err;
    QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 1, 2}, &err), p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY(waitFor([&] { return d.snap(p.id).finished; }, 60000));
    QVERIFY(waitIdle(d, p.id));
    QVERIFY2(waitOrigins(p, {1}), "b has an origin");   // [load-612] was a wait of 2.5 s
    const QString b = p.file(p.dl, p.bName);
    const qint64 bBefore = mx::fileIdentityOf(b).changed;
    d.be->setWantedFiles(p.id, {0, 1});
    QVERIFY(waitFor([&] { return d.snap(p.id).files.value(2).priority == 0; }, 10000));
    QVERIFY(d.snap(p.id).finished);
    qputenv("MX_TEST_DROP_LOOK_AFTER_PUT", "1000");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_DROP_LOOK_AFTER_PUT"); });
    const mx::TorrentSnapshot before = d.snap(p.id);
    const int b1 = piecesOf(before, 1).second;   // a plain variable: a lambda below takes it (C++17)
    d.be->dropFiles(p.id, {2});
    const Answer a = playEngine(d, p, before.dropSerial, 30000);
    QVERIFY2(a.got && a.released == QList<int>{2}, "c released");
    QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
    QVERIFY2(waitFor([&] { return d.snap(p.id).have.testBit(b1); }, 10000), "the piece b shares with c is back");
    QTest::qWait(4000);   // the seam's look, the flush and the look after it
    QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("c.bin"))));
    COMPARE_WRITTEN(b, p.file(p.src, p.bName));
    const qint64 bNow = mx::fileIdentityOf(b).changed;
    QVERIFY2(bNow != bBefore, "the write back did not reach b (nothing to look at)");
    d.destroy();   // the close writes what is noted
    const QVariantMap o = record(p).value(QStringLiteral("origins")).toMap();
    qInfo("b: changed %lld before the drop, %lld after; noted %s", bBefore, bNow,
          qPrintable(o.value(QStringLiteral("1")).toMap().value(QStringLiteral("changed")).toString()));
    QVERIFY2(o.contains(QStringLiteral("1")), "the write back into b was taken for another program's");
    QCOMPARE(o.value(QStringLiteral("1")).toMap().value(QStringLiteral("changed")).toString().toLongLong(), bNow);
}

// [flakes-618] r2 d downloads a and b, 13 pieces, all from the seeder. The seeder pauses (its connection to d ends, as one
// that closes the upload-only connection while the drop's holds make d finished: tst_engine_widen
// untickedFragmentsGo(chosen)), d wants a and c, and b goes while it runs: the torrent leaves the session and comes back
// with what its resume data holds. c comes only from the seeder (no tracker, no DHT, and the seeder dials d itself only a
// minute after its pause, min_reconnect_time), so the torrent knows it again only through the resume data. [lt4-618]
// libtorrent left the seeder out of it: a peer's trust points were kept at 8 at most in a signed field of 4 bits, the
// 8th good piece made them -8, the 13th -3, and a peer under 0 is not written (the patch -trust-points keeps them at 7).
// The drop then gave back the peers the torrent had dialled (Torrent::dialled, [flakes-618] r2), which is no longer
// needed: with the patch a peer is left out only when libtorrent counts it failed or sending bad data. The seeder
// resumes before the drop ends: the torrent that comes back dials it at once. Before: never ("Finding sources" for good)
void TstBtDrop::seedClosedBeforeDrop()
{
    const Pack p = makePack(QStringLiteral("seedclosed"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    QString err;
    QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {0, 1}, &err), p.id);
    d.ctl->addPeer(p.id, s->endpoint());
    const auto abHere = [&] {
        const mx::TorrentSnapshot x = d.snap(p.id);
        return x.hasMetadata && x.finished && x.files.size() == 3 && x.files.at(1).size > 0 && x.files.at(0).done == x.files.at(0).size
               && x.files.at(1).done == x.files.at(1).size;
    };
    QVERIFY2(waitFor(abHere, 60000), "a and b downloaded");
    QVERIFY(waitIdle(d, p.id));
    QVERIFY2(waitOrigins(p, {0, 1}), "a and b have an origin");   // made by libtorrent: dropped while it runs
    s->be->pauseTorrent(p.id);
    QElapsedTimer sincePause;
    sincePause.start();
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.peers + x.seeds == 0; }, 30000), "the connection to the seeder ended");

    // the resume data written after it holds the seeder, the one peer d knows
    const QString resume = p.dProfile + QStringLiteral("/bt/torrents/%1.fastresume").arg(p.id);
    const QDateTime r0 = QFileInfo(resume).lastModified();
    d.be->setWantedFiles(p.id, {0, 2});   // b unticked, c wanted
    QVERIFY(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.files.value(1).priority == 0 && !x.finished; }, 30000));
    QVERIFY2(waitFor([&] { return QFileInfo(resume).lastModified() != r0; }, 15000), "the resume data was written");
    QTest::qWait(200);
    {
        QFile f(resume);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray b = f.readAll();
        lt::error_code ec;
        const lt::add_torrent_params rp = lt::read_resume_data(lt::span<char const>(b.constData(), b.size()), ec);
        QVERIFY2(!ec, ec.message().c_str());
        QStringList saved;
        // (not the address of Worker::wakeTorrent's dial, 192.0.2.n of TEST-NET-1: the widening dials it to wake libtorrent,
        // and it is in the resume data until that dial has failed: [btaway-618] round 8c, red now and then)
        for (const lt::tcp::endpoint &e : rp.peers)
            if (!QString::fromStdString(e.address().to_string()).startsWith(QLatin1String("192.0.2.")))
                saved << QStringLiteral("%1:%2").arg(QString::fromStdString(e.address().to_string())).arg(e.port());
        qInfo() << "peers in the resume data:" << saved << "; the seeder" << s->endpoint();
        QCOMPARE(saved, QStringList{s->endpoint()});
    }

    const mx::TorrentSnapshot before = d.snap(p.id);
    s->be->resumeTorrent(p.id);   // before the drop ends: the dial given back at the add reaches it at once
    d.be->dropFiles(p.id, {1});
    const Answer a = playEngine(d, p, before.dropSerial, 30000);
    QVERIFY2(a.got && a.released == QList<int>{1}, "b released while it runs");
    QVERIFY2(waitIdle(d, p.id, 60000), "the drop ended");
    // within the minute after the pause: the seeder did not dial d itself
    const qint64 left = 55000 - sincePause.elapsed();
    QVERIFY2(left > 5000, qPrintable(QStringLiteral("the drop ended %1 ms after the pause").arg(sincePause.elapsed())));
    QElapsedTimer t;
    t.start();
    const bool got = waitFor([&] { return d.snap(p.id).finished; }, int(qMin<qint64>(left, 20000)));
    qInfo("c came from the seeder %lld ms after the drop, %lld ms after its pause (%s)", t.elapsed(), sincePause.elapsed(), got ? "whole" : "not whole");
    if (!got) {
        dump(d, p.id, "d");
        dump(*s, p.id, "s");
    }
    QVERIFY2(got, "c did not come from the seeder after the drop: the torrent came back without it");
    COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("c.bin")), p.file(p.src, QStringLiteral("c.bin")));
    QVERIFY(!QFileInfo::exists(p.file(p.dl, p.bName)));
}

// [btaway-618] r8b review (the reviewer's row): rule (b) "a piece that hashes right holds a byte of THAT file that is not
// zero". The boundary piece 3 holds the last bytes of a and only the FIRST 8 BYTES of b (a is 4 pieces less 8 bytes). A
// download in progress claims pieces 0..3 (a whole, and so those 8 bytes of b). Another drive noted (Different); at b's
// name somebody else's file of b's size whose first 8 bytes are the torrent's b's (as every MP4 "....ftyp", FLAC "fLaC",
// PDF "%PDF-1.x" of one format shares them). Piece 3 hashes right with 8 non-zero bytes of b: b counts as "proven", the
// torrent is released and b's other pieces are fetched INTO that file
void TstBtDrop::reviewHeaderBytesProveForeign()
{
    Pack p;
    p.root = freshDir(QStringLiteral("rv-header-bytes"));
    p.src = p.root + QStringLiteral("/src");
    makeFile(p.file(p.src, QStringLiteral("a.bin")), 4 * kPiece - 8, 11);
    makeFile(p.file(p.src, QStringLiteral("b.bin")), 9 * kPiece + 777, 12);
    makeFile(p.file(p.src, QStringLiteral("c.bin")), 5 * kPiece + 31, 13);
    p.tor = makeTorrent(p.src + QLatin1Char('/') + kTop, kPiece);
    p.id = infoHashOf(p.tor);
    p.seedDir = p.root + QStringLiteral("/seed");
    QDir().mkpath(p.seedDir + QLatin1Char('/') + kTop);
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        QVERIFY(QFile::copy(p.file(p.src, f), p.file(p.seedDir, f)));
    p.dl = p.root + QStringLiteral("/dl");
    p.sProfile = p.root + QStringLiteral("/s");
    p.dProfile = p.root + QStringLiteral("/d");
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [](int k) { return k <= 3; }));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(mx::compareIdentities(other, noted) == mx::IdentityMatch::Different);
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    makeFile(b, 9 * kPiece + 777, 75);   // somebody else's ...
    {
        const QByteArray head = readRange(p.file(p.src, QStringLiteral("b.bin")), 0, 8);   // ... with the same 8 first bytes
        QFile f(b);
        QVERIFY(head.size() == 8 && head.count('\0') != 8 && f.open(QIODevice::ReadWrite) && f.write(head) == 8);
    }
    const QByteArray theirs = sha1File(b);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 40000);
    QTest::qWait(1500);
    const mx::TorrentSnapshot x = d.snap(p.id);
    const bool written = sha1File(b) != theirs;
    qInfo() << "8 header bytes: waiting for" << x.folderWaiting << "; finished" << x.finished << "; somebody else's b written into:" << written
            << "; b (2) there:" << QFileInfo::exists(p.file(p.dl, QStringLiteral("b (2).bin")));
    // r8b review, rule (b): 8 bytes of b in right pieces are less than a piece length of its own: b proved nothing
    QVERIFY2(!written, "somebody else's file at b's name, proven by its first 8 bytes, was written into");
}

// [btaway-618] r8b review (the reviewer's row): the 0 % rule of folderNow/heldFolderNow: nothing on record, the same root
// read in another kind (CannotTell) and "no file at its names" releases it. "No file at its names" is told by
// wantedFiles(atp), which gives the FIRST 16 wanted files only. A torrent of 20 files at 0 %, its drive noted; at the
// names of files 17..20 (sorted) somebody else's files of the right sizes, nothing at the first 16: released, fetched,
// written into
void TstBtDrop::reviewZeroManyFilesCannotTell()
{
    Pack p;
    p.root = freshDir(QStringLiteral("rv-zero-many"));
    p.src = p.root + QStringLiteral("/src");
    QStringList names;
    for (int i = 0; i < 20; ++i) {
        names << QStringLiteral("f%1.bin").arg(i, 2, 10, QLatin1Char('0'));
        makeFile(p.file(p.src, names.last()), 30000 + i * 37, 100 + i);
    }
    p.tor = makeTorrent(p.src + QLatin1Char('/') + kTop, kPiece);
    p.id = infoHashOf(p.tor);
    p.seedDir = p.root + QStringLiteral("/seed");
    QDir().mkpath(p.seedDir + QLatin1Char('/') + kTop);
    for (const QString &f : std::as_const(names))
        QVERIFY(QFile::copy(p.file(p.src, f), p.file(p.seedDir, f)));
    p.dl = p.root + QStringLiteral("/dl");
    p.sProfile = p.root + QStringLiteral("/s");
    p.dProfile = p.root + QStringLiteral("/d");
    QVERIFY(QDir().mkpath(p.dl + QLatin1Char('/') + kTop));
    {   // added with no peer: 0 %, its drive noted once its folder is there (round 6)
        Node d(p.dProfile);
        d.create();
        QVERIFY(d.start());
        QString err;
        QCOMPARE(d.be->addTorrent(QString(), p.tor, p.dl, false, {}, &err), p.id);
        QVERIFY(waitFor([&] { return !record(p).value(QStringLiteral("dataDrive")).toString().isEmpty(); }, 20000));
        QTest::qWait(1500);
        d.destroy();
    }
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + (kind == QLatin1String("uuid") ? QStringLiteral("|fsid:5eed618") : QStringLiteral("|uuid:5EED-0618"));
    QVERIFY(mx::compareIdentities(other, noted) == mx::IdentityMatch::CannotTell);
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    QMap<QString, QByteArray> theirs;
    for (int i = 16; i < 20; ++i) {
        makeFile(p.file(p.dl, names.at(i)), 30000 + i * 37, 900 + i);
        theirs.insert(names.at(i), sha1File(p.file(p.dl, names.at(i))));
    }
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 40000);
    QTest::qWait(1500);
    const mx::TorrentSnapshot x = d.snap(p.id);
    bool written = false;
    for (auto it = theirs.cbegin(); it != theirs.cend(); ++it)
        written |= sha1File(p.file(p.dl, it.key())) != it.value();
    qInfo() << "0 %, CannotTell, 20 files: waiting for" << x.folderWaiting << "; finished" << x.finished << "; somebody else's files 17..20 written into:" << written;
    // r8b review: every wanted file is looked at when the first 16 show none: held, the proof finds none its own
    QVERIFY2(!written, "somebody else's files past the 16th name were written into (0 %, CannotTell)");
}

// [btaway-618] r8b review, rule (b) (the coordinator's rows): a file at its name is the torrent's own only when its bytes
// in pieces that hash right add up to min(its size, a piece length) and are not all zero. Another drive noted (Different),
// no resume data (the proof without claims); sizes in thousandths of a piece; one byte changed in b or in c
void TstBtDrop::ruleBShares_data()
{
    QTest::addColumn<int>("aK");
    QTest::addColumn<int>("bK");
    QTest::addColumn<int>("spoil");   // 0 nothing, 1 the first byte of b, 2 the first byte of c
    QTest::addColumn<bool>("proven");
    QTest::newRow("1.2 pieces, both pieces right") << 500 << 1200 << 0 << true;
    QTest::newRow("1.2 pieces, 0.7 of it right") << 500 << 1200 << 1 << false;
    QTest::newRow("small, inside one right piece") << 300 << 400 << 0 << true;
    QTest::newRow("small, a byte outside right pieces") << 800 << 400 << 2 << false;
}
void TstBtDrop::ruleBShares()
{
    QFETCH(int, aK);
    QFETCH(int, bK);
    QFETCH(int, spoil);
    QFETCH(bool, proven);
    Pack p;
    p.root = freshDir(QStringLiteral("rule-b-%1-%2-%3").arg(aK).arg(bK).arg(spoil));
    p.src = p.root + QStringLiteral("/src");
    const qint64 aSize = qint64(kPiece) * aK / 1000, bSize = qint64(kPiece) * bK / 1000;
    makeFile(p.file(p.src, QStringLiteral("a.bin")), aSize, 21);
    makeFile(p.file(p.src, QStringLiteral("b.bin")), bSize, 22);
    makeFile(p.file(p.src, QStringLiteral("c.bin")), 3 * kPiece, 23);
    p.tor = makeTorrent(p.src + QLatin1Char('/') + kTop, kPiece);
    p.id = infoHashOf(p.tor);
    p.seedDir = p.root + QStringLiteral("/seed");
    QDir().mkpath(p.seedDir + QLatin1Char('/') + kTop);
    for (const QString &f : {QStringLiteral("a.bin"), QStringLiteral("b.bin"), QStringLiteral("c.bin")})
        QVERIFY(QFile::copy(p.file(p.src, f), p.file(p.seedDir, f)));
    p.dl = p.root + QStringLiteral("/dl");
    p.sProfile = p.root + QStringLiteral("/s");
    p.dProfile = p.root + QStringLiteral("/d");
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    QVERIFY(QFile::remove(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume")));
    if (spoil) {
        QFile f(p.file(p.dl, spoil == 1 ? QStringLiteral("b.bin") : QStringLiteral("c.bin")));
        QVERIFY(f.open(QIODevice::ReadWrite));
        const char x = f.read(1).at(0);
        QVERIFY(f.seek(0) && f.write(QByteArray(1, char(x ^ 0x5a))) == 1);
    }
    const QString b = p.file(p.dl, QStringLiteral("b.bin"));
    const QByteArray before = sha1File(b);
    if (!proven)
        QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("file 1 sits at its name and proved nothing")));
    else
        QTest::failOnWarning(QRegularExpression(QStringLiteral("file 1 sits at its name and proved nothing")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    QVERIFY2(waitFor([&] { return d.snap(p.id).folderWaiting.isEmpty(); }, 30000), "not released");
    QTest::qWait(500);
    d.be->resumeTorrent(p.id);   // its row runs it (a finished one with a file sent to a free name fetches it then)
    QVERIFY2(waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 60000),
             "not released, or not completed");
    QTest::qWait(500);
    if (proven) {
        QVERIFY(!QFileInfo::exists(p.file(p.dl, QStringLiteral("b (2).bin"))));
        COMPARE_WRITTEN(b, p.file(p.src, QStringLiteral("b.bin")));
    } else {
        QCOMPARE(sha1File(b), before);   // never written into
        COMPARE_WRITTEN(p.file(p.dl, QStringLiteral("b (2).bin")), p.file(p.src, QStringLiteral("b.bin")));
    }
}

// [btaway-618] r8b review (M1): the files are pinned between the proof's read and its answer. A download in progress
// (pieces 0..5 claimed), another drive noted (Different), its own files there. Just after the read (the hook's mark) b is
// replaced by somebody else's file of its size: the answer finds b changed: read again; the second read finds b not its
// data: held, b never written into (released, the rest of b would be fetched into that file)
void TstBtDrop::proofFileReplacedAfterRead()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a development build (MX_TEST_HOOKS)");
#endif
    const Pack p = makePack(QStringLiteral("proof-replaced"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [](int k) { return k <= 5; }));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    const QString mark = p.root + QStringLiteral("/proof-read");
    qputenv("MX_TEST_PROOF_READ_MARK", mark.toLocal8Bit());
    qputenv("MX_TEST_PROOF_HOLD_MS", "3000");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_PROOF_READ_MARK"); qunsetenv("MX_TEST_PROOF_HOLD_MS"); });
    QTest::ignoreMessage(QtInfoMsg, QRegularExpression(QStringLiteral("changed after the files were read: they are read again")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("are not its data")));
    const QString b = p.file(p.dl, p.bName);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return QFileInfo::exists(mark); }, 30000), "the proof did not read");
    QVERIFY(QFile::remove(b));
    makeFile(b, 9 * kPiece + 777, 77);   // somebody else's
    const QByteArray theirs = sha1File(b);
    QTest::qWait(12000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "replaced after the read: waiting for" << x.folderWaiting << "; not proven" << x.folderNotProven;
    QVERIFY2(!x.folderWaiting.isEmpty(), "released with a file replaced after the proof's read");
    QCOMPARE(sha1File(b), theirs);
}

// [btaway-618] r8b review (M1): its files change after every read (b copied anew over itself each time, its own bytes):
// after three proofs that changed under it, it stays held with the tip "could not confirm", said once
void TstBtDrop::proofChangedThreeTimes()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a development build (MX_TEST_HOOKS)");
#endif
    const Pack p = makePack(QStringLiteral("proof-changed3"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [](int k) { return k <= 5; }));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    const QString mark = p.root + QStringLiteral("/proof-read");
    qputenv("MX_TEST_PROOF_READ_MARK", mark.toLocal8Bit());
    qputenv("MX_TEST_PROOF_HOLD_MS", "3000");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_PROOF_READ_MARK"); qunsetenv("MX_TEST_PROOF_HOLD_MS"); });
    QTest::ignoreMessage(QtInfoMsg, QRegularExpression(QStringLiteral("changed after the files were read: they are read again")));
    QTest::ignoreMessage(QtInfoMsg, QRegularExpression(QStringLiteral("changed after the files were read: they are read again")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("changed after they were read, three times")));
    const QString b = p.file(p.dl, p.bName);
    const QByteArray ours = sha1File(b);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    for (int round = 1; round <= 3; ++round) {
        QVERIFY2(waitFor([&] { return rawFile(mark).count('\n') >= round; }, 30000), "the proof did not read again");
        const QString tmp = b + QStringLiteral(".new");
        QVERIFY(QFile::copy(b, tmp));
        QVERIFY(QFile::remove(b) && QFile::rename(tmp, b));   // another file (inode) with its own bytes
    }
    QVERIFY(waitFor([&] { return d.snap(p.id).folderNotProven; }, 15000));
    QTest::qWait(4000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    QVERIFY(!x.folderWaiting.isEmpty() && x.folderNotProven && !x.folderProving);
    QCOMPARE(rawFile(mark).count('\n'), 3);   // not read a fourth time by itself
    QCOMPARE(sha1File(b), ours);
}

// [btaway-618] r8b review (the mutant that survived round 8): the drive read at the folder at the end of the read is not
// the one read at its start (the hook): not decided, read again later; never released meanwhile
void TstBtDrop::proofDriveChangedDuringRead()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a development build (MX_TEST_HOOKS)");
#endif
    const Pack p = makePack(QStringLiteral("proof-drive-changed"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [](int k) { return k <= 5; }));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    qputenv("MX_TEST_PROOF_END_ROOT", "/another-drive|uuid:0DD-0618");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_PROOF_END_ROOT"); });
    QTest::ignoreMessage(QtInfoMsg, QRegularExpression(QStringLiteral("changed while its files were read: read again later")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY(waitFor([&] { return !d.snap(p.id).folderWaiting.isEmpty(); }, 10000));
    QTest::qWait(10000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    QVERIFY2(!x.folderWaiting.isEmpty(), "released though the drive changed while its files were read");
    QCOMPARE(record(p).value(QStringLiteral("dataDrive")).toString(), other);
}

// [btaway-618] r8b review (H2, the second way to the 0 % rule): a FINISHED torrent whose resume data is lost (nothing on
// record: claimedHave empty), the same drive read in another kind (CannotTell). Its 20 files: nothing at the first 16
// names, somebody else's at names 17..20: held, never written into
void TstBtDrop::reviewZeroFinishedLostResume()
{
    Pack p;
    p.root = freshDir(QStringLiteral("rv-zero-finished"));
    p.src = p.root + QStringLiteral("/src");
    QStringList names;
    for (int i = 0; i < 20; ++i) {
        names << QStringLiteral("f%1.bin").arg(i, 2, 10, QLatin1Char('0'));
        makeFile(p.file(p.src, names.last()), 30000 + i * 37, 100 + i);
    }
    p.tor = makeTorrent(p.src + QLatin1Char('/') + kTop, kPiece);
    p.id = infoHashOf(p.tor);
    p.seedDir = p.root + QStringLiteral("/seed");
    QDir().mkpath(p.seedDir + QLatin1Char('/') + kTop);
    for (const QString &f : std::as_const(names))
        QVERIFY(QFile::copy(p.file(p.src, f), p.file(p.seedDir, f)));
    p.dl = p.root + QStringLiteral("/dl");
    p.sProfile = p.root + QStringLiteral("/s");
    p.dProfile = p.root + QStringLiteral("/d");
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(record(p).value(QStringLiteral("complete")).toBool());
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + (kind == QLatin1String("uuid") ? QStringLiteral("|fsid:5eed618") : QStringLiteral("|uuid:5EED-0618"));
    QVERIFY(mx::compareIdentities(other, noted) == mx::IdentityMatch::CannotTell);
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    QVERIFY(QFile::remove(p.dProfile + QStringLiteral("/bt/torrents/") + p.id + QStringLiteral(".fastresume")));
    QMap<QString, QByteArray> theirs;
    for (int i = 0; i < 20; ++i) {
        QVERIFY(QFile::remove(p.file(p.dl, names.at(i))));
        if (i < 16) continue;
        makeFile(p.file(p.dl, names.at(i)), 30000 + i * 37, 900 + i);
        theirs.insert(names.at(i), sha1File(p.file(p.dl, names.at(i))));
    }
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    waitFor([&] { const mx::TorrentSnapshot x = d.snap(p.id); return x.folderWaiting.isEmpty() && x.finished && x.state != mx::TransferState::Verifying; }, 30000);
    QTest::qWait(1500);
    const mx::TorrentSnapshot x = d.snap(p.id);
    bool written = false;
    for (auto it = theirs.cbegin(); it != theirs.cend(); ++it)
        written |= sha1File(p.file(p.dl, it.key())) != it.value();
    qInfo() << "finished, resume data lost, CannotTell, 20 files: waiting for" << x.folderWaiting << "; finished" << x.finished << "; somebody else's files 17..20 written into:" << written;
    QVERIFY2(!written, "somebody else's files past the 16th name were written into (a finished torrent, resume data lost, CannotTell)");
}

// [btaway-618] round 8c (the reviewer's look at add86a75): the pins are taken BEFORE the read. A download in progress
// (pieces 0..5 claimed: a, and b's first pieces), another drive noted. Right after piece 5 was read (b's claimed pieces
// read, b proven by them) b is replaced by somebody else's file of its size, before the read ends: that round does not
// count, the next read finds b not its data: held, b never written into (pinned at the end, b would match at the release
// and the rest of b would be fetched into that file)
// [btfix11-618] "while it is read": right after piece 5, b open. Windows refuses to delete or rename a file that is open: there
// somebody else can only write over it. "once it was read": right after piece 13, b read and closed while c is read: a
// program puts its own file in b's place as programs do (the old one renamed away, on Windows too)
void TstBtDrop::proofFileReplacedDuringRead_data()
{
    QTest::addColumn<bool>("open");
    QTest::newRow("while it is read") << true;
    QTest::newRow("once it was read") << false;
}

void TstBtDrop::proofFileReplacedDuringRead()
{
    QFETCH(bool, open);
#ifndef MX_TEST_HOOKS
    QSKIP("needs a development build (MX_TEST_HOOKS)");
#endif
    const Pack p = makePack(open ? QStringLiteral("proof-replaced-mid") : QStringLiteral("proof-replaced-closed"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [open](int k) { return k <= (open ? 5 : 13); }));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    const QString mark = p.root + QStringLiteral("/proof-mid");
    qputenv("MX_TEST_PROOF_READ_MARK", mark.toLocal8Bit());
    qputenv("MX_TEST_PROOF_HOLD_MS", "3000");
    qputenv("MX_TEST_PROOF_MID_PIECE", open ? "5" : "13");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_PROOF_READ_MARK"); qunsetenv("MX_TEST_PROOF_HOLD_MS"); qunsetenv("MX_TEST_PROOF_MID_PIECE"); });
    QTest::ignoreMessage(QtInfoMsg, QRegularExpression(QStringLiteral("changed while the files were read: they are read again")));
    QTest::ignoreMessage(QtWarningMsg, QRegularExpression(QStringLiteral("are not its data")));
    const QString b = p.file(p.dl, p.bName);
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return QFileInfo::exists(mark); }, 30000), "the proof did not reach its piece");
    if (!open) {
        QVERIFY(QFile::rename(b, p.root + QStringLiteral("/b-before.bin")));
    } else {
#ifdef Q_OS_WIN
        QVERIFY2(!QFile::remove(b) && !QFile::rename(b, p.root + QStringLiteral("/b-before.bin")), "b was not open");
#else
        QVERIFY(QFile::remove(b));
#endif
    }
    makeFile(b, 9 * kPiece + 777, 78);   // somebody else's
    const QByteArray theirs = sha1File(b);
    QTest::qWait(14000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "replaced during the read: waiting for" << x.folderWaiting << "; not proven" << x.folderNotProven;
    QVERIFY2(!x.folderWaiting.isEmpty(), "released with a file replaced during the proof's read");
    QCOMPARE(sha1File(b), theirs);
}

// [btaway-618] round 8c (the reviewer's look): c is not there when the read begins (nothing at its name: nothing to prove,
// no free name); after the look at every file and before the read ends somebody else's file appears at c's name. Pinned
// at the end, it would match at the release: released, and c fetched into that file. Pinned before: that round does not
// count; the next read finds c not its data: c takes a free name, the file at its name is never written into
void TstBtDrop::proofFileAppearsDuringRead()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs a development build (MX_TEST_HOOKS)");
#endif
    const Pack p = makePack(QStringLiteral("proof-appears"));
    std::unique_ptr<Node> sp;
    Node *s = startSeeder(sp, p);
    QVERIFY(s);
    QVERIFY(downloadWhole(s, p));
    QVERIFY(claimOnly(p, [](int k) { return k <= 5; }));
    const QString noted = record(p).value(QStringLiteral("dataDrive")).toString();
    const QString kind = mx::volumeIdentityOf(noted).section(QLatin1Char(':'), 0, 0);
    if (kind.isEmpty()) QSKIP("no identity read for this drive here");
    const QString other = mx::normalizedRoot(noted) + QLatin1Char('|') + kind + QStringLiteral(":0badd71e");
    QVERIFY(editRecord(p, [&](QVariantMap &m) { m.insert(QStringLiteral("dataDrive"), other); }));
    const QString c = p.file(p.dl, QStringLiteral("c.bin"));
    QVERIFY(QFile::remove(c));
    const QString mark = p.root + QStringLiteral("/proof-end");
    qputenv("MX_TEST_PROOF_READ_MARK", mark.toLocal8Bit());
    qputenv("MX_TEST_PROOF_HOLD_MS", "3000");
    qputenv("MX_TEST_PROOF_BEFORE_END", "1");
    const auto unset = qScopeGuard([] { qunsetenv("MX_TEST_PROOF_READ_MARK"); qunsetenv("MX_TEST_PROOF_HOLD_MS"); qunsetenv("MX_TEST_PROOF_BEFORE_END"); });
    QTest::ignoreMessage(QtInfoMsg, QRegularExpression(QStringLiteral("changed while the files were read: they are read again")));
    Node d(p.dProfile);
    d.create();
    QVERIFY(d.start());
    d.ctl->addPeer(p.id, s->endpoint());
    d.be->resumeTorrent(p.id);
    QVERIFY2(waitFor([&] { return QFileInfo::exists(mark); }, 30000), "the proof did not read");
    makeFile(c, 5 * kPiece + 31, 79);   // somebody else's, at c's name, during the read
    const QByteArray theirs = sha1File(c);
    QTest::qWait(16000);
    const mx::TorrentSnapshot x = d.snap(p.id);
    qInfo() << "appeared during the read: waiting for" << x.folderWaiting << "; c (2) there:" << QFileInfo::exists(p.file(p.dl, QStringLiteral("c (2).bin")));
    QCOMPARE(sha1File(c), theirs);   // never written into
}

#include "tst_bt_drop.moc"
