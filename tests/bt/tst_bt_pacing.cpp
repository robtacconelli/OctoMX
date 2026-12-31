// SPDX-License-Identifier: GPL-3.0-or-later
// [bw-2] The rule for what libtorrent keeps in flight under a speed limit (bt_pacing.h), and that
// without a limit libtorrent's own defaults are back. Pure functions, no network. The running
// session (a limit changed while transferring, switched off again) is covered by tst_bt_limits. [flakes-618] r2 and the
// bookkeeping of the sources a torrent wakes when it downloads again (ClosedSources).
#include <QtTest/QTest>

#include <libtorrent/settings_pack.hpp>

#include "bt_common.h"
#include "bt_pacing.h"

using namespace mx::bt;
namespace lt = libtorrent;

class TstBtPacing : public QObject {
    Q_OBJECT
private slots:
    void queueScalesWithTheLimit()
    {
        QCOMPARE(pacedQueueBlocks(0, 1, 500), -1);                     // no limit: libtorrent decides
        QCOMPARE(pacedQueueBlocks(300 * 1024, 1, 500), 2);             // 0.12 s of 300 KiB/s = 2.25 blocks
        QCOMPARE(pacedQueueBlocks(1000 * 1024, 1, 500), 8);            // 7.5 blocks
        QCOMPARE(pacedQueueBlocks(5000 * 1024, 1, 500), 38);           // 37.5 blocks: 600 KB in flight
        QCOMPARE(pacedQueueBlocks(5000 * 1024, 4, 500), 9);            // split among the peers
        QCOMPARE(pacedQueueBlocks(300 * 1024, 30, 500), kMinQueueBlocks);   // never below 2 blocks
        QCOMPARE(pacedQueueBlocks(1 << 30, 1, 250), 250);              // never above the peer's own limit
        // the in-flight time follows the round trip
        QCOMPARE(pacedQueueBlocks(2000 * 1024, 1, 500, 0.24), 30);
        QCOMPARE(pacedSendBuffer(0, 1, 500 * 1024), -1);
        QCOMPARE(pacedSendBuffer(50 * 1024, 1, 500 * 1024), 16 * 1024);     // at least one block
        QCOMPARE(pacedSendBuffer(5000 * 1024, 2, 500 * 1024), int(0.12 * 5000 * 1024 / 2));
    }

    void inflightFollowsTheRoundTrip()
    {
        const double b = 2000 * 1024;
        QVERIFY(adaptInflight(0.12, 0.7 * b, b) > 0.12);   // under the budget: the round trip limits, longer pipe
        QVERIFY(adaptInflight(0.3, b, b) < 0.3);           // at the budget: look for a shorter one
        QCOMPARE(adaptInflight(0.2, 0.95 * b, b), 0.2);    // in between: keep it
        QCOMPARE(adaptInflight(kInflightMaxSec, 0.1 * b, b), kInflightMaxSec);
        QCOMPARE(adaptInflight(kInflightMinSec, b, b), kInflightMinSec);
        // a peer 0.2 s away (the pipe must hold 0.2 s of the budget): it settles near 0.2 s and the
        // rate stays above 90 % on average
        double k = kInflightSec, sum = 0;
        for (int i = 0; i < 60; ++i) {
            const double rate = qMin(1.0, k / 0.2) * b;
            if (i >= 20) sum += rate;
            k = adaptInflight(k, rate, b);
        }
        QVERIFY2(k >= 0.17 && k <= 0.3, qPrintable(QString::number(k)));
        QVERIFY2(sum / 40 > 0.9 * b, qPrintable(QString::number(sum / 40 / b)));
    }

    void defaultsWithoutALimit()
    {
        const lt::settings_pack def = lt::default_settings();
        lt::settings_pack off;
        applyRatePacing(off, 0, 0, 1);
        for (int key : {int(lt::settings_pack::tick_interval), int(lt::settings_pack::request_queue_time),
                        int(lt::settings_pack::max_out_request_queue), int(lt::settings_pack::send_buffer_watermark)})
            QCOMPARE(off.get_int(key), def.get_int(key));
        lt::settings_pack on;
        applyRatePacing(on, 300 * 1024, 50 * 1024, 2);
        QCOMPARE(on.get_int(lt::settings_pack::tick_interval), 100);
        QCOMPARE(on.get_int(lt::settings_pack::request_queue_time), 1);
        QCOMPARE(on.get_int(lt::settings_pack::max_out_request_queue), def.get_int(lt::settings_pack::max_out_request_queue));
        QCOMPARE(on.get_int(lt::settings_pack::send_buffer_watermark), 16 * 1024);
        // an upload limit alone: the tick is short, the download queue is libtorrent's
        lt::settings_pack up;
        applyRatePacing(up, 0, 50 * 1024, 1);
        QCOMPARE(up.get_int(lt::settings_pack::tick_interval), 100);
        QCOMPARE(up.get_int(lt::settings_pack::request_queue_time), def.get_int(lt::settings_pack::request_queue_time));
    }

    // [flakes-618] r2 the sources noted while a torrent was finished without being a seed (ClosedSources): the newest kKept,
    // none older than libtorrent's wait. Before: the first 64 were kept and the newer ones dropped (a seed that closed in
    // the last minute before a file was ticked was not noted on a torrent finished for long)
    void closedSourcesKeepTheNewest()
    {
        using namespace std::chrono_literals;
        ClosedSources c;
        const auto t0 = ClosedSources::Clock::now();
        const lt::address addr = lt::make_address_v4("198.51.100.7");
        int peers[80] = {};
        for (int i = 0; i < 70; ++i) c.closed(&peers[i], addr, t0 + std::chrono::milliseconds(100 * i), 60s);
        QCOMPARE(c.size(), ClosedSources::kKept);
        const auto got = c.take(t0 + 8s, 60s);
        QCOMPARE(got.size(), ClosedSources::kKept);
        QVERIFY2(got.back().peer == &peers[69], "the newest source was not kept");
        QVERIFY2(got.front().peer == &peers[70 - int(ClosedSources::kKept)], "not the oldest went");
        QVERIFY(c.empty());
        // older than libtorrent's wait: dropped when another comes, and never given
        c.closed(&peers[0], addr, t0, 60s);
        c.closed(&peers[1], addr, t0 + 61s, 60s);
        QCOMPARE(c.size(), std::size_t(1));
        c.closed(&peers[2], addr, t0 + 62s, 60s);
        const auto late = c.take(t0 + 125s, 60s);
        QVERIFY2(late.empty(), "a source older than libtorrent's own wait was given");
    }

    // [flakes-618] r2 a source woken is not woken again for kWakeAgain (a torrent whose finished state flips by itself dialled
    // the same seed at every flip); one entry taken by another peer (the same entry, another address) is another source
    void closedSourcesWakeOncePer15s()
    {
        using namespace std::chrono_literals;
        ClosedSources c;
        const auto t0 = ClosedSources::Clock::now();
        const lt::address a1 = lt::make_address_v4("198.51.100.7"), a2 = lt::make_address_v4("198.51.100.8");
        int seed = 0;
        c.closed(&seed, a1, t0, 60s);
        auto got = c.take(t0 + 1s, 60s);
        QCOMPARE(got.size(), std::size_t(1));
        c.woken(&seed, a1, t0 + 1s);
        c.closed(&seed, a1, t0 + 3s, 60s);   // it turned upload-only again, the seed closed
        QVERIFY2(c.take(t0 + 5s, 60s).empty(), "the same seed woken again 4 s later");
        c.closed(&seed, a1, t0 + 10s, 60s);
        c.closed(&seed, a2, t0 + 10s, 60s);   // the entry freed and taken by another peer
        got = c.take(t0 + 12s, 60s);
        QCOMPARE(got.size(), std::size_t(1));
        QVERIFY2(got.front().addr == a2, "the other peer in the same entry was taken for the one woken");
        c.closed(&seed, a1, t0 + 15s, 60s);
        got = c.take(t0 + 17s, 60s);
        QCOMPARE(got.size(), std::size_t(1));   // 16 s after it was woken: again
        // the same source noted twice is one
        ClosedSources d;
        d.closed(&seed, a1, t0, 60s);
        d.closed(&seed, a1, t0 + 1s, 60s);
        QCOMPARE(d.size(), std::size_t(1));
    }
};

QTEST_GUILESS_MAIN(TstBtPacing)
#include "tst_bt_pacing.moc"
