// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX [i77-618]: the library's list of shared files reaches the BitTorrent plugin on the window's thread. The real
// path of every file it has not seen yet is a question to the disk (about 47,000 at the first list after a start in
// issue 77); on a slow or busy disk each takes milliseconds. None of them may be asked on the window's thread, and a
// file that leaves the list meanwhile stops being offered at once (the latest list wins).
#include "bt_test_util.h"
#include "bt_plugin_impl.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QTimer>

using namespace bttest;

#ifdef MX_TEST_HOOKS
namespace {

mx::bt::BtPlugin *implOf(const Node &n)
{
    return static_cast<mx::bt::BtPlugin *>(n.plugin.get());
}

// n tiny files in folders of 500, each listed as the library gives it (size and time)
QList<mx::SharedFile> makeFiles(const QString &dir, int n, const QString &stem = QStringLiteral("Sample Show"))
{
    QList<mx::SharedFile> out;
    for (int i = 0; i < n; ++i) {
        const QString sub = QStringLiteral("%1/season %2").arg(dir).arg(i / 500);
        if (i % 500 == 0)
            QDir().mkpath(sub);
        const QString path = QStringLiteral("%1/%2 %3.bin").arg(sub, stem).arg(i, 5, 10, QLatin1Char('0'));
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly))
            return {};
        f.write(QByteArray::number(i) + stem.toUtf8());
        f.close();
        const QFileInfo fi(path);
        mx::SharedFile s;
        s.path = path;
        s.name = fi.fileName();
        s.size = fi.size();
        s.mtime = fi.lastModified();
        out << s;
    }
    return out;
}

// the longest time between two turns of the window's thread while it runs
struct Turns {
    QTimer timer;
    QElapsedTimer clock;
    qint64 last = 0;
    qint64 longest = 0;
    Turns()
    {
        timer.setInterval(10);
        clock.start();
        QObject::connect(&timer, &QTimer::timeout, &timer, [this] {
            const qint64 now = clock.elapsed();
            longest = qMax(longest, now - last);
            last = now;
        });
        timer.start();
    }
};

bool rowWanted(const char *name)
{
    const QByteArray only = qgetenv("MX_LISTTURNS_ONLY");
    return only.isEmpty() || only == name;
}

} // namespace

class TstBtListTurns : public QObject {
    Q_OBJECT
private slots:
    void cleanup() { mx::bt::BtPlugin::setSlowPathsForTests(0); }
    void firstListLeavesTheWindowFree();
    void unsharedWhileTheListWaitsGoesAtOnce();
    void originsWithoutAWait();
    void checkForgetsWritten();
    void stopDuringTheSessionWaitsForNothing();
    void closeNowHurriesAStopBefore();
};

// the first list after a start, every real path unknown, each question to the disk 2 ms (MX_LISTTURNS_FILES and
// MX_LISTTURNS_US change both for a measurement): the window's thread turns at least every 300 ms meanwhile, and the
// list is taken in full when the paths are known
void TstBtListTurns::firstListLeavesTheWindowFree()
{
    if (!rowWanted("firstListLeavesTheWindowFree"))
        QSKIP("another row was asked for");
    const int n = qEnvironmentVariableIsSet("MX_LISTTURNS_FILES") ? qEnvironmentVariableIntValue("MX_LISTTURNS_FILES") : 2000;
    const int us = qEnvironmentVariableIsSet("MX_LISTTURNS_US") ? qEnvironmentVariableIntValue("MX_LISTTURNS_US") : 2000;
    const QString root = freshDir(QStringLiteral("first"));
    const QList<mx::SharedFile> lib = makeFiles(root + QStringLiteral("/lib"), n);
    QCOMPARE(int(lib.size()), n);
    Node a(root + QStringLiteral("/a"));
    a.create();
    QVERIFY(a.start());
    QTest::qWait(500);
    const int asksBefore = mx::bt::BtPlugin::pathAsksOnMainForTests();
    const int appliedBefore = implOf(a)->counts().listsApplied;
    mx::bt::BtPlugin::setSlowPathsForTests(us);
    Turns turns;
    QElapsedTimer t;
    QTest::qWait(50);
    t.start();
    a.plugin->setSharedFiles(lib);
    const qint64 callMs = t.elapsed();
    const bool applied = QTest::qWaitFor([&] { return implOf(a)->counts().listsApplied > appliedBefore; },
                                         30000 + qint64(n) * us / 500);
    const qint64 doneMs = t.elapsed();
    QTest::qWait(50);
    const int asks = mx::bt::BtPlugin::pathAsksOnMainForTests() - asksBefore;
    qInfo("%d files, %d us per question to the disk: the call took %lld ms, the list was taken after %lld ms, the "
          "window's thread stood still for at most %lld ms, %d questions on it",
          n, us, static_cast<long long>(callMs), static_cast<long long>(doneMs), static_cast<long long>(turns.longest), asks);
    QVERIFY(applied);
    QVERIFY2(turns.longest < 300, qPrintable(QString::number(turns.longest)));
    QCOMPARE(asks, 0);
}


// the list waits for the disk (files whose real paths are not known yet, 20 ms each): a seeded file of the library that
// the next list leaves out stops being offered at once, not when the disk has answered; the file that stays goes on,
// and once the answers are there the latest list is the one taken (the file left out is not seeded again)
void TstBtListTurns::unsharedWhileTheListWaitsGoesAtOnce()
{
    if (!rowWanted("unsharedWhileTheListWaitsGoesAtOnce"))
        QSKIP("another row was asked for");
    const QString root = freshDir(QStringLiteral("unshare"));
    const QList<mx::SharedFile> two = makeFiles(root + QStringLiteral("/lib"), 2, QStringLiteral("Sample Season"));
    QCOMPARE(int(two.size()), 2);
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    a.plugin->setSharedFiles(two);
    QVERIFY(QTest::qWaitFor([&] { return a.seeded.size() == 2; }, 30000));
    const QString gone = a.seeded.value(QFileInfo(two.at(0).path).canonicalFilePath());
    const QString stays = a.seeded.value(QFileInfo(two.at(1).path).canonicalFilePath());
    QVERIFY(!gone.isEmpty() && !stays.isEmpty());
    QVERIFY(QTest::qWaitFor([&] { return a.snap(gone).finished && a.snap(stays).finished; }, 10000));
    QList<mx::SharedFile> later;   // files the plugin has not seen: their real paths are asked first
    for (int i = 0; i < 200; ++i) {
        mx::SharedFile f;
        f.path = root + QStringLiteral("/lib/later/Sample Show %1.bin").arg(i);
        f.name = QFileInfo(f.path).fileName();
        f.size = 1000 + i;
        later << f;
    }
    const int appliedBefore = implOf(a)->counts().listsApplied;
    mx::bt::BtPlugin::setSlowPathsForTests(20000);
    a.plugin->setSharedFiles(two + later);                    // waits for the disk (4 s)
    a.plugin->setSharedFiles(QList<mx::SharedFile>{two.at(1)} + later);   // the first file is unshared meanwhile
    QElapsedTimer t;
    t.start();
    const bool atOnce = QTest::qWaitFor([&] { return !a.be->torrents().contains(gone); }, 500);
    qInfo("the unshared file's torrent went after %lld ms; the list was taken: %d", static_cast<long long>(t.elapsed()),
          implOf(a)->counts().listsApplied - appliedBefore);
    QVERIFY2(atOnce, "the unshared file is still offered while the list waits for the disk");
    QVERIFY(a.be->torrents().contains(stays));
    QVERIFY(QTest::qWaitFor([&] { return implOf(a)->counts().listsApplied > appliedBefore; }, 30000));
    QTest::qWait(500);
    QCOMPARE(implOf(a)->counts().listsApplied - appliedBefore, 1);   // the latest list only
    QVERIFY(!a.be->torrents().contains(gone));
    QVERIFY(a.be->torrents().contains(stays));
    QCOMPARE(a.seeded.size(), 2);   // the file left out was not read again
}

// a library file seeded: its torrent, finished, and what fileOrigins says of it once the worker has told it
static QString seedOne(Node &a, const QString &root)
{
    const QList<mx::SharedFile> one = makeFiles(root + QStringLiteral("/lib"), 1, QStringLiteral("Sample Clip"));
    if (one.size() != 1) return {};
    a.plugin->setSharedFiles(one);
    if (!QTest::qWaitFor([&] { return a.seeded.size() == 1; }, 30000)) return {};
    const QString id = a.seeded.value(QFileInfo(one.at(0).path).canonicalFilePath());
    if (id.isEmpty() || !QTest::qWaitFor([&] { return a.snap(id).finished; }, 10000)) return {};
    const bool told = QTest::qWaitFor([&] {
        const mx::TorrentBackend::FileOrigins fo = a.be->fileOrigins(id);
        return fo.known && fo.written.value(0) > 0;
    }, 10000);
    return told ? id : QString();
}

// [i77-618] the window's thread asks the worker nothing and waits for it in nothing: with the worker busy for 3 s (as
// with synced writes on a busy disk), fileOrigins answers at once from what the worker told, and askForeignFiles answers
// when the worker gets to it, the event loop turning meanwhile
void TstBtListTurns::originsWithoutAWait()
{
    if (!rowWanted("originsWithoutAWait"))
        QSKIP("another row was asked for");
    const QString root = freshDir(QStringLiteral("origins"));
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedOne(a, root);
    QVERIFY2(!id.isEmpty(), "no seeded file, or nothing told of it");
    Turns turns;
    QElapsedTimer t;
    t.start();
    implOf(a)->hangWorkerForTests(3000);
    QTest::qWait(100);
    const qint64 before = t.elapsed();
    const mx::TorrentBackend::FileOrigins fo = a.be->fileOrigins(id);
    const qint64 asked = t.elapsed() - before;
    QObject ctx;
    qint64 answeredAt = -1;
    a.be->askForeignFiles(id, {0}, &ctx, [&](const QList<int> &) { answeredAt = t.elapsed(); });
    QCOMPARE(answeredAt, qint64(-1));   // not answered on the spot: the worker looks
    QVERIFY(QTest::qWaitFor([&] { return answeredAt >= 0; }, 10000));
    qInfo("worker busy for 3000 ms: fileOrigins took %lld ms (known %d, written %lld); askForeignFiles answered after %lld ms; "
          "the event loop stood still %lld ms at most", static_cast<long long>(asked), int(fo.known),
          static_cast<long long>(fo.written.value(0)), static_cast<long long>(answeredAt), static_cast<long long>(turns.longest));
    QVERIFY2(asked < 100, "fileOrigins waited for the worker");
    QVERIFY(fo.known && fo.written.value(0) > 0);
    QVERIFY2(answeredAt >= 2500, "askForeignFiles answered before the worker was free");
    QVERIFY2(turns.longest < 300, "the event loop waited for the worker");
}

// [i77-618] a check counts the pieces again: from the moment the worker starts it, what fileOrigins says is written is
// nothing (an old count is never more than a fresh one: a delete reading it keeps more, never less), until the check
// has counted them again
void TstBtListTurns::checkForgetsWritten()
{
    if (!rowWanted("checkForgetsWritten"))
        QSKIP("another row was asked for");
    const QString root = freshDir(QStringLiteral("check"));
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedOne(a, root);
    QVERIFY2(!id.isEmpty(), "no seeded file, or nothing told of it");
    a.be->recheck(id);
    implOf(a)->hangWorkerForTests(1500);   // right after it started the check
    QTest::qWait(500);
    const mx::TorrentBackend::FileOrigins during = a.be->fileOrigins(id);
    const bool again = QTest::qWaitFor([&] { return a.be->fileOrigins(id).written.value(0) > 0; }, 15000);
    qInfo("during the check: written %lld (known %d); counted again after it: %d", static_cast<long long>(during.written.value(0)),
          int(during.known), int(again));
    QCOMPARE(during.written.value(0), qint64(0));
    QVERIFY(again);
}

// [i77-618] the network stopped during the session (new connection settings, the user switches it off) and started again:
// the window's thread waits for none of it, though the worker is busy for 3 s (the resume data of every torrent, synced
// writes on a busy disk); the start follows the stop in the worker, and the torrent is there again
void TstBtListTurns::stopDuringTheSessionWaitsForNothing()
{
    if (!rowWanted("stopDuringTheSessionWaitsForNothing"))
        QSKIP("another row was asked for");
    const QString root = freshDir(QStringLiteral("stop"));
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedOne(a, root);
    QVERIFY2(!id.isEmpty(), "no seeded file, or nothing told of it");
    Turns turns;
    QElapsedTimer t;
    t.start();
    implOf(a)->hangWorkerForTests(3000);
    QTest::qWait(100);
    qint64 before = t.elapsed();
    a.plugin->stopSoon();
    const qint64 stopMs = t.elapsed() - before;
    before = t.elapsed();
    a.plugin->start();
    const qint64 startMs = t.elapsed() - before;
    const bool online = QTest::qWaitFor([&] { return a.plugin->status().state == mx::ConnState::Connected && t.elapsed() > 3200; }, 20000);
    qInfo("worker busy for 3000 ms: the stop took %lld ms, the start %lld ms; connected again: %d after %lld ms; the event loop "
          "stood still %lld ms at most", static_cast<long long>(stopMs), static_cast<long long>(startMs), int(online),
          static_cast<long long>(t.elapsed()), static_cast<long long>(turns.longest));
    // [i77c-618] a stop that waited for the worker takes its 3000 ms (less the 100 ms gone): half of it is a bound a
    // loaded machine does not reach (a process starved for 184 ms under ctest -j4 made a bound of 100 ms fail)
    QVERIFY2(stopMs < 1500, "the stop waited for the worker");
    QVERIFY2(turns.longest < 1500, "the event loop waited for the worker");
    QVERIFY(online);
    QVERIFY(QTest::qWaitFor([&] { return a.be->torrents().contains(id) && !a.snap(id).paused; }, 20000));
}
// [i77c-618] BitTorrent switched off during the session (stopSoon: its wait for the resume data, up to 2 minutes, runs
// on the worker), then the program is closed with "Close now": the close does not wait behind those 2 minutes, it
// waits 3 s as any "Close now" (here the resume data never comes)
void TstBtListTurns::closeNowHurriesAStopBefore()
{
    if (!rowWanted("closeNowHurriesAStopBefore"))
        QSKIP("another row was asked for");
    const QString root = freshDir(QStringLiteral("hurry"));
    Node a(root + QStringLiteral("/a"));
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    const QString id = seedOne(a, root);
    QVERIFY2(!id.isEmpty(), "no seeded file, or nothing told of it");
    implOf(a)->loseResumeDataForTests();
    a.plugin->stopSoon();
    QTest::qWait(1000);
    QElapsedTimer t;
    t.start();
    implOf(a)->prepareStop(true);
    a.plugin->stop();
    a.destroy();   // the program's end: the plugin goes
    qInfo("the close with \"Close now\" 1 s after a stop during the session took %lld ms", static_cast<long long>(t.elapsed()));
    QVERIFY2(t.elapsed() < 15000, "the close waited behind the stop's wait for the resume data");
}

#else
class TstBtListTurns : public QObject {
    Q_OBJECT
private slots:
    void devBuildsOnly() { QSKIP("BtPlugin::setSlowPathsForTests is in builds with MX_TEST_HOOKS only"); }
};
#endif

QTEST_GUILESS_MAIN(TstBtListTurns)
#include "tst_bt_listturns.moc"
