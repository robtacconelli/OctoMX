// SPDX-License-Identifier: GPL-3.0-or-later
// [hash-1] Hashing the shared folders must not be felt (issues #10, #20) and never reads an unchanged
// file twice (#16): background priority, the disk cache of others, pause, speed limit, giving way to
// downloads, and who may overtake. Nothing here depends on the speed of the machine: a paused gate
// holds a file exactly where the test wants it.
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>

#include "mx/background.h"
#include "core/dao.h"
#include "core/database.h"
#include "mx/hash_gate.h"
#include "mx/pressure.h"
#include "mxhash/multi_hasher.h"   // [pub-618]
#include "core/library.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QRandomGenerator>
#include <QtCore/QScopeGuard>
#include <QtCore/QThread>
#include <QtCore/QTemporaryDir>

#include <cmath>
#include <thread>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace mx;

namespace {
constexpr qint64 MB = 1 << 20;

// [pub-618] review 3: the disks the turn of the long reads goes by. /hdd1/..., /hdd2/... hard disks, /ssd/... a disk
// without heads, the rest not found (as a path that is not there: the unknown, which takes turns)
struct TurnDisks final : DiskSystem {
    Disk diskOf(const QString &path) override
    {
        Disk d;
        const QString top = path.section(QLatin1Char('/'), 1, 1);
        const bool known = top == QLatin1String("hdd1") || top == QLatin1String("hdd2") || top == QLatin1String("ssd") || top == QLatin1String("nvme");
        d.key = known ? top : QStringLiteral("?");
        d.kind = top == QLatin1String("ssd") || top == QLatin1String("nvme") ? top : d.key == QLatin1String("?") ? QStringLiteral("unknown") : QStringLiteral("hdd");
        return d;
    }
    bool counters(const Disk &, DiskCounters *) override { return false; }
    bool ownBytes(quint64 *, quint64 *) override { return false; }
    bool memoryShort() override { return false; }
};

// [onereader-618] a background reader as the real ones go (Library::hashNow, ShareIndex::next, BtPlugin::startSeed): its
// file opened only when the gate says go, closed before every wait, `blocks` reads of `blockMs`, the gate after each;
// what it had open when is written down (steady clock, microseconds)
struct ReadLog {
    struct Open { int who; qint64 fromUs, toUs; };
    std::mutex m;
    std::vector<Open> opens;
    QElapsedTimer clock;
    ReadLog() { clock.start(); }
    qint64 now() const { return clock.nsecsElapsed() / 1000; }
    void add(int who, qint64 from) { std::lock_guard<std::mutex> l(m); opens.push_back({who, from, now()}); }
    // the most files open at the same moment
    int mostAtOnce()
    {
        std::lock_guard<std::mutex> l(m);
        std::vector<std::pair<qint64, int>> edges;
        for (const Open &o : opens) {
            edges.push_back({o.fromUs, 1});
            edges.push_back({o.toUs, -1});
        }
        std::sort(edges.begin(), edges.end());   // a close before an open at the same moment
        int now = 0, most = 0;
        for (const auto &e : edges) most = std::max(most, now += e.second);
        return most;
    }
    qint64 overlapUs()   // time two readers had a file open at once, all pairs
    {
        std::lock_guard<std::mutex> l(m);
        qint64 sum = 0;
        for (size_t i = 0; i < opens.size(); ++i)
            for (size_t k = i + 1; k < opens.size(); ++k)
                if (opens[i].who != opens[k].who)
                    sum += std::max<qint64>(0, std::min(opens[i].toUs, opens[k].toUs) - std::max(opens[i].fromUs, opens[k].fromUs));
        return sum;
    }
    qint64 firstOpen(int who)
    {
        std::lock_guard<std::mutex> l(m);
        qint64 first = -1;
        for (const Open &o : opens)
            if (o.who == who && (first < 0 || o.fromUs < first)) first = o.fromUs;
        return first;
    }
};

bool readLikeAReader(HashGate &g, const HashGate::Job &job, const QString &path, int who, ReadLog &log, int blocks = 5, int blockMs = 20)
{
    g.onFile(job, path);
    const auto done = qScopeGuard([&] { g.fileDone(job); });
    if (g.mustWait(job) && !g.wait(job)) return false;
    qint64 from = log.now();   // open
    for (int i = 0; i < blocks; ++i) {
        if (g.mustWait(job)) {
            log.add(who, from);   // closed while it waits
            if (!g.wait(job)) return false;
            from = log.now();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(blockMs));
        if (!g.pace(job, MB, blockMs * 1000, 0)) {
            log.add(who, from);
            return false;
        }
    }
    log.add(who, from);
    return true;
}

QByteArray randomBytes(qint64 n, quint32 seed)
{
    QByteArray b(n, Qt::Uninitialized);
    QRandomGenerator g(seed);
    g.fillRange(reinterpret_cast<quint32 *>(b.data()), int(n / 4));
    return b;
}

void writeFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write(data), qint64(data.size()));
    f.flush();
    // long ago: nothing writes these files now
    QVERIFY(f.setFileTime(QDateTime::currentDateTime().addDays(-10), QFileDevice::FileModificationTime));
}

// A library over <dir>/share with its own database
struct Lib {
    QTemporaryDir dir;
    SimpleSettings settings;
    Database db;
    std::unique_ptr<Library> lib;
    QString share;

    Lib()
    {
        share = QDir::cleanPath(dir.path()) + QStringLiteral("/Share");
        QDir().mkpath(share);
        settings.setValue(keys::library::WatchFolders, false);
        settings.setValue(keys::transfers::ShareCompleted, false);
        db.open(dir.filePath(QStringLiteral("octomx.db")));
        lib = std::make_unique<Library>(&settings, &db);
    }
    ~Lib()
    {
        if (lib) lib->stop();
        lib.reset();
        db.close();
    }
    QString file(const QString &name) const { return share + QLatin1Char('/') + name; }
    void start()
    {
        lib->addFolder(share, true);
        lib->start();
    }
    void pause(bool on) { settings.setValue(keys::library::HashPaused, on); }
    // the folder was looked through (hashing may stand still)
    bool waitScanned(int files) { return QTest::qWaitFor([&] { return lib->fileCount() == files && lib->isScanning(); }, 30000); }
};

// [i77d-618] round 5: a library started again from its hash cache with the scan held (it lists nothing until the row
// lets go: what is offered right after the cache is taken is what the start makes of the cache alone)
bool restartHeld(Lib &t, const std::shared_ptr<std::atomic<bool>> &hold)
{
    t.lib->stop();
    t.lib = std::make_unique<Library>(&t.settings, &t.db);
    t.lib->setListedTimeHookForTest([hold](const QString &, qint64 ms) {
        QElapsedTimer w;
        w.start();
        while (hold->load() && w.elapsed() < 15000) QThread::msleep(5);
        return ms;
    });
    t.lib->addFolder(t.share, true);
    t.lib->start();
    return !t.lib->cacheLoaded();   // (taken in at a later turn of the event loop)
}
bool offeredWith(const Library &lib, const QString &path, const QByteArray &ed2k)
{
    for (const SharedFile &f : lib.sharedFiles())
        if (f.path == path && (ed2k.isEmpty() || f.hashes.ed2k == ed2k)) return true;
    return false;
}
} // namespace

class TestHashing : public QObject {
    Q_OBJECT
private slots:
    // ------------------------------------------------------------------ the gate
    void restRules()
    {
        using L = HashGate::Load;
        // nothing else runs: the disk is free as long as the read kept it
        QCOMPARE(HashGate::restUs(L::None, 30000, 8000), qint64(8000));
        QCOMPARE(HashGate::restUs(L::None, 30000, 0), qint64(0));
        // downloads: a quarter of the time; a check: a tenth
        QCOMPARE(HashGate::restUs(L::Downloads, 30000, 8000), qint64(90000));
        QCOMPARE(HashGate::restUs(L::Check, 30000, 8000), qint64(270000));
        // never for ever, however slow the disk is
        QCOMPARE(HashGate::restUs(L::Check, 60000000, 60000000), qint64(5000000));
        // the main thread: at most 1 % for the networks, scans a tenth of the time
        QCOMPARE(Library::pushIntervalMs(0), 2000);
        QCOMPARE(Library::pushIntervalMs(500), 50000);
        QCOMPARE(Library::pushIntervalMs(100000), 300000);
        QCOMPARE(Library::rescanDelayMs(20), 3000);
        QCOMPARE(Library::rescanDelayMs(6000), 60000);
    }

    void gatePausesAndCancels()
    {
        HashGate g;
        HashGate::Job bulk, prompt;
        prompt.prompt = true;
        g.setPaused(true);
        QVERIFY(g.mustWait(bulk));
        QVERIFY(!g.mustWait(prompt));      // a finished download does not wait for the user's pause
        std::atomic<int> result{-1};
        std::thread t([&] { result = g.wait(bulk) ? 1 : 0; });
        QTest::qSleep(30);
        QCOMPARE(result.load(), -1);
        g.setPaused(false);
        t.join();
        QCOMPARE(result.load(), 1);
        // held while a prompt file is read, released by becoming prompt itself
        g.setPromptJobs(1);
        QVERIFY(g.mustWait(bulk));
        g.promote(bulk);
        QVERIFY(!g.mustWait(bulk));
        g.setPromptJobs(0);
        HashGate::Job other;
        g.setPaused(true);
        std::thread c([&] { result = g.wait(other) ? 1 : 0; });
        g.cancel();
        c.join();
        QCOMPARE(result.load(), 0);
        QVERIFY(!g.pace(other, MB, 0, 0));
    }

    void gateSpeedLimit()
    {
        HashGate g;
        HashGate::Job job;
        g.setLimit(10 * MB);
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < 3; ++i) QVERIFY(g.pace(job, MB, 0, 0));
        QVERIFY2(t.elapsed() >= 290, qPrintable(QString::number(t.elapsed())));   // 3 MB at 10 MB/s
        // a file somebody waits for is not held
        HashGate::Job prompt;
        prompt.prompt = true;
        g.setLimit(1);
        QVERIFY(g.pace(prompt, MB, 1000, 1000));
        // the limit taken away ends a running rest
        std::atomic<bool> ended{false};
        std::thread w([&] { g.pace(job, MB, 0, 0); ended = true; });
        QTest::qSleep(20);
        QVERIFY(!ended);
        g.setLimit(0);
        w.join();
        QVERIFY(ended);
    }

    // [pub-618] issue 79: the long reads after the library's own (torrents of the shares, ed3k's trees) take turns by
    // file: a hard disk does not seek between two files at every block
    void longReadsTakeTurnsByFile()
    {
        HashGate g;
        g.setSystem(std::make_shared<TurnDisks>());   // the same on every system: an unknown disk
        g.setReaders(8);   // [onereader-618] the turns, not the one number of readers (readersOneByOne)
        const HashGate::Job torrents(true), trees(true), library;
        g.onFile(torrents, QStringLiteral("/shares/one.mkv"));
        QVERIFY(g.hasTurn(torrents));
        g.onFile(trees, QStringLiteral("/shares/two.mkv"));
        QVERIFY(!g.mustWait(torrents));
        QVERIFY(g.mustWait(trees));        // not between two blocks of the other's file
        QVERIFY(!g.mustWait(library));     // the library's own reading never waits for it
        QVERIFY(g.pace(torrents, MB, 10, 0));
        QVERIFY(g.hasTurn(torrents));
        // the trees wait in line; the torrents end their file: the turn is the trees', also when the torrents begin their
        // next file at once
        std::atomic<bool> went{false};
        std::thread w([&] { went = g.wait(trees); });
        QTest::qSleep(200);
        QVERIFY(!went);
        g.fileDone(torrents);
        w.join();
        QVERIFY(went);
        g.onFile(torrents, QStringLiteral("/shares/three.mkv"));
        QVERIFY(g.hasTurn(trees));
        QVERIFY(g.mustWait(torrents));
        // a very big file: after a slice of it in its turn, the one waiting in line goes on
        went = false;
        std::thread w2([&] { went = g.wait(torrents); });
        QTest::qSleep(200);
        for (qint64 n = 0; n < HashGate::kTurnSlice - 64 * MB; n += 64 * MB) QVERIFY(g.pace(trees, 64 * MB, 1, 0));
        QVERIFY(g.hasTurn(trees));
        QVERIFY(!went);
        QVERIFY(g.pace(trees, 64 * MB, 1, 0));
        w2.join();
        QVERIFY(went);
        QVERIFY(g.hasTurn(torrents));
        QVERIFY(g.mustWait(trees));
        // a file done by the one without the turn changes nothing; done by the one with it and nobody in line: free
        g.fileDone(trees);
        QVERIFY(g.hasTurn(torrents));
        g.fileDone(torrents);
        QVERIFY(!g.hasTurn(torrents) && !g.mustWait(trees));
    }

    // [pub-618] review 3: one turn per disk; a disk without heads has none (both read at once, as in 6.17)
    void longReadsTakeTurnsPerDisk()
    {
        HashGate g;
        g.setSystem(std::make_shared<TurnDisks>());
        g.setReaders(8);   // [onereader-618] the turns, not the one number of readers
        const HashGate::Job torrents(true), trees(true), more(true);
        g.onFile(torrents, QStringLiteral("/hdd1/one.mkv"));
        g.onFile(trees, QStringLiteral("/hdd2/two.mkv"));
        QVERIFY(g.hasTurn(torrents));
        QVERIFY(g.hasTurn(trees));                // another disk: its own turn
        QVERIFY(!g.mustWait(trees));
        g.onFile(more, QStringLiteral("/hdd1/three.mkv"));
        QVERIFY(g.mustWait(more));                // the same disk: waits
        g.fileDone(torrents);
        QVERIFY(!g.mustWait(more));
        // a disk without heads: no turn at all
        HashGate s;
        s.setSystem(std::make_shared<TurnDisks>());
        s.setReaders(8);
        s.onFile(torrents, QStringLiteral("/ssd/one.mkv"));
        s.onFile(trees, QStringLiteral("/ssd/two.mkv"));
        QVERIFY(!s.hasTurn(torrents));
        QVERIFY(!s.mustWait(trees) && !s.mustWait(torrents));
        QVERIFY(s.pace(torrents, MB, 0, 0) && s.pace(trees, MB, 0, 0));
        // its turn on a hard disk goes when its next file is on the disk without heads
        s.onFile(more, QStringLiteral("/hdd1/x.mkv"));
        s.onFile(torrents, QStringLiteral("/hdd1/y.mkv"));
        QVERIFY(s.mustWait(torrents));
        s.onFile(more, QStringLiteral("/ssd/z.mkv"));
        QVERIFY(!s.mustWait(torrents));
        // unknown (not found) takes turns, the safe side for a hard disk
        HashGate u;
        u.setSystem(std::make_shared<TurnDisks>());
        u.setReaders(8);
        u.onFile(torrents, QStringLiteral("/net/one.mkv"));
        u.onFile(trees, QStringLiteral("/usb/two.mkv"));
        QVERIFY(u.mustWait(trees));
    }

    // [onereader-618] ONE number for all background reading (library/hashThreads, HashGate::setReaders): the library's
    // reader, an ed3k-style and a seed-style long reader started together on a disk without heads (no turns there):
    // with 1 never two files open at once, the library's first; with 2 two; with 3 all three
    void readersOneByOne_data()
    {
        QTest::addColumn<int>("readers");
        QTest::newRow("1 (the default)") << 1;
        QTest::newRow("2") << 2;
        QTest::newRow("3") << 3;
    }
    void readersOneByOne()
    {
        QFETCH(int, readers);
        HashGate g;
        g.setSystem(std::make_shared<TurnDisks>());
        g.setReaders(readers);
        ReadLog log;
        HashGate::Job library, trees(true), seed(true);
        g.setBulkJobs(1);   // the library has a file to read (Library::pumpHashQueue says so before its thread runs)
        std::atomic<int> ok{0};
        std::thread t0([&] {
            ok += readLikeAReader(g, library, QStringLiteral("/nvme/a.mkv"), 0, log);
            g.setBulkJobs(0);   // its pass is over (Library::onHashed)
        });
        std::thread t1([&] { ok += readLikeAReader(g, trees, QStringLiteral("/nvme/b.mkv"), 1, log); });
        std::thread t2([&] { ok += readLikeAReader(g, seed, QStringLiteral("/nvme/c.mkv"), 2, log); });
        t0.join();
        t1.join();
        t2.join();
        QCOMPARE(ok.load(), 3);
        const int most = log.mostAtOnce();
        qInfo("%d reader(s) allowed: at most %d file(s) open at once, %lld us of overlap", readers, most, static_cast<long long>(log.overlapUs()));
        QCOMPARE(most, readers);
        if (readers == 1) {
            QCOMPARE(log.overlapUs(), qint64(0));
            QVERIFY(log.firstOpen(0) < log.firstOpen(1) && log.firstOpen(0) < log.firstOpen(2));   // the library's first
        }
        QCOMPARE(g.readersNow(), 0);   // every place given back
    }

    // [onereader-618] the library's pass begins while a long reader reads: it gives its place up at its next block
    // (file closed first), the library reads, and the long reader goes on after the library's pass; first come first
    // served among the long readers; a finished download's hashes and Verify File never wait for a place
    // [onereader-review] with 2 places: a reader whose file a rename holds (HashGate::hold: Rename... of a download, a
    // move to another disk lasts as long as the copy) stands still in wait() and keeps its place, as it should. The
    // other place is free, but placeBarredLocked counts the held reader twice: once in m_places, once more as one
    // ahead in the line. Nobody else reads until the rename ends
    void revHeldReaderCountsTwice()
    {
        HashGate g;
        g.setReaders(2);
        HashGate::Job held, other;
        g.onFile(held, QStringLiteral("/hdd/downloads/movie.mkv"));
        QVERIFY(!g.mustWait(held));
        QCOMPARE(g.readersNow(), 1);
        const quint64 token = g.hold(QStringLiteral("/hdd/downloads/movie.mkv"));
        QVERIFY(g.mustWait(held));
        std::atomic<bool> heldBack{false};
        std::thread w([&] { heldBack = g.wait(held); });
        QTRY_COMPARE(g.readersWaiting(), 1);
        QCOMPARE(g.readersNow(), 1);                 // it keeps its place while held
        g.onFile(other, QStringLiteral("/hdd/music/song.flac"));
        const bool otherWaits = g.mustWait(other);
        qInfo("2 places, 1 taken by the held reader: the other reader %s", otherWaits ? "stands still" : "reads");
        QVERIFY(!otherWaits);
        g.release(token);
        w.join();
        QVERIFY(heldBack);
        g.fileDone(held);
        g.fileDone(other);
        QCOMPARE(g.readersNow(), 0);
    }

    // [onereader-review] point 5: a reader inside a read() for more than kTurnStale (a USB disk spinning up, a network
    // share that stalls) loses its place to the next one; when its read returns, the next block's pace() makes it stand
    // still (the caller closes its file and goes on from its offset later): never two at once after that. 31 s
    void revReaderStuckInReadStandsStillAfter()
    {
        if (!qEnvironmentVariableIsSet("MX_REV_SLOW"))
            QSKIP("31 s: MX_REV_SLOW=1");
        HashGate g;
        HashGate::Job slow, next;
        g.onFile(slow, QStringLiteral("/usb/a.bin"));
        QVERIFY(!g.mustWait(slow));
        QTest::qSleep(int(HashGate::kTurnStaleUs / 1000) + 1000);   // inside its read()
        g.onFile(next, QStringLiteral("/usb/b.bin"));
        QVERIFY(!g.mustWait(next));                   // the place of the silent one
        QCOMPARE(g.readersNow(), 1);
        QVERIFY(g.pace(slow, MB, 1000, 1000));        // its read came back: told to stand still
        QVERIFY(g.mustWait(slow));
        std::atomic<bool> back{false};
        std::thread w([&] { back = g.wait(slow); });
        QTest::qSleep(1500);
        QVERIFY(!back);
        g.fileDone(next);
        w.join();
        QVERIFY(back);
        QCOMPARE(g.readersNow(), 1);
        g.fileDone(slow);
    }

    void readersLibraryFirstThenInOrder()
    {
        HashGate g;
        g.setSystem(std::make_shared<TurnDisks>());
        ReadLog log;
        HashGate::Job trees(true), seed(true), seed2(true), library, prompt, asked(false, true);
        prompt.prompt = true;
        g.onFile(trees, QStringLiteral("/nvme/t.mkv"));
        QVERIFY(!g.mustWait(trees));   // its place
        QCOMPARE(g.readersNow(), 1);
        // later ones in the order they came
        std::vector<int> order;
        std::mutex om;
        auto later = [&](HashGate::Job &j, const QString &path, int who) {
            return std::thread([&g, &j, path, who, &order, &om] {
                g.onFile(j, path);
                if (g.mustWait(j) && !g.wait(j)) return;
                { std::lock_guard<std::mutex> l(om); order.push_back(who); }
                g.fileDone(j);
            });
        };
        std::thread s1 = later(seed, QStringLiteral("/nvme/s1.mkv"), 1);
        QTRY_COMPARE(g.readersWaiting(), 1);
        std::thread s2 = later(seed2, QStringLiteral("/nvme/s2.mkv"), 2);
        QTRY_COMPARE(g.readersWaiting(), 2);
        // never waits, never counted
        QElapsedTimer t;
        t.start();
        QVERIFY(!g.mustWait(prompt) && !g.mustWait(asked));
        QVERIFY(g.pace(prompt, MB, 1000, 0) && g.pace(asked, MB, 1000, 0));
        QVERIFY2(t.elapsed() < 200, qPrintable(QString::number(t.elapsed())));
        QCOMPARE(g.readersNow(), 1);
        // the library's pass begins: the long reader gives its place up at its next block
        g.setBulkJobs(1);
        QVERIFY(g.mustWait(trees));
        std::atomic<bool> treesBack{false};
        std::thread tw([&] { treesBack = g.wait(trees); });
        QTRY_COMPARE(g.readersNow(), 0);
        QVERIFY(!g.mustWait(library));   // the free place is the library's
        QTest::qWait(300);
        QVERIFY(!treesBack);
        QVERIFY(order.empty());
        g.fileDone(library);
        QTest::qWait(300);
        QVERIFY(order.empty());          // the library still has files: its place stays free for it
        g.setBulkJobs(0);                // its pass is over: the first in the line goes first
        tw.join();
        QVERIFY(treesBack);
        QVERIFY(g.mustWait(seed2));      // not before the earlier ones
        g.fileDone(trees);
        s1.join();
        s2.join();
        QCOMPARE(order, (std::vector<int>{1, 2}));
        QCOMPARE(g.readersNow(), 0);
    }

    // [onereader-618] quit, a job cancelled and the pause while readers wait for a place: back at once; the pause and
    // the memory pressure keep the reader's place (the others stand still too, it goes on first)
    void readersWaitingQuitPauseAndPressure()
    {
        std::atomic<int> memory{0};
        HashGate g;
        g.setSystem(std::make_shared<TurnDisks>());
        g.setPressure([&] {
            pressure::Now n;
            n.memory = pressure::parse(QStringLiteral("some avg10=%1.00 avg60=0.00 avg300=0.00 total=1").arg(memory.load()).toLatin1());
            return n;
        });
        HashGate::Job a(true), b(true), c(true);
        g.onFile(a, QStringLiteral("/nvme/a.mkv"));
        g.onFile(b, QStringLiteral("/nvme/b.mkv"));
        g.onFile(c, QStringLiteral("/nvme/c.mkv"));
        QVERIFY(!g.mustWait(a));
        std::atomic<int> bBack{-1}, cBack{-1};
        std::thread tb([&] { bBack = g.wait(b) ? 1 : 0; });
        std::thread tc([&] { cBack = g.wait(c) ? 1 : 0; });
        QTRY_COMPARE(g.readersWaiting(), 2);
        QElapsedTimer t;
        t.start();
        g.cancel(c);                    // this job alone
        tc.join();
        QCOMPARE(cBack.load(), 0);
        QVERIFY2(t.elapsed() < 200, qPrintable(QString::number(t.elapsed())));
        // the memory pressure: a stands still with its place, b does not read instead
        memory = 60;
        QTest::qSleep(1100);
        QVERIFY(g.pace(a, MB, 1000, 0));
        QVERIFY(g.mustWait(a));
        std::atomic<int> aBack{-1};
        std::thread ta([&] { aBack = g.wait(a) ? 1 : 0; });
        QTest::qWait(1500);
        QCOMPARE(g.readersNow(), 1);    // a's
        QCOMPARE(aBack.load(), -1);
        QCOMPARE(bBack.load(), -1);
        memory = 0;
        ta.join();
        QCOMPARE(aBack.load(), 1);      // a first
        QTest::qWait(300);
        QCOMPARE(bBack.load(), -1);
        // the pause: a keeps its place, b still waits; the end of a's file during the pause: b goes after the pause
        g.setPaused(true);
        QVERIFY(g.mustWait(a));
        g.fileDone(a);
        QTest::qWait(300);
        QCOMPARE(bBack.load(), -1);
        t.start();
        g.setPaused(false);
        QTRY_COMPARE(bBack.load(), 1);
        QVERIFY2(t.elapsed() < 500, qPrintable(QString::number(t.elapsed())));
        tb.join();
        // quit while one waits: back at once
        std::atomic<int> cBack2{-1};
        HashGate::Job d(true);
        g.onFile(d, QStringLiteral("/nvme/d.mkv"));
        std::thread td([&] { cBack2 = g.wait(d) ? 1 : 0; });
        QTRY_COMPARE(g.readersWaiting(), 1);
        t.start();
        g.cancel();
        td.join();
        QCOMPARE(cBack2.load(), 0);
        QVERIFY2(t.elapsed() < 200, qPrintable(QString::number(t.elapsed())));
    }

    // [onereader-618] a thousand readers in the line cost the one that reads nothing measurable per block
    void readersThousandWaitingCostNothing()
    {
        HashGate g;
        g.setSystem(std::make_shared<TurnDisks>());
        HashGate::Job a(true);
        g.onFile(a, QStringLiteral("/nvme/a.mkv"));
        QVERIFY(!g.mustWait(a));
        bool allWent = true;
        auto perPace = [&] {
            QElapsedTimer t;
            t.start();
            for (int i = 0; i < 20000; ++i) allWent = g.pace(a, 0, 0, 0) && allWent;
            return double(t.nsecsElapsed()) / 20000 / 1000;   // us
        };
        const double alone = perPace();
        std::vector<std::unique_ptr<HashGate::Job>> jobs;
        std::vector<std::thread> threads;
        // [winrows-618] also when a check below fails: threads not joined end the whole program there, the rows after it too
        const auto joined = qScopeGuard([&] {
            g.cancel();
            for (std::thread &t : threads) t.join();
        });
        for (int i = 0; i < 1000; ++i) {
            jobs.push_back(std::make_unique<HashGate::Job>(true));
            HashGate::Job *j = jobs.back().get();
            g.onFile(*j, QStringLiteral("/nvme/w%1.mkv").arg(i));
            threads.emplace_back([&g, j] { g.wait(*j); });
        }
        QTRY_COMPARE_WITH_TIMEOUT(g.readersWaiting(), 1000, 30000);
        const double withLine = perPace();
        // [winrows-618] less what the gate's lock alone costs then: under Wine one lock and unlock takes 5.5 us while a
        // thousand threads wait on the gate's condition (byDisk() does nothing else), on Linux 0.01
        QElapsedTimer lockTimer;
        lockTimer.start();
        for (int i = 0; i < 20000; ++i) (void)g.byDisk();
        const double lock = double(lockTimer.nsecsElapsed()) / 20000 / 1000;
        QVERIFY(allWent);
        qInfo("pace() of the reader: %.2f us alone, %.2f us with 1000 in the line, the lock alone %.2f us", alone, withLine, lock);
        const double own = withLine - lock;
        QVERIFY2(own < alone + 5 && own < 3 * alone + 2, qPrintable(QStringLiteral("%1 %2 %3").arg(alone).arg(withLine).arg(lock)));
    }

    // [pub-618] issue 78: the system's pressure figures, one reader for the memory line and the gate
    void pressureFiguresRead()
    {
        const pressure::Psi p = pressure::parse("some avg10=32.08 avg60=11.97 avg300=3.10 total=123\nfull avg10=28.82 avg60=10.61 avg300=2.00 total=99\n");
        QVERIFY(p.known);
        QCOMPARE(p.some.avg10, 32.08);
        QCOMPARE(p.full.avg60, 10.61);
        QCOMPARE(pressure::text(p), QStringLiteral("some 32.08/11.97, full 28.82/10.61"));   // as the memory line had it
        const pressure::Psi old = pressure::parse("some avg10=0.50 avg60=0.10 avg300=0.00 total=1\n");   // no "full" line
        QCOMPARE(pressure::text(old), QStringLiteral("some 0.50/0.10"));
        QVERIFY(!pressure::parse(QByteArray()).known);   // no file: an old kernel, another system
        QVERIFY(pressure::text(pressure::parse("garbage")).isEmpty());
    }

    // [pub-618] the levels of the back-off (memory only, round 3), its once a second, its hysteresis, its log lines (one
    // start per episode, the end after 60 s without pressure) and the ceiling of standing still
    void pressureHoldLevels()
    {
        using L = PressureHold::Level;
        pressure::Now now;
        qint64 ms = 0;
        PressureHold h([&] { return now; }, [&] { return ms; });
        auto set = [&](double memory, double io) {
            now.memory = pressure::parse(QStringLiteral("some avg10=%1 avg60=0.00 avg300=0.00 total=1\nfull avg10=0.00 avg60=0.00 avg300=0.00 total=1").arg(memory, 0, 'f', 2).toLatin1());
            now.io = pressure::parse(QStringLiteral("some avg10=%1 avg60=0.00 avg300=0.00 total=1\nfull avg10=%1 avg60=0.00 avg300=0.00 total=1").arg(io, 0, 'f', 2).toLatin1());
        };
        QStringList lines;
        auto ask = [&](qint64 stepMs) {
            ms += stepMs;
            QString line;
            const L l = h.level(&line);
            if (!line.isEmpty()) lines << line;
            return l;
        };
        QCOMPARE(ask(0), L::None);   // nothing known: as before
        QVERIFY(lines.isEmpty());
        set(0, 90);                  // round 3: the disks' figure alone holds nothing back (our own reading raises it)
        QCOMPARE(ask(1000), L::None);
        QVERIFY(lines.isEmpty());
        set(11, 0);
        QCOMPARE(ask(1000), L::Slow);
        QCOMPARE(lines.size(), 1);
        QVERIFY2(lines.last().contains(QLatin1String("holds back")) && lines.last().contains(QLatin1String("11.0 %")), qPrintable(lines.last()));
        set(60, 0);
        QCOMPARE(ask(500), L::Slow);   // asked at most once a second
        set(8, 0);
        QCOMPARE(ask(1000), L::Slow);  // between 7 and 10: still held back
        set(5, 0);
        QCOMPARE(ask(1000), L::None);
        // a figure that hovers at the threshold: no more lines in the same episode
        for (int i = 0; i < 20; ++i) {
            set(i % 2 ? 12 : 3, 0);
            QCOMPARE(ask(1000), i % 2 ? L::Slow : L::None);
        }
        QCOMPARE(lines.size(), 1);
        set(1, 0);
        QCOMPARE(ask(1000), L::None);
        QCOMPARE(ask(PressureHold::kQuietEndMs - 1000), L::None);
        QCOMPARE(lines.size(), 1);     // not yet a minute without pressure
        QCOMPARE(ask(1000), L::None);
        QCOMPARE(lines.size(), 2);
        QVERIFY2(lines.last().contains(QLatin1String("goes on")) && lines.last().contains(QLatin1String("1.0 %")), qPrintable(lines.last()));
        // standing still: until under 10 %
        set(45, 0);
        QCOMPARE(ask(1000), L::Stand);
        QCOMPARE(lines.size(), 3);
        QVERIFY2(lines.last().contains(QLatin1String("stands still")), qPrintable(lines.last()));
        set(20, 0);
        QCOMPARE(ask(1000), L::Stand);
        set(9, 0);
        QCOMPARE(ask(1000), L::Slow);
        set(1, 0);
        QCOMPARE(ask(1000), L::None);
        QCOMPARE(ask(PressureHold::kQuietEndMs), L::None);
        QCOMPARE(lines.size(), 4);
        QVERIFY2(lines.last().contains(QLatin1String("2 s standing still")), qPrintable(lines.last()));
        // always under pressure: 10 minutes standing still, then a minute of work at the slow pace, and again
        set(80, 0);
        QCOMPARE(ask(1000), L::Stand);
        QCOMPARE(ask(PressureHold::kStandMaxMs - 1000), L::Stand);
        QCOMPARE(ask(1000), L::Slow);
        QCOMPARE(ask(PressureHold::kSliceMs - 1000), L::Slow);
        QCOMPARE(ask(1000), L::Stand);
        QCOMPARE(ask(PressureHold::kStandMaxMs), L::Slow);
        QCOMPARE(lines.size(), 5);     // one episode, one line
        QCOMPARE(PressureHold::restUs(L::Slow, 1000), qint64(4000));
        QCOMPARE(PressureHold::restUs(L::Slow, 10000000), qint64(5000000));
        QCOMPARE(PressureHold::restUs(L::Stand, 1000), qint64(0));
    }

    // [pub-618] in the gate: the library's reading and the reads after it are held back, a finished download's own hashes
    // and Verify File are not; standing still is a pause (mustWait: the reader closes its file and waits); the status
    // hears of the start and the end of a hold; without figures everything is as before
    void pressureHoldsTheBackgroundOnly()
    {
        std::atomic<int> memory{15};
        HashGate g;
        g.setReaders(8);   // [onereader-618] the pressure, not the one number of readers
        g.setPressure([&] {
            pressure::Now n;
            n.memory = pressure::parse(QStringLiteral("some avg10=%1.00 avg60=0.00 avg300=0.00 total=1").arg(memory.load()).toLatin1());
            return n;
        });
        std::atomic<int> told{0};
        g.setOnPressureHeld([&] { ++told; });
        HashGate::Job library, torrents(true), asked(false, true), prompt;
        prompt.prompt = true;
        QVERIFY(!g.pressureHeld());
        QVERIFY(g.pace(library, MB, 2000, 0));
        QCOMPARE(g.lastWait().pressureUs, qint64(8000));
        QVERIFY(g.lastWait().untilUs >= 8000);
        QVERIFY(g.pressureHeld());
        QCOMPARE(told.load(), 1);
        memory = 50;
        QTest::qSleep(1100);   // asked again after a second
        QElapsedTimer t;
        t.start();
        QVERIFY(g.pace(prompt, MB, 2000, 0));
        QVERIFY(g.pace(asked, MB, 2000, 0));
        QVERIFY2(t.elapsed() < 500, qPrintable(QString::number(t.elapsed())));
        QVERIFY(!g.mustWait(prompt) && !g.mustWait(asked));
        // a long read: its pace returns at once, and it is told to close the file and wait
        t.start();
        QVERIFY(g.pace(torrents, MB, 2000, 0));
        QVERIFY2(t.elapsed() < 500, qPrintable(QString::number(t.elapsed())));
        QVERIFY(g.mustWait(torrents) && g.mustWait(library));
        std::atomic<bool> went{false};
        std::thread w([&] { went = g.wait(torrents); });
        QTest::qSleep(2500);
        QVERIFY(!went);        // stands still
        memory = 5;
        w.join();
        QVERIFY(went);
        QVERIFY(g.lastWait().stood);
        QVERIFY(!g.pressureHeld());
        QCOMPARE(told.load(), 2);   // held, no longer held (Slow to Stand is no change for the status)
        // no pressure files: the rest of before, nothing more
        g.setPressure({});
        QVERIFY(g.pace(library, MB, 2000, 0));
        QCOMPARE(g.lastWait().pressureUs, qint64(0));
        QCOMPARE(g.lastWait().untilUs, qint64(0));
        QVERIFY(!g.lastWait().stood);
        g.setOnPressureHeld({});
    }

    // [pub-618] round 3: the library stands still with its file CLOSED (an external drive can be unmounted meanwhile),
    // its status says why with the words it has ("slower while the disk is busy"), and it reads on where it was
    void libraryStandsStillWithTheFileClosed()
    {
        Lib t;
        std::atomic<int> memory{60};
        t.lib->hashGate()->setPressure([&] {
            pressure::Now n;
            n.memory = pressure::parse(QStringLiteral("some avg10=%1.00 avg60=0.00 avg300=0.00 total=1").arg(memory.load()).toLatin1());
            return n;
        });
        const QString path = t.file(QStringLiteral("big.bin"));
        writeFile(path, randomBytes(8 * MB, 77));
        QSignalSpy progress(t.lib.get(), &Library::scanProgress);
        t.start();
        QVERIFY(t.waitScanned(1));
        QTRY_VERIFY_WITH_TIMEOUT(t.lib->hashGate()->pressureHeld(), 10000);
        QTest::qWait(1500);
        QCOMPARE(t.lib->hashingNote(), QStringLiteral("slower while the disk is busy"));
        QCOMPARE(t.lib->sharedFiles().size(), 0);
#ifdef Q_OS_LINUX
        int open = 0;
        for (const QFileInfo &fd : QDir(QStringLiteral("/proc/self/fd")).entryInfoList(QDir::Files | QDir::System | QDir::NoDotAndDotDot))
            if (fd.symLinkTarget() == QFileInfo(path).canonicalFilePath()) ++open;
        QCOMPARE(open, 0);   // standing still, the file is not held open
#endif
        const int before = int(progress.count());
        memory = 2;
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->sharedFiles().size(), 1);
        QVERIFY(t.lib->sharedFiles().first().hashed);
        hash::MultiHasher mh;
        QVERIFY(hash::MultiHasher::hashFile(path, mh));
        QCOMPARE(t.lib->sharedFiles().first().hashes.sha1, mh.hashes().sha1);   // read on from where it was: the same hashes
        QVERIFY(progress.count() > before);
        QVERIFY(!t.lib->hashGate()->pressureHeld());
        QVERIFY(t.lib->hashingNote().isEmpty());
    }

    // [pubrev-r2] review: on a computer that does nothing else, the only one waiting for the disk is our own reader, and
    // Linux counts that as io "full" (kernel/sched/psi.c: a CPU with tasks in iowait and none running). A model of one
    // hard disk, block by block in virtual time: background::Reader asks for the next block (WILLNEED) as a read ends,
    // the disk takes `diskMs` for it, a read waits for what has not come yet (that wait is the stall, and readUs); then
    // the hashing (`hashMs`), then the gate's rest (as long as the read; Slow: 4 x the work, read and hash); the kernel's
    // avg10 (a step every 2 s, weight e^-0.2) fed to PressureHold, asked once a second. The read-ahead keeps the disk
    // busy, but the figure is ours: see the cases below
    void revOwnReadingFlipsTheHold()
    {
        using L = PressureHold::Level;
        // as found with the disks' figure in the hold (round 2; flips, slower: what it did then): a fast disk with fast
        // hashes flips the hold all the time; a slower one (a USB or laptop disk, 80 MB/s)
        // with fast hashes (SHA-1 or BLAKE3 at 1-2 GB/s) stays held, and the rest of 4 x a work that holds the read's wait
        // makes reads and rests alternate (0 and 20 ms waits): the disk idles half the time
        struct Case { double diskMs, hashMs; bool flips, slower; };
        for (const Case c : {Case{15, 3, true, false}, Case{15, 10, false, false}, Case{25, 1, false, true}}) {
            double avg10 = 0, t = 0, fetchedAt = c.diskMs, stallWindow = 0, windowFrom = 0;
            qint64 ms = 0, blocks = 0;
            pressure::Now now;
            now.memory = pressure::parse("some avg10=0.00 avg60=0.00 avg300=0.00 total=1");
            PressureHold h([&] { return now; }, [&] { return ms; });
            L level = L::None;
            int lines = 0, slowS = 0;
            qint64 nextAsk = 1000;
            const double endMs = 20 * 60 * 1000;
            while (t < endMs) {
                const double stall = std::max(0.0, fetchedAt - t);   // the read waits for the disk
                stallWindow += stall;
                t += stall;
                fetchedAt = t + c.diskMs;                            // the next block asked for now
                t += c.hashMs;
                const double work = stall + c.hashMs;
                const double rest = level == L::Slow ? std::clamp(4 * work, stall, 5000.0) : stall;
                t += rest;
                ++blocks;
                while (t - windowFrom >= 2000) {                     // the kernel's step
                    const double share = 100 * std::min(stallWindow, 2000.0) / 2000;
                    stallWindow = std::max(0.0, stallWindow - 2000);
                    avg10 = avg10 * std::exp(-0.2) + share * (1 - std::exp(-0.2));
                    windowFrom += 2000;
                }
                while (t >= nextAsk) {
                    now.io = pressure::parse(QStringLiteral("some avg10=%1 avg60=0.00 avg300=0.00 total=1\nfull avg10=%1 avg60=0.00 avg300=0.00 total=1")
                                                 .arg(avg10, 0, 'f', 2).toLatin1());
                    ms = nextAsk;
                    QString line;
                    level = h.level(&line);
                    if (!line.isEmpty()) ++lines;
                    if (level == L::Slow) ++slowS;
                    nextAsk += 1000;
                }
            }
            const double mbps = double(blocks) * 2 / (endMs / 1000);
            qInfo("disk %.0f ms a 2 MiB block, hashed in %.0f ms: %.0f MiB/s (the disk alone: %.0f), %d s of 1200 held back, %d log lines in 20 minutes",
                  c.diskMs, c.hashMs, mbps, 2000 / c.diskMs, slowS, lines);
            // round 3: the hold goes by memory only: never held back by its own reading, at the disk's rate, no line
            QCOMPARE(slowS, 0);
            QCOMPARE(lines, 0);
            QVERIFY2(mbps > 0.9 * 2000 / std::max(c.diskMs, c.hashMs), qPrintable(QString::number(mbps)));   // the disk's rate
        }
    }

    // [pubrev-r2] review: quit while it stands still for the memory: the wait returns at once (not after a second, nor
    // after the 10 minutes of the ceiling)
    void revQuitWhileStanding()
    {
        HashGate g;
        g.setPressure([] {
            pressure::Now n;
            n.memory = pressure::parse("some avg10=80.00 avg60=0.00 avg300=0.00 total=1");
            return n;
        });
        HashGate::Job library, torrents(true);
        for (int round = 0; round < 2; ++round) {
            std::atomic<bool> back{false}, went{true};
            if (round == 1) g.reset();   // the library starts again: the job of this file is cancelled alone
            HashGate::Job &job = round == 0 ? library : torrents;
            // [pub-618] round 3: standing still is a pause: pace returns, and the reader (its file closed) waits
            std::thread w([&] { went = g.pace(job, MB, 2000, 0) && (!g.mustWait(job) || g.wait(job)); back = true; });
            QTest::qSleep(1500);
            QVERIFY(!back);   // stands still
            QElapsedTimer t;
            t.start();
            if (round == 0) g.cancel(); else g.cancel(torrents);
            w.join();
            qInfo("%s: back %lld ms after the cancel", round == 0 ? "quit" : "this job cancelled", static_cast<long long>(t.elapsed()));
            QVERIFY(!went);
            QVERIFY2(t.elapsed() < 200, qPrintable(QString::number(t.elapsed())));
        }
    }

    // [pubrev-618] review: the turn handed to the one waiting longest (passTurnLocked) takes it out of the line at
    // once, while it may still have to wait (the library reads new files). Taken from it after kTurnStale by a third
    // long reader, it is not in the line any more: the other two pass the turn between them, it waits behind every
    // file of both (BT + ed3k + the hidden side's BT). Some 32 s: the stale rule's time
    void revTurnLostByAWaiterComesBack()
    {
        if (!qEnvironmentVariableIsSet("MX_REV_SLOW"))
            QSKIP("32 s: MX_REV_SLOW=1");
        HashGate g;
        g.setSystem(std::make_shared<TurnDisks>());
        g.setReaders(8);   // [onereader-618] the turns, not the one number of readers
        HashGate::Job a(true), b(true), c(true);
        g.onFile(a, QStringLiteral("/shares/a1.mkv"));
        QVERIFY(g.hasTurn(a));
        std::atomic<bool> bWent{false};
        std::thread tb([&] { bWent = g.wait(b); });   // b waits in line
        QTest::qSleep(200);
        g.setBulkJobs(8);   // the library reads new files, as many as there are places ([onereader-618]: none left)
        g.fileDone(a);                                // a's file ends: the turn is b's, b still waits for the library
        QVERIFY(g.hasTurn(b));
        QTest::qSleep(int(HashGate::kTurnStaleUs / 1000) + 1500);
        g.onFile(c, QStringLiteral("/shares/c1.mkv"));   // b's turn went stale: c takes it
        QVERIFY(g.hasTurn(c));
        g.setBulkJobs(0);
        QTest::qSleep(200);
        QVERIFY(!bWent);                              // c reads; b waits, longest of all
        g.onFile(a, QStringLiteral("/shares/a2.mkv"));
        std::atomic<bool> aWent{false};
        std::thread ta([&] { aWent = g.wait(a); });   // a in line after b
        QTest::qSleep(200);
        g.fileDone(c);
        QTest::qSleep(1500);
        const bool bHas = g.hasTurn(b), aHas = g.hasTurn(a);
        qInfo("after c's file the turn is %s's (b waited since the start, a since c's file)", bHas ? "b" : aHas ? "a" : "nobody");
        QVERIFY(bHas);
        g.cancel(a);
        g.cancel(b);
        tb.join();
        ta.join();
    }

    // ------------------------------------------------------------------ priority and the disk cache
    void threadPriority()
    {
        const QString own = background::threadPriorityText();
        QString low, idle;
        bool ok = false;
        std::thread a([&] { background::lowerThread(background::Level::Low); low = background::threadPriorityText(); });
        a.join();
        std::thread b([&] { ok = background::lowerThread(background::Level::Idle); idle = background::threadPriorityText(); });
        b.join();
        qInfo().noquote() << "this thread:" << own << "| low:" << low << "| idle:" << idle;
        QVERIFY(ok);
        QCOMPARE(background::threadPriorityText(), own);   // the thread only, not the program
#ifdef Q_OS_LINUX
        QCOMPARE(idle, QStringLiteral("nice 19, io idle"));
        QCOMPARE(low, QStringLiteral("nice 10, io class 2 level 7"));
#endif
    }

    void readerLeavesTheCacheAlone()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("cache.bin"));
        const QByteArray data = randomBytes(9 * MB + 4096, 5);
        writeFile(path, data);
        auto readAll = [&] {
            QByteArray all, buf(2 * MB, Qt::Uninitialized);
            background::Reader r(2 * MB);
            if (!r.open(path)) return all;
            for (int i = 0;; ++i) {
                if (i == 2) {   // a pause: closed and opened again at the same place
                    const qint64 at = r.offset();
                    r.close();
                    if (!r.open(path, at)) return QByteArray();
                }
                const qint64 n = r.read(buf.data());
                if (n <= 0) break;
                all += QByteArrayView(buf.constData(), n);
            }
            return all;
        };
        QCOMPARE(readAll(), data);
#ifdef Q_OS_LINUX
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QCOMPARE(fsync(f.handle()), 0);
        posix_fadvise(f.handle(), 0, 0, POSIX_FADV_DONTNEED);
        if (background::cachedShare(path) > 0.01) QSKIP("this file system keeps the pages (tmpfs)");
        QCOMPARE(readAll(), data);
        QVERIFY2(background::cachedShare(path) < 0.01, qPrintable(QString::number(background::cachedShare(path))));
        // what was there before stays there
        QCOMPARE(f.readAll(), data);
        QVERIFY(background::cachedShare(path) > 0.99);
        QCOMPARE(readAll(), data);
        QVERIFY(background::cachedShare(path) > 0.99);
#endif
    }

    // [flaky-1] a pause right after a block was read: the next block is being read ahead at that moment, and the pages
    // still on their way were not dropped (before the fix about half of these pauses left up to a whole block in the
    // cache; readerLeavesTheCacheAlone above pauses once and failed now and then)
    void readerPausedDuringTheReadAhead()
    {
#ifdef Q_OS_LINUX
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("ahead.bin"));
        writeFile(path, randomBytes(8 * MB, 6));
        QFile f(path);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QCOMPARE(fsync(f.handle()), 0);
        QByteArray buf(2 * MB, Qt::Uninitialized);
        int left = 0;
        double most = 0;
        for (int i = 0; i < 40; ++i) {
            posix_fadvise(f.handle(), 0, 0, POSIX_FADV_DONTNEED);
            if (background::cachedShare(path) > 0.01) QSKIP("this file system keeps the pages (tmpfs)");
            background::Reader r(2 * MB);
            QVERIFY(r.open(path));
            QCOMPARE(r.read(buf.data()), qint64(2 * MB));   // the second block is asked for now
            r.close();                                         // and the reader pauses at once
            const double share = background::cachedShare(path);
            if (share > 0) ++left;
            most = qMax(most, share);
        }
        qInfo("pauses right after a read: %d of 40 left pages in the cache, at most %.3f of the file", left, most);
        QCOMPARE(left, 0);
#else
        QSKIP("the read ahead is a Linux matter (posix_fadvise)");
#endif
    }

    // ------------------------------------------------------------------ the library
    void pauseAndResume()
    {
        Lib t;
        for (int i = 0; i < 3; ++i) writeFile(t.file(QStringLiteral("f%1.bin").arg(i)), randomBytes(3 * MB, 10 + i));
        t.pause(true);
        t.start();
        QVERIFY(t.waitScanned(3));
        QCOMPARE(t.lib->hashRuns(), 0);
        QCOMPARE(t.lib->hashingNote(), QStringLiteral("paused"));
        QCOMPARE(t.lib->scanStatus(), QStringLiteral("Hashing paused at 0 of 3"));
        // a finished download is hashed all the same, at once
        QSignalSpy hashed(t.lib.get(), &Library::fileHashed);
        const QString done = t.dir.filePath(QStringLiteral("done.bin"));
        writeFile(done, randomBytes(MB, 20));
        t.lib->requestHash(done);
        QTRY_COMPARE_WITH_TIMEOUT(hashed.count(), 1, 30000);
        QVERIFY(hashed.at(0).at(0).value<SharedFile>().hashed);
        QCOMPARE(t.lib->hashRuns(), 1);
        // and so is a waiting file of the shares, when somebody asks for it
        t.lib->requestHash(t.file(QStringLiteral("f1.bin")));
        QTRY_COMPARE_WITH_TIMEOUT(hashed.count(), 2, 30000);
        QCOMPARE(t.lib->hashRuns(), 2);
        t.pause(false);
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->hashRuns(), 4);
        QCOMPARE(t.lib->sharedFiles().size(), 3);
        QVERIFY(t.lib->hashingNote().isEmpty());
    }

    void givesWayToDownloads()
    {
        Lib t;
        for (int i = 0; i < 2; ++i) writeFile(t.file(QStringLiteral("f%1.bin").arg(i)), randomBytes(MB, 30 + i));
        t.lib->setEngineLoad(HashGate::Load::Downloads);
        t.pause(true);
        t.start();
        QVERIFY(t.waitScanned(2));
        QCOMPARE(t.lib->hashingNote(), QStringLiteral("paused"));
        // never starved: it ends while the downloads go on
        t.settings.setValue(keys::library::HashLimit, 1);   // long enough to see the note
        t.pause(false);
        QCOMPARE(t.lib->hashingNote(), QStringLiteral("slower while downloads run"));
        const HashGate::Job torrents(true);   // [lt-1] made of the shares once the library has read them all
        QVERIFY(t.lib->hashGate()->mustWait(torrents));
        t.lib->setEngineLoad(HashGate::Load::Check);
        QCOMPARE(t.lib->hashingNote(), QStringLiteral("slower while a download is checked"));
        t.settings.setValue(keys::library::HashGiveWay, false);
        QVERIFY(t.lib->hashingNote().isEmpty());
        t.settings.setValue(keys::library::HashGiveWay, true);
        t.settings.setValue(keys::library::HashLimit, 0);
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->sharedFiles().size(), 2);
        QVERIFY(!t.lib->hashGate()->mustWait(torrents));
    }

    // ------------------------------------------------------------------ issue #16: never twice
    // asked for while it is read, scanned again while it is read: one read
    void requestedWhileRead()
    {
        Lib t;
        writeFile(t.file(QStringLiteral("big.bin")), randomBytes(8 * MB, 40));
        t.settings.setValue(keys::library::HashLimit, 1);   // in the middle of it for seconds
        QSignalSpy hashed(t.lib.get(), &Library::fileHashed);
        t.start();
        QTRY_COMPARE_WITH_TIMEOUT(t.lib->hashRuns(), 1, 30000);
        QSignalSpy progress(t.lib.get(), &Library::filesChanged);
        t.lib->rescan();
        QTRY_VERIFY_WITH_TIMEOUT(!progress.isEmpty(), 30000);
        QTest::qWait(100);
        QCOMPARE(hashed.count(), 0);
        t.lib->requestHash(t.file(QStringLiteral("big.bin")));   // now at full speed
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->hashRuns(), 1);
        QCOMPARE(hashed.count(), 1);
        QVERIFY(hashed.at(0).at(0).value<SharedFile>().hashed);
    }

    // a torrent is added for files the hashing has not reached yet: they are not read while it holds
    // them (the result was thrown away), and read once when it lets them go
    void busyFilesWait()
    {
        Lib t;
        const QString path = t.file(QStringLiteral("wait.bin"));
        writeFile(path, randomBytes(3 * MB, 50));
        t.pause(true);
        t.start();
        QVERIFY(t.waitScanned(1));
        t.lib->setBusyPaths({path});
        t.pause(false);
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->hashRuns(), 0);
        t.lib->setBusyPaths({});
        t.lib->requestHash(path);          // the download engine, on completion
        QVERIFY(t.lib->waitIdle(60000));
        t.lib->rescan();
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->hashRuns(), 1);
        QCOMPARE(t.lib->sharedFiles().size(), 1);
    }

    // [i77c-618] a download writes a file through the place a shared folder that is a link points to, in a folder whose
    // place is not known yet: until the look at it answers (here 3 s, a busy disk), the file is not hashed under the
    // share's spelling either (it would be offered with the hashes of a part of it); hashed once it was let go of
    void busyThroughALinkWaitsForTheLook()
    {
#ifdef Q_OS_WIN
        QSKIP("links to folders are made on Linux and macOS here");
#else
        Lib t;
        const QString real = QDir::cleanPath(t.dir.path()) + QStringLiteral("/Real");
        const QString linked = QDir::cleanPath(t.dir.path()) + QStringLiteral("/Linked");
        QVERIFY(QDir().mkpath(real + QStringLiteral("/Season 1")));
        QVERIFY(QFile::link(real, linked));
        t.lib->addFolder(linked, true);
        t.lib->start();
        QVERIFY(t.lib->waitIdle(60000));
        t.lib->setBusyPaths({linked + QStringLiteral("/first.bin")});   // the place of the share is known from here on
        t.lib->setBusyPaths({});
        QTest::qWait(500);
        auto blocked = std::make_shared<std::atomic<bool>>(true);
        t.lib->setBusyLookHookForTest([blocked] {
            QElapsedTimer w;
            w.start();
            while (blocked->load() && w.elapsed() < 10000) QThread::msleep(5);
        });
        auto unblock = qScopeGuard([blocked] { *blocked = false; });
        const QString written = real + QStringLiteral("/Season 1/Sample Show 01.bin");
        writeFile(written, randomBytes(MB, 71));
        t.lib->setBusyPaths({written});
        t.lib->rescan();
        QVERIFY(QTest::qWaitFor([&] { return t.lib->fileCount() == 1; }, 10000));
        QTest::qWait(2000);
        qInfo("while the look hangs: hashed %d, offered %lld", t.lib->hashRuns(), qint64(t.lib->sharedFiles().size()));
        QCOMPARE(t.lib->hashRuns(), 0);
        QCOMPARE(t.lib->sharedFiles().size(), 0);
        *blocked = false;
        QTest::qWait(1000);
        QCOMPARE(t.lib->sharedFiles().size(), 0);   // busy under the share's spelling now
        t.lib->setBusyPaths({});
        t.lib->rescan();
        QTRY_COMPARE_WITH_TIMEOUT(t.lib->sharedFiles().size(), 1, 30000);
#endif
    }

    // [i77c-recheck] the mirror of busyThroughALinkWaitsForTheLook: the shared folder is a real folder, the download writes
    // through a link to it (an incoming folder that is a link into the share), into a folder whose place is not known yet.
    // Until the look answers (here 3 s, a busy disk) the file it writes is not hashed under the share's spelling either
    void busyThroughALinkToARealShareWaitsForTheLook()
    {
#ifdef Q_OS_WIN
        QSKIP("links to folders are made on Linux and macOS here");
#else
        Lib t;
        const QString real = QDir::cleanPath(t.dir.path()) + QStringLiteral("/Real");
        const QString linked = QDir::cleanPath(t.dir.path()) + QStringLiteral("/Incoming");
        QVERIFY(QDir().mkpath(real + QStringLiteral("/Season 1")));
        QVERIFY(QFile::link(real, linked));
        t.lib->addFolder(real, true);
        t.lib->start();
        QVERIFY(t.lib->waitIdle(60000));
        t.lib->setBusyPaths({linked + QStringLiteral("/first.bin")});   // the places of the shares are known from here on
        QTest::qWait(500);
        t.lib->setBusyPaths({});
        QTest::qWait(500);
        auto blocked = std::make_shared<std::atomic<bool>>(true);
        t.lib->setBusyLookHookForTest([blocked] {
            QElapsedTimer w;
            w.start();
            while (blocked->load() && w.elapsed() < 3000) QThread::msleep(5);
        });
        auto unblock = qScopeGuard([blocked] { *blocked = false; });
        const QString through = linked + QStringLiteral("/Season 1/Sample Show 01.bin");
        writeFile(through, randomBytes(MB, 72));
        t.lib->setBusyPaths({through});
        t.lib->rescan();
        QVERIFY(QTest::qWaitFor([&] { return t.lib->fileCount() == 1; }, 10000));
        QTest::qWait(2000);
        const int hashed = t.lib->hashRuns();
        const qsizetype offered = t.lib->sharedFiles().size();
        qInfo("while the look hangs: hashed %d, offered %lld", hashed, qint64(offered));
        *blocked = false;
        QCOMPARE(hashed, 0);   // [i77d-618] round 5 (1): unsure until the look answers, also when only the download's folder is a link
        QCOMPARE(offered, qsizetype(0));
#endif
    }

    // [i77d-618] review LOW 1: a download takes a shared file and lets go of it while the start reads the hash cache,
    // having written other bytes into it: the cache's hashes of it are not offered (compared with the disk first, as at
    // any release), not until the first scan reaches it
    void releasedDuringTheLoadIsComparedFirst()
    {
        Lib t;
        const QString f = t.file(QStringLiteral("Sample Show 02.bin"));
        writeFile(f, randomBytes(MB, 81));
        t.start();
        QVERIFY(t.lib->waitIdle(60000));
        QByteArray before;
        for (const SharedFile &x : t.lib->sharedFiles())
            if (x.path == f) before = x.hashes.ed2k;
        QVERIFY(!before.isEmpty());
        auto hold = std::make_shared<std::atomic<bool>>(true);
        auto letGo = qScopeGuard([hold] { *hold = false; });
        QVERIFY(restartHeld(t, hold));
        writeFile(f, randomBytes(MB, 82));   // the download's bytes (same size, another time)
        {
            QFile x(f);
            QVERIFY(x.open(QIODevice::ReadWrite));
            QVERIFY(x.setFileTime(QDateTime::currentDateTime().addDays(-9), QFileDevice::FileModificationTime));
        }
        t.lib->setBusyPaths({f});
        t.lib->setBusyPaths({});
        QVERIFY(QTest::qWaitFor([&] { return t.lib->cacheLoaded(); }, 20000));
        QTest::qWait(500);
        const bool old = offeredWith(*t.lib, f, before);
        qInfo("let go of during the load: offered with the cache's hashes %d", int(old));
        *hold = false;
        QVERIFY(!old);
        QVERIFY(t.lib->waitIdle(60000));
        QVERIFY(offeredWith(*t.lib, f, {}));   // read again: offered with the hashes of its bytes now
        QVERIFY(!offeredWith(*t.lib, f, before));
    }

    // [i77d-618] review LOW 4: renamed and deleted in OctoMX while the start reads the hash cache: the cache's entries
    // follow (the new name offered, the deleted file not), not only after the first scan
    void renamedAndDeletedDuringTheLoad()
    {
        Lib t;
        const QString a = t.file(QStringLiteral("Sample Show 03.bin")), b = t.file(QStringLiteral("Sample Show 04.bin"));
        const QString moved = t.file(QStringLiteral("Sample Show 03 (renamed).bin"));
        writeFile(a, randomBytes(MB, 83));
        writeFile(b, randomBytes(MB, 84));
        t.start();
        QVERIFY(t.lib->waitIdle(60000));
        auto hold = std::make_shared<std::atomic<bool>>(true);
        auto letGo = qScopeGuard([hold] { *hold = false; });
        QVERIFY(restartHeld(t, hold));
        QVERIFY(QFile::rename(a, moved));
        t.lib->renamePaths(a, moved);
        QVERIFY(QFile::remove(b));
        t.lib->forgetPaths({b});
        QVERIFY(QTest::qWaitFor([&] { return t.lib->cacheLoaded(); }, 20000));
        QTest::qWait(300);
        const bool oldName = offeredWith(*t.lib, a, {}), newName = offeredWith(*t.lib, moved, {}), deleted = offeredWith(*t.lib, b, {});
        qInfo("after the load: the old name offered %d, the new name %d, the deleted file %d", int(oldName), int(newName), int(deleted));
        *hold = false;
        QVERIFY(!oldName);
        QVERIFY(newName);
        QVERIFY(!deleted);
    }

    // [i77d-618] review LOW 2: the hashes a finished download gives (addHashed) just before the program ends: stored by
    // the end (never read again at the next start)
    void addHashedRightBeforeTheEndIsStored()
    {
        Lib t;
        t.start();
        QVERIFY(t.lib->waitIdle(60000));
        const QString f = t.file(QStringLiteral("Sample Show 05.bin"));
        writeFile(f, randomBytes(MB, 85));
        FileHashes h;
        h.ed2k = QByteArray(16, 'e');
        h.sha1 = QByteArray(20, 's');
        t.lib->addHashed(f, h, {}, {});
        QThread::msleep(500);   // its look at the file answers on its thread (no turn of the event loop here)
        t.lib->stop();
        bool stored = false;
        for (const LibraryRecord &r : LibraryDao(&t.db).all())
            stored = stored || (r.path == f && r.hashes.ed2k == h.ed2k);
        QVERIFY2(stored, "the hashes given at the end were not stored");
    }

    // [i77c-review] a download writes "cover.jpg" into a new folder outside every share (no link anywhere) while the look
    // at that folder is slow: a shared file of the same name elsewhere, hashed and offered long before, must stay offered
    // (it is not the file the download writes under any spelling; hiding it unshares it on every network: BitTorrent ends
    // its library seed and its uploads)
    void commonNameElsewhereStaysShared()
    {
        Lib t;
        writeFile(t.file(QStringLiteral("Album/cover.jpg")), randomBytes(64 * 1024, 81));
        writeFile(t.file(QStringLiteral("Album/Sample Track 01.bin")), randomBytes(MB, 82));
        t.start();
        QVERIFY(t.lib->waitIdle(60000));
        QTRY_COMPARE_WITH_TIMEOUT(t.lib->sharedFiles().size(), 2, 30000);
        const QString inc = QDir::cleanPath(t.dir.path()) + QStringLiteral("/Incoming");
        QVERIFY(QDir().mkpath(inc + QStringLiteral("/Earlier")));
        t.lib->setBusyPaths({inc + QStringLiteral("/Earlier/x.bin")});   // the places of the shares are known from here on
        QTest::qWait(500);
        t.lib->setBusyPaths({});
        QTest::qWait(500);
        auto blocked = std::make_shared<std::atomic<bool>>(true);
        t.lib->setBusyLookHookForTest([blocked] {
            QElapsedTimer w;
            w.start();
            while (blocked->load() && w.elapsed() < 10000) QThread::msleep(5);
        });
        auto unblock = qScopeGuard([blocked] { *blocked = false; });
        QVERIFY(QDir().mkpath(inc + QStringLiteral("/Another Album")));
        t.lib->setBusyPaths({inc + QStringLiteral("/Another Album/cover.jpg")});
        QTest::qWait(500);
        const qsizetype during = t.lib->sharedFiles().size();
        *blocked = false;
        QTRY_COMPARE_WITH_TIMEOUT(t.lib->sharedFiles().size(), 2, 10000);
        qInfo("offered while the look at the download's folder waits: %lld of 2", qint64(during));
        QCOMPARE(during, qsizetype(2));
    }

    // the torrent comes while the file is read: the hashes of the unchanged file are kept
    void busyWhileRead()
    {
        Lib t;
        const QString path = t.file(QStringLiteral("mid.bin"));
        writeFile(path, randomBytes(6 * MB, 60));
        t.settings.setValue(keys::library::HashLimit, 1);
        t.start();
        QTRY_COMPARE_WITH_TIMEOUT(t.lib->hashRuns(), 1, 30000);
        t.lib->setBusyPaths({path});
        t.settings.setValue(keys::library::HashLimit, 0);
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->sharedFiles().size(), 0);    // not offered while a download holds it
        t.lib->setBusyPaths({});
        QSignalSpy hashed(t.lib.get(), &Library::fileHashed);
        t.lib->requestHash(path);
        QTRY_COMPARE_WITH_TIMEOUT(hashed.count(), 1, 30000);
        QCOMPARE(t.lib->hashRuns(), 1);
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->sharedFiles().size(), 1);
    }

    // another spelling of a shared file (a link to the folder; another case on Windows)
    void anotherSpelling()
    {
        Lib t;
        const QByteArray data = randomBytes(2 * MB, 70);
        writeFile(t.file(QStringLiteral("Big_Buck_Bunny.mkv")), data);
        t.start();
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->hashRuns(), 1);
#ifdef Q_OS_WIN
        const QString other = QDir::cleanPath(t.dir.path()) + QStringLiteral("/SHARE/big_buck_bunny.MKV");
#else
        QVERIFY(QFile::link(t.share, t.dir.filePath(QStringLiteral("link"))));
        const QString other = t.dir.filePath(QStringLiteral("link/Big_Buck_Bunny.mkv"));
#endif
        QSignalSpy hashed(t.lib.get(), &Library::fileHashed);
        t.lib->requestHash(other);
        QTRY_COMPARE_WITH_TIMEOUT(hashed.count(), 2, 30000);   // under both names
        QStringList paths;
        for (const auto &h : hashed) {
            const SharedFile f = h.at(0).value<SharedFile>();
            QVERIFY(f.hashed && !f.hashes.ed2k.isEmpty());
            paths << f.path;
        }
        QVERIFY2(paths.contains(QDir::cleanPath(other)), qPrintable(paths.join(QLatin1Char(' '))));
        QCOMPARE(t.lib->hashRuns(), 1);
        QCOMPARE(t.lib->fileCount(), 1);                       // not shared twice
        // a download that writes it through the link: not offered once the look at its folder has answered ([i77c-618]
        // review M1: until then a file of the same name stays offered, only its reading waits)
        t.lib->setBusyPaths({other});
        QTRY_COMPARE_WITH_TIMEOUT(t.lib->sharedFiles().size(), 0, 2000);
        t.lib->setBusyPaths({});
        // [mine-614i] offered again once the look at it (size and time, off the main thread) has answered: a few ms
        QTRY_COMPARE_WITH_TIMEOUT(t.lib->sharedFiles().size(), 1, 2000);
    }

    // a file that really changed is hashed again, also when it changes while it is read
    void changedFileIsHashedAgain()
    {
        Lib t;
        const QString path = t.file(QStringLiteral("edit.bin"));
        writeFile(path, randomBytes(6 * MB, 80));
        t.settings.setValue(keys::library::HashLimit, 1);
        t.start();
        QTRY_COMPARE_WITH_TIMEOUT(t.lib->hashRuns(), 1, 30000);
        const QByteArray other = randomBytes(6 * MB, 81);      // the same size
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::ReadWrite));
            f.write(other);
        }
        QSignalSpy scanned(t.lib.get(), &Library::filesChanged);
        t.lib->rescan();
        QTRY_VERIFY_WITH_TIMEOUT(!scanned.isEmpty(), 30000);
        t.settings.setValue(keys::library::HashLimit, 0);
        QVERIFY(t.lib->waitIdle(60000));
        t.lib->rescan();
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->sharedFiles().size(), 1);
        QCOMPARE(t.lib->sharedFiles().first().hashes.sha1, QCryptographicHash::hash(other, QCryptographicHash::Sha1));
        QCOMPARE(t.lib->hashRuns(), 2);
    }

    // [net-612] a file that changes while it is read, with no scan after (a folder watch does not see a file written
    // in place): it stayed unhashed and unshared until the next scan. Now read again once it has been still for a
    // while (here a "minute" of 600 ms: still for 100 ms, asked again after 300 ms, then 600 ms, ...)
    void changedWhileReadIsQueuedAgain()
    {
        qputenv("MX_TEST_MINUTE_MS", "600");
        const auto back = qScopeGuard([] { qunsetenv("MX_TEST_MINUTE_MS"); });
        Lib t;
        const QString path = t.file(QStringLiteral("grows.bin"));
        writeFile(path, randomBytes(6 * MB, 90));
        t.settings.setValue(keys::library::HashLimit, 1);
        t.start();
        QTRY_COMPARE_WITH_TIMEOUT(t.lib->hashRuns(), 1, 30000);
        const QByteArray more = randomBytes(MB, 91);
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::Append));
            f.write(more);
        }
        t.settings.setValue(keys::library::HashLimit, 0);
        QTRY_VERIFY_WITH_TIMEOUT(t.lib->hashRuns() >= 2 && t.lib->sharedFiles().size() == 1, 20000);
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->sharedFiles().first().size, 7 * MB);
        QCOMPARE(t.lib->sharedFiles().first().hashes.sha1, QCryptographicHash::hash(randomBytes(6 * MB, 90) + more, QCryptographicHash::Sha1));
        QCOMPARE(t.lib->hashRuns(), 2);
    }

    // [rehash-617] the same with a time 5.5 hours ahead after the change (written under a clock off by the time zone, the
    // other system of a dual boot): it was taken as still being written until the clock got there, and the file was not
    // offered for hours. Read again as a file with a past time is
    void changedWhileReadFutureTime()
    {
        qputenv("MX_TEST_MINUTE_MS", "600");
        const auto back = qScopeGuard([] { qunsetenv("MX_TEST_MINUTE_MS"); });
        Lib t;
        const QString path = t.file(QStringLiteral("ahead.bin"));
        writeFile(path, randomBytes(6 * MB, 92));
        t.settings.setValue(keys::library::HashLimit, 1);
        t.start();
        QTRY_COMPARE_WITH_TIMEOUT(t.lib->hashRuns(), 1, 30000);
        const QByteArray more = randomBytes(MB, 93);
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::Append));
            f.write(more);
            f.flush();
            QVERIFY(f.setFileTime(QDateTime::currentDateTimeUtc().addSecs(5 * 3600 + 1800), QFileDevice::FileModificationTime));
        }
        t.settings.setValue(keys::library::HashLimit, 0);
        // the first try after 300 ms, the next ones after 600, 1200, 2400 ms...: well within 10 s
        QTRY_VERIFY_WITH_TIMEOUT(t.lib->hashRuns() >= 2 && t.lib->sharedFiles().size() == 1, 10000);
        QVERIFY(t.lib->waitIdle(60000));
        QCOMPARE(t.lib->sharedFiles().first().size, 7 * MB);
        QCOMPARE(t.lib->hashRuns(), 2);
    }
};

QTEST_GUILESS_MAIN(TestHashing)
#include "tst_hashing.moc"
