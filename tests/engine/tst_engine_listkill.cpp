// SPDX-License-Identifier: GPL-3.0-or-later
// [i77c-618] The engine's lists are written off the window's thread (issue 77), and what they say of a removed download
// is still on the disk before its row leaves the database, as when they were written there (6.17): a torrent removed
// with its files kept while the list of deletes for another one is written, on a disk whose every sync takes 1.5 s, and
// the program killed at once. At the next start it is there (a row or kept), and its incomplete file is not hashed and
// shared as a complete file. The window's thread does not wait for those writes meanwhile. (The same for an eD2k
// download kept and one deleted: tst_engine_remove keptSurvivesAKillWhileADeleteRuns; real kills: tst_engine_crash
// listkill.)
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtTest/QTest>

#include <atomic>

#include "engine_env.h"
#include "mxhash/ed2k.h"

using namespace mx;
using namespace mx::etest;

// the syncs of the program (fsync, fdatasync: QSaveFile's commit, the durable writes) made slow while g_slowSyncMs > 0
// on the threads that are not the window's (the writes that wait there are the lists'), and counted on the window's
// thread (a download's own part file is synced there when it is removed: not of the lists); the C library's calls taken
// on Linux
#if defined(Q_OS_LINUX)
#include <dlfcn.h>
#include <unistd.h>
#include <QtCore/QCoreApplication>
namespace {
std::atomic<int> g_slowSyncMs{0}, g_syncsOnMain{0};
void slowSync()
{
    const int ms = g_slowSyncMs.load();
    if (ms <= 0) return;
    const QCoreApplication *app = QCoreApplication::instance();
    if (app && QThread::currentThread() == app->thread()) {
        ++g_syncsOnMain;
        return;
    }
    usleep(useconds_t(ms) * 1000);
}
} // namespace
extern "C" {
int fsync(int fd)
{
    static const auto fn = reinterpret_cast<int (*)(int)>(dlsym(RTLD_NEXT, "fsync"));
    slowSync();
    return fn(fd);
}
int fdatasync(int fd)
{
    static const auto fn = reinterpret_cast<int (*)(int)>(dlsym(RTLD_NEXT, "fdatasync"));
    slowSync();
    return fn(fd);
}
}
#endif

namespace {

#if defined(Q_OS_LINUX)
constexpr int kSyncMs = 1500;

// the longest time the window's thread did not come back to its event loop
struct Gaps {
    Gaps()
    {
        clock.start();
        timer.setInterval(5);
        QObject::connect(&timer, &QTimer::timeout, [this] {
            const qint64 now = clock.elapsed();
            longest = qMax(longest, now - last);
            last = now;
        });
        timer.start();
    }
    QElapsedTimer clock;
    QTimer timer;
    qint64 last = 0, longest = 0;
};

QString magnetFor(const QString &id, const QString &name)
{
    return QStringLiteral("magnet:?xt=urn:btih:%1&dn=%2").arg(id, name);
}
#endif

} // namespace

class TstEngineListKill : public QObject {
    Q_OBJECT
private slots:
    void withheldSurvivesAKill();
};

// B, a torrent of which only some pieces came, removed with its files kept: it is a row or a kept download, and its
// incomplete file is withheld from the library (never hashed and shared as a complete file), also after a kill right
// after the removal; the window's thread does not wait for the lists
void TstEngineListKill::withheldSurvivesAKill()
{
#if !defined(Q_OS_LINUX)
    QSKIP("the C library's calls are taken on Linux");
#else
    Env env(QStringLiteral("listkill-withheld"), true);
    FakeTorrentBackend be;
    be.checkOnAdd = true;
    const QByteArray a = randomBytes(1024 * 1024, 71), b = randomBytes(2 * 1024 * 1024, 72);
    const QString ta = be.makeTorrent(QStringLiteral("Sample Show A.bin"), {{QStringLiteral("Sample Show A.bin"), a}}, 64 * 1024);
    const QString tb = be.makeTorrent(QStringLiteral("Sample Show B.bin"), {{QStringLiteral("Sample Show B.bin"), b}}, 64 * 1024);
    for (const QString &t : {ta, tb}) {
        be.known[t].peerPiecesPerTick = 1;
        be.known[t].peers = 1;
    }
    env.engineUp(&be);
    const QString idA = env.engine->downloadUri(magnetFor(ta, QStringLiteral("Sample Show A.bin")));
    const QString idB = env.engine->downloadUri(magnetFor(tb, QStringLiteral("Sample Show B.bin")));
    QTRY_VERIFY_WITH_TIMEOUT(env.info(idA).done >= 4 * 64 * 1024 && env.info(idB).done >= 6 * 64 * 1024, 10000);
    for (const QString &t : {ta, tb}) {   // the swarms go quiet
        be.known[t].peerPiecesPerTick = 0;
        be.active[t].peerPiecesPerTick = 0;
    }
    const QString fileB = env.engine->incomingDir() + QStringLiteral("/Sample Show B.bin");
    QVERIFY(QFileInfo::exists(fileB));
    QTest::qWait(500);
    Gaps gaps;
    g_syncsOnMain = 0;
    g_slowSyncMs = kSyncMs;
    env.engine->removeDownload(idA, FileRemoval::Delete);
    env.engine->removeDownload(idB, FileRemoval::Keep);
    QTest::qWait(300);
    const qint64 stall = gaps.longest;
    const int syncsOnMain = g_syncsOnMain.load();
    qInfo("the removals: the window's thread stood still %lld ms at most (each sync off it %d ms); syncs on it %d", stall, kSyncMs,
          syncsOnMain);
    g_slowSyncMs = 0;
    env.engineDown(false);   // killed
    env.engineUp(&be);
    bool inList = false, isKept = false;
    for (const TransferInfo &t : env.engine->downloads()) inList = inList || t.id == idB;
    for (const TransferInfo &k : env.engine->keptDownloads()) isKept = isKept || k.id == idB;
    Library *lib = env.library.get();
    QTest::qWait(1000);
    lib->rescan();
    QVERIFY(QTest::qWaitFor([&] { return !lib->isScanning(); }, 30000));
    lib->waitIdle(30000);
    bool listed = false;
    for (const SharedFile &f : lib->files()) listed = listed || QDir::cleanPath(f.path) == QDir::cleanPath(fileB);
    qInfo("after the kill: B in the list %d, kept %d; its incomplete file there %d, listed as shared %d", int(inList), int(isKept),
          int(QFileInfo::exists(fileB)), int(listed));
    QVERIFY2(inList || isKept, "B is in neither the database nor the kept list");
    QVERIFY(QFileInfo::exists(fileB));
    QVERIFY2(!listed, "the incomplete file of the torrent removed before the kill is shared as a complete file");
    QVERIFY2(stall < kSyncMs / 3, qPrintable(QStringLiteral("the window's thread stood still %1 ms").arg(stall)));
    QCOMPARE(syncsOnMain, 0);   // (a torrent: no part file of its own)
    env.engineDown(true);
#endif
}

QTEST_MAIN(TstEngineListKill)
#include "tst_engine_listkill.moc"
