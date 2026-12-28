// SPDX-License-Identifier: GPL-3.0-or-later
#include <QtTest/QtTest>
#include <QtTest/QSignalSpy>

#include "core/bandwidth.h"
#include "core/database.h"
#include "core/rate_limiter.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QScopeGuard>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtNetwork/QHostAddress>

#include <thread>
#include <utility>
#include <vector>

using namespace mx;

class TestRateLimiter : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { registerMetaTypes(); }

    void unlimited()
    {
        CoreRateLimiter l(nullptr);
        QCOMPARE(l.limitBps(RateLimiter::Down), 0);
        QCOMPARE(l.acquire(RateLimiter::Down, 1 << 30), qint64(1) << 30);
        QCOMPARE(l.acquire(RateLimiter::Up, 0), qint64(0));
        QCOMPARE(l.budgetBps(RateLimiter::Down, Net::BitTorrent), 0);
    }

    void tokenBucket()
    {
        CoreRateLimiter l(nullptr);
        l.setLimits(100000, 50000);   // 100 kB/s down
        QCOMPARE(l.limitBps(RateLimiter::Down), 100000);
        // the bucket starts empty and holds at most 100 ms of the limit ([bw-2], was one second):
        // after ~200 ms about 10 kB are available
        QTest::qWait(200);
        const qint64 got = l.acquire(RateLimiter::Down, 1000000);
        QVERIFY2(got > 5000 && got <= 10500, qPrintable(QString::number(got)));
        QCOMPARE(l.acquire(RateLimiter::Down, 1000000) < 2000, true);   // drained
        // sustained rate over ~1 s stays near the limit
        QElapsedTimer t;
        t.start();
        qint64 total = 0;
        while (t.elapsed() < 1000) {
            total += l.acquire(RateLimiter::Down, 4096);
            QThread::msleep(5);
        }
        QVERIFY2(total > 70000 && total < 130000, qPrintable(QString::number(total)));
        // burst is capped at a tenth of a second worth
        QTest::qWait(1500);
        const qint64 burst = l.acquire(RateLimiter::Down, 10000000);
        QVERIFY2(burst <= 10500, qPrintable(QString::number(burst)));
    }

    // [bw-2] the refill is smooth: a greedy consumer that asks every few ms gets the limit in every
    // 100 ms (not a second's worth at once and then nothing), and after a pause no more than 100 ms
    // of it at once
    void smoothRefill()
    {
        CoreRateLimiter l(nullptr);
        const int limit = 200000;
        l.setLimits(limit, 0);
        QTest::qWait(150);
        QElapsedTimer t;
        t.start();
        QList<qint64> slices;   // bytes per 100 ms
        qint64 cur = 0, sliceEnd = 100, total = 0;
        while (t.elapsed() < 3000) {
            const qint64 n = l.acquireFor(RateLimiter::Down, Net::Http, 64 * 1024);
            cur += n;
            total += n;
            if (t.elapsed() >= sliceEnd) {
                slices << cur;
                cur = 0;
                sliceEnd += 100;
            }
            QThread::msleep(3);
        }
        qint64 lo = 1 << 30, hi = 0;
        for (int i = 1; i < slices.size(); ++i) {   // the first holds the full bucket
            lo = qMin(lo, slices[i]);
            hi = qMax(hi, slices[i]);
        }
        const QString msg = QStringLiteral("100 ms slices %1 to %2 B, %3 B/s").arg(lo).arg(hi).arg(total / 3.0);
        qInfo("smooth refill, limit %d B/s: %s", limit, qPrintable(msg));
        QVERIFY2(lo >= limit / 10 * 0.6 && hi <= limit / 10 * 1.5, qPrintable(msg));
        QVERIFY2(total / 3.0 > limit * 0.9 && total / 3.0 < limit * 1.1, qPrintable(msg));
        QTest::qWait(1000);   // a pause: at most 100 ms of the limit comes at once
        const qint64 burst = l.acquireFor(RateLimiter::Down, Net::Http, 1 << 20);
        QVERIFY2(burst <= limit / 10 + 500, qPrintable(QString::number(burst)));
    }

    // [bw-2] fairness: BitTorrent (libtorrent follows budgetBps(), polled every 200 ms like the plugin,
    // its traffic accounted every 100 ms), then HTTP joins, then eD2k, then HTTP leaves. Each network
    // that wants more gets an equal share within about a second, the total stays at the limit in
    // every second, and the one that leaves gives its share back.
    void fairnessJoinLeave()
    {
        CoreRateLimiter l(nullptr);
        const int limit = 300 * 1024;
        l.setLimits(limit, 0);
        QElapsedTimer t;
        t.start();
        qint64 lastBt = 0, lastPoll = 0;
        int btBudget = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
        // per 100 ms slice: bytes of each network
        struct Slice { qint64 bt = 0, http = 0, ed2k = 0; };
        QList<Slice> slices;
        Slice cur;
        qint64 sliceEnd = 100;
        qint64 httpFirstFair = -1;
        while (t.elapsed() < 12000) {
            const qint64 now = t.elapsed();
            const bool http = now >= 2000 && now < 9000, ed2k = now >= 5000;
            if (now - lastBt >= 100) {   // libtorrent: its budget, evenly, reported every 100 ms
                const qint64 bytes = qint64(btBudget) * (now - lastBt) / 1000;
                l.accountTraffic(RateLimiter::Down, Net::BitTorrent, bytes, bytes);
                cur.bt += bytes;
                lastBt = now;
            }
            if (now - lastPoll >= 200) {
                btBudget = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
                lastPoll = now;
            }
            // the greedy ones, in turns (who asks first changes)
            for (int k = 0; k < 2; ++k) {
                const bool first = ((now / 7) % 2) == k;
                if (first && http) {
                    const qint64 n = l.acquireFor(RateLimiter::Down, Net::Http, 32 * 1024);
                    if (n > 0) l.accountTraffic(RateLimiter::Down, Net::Http, n, n);
                    cur.http += n;
                }
                if (!first && ed2k) {
                    const qint64 n = l.acquireFor(RateLimiter::Down, Net::ED2K, 32 * 1024);
                    if (n > 0) l.accountTraffic(RateLimiter::Down, Net::ED2K, n, n);
                    cur.ed2k += n;
                }
            }
            if (now >= sliceEnd) {
                slices << cur;
                cur = Slice();
                sliceEnd += 100;
            }
            QThread::msleep(2);
        }
        auto rate = [&](qint64 Slice::*f, int fromMs, int toMs) {
            qint64 sum = 0;
            for (int i = fromMs / 100; i < toMs / 100 && i < slices.size(); ++i) sum += slices[i].*f;
            return double(sum) * 1000.0 / (toMs - fromMs);
        };
        // when HTTP first had 80 % of its fair half over a second
        for (int ms = 2000; ms + 1000 <= 5000 && httpFirstFair < 0; ms += 100)
            if (rate(&Slice::http, ms, ms + 1000) >= limit * 0.5 * 0.8) httpFirstFair = ms + 1000 - 2000;
        // the total of every one-second window (in 100 ms steps) after the first second
        double worst = 0;
        int worstMs = 0;
        for (int ms = 1000; ms + 1000 <= 12000; ms += 100) {
            const double tot = rate(&Slice::bt, ms, ms + 1000) + rate(&Slice::http, ms, ms + 1000) + rate(&Slice::ed2k, ms, ms + 1000);
            if (tot > worst) { worst = tot; worstMs = ms; }
        }
        const double btA = rate(&Slice::bt, 1000, 2000);
        const double btB = rate(&Slice::bt, 3500, 5000), httpB = rate(&Slice::http, 3500, 5000);
        const double btC = rate(&Slice::bt, 6500, 9000), httpC = rate(&Slice::http, 6500, 9000), edC = rate(&Slice::ed2k, 6500, 9000);
        const double btD = rate(&Slice::bt, 10500, 12000), edD = rate(&Slice::ed2k, 10500, 12000);
        const QString msg = QStringLiteral("alone bt %1 | +http bt %2 http %3 (fair after %4 ms) | +ed2k bt %5 http %6 ed2k %7 | -http bt %8 ed2k %9 | worst 1 s total %10 at %11 ms (KiB/s)")
                                .arg(btA / 1024, 0, 'f', 0).arg(btB / 1024, 0, 'f', 0).arg(httpB / 1024, 0, 'f', 0).arg(httpFirstFair)
                                .arg(btC / 1024, 0, 'f', 0).arg(httpC / 1024, 0, 'f', 0).arg(edC / 1024, 0, 'f', 0)
                                .arg(btD / 1024, 0, 'f', 0).arg(edD / 1024, 0, 'f', 0).arg(worst / 1024, 0, 'f', 0).arg(worstMs);
        qInfo("fairness, limit 300 KiB/s: %s", qPrintable(msg));
        QStringList around;   // the worst second, slice by slice (KiB per 100 ms: bt/http/ed2k)
        for (int i = worstMs / 100; i < worstMs / 100 + 10 && i < slices.size(); ++i)
            around << QStringLiteral("%1/%2/%3").arg(slices[i].bt / 1024).arg(slices[i].http / 1024).arg(slices[i].ed2k / 1024);
        qInfo("worst second: %s", qPrintable(around.join(QLatin1Char(' '))));
        QVERIFY2(btA > limit * 0.9, qPrintable(msg));                                   // alone: all of it
        QVERIFY2(httpFirstFair >= 0 && httpFirstFair <= 1500, qPrintable(msg));         // a joiner: its share within 1.5 s
        auto near = [](double v, double want) { return v > want * 0.75 && v < want * 1.25; };
        QVERIFY2(near(btB, limit / 2.0) && near(httpB, limit / 2.0), qPrintable(msg));
        QVERIFY2(near(btC, limit / 3.0) && near(httpC, limit / 3.0) && near(edC, limit / 3.0), qPrintable(msg));
        QVERIFY2(near(btD, limit / 2.0) && near(edD, limit / 2.0), qPrintable(msg));     // HTTP's share given back
        QVERIFY2(btC + httpC + edC > limit * 0.95, qPrintable(msg));                    // nothing lost
        // every second, joins and leaves included: the limit plus at most one bucket (100 ms of it,
        // tokens nobody took while a network left) and the reporting step of libtorrent; the rest of
        // the margin is for timers that run late when the machine is busy (seen: 112.7 % in a
        // parallel test run, 103 to 108 % alone)
        QVERIFY2(worst < limit * 1.15, qPrintable(msg));
    }

    void threadSafeAccounting()
    {
        CoreRateLimiter l(nullptr);
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t)
            threads.emplace_back([&l, t] {
                for (int i = 0; i < 10000; ++i) {
                    l.account(RateLimiter::Down, t % 2 ? Net::ED2K : Net::Gnutella, 10);
                    l.acquire(RateLimiter::Up, 5);
                }
            });
        for (auto &th : threads) th.join();
        QCOMPARE(l.total(RateLimiter::Down), qint64(8 * 10000 * 10));
        QCOMPARE(l.total(RateLimiter::Down, Net::ED2K), qint64(4 * 10000 * 10));
        QCOMPARE(l.total(RateLimiter::Up), qint64(0));
    }

    // [bw-2] libtorrent's budget follows the others every 100 ms: all of the limit while nobody else
    // moves, what a satisfied network leaves, a newcomer's half while another one wants more
    void budgetForLibtorrent()
    {
        CoreRateLimiter l(nullptr);
        l.setLimits(100000, 0);
        QCOMPARE(l.budgetBps(RateLimiter::Down, Net::BitTorrent), 100000);
        QCOMPARE(l.budgetBps(RateLimiter::Down, Net::ED2K), 100000);
        auto run = [&l](int ms, qint64 ask) {   // eD2k asks for `ask` bytes every 10 ms
            QElapsedTimer t;
            t.start();
            qint64 next = 0;
            while (t.elapsed() < ms) {
                const qint64 n = l.acquireFor(RateLimiter::Down, Net::ED2K, ask);
                if (n > 0) l.accountTraffic(RateLimiter::Down, Net::ED2K, n, n);
                // [mac-1] every 10 ms on average: a plain msleep(10) lasts longer on macOS (timer slack)
                next += 10;
                const qint64 wait = next - t.elapsed();
                if (wait > 0) QThread::msleep(quint64(wait));
            }
        };
        run(1500, 300);   // satisfied at ~30 kB/s: libtorrent gets what it leaves (minus a margin)
        const int b1 = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
        QVERIFY2(b1 >= 55000 && b1 <= 70000, qPrintable(QString::number(b1)));
        run(1500, 64 * 1024);   // greedy: it wants more than it gets, libtorrent (idle) keeps half
        const int b2 = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
        QVERIFY2(b2 >= 45000 && b2 <= 55000, qPrintable(QString::number(b2)));
        QTest::qWait(1500);   // nothing moves any more: (nearly) all of it again
        // [mac-1] the limiter's 1 s tick may land a little later on a busy CI Mac: up to one more second
        QTRY_VERIFY2_WITH_TIMEOUT(l.budgetBps(RateLimiter::Down, Net::BitTorrent) >= 90000,
                                  qPrintable(QString::number(l.budgetBps(RateLimiter::Down, Net::BitTorrent))), 1000);
        QTest::qWait(1000);
        QCOMPARE(l.budgetBps(RateLimiter::Down, Net::BitTorrent), 100000);
        QCOMPARE(l.shareBps(RateLimiter::Down, Net::ED2K), 0);
    }

    void settingsAndSchedule()
    {
        SimpleSettings s;
        CoreRateLimiter l(&s);
        QSignalSpy spy(&l, &CoreRateLimiter::limitsChanged);
        s.setValue(keys::bandwidth::DownLimitKBs, 50);
        QCOMPARE(l.limitBps(RateLimiter::Down), 50 * 1024);
        s.setValue(keys::bandwidth::UpLimitKBs, 10);
        QCOMPARE(l.limitBps(RateLimiter::Up), 10 * 1024);
        QVERIFY(spy.count() >= 2);

        // schedule window logic (Mon=1 ... Sun=7 / mask bit 0 ... 6)
        const QString a = QStringLiteral("08:00"), b = QStringLiteral("18:00");
        QVERIFY(CoreRateLimiter::scheduleActive(QTime(9, 0), 1, a, b, 31));
        QVERIFY(!CoreRateLimiter::scheduleActive(QTime(19, 0), 1, a, b, 31));
        QVERIFY(!CoreRateLimiter::scheduleActive(QTime(9, 0), 6, a, b, 31));     // Saturday not in Mon-Fri
        // overnight 22:00-06:00 on Fridays only: Friday 23:00 yes, Saturday 03:00 yes (started Friday)
        QVERIFY(CoreRateLimiter::scheduleActive(QTime(23, 0), 5, QStringLiteral("22:00"), QStringLiteral("06:00"), 16));
        QVERIFY(CoreRateLimiter::scheduleActive(QTime(3, 0), 6, QStringLiteral("22:00"), QStringLiteral("06:00"), 16));
        QVERIFY(!CoreRateLimiter::scheduleActive(QTime(3, 0), 5, QStringLiteral("22:00"), QStringLiteral("06:00"), 16));
        QVERIFY(!CoreRateLimiter::scheduleActive(QTime(3, 0), 5, QStringLiteral("bad"), b, 127));

        // an always-active schedule switches to the alternative limits
        s.setValue(keys::bandwidth::ScheduleStart, QStringLiteral("00:00"));
        s.setValue(keys::bandwidth::ScheduleEnd, QStringLiteral("23:59"));
        s.setValue(keys::bandwidth::ScheduleDays, 127);
        s.setValue(keys::bandwidth::ScheduleDownKBs, 7);
        s.setValue(keys::bandwidth::ScheduleUpKBs, 30);
        s.setValue(keys::bandwidth::ScheduleEnabled, true);
        if (QTime::currentTime() < QTime(23, 59)) {
            QCOMPARE(l.limitBps(RateLimiter::Down), 7 * 1024);
            QCOMPARE(l.limitBps(RateLimiter::Up), 30 * 1024);
        }
        s.setValue(keys::bandwidth::ScheduleEnabled, false);
        QCOMPARE(l.limitBps(RateLimiter::Down), 50 * 1024);
    }

    // ---------------------------------------------------------------- [bw-1] one shared budget
    void unthrottledTrafficIsCharged()
    {
        CoreRateLimiter l(nullptr);
        l.setLimits(100000, 0);
        QTest::qWait(300);                                   // ~30 kB of tokens
        l.accountTraffic(RateLimiter::Down, Net::ED2K, 60000, 0);   // protocol bytes of a transfer: not acquired, charged
        // in debt now: [eng-1] only the small grant that keeps protocol messages moving
        QVERIFY(l.acquire(RateLimiter::Down, 50000) <= CoreRateLimiter::kTrickleBytes);
        QTest::qWait(400);                                   // pays back ~40 kB: still ~0
        QVERIFY(l.acquire(RateLimiter::Down, 50000) < 15000);
        // acquired bytes are not charged twice when they are accounted
        CoreRateLimiter m(nullptr);
        m.setLimits(100000, 0);
        QTest::qWait(500);
        const qint64 got = m.acquire(RateLimiter::Down, 8000);   // [bw-2] within the 100 ms bucket
        QCOMPARE(got, qint64(8000));
        m.accountTraffic(RateLimiter::Down, Net::ED2K, got, got);
        QCOMPARE(m.chargedTotal(RateLimiter::Down), got);
        // unlimited: nothing is charged, everything is granted
        m.setLimits(0, 0);
        m.accountTraffic(RateLimiter::Down, Net::ED2K, 1 << 20, 0);
        QCOMPARE(m.acquire(RateLimiter::Down, 1 << 30), qint64(1) << 30);
    }

    void bitTorrentChargedWithinItsBudget()
    {
        QElapsedTimer waited;
        waited.start();
        CoreRateLimiter l(nullptr);
        l.setLimits(100000, 0);
        QCOMPARE(l.budgetBps(RateLimiter::Down, Net::BitTorrent), 100000);
        QTest::qWait(1000);
        // libtorrent moved 300 kB in a second: 100 kB within its budget, the rest is its unlimited
        // local (LAN) class or DHT; only the budget part is charged
        l.accountTraffic(RateLimiter::Down, Net::BitTorrent, 300000, 300000);
        const qint64 c = l.chargedTotal(RateLimiter::Down);
        // [mac-1] the budget of the time that really passed (qWait(1000) lasted up to 1.07 s on a CI Mac)
        const qint64 upper = qMax<qint64>(105000, 100000 * waited.elapsed() / 1000 + 5000);
        QVERIFY2(c >= 90000 && c <= upper, qPrintable(QStringLiteral("%1 (at most %2)").arg(c).arg(upper)));
        QVERIFY(l.acquire(RateLimiter::Down, 50000) < 2000);   // the others wait
    }

    // A simulated mix: a greedy eD2k-like consumer (acquire, then account), Kad packets (only
    // accounted), libtorrent (polls budgetBps once per second, moves what it was given) and the
    // 1 Hz tick. The total of all networks stays at the limit, and BitTorrent, which had all of it
    // first, gives way to about half.
    void sharedBudgetAcrossNetworks()
    {
        CoreRateLimiter l(nullptr);
        const int limit = 200000;
        l.setLimits(limit, 0);
        QElapsedTimer t;
        t.start();
        qint64 lastTick = 0, lastBt = 0;
        int btBudget = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
        qint64 start = 0, startBt = 0, startEd = 0;
        bool measuring = false;
        while (t.elapsed() < 6000) {
            const qint64 now = t.elapsed();
            if (!measuring && now >= 2000) {   // BitTorrent started with all of it: let it give way
                measuring = true;
                start = l.total(RateLimiter::Down);
                startBt = l.total(RateLimiter::Down, Net::BitTorrent);
                startEd = l.total(RateLimiter::Down, Net::ED2K);
            }
            const qint64 got = l.acquire(RateLimiter::Down, 8192);
            if (got > 0) l.accountTraffic(RateLimiter::Down, Net::ED2K, got, got);
            if (now - lastBt >= 50) {          // libtorrent's rate limiter: its budget, evenly
                const qint64 bytes = qint64(btBudget) * (now - lastBt) / 1000;
                l.accountTraffic(RateLimiter::Down, Net::BitTorrent, bytes, bytes);
                l.accountTraffic(RateLimiter::Down, Net::Kad, 500, 0);   // ~10 kB/s of Kad packets ([bw-2] counted, not charged)
                lastBt = now;
            }
            if (now - lastTick >= 1000) {
                l.tick();
                btBudget = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
                lastTick = now;
            }
            QThread::msleep(2);
        }
        const double secs = (t.elapsed() - 2000) / 1000.0;
        const double total = (l.total(RateLimiter::Down) - start) / secs;
        const double bt = (l.total(RateLimiter::Down, Net::BitTorrent) - startBt) / secs;
        const double ed = (l.total(RateLimiter::Down, Net::ED2K) - startEd) / secs;
        const QString msg = QStringLiteral("total %1 bt %2 ed2k %3").arg(total).arg(bt).arg(ed);
        qInfo("shared budget, limit %d B/s: %s", limit, qPrintable(msg));
        QVERIFY2(total <= limit * 1.10 && total >= limit * 0.85, qPrintable(msg));
        QVERIFY2(bt >= limit * 0.4 && ed >= limit * 0.2, qPrintable(msg));
    }

    // [eng-1] BitTorrent has used the whole limit for seconds (the bucket is empty, its budget is the
    // full limit); a network with no traffic yet asks for its first bytes (a hello, a file list).
    // It gets some at once (the small grant), a fair share within a few seconds, and the total stays
    // at the limit.
    void quietNetworkGetsAllowance()
    {
        CoreRateLimiter l(nullptr);
        const int limit = 100000;
        l.setLimits(limit, 0);
        QElapsedTimer t;
        t.start();
        qint64 lastTick = 0, lastBt = 0, firstGrantMs = -1, newcomer = 0, start = 0;
        int btBudget = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
        while (t.elapsed() < 6000) {
            const qint64 now = t.elapsed();
            if (now - lastBt >= 50) {   // libtorrent moves its budget, evenly
                const qint64 bytes = qint64(btBudget) * (now - lastBt) / 1000;
                l.accountTraffic(RateLimiter::Down, Net::BitTorrent, bytes, bytes);
                lastBt = now;
            }
            if (now - lastTick >= 1000) {
                l.tick();
                btBudget = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
                lastTick = now;
            }
            if (now >= 2500) {          // the newcomer: zero history so far
                if (!start) start = l.total(RateLimiter::Down);
                const qint64 got = l.acquire(RateLimiter::Down, 4096);
                if (got > 0) {
                    if (firstGrantMs < 0) firstGrantMs = now - 2500;
                    newcomer += got;
                    l.accountTraffic(RateLimiter::Down, Net::ED2K, got, got);
                }
            }
            QThread::msleep(2);
        }
        const double secs = (t.elapsed() - 2500) / 1000.0;
        const double total = (l.total(RateLimiter::Down) - start) / secs;
        const QString msg = QStringLiteral("first grant after %1 ms, newcomer %2 B/s, total %3 B/s").arg(firstGrantMs).arg(newcomer / secs).arg(total);
        qInfo("%s", qPrintable(msg));
        QVERIFY2(firstGrantMs >= 0 && firstGrantMs <= CoreRateLimiter::kTrickleMs + 50, qPrintable(msg));
        QVERIFY2(newcomer / secs >= limit * 0.2, qPrintable(msg));
        QVERIFY2(total <= limit * 1.15, qPrintable(msg));
    }

    // [eng-1] Protocol overhead is never refused: charged traffic (Kad packets, protocol messages)
    // only goes into debt, however deep; and while in debt a waiting connection still gets a small
    // grant every kTrickleMs, so its control messages are read.
    // [bw-2] the limits are for file transfers: search and discovery traffic (Kad, web indexes, Rats,
    // and what the plugins pass as exempt: servers, DHT, trackers, queries, overlay control) is counted
    // for the graph but never charged, so a search never takes allowance away from a transfer
    void searchTrafficIsNeverCharged()
    {
        CoreRateLimiter l(nullptr);
        const int limit = 100000;
        l.setLimits(limit, limit);
        QElapsedTimer t;
        t.start();
        qint64 got = 0;
        int i = 0;
        qint64 next = 0;
        while (t.elapsed() < 2000) {
            // 5x the limit of search answers next to a greedy transfer
            if (i++ % 2 == 0) {
                l.accountTraffic(RateLimiter::Down, Net::Kad, 1000, 0);
                l.accountTraffic(RateLimiter::Down, Net::Web, 1000, 0);
                l.accountTraffic(RateLimiter::Down, Net::Rats, 1000, 0);
                l.accountExempt(RateLimiter::Down, Net::BitTorrent, 1000, 0);   // DHT / tracker
                l.accountExempt(RateLimiter::Down, Net::ED2K, 1000, 0);         // server connection
            }
            const qint64 n = l.acquireFor(RateLimiter::Down, Net::Http, 8192);
            if (n > 0) l.accountTraffic(RateLimiter::Down, Net::Http, n, n);
            got += n;
            // [mac-1] every 2 ms on average (macOS sleeps longer than asked)
            next += 2;
            const qint64 wait = next - t.elapsed();
            if (wait > 0) QThread::msleep(quint64(wait));
        }
        const double rate = got * 1000.0 / t.elapsed();
        const qint64 search = l.total(RateLimiter::Down, Net::Kad) + l.total(RateLimiter::Down, Net::Web) + l.total(RateLimiter::Down, Net::Rats);
        qInfo("transfer %.0f B/s at a limit of %d B/s next to %.0f B/s of search traffic", rate, limit, search * 1000.0 / t.elapsed());
        QVERIFY2(rate > limit * 0.9 && rate < limit * 1.1, qPrintable(QString::number(rate)));
        QVERIFY(search > 3 * limit);                                              // counted
        QCOMPARE(l.chargedTotal(RateLimiter::Down), got);                          // only the transfer was charged
        QCOMPARE(l.budgetBps(RateLimiter::Down, Net::BitTorrent) > 0, true);
    }

    void overheadNeverBlocked()
    {
        CoreRateLimiter l(nullptr);
        l.setLimits(20000, 10240);
        for (int i = 0; i < 50; ++i) l.accountTraffic(RateLimiter::Down, Net::ED2K, 10000, 0);   // 25x the limit
        QCOMPARE(l.total(RateLimiter::Down, Net::ED2K), qint64(500000));                      // all of it counted
        QElapsedTimer t;
        t.start();
        int grants = 0;
        while (t.elapsed() < 1100) {
            if (l.acquire(RateLimiter::Down, 1000) > 0) ++grants;
            QThread::msleep(5);
        }
        QVERIFY2(grants >= 3 && grants <= 6, qPrintable(QString::number(grants)));   // one per 250 ms
        // upload at its minimum: a reply still goes out at once
        l.accountTraffic(RateLimiter::Up, Net::ED2K, 100000, 0);
        QVERIFY(l.acquire(RateLimiter::Up, 600) > 0 || (QTest::qWait(CoreRateLimiter::kTrickleMs + 20), l.acquire(RateLimiter::Up, 600) > 0));
    }

    void liveChangeAndUnlimited()
    {
        CoreRateLimiter l(nullptr);
        auto measure = [&l](int ms) {
            QElapsedTimer t;
            t.start();
            qint64 n = 0;
            while (t.elapsed() < ms) {
                n += l.acquire(RateLimiter::Up, 4096);
                QThread::msleep(2);
            }
            return double(n) * 1000.0 / ms;
        };
        l.setLimits(0, 50000);
        measure(300);                                       // drain the start
        const double a = measure(1000);
        l.setLimits(0, 200000);                             // takes effect at once
        const double b = measure(1000);
        l.setLimits(0, 0);
        QCOMPARE(l.acquire(RateLimiter::Up, 1 << 30), qint64(1) << 30);
        QVERIFY2(a > 40000 && a < 60000, qPrintable(QString::number(a)));
        QVERIFY2(b > 160000 && b < 240000, qPrintable(QString::number(b)));
    }

    void lanPeersExempt()
    {
        CoreRateLimiter l(nullptr);
        l.setLimits(100000, 100000);
        QVERIFY(l.exempt(QHostAddress(QStringLiteral("192.168.1.20"))));
        QVERIFY(l.exempt(QHostAddress(QStringLiteral("10.1.2.3"))));
        QVERIFY(l.exempt(QHostAddress(QStringLiteral("172.20.0.9"))));
        QVERIFY(l.exempt(QHostAddress(QStringLiteral("127.0.0.1"))));
        QVERIFY(l.exempt(QHostAddress(QStringLiteral("::1"))));
        QVERIFY(l.exempt(QHostAddress(QStringLiteral("fe80::1"))));
        QVERIFY(l.exempt(QHostAddress(QStringLiteral("fd00::5"))));
        QVERIFY(l.exempt(QHostAddress(QStringLiteral("::ffff:192.168.0.4"))));
        QVERIFY(!l.exempt(QHostAddress(QStringLiteral("203.0.113.7"))));      // documentation range
        QVERIFY(!l.exempt(QHostAddress(QStringLiteral("172.32.0.1"))));
        QVERIFY(!l.exempt(QHostAddress(QStringLiteral("2001:db8::1"))));
        QVERIFY(!l.exempt(QHostAddress()));
        l.accountExempt(RateLimiter::Up, Net::Gnutella, 500000, 500000);   // counted, not charged
        QCOMPARE(l.chargedTotal(RateLimiter::Up), qint64(0));
        QCOMPARE(l.total(RateLimiter::Up, Net::Gnutella), qint64(500000));
        QCOMPARE(l.exemptTotal(RateLimiter::Up), qint64(500000));
        l.setLimitLan(true);                               // "Apply limits to LAN peers"
        QVERIFY(!l.exempt(QHostAddress(QStringLiteral("192.168.1.20"))));
        // with settings
        SimpleSettings s;
        CoreRateLimiter m(&s);
        QVERIFY(m.exempt(QHostAddress(QStringLiteral("192.168.1.20"))));
        s.setValue(keys::bandwidth::LimitLan, true);
        QVERIFY(!m.exempt(QHostAddress(QStringLiteral("192.168.1.20"))));
    }

    void uploadMinimum()
    {
        SimpleSettings s;
        CoreRateLimiter l(&s);
        s.setValue(keys::bandwidth::UpLimitKBs, 3);
        QCOMPARE(l.limitBps(RateLimiter::Up), bwlimit::kMinUploadKBs * 1024);
        s.setValue(keys::bandwidth::UpLimitKBs, 0);
        QCOMPARE(l.limitBps(RateLimiter::Up), 0);
        s.setValue(keys::bandwidth::UpLimitKBs, 40);
        QCOMPARE(l.limitBps(RateLimiter::Up), 40 * 1024);
    }

    void scheduleWindows()
    {
        const QString a = QStringLiteral("08:00"), b = QStringLiteral("18:00");
        const QDateTime mon0900(QDate(2026, 11, 23), QTime(9, 0));       // a Monday
        QCOMPARE(bwlimit::windowEnd(mon0900, a, b), QDateTime(QDate(2026, 11, 23), QTime(18, 0)));
        QCOMPARE(bwlimit::nextStart(mon0900, a, b, 31), QDateTime(QDate(2026, 11, 24), QTime(8, 0)));
        const QDateTime fri1900(QDate(2026, 11, 27), QTime(19, 0));
        QCOMPARE(bwlimit::nextStart(fri1900, a, b, 31), QDateTime(QDate(2026, 11, 30), QTime(8, 0)));   // Mon-Fri
        QVERIFY(!bwlimit::nextStart(fri1900, a, b, 0).isValid());
        // overnight 22:00-06:00: at 23:00 the window ends tomorrow 06:00, at 03:00 today 06:00
        const QString n1 = QStringLiteral("22:00"), n2 = QStringLiteral("06:00");
        QCOMPARE(bwlimit::windowEnd(QDateTime(QDate(2026, 11, 23), QTime(23, 0)), n1, n2), QDateTime(QDate(2026, 11, 24), QTime(6, 0)));
        QCOMPARE(bwlimit::windowEnd(QDateTime(QDate(2026, 11, 24), QTime(3, 0)), n1, n2), QDateTime(QDate(2026, 11, 24), QTime(6, 0)));
    }

    // who wins: the schedule inside its window; a normal limit changed during the window wins until
    // the window ends; changing the schedule ends that at once
    void scheduleAndManualDoNotFight()
    {
        if (QTime::currentTime() >= QTime(23, 58))
            QSKIP("too close to midnight for an always-on window");
        SimpleSettings s;
        CoreRateLimiter l(&s);
        s.setValue(keys::bandwidth::DownLimitKBs, 50);
        s.setValue(keys::bandwidth::ScheduleStart, QStringLiteral("00:00"));
        s.setValue(keys::bandwidth::ScheduleEnd, QStringLiteral("23:59"));
        s.setValue(keys::bandwidth::ScheduleDays, 127);
        s.setValue(keys::bandwidth::ScheduleDownKBs, 7);
        s.setValue(keys::bandwidth::ScheduleUpKBs, 0);
        s.setValue(keys::bandwidth::ScheduleEnabled, true);
        QCOMPARE(l.limitBps(RateLimiter::Down), 7 * 1024);
        QCOMPARE(l.inForce().source, bwlimit::InForce::Schedule);
        QCOMPARE(l.limitBps(RateLimiter::Up), 0);                        // 0 = no scheduled limit
        // the user picks 300 KB/s during the window (tray, Bandwidth page, Settings)
        s.setValue(keys::bandwidth::DownLimitKBs, 300);
        QCOMPARE(l.limitBps(RateLimiter::Down), 300 * 1024);
        QCOMPARE(l.inForce().source, bwlimit::InForce::Manual);
        QCOMPARE(l.inForce().until.time(), QTime(23, 59));
        QVERIFY(!s.s(keys::bandwidth::ScheduleOverrideUntil).isEmpty());
        // an override that has ended: the schedule again
        s.setValue(keys::bandwidth::ScheduleOverrideUntil, QDateTime::currentDateTime().addSecs(-5).toString(Qt::ISODate));
        QCOMPARE(l.limitBps(RateLimiter::Down), 7 * 1024);
        s.setValue(keys::bandwidth::DownLimitKBs, 400);
        QCOMPARE(l.limitBps(RateLimiter::Down), 400 * 1024);
        // editing the schedule hands control back to it
        s.setValue(keys::bandwidth::ScheduleDownKBs, 8);
        QCOMPARE(s.s(keys::bandwidth::ScheduleOverrideUntil), QString());
        QCOMPARE(l.limitBps(RateLimiter::Down), 8 * 1024);
        s.setValue(keys::bandwidth::ScheduleEnabled, false);
        QCOMPARE(l.limitBps(RateLimiter::Down), 400 * 1024);
        QCOMPARE(l.inForce().source, bwlimit::InForce::Normal);
    }

    // a window that starts in a moment switches the limits at that moment (not up to 30 s later)
    void scheduleSwitchesOnTime()
    {
        // the window starts at the next full minute (at most a minute of waiting)
        const QDateTime now = QDateTime::currentDateTime();
        const QTime t = now.time();
        const QTime start = QTime(t.hour(), t.minute()).addSecs(60), end = start.addSecs(60);
        if (start < t || end < start)
            QSKIP("too close to midnight");
        SimpleSettings s;
        CoreRateLimiter l(&s);
        s.setValue(keys::bandwidth::ScheduleDays, 127);
        s.setValue(keys::bandwidth::ScheduleDownKBs, 11);
        s.setValue(keys::bandwidth::ScheduleStart, start.toString(QStringLiteral("HH:mm")));
        s.setValue(keys::bandwidth::ScheduleEnd, end.toString(QStringLiteral("HH:mm")));
        s.setValue(keys::bandwidth::ScheduleEnabled, true);
        QCOMPARE(l.limitBps(RateLimiter::Down), 0);
        QTRY_COMPARE_WITH_TIMEOUT(l.limitBps(RateLimiter::Down), 11 * 1024, 62000);
        const qint64 late = QDateTime(now.date(), start).msecsTo(QDateTime::currentDateTime());
        QVERIFY2(late < 1500, qPrintable(QString::number(late)));   // within a second of the time
    }


    // [iss-73] a report of downloads "without a row" could not tell file data from the networks' own traffic: the log
    // says, every 10 minutes and at the quit, what came in and went out since the start, the file data in it (what the
    // status bar's "Downloaded" counts) and each network's share. No names, only numbers
    void bandwidthTrafficLine()
    {
        QTemporaryDir dir;
        Database db;
        QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
        CoreRateLimiter l(nullptr);
        static QStringList lines;
        lines.clear();
        const QtMessageHandler old = qInstallMessageHandler([](QtMsgType, const QMessageLogContext &c, const QString &m) {
            if (c.category && QByteArray(c.category) == "mx.core" && m.startsWith(QLatin1String("traffic since the start"))) lines << m;
        });
        auto restore = qScopeGuard([old] { qInstallMessageHandler(old); });
        CoreBandwidth bw(&l, &db);
        bw.start();
        l.accountTraffic(RateLimiter::Down, Net::BitTorrent, 5000, 4000);
        l.accountExempt(RateLimiter::Down, Net::Soulseek, 3000, 0);   // a server, searches: no file data
        l.accountTraffic(RateLimiter::Up, Net::ED2K, 700, 600);
        for (int i = 0; i < 599; ++i) bw.tickNow();
        QCOMPARE(lines.size(), 0);
        bw.tickNow();   // the 600th second: one line
        QCOMPARE(lines.size(), 1);
        QVERIFY2(lines.at(0).contains(QLatin1String("in 8000 bytes, file data 4000 (BitTorrent 4000)")), qPrintable(lines.at(0)));
        QVERIFY2(lines.at(0).contains(QLatin1String("out 700 bytes, file data 600 (eD2k 600)")), qPrintable(lines.at(0)));
        QVERIFY2(lines.at(0).contains(QLatin1String("all in: BitTorrent 5000, Soulseek 3000")), qPrintable(lines.at(0)));
        // [limit-617] r2 no router: nothing said about its in and out; r3 nor "passed on for others 0": it did not run
        QVERIFY2(lines.at(0).endsWith(QLatin1String("; I2P router: did not run")), qPrintable(lines.at(0)));
        using B = CoreBandwidth::I2pRouterBytes;
        auto line = [&](const B &v) {   // [limit-617] r3 each state of the router: one line 10 minutes later
            bw.setI2pTraffic([v] { return v; });
            for (int i = 0; i < 600; ++i) bw.tickNow();
            return lines.last();
        };
        QVERIFY2(line(B{-1, -1, 0, false, true}).endsWith(QLatin1String("; I2P router: running, nothing counted yet")), qPrintable(lines.last()));
        // [limit-617] r2 an older router (passed= only): no in and out
        QVERIFY2(line(B{-1, -1, 700, true, true}).endsWith(QLatin1String("; I2P router: running, passed on for others 700")), qPrintable(lines.last()));
        QVERIFY2(line(B{90000, 70000, 20000, true, true}).endsWith(QLatin1String("; I2P router: running, in 90000 bytes, out 70000 bytes, passed on for others 20000")),
                 qPrintable(lines.last()));
        QVERIFY2(line(B{-1, -1, 700, true, false}).endsWith(QLatin1String("; I2P router: stopped, passed on for others 700")), qPrintable(lines.last()));
        QCOMPARE(lines.size(), 5);
        // [limit-617] the I2P router's own bytes, as it reports them
        bw.setI2pTraffic([] { return B{90000, 70000, 20000, true, false}; });
        bw.shutdown();   // and at the quit
        QCOMPARE(lines.size(), 6);
        QVERIFY2(lines.at(5).endsWith(QLatin1String("; I2P router: stopped, in 90000 bytes, out 70000 bytes, passed on for others 20000")), qPrintable(lines.at(5)));
    }

    void bandwidthService()
    {
        QTemporaryDir dir;
        Database db;
        QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
        CoreRateLimiter l(nullptr);
        {
            CoreBandwidth bw(&l, &db);
            bw.start();
            QSignalSpy spy(&bw, &BandwidthService::sample);
            l.account(RateLimiter::Down, Net::BitTorrent, 1000000);
            l.account(RateLimiter::Up, Net::ED2K, 300000);
            QVERIFY(spy.wait(2500));                       // 1 Hz timer
            const BandwidthSample s = spy.at(0).at(0).value<BandwidthSample>();
            QVERIFY(s.downBps > 300000);                   // ~1 MB in ≤ ~1 s
            QVERIFY(s.upBps > 100000);
            QCOMPARE(bw.totalDownloaded(), 1000000);
            QCOMPARE(bw.totalUploaded(), 300000);
            QCOMPARE(bw.allTimeDownloaded(), 1000000);
            for (int i = 0; i < 5; ++i) bw.tickNow();
            QCOMPARE(bw.history(3).size(), 3);
            QVERIFY(bw.history(600).size() >= 6);
            QCOMPARE(bw.current().downBps, 0);             // idle now
            bw.shutdown();
        }
        {
            CoreBandwidth bw(&l, &db);                    // all-time totals survive a restart
            bw.start();
            QCOMPARE(bw.totalDownloaded(), 0);
            QCOMPARE(bw.allTimeDownloaded(), 1000000);
            QCOMPARE(bw.allTimeUploaded(), 300000);
            l.account(RateLimiter::Down, Net::Http, 500);
            QCOMPARE(bw.allTimeDownloaded(), 1000500);
            bw.shutdown();
        }
    }

    // [rev-limit-617] what 6.17 changed for DOWNLOADS (slice() and acquire are shared): at a download limit of 10 KiB/s
    // with 9 eD2k downloads that want more, BitTorrent's download budget is about its part (1 KiB/s), no longer at
    // least 4 KiB/s (6.16: the floor max(5 %, 4 KiB/s) of the limit, now max(5 %, min(4 KiB/s, 10 %))). Shown and
    // pinned here: the download direction is not "unchanged" below 40 KiB/s
    // [limit-617] r2 flipped: the small-limit floor is for uploads only, the download floor is what it was (4 KiB/s)
    void revDownFloorSmallLimit()
    {
        CoreRateLimiter l(nullptr);
        const int limit = 10 * 1024;
        l.setLimits(limit, 0);
        QElapsedTimer t;
        t.start();
        qint64 lastBt = 0, lastPoll = 0;
        int btBudget = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
        int keys[9] = {};
        while (t.elapsed() < 4000) {
            const qint64 now = t.elapsed();
            if (now - lastBt >= 100) {
                const qint64 bytes = qint64(btBudget) * (now - lastBt) / 1000;
                l.accountTraffic(RateLimiter::Down, Net::BitTorrent, bytes, bytes);
                l.reportWaiting(RateLimiter::Down, Net::BitTorrent, 65536);
                lastBt = now;
            }
            if (now - lastPoll >= 200) {
                btBudget = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
                lastPoll = now;
            }
            for (int &k : keys) l.acquireFlow(RateLimiter::Down, Net::ED2K, &k, 4096);
            QThread::msleep(2);
        }
        qInfo("REV617 downFloor: BitTorrent's download budget beside 9 eD2k downloads at 10 KiB/s: %d B/s", btBudget);
        QVERIFY2(btBudget >= 4096, qPrintable(QString::number(btBudget)));   // [limit-617] r2 as in 6.16
    }

    // [limit-617] r2 BitTorrent at 480 KiB/s with 8 peers that take what it is handed (libtorrent as the plugin drives
    // it: reports every 100 ms, its budget polled every 200 ms) beside one eD2k upload. From 4 to 5 s its peers take a
    // quarter of it and ask for no more (nothing waits in libtorrent): the eD2k upload uses the rest of the limit. At
    // 5 s one report brings what libtorrent saved for them meanwhile (half a second of the limit, most of it beyond its
    // reservation of what it moved): over the limit, since the eD2k upload used that second. That lump is BitTorrent's debt, not the
    // bucket's: the eD2k upload keeps at least half its part in every second after it (round 1 charged BitTorrent
    // beside others at most 0.3 s of the limit or what it had left lately; the rest was the bucket's debt and the eD2k
    // upload had nothing for seconds), and BitTorrent pays it back itself, handed less (the total of 3 to 13 s at most
    // the limit plus a quarter of the lump), and gets its part again afterwards
    void btLumpIsItsOwnDebt()
    {
        CoreRateLimiter l(nullptr);
        const double limit = 480 * 1024.0;
        l.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = l.budgetBps(RateLimiter::Up, Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0;
        bool lumped = false;
        qint64 saved = 0;
        int key = 0;
        QList<qint64> ed2k(150, 0), bt(150, 0);
        QList<int> handed(150, 0);
        double owedAfterLump = 0;
        while (t.elapsed() < 14500) {
            const qint64 now = t.elapsed();
            if (now - lastBt >= 100) {
                qint64 n = qint64(double(budget) * double(now - lastBt) / 1000.0);
                if (now >= 4000 && now < 5000) {   // its peers take a quarter, libtorrent saves the rest for them
                    saved += n - n / 4;
                    n /= 4;
                    l.accountTraffic(RateLimiter::Up, Net::BitTorrent, n, n);
                } else if (now >= 5000 && !std::exchange(lumped, true)) {
                    n += saved;
                    const double before = l.btOwed();
                    l.accountTraffic(RateLimiter::Up, Net::BitTorrent, n, n);
                    owedAfterLump = l.btOwed() - before;
                } else {
                    l.accountTraffic(RateLimiter::Up, Net::BitTorrent, n, n);
                }
                l.reportFlows(RateLimiter::Up, Net::BitTorrent, 8);
                if (now < 4000 || now >= 5000) l.reportWaiting(RateLimiter::Up, Net::BitTorrent, 262144);
                bt[int(now / 100)] += n;
                lastBt = now;
            }
            if (now - lastPoll >= 200) {
                budget = l.budgetBps(RateLimiter::Up, Net::BitTorrent);
                lastPoll = now;
            }
            handed[int(now / 100)] = budget;
            ed2k[int(now / 100)] += l.acquireFlow(RateLimiter::Up, Net::ED2K, &key, 10240);
            QThread::msleep(2);
        }
        auto kbs = [](const QList<qint64> &v, int fromMs, int toMs) {
            qint64 n = 0;
            for (int i = fromMs / 100; i < toMs / 100; ++i) n += v[i];
            return double(n) / ((toMs - fromMs) / 1000.0) / 1024;
        };
        QStringList e, b, h;
        double lo = 1e18;
        for (int s = 0; s < 14; ++s) {
            e << QString::number(kbs(ed2k, s * 1000, s * 1000 + 1000), 'f', 0);
            b << QString::number(kbs(bt, s * 1000, s * 1000 + 1000), 'f', 0);
            h << QString::number(handed[s * 10 + 5] / 1024);
            if (s >= 5) lo = qMin(lo, kbs(ed2k, s * 1000, s * 1000 + 1000));
        }
        const double part = limit / 1024 / 9;
        // KiB beyond the limit from 3 to 13 s, of what it moved and what the eD2k upload got (the steady state is a few
        // percent under it: libtorrent here moves what it is handed, trimmed to 90 to 100 % of its budget)
        const double over = (kbs(ed2k, 3000, 13000) + kbs(bt, 3000, 13000)) * 10 - 10 * limit / 1024;
        qInfo("LUMP eD2k KiB/s by second %s", qPrintable(e.join(QLatin1Char(' '))));
        qInfo("LUMP BitTorrent KiB/s by second %s (a lump of %lld KiB at 5 s, %.0f KiB of it its debt)", qPrintable(b.join(QLatin1Char(' '))),
              saved / 1024, owedAfterLump / 1024);
        qInfo("LUMP BitTorrent handed KiB/s by second %s; 3 to 13 s: %.0f KiB beyond the limit", qPrintable(h.join(QLatin1Char(' '))), over);
        QVERIFY2(saved >= 0.4 * limit, "no lump");
        QVERIFY2(owedAfterLump >= 0.8 * double(saved), "the lump was not charged to BitTorrent's own debt");
        QVERIFY2(lo >= part / 2, "the eD2k upload paid for BitTorrent's lump (a second under half its part)");
        QVERIFY2(over <= 0.25 * double(saved) / 1024, "BitTorrent did not pay its lump back within 8 s");
        QVERIFY2(kbs(bt, 11000, 14000) >= 0.85 * 8 * part, "BitTorrent's debt stays: it gets less than its part for good");
    }

    // [limit-617] r2 BitTorrent's worker hangs for 20 s (no report, no end) beside one eD2k upload at 480 KiB/s, 8 peers.
    // "moving": libtorrent goes on moving what it was last handed (the worker thread hangs, libtorrent's own threads do
    // not), and one report brings all of it when the worker is back. "stopped": nothing moves and no report comes again.
    // [limit-617] r3 the watchdog after 10 s (kBtLostMs): until then the eD2k upload keeps about its part (never under
    // half of it, never over twice it); after it, the whole limit ("stopped": at last; "moving": libtorrent's bytes are
    // not known then, the total goes over the limit until its report comes). "moving": the lump that then comes is
    // BitTorrent's own debt (btLost), as far as it is charged (2 s of what it was handed), and the eD2k upload is not
    // starved by it. 2 x 36 s: MX_REV_LIMIT
    // [limit-617] r4 btLost (a lump after a watchdog's end is BitTorrent's own debt) is cleared by endBt() only: a
    // watchdog's end, its reports again, then the plugin's own end (stopped): a lump after that is forgiven, as after
    // any end of its reports, not owed. Fast (the watchdog at 300 ms)
    void btLostEndsWithTheEnd()
    {
        CoreRateLimiter l(nullptr);
        l.setLimits(0, 480 * 1024);
        l.setBtLostMs(300);
        int key = 0;
        QElapsedTimer t;
        t.start();
        auto run = [&](int ms, bool reports) {
            const qint64 until = t.elapsed() + ms;
            qint64 last = t.elapsed();
            while (t.elapsed() < until) {
                l.acquireFlow(RateLimiter::Up, Net::ED2K, &key, 10240);
                if (reports && t.elapsed() - last >= 100) {
                    l.accountTraffic(RateLimiter::Up, Net::BitTorrent, 20480, 20480);
                    l.reportFlows(RateLimiter::Up, Net::BitTorrent, 8);
                    last = t.elapsed();
                }
                QThread::msleep(2);
            }
        };
        run(1000, true);
        run(600, false);   // the watchdog ends its reports (logged)
        run(300, true);    // they run again
        l.reportEnd(RateLimiter::Up, Net::BitTorrent);   // the plugin stopped
        run(200, false);
        l.accountTraffic(RateLimiter::Up, Net::BitTorrent, 400 * 1024, 400 * 1024);   // what it moved before, reported now
        QVERIFY2(l.btOwed() < 1, qPrintable(QStringLiteral("owed %1 bytes after the plugin's end").arg(qint64(l.btOwed()))));
    }

    void btWorkerHangs_data()
    {
        QTest::addColumn<bool>("moving");
        QTest::addRow("libtorrent moving") << true;
        QTest::addRow("everything stopped") << false;
    }
    void btWorkerHangs()
    {
        QFETCH(bool, moving);
        if (!qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");
        CoreRateLimiter l(nullptr);
        const double limit = 480 * 1024.0;
        l.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = l.budgetBps(RateLimiter::Up, Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0, unreported = 0;
        int key = 0;
        double owedAfterLump = -1, lump = 0;
        constexpr int kEndMs = 36000, kHangFrom = 4000, kHangTo = 24000, kLostAt = kHangFrom + 10000;   // kBtLostMs: 10 s, pinned here
        QList<qint64> ed2k(kEndMs / 100 + 1, 0), bt(kEndMs / 100 + 1, 0);
        while (t.elapsed() < kEndMs) {
            const qint64 now = t.elapsed();
            if (now - lastBt >= 100) {
                const qint64 n = qint64(double(budget) * double(now - lastBt) / 1000.0);
                const bool hung = now >= kHangFrom && (now < kHangTo || !moving);
                if (moving || now < kHangFrom) bt[int(now / 100)] += n;   // what libtorrent really moves
                if (hung) {
                    if (moving) unreported += n;
                } else {
                    const bool back = unreported > 0;
                    if (back) lump = double(unreported + n);
                    // as the plugin: its bytes first, then the report of its flows
                    l.accountTraffic(RateLimiter::Up, Net::BitTorrent, n + unreported, n + unreported);
                    if (back) owedAfterLump = l.btOwed();
                    unreported = 0;
                    l.reportFlows(RateLimiter::Up, Net::BitTorrent, 8);
                    l.reportWaiting(RateLimiter::Up, Net::BitTorrent, 262144);
                }
                lastBt = now;
            }
            // the plugin polls its budget; while the worker hangs libtorrent keeps the last one it was given
            if (now - lastPoll >= 200 && (now < kHangFrom || (moving && now >= kHangTo))) {
                budget = l.budgetBps(RateLimiter::Up, Net::BitTorrent);
                lastPoll = now;
            }
            ed2k[int(now / 100)] += l.acquireFlow(RateLimiter::Up, Net::ED2K, &key, 10240);
            QThread::msleep(2);
        }
        auto kbs = [](const QList<qint64> &v, int fromMs, int toMs) {
            qint64 n = 0;
            for (int i = fromMs / 100; i < toMs / 100; ++i) n += v[i];
            return double(n) / ((toMs - fromMs) / 1000.0) / 1024;
        };
        QStringList e, b;
        double lo = 1e18, hi = 0, loAfter = 1e18;
        for (int s = 0; s < kEndMs / 1000; ++s) {
            const double x = kbs(ed2k, s * 1000, s * 1000 + 1000);
            e << QString::number(x, 'f', 0);
            b << QString::number(kbs(bt, s * 1000, s * 1000 + 1000), 'f', 0);
            if (s >= 2 && s * 1000 + 1000 <= kLostAt - 500) {
                lo = qMin(lo, x);
                hi = qMax(hi, x);
            }
            if (moving && s * 1000 >= kHangTo + 1000) loAfter = qMin(loAfter, x);
        }
        const double part = limit / 1024 / 9;
        qInfo("HANG (%s) eD2k KiB/s by second %s", moving ? "moving" : "stopped", qPrintable(e.join(QLatin1Char(' '))));
        qInfo("HANG (%s) BitTorrent moved KiB/s by second %s (no report from 4 s %s)", moving ? "moving" : "stopped", qPrintable(b.join(QLatin1Char(' '))),
              moving ? "to 24 s" : "on");
        qInfo("HANG (%s) eD2k 2 s to the watchdog (%d s) %.0f to %.0f KiB/s, its part %.1f; after it %.0f KiB/s; lump %.0f KiB, its debt after it %.0f KiB, "
              "eD2k from 25 s at least %.0f KiB/s",
              moving ? "moving" : "stopped", kLostAt / 1000, lo, hi, part, kbs(ed2k, kLostAt + 500, kLostAt + 4500), lump / 1024, owedAfterLump / 1024,
              moving ? loAfter : 0.0);
        QVERIFY2(lo >= part / 2 && hi <= 2 * part, "the eD2k upload did not keep about its part before the watchdog");
        QVERIFY2(kbs(ed2k, kLostAt + 500, kLostAt + 4500) >= 0.9 * limit / 1024, "BitTorrent's reports did not count as lost after kBtLostMs");
        if (moving) {
            QVERIFY2(owedAfterLump >= 0.25 * 2.0 * 8 * part * 1024, "the lump after a false watchdog was not BitTorrent's own debt");
            QVERIFY2(loAfter >= part / 2, "the eD2k upload was starved after the lump");
        }
    }

    // [rev-limit-617 r3] what a FALSE watchdog costs: BitTorrent's worker hangs for 12 s and for 60 s (no report, no end)
    // while libtorrent goes on moving what it was last handed (8 peers, its threads do not hang), beside one eD2k
    // upload at 480 KiB/s; the watchdog (kBtLostMs) frees BitTorrent's part after 10 s, the lump comes when the worker
    // is back. What the user's line carries (eD2k plus libtorrent's real bytes) against the limit: the worst second and
    // the worst 10 s; the eD2k upload after the lump. MX_REV_LIMIT (28 s and 76 s)
    // [limit-617] r4 and libtorrent as the plugin holds it: 10 s (BtPlugin::kWorkerLostMs) after the worker's last report
    // and one poll of 200 ms later, its upload limit is a twentieth of the limit until the worker answers. Bounded: beyond
    // the limit at most that twentieth for the rest of the hang and one second of the limit (6.17 r3, without the hold:
    // 19,613 KiB for 60 s)
    void revR3HangCost_data()
    {
        QTest::addColumn<int>("hangMs");
        QTest::addRow("12 s") << 12000;
        QTest::addRow("60 s") << 60000;
    }
    void revR3HangCost()
    {
        QFETCH(int, hangMs);
        if (!qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");
        CoreRateLimiter l(nullptr);
        const double limit = 480 * 1024.0;
        l.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = l.budgetBps(RateLimiter::Up, Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0, unreported = 0;
        int key = 0;
        const int hangFrom = 4000, hangTo = hangFrom + hangMs, endMs = hangTo + 12000;
        QList<qint64> ed2k(endMs / 100 + 1, 0), bt(endMs / 100 + 1, 0), ch(endMs / 100 + 1, 0);
        qint64 lastCh = l.chargedTotal(RateLimiter::Up);
        int budgetAtHang = 0;
        while (t.elapsed() < endMs) {
            const qint64 now = t.elapsed();
            if (now - lastBt >= 100) {
                const qint64 n = qint64(double(budget) * double(now - lastBt) / 1000.0);
                bt[int(now / 100)] += n;   // what libtorrent really moves
                if (now >= hangFrom && now < hangTo) {
                    unreported += n;
                } else {
                    l.accountTraffic(RateLimiter::Up, Net::BitTorrent, n + unreported, n + unreported);   // its bytes first, then its report
                    unreported = 0;
                    l.reportFlows(RateLimiter::Up, Net::BitTorrent, 8);
                    l.reportWaiting(RateLimiter::Up, Net::BitTorrent, 262144);
                }
                lastBt = now;
            }
            if (now - lastPoll >= 200 && (now < hangFrom || now >= hangTo)) {   // libtorrent keeps its last budget while the worker hangs
                budget = l.budgetBps(RateLimiter::Up, Net::BitTorrent);
                if (now < hangFrom) budgetAtHang = budget;
                lastPoll = now;
            } else if (now >= hangFrom + 10000 + 200 && now < hangTo) {   // [limit-617] r4 held by the plugin
                budget = qMax(1024, int(limit) / 20);
            }
            ed2k[int(now / 100)] += l.acquireFlow(RateLimiter::Up, Net::ED2K, &key, 10240);
            const qint64 c = l.chargedTotal(RateLimiter::Up);
            ch[int(now / 100)] += c - lastCh;
            lastCh = c;
            QThread::msleep(2);
        }
        auto sum = [](const QList<qint64> &v, int fromMs, int toMs) {
            qint64 n = 0;
            for (int i = fromMs / 100; i < toMs / 100 && i < v.size(); ++i) n += v[i];
            return n;
        };
        auto worst = [&](int winMs, int fromMs, int toMs, bool charged) {
            double w = 0;
            for (int s = fromMs; s + winMs <= toMs; s += 100)
                w = qMax(w, double(charged ? sum(ch, s, s + winMs) : sum(ed2k, s, s + winMs) + sum(bt, s, s + winMs)) / (limit * winMs / 1000.0));
            return w;
        };
        QStringList secs;
        for (int s = 0; s < endMs / 1000; ++s)
            secs << QStringLiteral("%1+%2").arg(sum(ed2k, s * 1000, s * 1000 + 1000) / 1024).arg(sum(bt, s * 1000, s * 1000 + 1000) / 1024);
        double edAfter = 1e18;
        for (int s = hangTo + 1000; s + 1000 <= endMs; s += 1000) edAfter = qMin(edAfter, double(sum(ed2k, s, s + 1000)) / 1024);
        const qint64 over = sum(ed2k, 2000, endMs) + sum(bt, 2000, endMs) - qint64(limit * (endMs - 2000) / 1000.0);
        qInfo("REVR3 hang %s: eD2k+BitTorrent KiB by second %s", QTest::currentDataTag(), qPrintable(secs.join(QLatin1Char(' '))));
        qInfo("REVR3 hang %s: libtorrent kept %d KiB/s; carried against the limit: worst 1 s %.2f, worst 10 s %.2f; charged worst 1 s %.2f, worst 10 s %.2f; "
              "beyond the limit from 2 s to the end %lld KiB; eD2k after the lump at least %.0f KiB/s (its part %.0f)",
              QTest::currentDataTag(), budgetAtHang / 1024, worst(1000, 2000, endMs, false), worst(10000, 2000, endMs, false), worst(1000, 2000, endMs, true),
              worst(10000, 2000, endMs, true), over / 1024, edAfter, limit / 1024 / 9);
        QVERIFY2(edAfter >= limit / 1024 / 9 / 2, "the eD2k upload was starved after the lump");
        const double bound = limit / 20 * double(qMax(0, hangMs - 10000)) / 1000.0 + limit;   // [limit-617] r4
        QVERIFY2(double(over) <= bound, qPrintable(QStringLiteral("beyond the limit %1 KiB, at most %2").arg(over / 1024).arg(qint64(bound / 1024))));
    }

    // [limit-617] r2 the hold of BitTorrent's late reports is for uploads only: downloads have no reports of flows (a
    // plugin that reported them anyway is not held for). Its download reports stop beside 4 eD2k downloads that want
    // more at 128 KiB/s: within a second they get the whole limit
    void btDownloadsNotHeld()
    {
        CoreRateLimiter l(nullptr);
        const double limit = 128 * 1024.0;
        l.setLimits(int(limit), 0);
        QElapsedTimer t;
        t.start();
        int budget = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0;
        int keys[4] = {};
        QList<qint64> others(80, 0);
        while (t.elapsed() < 7500) {
            const qint64 now = t.elapsed();
            if (now < 4000 && now - lastBt >= 100) {
                const qint64 n = qint64(double(budget) * double(now - lastBt) / 1000.0);
                l.accountTraffic(RateLimiter::Down, Net::BitTorrent, n, n);
                l.reportFlows(RateLimiter::Down, Net::BitTorrent, 4);
                l.reportWaiting(RateLimiter::Down, Net::BitTorrent, 65536);
                lastBt = now;
            }
            if (now - lastPoll >= 200) {
                budget = l.budgetBps(RateLimiter::Down, Net::BitTorrent);
                lastPoll = now;
            }
            for (int &k : keys) others[int(now / 100)] += l.acquireFlow(RateLimiter::Down, Net::ED2K, &k, 4096);
            QThread::msleep(2);
        }
        auto kbs = [&](int fromMs, int toMs) {
            qint64 n = 0;
            for (int i = fromMs / 100; i < toMs / 100; ++i) n += others[i];
            return double(n) / ((toMs - fromMs) / 1000.0) / 1024;
        };
        qInfo("DOWNHOLD the 4 eD2k downloads: 2 to 4 s %.1f, 5 to 7 s %.1f of %.0f KiB/s", kbs(2000, 4000), kbs(5000, 7000), limit / 1024);
        QVERIFY2(kbs(5000, 7000) >= 0.9 * limit / 1024, "BitTorrent's silent downloads were held for");
    }
};

QTEST_GUILESS_MAIN(TestRateLimiter)
#include "tst_ratelimiter.moc"
