// SPDX-License-Identifier: GPL-3.0-or-later
// [libgo-618] tasks of the engine that may outlive the object that started them (a drive that does not answer): when
// they go on after it is gone they name nothing of it, and their result is dropped. A fault here shows as a use of
// freed memory (a sanitizer names it; without one it may crash or post to a freed object)
#include "core/engine/identity_check.h"
#include "core/engine/verify_job.h"

#include <QtCore/QFile>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThreadPool>
#include <QtTest/QtTest>

#ifndef Q_OS_WIN
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

using namespace mx;
using namespace mx::engine;

namespace {
struct Hold {
    std::mutex m;
    std::condition_variable cv;
    bool go = false;
    void wait()
    {
        std::unique_lock<std::mutex> l(m);
        cv.wait(l, [this] { return go; });
    }
    void release()
    {
        {
            std::lock_guard<std::mutex> l(m);
            go = true;
        }
        cv.notify_all();
    }
};
} // namespace

class TestTaskLeft : public QObject {
    Q_OBJECT
private slots:
    // checkFile's owner (a Download) does not wait for it at its end: an owner gone before the task posts (its stop
    // flag not seen yet) gets no answer, and the task names nothing of it. With the owner there: answered (the control)
    void identityCheckOutlivesItsOwner()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath(QStringLiteral("Sample Show 01.bin"));
        {
            QFile f(file);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(QByteArray(300000, 'x')), qint64(300000));
        }
        QThreadPool pool;
        pool.setMaxThreadCount(1);
        const auto cancel = std::make_shared<std::atomic<bool>>(false);
        const auto answers = std::make_shared<std::atomic<int>>(0);
        for (const bool gone : {false, true}) {
            const auto hold = std::make_shared<Hold>();
            pool.start([hold] { hold->wait(); });   // the pool's one thread is busy: the check waits behind it
            auto *owner = new QObject;
            checkFile(&pool, owner, file, false, cancel, [answers](const FileCheck &r) {
                if (r.ok) ++*answers;
            });
            if (gone) delete owner;
            hold->release();
            QVERIFY(pool.waitForDone(20000));
            QTest::qWait(100);   // what the task posted is taken
            QCOMPARE(answers->load(), 1);   // the control's answer; none for the owner that went
            if (!gone) delete owner;
        }
    }
    // a whole check (Verify File) whose read waits in the middle of the file when its job ends: ~VerifyJob gives up after
    // its waits and is freed; the read then comes to the file's end. Nothing of the job is named after that (before:
    // the last progress was posted to the freed job)
    void verifyReadOutlivesItsJob()
    {
#ifdef Q_OS_WIN
        QSKIP("a pipe in the file system holds the read here (POSIX)");
#else
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString fifo = dir.filePath(QStringLiteral("Sample Show 02.bin"));
        QVERIFY(mkfifo(QFile::encodeName(fifo).constData(), 0600) == 0);
        const auto hold = std::make_shared<Hold>();
        const auto written = std::make_shared<std::atomic<bool>>(false);
        // 10 MiB (a progress at 8 MiB; whole blocks of the read: the read that waits has nothing of the file yet), then
        // nothing until released, then the end of the file
        std::thread writer([fifo, hold, written] {
            const int fd = ::open(QFile::encodeName(fifo).constData(), O_WRONLY);
            if (fd < 0) return;
            const QByteArray chunk(1024 * 1024, 'y');
            for (int i = 0; i < 10; ++i)
                for (qsizetype at = 0; at < chunk.size();) {
                    const ssize_t n = ::write(fd, chunk.constData() + at, size_t(chunk.size() - at));
                    if (n <= 0) break;
                    at += n;
                }
            *written = true;   // all but what the pipe holds (64 KiB) was taken by the read
            hold->wait();
            ::close(fd);
        });
        QThreadPool pool;
        auto *job = new VerifyJob(&pool, fifo);
        auto progressed = std::make_shared<std::atomic<int>>(0);
        connect(job, &VerifyJob::progress, this, [progressed] { ++*progressed; });
        connect(job, &VerifyJob::wholeChecked, this, [progressed] { *progressed += 1000; });
        job->checkWhole(FileHashes(), 0);
        // the 8 MiB progress came and the 10 MiB were taken: the read waits for more of the file, with nothing of its block
        const bool read = QTest::qWaitFor([&] { return progressed->load() >= 1 && written->load(); }, 20000);
        QTest::qWait(300);   // (the last 64 KiB: before, a job ended while its block came was not seen)
        const int before = progressed->load();
        delete job;   // waits for the read about 5 s, then goes
        hold->release();
        writer.join();
        QVERIFY(pool.waitForDone(20000));
        QTest::qWait(100);
        QVERIFY2(read, "the read did not come to 8 MiB");
        QCOMPARE(progressed->load(), before);
#endif
    }
};

QTEST_GUILESS_MAIN(TestTaskLeft)
#include "tst_task_left.moc"
