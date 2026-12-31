// SPDX-License-Identifier: GPL-3.0-or-later
// [upspeed-618] issue 69: the Speed column of an upload (mx/shown_rate.h), alone, on a clock of the test. A downloader
// that reads a steady rate shows that rate, also while the uploader hands its data over in batches (the figure before:
// what was handed in the last second, printed beside), also one that takes in steps 8 s apart (a slow reader behind
// the system's receive buffer); a new upload shows its rate at its second rise, never its receive buffer's first fill;
// one that stops shows 0 one window after its last byte; a pause of 3 s dips and comes back; a clock that jumps shows no spike; another
// connection's count is a new count; a figure that swings as a Windows one does (the system's in-flight part only) holds.
#include "mx/shown_rate.h"

#include <QtCore/QStringList>
#include <QtTest/QtTest>

using namespace mx;

namespace {
constexpr qint64 KiB = 1024;

// what an upload hands to its connection and what of it still waits there, second by second: the downloader takes
// `rate` a second (a function of the time, ms); the uploader refills `batch` whenever less than `low` waits
struct Wire {
    qint64 written = 0, taken = 0, batch = 64 * KiB, low = 16 * KiB;
    qint64 lastHanded = 0;   // handed in the last step (the figure before: rateUpBps)
    void step(qint64 takeNow)
    {
        const qint64 w0 = written;
        taken = qMin(written, taken + takeNow);
        while (written - taken < low) written += batch;
        lastHanded = written - w0;
    }
    qint64 wait() const { return written - taken; }
};

QString figures(const QList<qint64> &l)
{
    QStringList s;
    for (qint64 v : l) s << QString::number(double(v) / KiB, 'f', 1);
    return s.join(QLatin1Char(' '));
}
} // namespace

class TstShownRate : public QObject {
    Q_OBJECT
private slots:
    void steadyReader()
    {
        ShownRate r;
        qint64 written = 0;
        for (int s = 0; s <= 20; ++s) {
            const qint64 bps = r.sample(1000LL * s, written, 0);
            if (s >= 2) QCOMPARE(bps, 15 * KiB);
            written += 15 * KiB;
        }
    }

    // the uploader hands 64 KiB at a time, the downloader takes 15 KiB/s: the column holds 15 KiB/s within 10 % once
    // the window is full; the figure before swung between 0 and 64 KiB/s
    void burstyHandOverSteadyReader_data()
    {
        QTest::addColumn<qint64>("rate");
        QTest::addColumn<qint64>("batch");
        QTest::newRow("15 KiB/s, batches of 64 KiB") << 15 * KiB << 64 * KiB;
        QTest::newRow("12 KiB/s, batches of 180 KiB (eD2k blocks)") << 12 * KiB << 180 * KiB;
        QTest::newRow("85 KiB/s, batches of 256 KiB") << 85 * KiB << 256 * KiB;
    }
    void burstyHandOverSteadyReader()
    {
        QFETCH(qint64, rate);
        QFETCH(qint64, batch);
        ShownRate r;
        Wire w;
        w.batch = batch;
        w.step(0);
        QList<qint64> before, after;
        qint64 lo = LLONG_MAX, hi = 0, oldLo = LLONG_MAX, oldHi = 0;
        for (int s = 0; s <= 40; ++s) {
            const qint64 bps = r.sample(1000LL * s, w.written, w.wait());
            if (s >= 1) {
                before << w.lastHanded;
                after << bps;
            }
            if (s >= 6) {
                lo = qMin(lo, bps);
                hi = qMax(hi, bps);
                oldLo = qMin(oldLo, w.lastHanded);
                oldHi = qMax(oldHi, w.lastHanded);
            }
            w.step(rate);
        }
        qInfo("before (handed in the last second), KiB/s: %s", qPrintable(figures(before)));
        qInfo("after (taken, over 5 s), KiB/s:             %s", qPrintable(figures(after)));
        QVERIFY2(lo >= rate * 9 / 10 && hi <= rate * 11 / 10, qPrintable(QStringLiteral("%1 to %2 of %3").arg(lo).arg(hi).arg(rate)));
        QVERIFY2(oldLo == 0 && oldHi >= 2 * rate, "the figure before did not swing: the case shows nothing");
    }

    // a new upload: nothing for the first 300 ms (the request, the first read), then 100 KiB/s: its first interval with
    // bytes shows 0 (it is the receive buffer filling, see revFirstSecondBurst), the next one the rate within 10 % (not a
    // fifth growing over 5 s), and no sample shows more than 10 % over it
    void start()
    {
        ShownRate r;
        const qint64 rate = 100 * KiB;
        auto takenAt = [&](qint64 ms) { return ms <= 300 ? 0 : (ms - 300) * rate / 1000; };
        QList<qint64> seen;
        for (int s = 0; s <= 8; ++s) {
            const qint64 ms = 700 + 1000LL * s;   // the first tick 0.7 s after the slot
            seen << r.sample(ms, takenAt(ms), 0);
        }
        qInfo("from the slot on, KiB/s: %s", qPrintable(figures(seen)));
        QCOMPARE(seen.at(0), qint64(0));
        QCOMPARE(seen.at(1), qint64(0));
        for (int i = 2; i < seen.size(); ++i)
            QVERIFY2(seen.at(i) >= rate * 9 / 10 && seen.at(i) <= rate * 11 / 10, qPrintable(figures(seen)));
        // the first bytes start late in an interval: that interval is not shown, the next ones the rate
        ShownRate late;
        QCOMPARE(late.sample(0, 0, 0), qint64(0));
        QCOMPARE(late.sample(1000, 0, 0), qint64(0));
        QCOMPARE(late.sample(2000, 30 * KiB, 0), 15 * KiB);   // data from 1.7 s on: over the 2 s since the slot
        QCOMPARE(late.sample(3000, 130 * KiB, 0), rate);
        QCOMPARE(late.sample(4000, 230 * KiB, 0), rate);
        // a first burst (the downloader's buffers fill at once) is neither shown nor averaged into the next seconds
        ShownRate burst;
        burst.sample(0, 0, 0);
        QCOMPARE(burst.sample(1000, 64 * KiB + 15 * KiB, 0), qint64(0));
        QCOMPARE(burst.sample(2000, 64 * KiB + 30 * KiB, 0), 15 * KiB);
    }

    // the downloader stops reading: 0 within 6 s of its last byte; the column of a stalled upload says 0
    void stop()
    {
        ShownRate r;
        Wire w;
        w.step(0);
        int zeroAt = -1;
        for (int s = 0; s <= 30; ++s) {
            const qint64 bps = r.sample(1000LL * s, w.written, w.wait());
            if (s > 10 && bps == 0 && zeroAt < 0) zeroAt = s;
            if (zeroAt >= 0) QCOMPARE(bps, qint64(0));
            w.step(s < 10 ? 20 * KiB : 0);   // the last bytes in the second up to 10 s
        }
        qInfo("the last bytes up to 10 s, 0 shown from %d s", zeroAt);
        QVERIFY2(zeroAt > 10 && zeroAt <= 16, qPrintable(QString::number(zeroAt)));
        // and what it shows meanwhile falls (no jump up)
        ShownRate f;
        qint64 prev = LLONG_MAX, written = 0;
        for (int s = 0; s <= 20; ++s) {
            const qint64 bps = f.sample(1000LL * s, written, 0);
            if (s > 10) {
                QVERIFY(bps <= prev);
                prev = bps;
            }
            if (s < 10) written += 20 * KiB;
        }
        QCOMPARE(prev, qint64(0));
        // reset (the slot ended, it is queued): 0 at once
        f.reset();
        QCOMPARE(f.bps(), qint64(0));
    }

    // a pause of 3 s: it dips (never to 0) and is back within 10 % at most 6 s after the pause
    void pauseOf3s()
    {
        ShownRate r;
        const qint64 rate = 40 * KiB;
        qint64 written = 0, lo = LLONG_MAX;
        QList<qint64> seen;
        int backAt = -1;
        for (int s = 0; s <= 30; ++s) {
            const qint64 bps = r.sample(1000LL * s, written, 0);
            seen << bps;
            if (s > 12 && s < 20) lo = qMin(lo, bps);
            if (s >= 16 && backAt < 0 && bps >= rate * 9 / 10 && bps <= rate * 11 / 10) backAt = s;
            const bool paused = s >= 12 && s < 15;
            if (!paused) written += rate;
        }
        qInfo("a pause from 12 to 15 s, KiB/s: %s", qPrintable(figures(seen)));
        QVERIFY2(lo > 0 && lo >= rate / 3, qPrintable(figures(seen)));
        QVERIFY2(backAt >= 0 && backAt <= 21, qPrintable(figures(seen)));
        for (int s = backAt; s < seen.size(); ++s) QVERIFY(seen.at(s) >= rate * 9 / 10 && seen.at(s) <= rate * 11 / 10);
    }

    // the clock jumps (the computer slept 90 s; the clock went back): no spike of what came meanwhile, the rate again at
    // the second sample after it
    void clockJumps_data()
    {
        QTest::addColumn<qint64>("jumpMs");
        QTest::newRow("slept 90 s") << qint64(90000);
        QTest::newRow("back 1 h") << qint64(-3600000);
    }
    void clockJumps()
    {
        QFETCH(qint64, jumpMs);
        ShownRate r;
        const qint64 rate = 30 * KiB;
        qint64 written = 0, ms = 10LL * 3600 * 1000;   // the clocks the networks read never go below 0
        QList<qint64> seen;
        for (int s = 0; s <= 20; ++s) {
            seen << r.sample(ms, written, 0);
            ms += 1000;
            written += rate;
            if (s == 9) {
                ms += jumpMs;
                if (jumpMs > 0) written += rate * jumpMs / 1000;   // it read on while the clock stood still for us
            }
        }
        qInfo("a jump after 10 s, KiB/s: %s", qPrintable(figures(seen)));
        for (qint64 v : seen) QVERIFY2(v <= rate * 11 / 10, qPrintable(figures(seen)));
        QCOMPARE(seen.at(10), qint64(0));   // the sample after the jump: nothing known
        for (int s = 11; s < seen.size(); ++s) QCOMPARE(seen.at(s), rate);
    }

    // the upload moved to another connection: its count is a new one, nothing of the jump is shown; a count that went
    // back on the same connection (what was dropped taken off) likewise
    void anotherConnection()
    {
        ShownRate r;
        const qint64 rate = 50 * KiB;
        qint64 a = 10 * 1024 * KiB, b = 0;
        for (int s = 0; s <= 6; ++s, a += rate) r.sample(1000LL * s, a, 0, 1);
        QCOMPARE(r.bps(), rate);
        r.sample(7000, b, 0, 2);   // the new connection: from 0 (less) ...
        QVERIFY(r.bps() <= rate * 11 / 10);
        b += rate;
        r.sample(8000, b + 30 * 1024 * KiB, 0, 3);   // ... and another one from more
        QVERIFY2(r.bps() <= rate * 11 / 10, qPrintable(QString::number(r.bps())));
        ShownRate d;
        d.sample(0, 1000 * KiB, 0);
        d.sample(1000, 1050 * KiB, 0);
        d.sample(2000, 900 * KiB, 0);   // 150 KiB dropped: that second counts nothing
        QCOMPARE(d.bps(), qint64(0));
        d.sample(3000, 950 * KiB, 0);
        QCOMPARE(d.bps(), 25 * KiB);   // 50 KiB in the 2 s since the first bytes
    }

    // Windows tells only the part in flight: the wait read swings by up to a window every round trip, low at one sample
    // and high at the next. The figure keeps the highest taken (TakenMeter): within 10 % at 100 KiB/s
    void windowsSwing()
    {
        ShownRate r;
        const qint64 rate = 100 * KiB, window = 32 * KiB;
        Wire w;
        w.batch = 256 * KiB;
        w.low = 2 * rate;   // the reader never waits for the uploader
        w.step(0);
        qint64 lo = LLONG_MAX, hi = 0;
        QList<qint64> seen;
        for (int s = 0; s <= 30; ++s) {
            const qint64 told = qMax<qint64>(0, w.wait() - (s % 2 ? window : 0));
            const qint64 bps = r.sample(1000LL * s, w.written, told);
            seen << bps;
            if (s >= 7) {
                lo = qMin(lo, bps);
                hi = qMax(hi, bps);
            }
            w.step(rate);
        }
        qInfo("in flight told only, KiB/s: %s", qPrintable(figures(seen)));
        QVERIFY2(lo >= rate * 9 / 10 && hi <= rate * 11 / 10, qPrintable(QStringLiteral("%1 to %2").arg(lo).arg(hi)));
    }

    // samples that do not come once a second exactly (a busy thread): still the rate
    void unevenSamples()
    {
        ShownRate r;
        const qint64 rate = 25 * KiB;
        qint64 ms = 0;
        const int steps[] = {1000, 1300, 700, 1000, 1900, 400, 1000, 1100, 900, 1600, 1000, 800};
        for (int k = 0; k < 4; ++k)
            for (int step : steps) {
                ms += step;
                const qint64 bps = r.sample(ms, ms * rate / 1000, 0);
                if (ms > 3000) QVERIFY2(qAbs(bps - rate) <= rate / 50, qPrintable(QString::number(bps)));
            }
    }

    // [review upspeed] the first interval with bytes is shown alone. On real sockets the downloader's receive buffer
    // takes its first window at once (Linux: tcp_rmem's 128 KiB default; Windows' autotuning likewise) and that counts
    // as taken: a 15 KiB/s reader shows 143 KiB/s for its first second, ten times its rate
    void revFirstSecondBurst()
    {
        ShownRate r;
        const qint64 rate = 15 * KiB, burst = 128 * KiB;
        QList<qint64> seen;
        qint64 written = 0;
        for (int s = 0; s <= 8; ++s) {
            seen << r.sample(1000LL * s, written, 0);
            written += s == 0 ? burst + rate : rate;
        }
        qInfo("a 15 KiB/s reader whose receive buffer takes 128 KiB at once, KiB/s: %s", qPrintable(figures(seen)));
        qint64 hi = 0;
        for (qint64 v : seen) hi = qMax(hi, v);
        QVERIFY2(hi <= 2 * rate, qPrintable(figures(seen)));
        QCOMPARE(seen.at(1), qint64(0));   // [upspeed-618] r2 the fill is not shown
        QCOMPARE(seen.at(2), rate);   // and the next second the rate, as the author says
    }

    // [review upspeed] Windows: the system's answer goes from the part in flight to nothing in mid-upload (a layered
    // provider that starts refusing SIO_TCP_INFO; s_noTcpInfo is set for good): what was in flight is taken at once
    void revInFlightQueryLost()
    {
        ShownRate r;
        const qint64 rate = 100 * KiB, inFlight = 256 * KiB;
        QList<qint64> seen;
        qint64 written = inFlight;
        for (int s = 0; s <= 16; ++s) {
            seen << r.sample(1000LL * s, written, s < 8 ? inFlight : 0);
            written += rate;
        }
        qInfo("in flight told, then nothing from 8 s on, KiB/s: %s", qPrintable(figures(seen)));
        qint64 hi = 0;
        for (int i = 2; i < seen.size(); ++i) hi = qMax(hi, seen.at(i));
        // never garbage: no division by 0, nothing negative, the jump spread over one window (+ inFlight / 5 s)
        QVERIFY(hi <= rate + inFlight * 1000 / kShownWindowMs + 1);
        for (qint64 v : seen) QVERIFY(v >= 0);
        QCOMPARE(seen.last(), rate);
    }

    // [review upspeed] an upload that is not read for 8 s in its slot (the downloader's disk, a client that waits) and
    // then reads on: unlike a new upload (its second sample shows the rate) it grows in fifths over the window
    void revIdleThenResume()
    {
        ShownRate r;
        const qint64 rate = 20 * KiB;
        QList<qint64> seen;
        qint64 written = 0;
        for (int s = 0; s <= 30; ++s) {
            seen << r.sample(1000LL * s, written, 0);
            written += s < 10 || s >= 18 ? rate : 0;
        }
        qInfo("20 KiB/s, nothing from 10 s to 18 s, KiB/s: %s", qPrintable(figures(seen)));
        int back = -1;
        for (int s = 19; s < seen.size() && back < 0; ++s)
            if (seen.at(s) >= rate * 9 / 10) back = s - 18;
        qInfo("back within 10 %% %d s after it reads again", back);
        QVERIFY(back > 0 && back <= 6);
    }

    // [upspeed-618] r2 a slow reader behind the system's receive buffer: its system opens the window only when the buffer
    // has drained, so what it takes comes in steps (a loopback of MTU 1500 at 16 KiB/s: about 130 KiB every 8 s), whole
    // or split over two samples, a little early or late. After its first 10 s every second within 25 % of the rate (the
    // reviewer's eD2k figures with the 5 s window: 0 for 9 s, 132, 0 for 7 s, 26, 22, 26, 26, 22, 0, 0, 0)
    void stepsOfASlowReader_data()
    {
        QTest::addColumn<qint64>("step");
        QTest::addColumn<int>("everyS");
        QTest::addColumn<QString>("how");
        QTest::newRow("130 KiB every 8 s") << 130 * KiB << 8 << QString();
        QTest::newRow("130 KiB every 8 s, split over two samples") << 130 * KiB << 8 << QStringLiteral("split");
        QTest::newRow("130 KiB every 7 to 9 s") << 130 * KiB << 8 << QStringLiteral("jitter");
        QTest::newRow("130 KiB every 8 s, the buffer filled before the first sample") << 130 * KiB << 8 << QStringLiteral("filled");
        QTest::newRow("128 KiB every 2 s (64 KiB/s)") << 128 * KiB << 2 << QString();
        QTest::newRow("128 KiB every 2 s, one in four skipped (and twice the next)") << 128 * KiB << 2 << QStringLiteral("skip");
        QTest::newRow("128 KiB every 20 s (6.4 KiB/s)") << 128 * KiB << 20 << QString();
    }
    void stepsOfASlowReader()
    {
        QFETCH(qint64, step);
        QFETCH(int, everyS);
        QFETCH(QString, how);
        const qint64 rate = step / everyS;
        const int secs = 10 + 6 * everyS;
        // the seconds whose interval takes a step (the step lands at the sample of that second), and how much
        QHash<int, qint64> lands;
        if (how == QLatin1String("filled")) lands[0] = 0;   // the fill is before the first sample: the first step at everyS
        int at = how == QLatin1String("filled") ? everyS : 1;
        for (int k = 0; at <= secs; ++k) {
            if (how == QLatin1String("split")) {
                lands[at] += step * 3 / 4;
                lands[at + 1] += step - step * 3 / 4;
            } else if (how == QLatin1String("skip") && k % 4 == 3) {
                lands[at + everyS] += step;   // this one comes with the next
            } else {
                lands[at] += step;
            }
            at += how == QLatin1String("jitter") ? everyS + (k % 3) - 1 : everyS;
        }
        ShownRate r;
        QList<qint64> seen;
        qint64 taken = 0;
        for (int s = 0; s <= secs; ++s) {
            taken += lands.value(s);
            seen << r.sample(1000LL * s, taken + 512 * KiB, 512 * KiB);   // a socket kept full in front of it
        }
        qInfo("%s, KiB/s: %s", QTest::currentDataTag(), qPrintable(figures(seen)));
        // the first steps: from its second step on (the first is the receive buffer filling), or its first when it filled
        // before the first sample
        const int from = how == QLatin1String("filled") ? everyS : 10 + (everyS > 5 ? everyS : 0);
        for (int s = from; s < seen.size(); ++s)
            QVERIFY2(seen.at(s) >= rate * 3 / 4 && seen.at(s) <= rate * 5 / 4,
                     qPrintable(QStringLiteral("%1 s: ").arg(s) + figures(seen.mid(from))));
        // it stops: 0 within twice its longest gap (at least 5 s) of its last step; meanwhile never above the band, and
        // falling once its next step is overdue
        int lastStep = 0;
        for (auto it = lands.cbegin(); it != lands.cend(); ++it)
            if (it.key() <= secs && it.value() > 0) lastStep = qMax(lastStep, it.key());
        qint64 prev = seen.last();
        int zeroAfter = -1;
        for (int s = secs + 1; s <= secs + 5 * everyS + 10 && zeroAfter < 0; ++s) {
            const qint64 bps = r.sample(1000LL * s, taken + 512 * KiB, 512 * KiB);
            QVERIFY2(bps <= rate * 5 / 4, qPrintable(QString::number(bps)));
            if (s - lastStep > 2 * everyS + 1) QVERIFY2(bps <= prev, qPrintable(QStringLiteral("%1 after %2").arg(bps).arg(prev)));
            prev = bps;
            if (bps == 0) zeroAfter = s - lastStep;
        }
        qInfo("stopped: 0 %d s after its last step", zeroAfter);
        QVERIFY2(zeroAfter > 0 && zeroAfter <= qMax(5, 4 * everyS + 2), qPrintable(QString::number(zeroAfter)));
    }

    // [upspeed-618] r2 what a Soulseek upload took second by second (KiB) from a reader at 64 KiB/s behind the system's
    // receive buffer on a busy machine: steps of 132 KiB every 2 s, two of them split over two samples (122 + 10), one a
    // second late (the figure with one gap of coverage and no tails: 63.5 52.8 63.5 52.8 47.3 54.8 66.0 54.8)
    void stepsFromATrace()
    {
        const int kib[] = {132, 0, 132, 0, 132, 0, 132, 0, 132, 0, 132, 0, 132, 0, 122, 10, 122, 10, 0, 132, 0, 132, 0, 132, 0, 132, 0, 132};
        ShownRate r;
        QList<qint64> seen;
        qint64 taken = 0;
        seen << r.sample(0, 0, 0);
        int s = 1;
        for (int k : kib) {
            taken += k * KiB;
            seen << r.sample(1000LL * s++, taken, 0);
        }
        qInfo("steps of a reader at 64 KiB/s, KiB/s: %s", qPrintable(figures(seen)));
        for (int i = 6; i < seen.size(); ++i)
            QVERIFY2(qAbs(seen.at(i) - 66 * KiB) <= 66 * KiB / 5, qPrintable(QStringLiteral("%1 s: ").arg(i) + figures(seen)));
        // eD2k at 16 KiB/s: its blocks filled the receive buffer before the first sample, the first step 8 s later with a
        // tail of 10 KiB the next second (before: 15.6, then 10, 10, 6.7, 4, 2.9, 0, 0 until the second step)
        const int ed2k[] = {0, 0, 0, 0, 0, 0, 0, 125, 10, 0, 0, 0, 0, 0, 0, 132, 0, 0, 0, 0, 0, 0, 0, 130, 0, 0};
        ShownRate e;
        QList<qint64> got;
        taken = 0;
        got << e.sample(0, 0, 0);
        s = 1;
        for (int k : ed2k) {
            taken += k * KiB;
            got << e.sample(1000LL * s++, taken, 0);
        }
        qInfo("eD2k at 16 KiB/s, KiB/s: %s", qPrintable(figures(got)));
        for (int i = 8; i < got.size(); ++i)
            QVERIFY2(qAbs(got.at(i) - 16 * KiB) <= 16 * KiB / 4, qPrintable(QStringLiteral("%1 s: ").arg(i) + figures(got)));
    }
    // [review upspeed r2] traces against the measure from rise to rise, one sample a second: what it shows and what the
    // reader really took over the last 10 s (KiB/s)
    // [upspeed-618] r3 small rises are no steps of their own (they add their bytes to the next one): eD2k's block requests
    // of a download from the same client leave on the upload's connection (60 B a second beside steps of 180 KiB every
    // 11 s: before r3 the figure swung 36.1 x5, 0.1 x6 against 18.1), control messages every 100 ms beside steps; a slow
    // flow of small packets still shows its rate; steps that alternate big and small count as many of each
    void smallRises_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<qint64>("rate");   // bytes a second it really takes
        QTest::addColumn<int>("from");      // checked from this second on
        QTest::addColumn<int>("band");      // percent
        QTest::newRow("180 KiB every 11 s + 60 B every second") << QStringLiteral("interleave") << qint64(180 * KiB / 11 + 60) << 25 << 25;
        QTest::newRow("130 KiB every 8 s + 50 B every 100 ms") << QStringLiteral("control") << qint64(130 * KiB / 8 + 500) << 20 << 25;
        QTest::newRow("2 KiB/s in packets of 500 B") << QStringLiteral("small2") << qint64(2000) << 5 << 25;
        QTest::newRow("1 KiB/s in packets of 500 B") << QStringLiteral("small1") << qint64(1000) << 8 << 25;
        QTest::newRow("64 KiB and 12 KiB each second in turn") << QStringLiteral("alternate") << qint64(38 * KiB) << 7 << 10;
    }
    void smallRises()
    {
        QFETCH(QString, kind);
        QFETCH(qint64, rate);
        QFETCH(int, from);
        QFETCH(int, band);
        ShownRate r;
        QList<qint64> seen;
        qint64 taken = 0;
        for (int s = 0; s <= 60; ++s) {
            seen << r.sample(1000LL * s, taken, 0);
            if (kind == QLatin1String("interleave")) taken += (s % 11 == 2 ? 180 * KiB : 0) + 60;
            else if (kind == QLatin1String("control")) taken += (s % 8 == 0 ? 130 * KiB : 0) + 500;
            else if (kind == QLatin1String("small2")) taken += 4 * 500;
            else if (kind == QLatin1String("small1")) taken += 2 * 500;
            else taken += s % 2 ? 12 * KiB : 64 * KiB;
        }
        qInfo("%s, KiB/s: %s", QTest::currentDataTag(), qPrintable(figures(seen)));
        for (int i = from; i < seen.size(); ++i)
            QVERIFY2(qAbs(seen.at(i) - rate) <= rate * band / 100, qPrintable(QStringLiteral("%1 s: ").arg(i) + figures(seen.mid(from))));
    }

    void revR2Traces_data()
    {
        QTest::addColumn<QString>("kind");
        QTest::newRow("180 KiB every 11 s + 60 B every second (requests of a download from the same client)") << QStringLiteral("interleave");
        QTest::newRow("64 KiB/s each second, then 16 KiB/s in 64 KiB steps every 4 s from 20 s") << QStringLiteral("down4");
        QTest::newRow("16 KiB/s in 64 KiB steps every 4 s, then 64 KiB/s each second from 30 s") << QStringLiteral("up4");
        QTest::newRow("64 KiB steps, gaps growing 2, 2.5, 3 ... s") << QStringLiteral("grow");
        QTest::newRow("16 KiB/s steps every 4 s, stop at 30 s, then 200 B every 3 s") << QStringLiteral("trickle");
        QTest::newRow("a real small step after a big one: 64 KiB at even seconds, 12 KiB at odd") << QStringLiteral("split");
    }
    void revR2Traces()
    {
        QFETCH(QString, kind);
        ShownRate r;
        QList<qint64> takenAt;   // cumulative taken at each second
        qint64 taken = 0;
        double nextStep = 0, gapS = 2.0;
        QStringList shown, truth;
        for (int s = 0; s <= 70; ++s) {
            if (kind == QLatin1String("interleave")) {
                if (s % 11 == 3) taken += 180 * KiB;
                taken += 60;
            } else if (kind == QLatin1String("down4")) {
                if (s < 20) taken += 64 * KiB;
                else if (s % 4 == 0) taken += 64 * KiB;
            } else if (kind == QLatin1String("up4")) {
                if (s >= 30) taken += 64 * KiB;
                else if (s % 4 == 0) taken += 64 * KiB;
            } else if (kind == QLatin1String("grow")) {
                if (s >= nextStep) { taken += 64 * KiB; nextStep = s + gapS; gapS += 0.5; }
            } else if (kind == QLatin1String("trickle")) {
                if (s < 30 && s % 4 == 0) taken += 64 * KiB;
                if (s >= 30 && s % 3 == 0) taken += 200;
            } else if (kind == QLatin1String("split")) {
                taken += s % 2 == 0 ? 64 * KiB : 12 * KiB;
            }
            takenAt << taken;
            const qint64 bps = r.sample(1000LL * s, taken, 0);
            shown << QString::number(double(bps) / KiB, 'f', 1);
            const int a = qMax(0, s - 10);
            truth << QString::number(s > 0 ? double(taken - takenAt.at(a)) / KiB / double(s - a) : 0, 'f', 1);
        }
        qInfo("%s\n  shown: %s\n  true:  %s", QTest::currentDataTag(), qPrintable(shown.join(QLatin1Char(' '))), qPrintable(truth.join(QLatin1Char(' '))));
    }

};

QTEST_GUILESS_MAIN(TstShownRate)
#include "tst_shown_rate.moc"
