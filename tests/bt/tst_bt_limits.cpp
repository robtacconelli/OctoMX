// SPDX-License-Identifier: GPL-3.0-or-later
// [bw-1] libtorrent inside the core's one shared budget: a seeder on 127.0.0.1 with the core's
// CoreRateLimiter (LAN peers limited too, bandwidth/limitLan) uploads to a second session.
//   * the upload limit holds (measured as the downloader's progress);
//   * a change applies within a couple of seconds (the plugin polls budgetBps() once per second);
//   * a second, non-BitTorrent uploader in the same limiter (acquire, as eD2k / Gnutella /
//     overlay uploads do): together they stay at the limit and share it;
//   * unlimited is unlimited.
// [bw-2] two real transfers through one download budget: libtorrent (a seeder on 127.0.0.1) and the
// HTTP plugin (a local HTTP server) at once. The limit holds in every second, not only on average.
#include <QtCore/QElapsedTimer>
#include <QtCore/QMutex>
#include <QtCore/QTimer>
#include <QtNetwork/QTcpServer>
#include <QtNetwork/QTcpSocket>

#include <atomic>
#include <memory>
#include <thread>

#include "bt_test_util.h"
#include "bt_plugin_impl.h"   // [limit-617] r3 setStopHoldMsForTests()
#include "fresh_report.h"   // [flaky-1]
#include "core/rate_limiter.h"
#ifdef MX_HAVE_HTTP
#include "http_plugin.h"
#endif
#include "mx/simple_settings.h"

namespace {
// a plain HTTP/1.1 server for one file: HEAD, GET, Range, keep-alive, as fast as the socket takes it
class FileServer : public QTcpServer {
public:
    explicit FileServer(const QString &path) : m_path(path)
    {
        connect(this, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket *s = nextPendingConnection()) serve(s);
        });
    }

private:
    struct Conn { QByteArray in; std::unique_ptr<QFile> f; qint64 left = 0; };
    void serve(QTcpSocket *s)
    {
        auto c = std::make_shared<Conn>();
        auto pump = [s, c] {
            while (c->left > 0 && s->bytesToWrite() < 1024 * 1024) {
                const QByteArray b = c->f->read(qMin<qint64>(c->left, 64 * 1024));
                if (b.isEmpty()) { c->left = 0; break; }
                c->left -= b.size();
                s->write(b);
            }
        };
        connect(s, &QTcpSocket::bytesWritten, s, pump);
        connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
        connect(s, &QTcpSocket::readyRead, s, [this, s, c, pump] {
            c->in += s->readAll();
            for (;;) {
                const int end = c->in.indexOf("\r\n\r\n");
                if (end < 0 || c->left > 0) return;
                const QList<QByteArray> lines = c->in.left(end).split('\n');
                c->in.remove(0, end + 4);
                const bool head = lines.value(0).startsWith("HEAD");
                c->f = std::make_unique<QFile>(m_path);
                if (!c->f->open(QIODevice::ReadOnly)) { s->write("HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n"); continue; }
                const qint64 size = c->f->size();
                qint64 from = 0, to = size - 1;
                bool range = false;
                for (const QByteArray &l : lines)
                    if (l.trimmed().toLower().startsWith("range: bytes=")) {
                        const QList<QByteArray> p = l.trimmed().mid(13).split('-');
                        from = p.value(0).toLongLong();
                        if (!p.value(1).isEmpty()) to = qMin(size - 1, p.value(1).toLongLong());
                        range = true;
                    }
                QByteArray h = range ? "HTTP/1.1 206 Partial Content\r\n" : "HTTP/1.1 200 OK\r\n";
                h += "Accept-Ranges: bytes\r\nContent-Type: application/octet-stream\r\nContent-Length: " + QByteArray::number(to - from + 1) + "\r\n";
                if (range) h += "Content-Range: bytes " + QByteArray::number(from) + '-' + QByteArray::number(to) + '/' + QByteArray::number(size) + "\r\n";
                s->write(h + "\r\n");
                if (head) continue;
                c->f->seek(from);
                c->left = to - from + 1;
                pump();
            }
        });
    }
    QString m_path;
};
} // namespace

using namespace bttest;

class TstBtLimits : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { mx::registerMetaTypes(); }
    void seederObeysSharedUploadLimit();
    void bitTorrentPlusHttpEverySecond();   // [bw-2]
    void reportsEndOnEveryPath();           // [limit-617] r2
    void endBeforeSlowStop();               // [limit-617] r3
    void noBytesAfterTheEnd();              // [limit-617] r4
    void hungWorkerHeld();                  // [limit-617] r4
};

// [limit-617] r2 the shared upload limit holds BitTorrent's last report of its uploads until the next one, however late
// (a loaded machine): the plugin must say when its reports end, on every path where they do. Stopped (also BitTorrent
// switched off: NetworkManager::stopPlugin() stops it), its rates set by hand, the plugin gone. After a stop no more
// reports come (the paused session's stats go on); after a start again they do
namespace {
struct CountingLimiter : mx::CoreRateLimiter {
    CountingLimiter() : mx::CoreRateLimiter(nullptr) {}
    int reports = 0, ends = 0;
    void reportFlows(Dir d, mx::Net net, int flows) override
    {
        if (d == Up && net == mx::Net::BitTorrent) ++reports;
        mx::CoreRateLimiter::reportFlows(d, net, flows);
    }
    void reportEnd(Dir d, mx::Net net) override
    {
        if (d == Up && net == mx::Net::BitTorrent) ++ends;
        mx::CoreRateLimiter::reportEnd(d, net);
    }
};
}   // namespace

void TstBtLimits::reportsEndOnEveryPath()
{
    const QString root = freshDir(QStringLiteral("limits-end"));
    CountingLimiter lim;
    lim.setLimits(0, 200 * 1024);
    {
        Node a(root + QStringLiteral("/a"), /*limitLan*/ true);
        a.limiter = &lim;
        a.create();
        QVERIFY(a.start());
        QTRY_VERIFY_WITH_TIMEOUT(lim.reports >= 3, 20000);   // its reports run (every 100 ms)
        QCOMPARE(lim.ends, 0);
        a.plugin->stop();
        QCOMPARE(lim.ends, 1);   // stopped: said at once
        const int after = lim.reports;
        QTest::qWait(600);
        QCOMPARE(lim.reports, after);   // and no more reports while it is stopped
        QVERIFY(a.start());
        QTRY_VERIFY_WITH_TIMEOUT(lim.reports >= after + 3, 20000);   // started again: they run again
        QCOMPARE(lim.ends, 1);
        a.ctl->setRateLimits(0, 0);   // its rates by hand from now on
        QCOMPARE(lim.ends, 2);
        QTest::qWait(300);   // a report already on its way may still come
        const int manual = lim.reports;
        QTest::qWait(600);
        QCOMPARE(lim.reports, manual);
        a.ctl->setRateLimits(0, 1024 * 1024);   // told once
        QCOMPARE(lim.ends, 2);
    }
    {
        Node b(root + QStringLiteral("/b"), /*limitLan*/ true);
        b.limiter = &lim;
        b.create();
        QVERIFY(b.start());
        const int before = lim.reports;
        QTRY_VERIFY_WITH_TIMEOUT(lim.reports >= before + 3, 20000);
        b.destroy();   // the plugin goes away (not stopped first)
        QCOMPARE(lim.ends, 3);
    }
}

// [limit-617] r3 stop() tells the end of its reports BEFORE it saves the resume data (goOffline(): up to 2 minutes on a
// slow disk, libtorrent paused meanwhile), not after: BitTorrent's part of the limit is not held for nobody all that
// time. BitTorrent held as 4 parts that want more (fed here, as the plugin's reports would), the plugin's own reports
// left out; stop() takes 3 s (the hook); an upload of another network asks from a thread of its own meanwhile (the main
// thread waits in stop()) and has the whole limit within a second of the stop
namespace {
struct HeldLimiter : mx::CoreRateLimiter {
    HeldLimiter() : mx::CoreRateLimiter(nullptr) {}
    std::atomic<qint64> endAtMs{-1};
    QElapsedTimer clock;
    void reportFlows(Dir, mx::Net, int) override {}   // the plugin's own: left out (its session has no peers)
    void reportWaiting(Dir, mx::Net, qint64) override {}
    void reportEnd(Dir d, mx::Net net) override
    {
        if (d == Up && net == mx::Net::BitTorrent && clock.isValid()) endAtMs = clock.elapsed();
        mx::CoreRateLimiter::reportEnd(d, net);
    }
};
}   // namespace

void TstBtLimits::endBeforeSlowStop()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs MX_TEST_HOOKS");
#endif
    const QString root = freshDir(QStringLiteral("limits-slowstop"));
    HeldLimiter lim;
    const int limit = 200 * 1024;
    lim.setLimits(0, limit);
    Node a(root + QStringLiteral("/a"), /*limitLan*/ true);
    a.limiter = &lim;
    a.create();
    QVERIFY(a.start());
#ifdef MX_TEST_HOOKS
    static_cast<mx::bt::BtPlugin *>(a.plugin.get())->setStopHoldMsForTests(3000);
#endif
    // BitTorrent moves its budget with 4 peers that want more, for 1.5 s
    QElapsedTimer t;
    t.start();
    qint64 last = 0;
    while (t.elapsed() < 1500) {
        QTest::qWait(100);
        const qint64 now = t.elapsed();
        const int budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
        const qint64 n = qint64(double(budget) * double(now - last) / 1000.0);
        lim.accountTraffic(mx::RateLimiter::Up, mx::Net::BitTorrent, n, n);
        lim.mx::CoreRateLimiter::reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, 4);
        lim.mx::CoreRateLimiter::reportWaiting(mx::RateLimiter::Up, mx::Net::BitTorrent, 262144);
        last = now;
    }
    // another network's upload, from its own thread, during the stop
    std::atomic<bool> run{true};
    QList<qint64> by100(80, 0);
    lim.clock.start();
    std::thread other([&] {
        int key = 0;
        while (run) {
            const qint64 now = lim.clock.elapsed();
            const qint64 n = lim.acquireFlow(mx::RateLimiter::Up, mx::Net::Gnutella, &key, 16384);
            if (now / 100 < by100.size()) by100[int(now / 100)] += n;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    QTest::qWait(500);   // it gets its part beside BitTorrent's 4
    const qint64 stopAt = lim.clock.elapsed();
    a.plugin->stop();
    const qint64 stopEnd = lim.clock.elapsed();
    run = false;
    other.join();
    auto kbs = [&](qint64 fromMs, qint64 toMs) {
        qint64 n = 0;
        for (qint64 i = fromMs / 100; i < toMs / 100 && i < by100.size(); ++i) n += by100[int(i)];
        return double(n) / (double(toMs - fromMs) / 1000.0) / 1024;
    };
    qInfo("SLOWSTOP stop() took %lld ms, its end told after %lld ms; the other upload KiB/s: before %.1f, from 1 s after the stop to its end %.1f of %d",
          stopEnd - stopAt, lim.endAtMs.load() - stopAt, kbs(0, stopAt), kbs(stopAt + 1000, stopEnd), limit / 1024);
    QVERIFY2(stopEnd - stopAt >= 2500, "the hook did not hold stop()");
    QVERIFY2(lim.endAtMs >= 0 && lim.endAtMs - stopAt <= 1000, "the end of BitTorrent's reports came late in stop()");
    QVERIFY2(kbs(stopAt + 1000, stopEnd) >= 0.9 * limit / 1024, "BitTorrent's part was held for nobody while stop() saved the resume data");
}

// [limit-617] r4 a seeder (a) with the core's limiter uploading to a downloader (b) on 127.0.0.1: the torrent's id
namespace {   // used by the rows that need MX_TEST_HOOKS
[[maybe_unused]] QString seedTo(Node &a, Node &b, const QString &root, qint64 size)
{
    const QString src = root + QStringLiteral("/share/octomx-limits-r4.bin");
    makeFile(src, size, 11);
    QString err;
    if (!a.be->seedLocalFile(src, &err) || !QTest::qWaitFor([&] { return !a.seeded.isEmpty(); }, 60000)) return {};
    const QString id = a.seeded.begin().value();
    if (!QTest::qWaitFor([&] { return a.snap(id).state == mx::TransferState::Seeding; }, 20000)) return {};
    if (b.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1&dn=x").arg(id), {}, root + QStringLiteral("/b-dl"), false, {}, &err) != id) return {};
    b.ctl->addPeer(id, a.endpoint());
    if (!QTest::qWaitFor([&] { return b.metadata.contains(id); }, 20000)) return {};
    b.be->resumeTorrent(id);
    b.ctl->addPeer(id, a.endpoint());
    if (!QTest::qWaitFor([&] { return b.snap(id).totalDone > 0; }, 20000)) return {};
    return id;
}
[[maybe_unused]] mx::bt::BtPlugin *btOf(Node &n) { return static_cast<mx::bt::BtPlugin *>(n.plugin.get()); }
}   // namespace

// [limit-617] r4 stop() pauses libtorrent BEFORE it tells the upload limit that its reports end: no byte of a peer goes
// out after the end is told (told first, libtorrent sent outside the limit until the worker got to its pause: here
// the 3 s of the hook). A real transfer at 300 KiB/s; from the moment the end is told, a thread of the test reads what
// the downloader's libtorrent has received from the seeder, until the connection is gone
namespace {
struct EndWatchLimiter : mx::CoreRateLimiter {
    EndWatchLimiter() : mx::CoreRateLimiter(nullptr) {}
    std::function<void()> onEnd;
    void reportEnd(Dir d, mx::Net net) override
    {
        if (d == Up && net == mx::Net::BitTorrent && onEnd) std::exchange(onEnd, nullptr)();
        mx::CoreRateLimiter::reportEnd(d, net);
    }
};
}   // namespace

void TstBtLimits::noBytesAfterTheEnd()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs MX_TEST_HOOKS");
#else
    const QString root = freshDir(QStringLiteral("limits-afterend"));
    EndWatchLimiter lim;
    const int limit = 300 * 1024;
    lim.setLimits(0, limit);
    Node a(root + QStringLiteral("/a"), /*limitLan*/ true), b(root + QStringLiteral("/b"), /*limitLan*/ true);
    a.limiter = &lim;
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    const QString id = seedTo(a, b, root, 32 * 1024 * 1024);
    QVERIFY(!id.isEmpty());
    QTest::qWait(3000);   // it moves at the limit
    btOf(a)->setStopHoldMsForTests(3000);
    const QString seeder = a.endpoint();
    auto fromSeeder = [&]() -> qint64 {   // b's libtorrent: what came from a so far on its connection (-1: none)
        for (const auto &p : btOf(b)->peerBytesForTests(id))
            if (p.remote == seeder) return p.received;
        return -1;
    };
    std::atomic<qint64> atEnd{-2}, last{-1};
    std::atomic<bool> watching{false};
    std::thread watch;
    lim.onEnd = [&] {   // the main thread, in stop()
        atEnd = fromSeeder();
        last = atEnd.load();
        watching = true;
        watch = std::thread([&] {   // b lives longer than this thread (joined below)
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < 6000) {
                const qint64 n = fromSeeder();
                if (n < 0) break;   // the connection is gone
                last = n;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
    };
    QElapsedTimer t;
    t.start();
    a.plugin->stop();
    const qint64 stopMs = t.elapsed();
    if (watch.joinable()) watch.join();
    QVERIFY2(watching, "the end of BitTorrent's reports was not told in stop()");
    const qint64 after = atEnd < 0 ? 0 : last - atEnd;
    qInfo("AFTEREND stop() took %lld ms; the downloader had %lld KiB from the seeder when the end was told, %lld bytes more after it",
          stopMs, qMax<qint64>(0, atEnd.load()) / 1024, after);
    QVERIFY2(stopMs >= 2500, "the hook did not hold stop()");
    QVERIFY2(after <= 64 * 1024, qPrintable(QStringLiteral("libtorrent sent %1 bytes after the end of its reports was told").arg(after)));
#endif
}

// [limit-617] r4 BitTorrent's worker hangs (16 s here, the hook) while libtorrent's own threads go on sending what they
// were last handed: after kWorkerLostMs (10 s) the plugin sets libtorrent's upload limit from the main thread to a
// twentieth of the limit, and once the worker answers again its budget is applied again. The seeder's own counter of
// the peer (its libtorrent, asked from the main thread) at 400 KiB/s, BitTorrent alone
void TstBtLimits::hungWorkerHeld()
{
#ifndef MX_TEST_HOOKS
    QSKIP("needs MX_TEST_HOOKS");
#else
    const QString root = freshDir(QStringLiteral("limits-hung"));
    mx::CoreRateLimiter lim(nullptr);
    QTimer tick;
    tick.setInterval(1000);
    connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
    tick.start();
    const int limit = 400 * 1024;
    lim.setLimits(0, limit);
    Node a(root + QStringLiteral("/a"), /*limitLan*/ true), b(root + QStringLiteral("/b"), /*limitLan*/ true);
    a.limiter = &lim;
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    const QString id = seedTo(a, b, root, 32 * 1024 * 1024);
    QVERIFY(!id.isEmpty());
    QTest::qWait(3000);
    auto sent = [&] {
        qint64 n = 0;
        for (const auto &p : btOf(a)->peerBytesForTests(id)) n += p.sent;
        return n;
    };
    constexpr int kHangMs = 16000, kEndMs = 24000;
    // [mac-617] each sample with its own time from the hang (before: its place times 250 ms; a loaded Mac took about
    // 286 ms a sample, and the times of the place drifted seconds into the next phase)
    QList<QPair<qint64, qint64>> at;   // (ms from the hang, bytes sent), about every 250 ms
    QElapsedTimer t;
    t.start();
    btOf(a)->hangWorkerForTests(kHangMs);
    while (t.elapsed() < kEndMs) {
        const qint64 ms = t.elapsed();
        at << qMakePair(ms, sent());
        QTest::qWait(250);
    }
    auto kbs = [&](int fromMs, int toMs) {   // between the first sample at or after fromMs and the last at or before toMs
        int i = 0, j = int(at.size()) - 1;
        while (i < at.size() && at[i].first < fromMs) ++i;
        while (j >= 0 && at[j].first > toMs) --j;
        return j > i ? double(at[j].second - at[i].second) * 1000 / double(at[j].first - at[i].first) / 1024 : 0.0;
    };
    QStringList secs;
    for (int s2 = 0; s2 + 1 < kEndMs / 1000; ++s2) secs << QString::number(kbs(s2 * 1000, s2 * 1000 + 1000), 'f', 0);
    const double hung = kbs(2000, 9500), held = kbs(11500, 15500), back = kbs(kHangMs + 2500, kEndMs - 500);
    qInfo("HUNG the seeder's KiB/s by second from the hang: %s; hung %.0f, held %.0f (a twentieth of the limit: %d), back %.0f", qPrintable(secs.join(QLatin1Char(' '))),
          hung, held, limit / 20 / 1024, back);
    QVERIFY2(hung >= 0.6 * limit / 1024, "libtorrent did not go on sending while its worker hung (the row measures nothing)");
    QVERIFY2(held <= 2.0 * limit / 20 / 1024 + 8, "libtorrent was not held while its worker hung");
    QVERIFY2(back >= 0.6 * limit / 1024, "libtorrent did not get its budget again once its worker answered");
#endif
}

void TstBtLimits::seederObeysSharedUploadLimit()
{
    const QString root = freshDir(QStringLiteral("limits"));
    const QString src = root + QStringLiteral("/share/octomx-bw1-48M.bin");
    makeFile(src, 48 * 1024 * 1024, 7);

    mx::CoreRateLimiter limiter(nullptr);
    QTimer tick;                       // the BandwidthService's 1 Hz tick
    tick.setInterval(1000);
    connect(&tick, &QTimer::timeout, &limiter, &mx::CoreRateLimiter::tick);
    tick.start();
    const int limit = 300 * 1024;
    limiter.setLimits(0, limit);

    Node a(root + QStringLiteral("/a"), /*limitLan*/ true), b(root + QStringLiteral("/b"), /*limitLan*/ true);
    a.limiter = &limiter;
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    QString err;
    QVERIFY2(a.be->seedLocalFile(src, &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return !a.seeded.isEmpty(); }, 60000));
    const QString id = a.seeded.begin().value();
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).state == mx::TransferState::Seeding; }, 20000));

    const QString dl = root + QStringLiteral("/b-dl");
    QCOMPARE(b.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1&dn=x").arg(id), {}, dl, false, {}, &err), id);
    b.ctl->addPeer(id, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.metadata.contains(id); }, 20000));
    b.be->resumeTorrent(id);
    b.ctl->addPeer(id, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.snap(id).totalDone > 0; }, 20000));

    // the downloader's progress over `ms` = the seeder's upload rate. [flaky-1] Read from the downloader's snapshot as it
    // is at both ends (fresh_report.h): on a busy machine the snapshot at the end was seconds old, and the rate after a
    // change to 600 KB/s came out at 350 KB/s, unlimited at 0
    qint64 other = 0, otherAtStart = 0, otherAtEnd = 0, windowMs = 1;   // another network's upload (below), over the same window
    auto rate = [&](int ms) {
        QTest::qWait(1000);   // let a change settle (budget polled once per second)
        if (!freshreport::reported(b)) return -1.0;
        const qint64 d0 = b.snap(id).totalDone;
        otherAtStart = other;
        QElapsedTimer t;
        t.start();
        QTest::qWait(ms);
        if (!freshreport::reported(b)) return -1.0;
        otherAtEnd = other;
        windowMs = qMax<qint64>(1, t.elapsed());
        return double(b.snap(id).totalDone - d0) * 1000.0 / double(windowMs);
    };
    // 16 s: the downloader's progress moves in whole pieces, over 8 s one piece more or less was a
    // fifth of the expected amount and the check sat on its own edge
    const double r1 = rate(16000);
    qInfo("BitTorrent upload, limit %d B/s: %.0f B/s", limit, r1);
    QVERIFY2(r1 > limit * 0.8 && r1 < limit * 1.15, qPrintable(QString::number(r1)));

    // a change applies while it runs
    limiter.setLimits(0, 2 * limit);
    QTest::qWait(1000);
    const double r2 = rate(10000);
    qInfo("BitTorrent upload after a change to %d B/s: %.0f B/s", 2 * limit, r2);
    QVERIFY2(r2 > 2 * limit * 0.8 && r2 < 2 * limit * 1.15, qPrintable(QString::number(r2)));

    // another network uploads through the same budget (greedy, like an eD2k upload): the total
    // stays at the limit and BitTorrent keeps about half of it
    limiter.setLimits(0, limit);
    QTimer otherUp;
    otherUp.setInterval(10);
    connect(&otherUp, &QTimer::timeout, this, [&] {
        const qint64 n = limiter.acquire(mx::RateLimiter::Up, 16 * 1024);
        if (n > 0) {
            limiter.accountTraffic(mx::RateLimiter::Up, mx::Net::ED2K, n, n);
            other += n;
        }
    });
    otherUp.start();
    QTest::qWait(6000);   // libtorrent gives way: a fifth of the limit per second, down to half
    const double bt = rate(8000);
    const double ed = double(otherAtEnd - otherAtStart) * 1000.0 / double(windowMs);
    otherUp.stop();
    qInfo("shared upload budget %d B/s: BitTorrent %.0f B/s + other network %.0f B/s = %.0f B/s", limit, bt, ed, bt + ed);
    QVERIFY2(bt + ed < limit * 1.15 && bt + ed > limit * 0.8, qPrintable(QStringLiteral("%1 + %2").arg(bt).arg(ed)));
    QVERIFY2(bt > limit * 0.35 && ed > limit * 0.25, qPrintable(QStringLiteral("%1 + %2").arg(bt).arg(ed)));

    // unlimited
    limiter.setLimits(0, 0);
    const double r3 = rate(3000);
    qInfo("BitTorrent upload unlimited: %.0f B/s", r3);
    // [small-611] the 48 MB can arrive within the window: all of it here counts as done, also while the snapshot does
    // not say "finished" yet (libtorrent says it a moment after the last piece)
    const mx::TorrentSnapshot end = b.snap(id);
    QVERIFY2(r3 > 8 * limit || end.finished || (end.totalSize > 0 && end.totalDone == end.totalSize),
             qPrintable(QStringLiteral("%1 B/s, %2 of %3 bytes").arg(r3).arg(end.totalDone).arg(end.totalSize)));
}

// [bw-2] A leecher with the core's limiter downloads a torrent from a local seeder while the real
// HTTP plugin, in the same limiter, fetches another file from a local HTTP server (both sources could
// deliver many times the limit). Measured from the limiter's own totals every 100 ms (libtorrent's
// counters arrive every 100 ms, so there are no piece-sized steps in it): the total of EVERY one-
// second window (in 100 ms steps) stays near the limit, and both networks get a fair part.
void TstBtLimits::bitTorrentPlusHttpEverySecond()
{
#ifndef MX_HAVE_HTTP
    QSKIP("built without the HTTP plugin");
#else
    const QString root = freshDir(QStringLiteral("limits-mix"));
    const QString src = root + QStringLiteral("/share/octomx-bw2-bt-64M.bin");
    const QString web = root + QStringLiteral("/web/octomx-bw2-http-64M.bin");
    makeFile(src, 64 * 1024 * 1024, 11);
    makeFile(web, 64 * 1024 * 1024, 12);

    mx::CoreRateLimiter limiter(nullptr);
    limiter.setLimitLan(true);           // 127.0.0.1 is limited like the internet
    const int limit = 400 * 1024;
    limiter.setLimits(limit, 0);

    Node a(root + QStringLiteral("/a")), b(root + QStringLiteral("/b"), /*limitLan*/ true);
    b.limiter = &limiter;
    a.create();
    b.create();
    QVERIFY(a.start());
    QVERIFY(b.start());
    QString err;
    QVERIFY2(a.be->seedLocalFile(src, &err), qPrintable(err));
    QVERIFY(QTest::qWaitFor([&] { return !a.seeded.isEmpty(); }, 60000));
    const QString id = a.seeded.begin().value();
    QVERIFY(QTest::qWaitFor([&] { return a.snap(id).state == mx::TransferState::Seeding; }, 20000));

    FileServer server(web);
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    mx::SimpleSettings hs;
    std::unique_ptr<mx::NetworkPlugin> http(mx::createHttpPlugin());
    mx::PluginContext hctx;
    hctx.settings = &hs;
    hctx.limiter = &limiter;
    hctx.profileDir = root + QStringLiteral("/http");
    hctx.dataDir = hctx.profileDir;
    http->init(hctx);
    http->start();
    mx::SearchSource ss;
    ss.net = mx::Net::Http;
    ss.uri = QStringLiteral("http://127.0.0.1:%1/octomx-bw2-http-64M.bin").arg(server.serverPort());
    const qint64 webSize = QFileInfo(web).size();
    QPointer<mx::RangeSource> rs = http->openSource(QStringLiteral("mix"), {}, webSize, ss);
    QVERIFY(rs);
    qint64 next = 0, httpBytes = 0;
    int pending = 0;
    auto feed = [&] {   // what the engine does: ranges of the preferred size, as many as allowed
        while (rs && rs->state() != mx::RangeSource::Failed && rs->state() != mx::RangeSource::Closed
               && (rs->state() == mx::RangeSource::Ready || rs->state() == mx::RangeSource::Busy)
               && pending < rs->maxPendingRequests() && next < webSize) {
            const qint64 len = qMin(rs->preferredRequestSize(), webSize - next);
            ++pending;
            rs->request(next, len);
            next += len;
        }
    };
    connect(rs, &mx::RangeSource::data, this, [&](qint64, const QByteArray &d) { httpBytes += d.size(); });
    connect(rs, &mx::RangeSource::requestFinished, this, [&](qint64, qint64, bool, const QString &) { --pending; feed(); });
    connect(rs, &mx::RangeSource::stateChanged, this, [&] { feed(); });

    const QString dl = root + QStringLiteral("/b-dl");
    QCOMPARE(b.be->addTorrent(QStringLiteral("magnet:?xt=urn:btih:%1&dn=x").arg(id), {}, dl, false, {}, &err), id);
    b.ctl->addPeer(id, a.endpoint());
    QVERIFY(QTest::qWaitFor([&] { return b.metadata.contains(id); }, 20000));
    b.be->resumeTorrent(id);
    b.ctl->addPeer(id, a.endpoint());
    rs->open();
    QVERIFY(QTest::qWaitFor([&] { return b.snap(id).totalDone > 0 && httpBytes > 0; }, 30000));
    QTest::qWait(6000);   // both running, shares settled, libtorrent's peer out of its slow start

    // the limiter's totals every 100 ms for 14 s
    QList<qint64> all, bt, ht, at;
    QElapsedTimer t;
    t.start();
    for (int i = 0; i <= 140; ++i) {
        at << t.elapsed();
        all << limiter.total(mx::RateLimiter::Down);
        bt << limiter.total(mx::RateLimiter::Down, mx::Net::BitTorrent);
        ht << limiter.total(mx::RateLimiter::Down, mx::Net::Http);
        if (i % 10 == 0 && i > 0)
            qInfo("  %2d s: BitTorrent %4lld KiB/s, HTTP %4lld KiB/s, BitTorrent budget %4d KiB/s, share HTTP %4d KiB/s", i / 10,
                  (bt[i] - bt[i - 10]) / 1024, (ht[i] - ht[i - 10]) / 1024, limiter.budgetBps(mx::RateLimiter::Down, mx::Net::BitTorrent) / 1024,
                  limiter.shareBps(mx::RateLimiter::Down, mx::Net::Http) / 1024);
        QTest::qWait(int(qMax<qint64>(1, (i + 1) * 100 - t.elapsed())));
    }
    const double secs = t.elapsed() / 1000.0;
    // every one-second window, in 100 ms steps. [flaky-1] Its length as the clock says: on a busy machine a sample
    // came late (the test program did not run for a moment), ten steps were 1.3 s and more, and a window with the
    // bytes of 1.3 s counted as one second was 130 % of the limit
    QList<double> win;
    qint64 longestStep = 0;
    for (int i = 0; i + 1 < at.size(); ++i) longestStep = qMax(longestStep, at[i + 1] - at[i]);
    for (int i = 0; i + 10 < all.size(); ++i) {
        int j = i + 10;
        while (j > i + 1 && at[j - 1] - at[i] >= 1000) --j;   // the shortest window of at least one second
        win << double(all[j] - all[i]) * 1000.0 / double(at[j] - at[i]) / limit;
    }
    std::sort(win.begin(), win.end());
    const double mean = double(all.last() - all.first()) / secs / limit;
    const double p90 = win[int(win.size() * 0.9)], top = win.last(), mn = win.first();
    const double btShare = double(bt.last() - bt.first()) / secs / limit, httpShare = double(ht.last() - ht.first()) / secs / limit;
    const QString msg = QStringLiteral("limit %1 KiB/s: mean %2 %, one-second windows min %3 % p90 %4 % max %5 %; BitTorrent %6 %, HTTP %7 %; "
                                       "longest step between two samples %8 ms")
                            .arg(limit / 1024).arg(mean * 100, 0, 'f', 1).arg(mn * 100, 0, 'f', 1).arg(p90 * 100, 0, 'f', 1)
                            .arg(top * 100, 0, 'f', 1).arg(btShare * 100, 0, 'f', 1).arg(httpShare * 100, 0, 'f', 1).arg(longestStep);
    qInfo("BitTorrent + HTTP through one budget, %s", qPrintable(msg));
    QVERIFY2(mean > 0.9 && mean < 1.05, qPrintable(msg));
    QVERIFY2(p90 < 1.12 && top < 1.25, qPrintable(msg));   // before bw-2: max about 2.1 (a comb)
    QVERIFY2(btShare > 0.3 && httpShare > 0.3, qPrintable(msg));
    if (rs) rs->close();
    http->stop();
#endif
}

QTEST_MAIN(TstBtLimits)
#include "tst_bt_limits.moc"
