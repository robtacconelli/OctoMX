// SPDX-License-Identifier: GPL-3.0-or-later
// [i77] issue 77: the window's thread stood still for minutes, again and again, while BitTorrent checked a torrent
// after an unclean stop (the disk full of the check's reads, every sync on it waiting). Nothing that waits for the disk
// runs on the engine's thread: a download of a part file keeps the event loop turning while each sync of its file
// takes long (MX_TEST_SLOW_SYNC_MS, the hard disk's test seam). Before, every verified unit waited there for the sync
// or the read the part file's queue was doing (PartStore::publishVerified took the file's lock): 6 s at a time.
#include <QtCore/QElapsedTimer>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>

#include <atomic>
#include <thread>
#include <QtTest/QTest>

#include "core/engine/part_store.h"
#include "engine_env.h"
#include "mx/stall_watch.h"

using namespace mx;
using namespace mx::etest;

namespace {

constexpr int kSlowSyncMs = 2500;
// what the event loop may stand still here: the engine's other waits for the disk (its database's commits on a busy test
// machine) stay below it; a wait for one sync of the part file does not
constexpr int kBoundMs = 1200;

// before anything syncs: the seam is read once
const bool g_slowSync = [] {
    if (!qEnvironmentVariableIsSet("MX_TEST_SLOW_SYNC_MS")) qputenv("MX_TEST_SLOW_SYNC_MS", QByteArray::number(kSlowSyncMs));
    return true;
}();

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

} // namespace

class TstEngineTurns : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { qputenv("MX_PORT_MAPPING", "0"); }
    void partDownloadWhileSyncsAreSlow();
    void noReaderDuringTheMovesSync();
};

void TstEngineTurns::partDownloadWhileSyncsAreSlow()
{
    QVERIFY(g_slowSync);
    Env env(QStringLiteral("turns-part"));
    auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanFindSources);
    const QByteArray data = randomBytes(48 * 1024 * 1024 + 123, 77);
    ed->hashSetOnFind << qMakePair(qint64(hash::Ed2kHasher::PartSize), ed2kParts(data));
    SourceConfig c;
    c.data = data;
    c.bytesPerSec = 4 << 20;
    c.chunk = 256 * 1024;
    const SearchSource src = ed->addSource(QStringLiteral("ed2k://turns"), c, QStringLiteral("30.0.0.1:4662"));
    env.engineUp();   // (its session mark is synced at the start: not what this row looks at)
    QTest::qWait(200);
    DownloadRequest r;
    r.name = QStringLiteral("Sample Show.avi");
    r.size = data.size();
    r.hashes = hashesOf(data, 2);
    r.sources = {src};
    const QString id = env.engine->download(r);
    QVERIFY(!id.isEmpty());
    mx::stallwatch::start(kBoundMs);   // a failure says where the thread stood
    Turns turns;
    QVERIFY2(QTest::qWaitFor([&] { return env.info(id).done >= data.size() / 2; }, 120000), qPrintable(env.info(id).statusText));
    const qint64 running = turns.longest();
    mx::stallwatch::stop();
    qInfo("half of it received, %lld syncs: the event loop stood still %lld ms at most (a sync takes %d ms)",
          env.engine->debugInfo(id).value(QStringLiteral("syncs")).toLongLong(), running, kSlowSyncMs);
    QVERIFY2(env.engine->debugInfo(id).value(QStringLiteral("syncs")).toLongLong() >= 1, "no sync while it ran: the row proves nothing");
    QVERIFY2(running < kBoundMs,
             qPrintable(QStringLiteral("the engine's thread waited for the part file's sync: %1 ms").arg(running)));
}

// [i77-618] a completed part file is synced, then moved: from the moment the move is asked, no upload reader opens the
// file (before, one still could while the sync took its time; on Windows the rename then fails with the reader's file
// open: a copy, or a failed move)
void TstEngineTurns::noReaderDuringTheMovesSync()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString part = dir.filePath(QStringLiteral("incomplete/Sample Show.avi.part"));
    QDir().mkpath(QFileInfo(part).absolutePath());
    const QByteArray data = randomBytes(1 << 20, 78);
    {
        QFile f(part);
        QVERIFY(f.open(QIODevice::WriteOnly) && f.write(data) == data.size());
    }
    QThreadPool pool;
    auto *ps = new engine::PartStore(&pool, part, data.size(), false);
    engine::RangeSet all;
    all.add(0, data.size());
    ps->restore(all, all);
    ps->open();
    const auto reader = ps->verifiedReader();
    QCOMPARE(reader(0, 4096), data.left(4096));   // verified: an upload reads it
    bool done = false, ok = false;
    QString target;
    QElapsedTimer t;
    t.start();
    ps->moveTo(dir.filePath(QStringLiteral("incoming")), QStringLiteral("Sample Show.avi"), [&](bool k, const QString &to, const QString &) {
        done = true;
        ok = k;
        target = to;
    }, false, {});
    std::atomic<int> got{-1};
    std::thread asker([&] {   // an upload asks while the task syncs the file (the seam: kSlowSyncMs)
        std::this_thread::sleep_for(std::chrono::milliseconds(kSlowSyncMs / 5));
        got = int(reader(0, 4096).size());
    });
    asker.join();
    QVERIFY(QTest::qWaitFor([&] { return done; }, 20000));
    qInfo("an upload asked %d ms into the move's sync of %d ms: %d bytes; moved: %d", kSlowSyncMs / 5, kSlowSyncMs, got.load(), int(ok));
    QVERIFY2(t.elapsed() >= kSlowSyncMs, "no slow sync: the row proves nothing");
    QCOMPARE(got.load(), 0);
    QVERIFY(ok);
    QVERIFY(QFileInfo::exists(target) && !QFileInfo::exists(part));
    delete ps;
}

QTEST_GUILESS_MAIN(TstEngineTurns)
#include "tst_engine_turns.moc"
