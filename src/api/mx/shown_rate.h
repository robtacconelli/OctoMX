// SPDX-License-Identifier: GPL-3.0-or-later
// [upspeed-618] The Speed column of an upload (issue 69): what the downloader really took, over about kShownWindowMs.
// One figure for the networks that queue uploads (eD2k, Gnutella, Soulseek, the OctoMX network).
//
// Before, each of them showed the bytes it handed to the connection in the last second. An upload refills its socket
// in batches (eD2k up to its socket's cap, Gnutella and Soulseek 64 KiB at a time, the OctoMX network up to librats'
// queue), so a downloader that reads a steady 15 KiB/s showed 85, 0, 0, 60, 12 KiB/s while the totals stayed steady.
// Now: all handed to the connection less what still waits in it (the socket's own buffer and the system's queue as far
// as the system tells: mx::systemUnsent(); librats' backlog), never less than before (mx::TakenMeter, as the stall and
// slow rules read it, but a meter of its own: the rules' figures are not read or moved by this), as a mean over the last
// seconds. Where the system tells nothing (Windows before 10 1703, Wine) what went to the system counts as taken: the
// figure is the handed one, smoothed.
//
// The mean runs from one sample with bytes taken (a rise) to the newest rise, not from a fixed time back: a downloader
// that reads slowly behind the system's own receive buffer takes in steps (its system opens the window again only when
// the buffer has drained: at 16 KiB/s and MTU 1500 about 130 KiB every 8 s) and a mean over the last 5 s swung between 0
// and 1.7 times the rate with them. The span: the rises of the last kShownWindowMs, or of twice the longest of the last
// three gaps between rises when that is longer (at most kShownCapMs), and at least two of those gaps back from the newest
// rise as far as known, so that a step split over two samples or one a second late moves it little; a small rise right
// after a step is the tail of that step (its bytes count, its time is not a step's). [upspeed-618] r3 A rise is a step
// only with kShownStepMinBytes and an eighth of the largest rise of the kShownCapMs before it since the step before
// (smaller ones, requests or control messages on the same connection, add their bytes to the next step); the span
// holds an even number of gaps where that does not reach over a pause (big and small steps in turn); a step
// kShownCapMs after the one before starts the steps again. The steady flow of a reader that
// takes something every second keeps 5 s. Its rate: the bytes after the first rise up to the newest over the time
// between them; once the newest rise is older than one and a half of that gap, over the time up to now less that (a
// stop falls). No rise for the span (5 s, or twice that gap, up to kShownCapMs) is 0. Not an exponential mean: one with
// a time constant of 5 s keeps 37 % of a stopped upload's rate after 5 s and never reaches 0, and a bursty input shows
// through it as a saw tooth.
//
// A new upload whose first interval takes bytes shows 0 until its second rise: that first one is the downloader's
// receive buffer filling at once (128 KiB at a reader of 15 KiB/s), not its rate; from the second on the rate between
// the two. One whose buffer filled before its first sample (its first interval takes nothing) shows its first rise over
// the time since that sample. After a gap of the clock the figure starts again from that sample (the next rise shows the
// rate since then).
//
// It is a display figure only: TransferInfo::shownUpBps. rateUpBps stays what was handed in the last second, and the
// totals (the line under the uploads, the window's title, the Bandwidth page) add that up, never this.
#pragma once

#include "mx/upload_stall.h"

#include <QtCore/QList>
#include <QtCore/QtGlobal>

#include <limits>

namespace mx {

inline constexpr qint64 kShownWindowMs = 5000;
// the longest span a slow reader's steps are averaged over (and how long a stopped one of them may still show a speed):
// a step every 30 s is a reader of about 4 KiB/s behind a receive buffer of 128 KiB
inline constexpr qint64 kShownCapMs = 30000;
// [upspeed-618] r3 the fewest bytes that make a step of their own (a full segment of an internet line); and an eighth of
// the largest rise of the last kShownCapMs (figure())
inline constexpr qint64 kShownStepMinBytes = 1460;

class ShownRate {
public:
    // Once a second while the upload holds its slot. `written` = all handed to its connection (or link), `wait` = what
    // of that still waits in it (0 where nothing is known), `source` = which connection: another one is a new count, its
    // jump is not taken. Returns the figure in bytes a second (bps())
    qint64 sample(qint64 nowMs, qint64 written, qint64 wait, quintptr source = 0);
    qint64 bps() const { return m_bps; }
    int rowBps() const { return m_bps < qint64(std::numeric_limits<int>::max()) ? int(m_bps) : std::numeric_limits<int>::max(); }   // for TransferInfo
    // the slot starts or ends: 0, and the next sample starts the window again
    void reset() { *this = ShownRate(); }

private:
    struct Point {
        qint64 ms, sum;
        bool rise;    // bytes were taken since the sample before (or the figure starts from it: a gap of the clock)
        bool start;   // the upload's first sample
    };
    qint64 figure(qint64 nowMs) const;
    TakenMeter m_meter;
    QList<Point> m_points;   // the samples of the last 2 * kShownCapMs, the oldest first
    qint64 m_sum = 0;        // taken since the reset (its own count: never goes back, also over another connection)
    qint64 m_taken = 0;      // the meter's figure at the last sample
    qint64 m_lastMs = 0;
    bool m_started = false;   // a sample came since the reset
    quintptr m_source = 0;
    qint64 m_bps = 0;
};

} // namespace mx
