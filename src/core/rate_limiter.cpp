// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/rate_limiter.h"

#include "core/log.h"
#include "mx/settings_keys.h"

#include <QtCore/QVarLengthArray>
#include <QtNetwork/QHostAddress>

#include <algorithm>
#include <cmath>
#include <utility>

namespace mx {

CoreRateLimiter::CoreRateLimiter(Settings *settings, QObject *parent)
    : QObject(parent)
    , m_settings(settings)
{
    m_clock.start();
    m_buckets[1].up = true;   // [limit-617] r2
    for (auto &a : m_totals) a = 0;
    for (auto &a : m_payload) a = 0;
    for (auto &a : m_lastSecond) a = 0;
    for (auto &a : m_exempt) a = 0;
    m_lastTick.fill(0);
    if (m_settings) {
        bwlimit::installOverrideRule(m_settings);   // normal limits changed during a schedule window win
        connect(m_settings, &Settings::changed, this, [this](const QString &key, const QVariant &) {
            if (key.startsWith(QLatin1String("bandwidth/"))) reloadFromSettings();
        });
        m_scheduleTimer.setSingleShot(true);
        connect(&m_scheduleTimer, &QTimer::timeout, this, &CoreRateLimiter::reloadFromSettings);
        reloadFromSettings();
    }
}

bool CoreRateLimiter::scheduleActive(const QTime &now, int dayOfWeek, const QString &start, const QString &end, int daysMask)
{
    return bwlimit::windowActive(now, dayOfWeek, start, end, daysMask);
}

void CoreRateLimiter::reloadFromSettings()
{
    if (!m_settings) return;
    const QDateTime now = QDateTime::currentDateTime();
    const bwlimit::InForce f = bwlimit::inForce(m_settings, now);
    m_limitLan = m_settings->b(keys::bandwidth::LimitLan);
    {
        QMutexLocker l(&m_mutex);
        m_inForce = f;
    }
    setLimits(int(qMin<qint64>(qint64(f.downKBs) * 1024, INT_MAX)), int(qMin<qint64>(qint64(f.upKBs) * 1024, INT_MAX)));
    scheduleNextReload(f);
}

void CoreRateLimiter::scheduleNextReload(const bwlimit::InForce &f)
{
    // at the next schedule boundary (window start / end, end of an override), at least every 30 s
    // (clock changes, sleep / resume)
    qint64 ms = 30 * 1000;
    if (f.scheduleEnabled && f.until.isValid())
        ms = qBound<qint64>(200, QDateTime::currentDateTime().msecsTo(f.until) + 200, ms);
    m_scheduleTimer.start(int(ms));
}

bwlimit::InForce CoreRateLimiter::inForce() const
{
    QMutexLocker l(&m_mutex);
    return m_inForce;
}

void CoreRateLimiter::setLimits(int downBps, int upBps)
{
    bool changed = false;
    {
        QMutexLocker l(&m_mutex);
        const qint64 rates[2] = {qMax(0, downBps), qMax(0, upBps)};
        const qint64 now = m_clock.nsecsElapsed();
        for (int i = 0; i < 2; ++i) {
            Bucket &b = m_buckets[i];
            if (b.rate != rates[i]) {
                b.rate = rates[i];
                b.tokens = qBound(0.0, b.tokens, b.capacity());   // a debt of the old limit is forgiven
                b.lastNs = now;
                b.granted = 0;
                b.btBudget = double(rates[i]);
                b.btPeak = b.btBudget;
                b.btPeakNs = now;
                b.btReserved = 0;
                b.btOwed = 0;   // [limit-617]
                b.btActualSlice = 0;
                b.btActualRate = 0;
                b.btTrim = 1.0;
                b.btBlockNs = -1;   // [limit-616] r2b a new limit: no turn, no carry of the old one
                b.btBlockCarry = 0;
                b.btAllow = 0;
                b.btAllowNs = now;
                b.sliceNs = now;
                for (auto &f : b.flows) f.clear();   // [limit-616]
                for (NetState &n : b.nets) {   // [bw-2] shares start again from the new limit
                    n.share = 0;
                    n.tokens = 0;
                    n.tokensNs = now;
                }
                changed = true;
            }
        }
    }
    if (changed) emit limitsChanged(downBps, upBps);
}

void CoreRateLimiter::refill(Bucket &b, qint64 nowNs)
{
    // [bw-2] libtorrent's bytes are reported up to 100 ms after they moved: what it is expected to
    // move is reserved as time goes by (at its measured rate, at most its budget), so the others do
    // not take the same tokens in between; its reports are set against the reservation
    const double dt = double(nowNs - b.lastNs) / 1e9;
    // [limit-617] while it owes: its whole budget, so that what it does not move pays its debt (slice())
    // [limit-617] r3 tried: for 500 ms after a cut of its budget, its rate up to the budget of before (btPeak), so that
    // newcomers get their parts only as libtorrent really comes down. Measured on the start-up rows at 480 KiB/s (3 runs
    // each, worst 1 s received 1.29 to 1.47 of the limit against 1.37 to 1.48 without; 2 s 1.18 to 1.29 against 1.25 to
    // 1.31): no row tells the two apart, so it is not kept. The start-up excess is libtorrent's own (its peers start
    // above its budget), and it is its debt. [limit-617] r4 the review measured the worst second of the start at 1.34
    // to 1.58 times the limit at 480 KiB/s with 8 peers (1.32 to 1.53 at 100 KiB/s; 1.11 with the eD2k upload first);
    // what it moved beyond its part is then paid back as its debt (budgetBps())
    const double reserve = (b.btOwed > 0 ? b.btBudget : qMin(b.nets[int(Net::BitTorrent)].rate, b.btBudget)) * dt;
    b.btReserved += reserve;
    b.tokens = qMin(b.capacity(), b.tokens + double(b.rate) * dt - reserve);
    b.lastNs = nowNs;
}

// [bw-2] Every kSliceMs: the rate of every network (granted + charged bytes, exponential average of
// about half a second), who wants more ("hungry"), and a max-min fair share of the limit for each.
void CoreRateLimiter::slice(Bucket &b, qint64 nowNs) const
{
    const qint64 dt = nowNs - b.sliceNs;
    if (b.rate <= 0 || dt < qint64(kSliceMs) * 1000000) return;
    b.sliceNs = nowNs;
    const double secs = double(dt) / 1e9;
    const double alpha = qMin(1.0, secs / 0.5);
    const double limit = double(b.rate);
    const int bt = int(Net::BitTorrent);
    constexpr double kInf = 1e18;
    constexpr qint64 kBtHoldNs = 3000 * qint64(1000000);   // [limit-616] r2b
    // [limit-617] libtorrent's uploads ENDED: a second of reports (one every 100 ms) of no peer with a request. The 3 s
    // holds below (its parts, its "wants more") end then: they are for a moment between two blocks, and 3 s of a part
    // nobody used is what the others lost after its last upload (128 KiB/s: they got 2/3 of the limit for 3 s). Not
    // sooner: on a loaded machine its peers did not ask for 300 ms now and then (they read late, the next requests came
    // late), and its budget fell to a tenth for a second (8 peers at 480 KiB/s). No report at all is no end: its
    // reports came a second late on a loaded machine. [limit-617] r2 the holds do not run out while its reports are late
    // (below); reportEnd() ends them at once (endBt())
    constexpr int kBtEndReports = 10;
    // [limit-617] its reports LATE (none for 150 ms, they come every 100 ms; up to a second): its rate is held, not
    // read as zero, and its whole reservation is kept for them (see keep below). Read as zero, its budget and its
    // reservation fell, the others took the limit (an eD2k upload 450 KiB/s in a second, its share 53); and with its
    // reservation cut to 0.3 s, a lump of 0.8 s that came after was the bucket's debt (193 KiB): the eD2k upload then
    // had nothing for 2 s. On a loaded machine they came up to a second late now and then
    // [limit-617] r2 with no time cap: a cap of 1 s failed on a loaded machine whenever its reports stopped for longer
    // (half of the runs of 2 torrents x 4 peers + 1 eD2k at 480 KiB/s): the hold ended, its reservation went back, the
    // eD2k upload took 2.5 to 8 times its part (300 KiB/s), then libtorrent's lump of the same seconds put the bucket
    // in debt and the eD2k upload had nothing for 1 to 4 s. libtorrent goes on moving what it was handed while its
    // reports are late, so its last report holds until the next one, or until reportEnd() (the plugin stopped, set its
    // rates by hand, went away). Uploads only (downloads have no reports of flows). With no report for m_btLostNs (its
    // worker hangs for good) the reports count as ended, logged once
    constexpr qint64 kBtLateNs = 150 * qint64(1000000);
    const qint64 btSilentNs = nowNs - b.nets[bt].reportedNs;
    if (b.up && !b.btGone && btSilentNs > m_btLostNs) {
        endBt(b);
        b.btLost = true;   // [limit-617] r3 a lump that still comes (a worker that was only slow) is its own debt
        // [limit-617] r4 meanwhile libtorrent's own threads go on sending what it was last handed (its worker hangs, not
        // libtorrent): with its part free, about 1.9 times the limit (a hang of 60 s at 480 KiB/s, 8 peers beside one
        // eD2k upload: 19,613 KiB beyond the limit, never paid back; 12 s: 38 KiB, paid back). The plugin holds
        // libtorrent's upload at a twentieth of the limit then, without its worker (BtPlugin::pollRates())
        if (!std::exchange(b.btLostLogged, true))
            qCWarning(lcNet).noquote() << QStringLiteral("BitTorrent sent no report to the upload limit for %1 s and did not end its reports: "
                                                         "its part of the limit is free again")
                                              .arg(QString::number(btSilentNs / 1000000000));
    }
    const bool btLate = b.up && !b.btGone && btSilentNs > kBtLateNs;
    if (btLate) {   // [limit-617] r2 held as of its last report: its "wants more" and its parts do not run out meanwhile
        b.nets[bt].wantNs += dt;
        b.nets[bt].heldNs += dt;
        b.btHungryNs += dt;
    }
    bool btEnded = false;
    // demands: a hungry network wants everything, a satisfied one what it uses plus a margin (so it
    // can grow, and so it notices when it gets less than it could use)
    double demand[kNets];
    bool hungry[kNets];
    for (int i = 0; i < kNets; ++i) {
        NetState &n = b.nets[i];
        if (i == bt && n.slice == 0 && btLate) {
            n.lateSecs += secs;   // [limit-617] late
        } else {
            const double s = secs + std::exchange(n.lateSecs, 0.0);
            n.rate += qMin(1.0, s / 0.5) * (double(n.slice) / s - n.rate);
        }
        n.slice = 0;
        hungry[i] = nowNs - n.wantNs < qint64(kHungryMs) * 1000000;
        if (i == bt) {
            hungry[i] = hungry[i] || (n.rate >= 0.85 * b.btBudget && n.rate > 1024);
            btEnded = n.zeroReports >= kBtEndReports;   // [limit-617] r2 also after reportEnd() (endBt())
            if (btEnded) n.heldNs = b.btHungryNs = -(qint64(1) << 60);   // [limit-617]
            // [limit-616] r2b handed whole blocks for 2 s turns (handedBt), its half-second rate swings by a block: one
            // block a second at a budget of 16 KiB/s reads 0 and 32 KiB/s in turn. It stays hungry for a turn and a half
            if (hungry[i]) b.btHungryNs = nowNs;
            else if (!btEnded && b.btBlockNs >= 0 && nowNs - b.btHungryNs < kBtHoldNs) hungry[i] = true;
        }
        n.active = hungry[i] || n.rate > 512;
        demand[i] = !n.active ? 0 : hungry[i] ? kInf : n.rate * 1.2 + qMax(1024.0, limit * 0.02);
    }
    // [limit-616] the parts are for flows, not networks: every upload a plugin names in acquireFlow() is one (libtorrent's
    // peers that take data, as it reports them, while it wants more); traffic of a network without flows is one flow
    struct Entry {
        int net;
        double demand;
        bool hungry;
        Flow *flow;
    };
    QVarLengthArray<Entry, 64> entries;
    const double flowMargin = qMax(512.0, limit * 0.01);
    constexpr qint64 kFlowKeepNs = 2000 * qint64(1000000);
    // [ed2kslots-617] r2 evenPart: the uploads, libtorrent's peers (a network's own traffic is none). An upload is one
    // that asked for its turn within kMemberNs, not only within kFlowKeepNs: one whose downloader takes little asks
    // only when the system lets it write again (half its send buffer taken: 30 s at 1.5 KiB/s), and counted only
    // while it asked lately the others' even part was the whole limit most of the time
    constexpr qint64 kMemberNs = 60000 * qint64(1000000);
    int uploads = 0;
    for (int i = 0; i < kNets; ++i) {
        NetState &n = b.nets[i];
        auto &fl = b.flows[i];
        double keyedRate = 0;
        int flowsHungry = 0;
        for (auto it = fl.begin(); it != fl.end();)   // first the gone ones (an erase moves the others in the hash)
            it = nowNs - it->seenNs > kFlowKeepNs ? fl.erase(it) : std::next(it);
        for (auto it = fl.begin(); it != fl.end();) {
            Flow &f = *it;
            f.rate += alpha * (double(f.slice) / secs - f.rate);
            f.slice = 0;
            keyedRate += f.rate;
            if (nowNs - f.wantNs < qint64(kHungryMs) * 1000000) {
                ++flowsHungry;
                entries.push_back({i, kInf, true, &f});
            } else if (f.rate > 256) {
                entries.push_back({i, f.rate * 1.2 + flowMargin, false, &f});
            }
            f.share = 0;
            ++it;
        }
        if (fl.isEmpty()) {
            // [limit-616] r2b libtorrent's uploads stay that many parts for kBtHoldNs after it last wanted more with two
            // or more: one moment below 85 % of its budget (or one peer without a request at that moment) made it ONE
            // entry, capped at an equal part beside the others (2 peers beside 1 upload: 150 of 300 KiB/s, not 200).
            // While it wants more each part wants everything; else each wants its part of what it moves plus the
            // margin, so what it does not use goes to the others at once, as before
            if (i == bt && hungry[i] && nowNs - n.reportedNs < kFlowKeepNs && n.reportedFlows > 1) {
                n.heldFlows = n.reportedFlows;
                n.heldNs = nowNs;
            }
            const int parts = i == bt && n.active && !btEnded && nowNs - n.heldNs < kBtHoldNs ? n.heldFlows : 0;
            if (i == bt) uploads += parts > 1 ? parts : (n.active ? 1 : 0);
            if (parts > 1) {
                flowsHungry = hungry[i] ? parts : 0;
                for (int k = 0; k < parts; ++k) entries.push_back({i, hungry[i] ? kInf : demand[i] / parts, hungry[i], nullptr});
            } else if (n.active) {
                flowsHungry = hungry[i] ? 1 : 0;
                entries.push_back({i, demand[i], hungry[i], nullptr});   // [bw-2] the network as one
            }
        } else {
            uploads += int(fl.size());   // those that asked lately (and the others below)
            const double rest = qMax(0.0, n.rate - keyedRate);   // charged protocol bytes and the like
            if (hungry[i] && flowsHungry == 0) entries.push_back({i, kInf, true, nullptr});
            else if (rest > 512) entries.push_back({i, rest * 1.2 + 1024.0, false, nullptr});
        }
        n.hungryFlows = flowsHungry;
        if (!fl.isEmpty()) n.active = true;
        auto &mem = b.members[i];
        for (auto it = mem.begin(); it != mem.end();) {
            if (nowNs - it.value() > kMemberNs) {
                it = mem.erase(it);
                continue;
            }
            if (!fl.contains(it.key())) ++uploads;
            ++it;
        }
    }
    // water filling: the smallest demands first, each at most an equal part of what is left
    std::sort(entries.begin(), entries.end(), [](const Entry &x, const Entry &y) { return x.demand < y.demand; });
    double share[kNets] = {};
    double left = limit;
    qsizetype open = entries.size();
    int hungryEntries = 0;
    QVarLengthArray<double, 64> part(entries.size());
    for (qsizetype k = 0; k < entries.size(); ++k) {
        part[k] = qMin(entries[k].demand, left / double(open));
        left -= part[k];
        --open;
        if (entries[k].hungry) ++hungryEntries;
    }
    // what nobody claimed: to the hungry ones, or to all (they may grow into it)
    for (qsizetype k = 0; k < entries.size(); ++k) {
        if (left > 0 && (entries[k].hungry || hungryEntries == 0)) part[k] += left / double(hungryEntries ? hungryEntries : entries.size());
        share[entries[k].net] += part[k];
        if (entries[k].flow) entries[k].flow->share = part[k];
    }
    b.hungryFlows = hungryEntries;
    for (int i = 0; i < kNets; ++i) b.nets[i].share = share[i];
    b.evenPart = limit / double(qMax(1, uploads));
    // libtorrent: halfway to its share per slice. While it moves nothing: what the others leave, but
    // at least a newcomer's share (so a torrent that starts gets going at once; what it moves is
    // charged, so the others back off) and never below a twentieth of the limit
    double target = share[bt];
    if (!b.nets[bt].active) {
        int others = 0;
        double claimed = 0;
        for (int i = 0; i < kNets; ++i)
            if (i != bt && b.nets[i].active) {
                ++others;
                claimed += qMin(demand[i], limit);
            }
        target = qMax(limit - claimed, limit / (others + 1));
    }
    // [limit-617] uploads: and 4 KiB/s, but never more than a tenth of the limit: at 5 KiB/s with 3 more uploads 4 KiB/s
    // was three times their part (BitTorrent 3.8 KiB/s, each other 1.2), and what libtorrent moved beyond the bucket
    // went over the limit (152 %). [limit-617] r2 downloads as before (at least 4 KiB/s): not measured there
    const double floor = b.up ? qMax(limit * 0.05, qMin(4096.0, limit * 0.1)) : qMax(limit * 0.05, 4096.0);
    target = qMax(target, floor);
    // libtorrent moves a few percent more than its limit with a 100 ms tick (uploads: 103 to 104 %,
    // measured; 100 % with its default 500 ms tick): while it uses its whole budget and moves up to
    // 15 % more, it is handed a little less (at most 10 %), until what it moves matches its budget.
    // Far more than the budget is its unlimited LAN class or DHT: no correction then
    b.btActualRate += qMin(1.0, secs / 1.0) * (double(b.btActualSlice) / secs - b.btActualRate);
    b.btActualSlice = 0;
    if (hungry[bt] && b.btBudget > 0 && b.btActualRate < 1.15 * b.btBudget)
        b.btTrim = qBound(0.9, b.btTrim + 0.3 * secs * (1.0 - b.btActualRate / b.btBudget), 1.0);
    // a reservation libtorrent did not use (it moved less than its rate said) goes back after 300 ms. [limit-616] r2b
    // handed whole blocks for 2 s turns (handedBt) its peers' blocks come together, up to 2 s apart: a turn at its rate
    // is kept, so its blocks are paid from what was reserved for them, not from the others' tokens (2 torrents x 2
    // peers beside eD2k and Soulseek at 64 KiB/s: those two got 7.3 and 7.7 of 10.7 KiB/s, now 9.7 to 11.1)
    const double keep = qMin(b.nets[bt].rate, b.btBudget) * (b.btBlockNs >= 0 ? 2.0 : 0.3) + 4096.0;
    if (b.btReserved > keep && !btLate) {   // [limit-617] not while its reports are late
        // [limit-617] it pays what it owes first: out of its own reservation, not out of the others' part. [limit-617] r3
        // only from what it did not move: a small debt (9 to 12 KiB) of a libtorrent that moves its whole budget stays
        // about 10 s, harmless (its reservation of the whole budget while it owes is what it moves anyway)
        const double pay = qMin(b.btOwed, b.btReserved - keep);
        b.btOwed -= pay;
        b.tokens = qMin(b.capacity(), b.tokens + (b.btReserved - keep - pay));
        b.btReserved = keep;
    }
    const double step = 1.0 - std::pow(0.5, secs * 1000.0 / kSliceMs);   // halfway per 100 ms
    b.btBudget = qBound(b.up ? floor : qMin(limit, 4096.0), b.btBudget + step * (target - b.btBudget), limit);
    // libtorrent takes a new budget up a few hundred ms later (the plugin polls it every 200 ms,
    // libtorrent hands out quota every 100 ms): until then it may still move the higher one, and
    // that must be charged too, or the others would take the same bytes again
    if (b.btBudget >= b.btPeak || nowNs - b.btPeakNs > 500 * qint64(1000000)) {
        b.btPeak = b.btBudget;
        b.btPeakNs = nowNs;
    }
}

// [bw-2] the grant for one network: the shared bucket, and while another network is hungry, its own
// share bucket; the [eng-1] trickle while the shared bucket is empty
qint64 CoreRateLimiter::take(Bucket &b, int net, qint64 bytes, qint64 nowNs, quintptr flow)
{
    refill(b, nowNs);
    slice(b, nowNs);
    NetState &me = b.nets[net];
    const double cap = qMax(me.share * kSliceMs / 1000.0, 3000.0);
    me.tokens = qMin(cap, me.tokens + me.share * double(nowNs - me.tokensNs) / 1e9);
    me.tokensNs = nowNs;
    bool othersHungry = false;
    for (int i = 0; i < kNets && !othersHungry; ++i) {
        if (i == net) continue;
        const NetState &o = b.nets[i];
        othersHungry = nowNs - o.wantNs < qint64(kHungryMs) * 1000000;
        if (i == int(Net::BitTorrent)) othersHungry = othersHungry || (o.rate >= 0.85 * b.btBudget && o.rate > 1024);
    }
    double avail = b.tokens;
    if (othersHungry && me.share > 0) avail = qMin(avail, me.tokens);
    qint64 n = qBound<qint64>(0, qint64(avail), bytes);
    // [limit-616] while two flows or more want more, a flow takes no more than its part (its own small bucket): the
    // network's turns among its uploads are not left to decide who of them gets the network's share
    Flow *f = nullptr;
    if (flow) {
        f = &b.flows[net][flow];
        b.members[net].insert(flow, nowNs);   // [ed2kslots-617] r2 evenPart
        const double fcap = qMax(f->share * kSliceMs / 1000.0, 3000.0);
        f->tokens = qMin(fcap, f->tokens + f->share * double(nowNs - f->tokensNs) / 1e9);
        f->tokensNs = nowNs;
        if (b.hungryFlows > 1 && f->share > 0 && n > qint64(f->tokens)) n = qMax<qint64>(0, qint64(f->tokens));
    }
    if (n > 0) me.gotNs = nowNs;
    // [limit-616] only for a network that got nothing for a second: one that is served at its share took 1500 bytes
    // more every 250 ms whenever it asked at an empty moment (6 KB/s on top, from the others' part)
    // [limit-617] at most half the limit (1500 bytes every 250 ms is 6 KB/s: more than a limit of 5 KiB/s, whose bucket
    // was then always 2 s in debt, and what libtorrent moved was forgiven: 113 % of the limit; at 1 KiB/s 4.4 KiB went
    // out in the second after a change from 5). As before from 12 KB/s up. [limit-617] r2 uploads only (downloads as in
    // 6.16); without it tst_uplimit revManyFlows(30 Gnutella + 30 Soulseek at 5) is red: 4.4 KiB in the second after the
    // change to 1 KiB/s
    const qint64 trickleGapNs = b.up ? qMax(qint64(kTrickleMs) * 1000000, qint64(kTrickleBytes / (0.5 * double(b.rate)) * 1e9))
                                     : qint64(kTrickleMs) * 1000000;
    if (n == 0 && nowNs - me.gotNs >= 1000 * qint64(1000000) && nowNs - b.trickleNs >= trickleGapNs
        && b.tokens > -b.maxDebt()) {
        // [eng-1] nothing to give: a little anyway (protocol messages must not starve), as debt
        n = qMin<qint64>(bytes, kTrickleBytes);
        b.trickleNs = nowNs;
    }
    if (n < bytes) {
        b.denied += bytes - n;
        me.wantNs = nowNs;
    }
    if (f) {   // [limit-616]
        f->seenNs = nowNs;
        f->slice += n;
        f->tokens = qMax(-qMax(f->share * kSliceMs / 1000.0, 3000.0), f->tokens - double(n));
        if (n < bytes) f->wantNs = nowNs;
    }
    b.tokens -= double(n);
    me.tokens = qMax(-cap, me.tokens - double(n));
    me.slice += n;
    me.moved += n;   // [limit-616]
    b.granted = qMin(b.maxDebt(), b.granted + double(n));
    b.charged += n;
    return n;
}

void CoreRateLimiter::reportWaiting(Dir d, Net net, qint64 bytes)
{
    QMutexLocker l(&m_mutex);
    Bucket &b = m_buckets[d == Up ? 1 : 0];
    if (b.rate <= 0) return;
    // more waiting than a fifth of a second of its budget (at least one request of two blocks): it
    // is held back by its budget, not by its peers. [limit-616] one whole block (16 KiB) is enough: at a small
    // budget libtorrent queues one block at a time, and it was taken as not wanting more
    if (double(bytes) >= qMax(16384.0, b.btBudget * 0.2)) b.nets[qBound(0, int(net), kNets - 1)].wantNs = m_clock.nsecsElapsed();
}

qint64 CoreRateLimiter::acquire(Dir d, qint64 bytes)
{
    return acquireFor(d, Net::Unknown, bytes);
}

namespace {
thread_local quintptr t_flow = 0;   // [limit-616] the flow of the acquireFlow() running on this thread
}

// [limit-616] through acquireFor(), so that a class that wraps it (the tests count the asks) still sees every one
qint64 CoreRateLimiter::acquireFlow(Dir d, Net net, const void *flow, qint64 bytes)
{
    const quintptr outer = t_flow;
    t_flow = quintptr(flow);
    const qint64 n = acquireFor(d, net, bytes);
    t_flow = outer;
    return n;
}

void CoreRateLimiter::reportFlows(Dir d, Net net, int flows)
{
    QMutexLocker l(&m_mutex);
    NetState &n = m_buckets[d == Up ? 1 : 0].nets[qBound(0, int(net), kNets - 1)];
    n.reportedFlows = qMax(0, flows);
    n.reportedNs = m_clock.nsecsElapsed();
    n.zeroReports = flows > 0 ? 0 : qMin(n.zeroReports + 1, 1000);   // [limit-617]
    if (d == Up && net == Net::BitTorrent) {   // [limit-617] r2 its reports run (again)
        m_buckets[1].btGone = false;
        m_buckets[1].btLostLogged = false;   // [limit-617] r4 btLost is cleared by endBt() (it counts only while gone)
    }
}

// [limit-617] r2 BitTorrent's upload reports ended: nothing of it is held any more. Its rate, its parts and its "wants
// more" end now, its reservation goes back to the bucket and the shares are computed again at the next use, so the
// others get the whole limit at once. What it still owed is forgiven (it cannot pay it back any more; kept, its
// reservation of the whole budget while it owes would hold a part of the limit for nobody)
void CoreRateLimiter::endBt(Bucket &b)
{
    NetState &n = b.nets[int(Net::BitTorrent)];
    b.btGone = true;
    b.btLost = false;   // [limit-617] r3 the watchdog sets it after; r4 the only place it is cleared (a plugin's end after a watchdog forgives)
    n.rate = 0;
    n.lateSecs = 0;
    n.reportedFlows = 0;
    n.zeroReports = 1000;   // as after a second of reports of no peer with a request: the 3 s holds end (slice())
    n.wantNs = n.heldNs = b.btHungryNs = -(qint64(1) << 60);
    b.tokens = qMin(b.capacity(), b.tokens + b.btReserved);
    b.btReserved = 0;
    b.btOwed = 0;
    b.btBlockNs = -1;
    b.btBlockCarry = 0;
}

void CoreRateLimiter::reportEnd(Dir d, Net net)
{
    if (d != Up || net != Net::BitTorrent) return;   // only BitTorrent's uploads are held for its reports
    QMutexLocker l(&m_mutex);
    Bucket &b = m_buckets[1];
    if (b.btGone) return;
    const qint64 now = m_clock.nsecsElapsed();
    refill(b, now);
    endBt(b);
    b.sliceNs = now - qint64(kSliceMs) * 1000000;   // the shares again at the next use
}

double CoreRateLimiter::btOwed() const
{
    QMutexLocker l(&m_mutex);
    return m_buckets[1].btOwed;
}

int CoreRateLimiter::wantingFlows(Dir d, Net except) const
{
    QMutexLocker l(&m_mutex);
    const Bucket &b = m_buckets[d == Up ? 1 : 0];
    if (b.rate <= 0) return 0;
    int n = 0;
    for (int i = 0; i < kNets; ++i)
        if (i != int(except)) n += b.nets[i].hungryFlows;
    return n;
}

int CoreRateLimiter::flowShareBps(Dir d, Net net, const void *flow) const
{
    QMutexLocker l(&m_mutex);
    const Bucket &b = m_buckets[d == Up ? 1 : 0];
    if (b.rate <= 0) return 0;
    const auto &fl = b.flows[qBound(0, int(net), kNets - 1)];
    const auto it = fl.constFind(quintptr(flow));
    return it == fl.cend() ? 0 : int(it->share);
}

int CoreRateLimiter::evenPartBps(Dir d) const
{
    QMutexLocker l(&m_mutex);
    const Bucket &b = m_buckets[d == Up ? 1 : 0];
    return b.rate <= 0 ? 0 : int(b.evenPart);
}

int CoreRateLimiter::flowCount(Dir d, Net net)
{
    QMutexLocker l(&m_mutex);
    Bucket &b = m_buckets[d == Up ? 1 : 0];
    if (b.rate <= 0) return 0;
    slice(b, m_clock.nsecsElapsed());
    return b.nets[qBound(0, int(net), kNets - 1)].hungryFlows;
}

qint64 CoreRateLimiter::acquireFor(Dir d, Net net, qint64 bytes)
{
    const quintptr flow = std::exchange(t_flow, 0);   // [limit-616] set by acquireFlow()
    if (bytes <= 0) return 0;
    QMutexLocker l(&m_mutex);
    Bucket &b = m_buckets[d == Up ? 1 : 0];
    if (b.rate <= 0) return bytes;
    return take(b, qBound(0, int(net), kNets - 1), bytes, m_clock.nsecsElapsed(), flow);
}

void CoreRateLimiter::addTotals(Dir d, Net net, qint64 wireBytes, qint64 payloadBytes)
{
    const int i = (d == Up ? kNets : 0) + qBound(0, int(net), kNets - 1);
    if (wireBytes > 0) m_totals[i] += wireBytes;
    if (payloadBytes > 0) m_payload[i] += payloadBytes;
}

void CoreRateLimiter::unaccount(Dir d, Net net, qint64 wireBytes, qint64 payloadBytes)
{
    // [ed2kslots-617] r2 never below 0
    const int i = (d == Up ? kNets : 0) + qBound(0, int(net), kNets - 1);
    auto takeOff = [](std::atomic<qint64> &a, qint64 n) {
        if (n <= 0) return;
        qint64 v = a.load();
        while (!a.compare_exchange_weak(v, qMax<qint64>(0, v - n))) {
        }
    };
    takeOff(m_totals[i], wireBytes);
    takeOff(m_payload[i], payloadBytes);
}

void CoreRateLimiter::account(Dir d, Net net, qint64 bytes)
{
    accountTraffic(d, net, bytes, 0);
}

void CoreRateLimiter::accountTraffic(Dir d, Net net, qint64 wireBytes, qint64 payloadBytes)
{
    // [bw-2] the limits are for file transfers: networks that only search and discover (Kad, the web
    // indexes, Rats) are counted for the graph, never charged (their plugins say so too)
    if (net == Net::Kad || net == Net::Web || net == Net::Rats) {
        accountExempt(d, net, wireBytes, payloadBytes);
        return;
    }
    addTotals(d, net, wireBytes, payloadBytes);
    if (wireBytes <= 0) return;
    QMutexLocker l(&m_mutex);
    Bucket &b = m_buckets[d == Up ? 1 : 0];
    if (b.rate <= 0) return;
    const qint64 now = m_clock.nsecsElapsed();
    const int ni = qBound(0, int(net), kNets - 1);
    double charge = 0;
    if (net == Net::BitTorrent) {
        // what libtorrent moved within the budget it was given (LAN peers in its local class and
        // DHT / tracker packets beyond that are not charged). Its counters arrive every 100 ms
        // ([bw-2], they came once a second): up to two seconds of budget may be charged at once,
        // at the budget's rate on average
        const double allowRate = qMax(d == Up ? handedBt(b, now) : b.btBudget, b.btPeak);   // [limit-616] r2 what it was handed
        const double cap = qMax(65536.0, 2.0 * allowRate);
        b.btAllow = qMin(cap, b.btAllow + allowRate * double(now - b.btAllowNs) / 1e9);
        b.btAllowNs = now;
        b.btActualSlice += wireBytes;
        b.btActualTotal += wireBytes;   // [limit-616]
        // [limit-617] r3 bytes beyond that (more than 2 s of what it was handed, in one report) are not charged at all,
        // not even as its debt. Left as it is: libtorrent stays within its own quota (what it was handed), so beyond it
        // are only its LAN class, DHT, and the report after a worker that hung for seconds (its bytes went out meanwhile:
        // charging them now would starve the others for as long, too late to keep the total)
        charge = qMin(double(wireBytes), b.btAllow);
        b.btAllow -= charge;
        b.btCharged += qint64(charge);
        b.nets[ni].slice += qint64(charge);   // [bw-2] its rate, for its share
        b.nets[ni].moved += qint64(charge);   // [limit-616]
        refill(b, now);
        const double used = qMin(b.btReserved, charge);   // [bw-2] already reserved
        b.btReserved -= used;
        b.charged += qint64(charge);
        double rest = charge - used;
        // [limit-617] r3 also after the watchdog ended its reports (btLost): its worker was slow, not gone, and libtorrent
        // moved its budget meanwhile; the plugin posts the bytes before the report that brings it back
        if (d == Up && rest > 0 && (!b.btGone || b.btLost)) {
            // [limit-617] what it moved beyond its reservation is ITS debt: it is handed less until it is paid
            // (budgetBps()), out of its own reservation (slice()). 8 peers that start move up to 1.5 x the limit for
            // seconds (libtorrent): as the shared bucket's debt (360 KiB at 480 KiB/s) an eD2k upload that came after had
            // 4 to 6 KiB/s for 5 s, its share 53. [limit-617] r2 ALL of it, up to 4 s of the limit (round 1: beside
            // others at most 0.3 s of the limit or what it had left in the last seconds; the rest was the bucket's debt
            // and the others paid for its late lumps: an eD2k upload with nothing for 1 to 4 s). Beyond 4 s of the
            // limit the bucket's, as before
            const double owe = qMin(rest, qMax(0.0, 2.0 * b.maxDebt() - b.btOwed));
            b.btOwed += owe;
            rest -= owe;
        }
        b.tokens -= rest;
        b.tokens = qMax(-b.maxDebt(), b.tokens);
        return;
    } else {
        const double use = qMin(b.granted, double(wireBytes));
        b.granted -= use;
        charge = double(wireBytes) - use;
        b.nets[ni].slice += qint64(charge);   // [bw-2] what it moved without asking (Kad, protocol)
        b.nets[ni].moved += qint64(charge);   // [limit-616]
    }
    if (charge <= 0) return;
    refill(b, now);
    b.tokens = qMax(-b.maxDebt(), b.tokens - charge);   // at most two seconds of debt
    b.charged += qint64(charge);
}

bool CoreRateLimiter::exempt(const QHostAddress &peer) const
{
    return !m_limitLan && !peer.isNull() && bwlimit::isLanAddress(peer);
}

void CoreRateLimiter::accountExempt(Dir d, Net net, qint64 wireBytes, qint64 payloadBytes)
{
    addTotals(d, net, wireBytes, payloadBytes);
    if (wireBytes > 0) m_exempt[d == Up ? 1 : 0] += wireBytes;
    // payload whose wire bytes are accounted elsewhere (the overlay: RatsNode meters the frames):
    // those wire bytes must not be charged either, so they get a grant
    const qint64 extra = payloadBytes - qMax<qint64>(0, wireBytes);
    if (extra <= 0) return;
    m_exempt[d == Up ? 1 : 0] += extra;
    QMutexLocker l(&m_mutex);
    Bucket &b = m_buckets[d == Up ? 1 : 0];
    if (b.rate > 0) b.granted = qMin(b.maxDebt(), b.granted + double(extra));
}

qint64 CoreRateLimiter::payloadTotal(Dir d) const
{
    qint64 t = 0;
    const int base = d == Up ? kNets : 0;
    for (int i = 0; i < kNets; ++i) t += m_payload[base + i];
    return t;
}

qint64 CoreRateLimiter::payloadTotal(Dir d, Net net) const
{
    return m_payload[(d == Up ? kNets : 0) + qBound(0, int(net), kNets - 1)];
}

qint64 CoreRateLimiter::chargedTotal(Dir d) const
{
    QMutexLocker l(&m_mutex);
    return m_buckets[d == Up ? 1 : 0].charged;
}

qint64 CoreRateLimiter::exemptTotal(Dir d) const
{
    return m_exempt[d == Up ? 1 : 0];
}

int CoreRateLimiter::limitBps(Dir d) const
{
    QMutexLocker l(&m_mutex);
    return int(m_buckets[d == Up ? 1 : 0].rate);
}

// [limit-616] r2 libtorrent moves whole 16 KiB blocks: at a small budget it moved 83 to 90 % of it (a peer's part of
// 10 to 16 KiB/s is one block a second). Below 8 blocks per 2 s its upload budget is handed in whole blocks for 2 s
// turns. r2b on average it is handed its budget and no more: a long-run carry adds up what each turn handed beyond the
// budget it was planned for; a turn hands the whole blocks that cover twice the budget less that carry (rounded up),
// and none (1 KiB/s, as 0 is "no limit" to libtorrent) while the carry is a whole 2 s of budget or more. A turn is
// planned again only when it ends or when the budget moved by more than a block per 2 s against the one it was
// planned for (r2 planned again whenever the budget was above what was handed, and never handed less than a block: the
// rounding up was never taken back). Only while a block per 2 s is at most an eighth of the limit's 2 s (a limit of
// 64 KiB/s and more): below, one block is too big a part of the limit (at 16 KiB/s half of it) to keep the limit over
// 2 s. [bw-2] in KiB steps otherwise (libtorrent is not re-set for every byte), never above the limit
double CoreRateLimiter::handedBt(Bucket &b, qint64 nowNs)
{
    constexpr double kBlock = 16384.0;
    constexpr qint64 kPeriodNs = 2000 * qint64(1000000);
    const double want = b.btBudget * b.btTrim;
    if (want >= 8 * kBlock / 2.0 || double(b.rate) < 8 * kBlock / 2.0) {
        b.btBlockNs = -1;
        b.btBlockCarry = 0;
        return qMin(double(b.rate), double(qRound(want / 1024.0)) * 1024.0);
    }
    if (b.btBlockNs < 0 || nowNs - b.btBlockNs >= kPeriodNs || std::abs(want - b.btPlanWant) > kBlock / 2.0) {
        if (b.btBlockNs >= 0)   // the turn that ends: what it handed beyond its budget, for as long as it ran
            b.btBlockCarry = qBound(-kBlock, b.btBlockCarry + (b.btHanded - b.btPlanWant) * double(nowNs - b.btBlockNs) / 1e9, 2 * kBlock);
        const double need = want * 2.0 - b.btBlockCarry;
        b.btHanded = need > 0 ? std::ceil(need / kBlock) * kBlock / 2.0 : 1024.0;
        b.btPlanWant = want;
        b.btBlockNs = nowNs;
    }
    return qMin(double(b.rate), b.btHanded);
}

int CoreRateLimiter::budgetBps(Dir d, Net net) const
{
    QMutexLocker l(&m_mutex);
    Bucket &b = m_buckets[d == Up ? 1 : 0];
    if (b.rate <= 0 || net != Net::BitTorrent) return int(b.rate);
    slice(b, m_clock.nsecsElapsed());
    // [limit-616] r2b whole blocks for uploads only (the download budget is not handed in blocks: untested there)
    // [limit-617] less what it owes (never 0: libtorrent takes 0 as no limit). [limit-617] r2 handed half of its debt a
    // second less, at most half of what it would be handed: the debt falls by half in about 1.4 s (86 % in 4 s,
    // libtorrent takes a lower limit up a few hundred ms later), and its peers keep at least half their part meanwhile
    if (d == Up) {
        const double h = handedBt(b, m_clock.nsecsElapsed());
        return int(qMax(1024.0, h - qMin(b.btOwed / 2, h / 2)));
    }
    return int(qMin<qint64>(b.rate, qint64(qRound(b.btBudget * b.btTrim / 1024.0)) * 1024));
}

int CoreRateLimiter::shareBps(Dir d, Net net)
{
    QMutexLocker l(&m_mutex);
    Bucket &b = m_buckets[d == Up ? 1 : 0];
    if (b.rate <= 0) return 0;
    slice(b, m_clock.nsecsElapsed());
    return int(b.nets[qBound(0, int(net), kNets - 1)].share);
}

qint64 CoreRateLimiter::total(Dir d) const
{
    qint64 t = 0;
    const int base = d == Up ? kNets : 0;
    for (int i = 0; i < kNets; ++i) t += m_totals[base + i];
    return t;
}

qint64 CoreRateLimiter::total(Dir d, Net net) const
{
    const int n = qBound(0, int(net), kNets - 1);
    return m_totals[(d == Up ? kNets : 0) + n];
}

void CoreRateLimiter::tick()
{
    for (int i = 0; i < 2 * kNets; ++i) {
        const qint64 now = m_totals[i];
        m_lastSecond[i] = now - m_lastTick[i];
        m_lastTick[i] = now;
    }
    // [bw-2] the shares are no longer set here once a second: see slice()
    QString line;
    {
        QMutexLocker l(&m_mutex);
        const qint64 now = m_clock.nsecsElapsed();
        for (Bucket &b : m_buckets) slice(b, now);
        if (++m_logTicks >= 10) {
            m_logTicks = 0;
            line = uploadLine(now);
        }
    }
    if (!line.isEmpty()) qCInfo(lcNet).noquote() << line;
}

// [limit-616] Every 10 s while an upload limit is set and two networks or more moved upload data through it: what each
// one moved, whether it wanted more, its share; BitTorrent's budget against what libtorrent sent; the bucket; what
// was refused. Numbers and network names only. Runs under the lock
QString CoreRateLimiter::uploadLine(qint64 nowNs)
{
    Bucket &b = m_buckets[1];
    const double secs = m_logNs > 0 ? double(nowNs - m_logNs) / 1e9 : 0;
    m_logNs = nowNs;
    std::array<qint64, kNets> moved{};
    std::array<int, kNets> flows{};
    int nets = 0, flowsOfOne = 0;
    for (int i = 0; i < kNets; ++i) {
        moved[i] = b.nets[i].moved - m_logMoved[i];
        m_logMoved[i] = b.nets[i].moved;
        // [limit-616] r2 its uploads: the flows it named, libtorrent's peers as it reported them
        flows[i] = int(b.flows[i].size());
        if (nowNs - b.nets[i].reportedNs < 2000 * qint64(1000000)) flows[i] = qMax(flows[i], b.nets[i].reportedFlows);
        if (secs > 0 && double(moved[i]) / secs >= 1024) {
            ++nets;
            flowsOfOne = flows[i];
        }
    }
    const qint64 denied = b.denied - m_logDenied, btSent = b.btActualTotal - m_logBtSent;
    m_logDenied = b.denied;
    m_logBtSent = b.btActualTotal;
    m_uploadNets = b.rate > 0 ? nets : 0;
    // [limit-616] r2 also one network with two uploads or more (eD2k alone: are its uploads even?)
    if (b.rate <= 0 || secs <= 0 || nets == 0 || (nets == 1 && flowsOfOne < 2)) return {};
    const int bt = int(Net::BitTorrent);
    QStringList each;
    for (int i = 0; i < kNets; ++i) {
        if (double(moved[i]) / secs < 1024) continue;
        const NetState &n = b.nets[i];
        bool hungry = nowNs - n.wantNs < qint64(kHungryMs) * 1000000;
        if (i == bt) hungry = hungry || (n.rate >= 0.85 * b.btBudget && n.rate > 1024);
        QString one = QStringLiteral("%1 %2 KiB/s, share %3, %4, %5 uploads, %6 wanting more")
                          .arg(netName(Net(i)), QString::number(qRound(double(moved[i]) / secs / 1024)), QString::number(qRound(n.share / 1024)),
                               hungry ? QStringLiteral("wants more") : QStringLiteral("satisfied"), QString::number(flows[i]),
                               QString::number(n.hungryFlows));
        if (i == bt)
            one += QStringLiteral(", budget %1 KiB/s, libtorrent sent %2 KiB/s")
                       .arg(QString::number(qRound(b.btBudget * b.btTrim / 1024)), QString::number(qRound(double(btSent) / secs / 1024)));
        each << one;
    }
    return QStringLiteral("upload limit %1 KiB/s over %2 s: %3; bucket %4 KiB, refused %5 KiB")
        .arg(QString::number(b.rate / 1024), QString::number(qRound(secs)), each.join(QStringLiteral("; ")), QString::number(qRound(b.tokens / 1024)),
             QString::number(denied / 1024));
}

int CoreRateLimiter::uploadNetworks() const
{
    QMutexLocker l(&m_mutex);
    return m_uploadNets;
}

} // namespace mx
