// SPDX-License-Identifier: GPL-3.0-or-later
// [upspeed-618] issue 69: the rows of each network's upload tests that check the Speed column of an upload whose
// downloader reads a fixed rate while the uploader hands its data over in batches (steady()). Once a second from its
// slot on: the row's rateUpBps (what was handed in the last second: the figure the column showed before, and the one the
// totals still add up) and its shownUpBps (what the downloader took: what it shows now), against what the downloader
// really read.
#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QEventLoop>
#include <QtCore/QList>
#include <QtCore/QStringList>
#include <QtCore/QTimer>

#include <algorithm>
#include <functional>
#include <limits>

#include "mx/types.h"
#include "mx/upload_stall.h"

namespace shownrows {

// the downloader read under a quarter of the rate it was set to: the row says nothing there (skipped, its figures printed).
// It reads on a timer of 50 ms of this thread: on a busy machine it reads 60 % of its rate, which the rows measure
inline constexpr const char *kTooSlow = "the downloader read under a quarter of its rate here (a very busy machine, or a loopback whose "
                                        "segments are above its window, as macOS's lo0 at 16384): this row says nothing here";

// a plain event loop (QTest's waits sleep between their rounds, and the downloaders read on timers of this thread)
inline void spin(int ms, const std::function<void()> &eachSecond = nullptr)
{
    QEventLoop loop;
    QTimer tick;
    tick.setTimerType(Qt::PreciseTimer);
    QObject::connect(&tick, &QTimer::timeout, &loop, [&] { if (eachSecond) eachSecond(); });
    QTimer::singleShot(ms, Qt::PreciseTimer, &loop, &QEventLoop::quit);
    if (eachSecond) tick.start(1000);
    loop.exec();
}

inline QString kib(const QList<qint64> &l)
{
    QStringList s;
    for (qint64 v : l) s << QString::number(double(v) / 1024, 'f', 1);
    return s.join(QLatin1Char(' '));
}

// [upspeed-618] r2 the rows' long cases (a second rate, the readers with a small window) run only with this set, as the long
// rows of tests/uplimit: the suites stay within the Mac parts' time
inline bool longRows() { return qEnvironmentVariableIsSet("MX_REV_LIMIT"); }

// [upspeed-618] r2 one downloader at `rate` from its slot on, for `secs` s: once a second the row's figures and what it
// read. After the first kSteadyFromS s every second's figure within kSteadyBand of what it read meanwhile (a reader
// behind the system's own receive buffer takes in steps: at 16 KiB/s on a loopback of MTU 1500 about 130 KiB every
// 8 s); then it stops reading and the column says 0 within twice its longest gap (at most mx::kShownCapMs)
inline constexpr int kSteadyFromS = 10;
inline constexpr int kSteadyUntoldFromS = 19;   // [winrows-618] where the system tells nothing (steady())
inline constexpr double kSteadyBand = 0.25;

struct Steady {
    QList<qint64> before, after;   // rateUpBps, shownUpBps, once a second from the slot on
    double readBps = 0;            // what it read from kSteadyFromS on
    qint64 lo = 0, hi = 0;         // the column from kSteadyFromS on
    int beforeOut = 0, afterOut = 0, checked = 0;
    qint64 zeroMs = -1;            // the column said 0 so long after it stopped reading (-1: not within 40 s)
    QString skip, fail;
};

inline Steady steady(const QString &what, qint64 rate, int secs, const std::function<mx::TransferInfo()> &row,
                     const std::function<qint64()> &got, const std::function<void()> &stopReading)
{
    Steady r;
    QList<qint64> read, at;
    QElapsedTimer t;
    t.start();
    spin(secs * 1000 + 300, [&] {
        const mx::TransferInfo i = row();
        r.before << i.rateUpBps;
        r.after << i.shownUpBps;
        read << got();
        at << t.elapsed();
    });
    // [winrows-618] where the system tells nothing of what waits in a socket (Windows before 10 1703, Wine) the first
    // steps are what it was handed, not what was read: at 16 KiB/s eD2k's column says 0 for 11 s, Soulseek's 9, then 21,
    // and 16 from second 19 on (its third step). Judged from there; before it never above twice the rate
    const bool untold = mx::systemTellsNothing();
    const int from = untold ? kSteadyUntoldFromS : kSteadyFromS, to = int(r.after.size()) - 1;
    if (to <= from) {
        r.fail = QStringLiteral("too few seconds");
        return r;
    }
    r.readBps = double(read.at(to) - read.at(from - 1)) * 1000.0 / double(qMax<qint64>(1, at.at(to) - at.at(from - 1)));
    const double lo = r.readBps * (1 - kSteadyBand), hi = r.readBps * (1 + kSteadyBand);
    r.lo = std::numeric_limits<qint64>::max();
    for (int i = from; i <= to; ++i) {
        r.lo = qMin(r.lo, r.after.at(i));
        r.hi = qMax(r.hi, r.after.at(i));
        r.beforeOut += double(r.before.at(i)) < lo || double(r.before.at(i)) > hi ? 1 : 0;
        r.afterOut += double(r.after.at(i)) < lo || double(r.after.at(i)) > hi ? 1 : 0;
        ++r.checked;
    }
    qInfo("%s: read %.1f KiB/s from %d s on; seconds outside +-%.0f %%: before %d of %d, now %d of %d (%.1f to %.1f)",
          qPrintable(what), r.readBps / 1024, from, kSteadyBand * 100, r.beforeOut, r.checked, r.afterOut, r.checked,
          double(r.lo) / 1024, double(r.hi) / 1024);
    qInfo("  before (handed in the last second), KiB/s: %s", qPrintable(kib(r.before)));
    qInfo("  now (taken), KiB/s:                        %s", qPrintable(kib(r.after)));
    if (r.readBps < double(rate) / 4) {
        r.skip = QString::fromLatin1(kTooSlow);
        return r;
    }
    if (r.afterOut > 0) r.fail = QStringLiteral("the column left the band: ") + kib(r.after.mid(from));
    if (untold && r.fail.isEmpty() && double(*std::max_element(r.after.cbegin(), r.after.cbegin() + from)) > 2 * r.readBps)
        r.fail = QStringLiteral("the column showed more than twice the rate at the start: ") + kib(r.after.mid(0, from));
    stopReading();
    QElapsedTimer stopped;
    stopped.start();
    while (stopped.elapsed() < 40000 && row().shownUpBps != 0) spin(250);
    if (row().shownUpBps == 0) r.zeroMs = stopped.elapsed();
    qInfo("  it stopped reading: the column said 0 after %lld ms", r.zeroMs);
    if (r.zeroMs < 0 && r.fail.isEmpty()) r.fail = QStringLiteral("the column did not fall to 0 within 40 s");
    return r;
}

} // namespace shownrows
