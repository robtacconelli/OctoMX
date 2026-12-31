// SPDX-License-Identifier: GPL-3.0-or-later
// [i77] mx/stall_watch.h: a window's thread that stops turning leaves what the threads do in the log, once, and a line
// when it turns again; a loop that turns leaves nothing
#include <QtCore/QCoreApplication>
#include <QtCore/QMutex>
#include <QtCore/QStringList>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtTest/QTest>
#include <QtCore/QElapsedTimer>

#if defined(Q_OS_LINUX)
#include <csignal>
#include <pthread.h>
#endif

#include "mx/stall_watch.h"

namespace {
QMutex g_mutex;
QStringList g_lines;
QtMessageHandler g_previous = nullptr;

void capture(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    if (msg.startsWith(QLatin1String("octomx: "))) {
        QMutexLocker l(&g_mutex);
        g_lines << msg;
    }
    if (g_previous) g_previous(type, ctx, msg);
}

QStringList lines()
{
    QMutexLocker l(&g_mutex);
    return g_lines;
}

// stands the main thread still, as a wait for another thread or the disk does
Q_NEVER_INLINE void standStill(int ms) { QThread::msleep(ulong(ms)); }
} // namespace

class TstStallWatch : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { g_previous = qInstallMessageHandler(capture); }
    void cleanupTestCase() { qInstallMessageHandler(g_previous); }
    void turningLeavesNothing();
    void standingStillIsLogged();
    void stopEndsALookAtOnce();
    void closingIsNoStall();
    void lateAnswerWritesNothing();
};

void TstStallWatch::turningLeavesNothing()
{
    mx::stallwatch::start(1000);   // [i77-618] slow Mac runners
    QTest::qWait(1500);
    QCOMPARE(mx::stallwatch::reports(), 0);
    mx::stallwatch::stop();
    QVERIFY2(lines().isEmpty(), qPrintable(lines().join(QLatin1Char('\n'))));
}

void TstStallWatch::standingStillIsLogged()
{
    mx::stallwatch::start(400);
    QTest::qWait(200);
    QTimer::singleShot(0, [] { standStill(1500); });
    QTest::qWait(100);
    QVERIFY(QTest::qWaitFor([] { return mx::stallwatch::reports() == 1; }, 5000));
    QVERIFY(QTest::qWaitFor([] { return lines().join(QLatin1Char('\n')).contains(QLatin1String("turns again")); }, 5000));
    const int reports = mx::stallwatch::reports();
    mx::stallwatch::stop();
    QCOMPARE(reports, 1);   // once per stall (the next look comes at five times the time)
    const QStringList l = lines();
    const QString all = l.join(QLatin1Char('\n'));
    qInfo("%s", qPrintable(all.left(3000)));
    QVERIFY2(all.contains(QLatin1String("octomx: the window's thread has not turned for ")), qPrintable(all));
    QVERIFY2(all.contains(QLatin1String("octomx: the window's thread turns again: it stood ")), qPrintable(all));
#if defined(Q_OS_LINUX) || defined(Q_OS_MACOS) || (defined(Q_OS_WIN) && (defined(__x86_64__) || defined(_M_X64)))
    QString main;
    for (const QString &s : l)
        if (s.startsWith(QLatin1String("octomx: stall: ")) && s.contains(QLatin1String("the window's thread")))
            main = s;
    QVERIFY2(!main.isEmpty(), qPrintable(all));
    // its frames: module + offset, the module without a folder, the test program among them ([i77-618] Windows: the
    // instruction it stands at only, in the system's sleep)
#if defined(Q_OS_WIN)
    QVERIFY2(main.contains(QLatin1String("+0x")) || main.contains(QLatin1String(": 0x")), qPrintable(main));
#else
    QVERIFY2(main.contains(QLatin1String("tst_stall_watch")), qPrintable(main));
#endif
    QVERIFY2(!main.contains(QLatin1Char('/')) && !main.contains(QLatin1Char('\\')), qPrintable(main));
#endif
#if defined(Q_OS_LINUX)
    QVERIFY2(main.contains(QLatin1String("system call ")), qPrintable(main));
    int threads = 0;
    for (const QString &s : l) threads += s.startsWith(QLatin1String("octomx: stall: thread ")) ? 1 : 0;
    QVERIFY2(threads >= 2, qPrintable(all));   // every thread of the process, the watch's own too
#endif
}

// [i77-618] a window's thread that cannot answer (its signal blocked, as a thread in a disk wait answers only when the
// wait ends): the look waits for it up to 1.5 s, and a stop() meanwhile ends that wait at once (a user who quits right
// after a freeze does not wait for the look); the other threads get no signal at all
void TstStallWatch::stopEndsALookAtOnce()
{
#if defined(Q_OS_LINUX)
    {
        QMutexLocker l(&g_mutex);
        g_lines.clear();
    }
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGRTMIN + 7);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    mx::stallwatch::start(300);
    QTest::qWait(100);
    standStill(800);   // the look starts at 300 ms and waits for an answer that does not come
    QElapsedTimer t;
    t.start();
    mx::stallwatch::stop();
    const qint64 stopMs = t.elapsed();
    sigset_t pending;
    sigpending(&pending);
    const bool asked = sigismember(&pending, SIGRTMIN + 7);
    if (asked) {   // take the signal that waits, with its handler gone quiet (nobody is asked now)
        struct timespec zero = {0, 0};
        sigtimedwait(&block, nullptr, &zero);
    }
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    qInfo("stop() during the look took %lld ms; the window's thread was asked: %d", static_cast<long long>(stopMs), int(asked));
    QVERIFY(asked);
    QVERIFY2(stopMs < 400, qPrintable(QString::number(stopMs)));
#else
    QSKIP("Linux: the look by signal");
#endif
}

// [i77-618] the close is no stall: once the application is about to quit (aboutToQuit, as main()'s end and the session's
// end send it), a window's thread that stands still while the core saves leaves no report
void TstStallWatch::closingIsNoStall()
{
    {
        QMutexLocker l(&g_mutex);
        g_lines.clear();
    }
    mx::stallwatch::start(300);
    QTest::qWait(100);
    QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit", Qt::DirectConnection));
    standStill(1200);
    QTest::qWait(200);
    const int reports = mx::stallwatch::reports();
    mx::stallwatch::stop();
    QCOMPARE(reports, 0);
    QVERIFY2(lines().isEmpty(), qPrintable(lines().join(QLatin1Char('\n'))));
}

// [i77-618] S1: the window's thread answers the look only after the watch gave up on it (its signal blocked, as a thread
// in a wait of the kernel answers only when the wait ends): that late answer writes nothing (the frames of a later look
// are not mixed with it), and the report said the thread did not answer
void TstStallWatch::lateAnswerWritesNothing()
{
#if defined(Q_OS_LINUX)
    {
        QMutexLocker l(&g_mutex);
        g_lines.clear();
    }
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGRTMIN + 7);
    pthread_sigmask(SIG_BLOCK, &block, &old);
    const int lateBefore = mx::stallwatch::lateAnswers();
    mx::stallwatch::start(300);
    QTest::qWait(100);
    standStill(2600);   // the look at 300 ms waits 1.5 s for an answer that does not come, and gives up
    const int reports = mx::stallwatch::reports();
    mx::stallwatch::stop();
    pthread_sigmask(SIG_SETMASK, &old, nullptr);   // the answer now, late: its handler runs here
    const int late = mx::stallwatch::lateAnswers() - lateBefore;
    const QString all = lines().join(QLatin1Char('\n'));
    const int looks = int(all.count(QLatin1String("octomx: the window's thread has not turned")));
    qInfo("reports %d (looks %d), late answers %d", reports, looks, late);
    QVERIFY(reports >= 1);
    QVERIFY2(all.count(QLatin1String("(no answer: it waits in the system)")) == looks, qPrintable(all));
    QCOMPARE(late, looks);   // each look's signal came late, and each one wrote nothing
#else
    QSKIP("Linux: the look by signal");
#endif
}

QTEST_GUILESS_MAIN(TstStallWatch)
#include "tst_stall_watch.moc"
