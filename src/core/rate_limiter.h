// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX core: global up/down token buckets (mx::RateLimiter) with per-network accounting.
// Limits: mx::bwlimit::inForce() (mx/bandwidth_limits.h): bandwidth/downLimitKBs + upLimitKBs, or
// the scheduled ones inside a schedule window (unless the user changed the normal limits during
// that window); re-evaluated on every bandwidth/ setting change and at each schedule boundary.
// Thread-safe: acquire()/account() may be called from any thread.
//
// [bw-1] One shared budget per direction:
//   * acquire() / acquireFor(): file transfers of eD2k, Gnutella, HTTP and the overlay take tokens
//     before they move bytes (and remember them as "granted");
//   * accountTraffic(): wire bytes beyond what was granted (Kad / UDP packets, protocol messages,
//     anything not throttled) are charged to the same bucket, which may go into debt (at most two
//     seconds), so throttled transfers back off and the total stays within the limit;
//   * BitTorrent (libtorrent limits itself) gets budgetBps(); its accounted bytes are charged up to
//     that budget (what goes beyond it is LAN traffic in libtorrent's unlimited local class, or
//     DHT / tracker packets);
//   * exempt(peer) / accountExempt(): LAN peers while bandwidth/limitLan is off.
//   * [eng-1] never starved: while the bucket is empty, acquire() still grants a small amount
//     (kTrickleBytes at most every kTrickleMs per direction) into the bucket's debt, so the protocol
//     messages of a network that had no traffic yet (a hello, a hash set request, a file list) get
//     through while another network uses the whole limit; the debt keeps the long-run total at it.
// [bw-2] Second by second, not only on average:
//   * the bucket refills smoothly and holds at most kSliceMs (100 ms) of the limit, so nobody can
//     take a whole second's allowance at once after a pause (it held one second before: a network
//     that came back got a second's worth in one read, on top of what the others moved);
//   * every 100 ms (a "slice", computed when the limiter is next used) each network's rate is
//     measured (granted + charged bytes, averaged over about half a second) and the limit is shared
//     max-min fairly: a network that wants more than it gets ("hungry": acquire() had to refuse it in
//     the last kHungryMs; BitTorrent: libtorrent's queue of what waits for its budget was long in the last kHungryMs,
//     or it uses at least 85 % of its budget, or ([flakes-618] r2, r3) it was hungry for any of these reasons in the
//     last kHungryMs, still uses kBtGraceUse of its budget and its last report came short: under kBtGraceUse of it)
//     may get an equal share, one
//     that is satisfied keeps what it uses plus a margin, the rest goes to the hungry ones;
//   * while another network is hungry, acquireFor() gives a network no more than its share (its own
//     small bucket refilled at its share); while nobody else wants more, the whole bucket is open to
//     it, so no throughput is lost;
//   * BitTorrent's budget moves halfway to its share every slice (a stable share that changes
//     gradually, a joining network gets its share within about half a second).
// [limit-616] Shared among the uploads, not among the networks: a plugin names each upload in acquireFlow() (its
//   connection), libtorrent says how many peers take data (reportFlows). The max-min fair sharing of [bw-2] runs over
//   these flows: one that wants more (refused in the last kHungryMs) may get an equal part of the limit, one that
//   does not (its client takes less, it waits for a request) keeps what it moves plus a margin; a network's share is
//   the sum of its flows' parts (traffic of a network that names no flow is one flow). So one Gnutella upload beside
//   three eD2k uploads gets a quarter, not half; each network spreads its share over its uploads in turns.
// [limit-617] r2 BitTorrent's uploads (libtorrent limits itself and reports afterwards, every 100 ms):
//   * a report that comes late (a loaded machine: up to 4 s seen) is waited for, however late: its rate, its parts, its
//     "wants more" and its reservation are held as of its last report, because libtorrent goes on moving what it was
//     handed meanwhile. Only reportEnd() (the plugin stops, its rates are set by hand, it goes away) ends that at once;
//     with no report for kBtLostMs (a worker that hangs for good) it ends too, logged once;
//   * everything it moved beyond its reservation is its own debt (btOwed): it is handed less until it is paid, out of
//     its own reservation, so the other networks never pay for its late lumps.
//   * [flakes-618] a slice in which no report came at all is held the same way, not only one after 150 ms of silence
//     (its reports and the slices both come every 100 ms or so): its rate is read over the time the next report
//     covers, with whatever was charged to it meanwhile (an I2P session's own bytes, which come on their own timer);
//     its rate, its parts and its "wants more" are held. [flakes-618] r3 its reservation is not: only after 150 ms
//     does what it did not use stay reserved (slice()). Before that what goes back is what lies beyond 300 ms of its
//     rate (a report every 100 ms is paid from less), and a report that then brings more than is left reserved is
//     its own debt (btOwed), not the others' tokens.
#pragma once

#include <QtCore/QDateTime>
#include <QtCore/QHash>
#include <QtCore/QMutex>
#include <QtCore/QObject>
#include <QtCore/QTime>
#include <QtCore/QTimer>

#include <QtCore/QElapsedTimer>
#include <array>
#include <deque>
#include <atomic>

#include "mx/bandwidth_limits.h"
#include "mx/plugin.h"

namespace mx {

class CoreRateLimiter : public QObject, public RateLimiter {
    Q_OBJECT
public:
    explicit CoreRateLimiter(Settings *settings, QObject *parent = nullptr);

    qint64 acquire(Dir d, qint64 bytes) override;
    qint64 acquireFor(Dir d, Net net, qint64 bytes) override;   // [bw-2] fair share per network
    qint64 acquireFlow(Dir d, Net net, const void *flow, qint64 bytes) override;   // [limit-616] per upload
    void reportFlows(Dir d, Net net, int flows) override;                          // [limit-616]
    void reportEnd(Dir d, Net net) override;                                       // [limit-617] r2
    int wantingFlows(Dir d, Net except) const override;                            // [limit-616] r2
    int flowShareBps(Dir d, Net net, const void *flow) const override;             // [limit-616] r2
    int evenPartBps(Dir d) const override;                                         // [ed2kslots-617] r2
    void reportWaiting(Dir d, Net net, qint64 bytes) override;    // [bw-2] libtorrent's queued bytes
    void account(Dir d, Net net, qint64 bytes) override;
    void accountTraffic(Dir d, Net net, qint64 wireBytes, qint64 payloadBytes) override;
    int limitBps(Dir d) const override;
    int budgetBps(Dir d, Net net) const override;
    int uploadNetworks() const override;   // [limit-616] networks that moved upload data through the limit (last 10 s)
    bool exempt(const QHostAddress &peer) const override;
    void accountExempt(Dir d, Net net, qint64 wireBytes, qint64 payloadBytes) override;
    void unaccount(Dir d, Net net, qint64 wireBytes, qint64 payloadBytes) override;   // [ed2kslots-617] r2

    void setLimits(int downBps, int upBps);       // 0 = unlimited (tests / manual override)
    void setLimitLan(bool on) { m_limitLan = on; }
    void reloadFromSettings();                    // applies limits + schedule now
    static bool scheduleActive(const QTime &now, int dayOfWeek, const QString &start, const QString &end, int daysMask);
    bwlimit::InForce inForce() const;             // what reloadFromSettings() applied last

    // Totals of everything accounted (bytes since construction).
    qint64 total(Dir d) const;
    qint64 total(Dir d, Net net) const;
    // File-data part of the totals (accountTraffic payloadBytes).
    qint64 payloadTotal(Dir d) const;
    qint64 payloadTotal(Dir d, Net net) const;
    // [bw-1] bytes charged to the shared budget (acquired + charged), and exempt (LAN) bytes
    qint64 chargedTotal(Dir d) const;
    qint64 exemptTotal(Dir d) const;
    // [i69b-618] r3 tests (MX_TEST_HOOKS builds): how often the running sum of waitingOwn() was checked against the loop
    // over every flow, how often it was under it (then the spare tokens would have been too many), and by how much it
    // was over it at most, in parts of the bucket (spare tokens that the rule would give and the sum did not)
    struct WaitCheck {
        qint64 checks = 0, under = 0;
        double overMax = 0;
    };
    WaitCheck waitChecks() const;
    // [i69b-618] r4 tests (MX_TEST_HOOKS builds): the limiter's clock set by hand, in ns from the limiter's start (ns < 0:
    // the real clock again). Rows that compute exact windows run with it in no time and the same every run. A no-op in
    // builds without the hooks
    void setTestClockNs(qint64 ns);
    static constexpr int kNets = 16;              // > every mx::Net value
    static constexpr int kTrickleBytes = 1500;    // [eng-1] see the head of this file
    static constexpr int kTrickleMs = 250;
    static constexpr int kSliceMs = 100;          // [bw-2] bucket depth and share update interval
    static constexpr int kCatchUpMs = 300;        // [i69b-618] r2 a late turn is made up for up to this long (capacityAt())
    static constexpr int kBtCalmMs = 1000;        // [i69b-618] no spare tokens this long after BitTorrent was late or sent less
    static constexpr int kBtToldMs = 1000;        // [i69b-618] r5 libtorrent may still move at a budget it was told this long ago
    // [i69b-618] r3 what went out in the last second (take()'s grants and every charged byte) is held to kWinCap times
    // the limit: the worst second as the router sees it, whatever the catch-up of late turns or the spare tokens give.
    // [i69b-618] r4 counted EXACTLY (each grant with its time, Bucket::win), so every exact second holds at most that:
    // the last grant in it saw all of it. In bins of 50 ms (r3: 20, 950 to 1000 ms) a burst in the bin that had just left
    // was in no bin and still in the exact second, two bursts in one second, 1.21 to 1.26 times the limit (tst_uplimit
    // revI69Cap); with 21 bins (1000 to 1050 ms) turns every 250 ms counted the turn of a second ago as well and the first
    // upload to ask took all (tst_uplimit lateTurns: 267, 5, 2 and 0 KiB/s, their parts 75)
    static constexpr int kWinMs = 1000;
    static constexpr int kWinPartMs = 50;         // a charge for a longer time (BitTorrent's report) in parts of 50 ms
    static constexpr double kWinCap = 1.15;
    static constexpr int kHungryMs = 300;         // [bw-2] "wants more" lasts this long after a refusal
    // [flakes-618] r2 BitTorrent's upload "wants more" lasts kHungryMs too, but only while its rate is at least this part
    // of its budget, and (r3) only after a report that read under this part of it (slice(), take()): see there
    static constexpr double kBtGraceUse = 0.7;
    // Called once per second by the BandwidthService: rolls the per-network "last second" counters.
    void tick();
    // [bw-2] the share of every network now (bytes/s; tests, diagnostics); runs the slice first
    int shareBps(Dir d, Net net);
    int flowCount(Dir d, Net net);   // [limit-616] its flows that want more now (tests, diagnostics)
    // [limit-617] r2 BitTorrent's upload reports may be late, never "ended" by a timer: its last report holds until the
    // next one or reportEnd(). Only if none comes for this long (a worker that hangs for good) its part is freed, logged
    // once. Tests may shorten it. [limit-617] r3 10 s (was 30): 2.5 times the longest stall of a loaded machine seen (4 s).
    // A watchdog that fires falsely costs little: what libtorrent moved meanwhile comes in its next report and is its
    // own debt (btLost). One that waits too long costs much: its part unused by anybody (at 480 KiB/s with 8 peers
    // beside one eD2k upload: about 400 KiB every second)
    static constexpr int kBtLostMs = 10000;
    void setBtLostMs(int ms) { m_btLostNs = qint64(qMax(1, ms)) * 1000000; }
    double btOwed() const;   // [limit-617] r2 what BitTorrent owes the upload limit now (bytes; tests)

signals:
    void limitsChanged(int downBps, int upBps);

private:
    struct NetState {             // [bw-2] one network in one direction
        double rate = 0;          // bytes/s it was granted or charged, averaged over ~0.5 s
        qint64 slice = 0;         // bytes granted / charged in the current slice
        qint64 wantNs = -(qint64(1) << 60);   // last time acquireFor() could not give all it asked
        double share = 0;         // its fair share (bytes/s), set every slice
        double tokens = 0;        // its own bucket, refilled at `share`
        qint64 tokensNs = 0;
        bool active = false;      // took part in the last share computation
        qint64 moved = 0;         // [limit-616] every byte granted or charged, for the upload log line
        qint64 gotNs = -(qint64(1) << 60);   // [limit-616] its last grant (the trickle is for one that got nothing)
        int hungryFlows = 0;      // [limit-616] its flows that wanted more in the last slice
        int reportedFlows = 0;    // [limit-616] reportFlows() (libtorrent's peers that take data)
        qint64 reportedNs = -(qint64(1) << 60);
        int zeroReports = 0;      // [limit-617] reports of no peer with requests in a row
        double lateSecs = 0;      // [limit-617] slices its reports were late for (its rate is held meanwhile)
        qint64 lateBytes = 0;     // [flakes-618] r2 and what was charged to it in those slices (an I2P session's own bytes)
        int heldFlows = 0;        // [limit-616] r2b its uploads when it last wanted more with two or more, for kBtHoldNs
        qint64 heldNs = -(qint64(1) << 60);
        qint64 turnGapSum = 0, turnGapMax = 0, turnGaps = 0;   // [i69b-618] r2 its uploads' turns after a refusal, for the log
    };
    struct Flow {                 // [limit-616] one upload of acquireFlow()
        qint64 slice = 0;         // granted in the current slice
        double rate = 0;          // averaged like NetState::rate
        qint64 wantNs = -(qint64(1) << 60);
        qint64 seenNs = 0;
        double share = 0;         // its part, set every slice (0: none yet)
        double tokens = 0;        // its own bucket, refilled at `share`, while two flows or more want more
        qint64 tokensNs = 0;
        qint64 spareSlice = 0;    // [i69b-618] of take()'s spare tokens in the current slice
        double spareRate = 0;     //            averaged like rate
        qint64 spareNs = -(qint64(1) << 60);   // last took some, or waited for the others
        bool waiting = false;     // [i69b-618] r3 counted in Bucket::waitA (refused at its last ask, waitSet())
        double waitTerm = 0;      //            its term there, and its share then
        double waitShare = 0;
        bool late = false;        //            and in Bucket::lateA (its turn late at the last count, lateOwn())
        double lateTerm = 0;
    };
    struct Bucket {
        qint64 rate = 0;      // bytes/s, 0 = unlimited
        double tokens = 0;    // may be negative (debt of charged traffic), >= -maxDebt()
        qint64 lastNs = 0;
        double granted = 0;   // acquired, not yet seen in accountTraffic()
        // BitTorrent
        double btBudget = 0;        // its budget (moves towards its share every slice)
        double btPeak = 0;          // [bw-2] the highest budget of the last 500 ms (charged at that rate)
        qint64 btPeakNs = 0;
        double btReserved = 0;      // [bw-2] reserved for libtorrent's bytes, not yet reported
        double btOwed = 0;          // [limit-617] uploads: what it moved beyond its reservation, paid back by itself
        bool up = false;            // [limit-617] r2 the upload bucket: the hold, the debt, the small-limit floor are for uploads
        bool btGone = true;         // [limit-617] r2 its upload reports ended (reportEnd(), lost) or never came: nothing held
        bool btLostLogged = false;  // [limit-617] r2 the line of reports lost, once
        bool btLost = false;        // [limit-617] r3 ended by the watchdog, not by the plugin: what still comes is its debt
        qint64 btActualSlice = 0;   // [bw-2] all of libtorrent's bytes in this slice (not capped)
        qint64 btActualTotal = 0;   // [limit-616] all of them, for the upload log line
        double btActualRate = 0;    //        averaged over about a second
        double btTrim = 1.0;        //        what libtorrent is handed: budget x trim (0.9 to 1)
        double btAllow = 0;         // how much BitTorrent traffic may still be charged
        double btHanded = 0;        // [limit-616] r2 handed in whole blocks for a 2 s turn from btBlockNs (uploads)
        double btBlockCarry = 0;    // r2b bytes handed beyond its budget in the turns so far (below: negative), taken back
        double btPlanWant = 0;      // r2b the budget the turn was planned for
        qint64 btBlockNs = -1;
        qint64 btHungryNs = -(qint64(1) << 60);   // r2b it was last hungry (whole-block turns keep that for 3 s)
        // [flakes-618] r3 BitTorrent's last reading (a slice with its report) was under kBtGraceUse of its budget: only
        // then has it the grace of kBtGraceUse (slice(), take())
        bool btShortRead = false;
        qint64 btAllowNs = 0;
        // [i69b-618] r5 uploads: what budgetBps() told libtorrent last, the highest of the last kBtToldMs, and what it may
        // still move by them (accountTraffic(): beyond that its bytes are its debt)
        double btTold = 0, btToldPeak = 0, btToldAllow = 0;
        qint64 btToldPeakNs = 0;
        qint64 charged = 0;         // cumulative bytes charged (acquire + charge)
        qint64 btCharged = 0;       // the BitTorrent part of it
        qint64 denied = 0;          // cumulative bytes acquire() could not give
        qint64 trickleNs = 0;       // [eng-1] last small grant made while the bucket was empty
        qint64 sliceNs = 0;         // [bw-2] start of the current slice
        std::array<NetState, kNets> nets{};
        std::array<QHash<quintptr, Flow>, kNets> flows;   // [limit-616]
        int hungryFlows = 0;                               // [limit-616] all networks' flows that want more
        double evenPart = 0;                               // [ed2kslots-617] r2 evenPartBps()
        std::array<QHash<quintptr, qint64>, kNets> members;   //                the flows' last turns (ns), for it
        bool btWants = false;                              // [i69b-618] BitTorrent wants more or was late lately (slice()): no spare
        qint64 btLateNs = -(qint64(1) << 60);              //            its reports were last late (slice())
        qint64 btDropNs = -(qint64(1) << 60);              //            it last sent less or stopped (slice(), reportFlows())
        double btGiven = 0;                                //            its reservations given back lately (slice())
        qint64 btGivenNs = 0;
        double spareFloor = 1e18;                          //            the least spareRate of the flows that take them
        qint64 takeNs = 0;                                 // [i69b-618] r2 the last take() (capacityAt())
        qint64 heldNs = -(qint64(1) << 60);                //            the last one that was refused
        qint64 roomNs = -(qint64(1) << 60);                //            the last refill with more room than 100 ms
        // [i69b-618] r3 waitingOwn() as a running sum: waitA + waitS x (now - waitBaseNs) (waitRecount(), waitSet())
        double waitA = 0, waitS = 0, lateA = 0, lateS = 0;
        qint64 waitBaseNs = 0;
        // [i69b-618] r4 what went out in the last kWinMs, each part with its time (oldest first; winSum(), winAdd()), and
        // its sum
        struct WinPart {
            qint64 ns;
            double bytes;
        };
        std::deque<WinPart> win;
        double winTotal = 0;
        qint64 capNs = -(qint64(1) << 60);                 //            the cap last held (refill())
        double capacity() const { return qMax<double>(double(rate) * kSliceMs / 1000.0, 3000.0); }   // [bw-2] 100 ms
        double maxDebt() const { return 2.0 * qMax<double>(double(rate), 4096.0); }                 // two seconds
    };
    void refill(Bucket &b, qint64 nowNs);
    static double catchUpSecs(qint64 gapNs);                    // [i69b-618] r2 a late turn's time, bounded
    static double capacityAt(const Bucket &b, qint64 nowNs);    //            the bucket's room after a late turn
    static double roomAt(const Bucket &b, qint64 nowNs);        // [i69b-618] r3 that, or 100 ms beside what late uploads own
    static double waitingOwn(const Bucket &b, qint64 nowNs, const Flow *except);   // what late uploads own meanwhile
    static double waitOwnOf(const Flow &f, qint64 nowNs);       // [i69b-618] r3 one flow's part of it (0: not waiting)
    static double lateOwn(const Bucket &b, qint64 nowNs);       //            of the late ones, beyond 100 ms of their parts
    static double waitingOwnLoop(const Bucket &b, qint64 nowNs, const Flow *except);   //  the same, over every flow
    static void waitRecount(Bucket &b, qint64 nowNs);           //            the running sum anew (slice())
    static void waitSet(Bucket &b, Flow &f, qint64 nowNs, bool waits);   // a flow's term after take()
    static double winSum(Bucket &b, qint64 nowNs);              // [i69b-618] r3 what went out in the last second
    static void winAdd(Bucket &b, qint64 nowNs, double bytes, qint64 sinceNs);   //  bytes that went out since sinceNs
    static void winPut(Bucket &b, qint64 atNs, double bytes);   //  r4 one part, in its place
    void slice(Bucket &b, qint64 nowNs) const;         // [bw-2] rates, hungry flags, shares
    static double handedBt(Bucket &b, qint64 nowNs);   // [limit-616] r2 the budget libtorrent is given
    static void endBt(Bucket &b);                      // [limit-617] r2 its upload reports ended
    qint64 take(Bucket &b, int net, qint64 bytes, qint64 nowNs, quintptr flow = 0);
    void addTotals(Dir d, Net net, qint64 wireBytes, qint64 payloadBytes);
    void scheduleNextReload(const bwlimit::InForce &f);
    QString uploadLine(qint64 nowNs);   // [limit-616] the upload log line of tick()

    Settings *m_settings;
    mutable QMutex m_mutex;
    mutable Bucket m_buckets[2];   // mutable: budgetBps() runs a due slice first
    WaitCheck m_waitCheck;   // [i69b-618] r3 waitChecks()
    QElapsedTimer m_clock;
    qint64 clockNs() const;   // [i69b-618] r4 m_clock, or the tests' clock (setTestClockNs())
    std::atomic<qint64> m_testNs{-1};
    qint64 m_waitTick = 0;    // [i69b-618] r4 every kWaitCheckEvery-th take() checks waitingOwn() against the loop
    static constexpr int kWaitCheckEvery = 16;
    std::array<std::atomic<qint64>, 2 * kNets> m_totals{};
    std::array<std::atomic<qint64>, 2 * kNets> m_payload{};
    std::array<qint64, 2 * kNets> m_lastTick{};
    std::array<std::atomic<qint64>, 2 * kNets> m_lastSecond{};
    std::array<std::atomic<qint64>, 2> m_exempt{};
    std::atomic<bool> m_limitLan{false};
    bwlimit::InForce m_inForce;
    QTimer m_scheduleTimer;
    // [limit-616] the upload log line: every 10th tick, the counters of the last one
    int m_logTicks = 0;
    qint64 m_logNs = 0, m_logDenied = 0, m_logBtSent = 0;
    std::array<qint64, kNets> m_logMoved{};
    int m_uploadNets = 0;
    qint64 m_btLostNs = qint64(kBtLostMs) * 1000000;   // [limit-617] r2
};

} // namespace mx
