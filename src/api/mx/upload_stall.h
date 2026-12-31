// SPDX-License-Identifier: GPL-3.0-or-later
// [ed2kslots-617] r2 The rule that gives back the upload slot of a downloader that takes (almost) none of the data
// waiting for it, one rule for the networks that queue uploads (eD2k, Gnutella, Soulseek, the OctoMX network):
//
//   the downloader took under kStallBytes in kStallWindowMs while data waited for it (in our buffers or the
//   system's), the link held that data back at least half of that time (not the upload limit: an upload the limit
//   holds back is not the downloader's doing), and a queued download could have the slot (of the same network, or
//   with the shared slots of any network)
//
// It then goes to the back of the queue and gets no slot before its hold: kStallHoldMs, doubled for each further slot
// it lost so within kStallMemoryMs, up to kStallHoldMaxMs. Under kStallBytes a minute is under 1 KiB/s: the slowest
// real downloads move 2 to 5 KiB/s and keep their slots (what they do not take goes to the other uploads under the
// limit anyway). A minute is past a pause of a busy program and past TCP's own retries of a lost segment.
#pragma once

#include <QtCore/QList>
#include <QtCore/QString>
#include <QtCore/QtGlobal>

#ifdef MX_UNSENT_TEST_HOOKS
#include <functional>
#endif

class QAbstractSocket;

namespace mx {

inline constexpr qint64 kStallWindowMs = 60000;
inline constexpr qint64 kStallBytes = 60 * 1024;
inline constexpr qint64 kStallHoldMs = 90000;
inline constexpr qint64 kStallHoldMaxMs = 16 * 60 * 1000;
inline constexpr int kStallHoldDoublings = 4;   // 1.5, 3, 6, 12 and then 16 (not 24) minutes
inline constexpr qint64 kStallMemoryMs = 60 * 60 * 1000;
// data sent and still waiting for the downloader above this (unsent or not yet acknowledged): it has not got it yet,
// the link holds it back. Below it: in flight (75 KiB/s at a round trip of 200 ms is 15 KiB)
inline constexpr qint64 kStallInFlight = 32 * 1024;

// [ed2kslots-617] r3 what may wait for a downloader in flight while it takes all it gets (sent and not acknowledged,
// about its rate times the round trip): half a second of its part of the limit (`shareBps`: RateLimiter::flowShareBps,
// 0 with no limit) or of what it took in the last second (`takenBps`: TakenRate), at least kStallInFlight. Above it the
// data waits for the link (the downloader's doing). With the fixed 32 KiB a healthy upload at 300 KiB/s on a round trip
// of 200 to 600 ms (60 to 180 KiB unacknowledged) waited "for the link" all the time. One rule for every network
inline constexpr qint64 inFlightAllowance(qint64 shareBps, qint64 takenBps)
{
    const qint64 rate = shareBps > takenBps ? shareBps : takenBps;
    return rate / 2 > kStallInFlight ? rate / 2 : kStallInFlight;
}

// [ed2kslots-617] r3 The rules' clock jumped: two samples (asked once a second) more than kSampleGapMs apart, or the clock
// went back. The computer slept (where the monotonic clock counts sleep: QElapsedTimer is std::chrono::steady_clock, on
// Windows QueryPerformanceCounter, which counts it; the OctoMX network's clock is the wall clock), or the program stood
// still (stopped, frozen, a debugger, heavy swapping): nothing is known of that time, not a byte was offered or taken in
// it. It is booked to nothing and every window starts again at the sample after it (a downloader that really takes
// nothing is found a window later). Before, the whole gap counted as minutes of a downloader that took nothing: after a
// sleep of 90 s every upload with data waiting lost its slot at the first tick
inline constexpr qint64 kSampleGapMs = 10000;
inline constexpr bool sampleGap(qint64 lastMs, qint64 nowMs) { return lastMs >= 0 && (nowMs - lastMs > kSampleGapMs || nowMs < lastMs); }

// [ed2kslots-617] r3 what a downloader took in the last second (between two calls; after a gap nothing is known: 0 until
// the next call). A second call at the same moment keeps the figure
class TakenRate {
public:
    qint64 sample(qint64 nowMs, qint64 taken)
    {
        if (nowMs == m_lastMs) return m_bps;
        if (m_lastMs < 0 || sampleGap(m_lastMs, nowMs) || taken < m_taken) m_bps = 0;
        else m_bps = (taken - m_taken) * 1000 / (nowMs - m_lastMs);
        m_lastMs = nowMs;
        m_taken = taken;
        return m_bps;
    }
    qint64 bps() const { return m_bps; }

private:
    qint64 m_lastMs = -1, m_taken = 0, m_bps = 0;
};

// [stall-618] What a downloader took of one connection, as the rules read it (StallWatch, SlowWatch, TakenRate, eD2k's
// stalled()): the bytes `written` to it (handed to its socket) less those that still `wait` for it (in the socket's own
// buffer, and the system's queue as far as systemUnsent() tells), never less than it was. Linux and macOS tell what
// the system holds unsent and unacknowledged: written less that is what the downloader acknowledged, and it never goes
// back. Where the system tells nothing, written less the socket's buffer never goes back either. Windows tells only the
// part in flight (SIO_TCP_INFO's BytesInFlight): written less that is the acknowledged bytes plus the system's unsent
// ones, and it goes back each time the downloader's window opens and unsent bytes go into flight (by up to its window,
// every round trip: issue 69 on Windows, the slow rule's window started again at every fall, and a downloader that
// held back its acknowledgements was credited twice what it took). The highest figure so far is never below what was
// acknowledged, and never above it by more than what the system holds for the connection now (all written to it only
// grows), so by Qmax at most (its send buffer; on Windows, which the program does not size, the ideal send backlog). The
// count given must be of the connection, all written to it: never one that starts again while the connection goes
// on (Gnutella's per file did, [stall-618] r2). So a window's rise is what was taken in it,
// give or take Qmax, and over the windows of one connection the figure leads by Qmax at most in all: a downloader that
// takes nothing gets that once, not once a window (docs/ARCHITECTURE.md, "Uploads that take nothing or very little").
// A count of `written` that went back is a new count (what was dropped taken off, as Soulseek does before it dials again): the
// figure starts again from it
class TakenMeter {
public:
    qint64 taken(qint64 written, qint64 wait)
    {
        const qint64 now = written - wait;
        if (written < m_written || now > m_taken) m_taken = now;
        m_written = written;
        return m_taken;
    }

private:
    qint64 m_written = -1, m_taken = -(qint64(1) << 62);
};

// the link held the data back for `linkMs` of a window of `spanMs`: enough of it to be the downloader's doing
inline constexpr bool stallMostlyLink(qint64 linkMs, qint64 spanMs) { return linkMs >= spanMs / 2; }

// the hold after a downloader's `strikes`-th lost slot within kStallMemoryMs (tests give a shorter `baseMs`)
inline constexpr qint64 stallHoldMs(int strikes, qint64 baseMs = kStallHoldMs)
{
    const int doublings = strikes <= 1 ? 0 : (strikes - 1 < kStallHoldDoublings ? strikes - 1 : kStallHoldDoublings);
    const qint64 hold = baseMs << doublings;
    return hold < kStallHoldMaxMs ? hold : kStallHoldMaxMs;
}

// The slots one downloader lost so: the hold after its next one
struct StallStrikes {
    int count = 0;
    qint64 lastMs = 0;
    qint64 next(qint64 nowMs, qint64 baseMs = kStallHoldMs)
    {
        if (nowMs - lastMs > kStallMemoryMs) count = 0;
        ++count;
        lastMs = nowMs;
        return stallHoldMs(count, baseMs);
    }
};

// One upload's window, asked about once a second while it holds its slot. `taken` = the bytes the downloader took in
// all, `waiting` = data waits for it (ours to send, or sent and not taken), `onLink` = what waits, waits for the link
// now (the time since the last call counts to the link). The window starts again whenever the downloader took
// kStallBytes in it, whenever nothing waits, whenever `taken` went back and after a gap of the clock (sampleGap).
class StallWatch {
public:
    // true: the downloader took too little for the window (whether a queued download could have the slot is the
    // caller's to tell)
    bool sample(qint64 nowMs, qint64 taken, bool waiting, bool onLink, qint64 windowMs = kStallWindowMs)
    {
        const bool gap = sampleGap(m_lastMs, nowMs);   // [ed2kslots-617] r3
        if (m_lastMs >= 0 && nowMs > m_lastMs && !gap) {
            m_sampledMs += nowMs - m_lastMs;
            if (onLink) {
                m_linkMs += nowMs - m_lastMs;
                m_linkTotalMs += nowMs - m_lastMs;
            }
        }
        m_lastMs = nowMs;
        // [ed2kslots-617] r2 and when the measure went back (the OctoMX network's turns from what was handed to what
        // the link acknowledged once librats knows it): a window over the jump read it as taken less
        if (gap || m_sinceMs < 0 || !waiting || taken - m_taken >= kStallBytes || taken < m_taken || nowMs < m_sinceMs) {
            m_sinceMs = nowMs;
            m_taken = taken;
            m_linkMs = 0;
            return false;
        }
        const qint64 span = nowMs - m_sinceMs;
        return span >= windowMs && stallMostlyLink(m_linkMs, span);
    }
    void reset() { *this = StallWatch(); }
    qint64 takenInWindow(qint64 taken) const { return taken - m_taken; }
    qint64 windowMs(qint64 nowMs) const { return m_sinceMs < 0 ? 0 : nowMs - m_sinceMs; }
    // [ed2kslots-617] r3 since the slot: the time between samples (gaps left out) and how much of it went to the link
    qint64 sampledMs() const { return m_sampledMs; }
    qint64 linkTotalMs() const { return m_linkTotalMs; }

private:
    qint64 m_sinceMs = -1, m_taken = 0, m_linkMs = 0, m_lastMs = -1, m_sampledMs = 0, m_linkTotalMs = 0;
};

// The slots the rule gave back for queued downloads that have not taken them yet: a queued download counts for one
// slot only, so several uploads found stalled in one round free no more slots than downloads wait (a slot nobody takes
// would stay unused while the uploads that lost it wait out their holds). One is taken off when a queued download gets a
// slot, and forgotten after `ttlMs` (the time a waiting download has to take a free slot)
class StallFreed {
public:
    void freed(qint64 nowMs) { m_at.append(nowMs); }
    void taken()
    {
        if (!m_at.isEmpty()) m_at.removeFirst();
    }
    int pending(qint64 nowMs, qint64 ttlMs)
    {
        while (!m_at.isEmpty() && nowMs - m_at.constFirst() > ttlMs) m_at.removeFirst();
        return int(m_at.size());
    }

private:
    QList<qint64> m_at;
};

// ---------------------------------------------------------------- [ed2kslots-617] r2 the slow rule
// An upload that works but takes under a tenth of its part of the upload limit gives its slot to a download that waits:
//
//   over kSlowWindowMs from its first data byte (the window slides; it starts again when its part changes by more than
//   kSlowPartChange times either way: a slot squeezed by newcomers is not judged by the part it had before, and after a
//   gap of the clock: sampleGap), the downloader took under 1/kSlowPartDivisor of the smaller of the window's mean part
//   and its part now (r3: a limit cut by less than kSlowPartChange times judges by the part it has now), the link held
//   the data back at least half of that time (stallMostlyLink: the downloader's doing, not the limit's), a queued
//   download could start (the stall rule's count, the shared slots included), this network gave back no slot so within
//   kSlowGapMs, and a download that could start was not itself given back so within kSlowRotationMs (else the slots only
//   go round the same slow downloaders)
//
// The part is RateLimiter::evenPartBps: the limit shared evenly among the uploads under it. What a slot would get if it
// wanted more is never less (those that take less hand theirs on), so the rule judges by the smaller figure. With no
// upload limit there is no part and the rule is off. It is not a stall and not the downloader's fault: no doubling, no
// strike, nothing else counted against it; a fixed hold of kSlowHoldMs (the window: it cannot take the slot back at once
// and loop, and is back before the one that took its slot could itself be judged so)
inline constexpr qint64 kSlowWindowMs = 5 * 60 * 1000;
inline constexpr int kSlowPartDivisor = 10;
inline constexpr int kSlowPartChange = 2;
inline constexpr qint64 kSlowGapMs = 60 * 1000;
inline constexpr qint64 kSlowHoldMs = 5 * 60 * 1000;
inline constexpr qint64 kSlowRotationMs = 30 * 60 * 1000;
inline constexpr qint64 kSlowNever = -(qint64(1) << 60);   // a "released at" that is never within kSlowRotationMs

struct SlowTimes {
    qint64 windowMs = kSlowWindowMs, gapMs = kSlowGapMs, holdMs = kSlowHoldMs, rotationMs = kSlowRotationMs;
};
SlowTimes slowTimes();                           // the figures above (tests shorten them)
void setSlowTimesForTests(const SlowTimes &t);   // SlowTimes(): the figures above again

// given back by the slow rule at `atMs` (kSlowNever: not), within the rotation memory at `nowMs`
inline bool slowRecently(qint64 atMs, qint64 nowMs) { return nowMs - atMs < slowTimes().rotationMs; }

// One upload's sliding window of the slow rule, asked about once a second while it holds its slot (reset() when a slot
// starts, with what the downloader had taken by then where it is known: else the first call notes it). `taken` = the
// bytes the downloader took in all (the window opens with the first byte taken after that base); `partBps` = RateLimiter::evenPartBps now (0: no limit, the rule is off and the
// window starts again); the time booked to the link: `linkMs`, cumulative (sampleTotal), or the time since the last call
// when `onLink` (sample)
class SlowWatch {
public:
    bool sample(qint64 nowMs, qint64 taken, qint64 partBps, bool onLink, qint64 windowMs)
    {
        if (onLink && m_lastMs >= 0 && nowMs > m_lastMs && !sampleGap(m_lastMs, nowMs)) m_linkAcc += nowMs - m_lastMs;
        return sampleTotal(nowMs, taken, partBps, m_linkAcc, windowMs);
    }
    // true: under a tenth of its part over the whole window, mostly for the link
    bool sampleTotal(qint64 nowMs, qint64 taken, qint64 partBps, qint64 linkMs, qint64 windowMs);
    void reset(qint64 takenAtSlot = -1)
    {
        *this = SlowWatch();
        m_base = takenAtSlot;
    }
    // of the last full window: what the downloader took, the part it was judged by (bytes/s: the smaller of the window's
    // mean and the part at its end), its length
    qint64 takenBps() const { return m_takenBps; }
    qint64 partBps() const { return m_partBps; }
    qint64 spanMs() const { return m_spanMs; }

private:
    struct Point {
        qint64 ms, taken, linkMs, partSum;
    };
    void start(qint64 nowMs, qint64 taken, qint64 partBps, qint64 linkMs);
    QList<Point> m_points;   // one a call, the window's first one at the front
    qint64 m_base = -1, m_ref = 0, m_partSum = 0, m_lastMs = -1, m_linkAcc = 0;
    qint64 m_takenBps = 0, m_partBps = 0, m_spanMs = 0;
};

// One network's slots given back by the slow rule: one per kSlowGapMs at most (a queue of slow downloaders must not
// turn into a slot changing hands every second)
class SlowGap {
public:
    bool due(qint64 nowMs) const { return nowMs - m_lastMs >= slowTimes().gapMs; }
    void released(qint64 nowMs) { m_lastMs = nowMs; }

private:
    qint64 m_lastMs = kSlowNever;
};

// The bytes of a connected TCP socket in the system's send queue: not sent yet, or sent and not acknowledged (Linux:
// SIOCOUTQ; macOS: SO_NWRITE); on Windows (10 1703 and later) only those sent and not acknowledged (SIO_TCP_INFO's
// BytesInFlight; the system tells nothing of the unsent ones); 0 where the system tells nothing. The downloader took
// what was written to the socket less this and less what still waits in the socket's own buffer (bytesToWrite()), as
// TakenMeter keeps it. What the system does not tell counts as taken: on Windows a downloader that stops reading is
// seen once the system's unsent part is full (its own size, about a round trip of what the line took): the window
// starts once more for each kStallBytes of it, once per connection ([stall-618] TakenMeter: before, the in-flight part
// swinging every round trip started the windows again and again). Where it tells nothing at all, below
qint64 systemUnsent(const QAbstractSocket *s);
// [upwin-617] the system tells nothing of what waits in it: Windows before 10 1703, a layered provider or a Windows API
// emulation that refuses SIO_TCP_INFO (Wine answers WSAEOPNOTSUPP), a system without a call for it. Known after the
// first systemUnsent() of a connection. There Gnutella, Soulseek and the OctoMX network see a downloader that stops
// reading once the system's buffer before it is full, as above (its own size: about the ideal send backlog on Windows,
// megabytes under Wine). eD2k sends only what the downloader asked for, which the system's buffer may take whole: it
// counts the downloader's requests as receipts (Ed2kConnection::systemUnsent). Once all a client asked for went to the
// system, what went since its last request waits for it until it asks again: one that stopped reading goes back to
// the queue one stall window after that (or by the rule of the slots without requests, 45 s after its last request,
// whichever comes first); one that reads its blocks slower than its part goes by the slow rule. While anything it
// asked for is still ours to send nothing waits for it, however long a block takes at its part
bool systemTellsNothing();
// [up0-618] what the system tells of a connected TCP socket's link, for the upload lines of the log: the receive window the
// peer last advertised (what may be sent to it now: 0 while it reads nothing), and since the connection began the bytes
// sent again and the retransmission timeouts (both only grow). They tell a downloader that does not read (its window
// closed, nothing sent again) from a path that loses packets (bytes sent again, timeouts). -1 for a figure the system
// does not tell: Windows (SIO_TCP_INFO, 10 1703 and later) tells all three; Linux the window from 5.4 and the timeouts
// from 6.7 (TCP_INFO: the running kernel fills what it has); macOS and others none
struct LinkFigures {
    qint64 peerWindow = -1, retransmitted = -1, timeouts = -1;
};
LinkFigures linkFigures(const QAbstractSocket *s);
// [up0-618] those figures for a log line, numbers only: ", its window N KiB, sent again N KiB, retransmission timeouts N"
// (the two counts since `last`: the figures at the line before on the same connection, LinkFigures() for its first
// line), each left out where the system does not tell it: empty where it tells none (the line as before)
QString linkFiguresText(const LinkFigures &now, const LinkFigures &last);
// (tests) systemUnsent() 0 and systemTellsNothing() true: a system that tells nothing, on any system
void setSystemUnsentHiddenForTests(bool hidden);
#ifdef MX_UNSENT_TEST_HOOKS
// [stall-618] (tests) where the system tells, systemUnsent() answers what `model` makes of the system's own answer for
// that socket (Linux, macOS: unsent and not acknowledged), as another system would: a Windows connection tells only the
// part in flight, and that part swings by up to a window each round trip. Empty: the system's answer. The networks'
// thread only
void setSystemUnsentModelForTests(std::function<qint64(const QAbstractSocket *s, qint64 told)> model);
#endif

} // namespace mx
