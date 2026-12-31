// SPDX-License-Identifier: GPL-3.0-or-later
#include "mx/shown_rate.h"

#include <QtCore/QVarLengthArray>

#include <utility>

namespace mx {

qint64 ShownRate::sample(qint64 nowMs, qint64 written, qint64 wait, quintptr source)
{
    const bool first = !m_started;
    m_started = true;
    if (first || source != m_source) {   // a new count: from here on, nothing of the jump
        m_meter = TakenMeter();
        m_source = source;
        m_taken = m_meter.taken(written, wait);
    }
    const qint64 taken = m_meter.taken(written, wait);
    // a count that went back (written again from less: what was dropped taken off) is a new count as well
    if (taken > m_taken) m_sum += taken - m_taken;
    m_taken = taken;
    // the first sample, or the clock jumped (the computer slept, the program stood still, the clock went back): nothing is
    // known of that time; the figure starts again here (after a jump this sample is where the next rise counts from; the
    // first one of an upload only when its first interval took nothing: see figure())
    if (first || sampleGap(m_lastMs, nowMs)) {
        m_lastMs = nowMs;
        m_points = {{nowMs, m_sum, !first, first}};
        m_bps = 0;
        return m_bps;
    }
    const qint64 lastMs = std::exchange(m_lastMs, nowMs);
    if (nowMs == lastMs) return m_bps;   // a second call at the same moment: the bytes are counted, the figure stays
    m_points.append({nowMs, m_sum, m_sum > m_points.constLast().sum, false});
    // two spans back: the rise before the newest is kept for a reader whose steps come up to kShownCapMs apart
    while (m_points.size() > 1 && m_points.constFirst().ms < nowMs - 2 * kShownCapMs) m_points.removeFirst();
    return m_bps = figure(nowMs);
}

qint64 ShownRate::figure(qint64 nowMs) const
{
    // [upspeed-618] r3 what counts as a step for the timing: a sample whose bytes since the step before reach
    // kShownStepMinBytes and an eighth of the largest rise of the kShownCapMs up to it (a new upload's first interval,
    // its receive buffer filling, is not one of them). Smaller rises (eD2k's requests of a download from the same client
    // on the same connection, 60 B a second; control messages) add their bytes to the next step but are no step of their
    // own: they set the gap to a second and the old swing came back. A slow flow of small packets still makes steps as
    // its bytes add up. Measured up to each sample, not up to now: a sample stays a step or not as time goes on
    const int firstRise = m_points.constFirst().start ? 2 : 1;
    const auto stepMinAt = [this, firstRise](int i) {
        qint64 largest = 0;
        for (int j = i; j >= firstRise && m_points.at(j).ms > m_points.at(i).ms - kShownCapMs; --j)
            largest = qMax(largest, m_points.at(j).sum - m_points.at(j - 1).sum);
        return qMax(kShownStepMinBytes, largest / 8);
    };
    // a new upload's first sample counts as where its first rise is measured from when its first interval took nothing
    // (less than a step): the receive buffer filled before it (eD2k writes its blocks at once when the slot starts) and
    // the first rise is a step of the reader's. A first interval with bytes is the receive buffer filling: not shown,
    // the next rise counts from it
    const bool fromStart = m_points.size() >= 2 && m_points.constFirst().start && m_points.at(1).sum - m_points.constFirst().sum < kShownStepMinBytes;
    // the rises; a small one right after a step (a rise that came a sample or more after the step before it) is the tail
    // of that step (acknowledgements that came after the sample): its bytes count, its time is not a step's
    QVarLengthArray<int, 64> rises;
    bool again = false;   // the steps started again after a long gap: the first sample is no longer where they start
    qint64 stepSum = m_points.constFirst().sum;   // the bytes at the last step (or at the first sample)
    for (int i = 0; i < m_points.size(); ++i) {
        const Point &p = m_points.at(i);
        if (!p.rise) continue;
        if (i == 0) {   // a gap of the clock: the figure starts from it
            rises.append(i);
            continue;
        }
        if (p.sum - stepSum < stepMinAt(i)) continue;
        // a step kShownCapMs or more after the one before starts again (a trickle after a stop is not measured over the
        // steps before it: it makes steps of its own only once those are out of the kShownCapMs before it)
        if (!rises.isEmpty() && p.ms - m_points.at(rises.last()).ms >= kShownCapMs) {
            rises.clear();
            again = true;
        }
        const int before = rises.size() >= 2 ? rises[rises.size() - 2] : rises.size() == 1 && fromStart ? 0 : -1;
        if (i >= 2 && !rises.isEmpty() && rises.last() == i - 1 && before >= 0 && before < i - 2
            && (p.sum - m_points.at(i - 1).sum) * 3 < m_points.at(i - 1).sum - m_points.at(i - 2).sum)
            continue;
        rises.append(i);
        stepSum = p.sum;
    }
    if (rises.size() == 1 && fromStart && !again) rises.insert(rises.cbegin(), 0);
    const qsizetype n = rises.size();
    if (n < 2) return 0;   // a new upload's first rise (its receive buffer), or nothing taken in 2 * kShownCapMs
    const Point &last = m_points.at(rises[n - 1]);
    // how far apart the rises come now: the longest of the last three gaps (an old pause no longer counts)
    qint64 gap = 0;
    for (qsizetype k = qMax<qsizetype>(1, n - 3); k < n; ++k) gap = qMax(gap, m_points.at(rises[k]).ms - m_points.at(rises[k - 1]).ms);
    const qint64 span = qBound(kShownWindowMs, 2 * gap, kShownCapMs);
    if (nowMs - last.ms >= span) return 0;   // nothing taken for longer than it ever waited between steps
    qsizetype f = 0;
    while (f < n - 1 && m_points.at(rises[f]).ms < nowMs - span) ++f;
    // at least two whole gaps (as far as known): a step split over two samples, or one a second late, moves the figure
    // by a quarter of a gap's bytes at most
    while (f > 0 && last.ms - m_points.at(rises[f]).ms < 2 * gap) --f;
    // [upspeed-618] r3 an even number of steps: steps that alternate big and small (64 and 12 KiB) are not counted
    // as three of one and two of the other (not over a pause: the gap before must be no longer than the others)
    if ((n - 1 - f) % 2 && f > 0 && m_points.at(rises[f]).ms - m_points.at(rises[f - 1]).ms <= gap) --f;
    const Point &from = m_points.at(rises[f]);
    // a step late by half its gap (a reader at 64 KiB/s skips one now and then) holds the figure; later it falls
    const qint64 ms = qMax(last.ms - from.ms, nowMs - from.ms - gap - gap / 2);
    const qint64 bps = ms > 0 ? (last.sum - from.sum) * 1000 / ms : 0;
    // a step that is overdue only falls (the first rise of the span moving on would lift it again)
    return nowMs - last.ms > gap + gap / 2 ? qMin(bps, m_bps) : bps;
}

} // namespace mx
