// SPDX-License-Identifier: GPL-3.0-or-later
// [limit-616] The one upload limit shared among the UPLOADS that want data, whatever their network. Uploads of eD2k,
// Gnutella, Soulseek, ed3k, the OctoMX network and BitTorrent at once under the core's CoreRateLimiter, each to a
// downloader of the test on 127.0.0.1 (tests/uplimit/fx_*.cpp). Measured in 250 ms steps from what each downloader
// received; checked with ratios only (a loaded machine, wine):
//   * every upload that can take its share gets about the same (smallest/largest), whatever its network;
//   * an upload that takes less (a slow reader) leaves the rest to the others at once;
//   * none goes without data for more than about a second while the others send;
//   * what the limiter let through (all networks) stays at the limit;
//   * an upload exempt from the limit (a LAN peer) takes nothing from the limited ones.
#include "uplimit_fixture.h"

#include <optional>

#include "core/rate_limiter.h"
#include "mx/upload_slots.h"   // [rev-limit-616]
#include "mx/upload_stall.h"   // [ed2kslots-617] r2 the slow rule's times
#include "../slots_timeline.h"

#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QMutex>
#include <QtCore/QProcess>   // [rev-ed2kslots-617]
#include <QtCore/QSet>
#include <QtCore/QStandardPaths>
#include <QtCore/QRegularExpression>
#include <QtCore/QScopeGuard>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtTest/QtTest>

#include <algorithm>
#include <ctime>
#include <functional>
#include <numeric>
#include <vector>

using namespace uplimit;

namespace {

// the core's limiter; 127.0.0.1 limited like the internet, the exempt address (fx: a LAN peer) exempt
struct Lim : mx::CoreRateLimiter {
    qint64 upAsks = 0;
    Lim() : mx::CoreRateLimiter(nullptr) { setLimitLan(true); }
    bool exempt(const QHostAddress &peer) const override { return peer.isEqual(exemptAddress(), QHostAddress::ConvertV4MappedToIPv4); }
    qint64 acquireFor(Dir d, mx::Net net, qint64 bytes) override
    {
        if (d == Up) ++upAsks;
        return mx::CoreRateLimiter::acquireFor(d, net, bytes);
    }
    // [limit-616] r2b the mutant of the starvation check (MX_UPLIMIT_MUTANT_STARVE): eD2k's uploads get nothing from
    // starveFromMs for 5 s (the row then has one eD2k upload)
    QElapsedTimer clock;
    qint64 starveFromMs = -1;
    // [ed2kslots-617] r3 the limiter holds ONE eD2k upload back, as while it pays back a debt: the first eD2k flow that
    // asks gets at most holdBps (it still asks for all it wants: it counts in the even part and wants more)
    qint64 holdBps = 0;
    const void *heldFlow = nullptr;
    double heldTokens = 0;
    qint64 heldAtMs = -1;
    qint64 acquireFlow(Dir d, mx::Net net, const void *flow, qint64 bytes) override
    {
        if (d == Up && net == mx::Net::ED2K && starveFromMs >= 0 && clock.elapsed() >= starveFromMs && clock.elapsed() < starveFromMs + 5000)
            return 0;
        if (d == Up && net == mx::Net::ED2K && holdBps > 0) {
            if (!heldFlow) heldFlow = flow;
            if (flow == heldFlow) {
                const qint64 now = clock.elapsed();
                if (heldAtMs >= 0) heldTokens = qMin(16384.0, heldTokens + double(holdBps) * double(now - heldAtMs) / 1000.0);
                heldAtMs = now;
                const qint64 got = mx::CoreRateLimiter::acquireFlow(d, net, flow, qMin<qint64>(bytes, qint64(heldTokens)));
                heldTokens -= double(got);
                return got;
            }
        }
        return mx::CoreRateLimiter::acquireFlow(d, net, flow, bytes);
    }
    // [rev-limit-617] a REAL gap of BitTorrent's uploads (MX_REV617_BT_GAP): from btGapFromMs it is handed 1 KiB/s for
    // 2 s, then the whole limit for 1 s (libtorrent then moves what it can at once), then its budget again. Its
    // downloaders really get nothing for 2 s and then a lump: the starvation check must still see the gap
    // (MX_REV617_BT_GAP=2: the whole limit for 2 s after the gap). The seeder's own BitTorrent bytes in the gap are logged
    // [rev-limit-617 r2] MX_REV617_BT_GAP_LEN: the gap's length in ms (2000)
    qint64 btGapFromMs = -1, btBurstMs = 1000, btGapLenMs = 2000;
    mutable qint64 btGapWire[2] = {-1, -1};
    // [rev-limit-617 r3] MX_REV617R3_BT_SCALE: BitTorrent is handed only this part of its budget all along (an unfairness
    // between the networks that the judge must see)
    const double btScale = qEnvironmentVariableIsSet("MX_REV617R3_BT_SCALE") ? qEnvironmentVariable("MX_REV617R3_BT_SCALE").toDouble() : 0;
    int budgetBps(Dir d, mx::Net net) const override
    {
        int b = mx::CoreRateLimiter::budgetBps(d, net);
        if (d == Up && net == mx::Net::BitTorrent && btScale > 0) b = int(b * btScale);
        if (d != Up || net != mx::Net::BitTorrent || btGapFromMs < 0 || !clock.isValid()) return b;
        const qint64 t = clock.elapsed() - btGapFromMs;
        if (t >= 0 && btGapWire[0] < 0) btGapWire[0] = total(Up, mx::Net::BitTorrent);
        if (t >= btGapLenMs && btGapWire[1] < 0) {
            btGapWire[1] = total(Up, mx::Net::BitTorrent);
            qInfo("REV617 btGap: the seeder's BitTorrent bytes in the %lld ms gap: %lld", btGapLenMs, btGapWire[1] - btGapWire[0]);
        }
        if (t >= 0 && t < btGapLenMs) return 1024;
        if (t >= btGapLenMs && t < btGapLenMs + btBurstMs) return limitBps(Up);
        return b;
    }
    // [limit-617] r4 BitTorrent's reports to the limiter come LATE (holdBt()): what the seeder's plugin tells it (its
    // bytes, its peers, its queue) waits for ms, then comes at once, in order; as on a machine whose main thread was
    // busy. libtorrent goes on sending meanwhile
    QMutex heldMutex;
    QElapsedTimer heldClock;
    qint64 heldUntilMs = -1;
    QList<std::function<void()>> held;
    void holdBt(qint64 ms)
    {
        QMutexLocker l(&heldMutex);
        if (!heldClock.isValid()) heldClock.start();
        heldUntilMs = heldClock.elapsed() + ms;
    }
    bool holding(Dir d, mx::Net net, std::function<void()> call)   // true: kept for later
    {
        if (d != Up || net != mx::Net::BitTorrent) return false;
        QList<std::function<void()>> due;
        {
            QMutexLocker l(&heldMutex);
            if (heldUntilMs >= 0 && heldClock.elapsed() < heldUntilMs) {
                held << std::move(call);
                return true;
            }
            heldUntilMs = -1;
            due.swap(held);
        }
        for (const auto &f : due) f();
        return false;
    }
    void accountTraffic(Dir d, mx::Net net, qint64 wire, qint64 payload) override
    {
        if (!holding(d, net, [=] { mx::CoreRateLimiter::accountTraffic(d, net, wire, payload); }))
            mx::CoreRateLimiter::accountTraffic(d, net, wire, payload);
    }
    void reportFlows(Dir d, mx::Net net, int flows) override
    {
        if (!holding(d, net, [=] { mx::CoreRateLimiter::reportFlows(d, net, flows); })) mx::CoreRateLimiter::reportFlows(d, net, flows);
    }
    void reportWaiting(Dir d, mx::Net net, qint64 bytes) override
    {
        if (!holding(d, net, [=] { mx::CoreRateLimiter::reportWaiting(d, net, bytes); })) mx::CoreRateLimiter::reportWaiting(d, net, bytes);
    }
};

enum Kind { Ed2k, Gnut, Slsk, Ed3k, Ovl, Bt1, Bt2 };
struct Want {
    Kind kind;
    int count;
    DownOpts opts = {};
};

std::unique_ptr<Side> make(Kind k)
{
    switch (k) {
    case Ed2k: return makeEd2k();
    case Gnut: return makeGnutella();
    case Slsk: return makeSoulseek();
    case Ed3k: return makeEd3k();
    case Ovl: return makeOverlay();
    case Bt1: return makeBt(1);
    case Bt2: return makeBt(2);
    }
    return {};
}

struct Up {
    QString label;
    Down *d = nullptr;
    DownOpts opts;
    bool coarse = false;   // an external eD2k client: measured from its upload row, once a second ([limit-617] r3 not BitTorrent)
    int unit = 0;          // [limit-616] r2b bytes it moves at once: a 16 KiB block (BitTorrent), a 10 KiB packet (eD2k)
    bool bt = false;
};

struct Result {
    QList<double> avg;        // KiB/s each
    double ratio = 0;         // smallest/largest of the uploads that can take an even share
    double total = 0;         // KiB/s the limiter let through (all networks), over the limit
    double payload = 0;       // KiB/s of file data the limited downloaders received, over the limit
    qint64 starvedMs = 0;     // the longest an upload got under a tenth of an even share, while the others sent
    QString starvedWho;       // [limit-617] which upload, and when (seconds into the measuring)
    QStringList net;          // each upload's network
    QMap<QString, double> netAvg;     // KiB/s of each network's limited uploads
    QMap<QString, double> netRatio;   // smallest/largest inside each network
    double limitKbs = 0;
    qint64 allowMs = 1250;    // [limit-616] r2b the longest gap an upload may have (TstUplimit::starveAllowance)
    QString text;
    // [limit-617] r3 (judgeNets) each network's mean per upload, smallest/largest of those means; smallest/largest inside
    // one torrent (libtorrent's own split; 1 without a torrent of two peers or more); the downloaders' own counts against
    // the seeder's (empty: they agree)
    QMap<QString, double> netMean;
    double netsRatio = 0;
    double torrentRatio = 1;
    QString btCross;
    // [limit-617] r4 each upload against the mean of the others (the smallest of these); the limiter's own count over
    // the steps where BitTorrent's reports kept up with what its seeder sent (chargedKeptSecs of them; 0: none checked)
    double eachRatio = 0;
    double charged = 0, chargedKept = 0, chargedKeptSecs = 0;
};

} // namespace

// [ed2kslots-617] r2 the slow rule's times in its rows: a window of 20 s (5 min), a slot every 6 s (1 min), a hold of 30 s
// (5 min), a memory of 120 s (30 min); the real ones again when the returned guard goes
struct SlowTimesForRows {
    explicit SlowTimesForRows(qint64 windowMs = 20000, qint64 gapMs = 6000, qint64 holdMs = 30000, qint64 rotationMs = 120000)
    {
        mx::SlowTimes t;
        t.windowMs = windowMs;
        t.gapMs = gapMs;
        t.holdMs = holdMs;
        t.rotationMs = rotationMs;
        mx::setSlowTimesForTests(t);
    }
    ~SlowTimesForRows() { mx::setSlowTimesForTests(mx::SlowTimes()); }
    Q_DISABLE_COPY(SlowTimesForRows)
};

class TstUplimit : public QObject {
    Q_OBJECT

    // [limit-617] r4 revLateReports: this many ms into the measuring, BitTorrent's reports come 3 s late, to the limiter
    // (Lim::holdBt()) and from its downloaders (btHoldReports()); -1: never
    qint64 m_lateAtMs = -1;

    // [upwin-617] the warm-up of a row with slow eD2k downloaders: 3 s, or 15 s where the downloaders cannot have an
    // internet line's segments (internetSegmentsWork: Windows, Wine). There the uploader's system takes the 3 blocks a
    // slow client asked for (540 KiB) at once, at the client's part of the limit (7 s at 75 KiB/s of 300), and they
    // reach the client at its speed: measured from 3 s on, the downloaders received 70 to 89 % of what the limiter let
    // through (Wine). The product's share of the limit is the same; the row measures it once those blocks are out
    static int askedAheadSettleMs() { return internetSegmentsWork() ? 3000 : 15000; }

    // the uploads of `wants` under one limit of `kbs`: started, warmed up, then measured for `ms`
    Result measure(const QString &what, int kbs, const QList<Want> &wants, int ms = 10000, int settleMs = 3000)
    {
        Result r;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;   // the BandwidthService's 1 Hz tick
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        std::vector<std::unique_ptr<Side>> sides;
        QList<Up> ups;
        QHash<Kind, Side *> byKind;
        for (const Want &w : wants) {
            Side *s = byKind.value(w.kind);
            if (!s) {
                sides.push_back(make(w.kind));
                s = sides.back().get();
                int nSlots = 0;
                for (const Want &x : wants) nSlots += x.kind == w.kind ? x.count : 0;
                // [rev-ed2kslots-617 r2] MX_REV_ED2K_SLOTS: eD2k's slots (the real clients: fewer slots than clients)
                if (w.kind == Ed2k && qEnvironmentVariableIntValue("MX_REV_ED2K_SLOTS") > 0) nSlots = qEnvironmentVariableIntValue("MX_REV_ED2K_SLOTS");
                else nSlots = qMax(4, nSlots);
                if (!s->start(&lim, root.path() + QStringLiteral("/%1").arg(int(w.kind)), nSlots)) {
                    r.text = QStringLiteral("%1 did not start").arg(QString::fromLatin1(s->name()));
                    return r;
                }
                byKind.insert(w.kind, s);
            }
        }
        // a download limit kept busy by downloads (greedy asks of the given network, as its downloads ask)
        const int downKbs = qEnvironmentVariableIntValue("MX_UPLIMIT_DOWN_KBS");
        lim.setLimits(downKbs * 1024, kbs * 1024);
        QTimer greedy;
        if (downKbs > 0 && qEnvironmentVariableIsSet("MX_UPLIMIT_DOWN_NET")) {
            const mx::Net dn = mx::Net(qEnvironmentVariableIntValue("MX_UPLIMIT_DOWN_NET"));
            connect(&greedy, &QTimer::timeout, &lim, [&lim, dn] {
                const qint64 n = lim.acquireFor(mx::RateLimiter::Down, dn, 64 * 1024);
                if (n > 0) lim.accountTraffic(mx::RateLimiter::Down, dn, n, n);
            });
            greedy.start(5);
        }
        for (const Want &w : wants) {
            Side *s = byKind.value(w.kind);
            for (int i = 0; i < w.count; ++i) {
                Up u;
                u.d = s->add(w.opts);
                if (!u.d) {
                    r.text = QStringLiteral("a %1 download did not start").arg(QString::fromLatin1(s->name()));
                    return r;
                }
                u.opts = w.opts;
                u.coarse = w.opts.external;   // reported once a second; [limit-617] r3 BitTorrent from its seeder, every step
                u.bt = w.kind == Bt1 || w.kind == Bt2;
                u.unit = u.bt ? 16384 : w.kind == Ed2k ? 10240 : 0;
                u.label = QString::fromLatin1(s->name()) + (w.kind == Bt2 ? QStringLiteral(" t%1").arg(w.opts.torrent + 1) : QString())
                          + (w.opts.slowBps ? QStringLiteral(" slow") : QString()) + (w.opts.exempt ? QStringLiteral(" LAN") : QString());
                ups << u;
                r.net << QString::fromLatin1(s->name());
            }
        }
        if (!QTest::qWaitFor([&] { for (const Up &u : ups) if (u.d->got() <= 0) return false; return true; }, 40000)) {
            QStringList none;
            for (const Up &u : ups) if (u.d->got() <= 0) none << u.label;
            r.text = QStringLiteral("no data for %1").arg(none.join(QStringLiteral(", ")));
            return r;
        }
        QTest::qWait(settleMs);   // settled
        const bool anyBt = std::any_of(ups.begin(), ups.end(), [](const Up &u) { return u.bt; });
        if (anyBt) {
            // [limit-617] r3 measured once BitTorrent's start-up debt is paid (what libtorrent moved beyond its part while
            // the others started, at most 4 s of the limit): at 1024 KiB/s it still owed 34 to 185 KiB at the start of the
            // window and was handed less meanwhile (139 to 164 KiB/s a peer against 171 to 193 for the others)
            QElapsedTimer owedT;
            owedT.start();
            const double owed0 = lim.btOwed();
            if (!QTest::qWaitFor([&] { return lim.btOwed() < 16384; }, 10000)) {
                r.text = QStringLiteral("BitTorrent still owed %1 KiB 10 s after the settling (%2 KiB at its end)")
                             .arg(QString::number(qint64(lim.btOwed() / 1024)), QString::number(qint64(owed0 / 1024)));
                return r;
            }
            qInfo("JUDGE BitTorrent owed %.0f KiB after the settling, paid in %lld ms more", owed0 / 1024, qint64(owedT.elapsed()));
        }
        // [limit-617] r3 a BitTorrent upload is measured from its SEEDER (its libtorrent's counter of the peer, asked at
        // every step), not from its downloader's reports: those came 2 s late and more on a loaded machine
        auto bytesOf = [&ups](int i) { return ups[i].bt ? btSentTo(ups[i].d) : ups[i].d->got(); };
        const qint64 charged0 = lim.chargedTotal(mx::RateLimiter::Up);
        QList<qint64> wire0;
        for (int n = 0; n <= int(mx::LastNet); ++n) wire0 << lim.total(mx::RateLimiter::Up, mx::Net(n));
        slotsrev::Timeline tl;
        if (qEnvironmentVariableIsSet("MX_REV617_BT_GAP")) {   // [rev-limit-617]
            lim.clock.start();
            lim.btGapFromMs = 3000;
            lim.btBurstMs = qEnvironmentVariableIntValue("MX_REV617_BT_GAP") == 2 ? 2000 : 1000;
            if (qEnvironmentVariableIsSet("MX_REV617_BT_GAP_LEN")) lim.btGapLenMs = qEnvironmentVariableIntValue("MX_REV617_BT_GAP_LEN");   // [rev-limit-617 r2]
        }
        if (qEnvironmentVariableIsSet("MX_UPLIMIT_MUTANT_STARVE")) {
            lim.clock.start();
            lim.starveFromMs = 3000;
        }
        QList<qint64> start, after;   // [limit-617] what each downloader had at the start (and 4 s after the end, see below)
        for (int i = 0; i < ups.size(); ++i) start << bytesOf(i);
        // [limit-617] r2 the seeder's own BitTorrent bytes (what its limiter was told), at every step (logged below)
        const qint64 btWire0 = lim.total(mx::RateLimiter::Up, mx::Net::BitTorrent);
        QList<qint64> btWire, chargedAt;   // [limit-617] r4 the limiter's own count at every step too
        QStringList owedBy250;   // [rev-limit-617 r2] BitTorrent's debt over the measuring (KiB), every 250 ms
        QList<std::pair<int, std::function<void()>>> events;
        if (m_lateAtMs >= 0)   // [limit-617] r4
            events << std::pair<int, std::function<void()>>{int(m_lateAtMs), [&lim] {
                lim.holdBt(3000);
                btHoldReports(3000);
                qInfo("JUDGE BitTorrent's reports come 3 s late from here (to the limiter and from its downloaders)");
            }};
        slotsrev::run(tl, ms, 250, [&] { return int(ups.size()); }, [&](int i) {
            if (i == 0) {
                btWire << lim.total(mx::RateLimiter::Up, mx::Net::BitTorrent);
                chargedAt << lim.chargedTotal(mx::RateLimiter::Up);
                if (btWire.size() % 4 == 1) owedBy250 << QString::number(lim.btOwed() / 1024, 'f', 0);
            }
            return bytesOf(i); }, [&] { return lim.upAsks; }, events);
        if (wants.size() && std::any_of(wants.begin(), wants.end(), [](const Want &w) { return w.kind == Bt1 || w.kind == Bt2; }))
            qInfo("REV617R2 %s at %d KiB/s, BitTorrent owes KiB by second: %s", qPrintable(what), kbs, qPrintable(owedBy250.join(QLatin1Char(' '))));
        int btEven = 0;
        for (const Up &u : ups) btEven += u.bt && !u.opts.exempt && !u.opts.slowBps ? 1 : 0;
        const double limit = kbs * 1024.0;
        r.limitKbs = kbs;
        // [limit-617] r4 with BitTorrent the total is what the uploads delivered (below: the downloaders of the other
        // networks, BitTorrent's seeder for each of its peers), as each upload's figure is: the limiter's count takes
        // the seeder's reports when they come, and one that came late failed the owner's row ("the limiter let through
        // 109.3 %" with a report of before the measuring in it, "92.7 %" with one after it). Without BitTorrent the
        // limiter's count (nothing reports late; the downloaders miss what waits in a slow reader's socket and the
        // protocol: 90.5 % received against 98.7 % let through, slow eD2k reader at 300 KiB/s)
        r.charged = double(lim.chargedTotal(mx::RateLimiter::Up) - charged0) / tl.secs / limit;
        r.total = r.charged;
        // an even share: the limit less what slow readers take, over the others
        int even = 0;
        double slowTake = 0;
        for (int i = 0; i < ups.size(); ++i) {
            const double a = double(std::accumulate(tl.b[i].begin(), tl.b[i].end(), qint64(0))) / tl.secs;
            r.avg << a / 1024;
            if (ups[i].opts.exempt) continue;
            if (ups[i].opts.slowBps) slowTake += a;
            else ++even;
        }
        const double share = even ? (limit - slowTake) / even : 0;
        r.allowMs = starveAllowance(ups, share, limit);
        double lo = 1e18, hi = 0, pay = 0;
        for (int i = 0; i < ups.size(); ++i) {
            if (ups[i].opts.exempt) continue;
            pay += r.avg[i] * 1024;
            if (ups[i].opts.slowBps) continue;
            lo = qMin(lo, r.avg[i]);
            hi = qMax(hi, r.avg[i]);
            // starved: under a tenth of an even share in a step, step after step (one second for an external client,
            // measured once a second)
            const int per = ups[i].coarse ? 4 : 1;
            qint64 run = 0;
            qsizetype from = 0;
            // [limit-617] r3 a gap of an external client that its next report makes up (at least half an even share for
            // every second of the gap) is a report that came late. BitTorrent's uploads are measured from the seeder now
            // (r2 excused a downloader's late report by what the seeder moved; it failed when the report came after the
            // wait, and a real 2 s gap was caught 1 time of 8): they are judged as every other upload
            auto close = [&](qsizetype endK, qint64 made, double moreSecs) {
                const qint64 gapMs = ups[i].coarse ? qMax<qint64>(0, run - 1000) : run;
                bool late = ups[i].coarse && double(made) >= 0.5 * share * double(run + 250 * per) / 1000.0 + 0.8 * share * moreSecs;
                if (ups[i].coarse && !late && gapMs > r.allowMs)   // [rev-limit-617 r2] why a gap of a downloader was not excused
                    qInfo("JUDGE a gap of %s #%d from %.2f s to %.2f s: its next report made up %lld KiB, needs %.0f: a real gap", qPrintable(ups[i].label), int(i + 1),
                          double(from) / 4, double(endK) / 4, made / 1024, (0.5 * share * double(run + 250 * per) / 1000.0 + 0.8 * share * moreSecs) / 1024);
                if (!late && gapMs > r.starvedMs) {
                    r.starvedMs = gapMs;
                    r.starvedWho = QStringLiteral("%1 #%2 from %3 s to %4 s").arg(ups[i].label, QString::number(i + 1), QString::number(double(from) / 4, 'f', 2),
                                                                                  QString::number(double(endK) / 4, 'f', 2));
                }
                run = 0;
            };
            for (qsizetype k = 0; k + per <= tl.b[i].size(); k += per) {
                qint64 n = 0;
                for (int j = 0; j < per; ++j) n += tl.b[i][k + j];
                if (double(n) < share * 0.25 * per / 10) {
                    if (run == 0) from = k;
                    run += 250 * per;
                } else if (run > 0) {
                    close(k, n, 0);
                }
            }
            // [limit-617] r2 4 s (was 2): three downloaders of one torrent reported 2 s late together at the end under load
            // (the seeder moved its 430 KiB/s all along) and the row failed
            if (run > 0) {   // [limit-617] a gap at the end: what its downloader reports in the next 4 s, beyond what 4 s bring
                const qint64 seen = std::accumulate(tl.b[i].begin(), tl.b[i].end(), qint64(0));
                if (ups[i].coarse && after.isEmpty()) {
                    QTest::qWait(4000);
                    for (int u = 0; u < ups.size(); ++u) after << bytesOf(u) - start[u];
                }
                close(tl.b[i].size(), ups[i].coarse ? after[i] - seen : 0, 4.0);
            }
        }
        r.ratio = hi > 0 ? lo / hi : 0;
        r.payload = pay / limit;
        if (anyBt) r.total = r.payload;   // [limit-617] r4 see above
        {   // [limit-617] r4 each upload against the mean of the others
            QList<double> judged;
            for (int i = 0; i < ups.size(); ++i)
                if (!ups[i].opts.exempt && !ups[i].opts.slowBps) judged << r.avg[i];
            r.eachRatio = eachAgainstOthers(judged);
        }
        if (anyBt && btEven > 0) {
            // [limit-617] r4 the limiter's own count, over the steps where BitTorrent's reports kept up with what its seeder
            // sent: a second where the two differ by more than a third of what it sends (and 16 KiB) is a late report or
            // its lump; it, the 0.5 s before it and the 2 s after it (what it charged is paid back then) are left out
            const qsizetype steps = qMin(btWire.size(), chargedAt.size());
            QList<double> sentK(steps, 0), wireK(steps, 0), chK(steps, 0);
            for (qsizetype k = 0; k < steps; ++k) {
                for (int i = 0; i < ups.size(); ++i)
                    if (ups[i].bt && !ups[i].opts.exempt && k < tl.b[i].size()) sentK[k] += double(tl.b[i][k]);
                wireK[k] = double(btWire[k] - (k ? btWire[k - 1] : btWire0));
                chK[k] = double(chargedAt[k] - (k ? chargedAt[k - 1] : charged0));
            }
            const double btRate = std::accumulate(sentK.begin(), sentK.end(), 0.0) / tl.secs;
            QList<bool> out(steps, false);
            for (qsizetype k = 0; k + 4 <= steps; ++k) {
                double s4 = 0, w4 = 0;
                for (qsizetype j = k; j < k + 4; ++j) {
                    s4 += sentK[j];
                    w4 += wireK[j];
                }
                if (std::abs(w4 - s4) > btRate / 3 + 16384)
                    for (qsizetype j = qMax<qsizetype>(0, k - 2); j < qMin(steps, k + 4 + 8); ++j) out[j] = true;
            }
            double keptCh = 0;
            int kept = 0;
            for (qsizetype k = 0; k < steps; ++k)
                if (!out[k]) {
                    keptCh += chK[k];
                    ++kept;
                }
            r.chargedKeptSecs = kept * 0.25;
            r.chargedKept = kept ? keptCh / r.chargedKeptSecs / limit : 0;
            qInfo("JUDGE the limiter's own count: %.3f of the limit over the whole measuring, %.3f over the %.2f s where BitTorrent's reports kept up",
                  r.charged, r.chargedKept, r.chargedKeptSecs);
        }
        QMap<QString, std::pair<double, double>> span;   // smallest, largest inside a network
        for (int i = 0; i < ups.size(); ++i) {
            if (ups[i].opts.exempt) continue;
            r.netAvg[r.net[i]] += r.avg[i];
            if (ups[i].opts.slowBps) continue;
            auto it = span.find(r.net[i]);
            if (it == span.end()) span.insert(r.net[i], {r.avg[i], r.avg[i]});
            else *it = {qMin(it->first, r.avg[i]), qMax(it->second, r.avg[i])};
        }
        for (auto it = span.cbegin(); it != span.cend(); ++it) r.netRatio[it.key()] = it->second > 0 ? it->first / it->second : 0;
        {   // [limit-617] r3 (judgeNets) each network's mean per upload; the split inside one torrent (libtorrent's own)
            QMap<QString, std::pair<double, int>> sum;
            QMap<QString, std::pair<double, double>> torrent;
            for (int i = 0; i < ups.size(); ++i) {
                if (ups[i].opts.exempt || ups[i].opts.slowBps) continue;
                sum[r.net[i]].first += r.avg[i];
                ++sum[r.net[i]].second;
                if (!ups[i].bt) continue;
                auto it = torrent.find(ups[i].label);
                if (it == torrent.end()) torrent.insert(ups[i].label, {r.avg[i], r.avg[i]});
                else *it = {qMin(it->first, r.avg[i]), qMax(it->second, r.avg[i])};
            }
            double mlo = 1e18, mhi = 0;
            for (auto it = sum.cbegin(); it != sum.cend(); ++it) {
                const double m = it->first / it->second;
                r.netMean[it.key()] = m;
                mlo = qMin(mlo, m);
                mhi = qMax(mhi, m);
            }
            r.netsRatio = mhi > 0 ? mlo / mhi : 0;
            for (auto it = torrent.cbegin(); it != torrent.cend(); ++it)
                if (it->second > 0) r.torrentRatio = qMin(r.torrentRatio, it->first / it->second);
        }
        if (anyBt) {
            // [limit-617] r3 the downloaders' own counts, a cross-check of the seeder's: all they reported (from the seeder,
            // since their start) must reach what it had sent them (slow readers left out: their bytes wait in the
            // sockets). Their reports come late: waited for, up to 8 s
            qint64 sentAll = 0;
            for (const Up &u : ups)
                if (u.bt && !u.opts.slowBps) sentAll += btSentTo(u.d);
            auto gotAll = [&] {
                qint64 g = 0;
                for (const Up &u : ups)
                    if (u.bt && !u.opts.slowBps) g += u.d->got();
                return g;
            };
            QElapsedTimer w;
            w.start();
            const bool agree = QTest::qWaitFor([&] { return double(gotAll()) >= 0.97 * double(sentAll); }, 8000);
            qInfo("JUDGE the BitTorrent downloaders reported %lld KiB of the %lld KiB the seeder had sent them, %lld ms later", gotAll() / 1024, sentAll / 1024,
                  qint64(w.elapsed()));
            if (!agree)
                r.btCross = QStringLiteral("the BitTorrent downloaders reported %1 KiB of the %2 KiB the seeder sent them")
                                .arg(QString::number(gotAll() / 1024), QString::number(sentAll / 1024));
        }
        QStringList each;
        for (int i = 0; i < ups.size(); ++i) {
            QStringList secs;
            for (qsizetype k = 0; k + 4 <= tl.b[i].size(); k += 4)
                secs << QString::number(double(tl.b[i][k] + tl.b[i][k + 1] + tl.b[i][k + 2] + tl.b[i][k + 3]) / 1024, 'f', 0);
            qInfo("  %s at %d KiB/s, %s #%d KiB per second: %s (avg %.1f)", qPrintable(what), kbs, qPrintable(ups[i].label), i + 1,
                  qPrintable(secs.join(QLatin1Char(' '))), r.avg[i]);
            each << QStringLiteral("%1 %2").arg(ups[i].label).arg(r.avg[i], 0, 'f', 1);
        }
        QStringList nets, wire;
        for (int n = 0; n <= int(mx::LastNet); ++n)
            if (const qint64 w = lim.total(mx::RateLimiter::Up, mx::Net(n)) - wire0[n]; w > 0)
                wire << QStringLiteral("%1 %2").arg(mx::netName(mx::Net(n))).arg(double(w) / 1024 / tl.secs, 0, 'f', 1);
        for (auto it = r.netAvg.cbegin(); it != r.netAvg.cend(); ++it)
            nets << QStringLiteral("%1 %2 (inside %3)").arg(it.key()).arg(it.value(), 0, 'f', 1).arg(r.netRatio.value(it.key()), 0, 'f', 2);
        // by network, second by second
        for (auto it = r.netAvg.cbegin(); it != r.netAvg.cend(); ++it) {
            QStringList secs;
            for (qsizetype k = 0; k + 4 <= tl.b[0].size(); k += 4) {
                qint64 n = 0;
                for (int i = 0; i < ups.size(); ++i)
                    if (r.net[i] == it.key() && !ups[i].opts.exempt) n += tl.b[i][k] + tl.b[i][k + 1] + tl.b[i][k + 2] + tl.b[i][k + 3];
                secs << QString::number(double(n) / 1024, 'f', 0);
            }
            qInfo("  %s at %d KiB/s, network %s KiB per second: %s", qPrintable(what), kbs, qPrintable(it.key()), qPrintable(secs.join(QLatin1Char(' '))));
        }
        if (btEven > 0) {   // [limit-617] r2 the seeder's own BitTorrent bytes (its limiter's), second by second
            QStringList secs;
            for (qsizetype k = 3; k < btWire.size(); k += 4) secs << QString::number(double(btWire[k] - (k >= 4 ? btWire[k - 4] : btWire0)) / 1024, 'f', 0);
            qInfo("  %s at %d KiB/s, the seeder's BitTorrent KiB per second: %s", qPrintable(what), kbs, qPrintable(secs.join(QLatin1Char(' '))));
        }
        QStringList means;   // [limit-617] r3
        for (auto it = r.netMean.cbegin(); it != r.netMean.cend(); ++it) means << QStringLiteral("%1 %2").arg(it.key(), QString::number(it.value(), 'f', 1));
        r.text = QStringLiteral("%1 at %2 KiB/s: [%3], by network [%10], wire by network [%11], even share %4 KiB/s, smallest/largest %5, limiter let through %6 % of the limit, "
                                "file data %7 %, longest starved %8 ms, asks/s %9")
                     .arg(what).arg(kbs).arg(each.join(QStringLiteral(", "))).arg(share / 1024, 0, 'f', 1).arg(r.ratio, 0, 'f', 2)
                     .arg(r.total * 100, 0, 'f', 1).arg(r.payload * 100, 0, 'f', 1).arg(r.starvedMs).arg(double(tl.asks) / tl.secs, 0, 'f', 0).arg(nets.join(QStringLiteral(", ")), wire.join(QStringLiteral(", ")));
        r.text += QStringLiteral(", per upload by network [%1] (smallest/largest %2), inside one torrent %3")
                      .arg(means.join(QStringLiteral(", ")), QString::number(r.netsRatio, 'f', 2), QString::number(r.torrentRatio, 'f', 2));
        r.text += QStringLiteral(", each against the others %1, the limiter's own count %2 % (%3 % over %4 s)")   // [limit-617] r4
                      .arg(QString::number(r.eachRatio, 'f', 2), QString::number(r.charged * 100, 'f', 1), QString::number(r.chargedKept * 100, 'f', 1),
                           QString::number(r.chargedKeptSecs, 'f', 2));
        qInfo("UPLIMIT %s", qPrintable(r.text));
        return r;
    }

    // [limit-616] r2b the longest gap an upload may honestly have, from the row's own numbers (it replaces the per-row
    // constants: 1250 ms, 2250 for BitTorrent at 64 KiB/s). At its even share b (bytes/s) an upload that moves u bytes
    // at once (a 16 KiB BitTorrent block, a 10 KiB eD2k packet; the others take any number of bytes) can have data
    // only every u/b s. BitTorrent below 64 KiB/s under a limit of 64 KiB/s or more is handed whole blocks for 2 s turns
    // (CoreRateLimiter::handedBt): its block may come at the start of one turn and at the end of the next one, or a turn
    // that pays back hands it none, 2 s more. The limiter gives a flow
    // its part after a refusal (300 ms, kHungryMs) at the next share computation (100 ms, kSliceMs): 0.4 s more. Plus
    // one measuring step (250 ms; a BitTorrent downloader's 1 s reports are already taken off in measure()).
    // E.g. 2 torrents x 2 peers + 1 eD2k + 1 Soulseek at 64 KiB/s: b = 10.7 KiB/s, 16/10.7 + 2 + 0.4 + 0.25 = 4.15 s
    static qint64 starveAllowance(const QList<Up> &ups, double share, double limit)
    {
        if (share <= 0) return 1250;
        double btBudget = 0, gap = 0;
        for (const Up &u : ups)
            if (u.bt && !u.opts.exempt) btBudget += share;
        for (const Up &u : ups) {
            if (u.opts.exempt || u.opts.slowBps) continue;
            double g = double(u.unit) / share;
            if (u.bt && btBudget < 8 * 16384.0 / 2.0 && limit >= 8 * 16384.0 / 2.0) g += 2.0;
            gap = qMax(gap, g);
        }
        return qint64((gap + 0.4 + 0.25) * 1000.0 + 0.5);
    }

    static QStringList judge(const Result &r, double minRatio = 0.6, double minTotal = 0.93)
    {
        const qint64 maxStarvedMs = r.allowMs;
        QStringList bad;
        if (r.avg.isEmpty()) return {r.text};
        // [limit-616] r2 the margins, for the table of runs (tools: grep JUDGE)
        qInfo("JUDGE ratio %.2f >= %.2f, starved %lld <= %lld ms, total %.3f in %.2f..1.04", r.ratio, minRatio, r.starvedMs, maxStarvedMs,
              r.total, minTotal);
        if (r.starvedMs > 0) qInfo("JUDGE longest starved: %s", qPrintable(r.starvedWho));   // [limit-617]
        if (r.ratio < minRatio) bad << QStringLiteral("uneven shares (smallest/largest %1)").arg(r.ratio, 0, 'f', 2);
        if (r.starvedMs > maxStarvedMs) bad << QStringLiteral("an upload starved for %1 ms (%2)").arg(QString::number(r.starvedMs), r.starvedWho);   // [limit-617] which
        if (r.total < minTotal || r.total > 1.04) bad << QStringLiteral("the limiter let through %1 % of the limit").arg(r.total * 100, 0, 'f', 1);
        if (!r.btCross.isEmpty()) bad << r.btCross;   // [limit-617] r3
        bad << judgeCharged(r, minTotal);   // [limit-617] r4
        return bad;
    }

    // [limit-617] r4 the limiter's own count, where BitTorrent's reports kept up (at least 4 s of the measuring; less is
    // logged and not judged): within 5 % below the total's bound and 8 % above the limit (a late report's edges: what
    // its first half second missed, its lump's payback). With BitTorrent the judged total is what the uploads delivered
    static QStringList judgeCharged(const Result &r, double minTotal)
    {
        if (r.chargedKeptSecs <= 0) return {};
        if (r.chargedKeptSecs < 4) {
            qInfo("JUDGE the limiter's own count not judged: BitTorrent's reports kept up for %.2f s only", r.chargedKeptSecs);
            return {};
        }
        if (r.chargedKept >= minTotal - 0.05 && r.chargedKept <= 1.08) return {};
        return {QStringLiteral("the limiter's own count let through %1 % of the limit where BitTorrent's reports kept up (%2 s)")
                    .arg(QString::number(r.chargedKept * 100, 'f', 1), QString::number(r.chargedKeptSecs, 'f', 2))};
    }

    // [limit-617] r3 the owner's rule between NETWORKS: each network's mean per upload about the same (smallest/largest of
    // the means), each network's uploads about the same among themselves (ours: minInside; inside one torrent:
    // libtorrent's own split, minTorrent); nobody starved, the total kept. One judge for every mixed row
    // [limit-617] r4 the smallest of each upload's rate over the mean of the others' (1 with fewer than two)
    static double eachAgainstOthers(const QList<double> &avg)
    {
        if (avg.size() < 2) return 1;
        const double sum = std::accumulate(avg.begin(), avg.end(), 0.0);
        double r = 1e18;
        for (const double a : avg) {
            const double others = (sum - a) / double(avg.size() - 1);
            r = qMin(r, others > 0 ? a / others : 1.0);
        }
        return r;
    }

    // [limit-617] r4 minEach: and every upload at least this part of the mean of the others (0: not judged)
    static QStringList judgeNets(const Result &r, double minNets, double minTorrent, double minInside, double minTotal, double minEach = 0)
    {
        QStringList bad;
        if (r.avg.isEmpty()) return {r.text};
        double inside = 1;
        for (auto it = r.netRatio.cbegin(); it != r.netRatio.cend(); ++it)
            if (it.key() != QLatin1String("BitTorrent")) inside = qMin(inside, it.value());
        qInfo("JUDGE networks %.2f >= %.2f, inside one torrent %.2f >= %.2f, inside the others %.2f >= %.2f, starved %lld <= %lld ms, total %.3f in %.2f..1.04",
              r.netsRatio, minNets, r.torrentRatio, minTorrent, inside, minInside, r.starvedMs, r.allowMs, r.total, minTotal);
        qInfo("JUDGE each upload against the mean of the others %.2f >= %.2f", r.eachRatio, minEach);   // [limit-617] r4
        if (r.eachRatio < minEach) bad << QStringLiteral("an upload got %1 of the mean of the others").arg(QString::number(r.eachRatio, 'f', 2));
        if (r.starvedMs > 0) qInfo("JUDGE longest starved: %s", qPrintable(r.starvedWho));
        if (r.netsRatio < minNets) bad << QStringLiteral("uneven shares between the networks (%1)").arg(QString::number(r.netsRatio, 'f', 2));
        if (r.torrentRatio < minTorrent) bad << QStringLiteral("uneven shares inside one torrent (%1)").arg(QString::number(r.torrentRatio, 'f', 2));
        if (inside < minInside) bad << QStringLiteral("uneven shares inside a network (%1)").arg(QString::number(inside, 'f', 2));
        if (r.starvedMs > r.allowMs) bad << QStringLiteral("an upload starved for %1 ms (%2)").arg(QString::number(r.starvedMs), r.starvedWho);
        if (r.total < minTotal || r.total > 1.04) bad << QStringLiteral("the limiter let through %1 % of the limit").arg(QString::number(r.total * 100, 'f', 1));
        if (!r.btCross.isEmpty()) bad << r.btCross;
        bad << judgeCharged(r, minTotal);   // [limit-617] r4
        return bad;
    }

private slots:
    void initTestCase()
    {
        mx::registerMetaTypes();
        // [upwin-617] MX_UPLIMIT_UNTOLD: every row as on a system that tells nothing of what waits in it (Windows before
        // 10 1703, Wine): mx::systemUnsent() 0
        if (qEnvironmentVariableIsSet("MX_UPLIMIT_UNTOLD")) mx::setSystemUnsentHiddenForTests(true);
        learnWhetherSystemTells();   // the rows read mx::systemTellsNothing() before their first connection
        qInfo("UPLIMIT the system tells %s of what waits in a socket", mx::systemTellsNothing() ? "nothing" : "");
    }

    // [limit-617] r4 ctest entries of this one program (CMakeLists.txt): MX_UPLIMIT_PART=judge runs the rows that judge the
    // shares of uploads of several networks (listed here), =slots and =slots2 the rows of the slot rules of issue 69 (the
    // stall rule and the slow rule, listed here), =rules every other row (the limiter's rules; new rows go there unless
    // listed); unset: all
    void init()
    {
        static const QSet<QString> judgeRows = {QStringLiteral("realClients"), QStringLiteral("btBeside"), QStringLiteral("mixedShares"),
                                                QStringLiteral("twoTorrentsOneEd2k"), QStringLiteral("lateReports"), QStringLiteral("judgeSeesOneLowUpload"),
                                                QStringLiteral("revR3JudgeSeesUnfair"),
                                                QStringLiteral("slowReader"), QStringLiteral("lanExempt"), QStringLiteral("revOwnerCases")};
        static const QSet<QString> slotRows = {QStringLiteral("clockFreeze"), QStringLiteral("ed2kStallHoldBindsStart"), QStringLiteral("ed2kSlowDiskNoStall"), QStringLiteral("ed2kSlowAsksOften"),
            QStringLiteral("ed2kStallKeepsBuddyLink"), QStringLiteral("inFlightRule"), QStringLiteral("netemHealthyBooking"),
            QStringLiteral("netemHealthyLink"), QStringLiteral("netemStoppedReader"), QStringLiteral("netemThroughput"), QStringLiteral("ed2kHonestSmallParts"),
            QStringLiteral("reporterSlots"), QStringLiteral("revR2ClockJump"), QStringLiteral("revR2EvenPartCounts"),
            QStringLiteral("revR2SlowAllSlow"), QStringLiteral("revR2SlowLimitCut"), QStringLiteral("revR2SlowOwnLine"),
            QStringLiteral("revR2SlowReporterReal"), QStringLiteral("revReporterSlowParts"), QStringLiteral("revSendBufferFollowsLimit"),
            QStringLiteral("revStallKeptWithoutQueue"), QStringLiteral("revStallNotForAHeldClient"), QStringLiteral("revStalledUnsentHeld"),
            QStringLiteral("revTinyLimitHonest"), QStringLiteral("slowAsksLittle"), QStringLiteral("slowFreesSharedSlot"),
            QStringLiteral("slowHonestKept"), QStringLiteral("slowKeepsBuddyLink"), QStringLiteral("slowLeavesRest"),
            QStringLiteral("slowLimitHeld"), QStringLiteral("slowNeedsStartable"), QStringLiteral("slowNoLimit"), QStringLiteral("slowPartChanged"),
            QStringLiteral("slowRelease"), QStringLiteral("slowReporter"), QStringLiteral("slowRotation"), QStringLiteral("slowThenFast"),
            QStringLiteral("slowTinyLimit"), QStringLiteral("stallDropNotCounted"), QStringLiteral("stallFreesSharedSlot"),
            QStringLiteral("stallNotForAHeldOne"), QStringLiteral("stallRelease"), QStringLiteral("stallRule")};
        // [mac-617] the rows with a downloader that reads slowly: not run where the loopback's segments are above its window
        // (loopbackTooCoarse: lo0's MTU not set to 1500), as its rate is then not what it reads; said with the figures
        const auto slowReaderHere = [] {
#ifdef Q_OS_MACOS
            static const QSet<QString> slowReaderRows = {
                QStringLiteral("clockFreeze"), QStringLiteral("ed2kHonestPaddedEnd"), QStringLiteral("ed2kHonestSmallParts"),
                QStringLiteral("ed2kSlowAsksOften"), QStringLiteral("realClients"), QStringLiteral("reporterSlots"),
                QStringLiteral("revR2SlowAllSlow"), QStringLiteral("revR2SlowOwnLine"), QStringLiteral("revR2SlowReporterReal"),
                QStringLiteral("slowAsksLittle"), QStringLiteral("slowFreesSharedSlot"), QStringLiteral("slowHonestKept"),
                QStringLiteral("slowKeepsBuddyLink"), QStringLiteral("slowLeavesRest"), QStringLiteral("slowLimitHeld"),
                QStringLiteral("slowNeedsStartable"), QStringLiteral("slowNoLimit"), QStringLiteral("slowPartChanged"),
                QStringLiteral("slowRelease"), QStringLiteral("slowReporter"), QStringLiteral("slowRotation"), QStringLiteral("slowThenFast"),
                QStringLiteral("slowTinyLimit"), QStringLiteral("stallFreesSharedSlot"), QStringLiteral("stallRule")};
            if (slowReaderRows.contains(QString::fromLatin1(QTest::currentTestFunction())) && !loopbackTooCoarse().isEmpty())
                QSKIP(qPrintable(loopbackTooCoarse()));
#endif
        };
        const QString part = qEnvironmentVariable("MX_UPLIMIT_PART");
        if (part.isEmpty()) {
            slowReaderHere();
            return;
        }
        const QString row = QString::fromLatin1(QTest::currentTestFunction());
        // the slot rows are two entries of about 950 s each on Linux (1909 s in all): these seven are the first
        static const QSet<QString> slotRowsFirst = {QStringLiteral("slowRotation"), QStringLiteral("stallRule"), QStringLiteral("stallNotForAHeldOne"),
                                                    QStringLiteral("slowRelease"), QStringLiteral("slowTinyLimit"), QStringLiteral("slowReporter"),
                                                    QStringLiteral("reporterSlots"), QStringLiteral("ed2kHonestSmallParts")};
        const QLatin1String in = judgeRows.contains(row) ? QLatin1String("judge")
                                 : !slotRows.contains(row) ? QLatin1String("rules")
                                 : slotRowsFirst.contains(row) ? QLatin1String("slots") : QLatin1String("slots2");
        // [mac-617] the repeats of ed2kHonestPaddedEnd's first row, their own entry
        const bool again = row == QLatin1String("ed2kHonestPaddedEnd") && QString::fromLatin1(QTest::currentDataTag()).contains(QLatin1String(", again"));
        if ((again ? QLatin1String("again") : in) != part) QSKIP("in another part (MX_UPLIMIT_PART)");
        slowReaderHere();
    }

    // [limit-616] uploads to real aMule daemons (tests/uplimit/amule-run.sh starts them in a private network and gives
    // them this uploader as a source): MX_UPLIMIT_AMULE = how many, MX_UPLIMIT_BT = BitTorrent leechers beside them
    void realClients()
    {
        const int n = qEnvironmentVariableIntValue("MX_UPLIMIT_AMULE");
        if (n <= 0) QSKIP("MX_UPLIMIT_AMULE");
        // [rev-ed2kslots-617 r2] MX_REV_SLOW_TIMES: the slow rule's times of the rows (window 20 s, gap 6 s, hold 30 s)
        std::optional<SlowTimesForRows> revTimes;
        if (qEnvironmentVariableIsSet("MX_REV_SLOW_TIMES")) revTimes.emplace(20000, 6000, 30000, 120000);
        const int bt = qEnvironmentVariableIntValue("MX_UPLIMIT_BT");
        QList<Want> wants;
        if (bt > 0) wants << Want{Bt1, bt};
        wants << Want{Ed2k, n, DownOpts{0, false, 0, true}};
        const int ms = qEnvironmentVariableIntValue("MX_UPLIMIT_MS") > 0 ? qEnvironmentVariableIntValue("MX_UPLIMIT_MS") : 60000;
        const int kbs = qEnvironmentVariableIntValue("MX_UPLIMIT_KBS") > 0 ? qEnvironmentVariableIntValue("MX_UPLIMIT_KBS") : 300;
        const Result r = measure(QStringLiteral("%1 aMule + %2 BitTorrent").arg(n).arg(bt), kbs, wants, ms);
        const QStringList bad = judge(r, 0.8);   // [limit-616] B: each upload about the same
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + r.text));
    }

    // [limit-616] part A, the #69 report on 6.15: two BitTorrent peers of one torrent and three uploads of another
    // network at 300 KiB/s. eD2k got about 10 KiB/s of 300 beside BitTorrent, one upload at a time
    void btBeside_data()
    {
        QTest::addColumn<int>("other");
        QTest::addColumn<int>("count");
        QTest::addRow("eD2k") << int(Ed2k) << 3;
        QTest::addRow("Gnutella") << int(Gnut) << 3;
        QTest::addRow("Soulseek") << int(Slsk) << 3;
        QTest::addRow("ed3k") << int(Ed3k) << 3;
        QTest::addRow("OctoMX network") << int(Ovl) << 1;
    }
    void btBeside()
    {
        QFETCH(int, other);
        QFETCH(int, count);
        const int ms = qEnvironmentVariableIntValue("MX_UPLIMIT_MS") > 0 ? qEnvironmentVariableIntValue("MX_UPLIMIT_MS") : 15000;
        const Result r = measure(QStringLiteral("2 BitTorrent peers + %1 %2").arg(count).arg(QString::fromLatin1(QTest::currentDataTag())), 300,
                                 {{Bt1, 2}, {Kind(other), count, DownOpts{qEnvironmentVariableIntValue("MX_UPLIMIT_OTHER_SLOW"), false, 0}}}, ms);
        // [limit-616] B: each upload about the same (6.15: each network half). r2 at 0.7 as every row with BitTorrent:
        // libtorrent spreads its budget over its peers by its own rules (0.79 seen beside one OctoMX network upload)
        const QStringList bad = judge(r, 0.7);
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + r.text));
    }

    // A: mixed networks, every upload hungry
    void mixedShares_data()
    {
        QTest::addColumn<int>("which");
        QTest::addColumn<int>("kbs");
        const char *names[] = {"1 Gnutella + 3 eD2k", "1 BitTorrent + 3 eD2k", "2 torrents x 2 peers + 1 eD2k + 1 Soulseek",
                               "1 ed3k + 1 OctoMX network + 4 eD2k"};
        for (int w = 0; w < 4; ++w)
            for (int kbs : {64, 300, 1024}) QTest::addRow("%s at %d", names[w], kbs) << w << kbs;
    }
    void mixedShares()
    {
        QFETCH(int, which);
        QFETCH(int, kbs);
        QList<Want> wants;
        switch (which) {
        case 0: wants = {{Gnut, 1}, {Ed2k, 3}}; break;
        case 1: wants = {{Bt1, 1}, {Ed2k, 3}}; break;
        case 2: wants = {{Bt2, 2, DownOpts{0, false, 0}}, {Bt2, 2, DownOpts{0, false, 1}}, {Ed2k, 1}, {Slsk, 1}}; break;
        case 3: wants = {{Ed3k, 1}, {Ovl, 1}, {Ed2k, 4}}; break;
        }
        // [limit-616] r2 a BitTorrent row at 64 KiB/s is measured for 30 s: a peer moves a 16 KiB block every second or two
        const bool bt = which == 1 || which == 2, slowBt = bt && kbs == 64;
        const Result r = measure(QString::fromLatin1(QTest::currentDataTag()).section(QStringLiteral(" at "), 0, 0), kbs, wants, slowBt ? 30000 : 10000);
        // [limit-616] B: every upload about the same, whatever its network (6.15 shared the limit among the networks:
        // 0.23 to 0.38). With BitTorrent libtorrent spreads its budget over its peers by its own rules (0.72 to 0.77
        // between them at 1024 KiB/s), and at 64 KiB/s a peer's part (10 to 16 KiB/s) is about one 16 KiB block a
        // second, which libtorrent does not keep up (0.48 to 0.71, four peers move 88 to 92 % of their budget; 6.15:
        // 0.28 and 0.38, 88 %)
        // [limit-617] r3 judged between networks (judgeNets): each network's mean per upload (0.8), the uploads of one
        // network among themselves (0.8), libtorrent's split inside one torrent (0.6), as the owner's rule says. At 64
        // KiB/s with BitTorrent 0.6 between the networks: a peer's part is about one 16 KiB block a second, handed in
        // whole-block turns, and libtorrent moves 80 to 92 % of it; the rest goes to the others, as it should (8.5 KiB/s
        // a peer against 11.7). 6.15 (BitTorrent one upload): 0.12 to 0.25
        // [limit-617] r4 and at 300 and 1024 KiB/s every upload at least 0.7 of the mean of the others (the two rules above
        // let one BitTorrent peer have about half of an eD2k upload; measured 0.92 to 0.97 in 36 runs); at 64 KiB/s 0.65
        // between the networks (measured 0.71 to 0.83)
        const QStringList bad = judgeNets(r, slowBt ? 0.65 : 0.8, 0.6, 0.8, slowBt ? 0.85 : 0.93, kbs >= 300 ? 0.7 : 0);
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + r.text));
    }

    // [limit-616] r2b a real case of 6.15 (numbers only): 2 torrents with 8 peers that take data and ONE eD2k upload
    // under one limit of about 480 KiB/s. 6.15 shared the limit among the NETWORKS: the eD2k upload 240 KB/s, each peer
    // about 37 (two slower peers at 6.5 and 2.9). Now every upload about limit/9, and with two peers that read only 6
    // and 3 KiB/s the rest goes to the others evenly
    void twoTorrentsOneEd2k_data()
    {
        QTest::addColumn<bool>("slowPeers");
        QTest::addRow("2 torrents x 4 peers + 1 eD2k at 480") << false;
        QTest::addRow("2 torrents x 4 peers + 1 eD2k at 480, two peers read 6 and 3 KiB/s") << true;
    }
    void twoTorrentsOneEd2k()
    {
        QFETCH(bool, slowPeers);
        QList<Want> wants;
        if (!slowPeers)
            wants = {{Bt2, 4, DownOpts{0, false, 0}}, {Bt2, 4, DownOpts{0, false, 1}}, {Ed2k, 1}};
        else
            wants = {{Bt2, 3, DownOpts{0, false, 0}}, {Bt2, 1, DownOpts{6 * 1024, false, 0}}, {Bt2, 3, DownOpts{0, false, 1}},
                     {Bt2, 1, DownOpts{3 * 1024, false, 1}}, {Ed2k, 1}};
        // settled for 10 s: 8 peers that start move up to 1.5 x their budget for a few seconds (libtorrent; at once, its
        // budget is still the whole limit), and what they moved is charged; the bucket is in debt up to 370 KiB and the
        // eD2k upload, started last, moves about 5 KiB/s until that is paid (7.5 s after its start). Known for 6.17 with
        // the charge of BitTorrent beyond its budget; the shares are measured after it
        const Result r = measure(QString::fromLatin1(QTest::currentDataTag()).section(QStringLiteral(" at "), 0, 0), 480, wants, 15000, 10000);
        const QStringList bad = judge(r, 0.7, 0.93);   // as the BitTorrent rows of mixedShares at 300 KiB/s
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + r.text));
    }

    // [limit-617] r4 the owner's row with BitTorrent's reports 3 s late from 2.5 s before the end of the measuring: to
    // the limiter (the seeder's bytes come 0.5 s after the end) and from its downloaders (as on a machine whose main
    // thread was busy). The judge reads what the seeder sent each peer and what the uploads delivered, so the row
    // passes; read from the downloaders, the last 2.5 s were a gap; read from the limiter's count, the total missed
    // what came late (it must have missed it: else this row proves nothing)
    void lateReports()
    {
        m_lateAtMs = 15000 - 2500;
        auto reset = qScopeGuard([this] { m_lateAtMs = -1; });
        const QList<Want> wants = {{Bt2, 4, DownOpts{0, false, 0}}, {Bt2, 4, DownOpts{0, false, 1}}, {Ed2k, 1}};
        const Result r = measure(QStringLiteral("2 torrents x 4 peers + 1 eD2k, reports 3 s late at the end"), 480, wants, 15000, 10000);
        const QStringList bad = judge(r, 0.7, 0.93);
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + r.text));
        QVERIFY2(r.charged < 0.95, qPrintable(QStringLiteral("the limiter's count did not miss the late reports | ") + r.text));
    }

    // [limit-617] r4 the judge sees ONE upload far below the others where the rules between networks and inside one
    // torrent do not: a BitTorrent peer at 34 KiB/s beside its torrent's other at 56 (0.61 inside the torrent),
    // BitTorrent's mean 50.5 against 60 (0.84 between the networks), the peer 0.59 of the mean of the others.
    // The numbers only (no transfer)
    void judgeSeesOneLowUpload()
    {
        Result r;
        r.avg = {34, 56, 56, 56, 60, 60};
        r.net = {QStringLiteral("BitTorrent"), QStringLiteral("BitTorrent"), QStringLiteral("BitTorrent"), QStringLiteral("BitTorrent"),
                 QStringLiteral("eD2k"), QStringLiteral("Soulseek")};
        r.netMean = {{QStringLiteral("BitTorrent"), 50.5}, {QStringLiteral("eD2k"), 60}, {QStringLiteral("Soulseek"), 60}};
        r.netRatio = {{QStringLiteral("BitTorrent"), 34.0 / 56}, {QStringLiteral("eD2k"), 1}, {QStringLiteral("Soulseek"), 1}};
        r.netsRatio = 50.5 / 60;
        r.torrentRatio = 34.0 / 56;
        r.total = 1;
        r.eachRatio = eachAgainstOthers(r.avg);
        r.text = QStringLiteral("numbers only");
        const QStringList with = judgeNets(r, 0.8, 0.6, 0.8, 0.93, 0.7), without = judgeNets(r, 0.8, 0.6, 0.8, 0.93, 0);
        QVERIFY2(without.isEmpty(), qPrintable(without.join(QStringLiteral("; "))));
        QVERIFY2(with.join(QLatin1Char(' ')).contains(QLatin1String("of the mean of the others")), qPrintable(with.join(QStringLiteral("; "))));
    }

    // [rev-limit-617 r3] the judge sees an unfairness between the networks: in the mixed row of 2 torrents x 2 peers, one
    // eD2k and one Soulseek upload at 300 KiB/s, BitTorrent is handed half its budget all along (MX_REV617R3_BT_SCALE): its
    // peers get about half an even share. judgeNets() must say "between the networks"; and the old per-upload judge
    // (judge(), the owner's row) must say "uneven shares"
    void revR3JudgeSeesUnfair()
    {
        qputenv("MX_REV617R3_BT_SCALE", "0.5");
        auto unset = qScopeGuard([] { qunsetenv("MX_REV617R3_BT_SCALE"); });
        const QList<Want> wants = {{Bt2, 2, DownOpts{0, false, 0}}, {Bt2, 2, DownOpts{0, false, 1}}, {Ed2k, 1}, {Slsk, 1}};
        const Result r = measure(QStringLiteral("BitTorrent handed half its budget"), 300, wants, 10000);
        const QStringList nets = judgeNets(r, 0.8, 0.6, 0.8, 0.93), each = judge(r, 0.7, 0.93);
        qInfo("REVR3 judgeSeesUnfair: judgeNets: %s | judge: %s", qPrintable(nets.join(QStringLiteral("; "))), qPrintable(each.join(QStringLiteral("; "))));
        QVERIFY2(nets.join(QLatin1Char(' ')).contains(QLatin1String("between the networks")), qPrintable(QStringLiteral("judgeNets did not see it | ") + r.text));
        QVERIFY2(each.join(QLatin1Char(' ')).contains(QLatin1String("uneven shares")), qPrintable(QStringLiteral("judge did not see it | ") + r.text));
    }

    // a slow reader (at most 20 KiB/s) among hungry uploads: it gets what it reads, the others the rest, at once
    void slowReader_data()
    {
        QTest::addColumn<int>("kbs");
        for (int kbs : {64, 300, 1024}) QTest::addRow("at %d", kbs) << kbs;
    }
    void slowReader()
    {
        QFETCH(int, kbs);
        const Result r = measure(QStringLiteral("1 slow eD2k + 2 eD2k + 1 Gnutella"), kbs,
                                 {{Ed2k, 1, DownOpts{20 * 1024, false, 0}}, {Ed2k, 2}, {Gnut, 1}});
        QStringList bad = judge(r, 0.8);   // [limit-616] among the three that can take more
        if (!r.avg.isEmpty() && r.avg[0] > 24) bad << QStringLiteral("the slow reader is counted for more than it reads");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + r.text));
    }

    // an upload exempt from the limit (a LAN peer, as fast as it reads) beside limited Gnutella uploads: they keep
    // the whole limit
    void lanExempt_data()
    {
        QTest::addColumn<int>("exemptKind");
        QTest::addRow("exempt eD2k") << int(Ed2k);
        QTest::addRow("exempt Gnutella") << int(Gnut);
    }
    void lanExempt()
    {
        QFETCH(int, exemptKind);
        const int kbs = 300;
        const Result r = measure(QStringLiteral("1 LAN %1 + 3 Gnutella").arg(exemptKind == Ed2k ? QStringLiteral("eD2k") : QStringLiteral("Gnutella")), kbs,
                                 {{Kind(exemptKind), 1, DownOpts{0, true, 0}}, {Gnut, 3}});
        QStringList bad = judge(r);
        if (!r.avg.isEmpty() && r.payload < 0.9) bad << QStringLiteral("the limited uploads got %1 % of the limit").arg(r.payload * 100, 0, 'f', 1);
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + r.text));
    }

    // [ed2kslots-617] issue 69 on 6.16 (numbers only): eD2k alone under 300 KiB/s with its own 4 slots and clients
    // queued. Of the four uploads one takes all it gets, one is slow (30 KiB/s), one stops reading (its connection stays
    // open) and one stops asking. The one that stops reading loses its slot once it took nothing for the set time (here
    // 25 s: a whole upload line falls into it), the one that stops asking once it asked for nothing for its time (here 4 s); two queued clients take their
    // slots, the limit is used again and evenly, and while the one that stopped reading still had its slot the upload
    // line booked its time to its socket. 6.16: it kept the slot (until its session ended, up to an hour) with its time
    // booked to the limit, and the total stayed at what the others took. ([ed2kslots-617] r2 this row proves that a
    // stalled slot is handed on; the low total the reporter saw, with slow slots that do take data, is proved by
    // revReporterSlowParts: 6.16 212 KiB/s of 300 there, 298 here)
    void reporterSlots()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        // [upwin-617] where the system tells nothing of what waits in it (mx::systemTellsNothing) a slot without requests
        // is one whose client has not asked for this long, whatever went to the system (eMule's rule as eMule has it):
        // the one that stopped reading too, as it asks no more. 40 s there: above the stall time, so that the stall rule
        // is seen for the one that stopped reading (all it asked for at the system after some 7 s, then 25 s), and above
        // the slow one's block (180 KiB at 30 KiB/s, 6 s)
        ed2kUploadTimes(mx::systemTellsNothing() ? 40000 : 4000, 120000, 25000, 120000);
        auto restore = qScopeGuard([] { ed2kUploadTimes(-1, -1, -1, -1); });
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        const int kbs = 300;
        lim.setLimits(0, kbs * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        DownOpts normal, slow, dead, mute;
        slow.slowBps = 30 * 1024;
        dead.stopReadAfterMs = 4000;
        mute.stopAskAfterMs = 2000;
        QList<Down *> downs;
        const QStringList names{QStringLiteral("takes all"), QStringLiteral("slow"), QStringLiteral("stops reading"), QStringLiteral("stops asking")};
        for (const DownOpts &o : {normal, slow, dead, mute}) QVERIFY(downs.emplace_back(side->add(o)));
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : downs) if (d->got() <= 0) return false; return true; }, 30000));
        const qint64 t0 = side->log.isEmpty() ? 0 : side->log.constLast().first;   // about the first data of the four
        for (int i = 0; i < 4; ++i) QVERIFY(downs.emplace_back(side->add(normal)));   // queued
        slotsrev::Timeline tl;
        const int ms = 55000, step = 250;
        slotsrev::run(tl, ms, step, [&] { return int(downs.size()); }, [&](int i) { return downs[i]->got(); }, [&] { return lim.upAsks; });
        // the slot of the one that stopped reading: when it was given back, and what the upload lines said before
        qint64 cutAt = -1, muteAt = -1, cut2At = -1;
        int socketBooked = 0, limitBooked = 0, stalledPart = 0;
        // [upwin-617] where the system tells nothing the one that stops asking owes a request as the one that stops
        // reading does (all it asked for went to the system, no request since): the stall rule may take its slot first
        const bool untold = mx::systemTellsNothing();
        for (const auto &[at, line] : std::as_const(side->log)) {
            if (cutAt >= 0 && cut2At < 0 && line.contains(QLatin1String("takes no data"))) cut2At = at;
            if (cutAt < 0 && line.contains(QLatin1String("takes no data"))) cutAt = at;
            if (muteAt < 0 && line.contains(QLatin1String("no requests for"))) muteAt = at;
            if (!line.contains(QLatin1String("uploads under the shared limit")) || at < t0 || (cutAt >= 0 && at > cutAt)) continue;
            // an upload that moved under 20 KiB in the 10 s with its data waiting
            static const QRegularExpression re(
                QStringLiteral("#\\d+ (\\d+) KiB of file data, the client took (\\d+) KiB, part (\\d+) KiB/s[^;]*?waited for the limit (\\d+) %, the socket (\\d+) %"));
            for (auto m = re.globalMatch(line); m.hasNext();) {
                const auto x = m.next();
                if (x.captured(2).toInt() >= 20) continue;
                // [upwin-617] where the system tells nothing, a stalled upload once all it asked for went out: the 10 s
                // in which its blocks still went to the system at its part (the limit's time) took nothing as far as
                // eD2k can tell (no request since)
                if (untold && x.captured(1).toInt() >= 20) continue;
                if (x.captured(5).toInt() >= 80) ++socketBooked;
                if (x.captured(4).toInt() >= 50) ++limitBooked;
                stalledPart = qMax(stalledPart, x.captured(3).toInt());
            }
        }
        // the last 12 s: who got data, and how much
        const int last = 12000 / step;
        QList<double> avg;
        double total = 0;
        QStringList each;
        for (int i = 0; i < downs.size(); ++i) {
            qint64 n = 0;
            for (qsizetype k = tl.b[i].size() - last; k < tl.b[i].size(); ++k) n += qMax<qint64>(0, tl.b[i][k]);
            avg << double(n) / 1024 / (last * step / 1000.0);
            total += avg.back();
            each << QStringLiteral("%1 %2").arg(i < 4 ? names[i] : QStringLiteral("queued %1").arg(i - 3)).arg(avg.back(), 0, 'f', 1);
        }
        int taking = 0;
        double lo = 1e18, hi = 0;
        for (int i = 0; i < downs.size(); ++i) {
            if (avg[i] < 1) continue;
            ++taking;
            if (i == 1) continue;   // the slow one takes what it reads
            lo = qMin(lo, avg[i]);
            hi = qMax(hi, avg[i]);
        }
        // the largest second at the downloaders (what their sockets gave them), as the mean of 2 s (8 steps at a time:
        // [ed2kslots-617] r2 one second of 345 to 350 KiB against 345 allowed came under load, the timer's steps)
        double maxSec = 0;
        for (qsizetype k = 0; k + 8 <= tl.b[0].size(); ++k) {
            qint64 n = 0;
            for (int i = 0; i < downs.size(); ++i)
                for (int j = 0; j < 8; ++j) n += qMax<qint64>(0, tl.b[i][k + j]);
            maxSec = qMax(maxSec, double(n) / 1024 / 2);
        }
        const QString text = QStringLiteral("issue 69 at %1 KiB/s, own 4 slots: last 12 s [%2], total %3 KiB/s, uploads taking data %4, smallest/largest "
                                            "%5, the silent one's slot given back after %6 s, the one that stopped reading after %7 s, upload lines "
                                            "booking a stalled upload to the socket %8, to the limit %9 (its part of the limit at most %11 KiB/s), largest second %10 KiB")
                                 .arg(kbs).arg(each.join(QStringLiteral(", "))).arg(total, 0, 'f', 1).arg(taking).arg(hi > 0 ? lo / hi : 0, 0, 'f', 2)
                                 .arg(muteAt < 0 ? -1.0 : double(muteAt - t0) / 1000, 0, 'f', 1).arg(cutAt < 0 ? -1.0 : double(cutAt - t0) / 1000, 0, 'f', 1)
                                 .arg(socketBooked).arg(limitBooked).arg(maxSec, 0, 'f', 0).arg(stalledPart);
        qInfo("UPLIMIT %s", qPrintable(text));
        QStringList bad;
        if (cutAt < 0) bad << QStringLiteral("the upload that stopped reading kept its slot");
        if (muteAt < 0 && (!untold || cut2At < 0)) bad << QStringLiteral("the upload that stopped asking kept its slot");
        if (taking != 4) bad << QStringLiteral("%1 uploads take data, not 4 (own slots)").arg(taking);
        if (total < 0.9 * kbs) bad << QStringLiteral("the limit is not used (%1 of %2 KiB/s)").arg(total, 0, 'f', 1).arg(kbs);
        if (hi <= 0 || lo / hi < 0.8) bad << QStringLiteral("uneven shares");
        if (socketBooked == 0 || limitBooked > 0) bad << QStringLiteral("the upload line does not book the stalled upload to its socket");
        if (stalledPart > kbs / 10) bad << QStringLiteral("the stalled upload is counted for a part of the limit");
        // the slow one keeps its slot: it takes what it reads, and its last blocks wait for it in the buffers longer
        // than the 4 s a slot may ask for nothing here (6.16 took that for a slot without requests)
        if (avg[1] < 5) bad << QStringLiteral("the slow upload lost its slot");
        if (maxSec > kbs * 1.15) bad << QStringLiteral("2 s of %1 KiB/s at the downloaders").arg(maxSec, 0, 'f', 0);
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // [ed2kslots-617] B4: an eD2k upload whose downloader stops reading for 13 s and then reads again, beside 3 that
    // take all they get, under 300 KiB/s. It takes its part until the buffers before it are full (the downloader's, the
    // system's, ours: about 6 s here), then nothing: the others get the whole limit. What was left for it in the
    // buffers comes at once when it reads again: the largest second at the downloaders stays within the limit, the
    // limiter's bucket and what one upload may have in its buffers. 6.16: the upload went on taking its part into our
    // socket buffer (256 KiB) and the system's, and the others stayed at a quarter of the limit each. ([ed2kslots-617] r2
    // the downloader has the segments of an internet line: on the loopback's the system's buffer starts at 2.6 MB)
    void stallRelease()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        const int kbs = 300;
        lim.setLimits(0, kbs * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        DownOpts pause;
        pause.stopReadAfterMs = 3000;
        pause.readAgainAfterMs = 16000;
        QList<Down *> downs;
        for (int i = 0; i < 3; ++i) QVERIFY(downs.emplace_back(side->add(DownOpts{})));
        QVERIFY(downs.emplace_back(side->add(pause)));
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : downs) if (d->got() <= 0) return false; return true; }, 30000));
        slotsrev::Timeline tl;
        const int step = 250;
        // [ed2kslots-617] r2 our socket buffer (Qt's) in front of the paused one, at every step: the cap under a limit
        qint64 backlogMost = 0;
        slotsrev::run(tl, 21000, step, [&] { return int(downs.size()); }, [&](int i) {
            if (i == 3) backlogMost = qMax(backlogMost, ed2kSocketBacklog(side.get(), downs[3]));
            return downs[i]->got();
        }, [&] { return lim.upAsks; });
        double maxSec = 0, pausedMax = 0, othersDuring = 0;
        qsizetype at = 0;
        for (qsizetype k = 0; k + 4 <= tl.b[0].size(); ++k) {
            qint64 n = 0, p = 0;
            for (int i = 0; i < downs.size(); ++i)
                for (int j = 0; j < 4; ++j) n += qMax<qint64>(0, tl.b[i][k + j]);
            for (int j = 0; j < 4; ++j) p += qMax<qint64>(0, tl.b[3][k + j]);
            if (double(n) / 1024 > maxSec) { maxSec = double(n) / 1024; at = k; }
            pausedMax = qMax(pausedMax, double(p) / 1024);
        }
        // the others once the buffers before it were full (11 s to 14 s of the run, before it reads again at about 15 s)
        for (int i = 0; i < 3; ++i)
            for (qsizetype k = 11000 / step; k < 14000 / step; ++k) othersDuring += double(qMax<qint64>(0, tl.b[i][k])) / 1024 / 3.0;
        QStringList secs;
        for (qsizetype k = 0; k + 4 <= tl.b[3].size(); k += 4)
            secs << QString::number(double(tl.b[3][k] + tl.b[3][k + 1] + tl.b[3][k + 2] + tl.b[3][k + 3]) / 1024, 'f', 0);
        const QString text = QStringLiteral("stall and release at %1 KiB/s: the paused upload per second [%2], the others while it paused %3 KiB/s, "
                                            "largest second at the downloaders %4 KiB (from %5 s), the paused one's largest second %6 KiB, our "
                                            "socket buffer in front of it at most %7 KiB")
                                 .arg(kbs).arg(secs.join(QLatin1Char(' '))).arg(othersDuring, 0, 'f', 1).arg(maxSec, 0, 'f', 0)
                                 .arg(double(at) * step / 1000, 0, 'f', 2).arg(pausedMax, 0, 'f', 0).arg(backlogMost / 1024);
        qInfo("UPLIMIT %s", qPrintable(text));
        QStringList bad;
        if (othersDuring < 0.93 * kbs) bad << QStringLiteral("the others did not get what the paused upload left");
        // [ed2kslots-617] r2 our socket buffer's cap under a limit: a quarter of a second of the upload's part, at least
        // 64 KiB (75 KiB/s here: 64 KiB), and the packet that went over it (10 KiB and its head)
        if (backlogMost > (64 + 11) * 1024) bad << QStringLiteral("our socket buffer held %1 KiB in front of the paused upload").arg(backlogMost / 1024);
        // what the paused upload may get in one second once it reads again: what it asked for and had not got, all of
        // it in the buffers before it ([ed2kslots-617] r2: ours, 64 KiB under a limit, the system's, its own size since
        // round 2, and the downloader's), never more than its 3 blocks of 180 KiB, and its share for that second. The
        // others stay at their shares meanwhile: the second at the downloaders is the limit and that
        const double held = 3 * 180, allowed = kbs * 1.1 + held;
        if (pausedMax > held + kbs / 4.0) bad << QStringLiteral("the paused upload got %1 KiB in a second (allowed %2)").arg(pausedMax, 0, 'f', 0).arg(held + kbs / 4.0, 0, 'f', 0);
        if (maxSec > allowed) bad << QStringLiteral("a second of %1 KiB at the downloaders (allowed %2)").arg(maxSec, 0, 'f', 0).arg(allowed, 0, 'f', 0);
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // [ed2kslots-617] the owner's rule: what a slow upload does not take goes to the other uploads, of its network and
    // of the others, at once. Three eD2k uploads and one slow one (it reads about 18 KiB/s) under 300 KiB/s: about 90
    // each, what the downloaders receive at the limit; the same with an upload of another network beside them
    void slowLeavesRest_data()
    {
        QTest::addColumn<int>("other");
        QTest::addRow("eD2k only") << -1;
        QTest::addRow("beside Gnutella") << int(Gnut);
        QTest::addRow("beside BitTorrent") << int(Bt1);
    }
    void slowLeavesRest()
    {
        QFETCH(int, other);
        QList<Want> wants{{Ed2k, 1, DownOpts{30 * 1024, false, 0}}, {Ed2k, 3}};
        if (other >= 0) wants << Want{Kind(other), 1};
        const Result r = measure(QStringLiteral("1 slow eD2k + 3 eD2k") + (other >= 0 ? QStringLiteral(" + 1 %1").arg(QString::fromLatin1(QTest::currentDataTag()).section(QLatin1Char(' '), 1)) : QString()),
                                 300, wants, 10000, askedAheadSettleMs());
        // [ed2kslots-617] r2 the slow downloader has the segments of an internet line now and reads its 30 KiB/s (on the
        // loopback's it read 18): the limiter then lets through 94 to 96 % of the limit, as well with round 1's send
        // buffer put back (measured): what a flow that asks for a batch now and then costs in the limiter's shares, a
        // matter of the limiter. Before: 95 % let through, 95 % received
        QStringList bad = judge(r, other == int(Bt1) ? 0.7 : 0.8, 0.93);
        if (!r.avg.isEmpty() && r.avg[0] > 34) bad << QStringLiteral("the slow reader is counted for more than it reads");
        // what the downloaders received, of the limit: 6.16 charged the slow one for what piled up in its buffers (our
        // 256 KiB and a system buffer that grew), 86 to 92 % reached the downloaders with the limiter at 97 to 99 %
        const double minPayload = 0.92;
        if (!r.avg.isEmpty() && r.payload < minPayload) bad << QStringLiteral("the downloaders received %1 % of the limit").arg(r.payload * 100, 0, 'f', 1);
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + r.text));
    }

    // [ed2kslots-617] r2 the rule of mx/upload_stall.h on Gnutella, Soulseek and the OctoMX network (here a window of
    // 20 s, not the program's 60: the threshold of 60 KiB per window is then 3 KiB/s). Three uploads under 300 KiB/s, 3
    // slots: one whose downloader stops reading 2 s after its first data (its connection open; on the OctoMX network the
    // link to it carries 1 byte a second from then on: librats reads every socket itself), one that trickles 1 KiB/s
    // (a third of the threshold; 512 B/s on the OctoMX network), one that is slow but steady (8 KiB/s). For 30 s nobody is queued: all three keep their
    // slots. Then three downloads queue: the one that stopped and the one that trickles go back to the queue within
    // seconds (the window is past), two of the queued take their slots, the third waits on, and the steady one keeps its
    // slot beside it; the one that stopped asks again and is queued (its hold). 6.16: Gnutella gave the slot back after
    // 90 s without a write, also with nobody queued, and kept it for a trickle; Soulseek ended the upload after 60 s
    // without a write the same way; the OctoMX network kept both for ever
    void stallRule_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addRow("Gnutella") << int(Gnut);
        QTest::addRow("Soulseek") << int(Slsk);
        QTest::addRow("OctoMX network") << int(Ovl);
    }
    void stallRule()
    {
        QFETCH(int, kind);
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        const int kbs = 300;
        const qint64 windowMs = 20000;
        lim.setLimits(0, kbs * 1024);
        // [upwin-617] below: before the one that stops (its receive buffer 128 KiB) and the one that trickles (16 KiB)
        const qint64 hidden = mx::systemTellsNothing() ? qMax(systemHoldsForAStoppedReader(), systemHoldsForAStoppedReader(16384)) : 0;
        std::unique_ptr<Side> side = make(Kind(kind));
        side->stallTimes(windowMs, 600000);
        QVERIFY(side->start(&lim, root.path(), 3));
        DownOpts stop, trickle, steady;
        stop.stopReadAfterMs = 2000;
        // on the OctoMX network what the downloader took is what its link acknowledged: librats' own packets and our
        // control messages to it as well (about 600 B/s here, with 1 byte a second of data): its trickle is 512 B/s
        trickle.slowBps = kind == int(Ovl) ? 512 : 1024;
        steady.slowBps = 8 * 1024;
        QList<Down *> downs;
        for (const DownOpts &o : {stop, trickle, steady}) QVERIFY(downs.emplace_back(side->add(o)));
        // [mac-617] the three once a second: a line each always, every sample on a failure
        WireWatch watchStop(side.get(), downs[0], 1000), watchTrickle(side.get(), downs[1], 1000), watchSteady(side.get(), downs[2], 1000);
        auto wireLines = qScopeGuard([&] {
            const std::pair<const char *, WireWatch *> ws[] = {{"stops", &watchStop}, {"trickles", &watchTrickle}, {"steady", &watchSteady}};
            for (const auto &[who, w] : ws) {
                qInfo("UPLIMIT wire stallRule %s (the one that %s): %s", QTest::currentDataTag(), who, qPrintable(w->summary()));
                if (QTest::currentTestFailed()) w->print(who);
            }
        });
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : downs) if (d->got() <= 0) return false; return true; }, 30000));
        auto lost = [&] {
            int n = 0;
            for (const auto &l : std::as_const(side->log)) n += l.second.contains(QLatin1String("went back to the queue"));
            return n;
        };
        // nobody queued, a window and 10 s
        const qint64 steady0 = downs[2]->got();
        QTest::qWait(int(windowMs) + 10000);
        const int lostAlone = lost();
        const double steadyAlone = double(downs[2]->got() - steady0) / 1024 / ((windowMs + 10000) / 1000.0);
        // three queued
        for (int i = 0; i < 3; ++i) QVERIFY(downs.emplace_back(side->add(DownOpts{})));
        QElapsedTimer t;
        t.start();
        QList<qint64> at;
        // [upwin-617] where the system tells nothing of what waits in it (mx::systemTellsNothing: Windows before 10
        // 1703, Wine) a downloader that stops or trickles is seen once the system's buffer before it is full, and its
        // slot goes up to a window later (mx/upload_stall.h): its window starts again there. The buffer fills at its
        // part of the limit (a quarter at least: a third, less what the steady one and the system's growth take); its
        // size is measured beside (Wine's Linux sockets: megabytes, 20 s and more to fill; Windows' dynamic buffering:
        // about the ideal send backlog). Elsewhere within 6 s of the queue
        const qint64 fillMs = hidden * 1000 / (kbs * 1024 / 4);
        const qint64 lateMs = qMax<qint64>(6000, fillMs + windowMs - (windowMs + 10000) + 6000);
        const int phase2 = int(qMax<qint64>(15000, lateMs + 2000));
        const qint64 steady1 = downs[2]->got();
        while (t.elapsed() < phase2) {
            QTest::qWait(100);
            while (at.size() < lost() - lostAlone) at << t.elapsed();
        }
        const double steadyQueued = double(downs[2]->got() - steady1) / 1024 / (phase2 / 1000.0);
        QList<qint64> queuedGot{downs[3]->got(), downs[4]->got(), downs[5]->got()};
        std::sort(queuedGot.begin(), queuedGot.end(), std::greater<qint64>());
        const qint64 q1 = queuedGot[0], q2 = queuedGot[1], q3 = queuedGot[2];
        const int again = side->askAgain(downs[0]);
        QStringList times;
        for (qint64 x : std::as_const(at)) times << QString::number(double(x) / 1000, 'f', 1);
        QStringList lines;
        for (const auto &l : std::as_const(side->log))
            if (l.second.contains(QLatin1String("went back to the queue"))) lines << l.second;
        const QString text = QStringLiteral("%1, window %2 s: slots lost with nobody queued %3; after three queued: lost at [%4] s, the queued took "
                                            "%5, %6 and %7 KiB, the steady one %8 KiB/s alone and %9 KiB/s beside them; the one that stopped asked "
                                            "again: %10 (the system holds unseen %12 bytes: due within %13 s) | %11")
                                 .arg(QString::fromLatin1(side->name())).arg(windowMs / 1000).arg(lostAlone).arg(times.join(QStringLiteral(", ")))
                                 .arg(q1 / 1024).arg(q2 / 1024).arg(q3 / 1024).arg(steadyAlone, 0, 'f', 1).arg(steadyQueued, 0, 'f', 1).arg(again)
                                 .arg(lines.join(QStringLiteral(" / "))).arg(hidden).arg(lateMs / 1000);
        qInfo("STALL %s", qPrintable(text));
        QStringList bad;
        if (lostAlone > 0) bad << QStringLiteral("a slot was given back with nobody queued");
        if (at.size() < 2) bad << QStringLiteral("the one that stopped and the one that trickles kept their slots");
        else if (at[1] > lateMs) bad << QStringLiteral("their slots went back late (after %1 s)").arg(lateMs / 1000);
        if (at.size() > 2) bad << QStringLiteral("the steady one lost its slot");
        if (q2 < 256 * 1024) bad << QStringLiteral("two queued downloads did not get the two slots");
        if (steadyQueued < 1.5) bad << QStringLiteral("the steady one stopped getting data");
        const int queuedAnswer = kind == int(Gnut) ? 503 : 1;
        if (again != queuedAnswer) bad << QStringLiteral("the one that stopped is not queued when it asks again");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // [ed2kslots-617] r2 the shared slots (2): a Gnutella upload whose downloader stops reading frees its slot for an eD2k
    // client that waits for one, once the window is past (20 s here); the steady Gnutella upload beside it keeps its own
    void stallFreesSharedSlot()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        const qint64 windowMs = 20000;
        const qint64 hidden = mx::systemTellsNothing() ? systemHoldsForAStoppedReader() : 0;   // [upwin-617] below
        std::unique_ptr<Side> g = make(Gnut), e = make(Ed2k);
        g->settings()->setValue(QStringLiteral("transfers/maxUploads"), 2);
        mx::UploadSlots pool(g->settings());
        g->pool = &pool;
        e->pool = &pool;
        g->stallTimes(windowMs, 600000);
        QVERIFY(g->start(&lim, root.path() + QStringLiteral("/g"), 0));
        QVERIFY(e->start(&lim, root.path() + QStringLiteral("/e"), 0));
        DownOpts stop, steady;
        stop.stopReadAfterMs = 2000;
        steady.slowBps = 8 * 1024;
        Down *gs = g->add(stop), *gk = g->add(steady);
        QVERIFY(gs && gk);
        QVERIFY(QTest::qWaitFor([&] { return pool.usedBy(mx::Net::Gnutella) == 2 && gs->got() > 0 && gk->got() > 0; }, 15000));
        QElapsedTimer t;
        t.start();   // about the first data: the one that stops, stops 2 s later
        Down *ed = e->add(DownOpts{});
        QVERIFY(ed);
        // [upwin-617] where the system tells nothing (as stallRule): seen once the system's buffer before the stopped
        // downloader is full (filled at half the limit at least), its slot a window later
        const qint64 fillMs = hidden * 1000 / (300 * 1024 / 2);
        QTest::qWait(3000);
        const int ed2kEarly = pool.usedBy(mx::Net::ED2K);
        const bool took = QTest::qWaitFor([&] { return pool.usedBy(mx::Net::ED2K) == 1 && ed->got() > 0; }, int(windowMs + fillMs) + 20000);
        const qint64 tookAt = t.elapsed();
        const qint64 k0 = gk->got();
        QTest::qWait(10000);
        const qint64 edGot = ed->got(), keptKiB = (gk->got() - k0) / 1024;
        const QString text = QStringLiteral("shared slots 2: eD2k running %1 at 3 s, the eD2k client %2 after %3 s (stop at 2 s, window %4 s), it got %5 KiB, "
                                            "the steady Gnutella upload %6 KiB in the last 10 s, Gnutella running %7")
                                 .arg(ed2kEarly).arg(took ? QStringLiteral("took the slot") : QStringLiteral("still waits"))
                                 .arg(double(tookAt) / 1000, 0, 'f', 1).arg(windowMs / 1000).arg(edGot / 1024).arg(keptKiB).arg(pool.usedBy(mx::Net::Gnutella));
        qInfo("STALL %s", qPrintable(text));
        const int gnutRunning = pool.usedBy(mx::Net::Gnutella);
        e.reset();   // before the pool they give their slots back to
        g.reset();
        QStringList bad;
        if (ed2kEarly != 0) bad << QStringLiteral("eD2k had a slot before the stalled one gave its slot back");
        if (!took) bad << QStringLiteral("the slot of the stalled Gnutella upload did not go to the eD2k client");
        else if (tookAt > windowMs + fillMs + 12000) bad << QStringLiteral("late (the system holds unseen %1 bytes)").arg(hidden);
        if (keptKiB < 20 || gnutRunning != 1) bad << QStringLiteral("the steady Gnutella upload lost its slot");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // [ed2kslots-617] r2 a slot is given back only for a queued download that could START, not for one on its hold
    // (the review of round 1: eD2k counted a client on its hold, and the slot went to nobody). 2 slots, a window of 8 s:
    // A stops reading 1 s after its first data, B 14 s after its, C is queued. A goes back to the queue for C and asks
    // again at once (queued: on its hold of 600 s); then B stops, with only A waiting: B keeps its slot
    void stallNotForAHeldOne_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addRow("Gnutella") << int(Gnut);
        QTest::addRow("Soulseek") << int(Slsk);
        QTest::addRow("OctoMX network") << int(Ovl);
    }
    void stallNotForAHeldOne()
    {
        QFETCH(int, kind);
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        const qint64 windowMs = 8000;
        // [upwin-617] where the system tells nothing of what waits in it (mx::systemTellsNothing) a downloader that stops
        // is seen once the system's buffer before it is full (mx/upload_stall.h), at its part (150 KiB/s); its size is
        // measured here (Wine: megabytes): A's slot goes that much later, and B's would
        const qint64 hidden = mx::systemTellsNothing() ? systemHoldsForAStoppedReader() : 0;
        const qint64 fillMs = hidden * 1000 / (150 * 1024);
        std::unique_ptr<Side> side = make(Kind(kind));
        side->stallTimes(windowMs, 600000);
        QVERIFY(side->start(&lim, root.path(), 2));
        DownOpts a, b;
        a.stopReadAfterMs = 1000;
        b.stopReadAfterMs = 14000;
        Down *da = side->add(a), *db = side->add(b);
        QVERIFY(da && db);
        QVERIFY(QTest::qWaitFor([&] { return da->got() > 0 && db->got() > 0; }, 30000));
        QElapsedTimer t;
        t.start();   // about the first data of both
        Down *dc = side->add(DownOpts{});
        QVERIFY(dc);
        auto lost = [&] {
            int n = 0;
            for (const auto &l : std::as_const(side->log)) n += l.second.contains(QLatin1String("went back to the queue"));
            return n;
        };
        const bool first = QTest::qWaitFor([&] { return lost() >= 1; }, int(windowMs + 15000 + fillMs));
        const qint64 firstAt = t.elapsed();
        const int again = first ? side->askAgain(da) : -1;
        const bool cTook = QTest::qWaitFor([&] { return dc->got() > 0; }, 10000);
        // B stops at 14 s; the window and its buffers: lost by about 26 s if it went for A
        while (t.elapsed() < 40000 + fillMs) QTest::qWait(200);
        const int n = lost();
        const qint64 bGot = db->got();
        const QString text = QStringLiteral("%1, window %2 s: A went back at %3 s, asked again: %4, C took its slot %5; slots given back in %9 s: %6 "
                                            "(B with only A, on its hold, queued: %7), B got %8 KiB (the system holds unseen %10 bytes)")
                                 .arg(QString::fromLatin1(side->name())).arg(windowMs / 1000).arg(double(firstAt) / 1000, 0, 'f', 1).arg(again)
                                 .arg(cTook).arg(n).arg(n > 1 ? QStringLiteral("given back") : QStringLiteral("kept")).arg(bGot / 1024)
                                 .arg((40000 + fillMs) / 1000).arg(hidden);
        qInfo("STALL %s", qPrintable(text));
        QStringList bad;
        if (!first) bad << QStringLiteral("A kept its slot with C queued");
        if (again != (kind == int(Gnut) ? 503 : 1)) bad << QStringLiteral("A is not queued when it asks again");
        if (!cTook) bad << QStringLiteral("C did not get A's slot");
        if (n != 1) bad << QStringLiteral("B's slot was given back for a download on its hold");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // [ed2kslots-617] r2 an upload that ends because its downloader takes nothing counts what it took, not what was written
    // for it: what waits in the buffers goes with the connection (the review of round 1: "upload ended, 512000 bytes
    // sent" for a client that took 42 KiB). One slot, a window of 8 s: A stops reading 1 s after its first data, B is
    // queued. As A's slot goes (at its line), the network's traffic counter for uploads (A's only) is what reached A's
    // computer, read and unread, and on eD2k so is the "upload ended" line's count. 6.17 round 1: both had what sat in
    // our socket buffer and the system's on top
    void stallDropNotCounted_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addRow("eD2k") << int(Ed2k);
        QTest::addRow("Gnutella") << int(Gnut);
        QTest::addRow("Soulseek") << int(Slsk);
    }
    void stallDropNotCounted()
    {
        QFETCH(int, kind);
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        ed2kUploadTimes(45000, 90000, 8000, 600000);
        auto restore = qScopeGuard([] { ed2kUploadTimes(-1, -1, -1, -1); });
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Kind(kind));
        side->stallTimes(8000, 600000);
        QVERIFY(side->start(&lim, root.path(), 1));
        DownOpts a;
        a.stopReadAfterMs = 1000;
        Down *da = side->add(a);
        QVERIFY(da);
        QVERIFY(QTest::qWaitFor([&] { return da->got() > 0; }, 30000));
        const mx::Net net = kind == int(Ed2k) ? mx::Net::ED2K : kind == int(Gnut) ? mx::Net::Gnutella : mx::Net::Soulseek;
        const QLatin1String mark(kind == int(Ed2k) ? "the client takes no data:" : "went back to the queue");
        qint64 booked = -1, reached = -1, got = 0;
        side->onLog = [&](const QString &line) {
            if (booked >= 0 || !line.contains(mark)) return;
            booked = lim.payloadTotal(mx::RateLimiter::Up, net);
            got = da->got();
            reached = got + qMax<qint64>(0, da->unread());
        };
        QVERIFY(side->add(DownOpts{}));
        const bool cut = QTest::qWaitFor([&] { return booked >= 0; }, 30000);
        side->onLog = nullptr;
        qint64 ended = -1;
        static const QRegularExpression re(QStringLiteral("upload ended, (\\d+) bytes sent \\(the client takes no data\\)"));
        for (const auto &l : std::as_const(side->log))
            if (const auto m = re.match(l.second); m.hasMatch()) ended = m.captured(1).toLongLong();
        const qint64 excess = booked - reached, endedExcess = ended - reached;
        const QString text = QStringLiteral("%1: as the slot went, A read %2 bytes and had %3 more unread; the traffic counter has %4 (%5 more); "
                                            "the upload ended line %6 (%7 more)")
                                 .arg(QString::fromLatin1(side->name())).arg(got).arg(reached - got).arg(booked).arg(excess).arg(ended).arg(endedExcess);
        qInfo("STALL %s", qPrintable(text));
        QVERIFY2(cut, qPrintable(text));
        // the bytes that came are the file's (the counter's) and a part packet's or reply's head (ours: under 1 %)
        const qint64 slack = 16 * 1024 + reached / 100;
        // [upwin-617] where the system tells nothing of what waits in it (Windows before 10 1703, Wine: SIO_TCP_INFO
        // refused) what it holds unsent for A cannot be taken back: the counter may have that much more (measured
        // beside: tens of KiB on Windows, megabytes under Wine), never less than what reached A
        const qint64 hidden = mx::systemTellsNothing() ? systemHoldsForAStoppedReader() : 0;
        QStringList bad;
        if (excess < -slack || excess > slack + hidden) bad << QStringLiteral("the traffic counter has what never left");
        if (kind == int(Ed2k) && (ended < 0 || endedExcess < -slack || endedExcess > slack + hidden))
            bad << QStringLiteral("the upload ended line counts what never left");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text + QStringLiteral(" (the system holds unseen: %1)").arg(hidden)));
    }

    // [ed2kslots-617] r2 the hold of an eD2k client whose slot went for taking no data binds the START of an upload for it,
    // whoever calls (the review of round 1: its own request cleared the hold, and a short queue looped it: stall a
    // minute, back, stall a minute). One slot: A stops reading, B is queued; A's slot goes to B, A asks again at once on
    // a new connection (it is told a queue rank); then B stops asking and its slot is given back (no requests, its own
    // hold): the slot stays free, A does not get it before its hold ends
    void ed2kStallHoldBindsStart()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        // [upwin-617] where the system tells nothing (mx::systemTellsNothing) A, which asks no more, would go without
        // requests first: the time without requests above the stall time there (A: its 3 blocks at the system after
        // some 2 s, then 6 s)
        ed2kUploadTimes(mx::systemTellsNothing() ? 12000 : 4000, 90000, 6000, 120000);
        auto restore = qScopeGuard([] { ed2kUploadTimes(-1, -1, -1, -1); });
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 1));
        DownOpts a, b;
        a.stopReadAfterMs = 1000;
        b.stopAskAfterMs = 6000;
        Down *da = side->add(a);
        QVERIFY(da);
        QVERIFY(QTest::qWaitFor([&] { return da->got() > 0; }, 30000));
        Down *db = side->add(b);
        QVERIFY(db);
        auto has = [&](const char *what) {
            for (const auto &l : std::as_const(side->log))
                if (l.second.contains(QLatin1String(what))) return true;
            return false;
        };
        const bool cut = QTest::qWaitFor([&] { return has("the client takes no data:"); }, 25000);
        const int again = cut ? side->askAgain(da) : -1;
        const bool bTook = QTest::qWaitFor([&] { return db->got() > 0; }, 10000);
        const qint64 a0 = da->got();
        const bool freed = QTest::qWaitFor([&] { return has("no requests for"); }, 25000);
        QTest::qWait(8000);
        const qint64 aGot = da->got() - a0;
        const QString text = QStringLiteral("eD2k: A's slot went %1, A asked again at once: %2 (1: queued), B took the slot %3, B's slot given back %4, "
                                            "A got %5 bytes since (its hold 120 s)")
                                 .arg(cut).arg(again).arg(bTook).arg(freed).arg(aGot);
        qInfo("STALL %s", qPrintable(text));
        QStringList bad;
        if (!cut || again != 1 || !bTook || !freed) bad << QStringLiteral("the row did not get where it looks");
        if (aGot > 0) bad << QStringLiteral("A got a slot on its hold because it asked itself");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // [ed2kslots-617] r2 an eD2k upload that takes no data on the Kad buddy link (kept open; the connection our download
    // from that client runs on takes the same branch): its slot goes to the queued client, the link stays open, and
    // OP_OUTOFPARTREQS reaches the client when it reads again (any other connection is closed)
    void ed2kStallKeepsBuddyLink()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        ed2kUploadTimes(45000, 90000, 6000, 120000);
        auto restore = qScopeGuard([] { ed2kUploadTimes(-1, -1, -1, -1); });
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 1));
        DownOpts a;
        a.stopReadAfterMs = 1000;
        a.readAgainAfterMs = 22000;
        Down *da = side->add(a);
        QVERIFY(da);
        QVERIFY(QTest::qWaitFor([&] { return da->got() > 0; }, 30000));
        QVERIFY(ed2kKeepOpen(side.get(), da));
        Down *db = side->add(DownOpts{});
        QVERIFY(db);
        auto has = [&](const char *what) {
            for (const auto &l : std::as_const(side->log))
                if (l.second.contains(QLatin1String(what))) return true;
            return false;
        };
        const bool cut = QTest::qWaitFor([&] { return has("the client takes no data:"); }, 20000);
        const bool bTook = QTest::qWaitFor([&] { return db->got() > 0; }, 10000);
        const bool told = QTest::qWaitFor([&] { return ed2kOutOfParts(da) > 0; }, 25000);
        QTest::qWait(1000);
        const bool open = ed2kConnected(da);
        const QString text = QStringLiteral("eD2k on the buddy link: A's slot went %1, B took it %2, A read OP_OUTOFPARTREQS %3, A's link open %4")
                                 .arg(cut).arg(bTook).arg(told).arg(open);
        qInfo("STALL %s", qPrintable(text));
        QVERIFY2(cut && bTook, qPrintable(text));
        QVERIFY2(open && told, qPrintable(QStringLiteral("the buddy link was closed or not told | ") + text));
    }

    // [ed2kslots-617] r2 rows on a line with a round trip (MX_UPLIMIT_NETEM: the wrapper's loopback with the MTU of an
    // internet line, 1500, and delayed with netem, 100 ms each way, before the test starts; on the plain loopback the
    // system's queue stays small and these show nothing). The system's send buffer is the system's own (round 1 set a
    // quarter of a second of the limit: capped at net.core.wmem_max and no longer grown, also once the limit was gone).
    // An upload whose connection opened under 300 KiB/s: under 2 MiB/s it gets what it gets with no limit (a downloader
    // as eMule asks for 3 blocks of 180 KiB at a time and waits a round trip for the next: about 900 KiB/s here, the
    // system's window starting again after each pause); 14 uploads under 10 MiB/s reach the limit and with no limit
    // what they take. The CPU per second it costs (our socket buffer's refills among it)
    void netemThroughput()
    {
        if (!qEnvironmentVariableIsSet("MX_UPLIMIT_NETEM")) QSKIP("MX_UPLIMIT_NETEM");
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 16));
        QList<Down *> downs;
        QVERIFY(downs.emplace_back(side->add(DownOpts{})));
        QVERIFY(QTest::qWaitFor([&] { return downs[0]->got() > 0; }, 30000));
        QTest::qWait(5000);
        auto total = [&] {
            qint64 n = 0;
            for (Down *d : std::as_const(downs)) n += d->got();
            return n;
        };
        // KiB/s over the last 8 of 14 s, and the CPU time of this process meanwhile (ms per s)
        auto phase = [&](double *cpu) {
            QTest::qWait(6000);
            const qint64 n0 = total();
            const std::clock_t c0 = std::clock();
            QElapsedTimer t;
            t.start();
            QTest::qWait(8000);
            *cpu = double(std::clock() - c0) * 1000.0 / CLOCKS_PER_SEC / (double(t.elapsed()) / 1000);
            return double(total() - n0) / 1024 / (double(t.elapsed()) / 1000);
        };
        double cpu[4] = {};
        lim.setLimits(0, 2 * 1024 * 1024);
        const double one2 = phase(&cpu[0]);
        lim.setLimits(0, 0);
        const double oneFree = phase(&cpu[1]);
        lim.setLimits(0, 10 * 1024 * 1024);
        for (int i = 0; i < 13; ++i) QVERIFY(downs.emplace_back(side->add(DownOpts{})));
        const double many10 = phase(&cpu[2]);
        lim.setLimits(0, 0);
        const double manyFree = phase(&cpu[3]);
        const QString text = QStringLiteral("round trip 200 ms, MTU 1500: 1 upload (opened under 300 KiB/s) under 2048 KiB/s %1 KiB/s (CPU %2 ms/s), with no limit "
                                            "%3 KiB/s (CPU %4 ms/s); 14 under 10240 KiB/s %5 KiB/s (CPU %6 ms/s), with no limit %7 KiB/s (CPU %8 ms/s)")
                                 .arg(one2, 0, 'f', 0).arg(cpu[0], 0, 'f', 0).arg(oneFree, 0, 'f', 0).arg(cpu[1], 0, 'f', 0).arg(many10, 0, 'f', 0)
                                 .arg(cpu[2], 0, 'f', 0).arg(manyFree, 0, 'f', 0).arg(cpu[3], 0, 'f', 0);
        qInfo("NETEM %s", qPrintable(text));
        QStringList bad;
        if (one2 < 0.9 * qMin(2048.0, oneFree)) bad << QStringLiteral("under 2 MiB/s one upload got less than with no limit");
        if (oneFree < 600) bad << QStringLiteral("one upload with no limit stayed under 600 KiB/s");
        if (many10 < 0.9 * qMin(10240.0, manyFree)) bad << QStringLiteral("14 uploads did not reach 10 MiB/s");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // [ed2kslots-617] r2 on the line with a round trip (MX_UPLIMIT_NETEM), no limit, one slot: A takes all, asks for its
    // last block at 2.8 s and stops reading at 3 s; B is queued. 4 s later what A's connection counts as taken is what
    // reached A's computer (read and unread): the bytes in the system's queue (not sent, or sent and not acknowledged)
    // are not taken. A's slot goes to B once the window (6 s) is past: A's data waits in the system's queue only, our
    // last write for it found no more waiting than goes out in half a second of what it took then, and once a second
    // the upload looks again at what it waits for (Ed2kConnection::refreshUpWait: it took nothing since). The review's
    // surviving mutants: N6 (taken without the system's queue), N9 (refreshUpWait never books the socket)
    void netemStoppedReader()
    {
        if (!qEnvironmentVariableIsSet("MX_UPLIMIT_NETEM")) QSKIP("MX_UPLIMIT_NETEM");
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        ed2kUploadTimes(60000, 90000, 6000, 120000);
        auto restore = qScopeGuard([] { ed2kUploadTimes(-1, -1, -1, -1); });
        Lim lim;
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 1));
        DownOpts a;
        a.stopAskAfterMs = 2800;
        a.stopReadAfterMs = 3000;
        Down *da = side->add(a);
        QVERIFY(da);
        QVERIFY(QTest::qWaitFor([&] { return da->got() > 0; }, 30000));
        QElapsedTimer t;
        t.start();
        QVERIFY(side->add(DownOpts{}));
        QTest::qWait(7000);
        const qint64 taken = ed2kTaken(side.get(), da), unsent = ed2kUnsent(side.get(), da), backlog = ed2kSocketBacklog(side.get(), da);
        const qint64 got = da->got(), reached = got + qMax<qint64>(0, da->unread());
        const qint64 excess = taken - reached;
        auto cutAt = [&]() -> qint64 {
            for (const auto &l : std::as_const(side->log))
                if (l.second.contains(QLatin1String("the client takes no data:"))) return l.first;
            return -1;
        };
        const bool cut = QTest::qWaitFor([&] { return cutAt() >= 0; }, 20000);
        const QString text = QStringLiteral("round trip 200 ms, no limit: A read %1 bytes, %2 more reached it unread; its connection counts %3 taken (%4 more), "
                                            "%5 not taken (our buffer %6, the system's queue %7); its slot went to B %8 s after its first data")
                                 .arg(got).arg(reached - got).arg(taken).arg(excess).arg(unsent).arg(backlog).arg(unsent - backlog)
                                 .arg(cut ? double(t.elapsed()) / 1000 : -1.0, 0, 'f', 1);
        qInfo("NETEM %s", qPrintable(text));
        QStringList bad;
        // a part packet's head per 10 KiB (under 0.3 %) and the hello: what A's computer got is not file data only
        if (qAbs(excess) > 32 * 1024 + reached / 200) bad << QStringLiteral("what A's connection counts as taken is not what reached it");
        if (unsent - backlog < 64 * 1024) bad << QStringLiteral("nothing waited in the system's queue (the row shows nothing)");
        if (!cut) bad << QStringLiteral("A kept its slot with B queued");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // [ed2kslots-617] r2 on the line with a round trip (MX_UPLIMIT_NETEM), under 8 MiB/s: two healthy eD2k uploads, each
    // held by what its downloader asks (3 blocks a round trip, about 2.7 MiB/s: the limit does not hold them), their data
    // queue empty between requests and up to a round trip of their rate unacknowledged. The upload line books their time
    // to the client's requests, not to the socket (round 1: anything over 32 KiB unacknowledged was the socket)
    void netemHealthyBooking()
    {
        if (!qEnvironmentVariableIsSet("MX_UPLIMIT_NETEM")) QSKIP("MX_UPLIMIT_NETEM");
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 8 * 1024 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        Down *d1 = side->add(DownOpts{}), *d2 = side->add(DownOpts{});
        QVERIFY(d1 && d2);
        QVERIFY(QTest::qWaitFor([&] { return d1->got() > 0 && d2->got() > 0; }, 30000));
        const qint64 from = side->log.isEmpty() ? 0 : side->log.constLast().first + 10000;
        QTest::qWait(32000);
        static const QRegularExpression re(
            QStringLiteral("#\\d+ \\d+ KiB of file data, the client took (\\d+) KiB, part (\\d+) KiB/s[^;]*?waited for the limit (\\d+) %, the socket (\\d+) %"));
        int lines = 0, socketMost = 0;
        QString last;
        for (const auto &[at, line] : std::as_const(side->log)) {
            if (at < from || !line.contains(QLatin1String("uploads under the shared limit"))) continue;
            for (auto m = re.globalMatch(line); m.hasNext();) {
                const auto x = m.next();
                if (x.captured(1).toInt() < 1024) continue;   // healthy: over 100 KiB/s
                ++lines;
                socketMost = qMax(socketMost, x.captured(4).toInt());
            }
            last = line;
        }
        const QString text = QStringLiteral("round trip 200 ms, 8 MiB/s, 2 uploads: %1 healthy upload figures, booked to the socket at most %2 % | %3")
                                 .arg(lines).arg(socketMost).arg(last);
        qInfo("NETEM %s", qPrintable(text));
        QVERIFY2(lines >= 2, qPrintable(text));
        QVERIFY2(socketMost <= 25, qPrintable(QStringLiteral("a healthy upload booked to the socket | ") + text));
    }

    // [limit-616] part C: under an upload limit a new eD2k slot only while every running upload keeps its minimum
    // (Ed2kCore::minSlotBps: 5 KiB/s or a twentieth of the limit, two slots whatever the limit); a lower limit cuts
    // no slot that runs. 15 eD2k downloads, 20 slots, 64 KiB/s: 12 run (6.15: all 15, at about 4 KiB/s each)
    void slotMinimum()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 64 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 20));
        QList<Down *> downs;
        for (int i = 0; i < 15; ++i) {
            downs << side->add(DownOpts{});
            QVERIFY(downs.back());
        }
        auto running = [&downs] {   // the downloads that got data in the last 6 s (a 10 KiB packet each 2 s at 64 KiB/s)
            QList<qint64> before;
            for (Down *d : downs) before << d->got();
            QTest::qWait(6000);
            int n = 0;
            for (int i = 0; i < downs.size(); ++i) n += downs[i]->got() > before[i] ? 1 : 0;
            return n;
        };
        auto started = [&downs] {
            int n = 0;
            for (Down *d : downs) n += d->got() > 0 ? 1 : 0;
            return n;
        };
        QTest::qWait(15000);
        const int at64 = running();
        QCOMPARE(at64, 12);
        QCOMPARE(started(), 12);
        lim.setLimits(0, 32 * 1024);   // the minimum allows 6 now: the 12 that run go on, no new one starts
        QTest::qWait(8000);
        QCOMPARE(running(), 12);
        QCOMPARE(started(), 12);
    }


    // [rev-limit-616] the shared slot pool beside the minimum rate per eD2k slot. At 10 KiB/s eD2k runs 2 uploads
    // (Ed2kCore::rateAllowsSlot) yet still tells the pool that 3 clients wait (UploadManager::reportWaiting does not
    // ask the minimum): the pool then holds a free slot for eD2k, which never takes it, and a Gnutella upload waits
    // the whole grace (connection timeout + 10 s = 35 s by default), again at every free slot after the next acquire
    // [limit-616] r2 a normal row: what eD2k tells the pool now is what UploadManager::reportWaiting says while the
    // minimum allows no new slot (none); poolNotHeldForEd2k below has the plugins themselves
    void revPoolHeldForEd2k()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        std::unique_ptr<Side> g = make(Gnut);
        QVERIFY(g->start(&lim, root.path(), 4));
        g->settings()->setValue(QStringLiteral("transfers/maxUploads"), 6);
        mx::UploadSlots pool(g->settings());
        QCOMPARE(pool.total(), 6);
        // eD2k as UploadManager reports it: 2 running (the most the minimum allows at 10 KiB/s), 3 clients waiting
        QVERIFY(pool.acquire(mx::Net::ED2K, QStringLiteral("e1")));
        QVERIFY(pool.acquire(mx::Net::ED2K, QStringLiteral("e2")));
        pool.setWaiting(mx::Net::ED2K, 0, 25000 + 10000);   // [limit-616] r2 3 clients queued, none reported
        for (int i = 0; i < 3; ++i) QVERIFY(pool.acquire(mx::Net::Gnutella, QStringLiteral("g%1").arg(i)));
        qInfo("REV pool: %d of %d used, Gnutella may start %d, eD2k may start %d (eD2k's minimum allows none at 10 KiB/s)", pool.used(),
              pool.total(), pool.available(mx::Net::Gnutella), pool.available(mx::Net::ED2K));
        QVERIFY2(pool.available(mx::Net::Gnutella) > 0, "a free slot is held for eD2k, which may not take it");
    }

    // [limit-616] r2 the same with the plugins: at 10 KiB/s eD2k runs 2 uploads and 3 clients wait; Gnutella runs 3 in
    // the shared pool of 6. A 4th Gnutella download takes the free slot at once (r1: it waited 35 s, the slot held
    // for eD2k, which may not take it)
    void poolNotHeldForEd2k()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 10 * 1024);
        std::unique_ptr<Side> g = make(Gnut), e = make(Ed2k);
        g->settings()->setValue(QStringLiteral("transfers/maxUploads"), 6);
        mx::UploadSlots pool(g->settings());
        g->pool = &pool;
        e->pool = &pool;
        QVERIFY(g->start(&lim, root.path() + QStringLiteral("/g"), 0));
        QVERIFY(e->start(&lim, root.path() + QStringLiteral("/e"), 0));
        QList<Down *> gd, ed;
        for (int i = 0; i < 3; ++i) QVERIFY(gd.emplace_back(g->add(DownOpts{})));
        QVERIFY(QTest::qWaitFor([&] { return pool.usedBy(mx::Net::Gnutella) == 3; }, 10000));
        for (int i = 0; i < 5; ++i) QVERIFY(ed.emplace_back(e->add(DownOpts{})));
        QVERIFY(QTest::qWaitFor([&] { return pool.usedBy(mx::Net::ED2K) == 2; }, 15000));
        QTest::qWait(3000);   // eD2k tells the pool about its queue once a second
        QCOMPARE(pool.usedBy(mx::Net::ED2K), 2);
        QElapsedTimer t;
        t.start();
        QVERIFY(gd.emplace_back(g->add(DownOpts{})));
        const bool took = QTest::qWaitFor([&] { return pool.usedBy(mx::Net::Gnutella) == 4; }, 10000);
        qInfo("POOL eD2k %d running, Gnutella %d running, the 4th Gnutella download %s after %lld ms", pool.usedBy(mx::Net::ED2K),
              pool.usedBy(mx::Net::Gnutella), took ? "started" : "still waits", qint64(t.elapsed()));
        const int ed2kRunning = pool.usedBy(mx::Net::ED2K);
        e.reset();   // before the pool they give their slots back to
        g.reset();
        QVERIFY2(took, "the free slot is held for eD2k, which may not take it");
        QCOMPARE(ed2kRunning, 2);
    }

    // [limit-616] r2 the eD2k minimum counts the uploads of the other networks that want more: (all of them + 1) x
    // minimum within the limit. 6 Gnutella uploads + 15 eD2k clients at 64 KiB/s: eD2k opens 6 (alone: 12), at least 2
    void slotMinimumBesideOthers()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 64 * 1024);
        std::unique_ptr<Side> g = make(Gnut), e = make(Ed2k);
        QVERIFY(g->start(&lim, root.path() + QStringLiteral("/g"), 8));
        QVERIFY(e->start(&lim, root.path() + QStringLiteral("/e"), 20));
        for (int i = 0; i < 6; ++i) QVERIFY(g->add(DownOpts{}));
        QTest::qWait(4000);   // the Gnutella uploads want more than the limit gives
        // [limit-616] r2b from a 300 ms window (kHungryMs): one of them may be between two refusals
        const int wanting = lim.wantingFlows(mx::RateLimiter::Up, mx::Net::ED2K);
        QVERIFY2(wanting >= 5 && wanting <= 6, qPrintable(QString::number(wanting)));
        QList<Down *> downs;
        for (int i = 0; i < 15; ++i) QVERIFY(downs.emplace_back(e->add(DownOpts{})));
        QTest::qWait(15000);
        int started = 0;
        for (Down *d : downs) started += d->got() > 0 ? 1 : 0;
        qInfo("SLOTS eD2k beside 6 Gnutella uploads at 64 KiB/s: %d started (alone 12), Gnutella uploads wanting more %d", started,
              lim.wantingFlows(mx::RateLimiter::Up, mx::Net::ED2K));
        QVERIFY2(started >= 2 && started <= 7, qPrintable(QStringLiteral("%1 eD2k uploads started").arg(started)));
    }

    // [limit-616] r2b libtorrent's two uploads beside one upload of the OctoMX network at 300 KiB/s, the limiter alone
    // (libtorrent as the plugin drives it: its budget polled every 200 ms, what it moved told every 100 ms, its 2 peers
    // reported). Its peers take at most `cap` KiB/s (0: all they get); with `flicker` one of them has no request
    // outstanding in every other report (libtorrent then counts 1: it made BitTorrent ONE part, 150 of 300 KiB/s).
    // Each upload gets its part, and what BitTorrent does not take goes to the other upload: the total stays at the limit
    void btHeldParts_data()
    {
        QTest::addColumn<int>("cap");
        QTest::addColumn<int>("flicker");
        QTest::addRow("peers take all") << 0 << 0;
        QTest::addRow("peers take all, one without a request now and then") << 0 << 1;
        // [limit-617] one report of no peer with a request (both between two blocks) is not the end of its uploads
        QTest::addRow("peers take all, now and then none with a request for one report") << 0 << 2;
        QTest::addRow("peers take 140 KiB/s") << 140 << 0;
        QTest::addRow("peers take 40 KiB/s") << 40 << 0;
    }
    void btHeldParts()
    {
        QFETCH(int, cap);
        QFETCH(int, flicker);
        int reports = 0;
        Lim lim;
        const double limit = 300 * 1024.0;
        lim.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0, bt = 0, other = 0, bt0 = 0, other0 = 0, charged0 = 0;
        int flowTag = 0;
        bool measuring = false;
        while (t.elapsed() < 14000) {
            const qint64 now = t.elapsed();
            if (!measuring && now >= 4000) {
                measuring = true;
                bt0 = bt;
                other0 = other;
                charged0 = lim.chargedTotal(mx::RateLimiter::Up);
            }
            if (now - lastBt >= 100) {
                const double rate = cap > 0 ? qMin(double(budget), cap * 1024.0) : double(budget);
                const qint64 n = qint64(rate * double(now - lastBt) / 1000.0);
                lim.accountTraffic(mx::RateLimiter::Up, mx::Net::BitTorrent, n, n);
                ++reports;
                lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, flicker == 2 && reports % 10 == 0 ? 0 : flicker && reports % 2 ? 1 : 2);
                if (cap <= 0 || budget < cap * 1024) lim.reportWaiting(mx::RateLimiter::Up, mx::Net::BitTorrent, 65536);   // held by its budget
                bt += n;
                lastBt = now;
            }
            if (now - lastPoll >= 200) {
                budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
                lastPoll = now;
            }
            other += lim.acquireFlow(mx::RateLimiter::Up, mx::Net::Overlay, &flowTag, 16384);
            QThread::msleep(2);
        }
        const double secs = (t.elapsed() - 4000) / 1000.0;
        const double btKbs = double(bt - bt0) / secs / 1024, otherKbs = double(other - other0) / secs / 1024;
        const double total = double(lim.chargedTotal(mx::RateLimiter::Up) - charged0) / secs / limit;
        const double btWant = cap > 0 ? qMin(200.0, double(cap)) : 200.0;   // its part: 2 of 3 uploads, or what its peers take
        qInfo("HELD peers take %d KiB/s: BitTorrent %.1f KiB/s (each peer %.1f), OctoMX %.1f KiB/s, total %.1f %% of the limit", cap, btKbs, btKbs / 2,
              otherKbs, total * 100);
        QVERIFY2(btKbs >= 0.9 * btWant, qPrintable(QStringLiteral("BitTorrent %1 KiB/s").arg(btKbs, 0, 'f', 1)));
        QVERIFY2(otherKbs >= 0.85 * (300 - btWant), qPrintable(QStringLiteral("OctoMX %1 KiB/s").arg(otherKbs, 0, 'f', 1)));
        QVERIFY2(total >= 0.95 && total <= 1.04, qPrintable(QStringLiteral("total %1").arg(total, 0, 'f', 3)));
    }

    // [limit-616] r2b issue 69's picture in the log: ONE eD2k upload that moves next to nothing (its downloader reads
    // 200 B/s) beside Gnutella uploads at 64 KiB/s still writes its eD2k line, and the slots line says why eD2k runs
    // what it runs
    void ed2kLinesWhenStuck()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 64 * 1024);
        std::unique_ptr<Side> g = make(Gnut), e = make(Ed2k);
        QVERIFY(g->start(&lim, root.path() + QStringLiteral("/g"), 4));
        qputenv("MX_UPLIMIT_ED2K_LOG", "1");
        const bool started = e->start(&lim, root.path() + QStringLiteral("/e"), 4);
        qunsetenv("MX_UPLIMIT_ED2K_LOG");
        QVERIFY(started);
        static QStringList seen;
        static QtMessageHandler prev = nullptr;
        seen.clear();
        prev = qInstallMessageHandler([](QtMsgType t, const QMessageLogContext &c, const QString &m) {
            if (m.startsWith(QLatin1String("ED2KLOG "))) seen << m;
            prev(t, c, m);
        });
        const auto restore = qScopeGuard([] { qInstallMessageHandler(prev); });
        for (int i = 0; i < 2; ++i) QVERIFY(g->add(DownOpts{}));
        QVERIFY(e->add(DownOpts{200, false, 0}));
        // the downloader's and our socket buffers take what it does not read for a while
        const QRegularExpression stuck(QStringLiteral("^ED2KLOG \\d+ eD2k: uploads under the shared limit of 64 KiB/s in 10 s: #1 [0-9] KiB of file data, [^;]*$"));   // [ed2kslots-617] the line names file data and what the client took
        const QRegularExpression slotsLine(QStringLiteral("^ED2KLOG \\d+ eD2k: slots under the limit of 64 KiB/s: 0 queued, 0 could start now; own slots 1 of 4 used; "
                                                      "minimum per slot 5 KiB/s, 1 running, [0-9] uploads of other networks wanting more, a new slot allowed$"));
        auto any = [&](const QRegularExpression &re) {
            return std::any_of(seen.cbegin(), seen.cend(), [&](const QString &m) { return re.match(m).hasMatch(); });
        };
        QTRY_VERIFY_WITH_TIMEOUT(any(stuck), 120000);
        QVERIFY(any(slotsLine));
        qInfo("STUCK %s", qPrintable(seen.filter(QStringLiteral("uploads under")).join(QStringLiteral(" | "))));
    }

    // [limit-616] r2 libtorrent's uploads in the shared limit: its peers with requests waiting, at most those it
    // unchoked (choked peers with allowed-fast requests are not uploads of the limit)
    void btUploadFlows()
    {
        QCOMPARE(uplimit::btUploadFlows(0, 4), 0);
        QCOMPARE(uplimit::btUploadFlows(3, 4), 3);
        QCOMPARE(uplimit::btUploadFlows(40, 4), 4);   // many peers join, each with allowed-fast requests
        QCOMPARE(uplimit::btUploadFlows(2, 0), 1);    // one waits: at least one
    }

    // ============================================================================================================
    // [rev-limit-616] The reviewer's rows (off unless MX_REV_LIMIT is set). Many flows at a tiny limit, the limit changed
    // and switched off and on while they run: what the limiter let through second by second against the limit in force,
    // uploads that got nothing for 10 s, and the CPU of the run.
    void revManyFlows_data()
    {
        QTest::addColumn<int>("gnut");
        QTest::addColumn<int>("slsk");
        QTest::addColumn<int>("kbs");
        QTest::newRow("30 Gnutella + 30 Soulseek at 5") << 30 << 30 << 5;
        QTest::newRow("30 Gnutella + 30 Soulseek at 1") << 30 << 30 << 1;
        QTest::newRow("30 Gnutella + 30 Soulseek at 300") << 30 << 30 << 300;
    }
    void revManyFlows()
    {
        if (!qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");
        QFETCH(int, gnut);
        QFETCH(int, slsk);
        QFETCH(int, kbs);
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, kbs * 1024);
        std::unique_ptr<Side> g = make(Gnut), s = make(Slsk);
        QVERIFY(g->start(&lim, root.path() + QStringLiteral("/g"), gnut));
        QVERIFY(s->start(&lim, root.path() + QStringLiteral("/s"), slsk));
        QList<Down *> downs;
        for (int i = 0; i < gnut; ++i) { downs << g->add(DownOpts{}); QVERIFY(downs.back()); }
        for (int i = 0; i < slsk; ++i) { downs << s->add(DownOpts{}); QVERIFY(downs.back()); }
        QTest::qWait(5000);
        // phases: the limit (0-10 s), off (10-10.3 s: 48 MiB files would be done in 2 s on loopback), the limit (10.3-20 s), a fifth of it
        // (20-30 s, at least 1 KiB/s)
        const int low = qMax(1, kbs / 5);
        QList<int> inForce;
        slotsrev::Timeline tl;
        const int n = int(downs.size());
        slotsrev::run(tl, 30000, 250, [n] { return n + 1; },
                      [&](int i) { return i < n ? downs[i]->got() : lim.chargedTotal(mx::RateLimiter::Up); }, [&] { return lim.upAsks; },
                      {{10000, [&] { lim.setLimits(0, 0); }}, {10300, [&] { lim.setLimits(0, kbs * 1024); }},
                       {20000, [&] { lim.setLimits(0, low * 1024); }}});
        QStringList perSec, over;
        for (qsizetype k = 0; k + 4 <= tl.b[n].size(); k += 4) {
            const qint64 c = tl.b[n][k] + tl.b[n][k + 1] + tl.b[n][k + 2] + tl.b[n][k + 3];
            const int sec = int(k / 4), lim_ = sec < 10 ? kbs : sec < 11 ? 0 : sec < 20 ? kbs : low;
            perSec << QString::number(double(c) / 1024, 'f', 1);
            if (lim_ > 0 && sec != 11 && sec != 20 && double(c) > 1.25 * lim_ * 1024 + 3000)
                over << QStringLiteral("s%1 %2 KiB of %3").arg(sec).arg(double(c) / 1024, 0, 'f', 1).arg(lim_);
        }
        // uploads with nothing in the last 10 s (at the low limit) and in 12-20 s (at the limit)
        int zeroLow = 0, zeroMid = 0;
        for (int i = 0; i < n; ++i) {
            qint64 a = 0, m = 0;
            for (qsizetype k = 80; k < tl.b[i].size(); ++k) a += tl.b[i][k];
            for (qsizetype k = 48; k < 80 && k < tl.b[i].size(); ++k) m += tl.b[i][k];
            zeroLow += a == 0 ? 1 : 0;
            zeroMid += m == 0 ? 1 : 0;
        }
        qint64 lo = LLONG_MAX, hi = 0;
        for (int i = 0; i < n; ++i) { lo = qMin(lo, downs[i]->got()); hi = qMax(hi, downs[i]->got()); }
        QStringList kib;
        for (int i = 0; i < n; ++i) kib << QString::number(downs[i]->got() / 1024);
        qInfo("REV manyFlows %s: received in all, smallest %lld, largest %lld bytes; KiB each (Gnutella first): %s", QTest::currentDataTag(), lo, hi,
              qPrintable(kib.join(QLatin1Char(' '))));
        qInfo("REV manyFlows %s: charged KiB by second %s; seconds over 1.25x+3000 B: [%s]; uploads with nothing in 12-20 s: %d of %d, "
              "in 20-30 s at %d KiB/s: %d; asks/s %.0f, cpu %.1f%%", QTest::currentDataTag(), qPrintable(perSec.join(QLatin1Char(' '))),
              qPrintable(over.join(QStringLiteral(", "))), zeroMid, n, low, zeroLow, double(tl.asks) / tl.secs, 100.0 * tl.cpu / tl.secs);
        QVERIFY2(over.isEmpty(), "the limiter let through more than the limit in a second");
    }

    // [rev2-limit-616] BitTorrent in whole blocks (CoreRateLimiter::handedBt) at small limits: one leecher beside
    // Gnutella uploads, BitTorrent's even share under 8 KiB/s (half a block a second). Does it get its share, or a
    // whole block every 2 s whatever its share?
    void rev2BtSmall_data()
    {
        QTest::addColumn<int>("gnut");
        QTest::addColumn<int>("kbs");
        QTest::newRow("1 BitTorrent + 3 Gnutella at 5") << 3 << 5;
        QTest::newRow("1 BitTorrent + 3 Gnutella at 10") << 3 << 10;
        QTest::newRow("1 BitTorrent + 3 Gnutella at 16") << 3 << 16;
        QTest::newRow("1 BitTorrent + 5 Gnutella at 32") << 5 << 32;
        QTest::newRow("1 BitTorrent + 9 Gnutella at 64") << 9 << 64;
    }
    void rev2BtSmall()
    {
        QFETCH(int, gnut);
        QFETCH(int, kbs);
        // [limit-617] at 5 and 10 KiB/s always (BitTorrent's floor of 4 KiB/s was three times the others' part)
        if (kbs > 10 && !qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");
        const Result r = measure(QString::fromLatin1(QTest::currentDataTag()).section(QStringLiteral(" at "), 0, 0), kbs, {{Bt1, 1}, {Gnut, gnut}}, 30000);
        QVERIFY2(!r.avg.isEmpty(), qPrintable(r.text));
        double others = 0;
        for (int i = 1; i < r.avg.size(); ++i) others += r.avg[i];
        others /= double(r.avg.size() - 1);
        qInfo("REV2 btSmall %s: BitTorrent %.1f KiB/s, each Gnutella upload %.1f on average, even share %.1f", QTest::currentDataTag(), r.avg[0], others,
              double(kbs) / double(gnut + 1));
        QStringList bad = judge(r, 0.6, 0.85);   // [limit-616] r2b the starvation allowance from the row's numbers
        if (r.avg[0] > 1.5 * others) bad << QStringLiteral("BitTorrent %1 KiB/s against %2 for each other upload").arg(r.avg[0], 0, 'f', 1).arg(others, 0, 'f', 1);
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + r.text));
    }

    // [rev2-limit-616] the round 1 bound (no second above 1.25 x limit + 3000 B) with BitTorrent in the mix: 2 leechers
    // + 3 Gnutella uploads; a greedy flow of another network (ed3k, in the limiter only) from 10 to 15 s (BitTorrent's
    // budget drops, then jumps), half the limit from 20 to 25 s (the limit off and on is not measurable here: the 48 MiB
    // files are gone in 50 ms on 127.0.0.1). Per second: what
    // the limiter charged, the wire bytes of every network (BitTorrent's beyond its allowance are not charged), and the
    // file data the downloaders got
    void rev2BtTotal_data()
    {
        QTest::addColumn<int>("kbs");
        for (int kbs : {16, 32, 64}) QTest::addRow("2 BitTorrent + 3 Gnutella at %d", kbs) << kbs;
    }
    void rev2BtTotal()
    {
        if (!qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");
        QFETCH(int, kbs);
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        std::unique_ptr<Side> b = make(Bt1), g = make(Gnut);
        QVERIFY(b->start(&lim, root.path() + QStringLiteral("/b"), 4));
        QVERIFY(g->start(&lim, root.path() + QStringLiteral("/g"), 4));
        lim.setLimits(0, kbs * 1024);
        QList<Down *> downs;
        for (int i = 0; i < 2; ++i) { downs << b->add(DownOpts{}); QVERIFY(downs.back()); }
        for (int i = 0; i < 3; ++i) { downs << g->add(DownOpts{}); QVERIFY(downs.back()); }
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : downs) if (d->got() <= 0) return false; return true; }, 40000));
        QTest::qWait(5000);
        // the greedy flow of another network
        qint64 greedyGot = 0;
        bool greedyOn = false;
        int greedyKey = 0;
        QTimer greedy;
        connect(&greedy, &QTimer::timeout, &lim, [&] {
            if (!greedyOn) return;
            const qint64 n = lim.acquireFlow(mx::RateLimiter::Up, mx::Net::Ed3k, &greedyKey, 16 * 1024);
            if (n > 0) { lim.accountTraffic(mx::RateLimiter::Up, mx::Net::Ed3k, n, n); greedyGot += n; }
        });
        greedy.start(10);
        auto wire = [&] {
            qint64 w = 0;
            for (int n = 0; n <= int(mx::LastNet); ++n) w += lim.total(mx::RateLimiter::Up, mx::Net(n));
            return w;
        };
        const int half = qMax(1, kbs / 2);
        const int n = int(downs.size());
        // series: 0..n-1 the downloads, n charged, n+1 wire of all networks, n+2 BitTorrent's wire, n+3 the greedy flow
        slotsrev::Timeline tl;
        slotsrev::run(tl, 30000, 250, [n] { return n + 4; },
                      [&](int i) {
                          return i < n ? downs[i]->got() : i == n ? lim.chargedTotal(mx::RateLimiter::Up) : i == n + 1 ? wire()
                               : i == n + 2 ? lim.total(mx::RateLimiter::Up, mx::Net::BitTorrent) : greedyGot;
                      },
                      [&] { return lim.upAsks; },
                      {{10000, [&] { greedyOn = true; }}, {15000, [&] { greedyOn = false; }}, {20000, [&] { lim.setLimits(0, half * 1024); }},
                       {25000, [&] { lim.setLimits(0, kbs * 1024); }}});
        auto sec = [&](int i, qsizetype k) { return tl.b[i][k] + tl.b[i][k + 1] + tl.b[i][k + 2] + tl.b[i][k + 3]; };
        QStringList charged, wires, pay, btw, ovC, ovW, ovP;
        double worstC = 0, worstW = 0, worstP = 0;
        for (qsizetype k = 0; k + 4 <= tl.b[n].size(); k += 4) {
            const int s = int(k / 4), inForce = s >= 20 && s < 25 ? half : kbs;
            qint64 p = sec(n + 3, k);
            for (int i = 0; i < n; ++i) p += sec(i, k);
            const qint64 c = sec(n, k), w = sec(n + 1, k);
            charged << QString::number(double(c) / 1024, 'f', 1);
            wires << QString::number(double(w) / 1024, 'f', 1);
            pay << QString::number(double(p) / 1024, 'f', 1);
            btw << QString::number(double(sec(n + 2, k)) / 1024, 'f', 1);
            if (s == 20) continue;   // the second the limit was halved
            const double cap = 1.25 * inForce * 1024 + 3000;
            worstC = qMax(worstC, double(c) / (inForce * 1024.0));
            worstW = qMax(worstW, double(w) / (inForce * 1024.0));
            worstP = qMax(worstP, double(p) / (inForce * 1024.0));
            if (double(c) > cap) ovC << QStringLiteral("s%1 %2").arg(s).arg(double(c) / 1024, 0, 'f', 1);
            if (double(w) > cap) ovW << QStringLiteral("s%1 %2").arg(s).arg(double(w) / 1024, 0, 'f', 1);
            if (double(p) > cap) ovP << QStringLiteral("s%1 %2").arg(s).arg(double(p) / 1024, 0, 'f', 1);
        }
        // over 2 s windows too (BitTorrent is handed whole blocks for 2 s): what the limiter charged, at most 1.15 x the limit
        // + 3000 B
        double worst2 = 0, worst2C = 0;
        QStringList ov2;
        for (qsizetype k = 0; k + 8 <= tl.b[n].size(); k += 4) {
            const int s = int(k / 4);
            if (s == 19 || s == 20 || s == 24) continue;   // windows across a change
            const int inForce = s >= 20 && s < 25 ? half : kbs;
            qint64 p = sec(n + 3, k) + sec(n + 3, k + 4);
            for (int i = 0; i < n; ++i) p += sec(i, k) + sec(i, k + 4);
            worst2 = qMax(worst2, double(p) / (2.0 * inForce * 1024.0));
            const qint64 c2 = sec(n, k) + sec(n, k + 4);
            worst2C = qMax(worst2C, double(c2) / (2.0 * inForce * 1024.0));
            if (double(c2) > 1.15 * 2.0 * inForce * 1024 + 3000) ov2 << QStringLiteral("s%1-%2 %3 KiB of %4").arg(s).arg(s + 1).arg(double(c2) / 1024, 0, 'f', 1).arg(2 * inForce);
        }
        qInfo("REV2 btTotal %s: charged KiB by second %s", QTest::currentDataTag(), qPrintable(charged.join(QLatin1Char(' '))));
        qInfo("REV2 btTotal %s: wire KiB by second %s", QTest::currentDataTag(), qPrintable(wires.join(QLatin1Char(' '))));
        qInfo("REV2 btTotal %s: BitTorrent wire KiB by second %s", QTest::currentDataTag(), qPrintable(btw.join(QLatin1Char(' '))));
        qInfo("REV2 btTotal %s: file data KiB by second %s", QTest::currentDataTag(), qPrintable(pay.join(QLatin1Char(' '))));
        qInfo("REV2 btTotal %s: worst second over the limit in force: charged %.2f, wire %.2f, file data %.2f; file data worst 2 s %.2f; "
              "over 1.25x+3000 B: charged [%s] wire [%s] file data [%s]; cpu %.1f%%",
              QTest::currentDataTag(), worstC, worstW, worstP, worst2, qPrintable(ovC.join(QStringLiteral(", "))), qPrintable(ovW.join(QStringLiteral(", "))),
              qPrintable(ovP.join(QStringLiteral(", "))), 100.0 * tl.cpu / tl.secs);
        qInfo("REV2 btTotal %s: charged worst 2 s %.2f of the limit; 2 s windows over 1.15x+3000 B: [%s]", QTest::currentDataTag(), worst2C,
              qPrintable(ov2.join(QStringLiteral(", "))));
        QVERIFY2(ov2.isEmpty(), "the limiter let through more than 1.15 x the limit over 2 s");
    }

    // [rev3-limit-616] the start-up debt: BitTorrent peers start, then ONE eD2k upload starts last; sampled every 250 ms
    // from the first peer's start. What the eD2k upload gets in its first seconds against an even share, how long until it
    // gets half of it; then (batch2) as many peers again join while the eD2k upload runs: its worst 3 s after that
    void rev3Startup_data()
    {
        QTest::addColumn<int>("perTorrent");
        QTest::addColumn<int>("batch2");
        QTest::addColumn<int>("kbs");
        QTest::newRow("2 torrents x 4 peers + 1 eD2k at 480") << 4 << 0 << 480;
        QTest::newRow("2 torrents x 2 peers + 1 eD2k at 480, then 2 x 2 more") << 2 << 2 << 480;
        QTest::newRow("2 torrents x 8 peers + 1 eD2k at 100") << 8 << 0 << 100;
        QTest::newRow("2 torrents x 4 peers + 1 eD2k at 100") << 4 << 0 << 100;
        QTest::newRow("2 torrents x 6 peers + 1 eD2k at 100") << 6 << 0 << 100;
        QTest::newRow("1 eD2k, then 2 torrents x 4 peers at 480") << 4 << -1 << 480;
    }
    void rev3Startup()
    {
        QFETCH(int, perTorrent);
        QFETCH(int, batch2);
        QFETCH(int, kbs);
        // [limit-617] the rows at 480 KiB/s always (the owner's case: peers that start beside an eD2k upload, and the
        // other way round); the rows at 100 KiB/s take a minute each to add their peers
        if (kbs != 480 && !qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        std::unique_ptr<Side> b = make(Bt2), e = make(Ed2k);
        QVERIFY(b->start(&lim, root.path() + QStringLiteral("/b"), 4));
        QVERIFY(e->start(&lim, root.path() + QStringLiteral("/e"), 4));
        lim.setLimits(0, kbs * 1024);
        QTest::qWait(1500);
        // samples every 250 ms of every download (the eD2k one is index 0, added to the list when it starts)
        QList<Down *> bts;
        Down *ed = nullptr;
        QList<qint64> edS, btS, chS, bsS;   // per 250 ms: eD2k bytes, all BitTorrent bytes, charged; [limit-617] r3 BitTorrent sent (its seeder)
        qint64 lastEd = 0, lastBt = 0, lastCh = lim.chargedTotal(mx::RateLimiter::Up), lastBs = 0;
        QElapsedTimer clock;
        clock.start();
        int edStartStep = -1, batch2Step = -1;
        QTimer sample;
        sample.setTimerType(Qt::PreciseTimer);
        connect(&sample, &QTimer::timeout, this, [&] {
            const qint64 eg = ed ? ed->got() : 0;
            qint64 bg = 0;
            for (Down *d : bts) bg += d->got();
            const qint64 ch = lim.chargedTotal(mx::RateLimiter::Up);
            qint64 bs = 0;
            for (Down *d : bts) bs += btSentTo(d);
            bsS << bs - lastBs;
            lastBs = bs;
            edS << eg - lastEd;
            btS << bg - lastBt;
            chS << ch - lastCh;
            lastEd = eg;
            lastBt = bg;
            lastCh = ch;
            if (ed && edStartStep < 0 && eg > 0) edStartStep = int(edS.size()) - 1;
        });
        sample.start(250);
        const bool edFirst = batch2 < 0;
        if (edFirst) {   // the eD2k upload runs alone for 8 s, then the peers start: its worst 3 s after that
            ed = e->add(DownOpts{});
            QVERIFY(ed);
            QVERIFY(QTest::qWaitFor([&] { return edStartStep >= 0; }, 60000));
            QTest::qWait(8000);
            batch2Step = int(edS.size());
            batch2 = perTorrent;
        }
        for (int t = 0; t < 2; ++t)
            for (int i = 0; i < perTorrent; ++i) { bts << b->add(DownOpts{0, false, t}); QVERIFY(bts.back()); }
        const qint64 btAddedMs = clock.elapsed();
        if (!edFirst) {
            ed = e->add(DownOpts{});
            QVERIFY(ed);
            QVERIFY(QTest::qWaitFor([&] { return edStartStep >= 0; }, 60000));
        }
        QTest::qWait(15000);
        if (batch2 > 0 && !edFirst) {
            batch2Step = int(edS.size());
            for (int t = 0; t < 2; ++t)
                for (int i = 0; i < batch2; ++i) { bts << b->add(DownOpts{0, false, t}); QVERIFY(bts.back()); }
            QTest::qWait(15000);
        }
        sample.stop();
        const int peers = int(bts.size());
        auto sec = [](const QList<qint64> &s, int from) {   // KiB in the second from step `from`
            qint64 n = 0;
            for (int k = from; k < from + 4 && k < s.size(); ++k) n += s[k];
            return double(n) / 1024;
        };
        const double share1 = edFirst ? double(kbs) : double(kbs) / (2 * perTorrent + 1);
        QStringList edSec, btSec, chSec;
        for (int k = 0; k + 4 <= edS.size(); k += 4) {
            edSec << QString::number(sec(edS, k), 'f', 0);
            btSec << QString::number(sec(btS, k), 'f', 0);
            chSec << QString::number(sec(chS, k), 'f', 0);
        }
        // from the eD2k upload's first byte: the first second at half its share or more
        int halfAfterMs = -1;
        for (int k = edStartStep; k + 4 <= edS.size() && (batch2Step < 0 || k < batch2Step); ++k)
            if (sec(edS, k) >= 0.5 * share1) { halfAfterMs = (k - edStartStep) * 250; break; }
        double first5 = 0;
        for (int k = edStartStep; k < edStartStep + 20 && k < edS.size(); ++k) first5 += double(edS[k]);
        first5 /= 5.0 * 1024;
        QString after2;
        double worstAfter = 1e9;
        if (batch2Step >= 0) {
            const double share2 = double(kbs) / (peers + 1);
            double worst = 1e9;
            for (int k = batch2Step; k + 12 <= edS.size() && k < batch2Step + 60; k += 4) {
                double n = 0;
                for (int j = k; j < k + 12; ++j) n += double(edS[j]);
                worst = qMin(worst, n / 3.0 / 1024);
            }
            worstAfter = worst;
            after2 = QStringLiteral("; after %1 more peers (even share %2 KiB/s): worst 3 s of eD2k %3 KiB/s").arg(2 * batch2).arg(share2, 0, 'f', 1).arg(worst, 0, 'f', 1);
        }
        qInfo("REV3 startup %s: peers added in %lld ms; eD2k first byte at step %d; even share %.1f KiB/s; eD2k first 5 s %.1f KiB/s; "
              "first second at half its share after %d ms%s", QTest::currentDataTag(), btAddedMs, edStartStep, share1, first5, halfAfterMs, qPrintable(after2));
        qInfo("REV3 startup %s: eD2k KiB by second %s", QTest::currentDataTag(), qPrintable(edSec.join(QLatin1Char(' '))));
        qInfo("REV3 startup %s: BitTorrent KiB by second %s", QTest::currentDataTag(), qPrintable(btSec.join(QLatin1Char(' '))));
        qInfo("REV3 startup %s: charged KiB by second %s", QTest::currentDataTag(), qPrintable(chSec.join(QLatin1Char(' '))));
        // [limit-617] the total over any 2 s (8 steps of 250 ms, sliding by one), against the limit
        double worst2 = 0;
        for (qsizetype k = 0; k + 8 <= chS.size(); ++k) {
            qint64 n = 0;
            for (qsizetype j = k; j < k + 8; ++j) n += chS[j];
            worst2 = qMax(worst2, double(n) / (2.0 * kbs * 1024));
        }
        qInfo("REV3 startup %s: the total's worst 2 s %.2f of the limit", QTest::currentDataTag(), worst2);
        // [limit-617] r3 the worst windows of 1, 2, 4 and 8 s against the limit: received (the eD2k downloader's bytes and
        // what the seeder sent the peers, from its libtorrent) and charged (the limiter's)
        auto worst = [&](const QList<qint64> &a, const QList<qint64> *b2, int steps) {
            double w = 0;
            for (qsizetype k = 0; k + steps <= a.size(); ++k) {
                qint64 n = 0;
                for (qsizetype j = k; j < k + steps; ++j) n += a[j] + (b2 && j < b2->size() ? (*b2)[j] : 0);
                w = qMax(w, double(n) / (steps / 4.0 * kbs * 1024));
            }
            return w;
        };
        qInfo("REV3 startup %s: worst windows of 1/2/4/8 s, received %.2f %.2f %.2f %.2f, charged %.2f %.2f %.2f %.2f of the limit", QTest::currentDataTag(),
              worst(edS, &bsS, 4), worst(edS, &bsS, 8), worst(edS, &bsS, 16), worst(edS, &bsS, 32), worst(chS, nullptr, 4), worst(chS, nullptr, 8),
              worst(chS, nullptr, 16), worst(chS, nullptr, 32));
        QVERIFY2(edFirst || (halfAfterMs >= 0 && halfAfterMs <= 3000), "the eD2k upload started last waited more than 3 s for half its share");
        if (edFirst) QVERIFY2(!after2.contains(QLatin1String("KiB/s")) || worstAfter >= 0.5 * double(kbs) / (peers + 1), "the eD2k upload got under half its share for 3 s after the peers started");
    }

    // [rev3-limit-616] the 3 s holds after BitTorrent's uploads END (the limiter alone, libtorrent as the plugin drives it,
    // as btHeldParts): 2 BitTorrent parts beside 4 flows of another network at 128 KiB/s (BitTorrent's budget about 43
    // KiB/s: whole-block turns). BitTorrent moves its budget for 6 s, then stops (no more bytes, no reports). What the 4
    // flows get in the 3 s after: the whole limit, or still only their parts?
    // [limit-617] after the stop its reports go on with no peer with a request, as the plugin's do (libtorrent's stats
    // come every 100 ms whatever it moves); no report at all is taken for reports that come late (see slice())
    void rev3HeldAfterEnd()
    {
        Lim lim;   // [limit-617] always (the limiter alone, 10 s)
        const double limit = 128 * 1024.0;
        lim.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0;
        int keys[4] = {};
        QList<qint64> otherBy100(200, 0);   // the 4 flows' bytes per 100 ms
        while (t.elapsed() < 10000) {
            const qint64 now = t.elapsed();
            if (now < 6000 && now - lastBt >= 100) {
                const qint64 n = qint64(double(budget) * double(now - lastBt) / 1000.0);
                lim.accountTraffic(mx::RateLimiter::Up, mx::Net::BitTorrent, n, n);
                lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, 2);
                lim.reportWaiting(mx::RateLimiter::Up, mx::Net::BitTorrent, 65536);
                lastBt = now;
            } else if (now >= 6000 && now - lastBt >= 100) {
                // [limit-617] as the plugin: libtorrent's stats keep coming every 100 ms, with no peer with a request
                lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, 0);
                lastBt = now;
            }
            if (now - lastPoll >= 200) {
                budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
                lastPoll = now;
            }
            for (int &k : keys) otherBy100[int(now / 100)] += lim.acquireFlow(mx::RateLimiter::Up, mx::Net::Gnutella, &k, 4096);
            QThread::msleep(2);
        }
        auto kbs = [&](int fromMs, int toMs) {
            qint64 n = 0;
            for (int i = fromMs / 100; i < toMs / 100; ++i) n += otherBy100[i];
            return double(n) / ((toMs - fromMs) / 1000.0) / 1024;
        };
        QStringList per;
        for (int s = 0; s < 10; ++s) per << QString::number(kbs(s * 1000, s * 1000 + 1000), 'f', 0);
        qInfo("REV3 heldAfterEnd: the 4 flows KiB/s by second %s (BitTorrent stops at 6 s); 3-6 s %.1f, 6-9 s %.1f, 9-10 s %.1f of %.0f",
              qPrintable(per.join(QLatin1Char(' '))), kbs(3000, 6000), kbs(6000, 9000), kbs(9000, 10000), limit / 1024);
        QVERIFY2(kbs(6500, 9000) >= 0.85 * limit / 1024, "an ended BitTorrent kept a part the others could not use");
    }

    // [rev-limit-617] BitTorrent switched off (no more bytes, NO reports at all: the plugin stopped) while it moved its
    // budget beside 4 flows of another network at 128 KiB/s: the held rate and the kept reservation for late reports
    // end, and the 4 flows get the whole limit at the latest 4 s after (the 3 s holds, as before 6.17)
    // [limit-617] r2 the rule now: its last report holds until the next one, however late, unless the plugin says its
    // reports END (reportEnd(): stopped, switched off, rates by hand, gone). "ended": told at 6 s, the 4 flows get the
    // whole limit at once. "silent": no end, no report: the 4 flows keep their parts (BitTorrent's is held for it, as
    // for reports that come late on a loaded machine) until the reports count as lost (here after 4 s, kBtLostMs: 30 s),
    // then the whole limit. At 128 KiB/s BitTorrent (2 parts, 43 KiB/s) is handed whole blocks for 2 s turns, which
    // hold its "wants more" 3 s by themselves; at 480 KiB/s (8 parts, 320 KiB/s) nothing else holds its part: there
    // a time cap on the hold (1 s, round 1) shows, and with 5.5 s of silence the end of its 3 s holds (its parts)
    void revBtSilentAfterStop_data()
    {
        QTest::addColumn<bool>("ended");
        QTest::addColumn<int>("kbs");
        QTest::addColumn<int>("btFlows");
        QTest::addColumn<int>("lostMs");
        QTest::addRow("ended") << true << 128 << 2 << 4000;
        QTest::addRow("silent") << false << 128 << 2 << 4000;
        QTest::addRow("silent, 8 BitTorrent peers at 480") << false << 480 << 8 << 6000;
    }
    void revBtSilentAfterStop()
    {
        QFETCH(bool, ended);
        QFETCH(int, kbs);
        QFETCH(int, btFlows);
        QFETCH(int, lostMs);
        Lim lim;
        lim.setBtLostMs(lostMs);
        const double limit = kbs * 1024.0;
        lim.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0;
        int keys[4] = {};
        bool told = false;
        const int endMs = 6000 + lostMs + 2500;
        QList<qint64> otherBy100(endMs / 100 + 1, 0);
        while (t.elapsed() < endMs) {
            const qint64 now = t.elapsed();
            if (now < 6000 && now - lastBt >= 100) {
                const qint64 n = qint64(double(budget) * double(now - lastBt) / 1000.0);
                lim.accountTraffic(mx::RateLimiter::Up, mx::Net::BitTorrent, n, n);
                lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, btFlows);
                lim.reportWaiting(mx::RateLimiter::Up, mx::Net::BitTorrent, 65536 * btFlows);
                lastBt = now;
            }
            if (now >= 6000 && ended && !told) {
                told = true;
                lim.reportEnd(mx::RateLimiter::Up, mx::Net::BitTorrent);
            }
            if (now < 6000 && now - lastPoll >= 200) {
                budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
                lastPoll = now;
            }
            for (int &k : keys) otherBy100[int(now / 100)] += lim.acquireFlow(mx::RateLimiter::Up, mx::Net::Gnutella, &k, 4096);
            QThread::msleep(2);
        }
        auto rate = [&](int fromMs, int toMs) {
            qint64 n = 0;
            for (int i = fromMs / 100; i < toMs / 100; ++i) n += otherBy100[i];
            return double(n) / ((toMs - fromMs) / 1000.0) / 1024;
        };
        QStringList per;
        for (int s = 0; s < endMs / 1000; ++s) per << QString::number(rate(s * 1000, s * 1000 + 1000), 'f', 0);
        const double theirs = 4.0 / (4 + btFlows);   // the 4 flows' parts of the limit while BitTorrent's are held
        const int lostAt = 6000 + lostMs;            // its reports count as lost (setBtLostMs)
        const double held = rate(6300, lostAt - 500), after = rate(lostAt + 500, lostAt + 2500);
        qInfo("REV617 silentAfterStop (%s): the 4 flows KiB/s by second %s (BitTorrent silent from 6 s, lost at %d ms); 3-6 s %.1f, held %.1f, after %.1f of %.0f",
              qPrintable(QString::fromLatin1(QTest::currentDataTag())), qPrintable(per.join(QLatin1Char(' '))), lostAt, rate(3000, 6000), held, after, limit / 1024);
        if (ended) {
            QVERIFY2(held >= 0.9 * limit / 1024, "BitTorrent's reports ended, but a part of the limit is still held for it");
        } else {
            // BitTorrent's parts held: the 4 flows keep about their parts, not the whole limit
            QVERIFY2(held <= (theirs + 0.15) * limit / 1024, "BitTorrent's reports are only late (no end), but its part was given away");
            QVERIFY2(held >= (theirs - 0.1) * limit / 1024, "the 4 flows got less than their parts while BitTorrent's reports were late");
            QVERIFY2(after >= 0.9 * limit / 1024, "BitTorrent's reports never count as lost: its part is held for good");
        }
    }

    // [rev-limit-617] BitTorrent's start-up debt is paid: alone at 480 KiB/s its peers move 1.5 x what it is handed for
    // 3 s (libtorrent's start), then one upload of another network starts and BitTorrent (8 peers, held by its budget)
    // moves exactly what it is handed. The other upload gets half its part (1/9) within 3 s, and BitTorrent its 8/9
    // again within 9 s: its debt neither starves the newcomer nor stays for ever
    void revBtOwedPaid()
    {
        Lim lim;
        const double limit = 480 * 1024.0;
        lim.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0;
        int key = 0;
        QList<qint64> otherBy100(170, 0), btBy100(170, 0);
        QList<int> budgetBy100(170, 0);
        while (t.elapsed() < 16500) {
            const qint64 now = t.elapsed();
            if (now - lastBt >= 100) {
                const double f = now < 3000 ? 1.5 : 1.0;
                const qint64 n = qint64(f * double(budget) * double(now - lastBt) / 1000.0);
                lim.accountTraffic(mx::RateLimiter::Up, mx::Net::BitTorrent, n, n);
                lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, 8);
                lim.reportWaiting(mx::RateLimiter::Up, mx::Net::BitTorrent, 262144);
                btBy100[int(now / 100)] += n;
                lastBt = now;
            }
            if (now - lastPoll >= 200) {
                budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
                lastPoll = now;
            }
            budgetBy100[int(now / 100)] = budget;
            if (now >= 3000) otherBy100[int(now / 100)] += lim.acquireFlow(mx::RateLimiter::Up, mx::Net::ED2K, &key, 10240);
            QThread::msleep(2);
        }
        auto kbs = [&](const QList<qint64> &l, int fromMs, int toMs) {
            qint64 n = 0;
            for (int i = fromMs / 100; i < toMs / 100; ++i) n += l[i];
            return double(n) / ((toMs - fromMs) / 1000.0) / 1024;
        };
        QStringList o, bt, bu;
        for (int s = 0; s < 16; ++s) {
            o << QString::number(kbs(otherBy100, s * 1000, s * 1000 + 1000), 'f', 0);
            bt << QString::number(kbs(btBy100, s * 1000, s * 1000 + 1000), 'f', 0);
            bu << QString::number(budgetBy100[s * 10 + 5] / 1024);
        }
        qInfo("REV617 owedPaid: other KiB/s by second %s", qPrintable(o.join(QLatin1Char(' '))));
        qInfo("REV617 owedPaid: BitTorrent KiB/s by second %s", qPrintable(bt.join(QLatin1Char(' '))));
        qInfo("REV617 owedPaid: BitTorrent handed KiB/s by second %s", qPrintable(bu.join(QLatin1Char(' '))));
        const double part = limit / 1024 / 9;
        QVERIFY2(kbs(otherBy100, 4000, 6000) >= 0.5 * part, "the upload that started after BitTorrent's burst waited for its debt");
        QVERIFY2(kbs(btBy100, 12000, 16000) >= 0.85 * 8 * part, "BitTorrent's debt stays: it gets less than its part for good");
        const double total = kbs(btBy100, 12000, 16000) + kbs(otherBy100, 12000, 16000);
        qInfo("REV617 owedPaid: 12-16 s the total %.1f of %.0f KiB/s", total, limit / 1024);
        // [rev-limit-617 r2] 0.96: round 2 hands BitTorrent at most half of its debt a second less, its budget then stays
        // 1 to 2 % under its part (12-16 s: 465 to 472 of 480 in 7 runs, 0.97 failed once in the suite); never paid: 0.95
        QVERIFY2(total >= 0.96 * limit / 1024, "the debt is never paid: the total stays under the limit");
        QVERIFY2(kbs(otherBy100, 12000, 16000) >= 0.85 * part && kbs(otherBy100, 12000, 16000) <= 1.25 * part, "the other upload does not get its part");
    }

    // [rev-limit-617] libtorrent's reports come LATE (every 700 ms, each with what it moved in that time, at what it is
    // handed) while 8 of its peers and one eD2k upload share 480 KiB/s: the eD2k upload neither takes the limit
    // between two reports nor pays for the lump after them (no second under a third of its part, none over twice it)
    void revBtLateReports()
    {
        Lim lim;
        const double limit = 480 * 1024.0;
        lim.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0, owedBt = 0;
        int key = 0;
        QList<qint64> otherBy100(140, 0);
        while (t.elapsed() < 13500) {
            const qint64 now = t.elapsed();
            if (now - lastPoll >= 100) {   // libtorrent moves what it is handed all along; it only reports late
                owedBt += qint64(double(budget) * double(now - lastPoll) / 1000.0);
                budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
                lastPoll = now;
            }
            if (now - lastBt >= 700) {
                lim.accountTraffic(mx::RateLimiter::Up, mx::Net::BitTorrent, owedBt, owedBt);
                lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, 8);
                lim.reportWaiting(mx::RateLimiter::Up, mx::Net::BitTorrent, 262144);
                owedBt = 0;
                lastBt = now;
            }
            otherBy100[int(now / 100)] += lim.acquireFlow(mx::RateLimiter::Up, mx::Net::ED2K, &key, 10240);
            QThread::msleep(2);
        }
        QStringList per;
        double lo = 1e18, hi = 0;
        for (int s = 3; s < 13; ++s) {
            qint64 n = 0;
            for (int i = s * 10; i < s * 10 + 10; ++i) n += otherBy100[i];
            per << QString::number(double(n) / 1024, 'f', 0);
            lo = qMin(lo, double(n) / 1024);
            hi = qMax(hi, double(n) / 1024);
        }
        const double part = limit / 1024 / 9;
        qInfo("REV617 lateReports: the eD2k upload KiB/s by second (from 3 s) %s, its part %.1f", qPrintable(per.join(QLatin1Char(' '))), part);
        QVERIFY2(lo >= part / 3, "a second of the eD2k upload under a third of its part beside late reports");
        QVERIFY2(hi <= 2 * part, "a second of the eD2k upload over twice its part beside late reports");
    }

    // [rev-limit-617 r2] every way BitTorrent goes quiet while the plugin runs: 8 of its peers and 4 Gnutella uploads share
    // 480 KiB/s for 6 s, then BitTorrent moves nothing more and either goes on reporting 0 peers every 100 ms (all its
    // torrents paused, the last one removed, no peer left: the session's stats go on), or ends its reports (stopped,
    // switched off, rates set by hand), in both cases also with the limit changed, or switched off and on, at 6 s. The 4
    // uploads must have nearly the whole limit soon: within 1.5 s with reports of 0 peers, 0.5 s after the end
    void revR2QuietPaths_data()
    {
        QTest::addColumn<bool>("ended");
        QTest::addColumn<int>("change");   // 0 none, 1 the limit to 400 KiB/s, 2 the limit off for 1 s and on again
        QTest::addRow("reports of 0 peers") << false << 0;
        QTest::addRow("reports of 0 peers, limit changed") << false << 1;
        QTest::addRow("reports of 0 peers, limit off and on") << false << 2;
        QTest::addRow("reports ended") << true << 0;
        QTest::addRow("reports ended, limit changed") << true << 1;
        QTest::addRow("reports ended, limit off and on") << true << 2;
    }
    void revR2QuietPaths()
    {
        QFETCH(bool, ended);
        QFETCH(int, change);
        Lim lim;
        double limit = 480 * 1024.0;
        lim.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0;
        int keys[4] = {};
        bool done = false, back = false;
        constexpr int kEndMs = 11000, kQuietMs = 6000;
        QList<qint64> otherBy100(kEndMs / 100 + 1, 0);
        while (t.elapsed() < kEndMs) {
            const qint64 now = t.elapsed();
            if (now - lastBt >= 100) {
                if (now < kQuietMs) {
                    const qint64 n = qint64(double(budget) * double(now - lastBt) / 1000.0);
                    lim.accountTraffic(mx::RateLimiter::Up, mx::Net::BitTorrent, n, n);
                    lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, 8);
                    lim.reportWaiting(mx::RateLimiter::Up, mx::Net::BitTorrent, 262144);
                } else if (!ended) {
                    lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, 0);
                }
                lastBt = now;
            }
            if (now >= kQuietMs && !done) {
                done = true;
                if (ended) lim.reportEnd(mx::RateLimiter::Up, mx::Net::BitTorrent);
                if (change == 1) lim.setLimits(0, int(limit = 400 * 1024.0));
                if (change == 2) lim.setLimits(0, 0);
            }
            if (change == 2 && now >= kQuietMs + 1000 && !back) {
                back = true;
                lim.setLimits(0, int(limit));
            }
            if (now - lastPoll >= 200) {
                budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
                lastPoll = now;
            }
            if (change != 2 || now < kQuietMs || back)
                for (int &k : keys) otherBy100[int(now / 100)] += lim.acquireFlow(mx::RateLimiter::Up, mx::Net::Gnutella, &k, 4096);
            QThread::msleep(2);
        }
        auto rate = [&](int fromMs, int toMs) {
            qint64 n = 0;
            for (int i = fromMs / 100; i < toMs / 100; ++i) n += otherBy100[i];
            return double(n) / ((toMs - fromMs) / 1000.0);
        };
        const int from = kQuietMs + (change == 2 ? 1000 : 0);   // the limit on again
        int wholeAt = -1;   // the first 500 ms from which the 4 uploads have at least 90 % of the limit in every 500 ms
        for (int ms = from; ms + 500 <= kEndMs; ms += 100) {
            bool all = true;
            for (int m = ms; m + 500 <= kEndMs && all; m += 500) all = rate(m, m + 500) >= 0.9 * limit;
            if (all) { wholeAt = ms - from; break; }
        }
        QStringList per;
        for (int s = 0; s < kEndMs / 1000; ++s) per << QString::number(rate(s * 1000, s * 1000 + 1000) / 1024, 'f', 0);
        qInfo("REV617R2 quietPaths (%s): the 4 uploads KiB/s by second %s; whole limit from %d ms after the quiet (or the limit on again)",
              qPrintable(QString::fromLatin1(QTest::currentDataTag())), qPrintable(per.join(QLatin1Char(' '))), wholeAt);
        QVERIFY2(wholeAt >= 0, "the 4 uploads never had the whole limit after BitTorrent went quiet");
        QVERIFY2(wholeAt <= (ended ? (change ? 1000 : 500) : 1500), "BitTorrent went quiet, but its part of the limit was held for it too long");
    }

    // [rev-limit-617 r2] BitTorrent STUCK: no report and nothing moved for 5, 10 or 25 s (a stuck disk, a paused virtual
    // machine, a blocked worker), then it reports and moves again. Its part is held all that time (by design, up to
    // kBtLostMs): the row logs what the 4 Gnutella uploads lost, and checks that after it comes back nobody is starved
    // and the total stays in the limit
    void revR2StuckNoSend_data()
    {
        QTest::addColumn<int>("stuckMs");
        QTest::addRow("5 s") << 5000;
        QTest::addRow("10 s") << 10000;
        QTest::addRow("25 s") << 25000;
    }
    void revR2StuckNoSend()
    {
        QFETCH(int, stuckMs);
        if (!qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");
        Lim lim;
        const double limit = 480 * 1024.0;
        lim.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
        qint64 lastBt = 0, lastPoll = 0;
        int keys[4] = {};
        const int from = 4000, to = 4000 + stuckMs, endMs = to + 5000;
        QList<qint64> otherBy100(endMs / 100 + 1, 0), btBy100(endMs / 100 + 1, 0);
        while (t.elapsed() < endMs) {
            const qint64 now = t.elapsed();
            const bool stuck = now >= from && now < to;
            if (now - lastBt >= 100) {
                if (!stuck) {
                    const qint64 n = qint64(double(budget) * double(qMin<qint64>(now - lastBt, 200)) / 1000.0);
                    btBy100[int(now / 100)] += n;
                    lim.accountTraffic(mx::RateLimiter::Up, mx::Net::BitTorrent, n, n);
                    lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, 8);
                    lim.reportWaiting(mx::RateLimiter::Up, mx::Net::BitTorrent, 262144);
                }
                lastBt = now;
            }
            if (!stuck && now - lastPoll >= 200) {
                budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
                lastPoll = now;
            }
            for (int &k : keys) otherBy100[int(now / 100)] += lim.acquireFlow(mx::RateLimiter::Up, mx::Net::Gnutella, &k, 4096);
            QThread::msleep(2);
        }
        auto kbs = [](const QList<qint64> &v, int fromMs, int toMs) {
            qint64 n = 0;
            for (int i = fromMs / 100; i < toMs / 100; ++i) n += v[i];
            return double(n) / ((toMs - fromMs) / 1000.0) / 1024;
        };
        const double l = limit / 1024, part = l * 4 / 12;
        const double during = kbs(otherBy100, from + 500, to), unused = (l - during) * (to - from - 500) / 1000.0;
        double worstTotal = 0, lowOthers = 1e18;
        for (int ms = to; ms + 2000 <= endMs; ms += 500) {
            worstTotal = qMax(worstTotal, (kbs(otherBy100, ms, ms + 2000) + kbs(btBy100, ms, ms + 2000)) / l);
            lowOthers = qMin(lowOthers, kbs(otherBy100, ms, ms + 2000));
        }
        QStringList per;
        for (int s = 0; s < endMs / 1000; ++s) per << QString::number(kbs(otherBy100, s * 1000, s * 1000 + 1000), 'f', 0);
        qInfo("REV617R2 stuck %d ms: the 4 uploads KiB/s by second %s; while stuck %.0f KiB/s (their part %.0f of %.0f), unused %.0f KiB; after: worst 2 s total %.2f, the 4 at least %.0f",
              stuckMs, qPrintable(per.join(QLatin1Char(' '))), during, part, l, unused, worstTotal, lowOthers);
        QVERIFY2(during >= part * 0.8, "the 4 uploads got less than their parts while BitTorrent was stuck");
        QVERIFY2(worstTotal <= 1.1, "over the limit after BitTorrent came back");
        QVERIFY2(lowOthers >= part * 0.6, "the 4 uploads starved after BitTorrent came back");
    }

    // [rev-limit-617 r2] BitTorrent's debt: its peers take nothing for a while (libtorrent keeps the quota they were
    // handed), then move it at once (a lump, within what it was handed: charged). The lump is its debt, never doubly
    // charged and not forgiven (the total over 11 s), it never takes more than half of what it is handed, never more than
    // 4 s of the limit, and it is forgiven by a new limit, by the limit off, and by the end of its reports
    void revR2DebtBounds_data()
    {
        QTest::addColumn<int>("forgive");   // 0 none (the total), -1 2 s saved (the bounds), 1 a new limit, 2 the limit off and on, 3 reportEnd
        QTest::addRow("total") << 0;
        QTest::addRow("bounds") << -1;
        QTest::addRow("a new limit") << 1;
        QTest::addRow("limit off and on") << 2;
        QTest::addRow("end of reports") << 3;
    }
    void revR2DebtBounds()
    {
        QFETCH(int, forgive);
        Lim lim;
        const double limit = 480 * 1024.0;
        lim.setLimits(0, int(limit));
        QElapsedTimer t;
        t.start();
        int budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent), minBudget = budget;
        qint64 lastBt = 0, lastPoll = 0, btMoved = 0, edGot = 0, btFrom = 0, edFrom = 0;
        int key = 0;
        double maxOwed = 0;
        bool lumped = false;
        qint64 saved = 0;
        while (t.elapsed() < 14000) {
            const qint64 now = t.elapsed();
            if (now - lastBt >= 100) {
                const qint64 handed = qint64(double(budget) * double(now - lastBt) / 1000.0);
                const int pauseMs = forgive < 0 ? 2000 : 1000;
                qint64 n = handed;
                if (now >= 3000 - pauseMs && now < 3000) {   // its peers take nothing: libtorrent keeps their quota
                    saved += handed;
                    n = 0;
                } else if (now >= 3000 && !lumped) {   // and moves it at once
                    lumped = true;
                    n += saved;
                }
                lim.accountTraffic(mx::RateLimiter::Up, mx::Net::BitTorrent, n, n);
                lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, 8);
                lim.reportWaiting(mx::RateLimiter::Up, mx::Net::BitTorrent, 262144);
                if (now >= 3000) btMoved += n;
                maxOwed = qMax(maxOwed, lim.btOwed());
                lastBt = now;
            }
            if (now - lastPoll >= 200) {
                budget = lim.budgetBps(mx::RateLimiter::Up, mx::Net::BitTorrent);
                if (now >= 3000 && now < 3500) minBudget = qMin(minBudget, budget);
                lastPoll = now;
            }
            if (now >= 3200 && forgive > 0) {
                const double owed = lim.btOwed();
                QVERIFY2(owed > 0.2 * limit, "no debt to forgive");
                if (forgive == 1) lim.setLimits(0, int(limit) - 1024);
                if (forgive == 2) { lim.setLimits(0, 0); lim.setLimits(0, int(limit)); }
                if (forgive == 3) lim.reportEnd(mx::RateLimiter::Up, mx::Net::BitTorrent);
                qInfo("REV617R2 debtBounds (%s): owed %.0f KiB before, %.0f after", qPrintable(QString::fromLatin1(QTest::currentDataTag())), owed / 1024, lim.btOwed() / 1024);
                QCOMPARE(lim.btOwed(), 0.0);
                return;
            }
            const qint64 got = lim.acquireFlow(mx::RateLimiter::Up, mx::Net::ED2K, &key, 10240);
            if (now >= 3000) edGot += got;
            QThread::msleep(2);
        }
        Q_UNUSED(btFrom) Q_UNUSED(edFrom)
        const double total = double(btMoved + edGot) / 11.0 / limit;
        qInfo("REV617R2 debtBounds (%s): saved %lld KiB; most owed %.0f KiB (cap %.0f), least budget in the debt %d B/s, from 3 to 14 s BitTorrent %.0f + eD2k %.0f KiB/s: %.3f of the limit",
              qPrintable(QString::fromLatin1(QTest::currentDataTag())), saved / 1024, maxOwed / 1024, 4 * limit / 1024, minBudget, double(btMoved) / 11 / 1024,
              double(edGot) / 11 / 1024, total);
        QVERIFY2(maxOwed <= 4 * limit + 1, "BitTorrent owes more than 4 s of the limit");
        if (forgive < 0) {
            QVERIFY2(minBudget >= 0.4 * limit * 8 / 9, "BitTorrent was handed less than half of its part while it owed");
            return;
        }
        // the lump (1 s of its part) is its debt, paid within the 11 s: no double charge (the total a lump under the limit:
        // 0.92) and not forgiven (a lump over it: 1.08)
        QVERIFY2(total >= 0.96 && total <= 1.04, "BitTorrent's debt was charged twice, or forgiven");
    }

    // [rev-limit-617] the owner's other cases at his limit (480 KiB/s): eD2k uploads only, eD2k beside Gnutella and
    // Soulseek, BitTorrent only. Every upload about limit / uploads, the total kept
    void revOwnerCases_data()
    {
        QTest::addColumn<int>("which");
        QTest::addRow("4 eD2k at 480") << 0;
        QTest::addRow("2 eD2k + 2 Gnutella + 2 Soulseek at 480") << 1;
        QTest::addRow("2 torrents x 4 peers at 480") << 2;
    }
    void revOwnerCases()
    {
        QFETCH(int, which);
        if (!qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");   // 90 s; the suite is near its timeout on macOS
        QList<Want> wants;
        switch (which) {
        case 0: wants = {{Ed2k, 4}}; break;
        case 1: wants = {{Ed2k, 2}, {Gnut, 2}, {Slsk, 2}}; break;
        case 2: wants = {{Bt2, 4, DownOpts{0, false, 0}}, {Bt2, 4, DownOpts{0, false, 1}}}; break;
        }
        const Result r = measure(QString::fromLatin1(QTest::currentDataTag()).section(QStringLiteral(" at "), 0, 0), 480, wants, 10000);
        const QStringList bad = judge(r, which == 2 ? 0.7 : 0.8, 0.93);
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + r.text));
    }

    // [rev-ed2kslots-617] helpers: the eD2k uploader's log lines that contain `what` since `fromMs`; the "unsent" of every
    // upload of its upload lines that took under `tookUnder` KiB in their 10 s
    static int linesWith(const Side &s, const char *what, qint64 fromMs = 0)
    {
        int n = 0;
        for (const auto &[at, line] : s.log) n += at >= fromMs && line.contains(QLatin1String(what)) ? 1 : 0;
        return n;
    }
    static int maxUnsentOfStalled(const Side &s, int tookUnder)
    {
        static const QRegularExpression re(QStringLiteral("the client took (\\d+) KiB, part \\d+ KiB/s, unsent (\\d+) KiB"));
        int most = -1;
        for (const auto &[at, line] : s.log)
            for (auto m = re.globalMatch(line); m.hasNext();) {
                const auto x = m.next();
                if (x.captured(1).toInt() < tookUnder) most = qMax(most, x.captured(2).toInt());
            }
        return most;
    }
    // [rev-ed2kslots-617] the system's send buffer of the uploader's eD2k connections, as the system has it (ss -tm:
    // skmem tb, twice what was set), Linux only; -1 when ss is not there
    static QList<int> uploaderSendBuffers()
    {
        auto ss = [](const QStringList &args) {
            QProcess p;
            p.start(QStringLiteral("ss"), args);
            if (!p.waitForFinished(5000)) return QString();
            return QString::fromLatin1(p.readAllStandardOutput());
        };
        QSet<QString> listening;
        for (const QString &l : ss({QStringLiteral("-tlnH")}).split(QLatin1Char('\n'))) {
            // State Recv-Q Send-Q Local:Port Peer:Port
            static const QRegularExpression lre(QStringLiteral("^\\S+\\s+\\S+\\s+\\S+\\s+\\S+:(\\d+)\\s"));
            const auto m = lre.match(l);
            if (m.hasMatch()) listening.insert(m.captured(1));
        }
        QList<int> out;
        // -p: only the connections of this process (other tests run beside this one in the same network namespace, and
        // their connections to their own listening ports were counted as the uploader's: 7 where 4 were expected)
        const QStringList lines = ss({QStringLiteral("-tmnHp"), QStringLiteral("state"), QStringLiteral("established")}).split(QLatin1Char('\n'));
        const QString mine = QStringLiteral("pid=%1,").arg(QCoreApplication::applicationPid());
        static const QRegularExpression ere(QStringLiteral("^\\S+\\s+\\S+\\s+\\S+:(\\d+)\\s"));
        static const QRegularExpression tb(QStringLiteral("skmem:\\([^)]*,tb(\\d+),"));
        for (qsizetype i = 0; i < lines.size(); ++i) {
            const auto m = ere.match(lines[i]);
            if (!m.hasMatch() || !listening.contains(m.captured(1))) continue;
            const QString rest = lines[i] + (i + 1 < lines.size() ? lines[i + 1] : QString());
            if (!rest.contains(mine)) continue;
            const auto t = tb.match(rest);
            if (t.hasMatch()) out << t.captured(1).toInt();
        }
        return out;
    }

    // [rev-ed2kslots-617] a client that takes nothing keeps its slot while nobody is queued (nothing to give the slot to),
    // and loses it once a client is queued that could start: one that stops reading beside three that take all, own
    // 4 slots, stall time 6 s: no slot given back in 16 s, then a queued client, and within 10 s the slot is its
    void revStallKeptWithoutQueue()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        ed2kUploadTimes(45000, 90000, 6000, 120000);
        auto restore = qScopeGuard([] { ed2kUploadTimes(-1, -1, -1, -1); });
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        DownOpts dead;
        dead.stopReadAfterMs = 1000;
        QList<Down *> downs;
        for (int i = 0; i < 3; ++i) QVERIFY(downs.emplace_back(side->add(DownOpts{})));
        QVERIFY(downs.emplace_back(side->add(dead)));
        // [mac-617] the one that stops, once a second: one line always, every sample on a failure
        WireWatch watch(side.get(), downs.last(), 1000);
        auto wireLines = qScopeGuard([&watch] {
            qInfo("UPLIMIT wire stallKept (the one that stops): %s", qPrintable(watch.summary()));
            if (QTest::currentTestFailed()) watch.print("UPLIMIT stallKept");
        });
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : downs) if (d->got() <= 0) return false; return true; }, 30000));
        QTest::qWait(16000);
        const int before = linesWith(*side, "the client takes no data:");
        Down *queued = side->add(DownOpts{});
        QVERIFY(queued);
        const bool given = QTest::qWaitFor([&] { return linesWith(*side, "the client takes no data:") > 0; }, 10000);
        const bool started = QTest::qWaitFor([&] { return queued->got() > 0; }, 10000);
        qInfo("REVED stallKept: given back before a client queued %d, after %d, the queued one got data %d", before, int(given), int(started));
        QVERIFY2(before == 0, "a slot was taken from a client while nobody was queued");
        QVERIFY2(given && started, "the client that takes nothing kept its slot while a client was queued");
    }

    // [rev-ed2kslots-617] B4 measured as it is: the system's send buffer of every upload under 300 KiB/s is a quarter
    // second of the limit (ss -tm: tb, twice what was set: 153600), also in front of a client that stopped reading
    // (beside 3 that take all; the stall time long, so the slot stays). What waits for that client (our buffer and the
    // system's, as the upload line says it) is shown: it cannot tell our cap of 64 KiB from 256, nor the system's
    // buffer set or not (129 KiB in all three): the client's 3 requested blocks (540 KiB) are all it can get, and its
    // receive buffer takes 256 KiB of them. [upwin-617] It stops 8 s after its first data, after it asked again three
    // times or so: what waits for it is still what its last requests asked for
    void revStalledUnsentHeld()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        ed2kUploadTimes(45000, 90000, 600000, 120000);
        auto restore = qScopeGuard([] { ed2kUploadTimes(-1, -1, -1, -1); });
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        DownOpts dead;
        dead.stopReadAfterMs = 8000;
        QList<Down *> downs;
        for (int i = 0; i < 3; ++i) QVERIFY(downs.emplace_back(side->add(DownOpts{})));
        QVERIFY(downs.emplace_back(side->add(dead)));
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : downs) if (d->got() <= 0) return false; return true; }, 30000));
        QTest::qWait(32000);
        const int unsent = maxUnsentOfStalled(*side, 5);
        const QList<int> bufs = uploaderSendBuffers();
        QStringList b;
        for (int v : bufs) b << QString::number(v);
        qInfo("REVED unsentHeld: what waits for the client that stopped reading, at most %d KiB; the system's send buffers (tb) [%s]", unsent,
              qPrintable(b.join(QLatin1Char(' '))));
        QVERIFY2(unsent >= 0, "no upload line of the stalled upload");
        // [ed2kslots-617] r2 the review's decision: no send buffer is set (the system's own, by its segments and what
        // the line takes); what waits for the client that stopped reading stays within what it asked for (3 blocks)
        // [upwin-617] where the system tells nothing (mx::systemTellsNothing) the line counts all sent since the client's
        // last request (not since its first: Ed2kConnection::requestReceived): the blocks with their part packets'
        // heads (30 bytes per 10 KiB packet, 2 KiB for 3 blocks)
        QVERIFY2(unsent <= 3 * 180 + (mx::systemTellsNothing() ? 2 : 0), "more waits for the client than it asked for");
        if (bufs.isEmpty()) QSKIP("no ss: the send buffers are not seen");
        QCOMPARE(bufs.size(), 4);
        for (int v : bufs) QVERIFY2(v != 2 * 300 * 1024 / 4, qPrintable(QStringLiteral("a send buffer of %1 bytes at 300 KiB/s: set").arg(v)));
    }

    // [rev-ed2kslots-617] the system's send buffer follows the limit for connections that are already open: 300 KiB/s,
    // then no limit, then 64 KiB/s (ss -tm, Linux)
    void revSendBufferFollowsLimit()
    {
        if (uploaderSendBuffers().isEmpty() && QStandardPaths::findExecutable(QStringLiteral("ss")).isEmpty()) QSKIP("no ss");
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        QList<Down *> downs;
        for (int i = 0; i < 2; ++i) QVERIFY(downs.emplace_back(side->add(DownOpts{})));
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : downs) if (d->got() <= 0) return false; return true; }, 30000));
        QTest::qWait(2000);
        auto range = [](const QList<int> &l) {
            if (l.isEmpty()) return std::pair<int, int>{-1, -1};
            return std::pair<int, int>{*std::min_element(l.begin(), l.end()), *std::max_element(l.begin(), l.end())};
        };
        const auto at300 = range(uploaderSendBuffers());
        lim.setLimits(0, 0);
        QTest::qWait(3000);
        const auto none = range(uploaderSendBuffers());
        lim.setLimits(0, 64 * 1024);
        QTest::qWait(3000);
        const auto at64 = range(uploaderSendBuffers());
        qInfo("REVED sendBuffer: tb at 300 KiB/s %d..%d, no limit %d..%d, 64 KiB/s %d..%d", at300.first, at300.second, none.first, none.second, at64.first,
              at64.second);
        // [ed2kslots-617] r2 the review's decision: no send buffer is set, whatever the limit (round 1 set a quarter of a
        // second of it, 153600 and 32768 as the system has them)
        QVERIFY2(at300.first != 2 * 300 * 1024 / 4 || at300.second != at300.first, "at 300 KiB/s: set");
        // no limit: 1 MiB asked, the system gives at most net.core.wmem_max (Linux's default 212992), doubled, and no
        // longer sizes it itself once it was set
        QFile wmax(QStringLiteral("/proc/sys/net/core/wmem_max"));
        const int cap = wmax.open(QIODevice::ReadOnly) ? wmax.readAll().trimmed().toInt() : 1024 * 1024;
        qInfo("REVED sendBuffer: net.core.wmem_max %d", cap);
        QVERIFY2(none.first >= 2 * qMin(1024 * 1024, cap), "with no limit");
        QVERIFY2(at64.first != 2 * 16 * 1024 || at64.second != at64.first, "at 64 KiB/s: set");
    }

    // [rev-ed2kslots-617] an honest upload under a tiny limit is no stalled one: eD2k's own 4 slots and 4 Gnutella uploads
    // under 5 KiB/s (each about 0.6 to 1.2 KiB/s: under 60 KiB a minute), 4 eD2k clients queued, the program's times
    // (60 s): no slot is taken for taking no data in 80 s (the data waits for the limit, not for the client)
    void revTinyLimitHonest()
    {
        if (!qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");   // 90 s
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 5 * 1024);
        std::unique_ptr<Side> e = make(Ed2k), g = make(Gnut);
        QVERIFY(e->start(&lim, root.path() + QStringLiteral("/e"), 4));
        QVERIFY(g->start(&lim, root.path() + QStringLiteral("/g"), 4));
        QList<Down *> downs;
        for (int i = 0; i < 4; ++i) QVERIFY(downs.emplace_back(e->add(DownOpts{})));
        for (int i = 0; i < 4; ++i) QVERIFY(downs.emplace_back(g->add(DownOpts{})));
        QTest::qWait(5000);
        for (int i = 0; i < 4; ++i) QVERIFY(downs.emplace_back(e->add(DownOpts{})));
        QList<qint64> at0;
        for (Down *d : downs) at0 << d->got();
        QTest::qWait(80000);
        QStringList each;
        for (int i = 0; i < downs.size(); ++i) each << QString::number(double(downs[i]->got() - at0[i]) / 1024 / 80.0, 'f', 2);
        const int cut = linesWith(*e, "the client takes no data:");
        qInfo("REVED tinyHonest: KiB/s each over 80 s (4 eD2k, 4 Gnutella, 4 eD2k queued) [%s]; slots taken for taking no data %d",
              qPrintable(each.join(QLatin1Char(' '))), cut);
        QVERIFY2(cut == 0, "an upload under a tiny limit lost its slot for taking no data");
    }

    // [rev-ed2kslots-617] the slot is taken only if a queued client could START (UploadManager::stalled()): a client that
    // is queued but on its hold (it lost a slot so before) cannot. Own 4 slots: 3 that take all and one that stops
    // reading; a queued client that stops reading too. The first loses its slot to the queued one; then the queued one
    // stalls with only the first in the queue, on its hold of 120 s: it keeps its slot (nobody could have it)
    void revStallNotForAHeldClient()
    {
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        ed2kUploadTimes(45000, 90000, 6000, 120000);
        auto restore = qScopeGuard([] { ed2kUploadTimes(-1, -1, -1, -1); });
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        DownOpts dead;
        dead.stopReadAfterMs = 1000;
        QList<Down *> downs;
        for (int i = 0; i < 3; ++i) QVERIFY(downs.emplace_back(side->add(DownOpts{})));
        QVERIFY(downs.emplace_back(side->add(dead)));
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : downs) if (d->got() <= 0) return false; return true; }, 30000));
        Down *second = side->add(dead);
        QVERIFY(second);
        QVERIFY(QTest::qWaitFor([&] { return linesWith(*side, "the client takes no data:") > 0; }, 20000));
        QVERIFY(QTest::qWaitFor([&] { return second->got() > 0; }, 10000));
        QTest::qWait(16000);
        const int cut = linesWith(*side, "the client takes no data:");
        qInfo("REVED notForHeld: slots taken for taking no data %d (the second with only a held client queued: %s)", cut, cut > 1 ? "taken" : "kept");
        QVERIFY2(cut == 1, "a slot was taken for a queued client on its hold, who could not start");
    }

    // [rev-ed2kslots-617] the shape of issue 69 where it hurts most: of the own 4 slots three are slow clients (3 KiB/s
    // each, the #69 log had slots at 1 to 5 KiB/s for minutes) and one takes all it gets, 300 KiB/s, nobody queued (no
    // slot is taken: they take data). What the slow ones do not take goes to the fast one: what the downloaders
    // receive at least 90 % of the limit (6.16: each slow one asked again at every 10 KiB, was counted for an equal
    // part, and the fast one was held to its part)
    void revReporterSlowParts()
    {
        QList<Want> wants{{Ed2k, 3, DownOpts{3 * 1024, false, 0}}, {Ed2k, 1}};
        const Result r = measure(QStringLiteral("3 slow eD2k + 1 eD2k"), 300, wants, 10000, askedAheadSettleMs());
        qInfo("REVED slowParts: %s", qPrintable(r.text));
        QVERIFY2(r.payload >= 0.9, qPrintable(QStringLiteral("the downloaders received %1 % of the limit | %2").arg(r.payload * 100, 0, 'f', 1).arg(r.text)));
    }

    // ------------------------------------------------------------ [ed2kslots-617] r2 the slow rule (mx/upload_stall.h)
    static int slowLines(const Side &s) { return linesWith(s, "a slow upload went back to the queue"); }
    static int stallLines(const Side &s) { return linesWith(s, " bytes in "); }   // every network's stall line has it
    static QString slowText(const Side &s)
    {
        QStringList l;
        for (const auto &[at, line] : s.log)
            if (line.contains(QLatin1String("a slow upload went back")) || line.contains(QLatin1String(" bytes in ")))
                l << QStringLiteral("%1 s: %2").arg(double(at) / 1000, 0, 'f', 1).arg(line);
        return l.join(QStringLiteral(" / "));
    }

    // The release itself, on each network: of two slots under 300 KiB/s A's downloader takes 1.5 KiB/s (its part 150),
    // B's all it gets; C is queued once both have data. A's slot goes to C once A's window from its first byte is past (not
    // before: a fresh upload has the whole window), B keeps its slot, A asks again and is queued (no ban, no refusal:
    // Gnutella answers 503 with a place), and it is not a stall (1.5 KiB/s is above the stall rule's 1 KiB/s)
    void slowRelease_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addRow("eD2k") << int(Ed2k);
        QTest::addRow("Gnutella") << int(Gnut);
        QTest::addRow("Soulseek") << int(Slsk);
        QTest::addRow("OctoMX network") << int(Ovl);
    }
    void slowRelease()
    {
        QFETCH(int, kind);
        const SlowTimesForRows times;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        // [upwin-617] where the system tells nothing of what waits in it (mx::systemTellsNothing) Gnutella, Soulseek and
        // the OctoMX network count what went to the system as taken: A is seen once the system's buffer before it is
        // full (mx/upload_stall.h), at A's part (150 KiB/s), its size measured here (Wine: megabytes); eD2k counts A's
        // requests (Ed2kConnection::systemUnsent)
        const qint64 hidden = kind != int(Ed2k) && mx::systemTellsNothing() ? systemHoldsForAStoppedReader(16384) : 0;
        const qint64 fillMs = hidden * 1000 / (150 * 1024);
        std::unique_ptr<Side> side = make(Kind(kind));
        side->stallTimes(600000, 600000);   // the stall rows' downloaders (Gnutella: a file each); no stall in the row
        QVERIFY(side->start(&lim, root.path(), 2));
        DownOpts slow;
        slow.slowBps = 1536;
        QElapsedTimer t;
        t.start();   // A's slot: its first byte leaves soon after (the window is the uploader's, from what A took)
        Down *a = side->add(slow);
        QVERIFY(a);
        // [mac-617] A once a second: one line always, every sample on a failure
        WireWatch watch(side.get(), a, 1000);
        auto wireLines = qScopeGuard([&watch] {
            qInfo("UPLIMIT wire slowRelease %s (A): %s", QTest::currentDataTag(), qPrintable(watch.summary()));
            if (QTest::currentTestFailed()) watch.print("UPLIMIT slowRelease");
        });
        Down *b = side->add(DownOpts{});
        QVERIFY(b);
        // on the OctoMX network A's first frame needs 20 s and more through its line of 1.5 KiB/s
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0 && b->got() > 0; }, 45000));
        const qint64 cAt = t.elapsed(), a0 = a->got();
        Down *c = side->add(DownOpts{});
        QVERIFY(c);
        const bool released = QTest::qWaitFor([&] { return slowLines(*side) > 0; }, int(45000 + fillMs));
        const qint64 at = t.elapsed();
        const double aKbs = double(a->got() - a0) / 1024 / qMax(1.0, double(at - cAt) / 1000);
        const bool cTook = QTest::qWaitFor([&] { return c->got() > 256 * 1024; }, 15000);
        const qint64 b0 = b->got();
        QTest::qWait(3000);
        const qint64 bKiB = (b->got() - b0) / 1024;
        const int again = released ? side->askAgain(a) : -2;
        const int queuedAnswer = kind == int(Gnut) ? 503 : 1;
        const QString text = QStringLiteral("%1: A's slot went %2 %3 s after it opened (window 20 s from its first byte; C queued at %11 s), C took it "
                                            "%4, B moved %5 KiB in 3 s after, A asked again: %6 (queued: %7), A received %12 KiB/s meanwhile, slow lines "
                                            "%8, stall lines %9 (the system holds unseen %13 bytes: %14 s more) | %10")
                                 .arg(QString::fromLatin1(side->name())).arg(released).arg(double(at) / 1000, 0, 'f', 1).arg(cTook).arg(bKiB)
                                 .arg(again).arg(queuedAnswer).arg(slowLines(*side)).arg(stallLines(*side)).arg(slowText(*side))
                                 .arg(double(cAt) / 1000, 0, 'f', 1).arg(aKbs, 0, 'f', 2).arg(hidden).arg(double(fillMs) / 1000, 0, 'f', 1);
        qInfo("SLOW %s", qPrintable(text));
        QStringList bad;
        if (!released) bad << QStringLiteral("the slow upload kept its slot");
        else if (at < 19000) bad << QStringLiteral("judged before its window was past");
        else if (at > qMax<qint64>(cAt, 20000) + 12000 + fillMs) bad << QStringLiteral("late");
        if (slowLines(*side) != 1) bad << QStringLiteral("not exactly one slot went");
        if (stallLines(*side) != 0) bad << QStringLiteral("a stall");
        if (!cTook) bad << QStringLiteral("the queued download did not get the slot");
        if (bKiB < 100) bad << QStringLiteral("the fast upload lost its slot");
        if (again != queuedAnswer) bad << QStringLiteral("the slow one is not queued when it asks again");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // The case of issue 69 the review named (finding 3): four eD2k clients at 1.5 KiB/s hold the four slots under 300
    // KiB/s, ten wait. Once their windows are past one slot goes per gap (6 s here, a minute for real), the queued clients
    // start (the first four take all they get until 60 s after their first data ([mac-617] was 30; still 30 where the system tells nothing), then stop asking: their slots are given
    // back as slots without requests; the next six stop asking after 2 s), the downloaders get 90 % of the limit or more
    // while the first four run; the slow clients ask again and are queued (no ban), and later get a slot again
    // [upwin-617] Where the system tells nothing of what waits in it (mx::systemTellsNothing) the four have all they asked
    // for at the system some 7 s in and ask no more (a block takes them 2 minutes): theirs are slots without requests
    // (4 s here, 45 s for real, before a slow window can pass), given back the eMule way and held (20 s here, 90 s for
    // real). The row checks that bound there: the four slots go, by that rule or the slow rule, the queued get them
    // (90 % of the limit), the slow ones are queued when they ask again and one gets a slot again
    void slowReporter()
    {
        const SlowTimesForRows times;
        const bool untold = mx::systemTellsNothing();
        ed2kUploadTimes(4000, untold ? 20000 : 600000, -1, -1);
        auto restore = qScopeGuard([] { ed2kUploadTimes(-1, -1, -1, -1); });
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        DownOpts slow;
        slow.slowBps = 1536;
        QList<Down *> slows, queued;
        for (int i = 0; i < 4; ++i) QVERIFY(slows.emplace_back(side->add(slow)));
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : slows) if (d->got() <= 0) return false; return true; }, 30000));
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < 10; ++i) {
            DownOpts q;
            // [mac-617] the first four until 60 s after their first data (was 30): the downloaders' 10 s below come after
            // the fourth slow slot went, and that one goes later where the even part fell to under half while its window
            // ran (the slow rule's window then starts again: Mac run 9, the fourth at 55 s); with 30 s the first ones had
            // stopped asking by then and the downloaders got 88 % of the limit. Where the system tells nothing the four
            // slots go at about 7 s by the rule of slots without requests: 30 s as before (with 60 no slow one got a slot
            // again within the wait)
            q.stopAskAfterMs = i < 4 ? (untold ? 30000 : 60000) : 2000;
            QVERIFY(queued.emplace_back(side->add(q)));
        }
        QList<qint64> at;
        auto went = [&] {   // [upwin-617] where the system tells nothing: the slow ones' connections the uploader closed
            if (!untold) return slowLines(*side);
            int n = 0;
            for (Down *d : std::as_const(slows)) n += !ed2kUploaderOpen(side.get(), d);
            return n;
        };
        // [mac-617] when each slow one's connection went (the uploader closes it with its slot): its hold runs from then
        QList<qint64> wentAt(slows.size(), -1);
        auto noteWent = [&] {
            for (int i = 0; i < slows.size(); ++i)
                if (wentAt[i] < 0 && !ed2kUploaderOpen(side.get(), slows[i])) wentAt[i] = t.elapsed();
        };
        while (t.elapsed() < 60000 && at.size() < 4) {
            QTest::qWait(100);
            noteWent();
            while (at.size() < went()) at << t.elapsed();
        }
        // the four that took the slots, for 10 s from 2 s after the fourth went
        QTest::qWait(2000);
        noteWent();
        qint64 sum0 = 0;
        for (Down *d : queued) sum0 += d->got();
        for (Down *d : slows) sum0 += d->got();
        QTest::qWait(10000);
        qint64 sum1 = 0;
        for (Down *d : queued) sum1 += d->got();
        for (Down *d : slows) sum1 += d->got();
        const double total = double(sum1 - sum0) / 1024 / 10.0;
        // the slow clients ask again (their connections were closed)
        // [mac-617] 1: queued, 0: a slot at once (OP_ACCEPTUPLOADREQ), -1: no answer within 5 s, -9: its connection still
        // open. A slot at once is right once its hold is over and a slot is free (mayStart): the asks come about 12 s after
        // the fourth slot went, the first one's hold of 30 s ends 30 s after the first went, so on a runner where a slot was
        // free by then the first ones got one (Mac run 9: [1 1 1 0], [0 0 1 0]). A slot at once within the hold is wrong
        noteWent();
        const qint64 holdMs = untold ? 20000 : mx::slowTimes().holdMs;   // where the system tells nothing: the hold of a slot without requests
        QList<int> again;
        QList<qint64> got0, askAt;
        for (Down *d : slows) {
            askAt << t.elapsed();
            again << (ed2kUploaderOpen(side.get(), d) ? -9 : side->askAgain(d));
            got0 << d->got();
        }
        QStringList asks;
        bool askedRight = true;
        for (int i = 0; i < slows.size(); ++i) {
            const bool holdOver = wentAt[i] >= 0 && askAt[i] - wentAt[i] >= holdMs - 1000;
            askedRight = askedRight && (again[i] == 1 || (again[i] == 0 && holdOver));
            asks << QStringLiteral("went %1 s, asked %2 s (hold %3): %4")
                        .arg(double(wentAt[i]) / 1000, 0, 'f', 1).arg(double(askAt[i]) / 1000, 0, 'f', 1)
                        .arg(holdOver ? QStringLiteral("over") : QStringLiteral("running")).arg(again[i]);
        }
        const bool servedAgain = QTest::qWaitFor([&] {
            for (int i = 0; i < slows.size(); ++i) if (slows[i]->got() > got0[i] + 4096) return true;
            return false;
        }, 90000);   // [mac-617] was 60 s: the first four now ask until 60 s after their first data
        QStringList times_, ag;
        for (qint64 x : std::as_const(at)) times_ << QString::number(double(x) / 1000, 'f', 1);
        for (int x : std::as_const(again)) ag << QString::number(x);
        qint64 minGap = 1 << 30;
        for (int i = 1; i < at.size(); ++i) minGap = qMin(minGap, at[i] - at[i - 1]);
        int noRequests = 0;
        for (const auto &l : std::as_const(side->log)) noRequests += l.second.contains(QLatin1String(": no requests for "));
        const QString text = QStringLiteral("4 slow eD2k at 1.5 KiB/s, 10 queued, 300 KiB/s: slots went at [%1] s (windows 20 s, a slot each 6 s), the "
                                            "downloaders then got %2 KiB/s, the slow ones asked again: [%3] (1: queued), one got a slot again %4, slow "
                                            "lines %5, stall lines %6, slots without requests %8%9; each slow one: %10 | %7")
                                 .arg(times_.join(QStringLiteral(", "))).arg(total, 0, 'f', 1).arg(ag.join(QLatin1Char(' '))).arg(servedAgain)
                                 .arg(slowLines(*side)).arg(stallLines(*side)).arg(slowText(*side)).arg(noRequests)
                                 .arg(untold ? QStringLiteral(" (the system tells nothing: the slots of the slow ones by either rule)") : QString())
                                 .arg(asks.join(QStringLiteral(", ")));
        qInfo("SLOW %s", qPrintable(text));
        QStringList bad;
        if (at.size() < 4) bad << QStringLiteral("not all four slow slots went");
        else if (!untold && minGap < 5000) bad << QStringLiteral("two slots went within the gap");
        if (total < 0.9 * 300) bad << QStringLiteral("the downloaders got under 90 % of the limit");
        if (!askedRight) bad << QStringLiteral("a slow client is not queued when it asks again within its hold");
        if (!servedAgain) bad << QStringLiteral("no slow client got a slot again");
        if (stallLines(*side) != 0) bad << QStringLiteral("a stall");
        // [ed2kslots-617] r2 the slots line of the log names the slow rule's slots apart from the stall rule's
        static const QRegularExpression backs(QStringLiteral("; slots given back so far: 0 for no data, [1-9]\\d* for under a tenth of the part$"));
        if ((!untold || slowLines(*side) > 0) &&
            !std::any_of(side->log.cbegin(), side->log.cend(), [](const auto &l) { return backs.match(l.second).hasMatch(); }))
            bad << QStringLiteral("the slots line does not count the slow rule's slots");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // Nothing goes when nobody could START: two slow eD2k clients hold the two slots, nobody queued for a window and 8 s:
    // both keep them. Then C is queued: one slot goes to it; that client asks again at once and waits (its hold of 60 s
    // here; its memory is 0 here, so only the hold keeps it from starting): the other slow one keeps its slot, its window
    // long past, while only a held client waits
    void slowNeedsStartable()
    {
        const SlowTimesForRows times(20000, 6000, 60000, 1);
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 2));
        DownOpts slow;
        slow.slowBps = 1536;
        Down *a = side->add(slow), *b = side->add(slow);
        QVERIFY(a && b);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0 && b->got() > 0; }, 30000));
        QTest::qWait(28000);
        const int alone = slowLines(*side);
        Down *c = side->add(DownOpts{});
        QVERIFY(c);
        const bool one = QTest::qWaitFor([&] { return slowLines(*side) > 0; }, 10000);
        QTest::qWait(500);
        Down *gone = !ed2kUploaderOpen(side.get(), a) ? a : !ed2kUploaderOpen(side.get(), b) ? b : nullptr;
        const int again = gone ? side->askAgain(gone) : -2;
        QTest::qWait(25000);
        const QString text = QStringLiteral("2 slow eD2k: slots gone with nobody queued %1; after C queued one went %2, it asked again: %3 (1: queued), "
                                            "slow lines 25 s later with only it (held) waiting: %4 | %5")
                                 .arg(alone).arg(one).arg(again).arg(slowLines(*side)).arg(slowText(*side));
        qInfo("SLOW %s", qPrintable(text));
        QStringList bad;
        if (alone != 0) bad << QStringLiteral("a slot went with nobody queued");
        if (!one || !gone || again != 1) bad << QStringLiteral("the row did not get where it looks");
        if (slowLines(*side) != 1) bad << QStringLiteral("a slot went for a held client, who could not start");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // The slowness must be the downloader's: under 5 KiB/s, 4 eD2k and 4 Gnutella uploads and 4 eD2k clients queued,
    // every part is small (640 B/s) and the uploads take their parts (the limit holds them back, not their downloaders):
    // three windows (60 s), no slot goes, by this rule or the stall rule
    void slowTinyLimit()
    {
        const SlowTimesForRows times;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 5 * 1024);
        std::unique_ptr<Side> e = make(Ed2k), g = make(Gnut);
        g->stallTimes(600000, 600000);   // Gnutella: a file each
        QVERIFY(e->start(&lim, root.path() + QStringLiteral("/e"), 4));
        QVERIFY(g->start(&lim, root.path() + QStringLiteral("/g"), 4));
        QList<Down *> downs;
        for (int i = 0; i < 4; ++i) QVERIFY(downs.emplace_back(e->add(DownOpts{})));
        for (int i = 0; i < 4; ++i) QVERIFY(downs.emplace_back(g->add(DownOpts{})));
        QTest::qWait(5000);
        for (int i = 0; i < 4; ++i) QVERIFY(downs.emplace_back(e->add(DownOpts{})));
        QList<qint64> at0;
        for (Down *d : downs) at0 << d->got();
        QTest::qWait(60000);
        QStringList each;
        for (int i = 0; i < downs.size(); ++i) each << QString::number(double(downs[i]->got() - at0[i]) / 1024 / 60.0, 'f', 2);
        const int n = slowLines(*e) + slowLines(*g) + stallLines(*e) + stallLines(*g);
        const QString text = QStringLiteral("5 KiB/s: KiB/s each over 60 s (4 eD2k, 4 Gnutella, 4 eD2k queued) [%1]; slots gone %2 | %3 %4")
                                 .arg(each.join(QLatin1Char(' '))).arg(n).arg(slowText(*e), slowText(*g));
        qInfo("SLOW %s", qPrintable(text));
        QVERIFY2(n == 0, qPrintable(QStringLiteral("an upload the limit holds back lost its slot | ") + text));
    }

    // With no upload limit there is no part to judge by: the rule is off (a slow eD2k client keeps its slot beside a fast
    // one with a client queued, a window and 12 s)
    void slowNoLimit()
    {
        const SlowTimesForRows times;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 0);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 2));
        DownOpts slow;
        slow.slowBps = 1536;
        Down *a = side->add(slow), *b = side->add(DownOpts{});
        QVERIFY(a && b);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0 && b->got() > 0; }, 30000));
        QVERIFY(side->add(DownOpts{}));
        QTest::qWait(32000);
        const QString text = QStringLiteral("no limit: slow lines %1, stall lines %2 | %3").arg(slowLines(*side)).arg(stallLines(*side)).arg(slowText(*side));
        qInfo("SLOW %s", qPrintable(text));
        QVERIFY2(slowLines(*side) == 0, qPrintable(QStringLiteral("a slot went with no limit set | ") + text));
    }

    // Judged over the whole window: an eD2k client slow (1.5 KiB/s) for 16 s of its 20 s window and then taking all it
    // gets keeps its slot (a client queued all along, 45 s)
    void slowThenFast()
    {
        const SlowTimesForRows times;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 2));
        DownOpts later;
        later.slowBps = 1536;
        later.fastAfterMs = 16000;
        Down *a = side->add(later), *b = side->add(DownOpts{});
        QVERIFY(a && b);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0 && b->got() > 0; }, 30000));
        QVERIFY(side->add(DownOpts{}));
        const qint64 a0 = a->got();
        QTest::qWait(45000);
        const QString text = QStringLiteral("slow 16 s then fast: A moved %1 KiB in 45 s, slow lines %2 | %3")
                                 .arg((a->got() - a0) / 1024).arg(slowLines(*side)).arg(slowText(*side));
        qInfo("SLOW %s", qPrintable(text));
        QVERIFY2(a->got() - a0 > 1024 * 1024, qPrintable(QStringLiteral("A did not turn fast | ") + text));
        QVERIFY2(slowLines(*side) == 0, qPrintable(QStringLiteral("a client slow for part of its window lost its slot | ") + text));
    }

    // Judged from a change of its part: an eD2k client at 5 KiB/s alone under 300 KiB/s (a tenth of its part 300 is 30)
    // for 26 s, nobody queued; then three fast ones take the other slots (its part 75) and a fourth waits. It is now under a
    // tenth of its part, but its window starts again with the change: its slot goes a window after it, not at once
    void slowPartChanged()
    {
        const SlowTimesForRows times;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        DownOpts slow;
        slow.slowBps = 5 * 1024;
        Down *a = side->add(slow);
        QVERIFY(a);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0; }, 30000));
        QTest::qWait(26000);
        const int alone = slowLines(*side);
        QElapsedTimer t;
        t.start();
        QList<Down *> fast;
        for (int i = 0; i < 3; ++i) QVERIFY(fast.emplace_back(side->add(DownOpts{})));
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : fast) if (d->got() <= 0) return false; return true; }, 15000));
        QVERIFY(side->add(DownOpts{}));
        // [upwin-617] where the system tells nothing of what waits in it (mx::systemTellsNothing) eD2k counts A's requests
        // (Ed2kConnection::systemUnsent): one counts all sent before it as taken, and A asks once a block (180 KiB) is
        // in, every 36 s at 5 KiB/s: A is judged up to that time later, or, as all it asked for is at the system, it
        // goes by the rule of the slots without requests (45 s after its last request) first
        const bool untold = mx::systemTellsNothing();
        const qint64 blockMs = untold ? 180 * 1000 / 5 : 0;
        auto noRequests = [&] { return untold ? linesWith(*side, ": no requests for ") : 0; };
        const bool went = QTest::qWaitFor([&] { return slowLines(*side) > alone || noRequests() > 0; }, int(40000 + blockMs));
        const qint64 at = t.elapsed();
        const QString text = QStringLiteral("5 KiB/s alone, then its part 75: slow lines while alone %1, its slot went %2 after %3 s from the change "
                                            "(window 20 s; %5 s more where the system tells nothing), as a slot without requests %6 | %4")
                                 .arg(alone).arg(went).arg(double(at) / 1000, 0, 'f', 1).arg(slowText(*side)).arg(blockMs / 1000).arg(noRequests());
        qInfo("SLOW %s", qPrintable(text));
        QStringList bad;
        if (alone != 0) bad << QStringLiteral("a slot went with nobody queued");
        if (!went) bad << QStringLiteral("not judged after the change");
        else if (at < 18000 && slowLines(*side) > alone) bad << QStringLiteral("judged by the part it had before the change");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // When every client is slow the slots go round only once: two slow clients hold the two slots, two slow ones wait.
    // The first two go to them, one per gap (6 s here: never two at once); they ask again and wait (hold 10 s here). When
    // the windows of the new two are past, the only clients that could start were given back by the rule within its
    // memory (120 s here) and nobody new waits: nothing more goes (rotating the same slow clients gains nothing).
    // [ed2kslots-617] r3 on every network (the gap and the memory are each network's own: a mutant of Gnutella's memory
    // and of Soulseek's gap lived while only eD2k had the row)
    void slowRotation_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addRow("eD2k") << int(Ed2k);
        QTest::addRow("Gnutella") << int(Gnut);
        QTest::addRow("Soulseek") << int(Slsk);
        QTest::addRow("OctoMX network") << int(Ovl);
    }
    void slowRotation()
    {
        QFETCH(int, kind);
        const SlowTimesForRows times(20000, 6000, 10000, 120000);
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Kind(kind));
        side->stallTimes(600000, 600000);   // the stall rows' downloaders (Gnutella: a file each); no stall in the row
        QVERIFY(side->start(&lim, root.path(), 2));
        DownOpts slow;
        slow.slowBps = 1536;
        QList<Down *> first, second;
        for (int i = 0; i < 2; ++i) QVERIFY(first.emplace_back(side->add(slow)));
        // on the OctoMX network a first frame needs 20 s and more through a line of 1.5 KiB/s
        QVERIFY(QTest::qWaitFor([&] { return first[0]->got() > 0 && first[1]->got() > 0; }, 45000));
        for (int i = 0; i < 2; ++i) QVERIFY(second.emplace_back(side->add(slow)));
        QList<int> again;
        QList<qint64> at;
        bool askedBoth = false;
        QSet<Down *> asked;
        QElapsedTimer t;
        t.start();
        const qint64 runMs = kind == int(Ovl) ? 110000 : 80000;
        while (t.elapsed() < runMs) {
            QTest::qWait(200);
            while (at.size() < slowLines(*side)) at << t.elapsed();
            if (kind == int(Ed2k)) {
                for (Down *d : std::as_const(first))
                    if (!asked.contains(d) && !ed2kUploaderOpen(side.get(), d)) {
                        asked.insert(d);
                        again << side->askAgain(d);
                    }
            } else if (!askedBoth && slowLines(*side) >= 2) {   // the first two lines are the first two (the others' windows run)
                askedBoth = true;
                for (Down *d : std::as_const(first)) again << side->askAgain(d);
            }
        }
        QStringList ag, times_;
        for (int x : std::as_const(again)) ag << QString::number(x);
        for (qint64 x : std::as_const(at)) times_ << QString::number(double(x) / 1000, 'f', 1);
        const int queuedAnswer = kind == int(Gnut) ? 503 : 1;
        const QString text = QStringLiteral("4 slow %1, 2 slots: slow lines %2 in %3 s at [%4] s, the first two asked again: [%5] (queued: %6) | %7")
                                 .arg(QString::fromLatin1(side->name())).arg(slowLines(*side)).arg(runMs / 1000).arg(times_.join(QStringLiteral(", ")))
                                 .arg(ag.join(QLatin1Char(' '))).arg(queuedAnswer).arg(slowText(*side));
        qInfo("SLOW %s", qPrintable(text));
        QStringList bad;
        if (again != QList<int>{queuedAnswer, queuedAnswer}) bad << QStringLiteral("the row did not get where it looks");
        if (slowLines(*side) != 2) bad << QStringLiteral("the slots went round the same slow clients");
        if (at.size() >= 2 && at[1] - at[0] < 5000) bad << QStringLiteral("two slots went within the gap");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // The Kad buddy link (kept open; the connection our download from that client runs on takes the same branch): a slow
    // eD2k client's slot goes to the queued one, the link stays open and the client reads OP_OUTOFPARTREQS (it reads all
    // from 25 s on, after its slot went)
    void slowKeepsBuddyLink()
    {
        const SlowTimesForRows times;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 1));
        DownOpts a;
        a.slowBps = 1536;
        a.fastAfterMs = 25000;
        Down *da = side->add(a);
        QVERIFY(da);
        QVERIFY(QTest::qWaitFor([&] { return da->got() > 0; }, 30000));
        QVERIFY(ed2kKeepOpen(side.get(), da));
        Down *db = side->add(DownOpts{});
        QVERIFY(db);
        const bool went = QTest::qWaitFor([&] { return slowLines(*side) > 0; }, 30000);
        const bool bTook = QTest::qWaitFor([&] { return db->got() > 0; }, 10000);
        const bool told = QTest::qWaitFor([&] { return ed2kOutOfParts(da) > 0; }, 20000);
        QTest::qWait(1000);
        const bool open = ed2kConnected(da);
        const QString text = QStringLiteral("slow eD2k on the buddy link: its slot went %1, B took it %2, A read OP_OUTOFPARTREQS %3, A's link open %4")
                                 .arg(went).arg(bTook).arg(told).arg(open);
        qInfo("SLOW %s", qPrintable(text));
        QVERIFY2(went && bTook, qPrintable(text));
        QVERIFY2(open && told, qPrintable(QStringLiteral("the buddy link was closed or not told | ") + text));
    }

    // The shared slots: of 2 shared slots a slow Gnutella upload (1.5 KiB/s) and a fast one hold both; an eD2k client
    // waits: the slow one's slot goes to it once its window is past, the fast Gnutella upload keeps its own
    void slowFreesSharedSlot()
    {
        const SlowTimesForRows times;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> g = make(Gnut), e = make(Ed2k);
        g->settings()->setValue(QStringLiteral("transfers/maxUploads"), 2);
        mx::UploadSlots pool(g->settings());
        g->pool = &pool;
        e->pool = &pool;
        g->stallTimes(600000, 600000);   // a file each; no stall in the row
        QVERIFY(g->start(&lim, root.path() + QStringLiteral("/g"), 0));
        QVERIFY(e->start(&lim, root.path() + QStringLiteral("/e"), 0));
        DownOpts slow;
        slow.slowBps = 1536;
        Down *gs = g->add(slow), *gk = g->add(DownOpts{});
        QVERIFY(gs && gk);
        QVERIFY(QTest::qWaitFor([&] { return pool.usedBy(mx::Net::Gnutella) == 2 && gs->got() > 0 && gk->got() > 0; }, 15000));
        QElapsedTimer t;
        t.start();
        Down *ed = e->add(DownOpts{});
        QVERIFY(ed);
        QTest::qWait(3000);
        const int ed2kEarly = pool.usedBy(mx::Net::ED2K);
        const bool took = QTest::qWaitFor([&] { return pool.usedBy(mx::Net::ED2K) == 1 && ed->got() > 0; }, 40000);
        const qint64 tookAt = t.elapsed();
        const qint64 k0 = gk->got();
        QTest::qWait(5000);
        const qint64 keptKiB = (gk->got() - k0) / 1024;
        const int gnutRunning = pool.usedBy(mx::Net::Gnutella);
        const QString text = QStringLiteral("shared slots 2: eD2k running %1 at 3 s, the eD2k client %2 after %3 s (window 20 s), the fast Gnutella upload "
                                            "%4 KiB in 5 s after, Gnutella running %5 | %6")
                                 .arg(ed2kEarly).arg(took ? QStringLiteral("took the slot") : QStringLiteral("still waits"))
                                 .arg(double(tookAt) / 1000, 0, 'f', 1).arg(keptKiB).arg(gnutRunning).arg(slowText(*g));
        qInfo("SLOW %s", qPrintable(text));
        e.reset();   // before the pool they give their slots back to
        g.reset();
        QStringList bad;
        if (ed2kEarly != 0) bad << QStringLiteral("eD2k had a slot before the slow one gave its slot back");
        if (!took) bad << QStringLiteral("the slot of the slow Gnutella upload did not go to the eD2k client");
        else if (tookAt < 17000) bad << QStringLiteral("judged before its window was past");
        if (keptKiB < 100 || gnutRunning != 1) bad << QStringLiteral("the fast Gnutella upload lost its slot");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // The slowness must be the downloader's line's: an eD2k client that asks for one block (180 KiB) every 30 s and reads
    // it at once takes 6 KiB/s, under a tenth of its part 150, but nothing of ours waits for it (the time is booked to
    // "no data", not to its socket): it keeps its slot (a client queued, 45 s; one that stops asking is the eMule rule of
    // the slots without requests, 45 s)
    void slowAsksLittle()
    {
        const SlowTimesForRows times;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 2));
        DownOpts little;
        little.askEveryMs = 30000;
        Down *a = side->add(little), *b = side->add(DownOpts{});
        QVERIFY(a && b);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0 && b->got() > 0; }, 30000));
        QVERIFY(side->add(DownOpts{}));
        const qint64 a0 = a->got();
        QTest::qWait(45000);
        const double aKbs = double(a->got() - a0) / 1024 / 45.0;
        const QString text = QStringLiteral("a client asking a block each 30 s: %1 KiB/s, slow lines %2, slots without requests %3 | %4")
                                 .arg(aKbs, 0, 'f', 1).arg(slowLines(*side)).arg(linesWith(*side, "no requests for")).arg(slowText(*side));
        qInfo("SLOW %s", qPrintable(text));
        QVERIFY2(aKbs > 2 && aKbs < 15, qPrintable(QStringLiteral("the client did not take about 6 KiB/s | ") + text));
        // [upwin-617] where the system tells nothing of what waits in it (mx::systemTellsNothing: Windows before 10 1703,
        // Wine) the block sent after a request waits as far as eD2k can tell until the next request (Ed2kConnection::
        // systemUnsent): a client that asks for little cannot be told from a slow line there, and with a client queued
        // its slot may go by the slow rule (once in these 45 s at most; the window is 20 s)
        if (mx::systemTellsNothing())
            QVERIFY2(slowLines(*side) <= 1, qPrintable(QStringLiteral("the slow rule took the client's slot more than once | ") + text));
        else
            QVERIFY2(slowLines(*side) == 0, qPrintable(QStringLiteral("a client nothing waited for lost its slot by the slow rule | ") + text));
    }

    // [upwin-617] a slow eD2k client that asks as often as it should: A reads 10 KiB/s, under a tenth of its part (150 of
    // 300 KiB/s, B takes all it gets), and asks for each block as one ends (every 18 s); C is queued. A's slot goes to C by
    // the slow rule (window 20 s here), where the system tells what waits in it and where it tells nothing: there A's
    // requests are the receipts of what was sent before them (Ed2kConnection::systemUnsent; the first counts all three
    // blocks: up to two blocks later, 36 s), and A asks more often than the rule of the slots without requests (45 s)
    void ed2kSlowAsksOften_data()
    {
        QTest::addColumn<bool>("untold");
        QTest::addRow("the system tells") << false;
        QTest::addRow("the system tells nothing") << true;
    }
    void ed2kSlowAsksOften()
    {
        QFETCH(bool, untold);
        const SlowTimesForRows times;   // a window of 20 s
        const bool hook = qEnvironmentVariableIsSet("MX_UPLIMIT_UNTOLD");
        if (untold) mx::setSystemUnsentHiddenForTests(true);
        auto restore = qScopeGuard([hook] { mx::setSystemUnsentHiddenForTests(hook); });
        if (!untold && mx::systemTellsNothing()) QSKIP("the system tells nothing of what waits in it here (Windows before 10 1703, Wine)");
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 2));
        DownOpts slow;
        slow.slowBps = 10 * 1024;
        Down *a = side->add(slow);
        Down *b = side->add(DownOpts{});
        QVERIFY(a && b);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0 && b->got() > 0; }, 30000));
        QElapsedTimer t;
        t.start();
        Down *c = side->add(DownOpts{});
        QVERIFY(c);
        const qint64 dueMs = 20000 + (untold ? 36000 : 0) + 12000;
        const bool went = QTest::qWaitFor([&] { return slowLines(*side) > 0; }, int(dueMs + 5000));
        const qint64 at = t.elapsed();
        const bool cTook = QTest::qWaitFor([&] { return c->got() > 64 * 1024; }, 15000);
        const int noRequests = linesWith(*side, ": no requests for ");
        const QString text = QStringLiteral("eD2k, %1: A at 10 KiB/s of its part 150 went by the slow rule %2 at %3 s (due by %4 s), C took its slot %5; "
                                            "stall lines %6, slots without requests %7 | %8")
                                 .arg(untold ? QStringLiteral("the system tells nothing") : QStringLiteral("the system tells")).arg(went)
                                 .arg(double(at) / 1000, 0, 'f', 1).arg(dueMs / 1000).arg(cTook).arg(stallLines(*side)).arg(noRequests).arg(slowText(*side));
        qInfo("SLOW %s", qPrintable(text));
        QStringList bad;
        if (!went) bad << QStringLiteral("A kept its slot");
        else if (at > dueMs) bad << QStringLiteral("late");
        if (!cTook) bad << QStringLiteral("C did not get A's slot");
        if (stallLines(*side) != 0) bad << QStringLiteral("a stall");
        if (noRequests != 0) bad << QStringLiteral("a slot without requests");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // [upwin-617] a slow disk: each read of a block (180 KiB) takes 12 s, longer than the stall window (8 s here). A takes
    // all it gets and asks for three blocks again once all three are in (aMule among themselves); B is queued. While we
    // read A's next block nothing of A's waits anywhere but in our read: not A's fault. 40 s: A keeps its slot, no stall
    // line, no slot without requests (A asks every 36 s), where the system tells what waits in it and where it tells
    // nothing (there a client that asked for a block we still read owes no request for the one sent before it:
    // Ed2kConnection::systemUnsent)
    void ed2kSlowDiskNoStall_data()
    {
        QTest::addColumn<bool>("untold");
        QTest::addRow("the system tells") << false;
        QTest::addRow("the system tells nothing") << true;
    }
    void ed2kSlowDiskNoStall()
    {
        QFETCH(bool, untold);
        const qint64 windowMs = 8000, readMs = 12000;
        ed2kUploadTimes(45000, 90000, windowMs, 600000);
        const bool hook = qEnvironmentVariableIsSet("MX_UPLIMIT_UNTOLD");
        if (untold) mx::setSystemUnsentHiddenForTests(true);
        auto restore = qScopeGuard([hook] {
            ed2kUploadTimes(-1, -1, -1, -1);
            mx::setSystemUnsentHiddenForTests(hook);
        });
        if (!untold && mx::systemTellsNothing()) QSKIP("the system tells nothing of what waits in it here (Windows before 10 1703, Wine)");
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 1));
        DownOpts allEnded;
        allEnded.ask = DownOpts::Ask::AllEnded;
        Down *a = side->add(allEnded);
        QVERIFY(a);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0; }, 30000));
        ed2kReadDelay(side.get(), int(readMs));
        Down *b = side->add(DownOpts{});
        QVERIFY(b);
        const qint64 a0 = a->got();
        QTest::qWait(40000);
        const qint64 aKiB = (a->got() - a0) / 1024;
        ed2kReadDelay(side.get(), 0);
        int noRequests = 0;
        for (const auto &l : std::as_const(side->log)) noRequests += l.second.contains(QLatin1String(": no requests for "));
        const QString text = QStringLiteral("slow disk (%1 s a block), window %2 s, %3: A got %4 KiB in 40 s, B %5 KiB; stall lines %6, slots without "
                                            "requests %7 | %8")
                                 .arg(readMs / 1000).arg(windowMs / 1000).arg(untold ? QStringLiteral("the system tells nothing") : QStringLiteral("the system tells"))
                                 .arg(aKiB).arg(b->got() / 1024).arg(stallLines(*side)).arg(noRequests).arg(slowText(*side));
        qInfo("DISK %s", qPrintable(text));
        QStringList bad;
        if (stallLines(*side) != 0) bad << QStringLiteral("A lost its slot by the stall rule while we read");
        if (noRequests != 0) bad << QStringLiteral("A lost its slot as a slot without requests");
        if (b->got() > 0) bad << QStringLiteral("B got A's slot");
        if (aKiB < 180) bad << QStringLiteral("A got under a block in 40 s");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // [rev-upwin] where the system tells nothing: an honest client that read all it was sent asks once late (12 s after
    // its block went out, its own disk or its other sources) for a small block (36 KiB: the end of a file, a gap between
    // blocks other sources filled), and then needs nothing more from us. Times as 45 s to 60 s: no requests 15 s, stall
    // window 20 s. Where the system tells, its slot goes as a slot without requests (no strike); it must not go by the
    // stall rule (a strike, a doubling hold) where the system tells nothing: a request is a receipt, and the stall window
    // did not start again at it (a request of under 60 KiB of new data does not move bytesTaken() by kStallBytes)
    void revUpwinLateAskThenDone_data()
    {
        QTest::addColumn<bool>("untold");
        QTest::addRow("the system tells") << false;
        QTest::addRow("the system tells nothing") << true;
    }
    void revUpwinLateAskThenDone()
    {
        QFETCH(bool, untold);
        ed2kUploadTimes(15000, 90000, 20000, 600000);
        const bool hook = qEnvironmentVariableIsSet("MX_UPLIMIT_UNTOLD");
        if (untold) mx::setSystemUnsentHiddenForTests(true);
        auto restore = qScopeGuard([hook] {
            ed2kUploadTimes(-1, -1, -1, -1);
            mx::setSystemUnsentHiddenForTests(hook);
        });
        if (!untold && mx::systemTellsNothing()) QSKIP("the system tells nothing here");
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 30 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 1));
        DownOpts o;
        o.askBytes = 36 * 1024;
        o.askEveryMs = 12000;
        o.stopAskAfterMs = 30000;
        Down *a = side->add(o);
        QVERIFY(a);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0; }, 30000));
        QElapsedTimer t;
        t.start();
        Down *b = side->add(DownOpts{});
        QVERIFY(b);
        (void)QTest::qWaitFor([&] { return stallLines(*side) > 0 || linesWith(*side, ": no requests for ") > 0; }, 60000);
        const qint64 at = t.elapsed();
        const int stalls = stallLines(*side), mute = linesWith(*side, ": no requests for ");
        const QString text = QStringLiteral("%1: A got %2 KiB, went at %3 s: stall lines %4, slots without requests %5")
                                 .arg(untold ? QStringLiteral("the system tells nothing") : QStringLiteral("the system tells"))
                                 .arg(a->got() / 1024).arg(double(at) / 1000, 0, 'f', 1).arg(stalls).arg(mute);
        qInfo("REVUPWIN %s", qPrintable(text));
        QVERIFY2(stalls == 0 && mute == 1, qPrintable(text));
    }

    // [rev-upwin] a client that stopped reading once what it asked for (3 blocks of 36 KiB) reached its own receive
    // buffer, and sends the same request again every 8 s (blocks already sent: none is added, OP_REQUESTPARTS all the
    // same). Each starts the rule of the slots without requests again (lastRequestMs, noRequestFromMs) and, where the
    // system tells nothing, counts as a receipt (Ed2kConnection::requestReceived). It takes nothing: it should lose its
    // slot (stall window 20 s, no requests 15 s) within 45 s; B is queued. Only kSessionMaxMs (60 min) ends it now
    void revUpwinReaskKeepsSlot_data()
    {
        QTest::addColumn<bool>("untold");
        QTest::addRow("the system tells") << false;
        QTest::addRow("the system tells nothing") << true;
    }
    void revUpwinReaskKeepsSlot()
    {
        QFETCH(bool, untold);
        ed2kUploadTimes(15000, 90000, 20000, 600000);
        const bool hook = qEnvironmentVariableIsSet("MX_UPLIMIT_UNTOLD");
        if (untold) mx::setSystemUnsentHiddenForTests(true);
        auto restore = qScopeGuard([hook] {
            ed2kUploadTimes(-1, -1, -1, -1);
            mx::setSystemUnsentHiddenForTests(hook);
        });
        if (!untold && mx::systemTellsNothing()) QSKIP("the system tells nothing here");
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 100 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 1));
        DownOpts o;
        o.stopReadAfterMs = 1000;
        o.askBytes = 36 * 1024;   // 3 ahead: 108 KiB, all of it fits in its own receive buffer (128 KiB)
        o.reaskEveryMs = 8000;
        Down *a = side->add(o);
        QVERIFY(a);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0; }, 30000));
        QElapsedTimer t;
        t.start();
        Down *b = side->add(DownOpts{});
        QVERIFY(b);
        const bool went = QTest::qWaitFor([&] { return b->got() > 0; }, 45000);
        const QString text = QStringLiteral("%1: A got %2 KiB; B got the slot %3 at %4 s; stall lines %5, slow %6, slots without requests %7")
                                 .arg(untold ? QStringLiteral("the system tells nothing") : QStringLiteral("the system tells"))
                                 .arg(a->got() / 1024).arg(went).arg(double(t.elapsed()) / 1000, 0, 'f', 1).arg(stallLines(*side))
                                 .arg(slowLines(*side)).arg(linesWith(*side, ": no requests for "));
        qInfo("REVUPWIN %s", qPrintable(text));
        QVERIFY2(went, qPrintable(text));
    }

    // [upwin-617] r2 an honest client whose requests near the end ask for no new block (Ask::Padded: eMule asking a
    // client it does not take for an eMule fills each request with the blocks still on its way; nothing new is left after
    // askBlocks, other sources have the rest). It reads 15 KiB/s (a block of 180 KiB in 12 s); slots without requests
    // 30 s, stall window 40 s (their order as in the program: 45 s, 60 s; the slow rule's window of 5 min is longer than
    // the row), limit 60 KiB/s (its part with B queued: 60). A request with nothing new counts when it took
    // data since the last one that counted (UploadManager::onRequestParts): it keeps its slot until it read its 5 blocks
    // (60 s), then the slot goes as a slot without requests; never by the stall or the slow rule. Where the system tells
    // nothing, the system took all 5 blocks at once: its request after block 3 counts (block 5 went to the system after
    // the one before), the one after block 4 does not; the slot goes 30 s after block 3 ended (66 s), after block 5 did.
    // Counting only requests with a new block it would go 30 s after block 2 (54 s), 6 s before its end (the bound of a
    // client asking that way: its last two blocks read within s_noRequestMs, 8 KiB/s at 45 s)
    void ed2kHonestPaddedEnd_data()
    {
        QTest::addColumn<bool>("untold");
        QTest::addRow("the system tells") << false;
        QTest::addRow("the system tells nothing") << true;
#ifndef Q_OS_MACOS
        if (qEnvironmentVariableIsSet("MX_UPLIMIT_AGAIN"))
#endif
        {
            // [mac-617] the first row three times more on macOS (where it failed once in two runs), in their own entry
            // (MX_UPLIMIT_PART=again, uplimit_again); elsewhere with MX_UPLIMIT_AGAIN
            for (int n = 2; n <= 4; ++n) QTest::addRow("the system tells, again %d", n) << false;
        }
    }
    void ed2kHonestPaddedEnd()
    {
        QFETCH(bool, untold);
        ed2kUploadTimes(30000, 90000, 40000, 600000);   // the slow rule's own times (a window of 5 min, as no slot here)
        const bool hook = qEnvironmentVariableIsSet("MX_UPLIMIT_UNTOLD");
        if (untold) mx::setSystemUnsentHiddenForTests(true);
        auto restore = qScopeGuard([hook] {
            ed2kUploadTimes(-1, -1, -1, -1);
            mx::setSystemUnsentHiddenForTests(hook);
        });
        if (!untold && mx::systemTellsNothing()) QSKIP("the system tells nothing here");
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 60 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 1));
        QElapsedTimer sideClock;   // [mac-617] about the side's own clock (the times of its log lines)
        sideClock.start();
        DownOpts o;
        o.slowBps = 15 * 1024;
        o.ask = DownOpts::Ask::Padded;
        o.askBlocks = 5;
        Down *a = side->add(o);
        QVERIFY(a);
        // [mac-617] A's connection on both ends every 250 ms (sampleWire), for the lines below and a failure
        WireWatch watch(side.get(), a, 250, &sideClock);
        const QList<WireSample> &wire = watch.samples;
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0; }, 30000));
        QElapsedTimer t;
        t.start();
        const qint64 startAt = sideClock.elapsed();
        const QString sockets = ed2kSocketFacts(side.get(), a);   // [mac-617] what A's connection really got
        Down *b = side->add(DownOpts{});
        QVERIFY(b);
        QTimer again;   // B asks again while it waits (its queued connection is closed after a while, as eMule's)
        connect(&again, &QTimer::timeout, this, [&] { if (b->got() <= 0) side->askAgain(b); });
        again.start(20000);
        const qint64 all = 5 * qint64(180 * 1024);   // EMBLOCKSIZE
        auto lost = [&] { return stallLines(*side) + slowLines(*side) + linesWith(*side, ": no requests for "); };
        (void)QTest::qWaitFor([&] { return lost() > 0 || a->got() >= all; }, 90000);
        const qint64 atAll = t.elapsed(), gotThen = a->got();
        const int lostThen = lost();
        (void)QTest::qWaitFor([&] { return lost() > 0; }, 60000);
        const qint64 atLost = t.elapsed();
        (void)QTest::qWaitFor([&] { return b->got() > 0; }, 25000);
        const QString text = QStringLiteral("%1: A got %2 of %3 KiB at %4 s (slots lost by then %5); its slot went at %6 s, B got "
                                            "one at %7 s: stall lines %8, slow %9, slots without requests %10")
                                 .arg(untold ? QStringLiteral("the system tells nothing") : QStringLiteral("the system tells"))
                                 .arg(gotThen / 1024).arg(all / 1024).arg(double(atAll) / 1000, 0, 'f', 1).arg(lostThen)
                                 .arg(double(atLost) / 1000, 0, 'f', 1).arg(double(t.elapsed()) / 1000, 0, 'f', 1)
                                 .arg(stallLines(*side)).arg(slowLines(*side)).arg(linesWith(*side, ": no requests for "));
        qInfo("UPLIMIT %s", qPrintable(text));
        const QList<WireSample> kept = wire;   // as it was at the end (the watch goes on)
        // [mac-617] whether the system's answer was wrong, pass or fail: the largest fall of what the uploader counts as
        // taken between two samples; the most the system told as unsent beyond what can be on its way (handed to the
        // socket, not in Qt's buffer, not read by A); the samples where it told 0 while more than 32 KiB were on their
        // way beyond what waits unread at A; A's rate (its reads from the first sample to its last read)
        qint64 fall = 0, fallAt = -1, over = 0, overAt = -1, firstAt = -1, firstRead = 0, lastAt = -1, lastRead = 0;
        int zeros = 0, valid = 0;
        for (int i = 0; i < kept.size(); ++i) {
            const WireSample &w = kept.at(i);
            const qint64 at = w.at;
            if (w.handed < 0 || w.read < 0) continue;
            ++valid;
            if (i > 0 && kept.at(i - 1).handed >= 0 && kept.at(i - 1).taken - w.taken > fall) {
                fall = kept.at(i - 1).taken - w.taken;
                fallAt = at;
            }
            const qint64 onWay = w.handed - w.backlog - w.read;
            if (w.told - onWay > over) {
                over = w.told - onWay;
                overAt = at;
            }
            zeros += w.told == 0 && onWay - qMax<qint64>(0, w.avail) - qMax<qint64>(0, w.kernel) > 32 * 1024 ? 1 : 0;
            if (firstAt < 0) {
                firstAt = at;
                firstRead = w.read;
            }
            if (w.read > lastRead) {
                lastAt = at;
                lastRead = w.read;
            }
        }
        qInfo("UPLIMIT wire %s: %d samples; taken fell at most %lld bytes (at %.1f s); told above what can be on its way at "
              "most %lld bytes (at %.1f s); told 0 with more than 32 KiB on its way %d times; A read %.1f KiB/s; %s",
              QTest::currentDataTag(), valid, fall, double(fallAt) / 1000, over, double(overAt) / 1000, zeros,
              lastAt > firstAt ? double(lastRead - firstRead) * 1000 / 1024 / double(lastAt - firstAt) : 0.0, qPrintable(sockets));
        qInfo("UPLIMIT wire %s: %s", QTest::currentDataTag(), qPrintable(watch.summary()));
        if (!(gotThen >= all && lostThen == 0 && b->got() > 0 && stallLines(*side) == 0 && slowLines(*side) == 0 &&
              linesWith(*side, ": no requests for ") == 1)) {
            // [mac-617] what tells why: the stall or slow line with its figures ("%2 bytes in %3 s": below 0, taken went
            // back), the uploader's log, and the samples (WireWatch::print). Times: the side's clock
            qInfo("UPLIMIT why: A's first data at %.1f s; lines %s", double(startAt) / 1000, qPrintable(slowText(*side)));
            int shown = 0;
            for (const auto &[at, line] : side->log)
                if (shown++ < 300) qInfo("UPLIMIT why: %.1f s: %s", double(at) / 1000, qPrintable(line.left(300)));
            watch.print("UPLIMIT");
        }
        QVERIFY2(gotThen >= all && lostThen == 0, qPrintable(text));
        QVERIFY2(b->got() > 0 && stallLines(*side) == 0 && slowLines(*side) == 0 && linesWith(*side, ": no requests for ") == 1,
                 qPrintable(text));
    }

    // [upwin-617] honest eD2k clients at small parts of the limit, where the system tells what waits in it and where it
    // tells nothing (mx::systemTellsNothing; here by mx::setSystemUnsentHiddenForTests: Windows before 10 1703, Wine).
    // There the client's requests are the receipts (Ed2kConnection::systemUnsent), and a block of 180 KiB takes 36 s at
    // 5 KiB/s: a client that reads all at once asks again only that often, longer than the windows (20 s here). Four
    // uploaders side by side, each with its own limit and slots: parts of 3 KiB/s (6 KiB/s, 2 slots: below the slot
    // minimum only so), 5 (40, 8), 8 (64, 8) and 20 (80, 4), clients with the request habits of eMule and aMule
    // (DownOpts::Ask), one client queued at each. One client at each stops reading 10 s after its first data (it asked
    // one block at a time): it goes by the stall rule once the window is past (where the system tells nothing: once
    // all it asked for was handed to the system, 180 KiB at its part, and a window), by the slow rule (what it took is
    // under a tenth of its part too), or as it asks no more by the rule of the slots without requests (45 s), whichever
    // comes first; then the queued client has its slot. 150 s: no other slot goes, every honest client gets its part
    void ed2kHonestSmallParts_data()
    {
        QTest::addColumn<bool>("untold");
        QTest::addRow("the system tells") << false;
        QTest::addRow("the system tells nothing") << true;
    }
    void ed2kHonestSmallParts()
    {
        QFETCH(bool, untold);
        const SlowTimesForRows times;   // a window of 20 s
        const qint64 windowMs = 20000, stopMs = 10000, runMs = 150000;
        ed2kUploadTimes(45000, 90000, windowMs, 600000);
        const bool hook = qEnvironmentVariableIsSet("MX_UPLIMIT_UNTOLD");
        if (untold) mx::setSystemUnsentHiddenForTests(true);
        auto restore = qScopeGuard([hook] {
            ed2kUploadTimes(-1, -1, -1, -1);
            mx::setSystemUnsentHiddenForTests(hook);
        });
        using A = DownOpts::Ask;
        struct Cfg {
            int kbs, nSlots;
            QList<A> honest;
        };
        const QList<A> mixed{A::EachBlock, A::TwoOfThree, A::OneAtATime, A::AllEnded, A::EachBlock, A::TwoOfThree, A::OneAtATime};
        const QList<Cfg> cfgs{{6, 2, {A::AllEnded}}, {40, 8, mixed}, {64, 8, mixed}, {80, 4, {A::TwoOfThree, A::OneAtATime, A::AllEnded}}};
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        std::vector<std::unique_ptr<Lim>> lims;
        std::vector<std::unique_ptr<QTimer>> ticks;
        std::vector<std::unique_ptr<Side>> sides;
        QList<QList<Down *>> honest;
        QList<Down *> control, queued;
        for (qsizetype i = 0; i < cfgs.size(); ++i) {
            lims.push_back(std::make_unique<Lim>());
            ticks.push_back(std::make_unique<QTimer>());
            connect(ticks.back().get(), &QTimer::timeout, lims.back().get(), &mx::CoreRateLimiter::tick);
            ticks.back()->start(1000);
            lims.back()->setLimits(0, cfgs[i].kbs * 1024);
            sides.push_back(make(Ed2k));
            QVERIFY(sides.back()->start(lims.back().get(), root.path() + QStringLiteral("/%1").arg(i), cfgs[i].nSlots));
            honest.append(QList<Down *>());
            for (A a : cfgs[i].honest) {
                DownOpts o;
                o.ask = a;
                QVERIFY(honest.back().emplace_back(sides.back()->add(o)));
            }
            DownOpts stop;
            stop.stopReadAfterMs = stopMs;
            stop.ask = A::OneAtATime;
            QVERIFY(control.emplace_back(sides.back()->add(stop)));
        }
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &l : std::as_const(honest)) for (Down *d : l) if (d->got() <= 0) return false;
            for (Down *d : std::as_const(control)) if (d->got() <= 0) return false;
            return true;
        }, 30000));
        // the state the row is about: a system that tells nothing is known after its first answer (Windows: refused)
        if (!untold && mx::systemTellsNothing()) QSKIP("the system tells nothing of what waits in it here (Windows before 10 1703, Wine)");
        QList<qint64> firstData;   // in each uploader's log time: about the first data of all
        for (const auto &side : sides) firstData << (side->log.isEmpty() ? 0 : side->log.constLast().first);
        QElapsedTimer t;
        t.start();
        for (const auto &side : sides) QVERIFY(queued.emplace_back(side->add(DownOpts{})));
        // the queued clients ask again every 20 s on a new connection (as eMule's do now and then): the uploader closes a
        // queued client's idle connection after 40 s and cannot call these back
        QList<QList<qint64>> at50;
        for (qint64 nextAsk = 20000; t.elapsed() < runMs;) {
            QTest::qWait(500);
            if (at50.isEmpty() && t.elapsed() >= 50000)
                for (const auto &l : std::as_const(honest)) {
                    at50.append(QList<qint64>());
                    for (Down *d : l) at50.back() << d->got();
                }
            if (t.elapsed() < nextAsk) continue;
            nextAsk += 20000;
            for (qsizetype i = 0; i < qsizetype(sides.size()); ++i)
                if (queued[i]->got() <= 0) sides[i]->askAgain(queued[i]);
        }
        const qint64 spanMs = t.elapsed() - 50000;
        QStringList bad, text;
        for (qsizetype i = 0; i < cfgs.size(); ++i) {
            const Side &side = *sides[i];
            const double part = double(cfgs[i].kbs) / cfgs[i].nSlots;
            const int stalls = linesWith(side, "the client takes no data:"), slows = slowLines(side), mute = linesWith(side, "no requests for");
            qint64 stallAt = -1;
            for (const auto &[ms, line] : side.log)
                if (stallAt < 0 && (line.contains(QLatin1String("the client takes no data:")) || line.contains(QLatin1String("no requests for")) ||
                                    line.contains(QLatin1String("a slow upload went back")))) stallAt = ms;
            const qint64 first = firstData[i];
            // the stopped client: by its stop and a window where the system tells; else once its block (180 KiB) went
            // out at its part, and a window; 20 s for the ticks and the queued client's start
            // or, as it asks no more, the slot without requests: 45 s after its last request (about its first data), once
            // its block went out at its part. 25 s for the ticks and the queued client's start
            const qint64 blockMs = qint64(184320 * 1000 / (part * 1024));
            const qint64 dueMs = qMax(qMax<qint64>(45000, blockMs), untold ? blockMs + windowMs : stopMs + windowMs) + 25000;
            QStringList rates, events;
            for (const auto &[ms, l] : side.log)
                if (l.contains(QLatin1String("no requests for")) || l.contains(QLatin1String("the client takes no data:")) ||
                    l.contains(QLatin1String("a slow upload went back")) || l.contains(QLatin1String("upload started")))
                    events << QStringLiteral("%1 s %2").arg(double(ms - first) / 1000, 0, 'f', 1).arg(l.left(90));
            double lowest = 1e9;
            for (qsizetype k = 0; k < honest[i].size(); ++k) {
                const double kbs = double(honest[i][k]->got() - at50[i][k]) / 1024 / (spanMs / 1000.0);
                lowest = qMin(lowest, kbs);
                rates << QString::number(kbs, 'f', 1);
            }
            const QString line = QStringLiteral("part %1 KiB/s (%2 KiB/s, %3 slots): honest [%4] KiB/s, stall lines %5 (the stopped one's slot at %6 s, due by %7 s), "
                                                "slow lines %8, slots without requests %9, the queued one got %10 KiB [%11]")
                                     .arg(part, 0, 'f', 1).arg(cfgs[i].kbs).arg(cfgs[i].nSlots).arg(rates.join(QStringLiteral(", "))).arg(stalls)
                                     .arg(stallAt < 0 ? -1.0 : double(stallAt - first) / 1000, 0, 'f', 1).arg(dueMs / 1000).arg(slows).arg(mute)
                                     .arg(queued[i]->got() / 1024).arg(events.join(QStringLiteral("; ")));
            text << line;
            // [upwin-617] the stopped one by any of the three rules (it takes under a tenth of its part too); no other slot
            if (stalls + mute + slows != 1)
                bad << QStringLiteral("part %1: %2 slots went (the stall rule, the slow rule, without requests), not the stopped one's only").arg(part, 0, 'f', 1).arg(stalls + mute + slows);
            else if (stallAt - first > dueMs) bad << QStringLiteral("part %1: the stopped one's slot went late").arg(part, 0, 'f', 1);
            // [upwin-617] what a stalled client took in the window, as its line says: never below nothing
            static const QRegularExpression took(QStringLiteral("the client takes no data: (-?\\d+) bytes"));
            for (const auto &[ms, l] : side.log)
                if (const auto m = took.match(l); m.hasMatch() && m.captured(1).toLongLong() < 0)
                    bad << QStringLiteral("part %1: a stall line with %2 bytes taken").arg(part, 0, 'f', 1).arg(m.captured(1));
            if (lowest < 0.4 * part) bad << QStringLiteral("part %1: an honest client got %2 KiB/s").arg(part, 0, 'f', 1).arg(lowest, 0, 'f', 1);
            if (queued[i]->got() <= 0) bad << QStringLiteral("part %1: the queued client got no slot").arg(part, 0, 'f', 1);
        }
        const QString all = QStringLiteral("%1, window %2 s, %3 s: %4").arg(untold ? QStringLiteral("the system tells nothing") : QStringLiteral("the system tells"))
                                .arg(windowMs / 1000).arg(runMs / 1000).arg(text.join(QStringLiteral(" / ")));
        qInfo("HONEST %s", qPrintable(all));
        sides.clear();   // before their limiters
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + all));
    }

    // An honest client keeps its slot: an eD2k client that takes 60 KiB/s (40 % of its part 150 under 300 KiB/s, beside a
    // fast one) with a client queued, a window and 15 s
    void slowHonestKept()
    {
        const SlowTimesForRows times;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 2));
        DownOpts honest;
        honest.slowBps = 60 * 1024;
        Down *a = side->add(honest), *b = side->add(DownOpts{});
        QVERIFY(a && b);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0 && b->got() > 0; }, 30000));
        QVERIFY(side->add(DownOpts{}));
        const qint64 a0 = a->got();
        QTest::qWait(35000);
        const double aKbs = double(a->got() - a0) / 1024 / 35.0;
        const QString text = QStringLiteral("a client at %1 KiB/s of its part 150: slow lines %2 | %3").arg(aKbs, 0, 'f', 1).arg(slowLines(*side)).arg(slowText(*side));
        qInfo("SLOW %s", qPrintable(text));
        QVERIFY2(aKbs > 30 && aKbs < 75, qPrintable(QStringLiteral("the client did not take about 40 % of its part | ") + text));
        QVERIFY2(slowLines(*side) == 0, qPrintable(QStringLiteral("an honest client lost its slot | ") + text));
    }

    // ------------------------------------------------------------ [rev-ed2kslots-617 r2] the reviewer's rows of round 2
    // The clock of the rules jumps (a computer that slept: where the program's monotonic clock counts the sleep, the first
    // tick after it is minutes after the last one). Nothing was taken in the jump (the line was asleep too). The rules
    // must not read the jump as minutes of a downloader that took nothing: neither a stall nor a slow upload at once
    void revR2ClockJump_data()
    {
        QTest::addColumn<qint64>("jumpMs");
        QTest::addRow("90 s") << qint64(90000);
        QTest::addRow("10 min") << qint64(600000);
    }
    void revR2ClockJump()
    {
        QFETCH(qint64, jumpMs);
        mx::StallWatch stall;
        mx::SlowWatch slow;
        slow.reset(0);
        qint64 now = 1000, taken = 0;
        bool stalled = false, slowed = false;
        for (int s = 0; s < 20; ++s, now += 1000) {   // 20 s at 30 KiB/s, its part 100 KiB/s: neither
            taken += 30 * 1024;
            stalled = stalled || stall.sample(now, taken, true, true);
            slowed = slowed || slow.sample(now, taken, 100 * 1024, true, mx::kSlowWindowMs);
        }
        now += jumpMs;   // asleep; the data waits in the socket, nothing taken
        const bool stallAfter = stall.sample(now, taken, true, true);
        const bool slowAfter = slow.sample(now, taken, 100 * 1024, true, mx::kSlowWindowMs);
        qInfo("REVED2 clockJump %lld ms: before stall %d slow %d; at the first tick after the jump stall %d slow %d", jumpMs, stalled, slowed, stallAfter,
              slowAfter);
        QVERIFY(!stalled && !slowed);
        QVERIFY2(!stallAfter, "a jump of the clock was read as a downloader that took nothing: its slot goes at once");
        QVERIFY2(!slowAfter, "a jump of the clock was read as a slow downloader: its slot goes at once");
    }

    // The window keeps its part over a change of the limit by less than x2, and judges by the window's MEAN part: 300 KiB/s
    // for 150 s, then 160 for 150 s (mean 230). A client at 20 KiB/s: 12.5 % of its part now, 8.7 % of the mean. Logged,
    // not judged (the rule is as the owner approved it; the row shows by which part)
    // [ed2kslots-617] r3 judged now: the rule judges by the smaller of the window's mean part and the part now, a client
    // above a tenth of its PRESENT part keeps its slot
    void revR2SlowLimitCut()
    {
        mx::SlowWatch slow;
        slow.reset(0);
        qint64 now = 1000, taken = 0;
        bool went = false;
        qint64 at = -1;
        for (int s = 0; s < 330 && !went; ++s, now += 1000) {
            taken += 20 * 1024;
            const qint64 part = s < 150 ? 300 * 1024 : 160 * 1024;
            went = slow.sample(now, taken, part, true, mx::kSlowWindowMs);
            if (went) at = s;
        }
        qInfo("REVED2 limitCut: a client at 20 KiB/s, part 300 then 160 KiB/s from 150 s: released %d at %lld s (window mean part %.0f KiB/s, it took %.1f)",
              went, at, double(slow.partBps()) / 1024, double(slow.takenBps()) / 1024);
        QVERIFY2(!went, "a client above a tenth of its part now was judged by the window's mean part");
        // and below a tenth of the part now it goes: 12 KiB/s of 160 (7.5 %) once the window is past
        mx::SlowWatch slow2;
        slow2.reset(0);
        now = 1000;
        taken = 0;
        went = false;
        for (int s = 0; s < 330 && !went; ++s, now += 1000) {
            taken += 12 * 1024;
            went = slow2.sample(now, taken, s < 150 ? 300 * 1024 : 160 * 1024, true, mx::kSlowWindowMs);
        }
        QVERIFY2(went && slow2.partBps() == 160 * 1024, "a client under a tenth of its part now kept its slot, or was judged by another part");
    }

    // evenPartBps: the uploads it counts. Three eD2k flows at 300 KiB/s: 100 each; one stops asking: it still counts
    // for 60 s (kMemberNs; a smaller part, fewer releases), never twice; BitTorrent's 8 reported peers count as 8
    void revR2EvenPartCounts()
    {
        Lim lim;
        lim.setLimits(0, 300 * 1024);
        int keys[3] = {};
        QElapsedTimer t;
        t.start();
        auto run = [&](int ms, int flows, int bt) {
            const qint64 end = t.elapsed() + ms;
            while (t.elapsed() < end) {
                for (int i = 0; i < flows; ++i) lim.acquireFlow(mx::RateLimiter::Up, mx::Net::ED2K, &keys[i], 4096);
                if (bt) {
                    lim.reportFlows(mx::RateLimiter::Up, mx::Net::BitTorrent, bt);
                    lim.accountTraffic(mx::RateLimiter::Up, mx::Net::BitTorrent, 2000, 2000);
                }
                QThread::msleep(5);
            }
            return lim.evenPartBps(mx::RateLimiter::Up) / 1024;
        };
        const int three = run(1500, 3, 0);
        const int afterStop = run(3000, 2, 0);   // the third stopped 3 s ago
        const int withBt = run(2000, 2, 8);
        qInfo("REVED2 evenPart: 3 flows %d KiB/s; one stopped 3 s ago %d; and BitTorrent with 8 peers %d", three, afterStop, withBt);
        QCOMPARE(three, 100);
        QVERIFY2(afterStop == 100, "a flow that stopped a moment ago no longer counts, or counts twice");
        QVERIFY2(withBt <= 300 / 10 + 1 && withBt >= 300 / 11 - 1, "BitTorrent's peers are not counted as uploads");
    }

    // [rev-ed2kslots-617 r2] (question 2) ten slow eD2k clients (2 KiB/s each, their part 75 of 300), four slots, the rule's times shortened 15
    // times (window 20 s, gap 4 s, hold 20 s, rotation memory 2 min: 150 s here are 37.5 min). Every client that loses
    // its slot asks again at once. With the rule and without it (window of a day): the downloaders must not receive less
    // in all with the rule (it only hands slow slots to other slow clients), and how many got data
    void revR2SlowAllSlow_data()
    {
        QTest::addColumn<bool>("rule");
        QTest::addRow("with the rule") << true;
        QTest::addRow("without it") << false;
    }
    void revR2SlowAllSlow()
    {
        QFETCH(bool, rule);
        if (!qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");   // 2 x 160 s
        const SlowTimesForRows times(rule ? 20000 : 86400000, 4000, 20000, 120000);
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        DownOpts slow;
        slow.slowBps = 2048;
        QList<Down *> downs;
        QHash<Down *, bool> wasOpen;
        for (int i = 0; i < 10; ++i) {
            Down *d = side->add(slow);
            QVERIFY(d);
            downs << d;
        }
        QElapsedTimer t;
        t.start();
        int asks = 0;
        while (t.elapsed() < 150000) {
            QTest::qWait(250);
            for (Down *d : std::as_const(downs)) {
                const bool open = ed2kUploaderOpen(side.get(), d);
                if (wasOpen.value(d) && !open) {
                    side->askAgain(d);
                    ++asks;
                }
                wasOpen[d] = open;
            }
        }
        qint64 all = 0;
        int got = 0;
        QStringList each;
        for (Down *d : std::as_const(downs)) {
            all += d->got();
            got += d->got() > 0 ? 1 : 0;
            each << QString::number(d->got() / 1024);
        }
        qInfo("REVED2 allSlow (%s): received %lld KiB in 150 s (%.2f KiB/s), %d of 10 clients got data, slow lines %d, asked again %d; KiB each %s",
              qPrintable(QString::fromLatin1(QTest::currentDataTag())), all / 1024, double(all) / 1024 / 150, got, slowLines(*side), asks,
              qPrintable(each.join(QLatin1Char(' '))));
        // 4 slots at 2 KiB/s: 8 KiB/s, 1200 KiB in 150 s at most; the rule must not lose more than its connections' start
        QVERIFY2(all >= qint64(0.85 * 4 * 2048 * 150), "the slots went round and the downloaders received less in all");
    }

    // [rev-ed2kslots-617 r2] (question 3) our own line is the reason: the limit (4000 KiB/s) far above what the line carries (MX_REV_OWNLINE: the
    // wrapper's loopback shaped by netem to about 300 KiB/s), 4 slots of downloaders that take all they get, one more
    // queued (it asks again 10 s after its connection closed). Every upload gets a quarter of the line, under a tenth of
    // its part (1000 KiB/s): does the slow rule take their slots? (Times of the rows: window 20 s, gap 4 s, hold 20 s)
    // [ed2kslots-617] r3 YES, and that is accepted for this release (the owner's decision): when the limit is ten times
    // or more what the line really carries, every upload is under a tenth of its part and its data waits in our system's
    // queue (the link), as for a downloader whose own line is slow: the rule cannot tell the two apart (all slow at once
    // is the reporter's case too: four slots at 1 to 5 KiB/s, 11 of 300 KiB/s in all) and gives the slots in turns. The
    // line carries what it carries all the same; only the turns change. Bounded, and checked: at most one slot per gap
    // (a minute for real) and none once nobody can start (the last 45 s: nobody asks again, so after the one queued
    // download took a slot no more go). The release notes say: set the limit close to what your line really sends
    void revR2SlowOwnLine()
    {
        if (!qEnvironmentVariableIsSet("MX_REV_OWNLINE")) QSKIP("MX_REV_OWNLINE");
        const SlowTimesForRows times(20000, 4000, 20000, 120000);
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 4000 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        QList<Down *> downs;
        for (int i = 0; i < 4; ++i) QVERIFY(downs.emplace_back(side->add(DownOpts{})));
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : downs) if (d->got() <= 0) return false; return true; }, 30000));
        QVERIFY(downs.emplace_back(side->add(DownOpts{})));
        QElapsedTimer t;
        t.start();
        QHash<Down *, qint64> askedAt;
        qint64 got0 = 0;
        for (Down *d : downs) got0 += d->got();
        QList<qint64> at;   // [ed2kslots-617] r3 when each slot went
        int linesAt120 = -1;
        while (t.elapsed() < 165000) {
            QTest::qWait(1000);
            while (at.size() < slowLines(*side)) at << t.elapsed();
            if (t.elapsed() >= 120000) {   // [ed2kslots-617] r3 nobody asks again from here
                if (linesAt120 < 0) linesAt120 = slowLines(*side);
                continue;
            }
            for (Down *d : downs) {
                if (ed2kUploaderOpen(side.get(), d) || t.elapsed() - askedAt.value(d, -100000) < 10000) continue;
                askedAt[d] = t.elapsed();
                side->askAgain(d);
            }
        }
        qint64 got1 = 0;
        QStringList each, times_;
        for (Down *d : downs) {
            got1 += d->got();
            each << QString::number(d->got() / 1024);
        }
        qint64 minGap = 1 << 30;
        for (int i = 0; i < at.size(); ++i) {
            times_ << QString::number(double(at[i]) / 1000, 'f', 1);
            if (i > 0) minGap = qMin(minGap, at[i] - at[i - 1]);
        }
        qInfo("REVED2 ownLine: the line carried %.1f KiB/s in 165 s; slow lines %d at [%s] s (%d in the last 45 s, nobody asking again), stall lines %d; "
              "KiB each %s | %s",
              double(got1 - got0) / 1024 / 165, slowLines(*side), qPrintable(times_.join(QStringLiteral(", "))), slowLines(*side) - linesAt120,
              linesWith(*side, "the client takes no data"), qPrintable(each.join(QLatin1Char(' '))), qPrintable(slowText(*side)));
        // [ed2kslots-617] r3 the stated expectation: the slots go in turns (accepted), bounded
        QVERIFY2(minGap >= 3500, "two slots went within the gap");
        QVERIFY2(slowLines(*side) - linesAt120 <= 1, "slots went with nobody that could start");
        QVERIFY2(linesWith(*side, "the client takes no data") == 0, "a stall");
    }

    // [rev-ed2kslots-617 r2] (question 2) the reporter's numbers at the rule's REAL times: 300 KiB/s, 4 slots held by eD2k clients at 1, 2, 3 and
    // 5 KiB/s (the #69 log: slots at 1 to 5 KiB/s for minutes, 3 or 4 uploads), 3 clients queued that take all they get.
    // When does the total reach 90 % of the limit, what does each get before and after
    void revR2SlowReporterReal()
    {
        if (!qEnvironmentVariableIsSet("MX_REV_LIMIT")) QSKIP("MX_REV_LIMIT");   // 9 min
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 4));
        QList<Down *> slowOnes, fast;
        for (int kbs : {1, 2, 3, 5}) {
            DownOpts o;
            o.slowBps = kbs * 1024;
            QVERIFY(slowOnes.emplace_back(side->add(o)));
        }
        QVERIFY(QTest::qWaitFor([&] { for (Down *d : slowOnes) if (d->got() <= 0) return false; return true; }, 60000));
        for (int i = 0; i < 3; ++i) QVERIFY(fast.emplace_back(side->add(DownOpts{})));
        QElapsedTimer t;
        t.start();
        QList<qint64> prev;
        for (Down *d : slowOnes) prev << d->got();
        for (Down *d : fast) prev << d->got();
        QStringList perMinute;
        qint64 reachedMs = -1, lastAll = 0;
        for (Down *d : slowOnes) lastAll += d->got();
        for (Down *d : fast) lastAll += d->got();
        qint64 lastMs = 0;
        // a client whose connection the uploader closed asks again 20 s later (a real client is called back when a slot
        // frees or asks again itself; the fixture's downloader takes no incoming connection, so it asks)
        QHash<Down *, qint64> askedAt;
        int asks = 0;
        QStringList asked;
        while (t.elapsed() < 540000) {
            QTest::qWait(1000);
            for (QList<Down *> *g : {&slowOnes, &fast}) {
                for (Down *d : *g) {
                    if (ed2kUploaderOpen(side.get(), d) || t.elapsed() - askedAt.value(d, -100000) < 20000) continue;
                    askedAt[d] = t.elapsed();
                    const int r = side->askAgain(d);
                    ++asks;
                    asked << QStringLiteral("%1 s %2%3:%4").arg(t.elapsed() / 1000).arg(g == &fast ? QStringLiteral("F") : QStringLiteral("S"))
                                 .arg(g->indexOf(d)).arg(r);
                }
            }
            qint64 all = 0;
            for (Down *d : slowOnes) all += d->got();
            for (Down *d : fast) all += d->got();
            const qint64 ms = t.elapsed();
            if (reachedMs < 0 && double(all - lastAll) / qMax<qint64>(1, ms - lastMs) * 1000 >= 0.9 * 300 * 1024) reachedMs = ms;
            lastAll = all;
            lastMs = ms;
            if (ms / 60000 != (ms - 1000) / 60000) {
                QStringList e;
                for (int i = 0; i < slowOnes.size(); ++i) e << QString::number(double(slowOnes[i]->got() - prev[i]) / 1024 / 60, 'f', 1);
                for (int i = 0; i < fast.size(); ++i) e << QString::number(double(fast[i]->got() - prev[slowOnes.size() + i]) / 1024 / 60, 'f', 1);
                perMinute << QStringLiteral("min %1: %2").arg(ms / 60000).arg(e.join(QLatin1Char(' ')));
                prev.clear();
                for (Down *d : slowOnes) prev << d->got();
                for (Down *d : fast) prev << d->got();
            }
        }
        qInfo("REVED2 reporterReal: the total reached 90 %% of 300 KiB/s %lld s after the fast clients queued; KiB/s per minute (slow 1 2 3 5, then the 3 fast) %s; "
              "slow lines %d | %s | asked again %d: %s",
              reachedMs < 0 ? -1 : reachedMs / 1000, qPrintable(perMinute.join(QStringLiteral(" / "))), slowLines(*side), qPrintable(slowText(*side)),
              asks, qPrintable(asked.join(QStringLiteral(", "))));
        QVERIFY2(reachedMs >= 0 && reachedMs <= 7 * 60000, "the total did not reach 90 % of the limit within 7 minutes");
    }

    // ------------------------------------------------------------ [ed2kslots-617] r3
    // The rules' shared helpers: what may be in flight (half a second of the share, or of what was taken in the last
    // second, at least 32 KiB), a gap of the clock (over 10 s between samples, or back), what was taken in the last second
    // (nothing known after a gap)
    void inFlightRule()
    {
        QCOMPARE(mx::inFlightAllowance(0, 0), mx::kStallInFlight);
        QCOMPARE(mx::inFlightAllowance(40 * 1024, 0), mx::kStallInFlight);
        QCOMPARE(mx::inFlightAllowance(300 * 1024, 0), qint64(150 * 1024));
        QCOMPARE(mx::inFlightAllowance(0, 1024 * 1024), qint64(512 * 1024));
        QCOMPARE(mx::inFlightAllowance(300 * 1024, 1024 * 1024), qint64(512 * 1024));
        QVERIFY(!mx::sampleGap(-1, 50000));
        QVERIFY(!mx::sampleGap(1000, 11000));
        QVERIFY(mx::sampleGap(1000, 11001));
        QVERIFY(mx::sampleGap(5000, 4000));
        mx::TakenRate r;
        QCOMPARE(r.sample(1000, 0), qint64(0));
        QCOMPARE(r.sample(2000, 30 * 1024), qint64(30 * 1024));
        QCOMPARE(r.sample(2000, 90 * 1024), qint64(30 * 1024));   // the same moment: the figure stays
        QCOMPARE(r.sample(40000, 600 * 1024), qint64(0));          // after a gap: not known
        QCOMPARE(r.sample(41000, 610 * 1024), qint64(10 * 1024));
    }

    // The program stands still for 32 s (as a computer that slept, where the monotonic clock counts the sleep, or a frozen
    // program: the first tick after it comes 32 s after the last one; the downloaders of the test stand still too, nothing
    // is taken). Windows of 20 s (slow) and 30 s (stall): neither rule may give a slot back for the time it stood still,
    // on any network; both windows start again and still find a downloader that really takes too little after it: A
    // reads 5 KiB/s (the slow rule, a window after the stop; over 60 KiB in a stall window), B reads 20 KiB/s and stops
    // reading about 5 to 8 s after it (the stall rule or the slow rule, whichever comes first, a window after that; slow,
    // its buffers stay small). Two downloads wait, two more from the end of the stop. eD2k: the time its uploads booked to
    // what their data waited for leaves the 32 s out
    void clockFreeze_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addRow("eD2k") << int(Ed2k);
        QTest::addRow("Gnutella") << int(Gnut);
        QTest::addRow("Soulseek") << int(Slsk);
        QTest::addRow("OctoMX network") << int(Ovl);
    }
    void clockFreeze()
    {
        QFETCH(int, kind);
        const SlowTimesForRows times(20000, 6000, 30000, 120000);
        ed2kUploadTimes(45000, 90000, 30000, 600000);
        auto restore = qScopeGuard([] { ed2kUploadTimes(-1, -1, -1, -1); });
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        std::unique_ptr<Side> side = make(Kind(kind));
        side->stallTimes(30000, 600000);
        QVERIFY(side->start(&lim, root.path(), 2));
        DownOpts slowOne, stopper;
        slowOne.slowBps = 5 * 1024;
        stopper.slowBps = 20 * 1024;
        stopper.stopReadAfterMs = 45000;   // from its first data: about 5 to 8 s after the program stood still
        Down *a = side->add(slowOne), *b = side->add(stopper);
        QVERIFY(a && b);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0 && b->got() > 0; }, 45000));
        QVERIFY(side->add(DownOpts{}) && side->add(DownOpts{}));
        QTest::qWait(3000);
        auto lines = [&] { return slowLines(*side) + stallLines(*side); };
        const int before = lines();
        // eD2k: what A's and B's connections booked, before it stood still and 4 s after (both hold their slots then)
        const qint64 bookedA0 = kind == int(Ed2k) ? ed2kBookedMs(side.get(), a) : -1, bookedB0 = kind == int(Ed2k) ? ed2kBookedMs(side.get(), b) : -1;
        QElapsedTimer wall;
        wall.start();
        QThread::msleep(32000);   // the program stands still
        QElapsedTimer after;
        after.start();
        // two more queued (eD2k's queued clients lost their connections while it stood still: none of those could start)
        QVERIFY(side->add(DownOpts{}) && side->add(DownOpts{}));
        QList<qint64> at;
        qint64 bookedA = -1, bookedB = -1, bookedWall = -1;
        while (after.elapsed() < 80000 && lines() - before < 2) {
            QTest::qWait(200);
            while (at.size() < lines() - before) at << after.elapsed();
            if (kind == int(Ed2k) && bookedWall < 0 && after.elapsed() >= 4000) {
                bookedWall = wall.elapsed();
                bookedA = ed2kBookedMs(side.get(), a) - bookedA0;
                bookedB = ed2kBookedMs(side.get(), b) - bookedB0;
            }
        }
        QString booked;
        bool bookedGap = false;
        if (kind == int(Ed2k)) {
            booked = QStringLiteral("; eD2k booked %1 and %2 s of the %3 s").arg(double(bookedA) / 1000, 0, 'f', 1).arg(double(bookedB) / 1000, 0, 'f', 1)
                         .arg(double(bookedWall) / 1000, 0, 'f', 1);
            bookedGap = bookedA0 < 0 || bookedB0 < 0 || bookedA > bookedWall - 25000 || bookedB > bookedWall - 25000;
        }
        QStringList times_;
        for (qint64 x : std::as_const(at)) times_ << QString::number(double(x) / 1000, 'f', 1);
        const QString text = QStringLiteral("%1: the program stood still 32 s (windows 20 and 30 s): lines after it at [%2] s, slow lines %3, stall lines %4%5 | %6")
                                 .arg(QString::fromLatin1(side->name())).arg(times_.join(QStringLiteral(", "))).arg(slowLines(*side))
                                 .arg(stallLines(*side)).arg(booked).arg(slowText(*side));
        qInfo("FREEZE %s", qPrintable(text));
        QStringList bad;
        if (before != 0) bad << QStringLiteral("a slot went before the program stood still");
        if (!at.isEmpty() && at.first() < 18000) bad << QStringLiteral("a slot went for the time the program stood still");
        // [upwin-617] where the system tells nothing of what waits in it (mx::systemTellsNothing) eD2k counts A's requests
        // (Ed2kConnection::systemUnsent): A asks once a block (180 KiB) is in, every 36 s at 5 KiB/s, longer than the stall
        // window here (30 s): the stall rule may find it first (for real a minute: a client under 3 KiB/s)
        const bool eitherRule = kind == int(Ed2k) && mx::systemTellsNothing();
        if (slowLines(*side) < 1 && !eitherRule) bad << QStringLiteral("the slow rule did not find the slow downloader after it");
        if (lines() - before < 2) bad << QStringLiteral("the stopped downloader kept its slot after it");
        if (bookedGap) bad << QStringLiteral("eD2k booked the time the program stood still");
        QVERIFY2(bad.isEmpty(), qPrintable(bad.join(QStringLiteral("; ")) + QStringLiteral(" | ") + text));
    }

    // (A1) the limit, not the client: the limiter holds an eD2k upload back at 4 KiB/s (as while it pays back a debt),
    // under a tenth of its even part (150 of 300 KiB/s), while its client would take all. Its data waits for the limit,
    // not for the socket: it keeps its slot (a client waits; window 20 s)
    void slowLimitHeld()
    {
        const SlowTimesForRows times;
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 300 * 1024);
        lim.clock.start();
        lim.holdBps = 4096;
        std::unique_ptr<Side> side = make(Ed2k);
        QVERIFY(side->start(&lim, root.path(), 2));
        Down *a = side->add(DownOpts{});
        QVERIFY(a);
        QVERIFY(QTest::qWaitFor([&] { return a->got() > 0; }, 30000));
        Down *b = side->add(DownOpts{});
        QVERIFY(b);
        QVERIFY(QTest::qWaitFor([&] { return b->got() > 0; }, 30000));
        QVERIFY(side->add(DownOpts{}));
        const qint64 a0 = a->got(), b0 = b->got();
        QTest::qWait(35000);
        const double aKbs = double(a->got() - a0) / 1024 / 35, bKbs = double(b->got() - b0) / 1024 / 35;
        const QString text = QStringLiteral("the limiter holds A at 4 KiB/s (its even part 150): A %1 KiB/s, B %2 KiB/s, slow lines %3, stall lines %4 | %5")
                                 .arg(aKbs, 0, 'f', 1).arg(bKbs, 0, 'f', 1).arg(slowLines(*side)).arg(stallLines(*side)).arg(slowText(*side));
        qInfo("SLOW %s", qPrintable(text));
        QVERIFY2(aKbs > 1.5 && aKbs < 10, qPrintable(QStringLiteral("A was not held at about 4 KiB/s | ") + text));
        QVERIFY2(slowLines(*side) == 0 && stallLines(*side) == 0, qPrintable(QStringLiteral("the limit's hold was read as a slow client | ") + text));
    }

    // (L3) netemHealthyBooking for Gnutella, Soulseek and the OctoMX network: two downloads that take all they get, over
    // a round trip of 200 ms, under 600 KiB/s (300 KiB/s each: about 60 KiB in flight, unacknowledged; one connection
    // on this line carries about 900 KiB/s, netemThroughput: above it the data does wait for the link). Their data waits
    // for the limit, not the link: the rule books (almost) none of their time to the link (with the fixed 32 KiB: all)
    void netemHealthyLink_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addRow("Gnutella") << int(Gnut);
        QTest::addRow("Soulseek") << int(Slsk);
        QTest::addRow("OctoMX network") << int(Ovl);
    }
    void netemHealthyLink()
    {
        if (!qEnvironmentVariableIsSet("MX_UPLIMIT_NETEM")) QSKIP("MX_UPLIMIT_NETEM");
        QFETCH(int, kind);
        QTemporaryDir root(QDir::currentPath() + QStringLiteral("/uplimit-XXXXXX"));
        Lim lim;
        QTimer tick;
        connect(&tick, &QTimer::timeout, &lim, &mx::CoreRateLimiter::tick);
        tick.start(1000);
        lim.setLimits(0, 600 * 1024);
        std::unique_ptr<Side> side = make(Kind(kind));
        side->stallTimes(600000, 600000);   // Gnutella: a file each
        QVERIFY(side->start(&lim, root.path(), 4));
        Down *d1 = side->add(DownOpts{}), *d2 = side->add(DownOpts{});
        QVERIFY(d1 && d2);
        QVERIFY(QTest::qWaitFor([&] { return d1->got() > 0 && d2->got() > 0; }, 45000));
        QTest::qWait(3000);
        const QList<std::pair<qint64, qint64>> b0 = side->linkBooking();
        const qint64 g0 = d1->got() + d2->got();
        QTest::qWait(10000);
        const QList<std::pair<qint64, qint64>> b1 = side->linkBooking();
        const double kbs = double(d1->got() + d2->got() - g0) / 1024 / 10;
        QStringList each;
        int most = 0;
        const bool paired = b0.size() == b1.size();
        for (qsizetype i = 0; i < b1.size(); ++i) {
            const qint64 sampled = b1[i].first - (paired ? b0[i].first : 0), link = b1[i].second - (paired ? b0[i].second : 0);
            const int pct = sampled > 0 ? int(link * 100 / sampled) : 0;
            each << QStringLiteral("%1 % of %2 s").arg(pct).arg(sampled / 1000);
            most = qMax(most, pct);
        }
        const QString text = QStringLiteral("%1, round trip 200 ms, 600 KiB/s, 2 uploads: %2 KiB/s in all; booked to the link: %3")
                                 .arg(QString::fromLatin1(side->name())).arg(kbs, 0, 'f', 0).arg(each.join(QStringLiteral(", ")));
        qInfo("NETEM %s", qPrintable(text));
        QVERIFY2(b1.size() == 2, qPrintable(QStringLiteral("not two uploads | ") + text));
        QVERIFY2(kbs > 0.8 * 600, qPrintable(QStringLiteral("the uploads did not take the limit | ") + text));
        QVERIFY2(most <= 25, qPrintable(QStringLiteral("a healthy upload booked to the link | ") + text));
    }
};

QTEST_MAIN(TstUplimit)
#include "tst_uplimit.moc"
