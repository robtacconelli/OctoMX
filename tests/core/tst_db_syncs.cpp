// SPDX-License-Identifier: GPL-3.0-or-later
// [i77-618] Issue 77: can a commit of the database on the window's thread wait for a busy disk? Every sync of a file
// (fsync, fdatasync) is made slow here (2 s, the hard disk busy with the checks of a start) by taking the calls of the C
// library in this program (SQLite in Qt's driver calls them through the C library too), and counted per thread. The
// deferred writes are committed on the window's thread (Database::flush, as the engine's and the library's DAOs do);
// the copy of the log into the database runs on a thread of its own (Database::checkpointNow).
#include <QtTest/QtTest>

#include "core/database.h"
#include "core/profile_sweep.h"
#include "mx/background.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QElapsedTimer>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>

#include <thread>

#if defined(Q_OS_LINUX)
#include <dlfcn.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <atomic>

namespace {
std::atomic<int> g_slowMs{0};
std::atomic<int> g_onMain{0}, g_elsewhere{0};
// [dblock-618] a sync made at the idle disk class waits this long (a busy disk serves that class last); the syncs of
// the thread marked as the writer, and those of them at the idle class
std::atomic<int> g_idleSlowMs{0};
std::atomic<int> g_writerSyncs{0}, g_idleSyncs{0};
thread_local bool t_writer = false;

bool idleClass()
{
    const int io = int(syscall(SYS_ioprio_get, 1, int(syscall(SYS_gettid))));
    return io >= 0 && (io >> 13) == 3;
}

bool onMain()
{
    const QCoreApplication *app = QCoreApplication::instance();
    return app && QThread::currentThread() == app->thread();
}

void seam()
{
    if (t_writer) ++g_writerSyncs;
    if (g_idleSlowMs.load() > 0 && idleClass()) {
        ++g_idleSyncs;
        QThread::msleep(ulong(g_idleSlowMs.load()));
    }
    const int ms = g_slowMs.load();
    if (ms <= 0) return;
    if (onMain()) ++g_onMain;
    else ++g_elsewhere;
    QThread::msleep(ulong(ms));
}
} // namespace

extern "C" int fsync(int fd)
{
    using Fn = int (*)(int);
    static const Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "fsync"));
    seam();
    return real(fd);
}

extern "C" int fdatasync(int fd)
{
    using Fn = int (*)(int);
    static const Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "fdatasync"));
    seam();
    return real(fd);
}
#endif

using namespace mx;

class TstDbSyncs : public QObject {
    Q_OBJECT
private slots:
    void commitsOnTheWindowsThreadDoNotSync()
    {
#if !defined(Q_OS_LINUX)
        QSKIP("the C library's calls are taken on Linux");
#else
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath(QStringLiteral("syncs.db"));
        Database db;
        QVERIFY(db.open(file));
        {
            QSqlQuery q(db.db());
            QVERIFY(q.exec(QStringLiteral("PRAGMA synchronous")) && q.next());
            qInfo("synchronous=%d (1: NORMAL), journal in the write-ahead log", q.value(0).toInt());
        }
        g_slowMs.store(2000);
        qint64 longest = 0, total = 0;
        int commits = 0;
        const auto commit = [&] {
            const int c = commits++;
            for (int i = 0; i < 20; ++i)   // what a busy start writes in one flush: rows of downloads and sources
                db.deferWrite([c, i](QSqlDatabase &d) {
                    QSqlQuery q(d);
                    q.prepare(QStringLiteral("INSERT OR REPLACE INTO kv (ns, key, value, updated) VALUES ('syncs', ?, ?, 0)"));
                    q.addBindValue(QStringLiteral("k%1-%2").arg(c).arg(i));
                    q.addBindValue(QByteArray(16 * 1024, char('a' + (c + i) % 26)));
                    q.exec();
                });
            QElapsedTimer t;
            t.start();
            db.flush();   // one commit, here
            longest = qMax(longest, t.elapsed());
            total += t.elapsed();
        };
        for (int c = 0; c < 40; ++c) commit();
        const int before = db.checkpointsDone();
        QElapsedTimer t;
        t.start();
        db.checkpointNow();
        const qint64 askMs = t.elapsed();
        int during = 0;
        while (db.checkpointsDone() == before && t.elapsed() < 60000) {   // the window writes on while the copy runs
            commit();
            ++during;
            QTest::qWait(50);
        }
        QVERIFY(db.checkpointsDone() > before);
        for (int c = 0; c < 10; ++c) commit();   // and after it (the log starts again from its beginning)
        const int mainSyncs = g_onMain.load();
        const int threadSyncs = g_elsewhere.load();
        g_slowMs.store(0);
        qInfo("each sync 2000 ms: %d commits on the window's thread (%d of them while the log was copied), the longest %lld ms "
              "(all %lld ms), syncs there %d; the copy of the log: asked in %lld ms, %d syncs on its thread", commits, during,
              static_cast<long long>(longest), static_cast<long long>(total), mainSyncs, static_cast<long long>(askMs),
              threadSyncs);
        db.close();
        QCOMPARE(mainSyncs, 0);
        QVERIFY2(during > 0, "no commit while the log was copied: the row proves less");
        QVERIFY2(longest < 500, "a commit on the window's thread waited for the disk");
        QVERIFY2(askMs < 100, "the copy of the log was waited for");
        QVERIFY2(threadSyncs > 0, "nothing synced: the row proves nothing");
#endif
    }

    // [dblock-618] the profile sweep's thread is at the idle disk class. The first commit after a copy of the whole log
    // starts the log again and syncs it while it holds SQLite's write lock: at that class, on a busy disk, the sync
    // waited seconds, the window's write waited its 5 s and was lost ("database is locked", the upgrade test). Here a
    // sync at the idle class takes 7 s: the sweep's slices write at the normal class (background::NormalIo), the
    // window's write meanwhile is neither held nor lost
    void idleWriterDoesNotHoldTheWindow()
    {
#if !defined(Q_OS_LINUX)
        QSKIP("the C library's calls are taken on Linux");
#else
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath(QStringLiteral("idle.db"));
        Database db;
        QVERIFY(db.open(file));
        for (int i = 0; i < 50; ++i)
            db.deferWrite([i](QSqlDatabase &d) {
                QSqlQuery q(d);
                q.prepare(QStringLiteral("INSERT OR REPLACE INTO kv (ns, key, value, updated) VALUES ('fill', ?, ?, 0)"));
                q.addBindValue(QString::number(i));
                q.addBindValue(QByteArray(8 * 1024, 'f'));
                q.exec();
            });
        db.flush();
        const int before = db.checkpointsDone();
        db.checkpointNow();   // the whole log copied, nothing written meanwhile: the next writer starts the log again
        QVERIFY(QTest::qWaitFor([&] { return db.checkpointsDone() > before; }, 30000));
        g_idleSlowMs.store(7000);
        std::atomic<bool> done{false};
        QString level;
        bool wrote = false;
        std::thread writer([&] {
            t_writer = true;
            background::lowerThread(background::Level::Idle);
            level = background::threadPriorityText();
            const QString conn = QStringLiteral("idle-writer");
            {
                QSqlDatabase c = Database::openThreadConnection(file, conn);
                wrote = c.isValid() && sweep::inSlices(c, QStringLiteral("INSERT OR REPLACE INTO kv (ns, key, value, updated) VALUES ('swept', ?, 'x', 0)"), 3,
                                                       [](QSqlQuery &q, int i) { q.addBindValue(QString::number(i)); }, nullptr, 0);
            }
            Database::closeThreadConnection(conn);
            done = true;
        });
        // the window writes once the writer syncs at the idle class, or once it is done
        (void)QTest::qWaitFor([&] { return g_idleSyncs.load() > 0 || done.load(); }, 20000);
        QElapsedTimer t;
        t.start();
        bool ok = false;
        db.exec(QStringLiteral("INSERT INTO stats (key,value) VALUES ('window',1) ON CONFLICT(key) DO UPDATE SET value=excluded.value"), {}, &ok);
        const qint64 windowMs = t.elapsed();
        writer.join();
        g_idleSlowMs.store(0);
        int rows = -1;
        {
            QSqlQuery n(db.db());
            if (n.exec(QStringLiteral("SELECT COUNT(*) FROM kv WHERE ns='swept'")) && n.next()) rows = n.value(0).toInt();
        }
        qInfo("writer: %s; its syncs %d, at the idle class %d; the window's write %s in %lld ms; the writer's rows %d",
              qPrintable(level), g_writerSyncs.load(), g_idleSyncs.load(), ok ? "done" : "LOST", static_cast<long long>(windowMs), rows);
        db.close();
        if (!level.contains(QStringLiteral("io idle"))) QSKIP("the idle disk class could not be set here");
        QVERIFY2(g_writerSyncs.load() > 0, "the writer synced nothing: the log did not start again, the row proves nothing");
        QVERIFY(wrote);
        QCOMPARE(rows, 3);
        QCOMPARE(g_idleSyncs.load(), 0);
        QVERIFY2(ok, "the window's write was lost");
        QVERIFY2(windowMs < 1000, "the window's thread waited for the writer's lock");
#endif
    }

    // [dblock-618] another connection holds the write lock for 2 s: the deferred writes wait in their queue (the window's
    // thread is not held: a slice waits 50 ms for the lock at most) and all of them come afterwards, in their order,
    // none twice. Was: each statement waited 5 s for the lock on the window's thread and was lost
    void queueWaitsForTheLock()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString file = dir.filePath(QStringLiteral("queue.db"));
        Database db;
        QVERIFY(db.open(file));
        QVERIFY(QSqlQuery(db.db()).exec(QStringLiteral("CREATE TABLE seq (n INTEGER)")));
        const QString holderName = QStringLiteral("holder");
        int waitLines = 0;
        {
            QSqlDatabase holder = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), holderName);
            holder.setDatabaseName(file);
            QVERIFY(holder.open());
            QVERIFY(QSqlQuery(holder).exec(QStringLiteral("PRAGMA busy_timeout=5000")));
            QVERIFY(QSqlQuery(holder).exec(QStringLiteral("BEGIN IMMEDIATE")));
            QVERIFY(QSqlQuery(holder).exec(QStringLiteral("INSERT INTO kv (ns, key, value, updated) VALUES ('holder', 'k', 'v', 0)")));
            static int *s_lines = nullptr;
            s_lines = &waitLines;
            static QtMessageHandler previous = nullptr;
            previous = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &ctx, const QString &msg) {
                if (msg.contains(QStringLiteral("deferred writes wait"))) ++*s_lines;
                if (previous) previous(type, ctx, msg);
            });
            constexpr int kRows = 200;
            for (int i = 0; i < kRows; ++i)
                db.deferWrite([i](QSqlDatabase &d) {
                    QSqlQuery q(d);
                    q.prepare(QStringLiteral("INSERT INTO seq (n) VALUES (?)"));
                    q.addBindValue(i);
                    if (!q.exec()) qWarning("row %d: %s", i, qPrintable(q.lastError().text()));
                });
            QElapsedTimer held, tick;
            held.start();
            tick.start();
            qint64 longest = 0;
            while (held.elapsed() < 2000) {   // the window turns while the lock is held
                QTest::qWait(5);
                longest = qMax(longest, tick.restart());
            }
            QVERIFY(QSqlQuery(holder).exec(QStringLiteral("COMMIT")));
            QVERIFY(QTest::qWaitFor([&] {
                QSqlQuery c(db.db());
                return c.exec(QStringLiteral("SELECT COUNT(*) FROM seq")) && c.next() && c.value(0).toInt() >= kRows;
            }, 10000));
            qInstallMessageHandler(previous);
            QList<int> got;
            QSqlQuery r(db.db());
            QVERIFY(r.exec(QStringLiteral("SELECT n FROM seq ORDER BY rowid")));
            while (r.next()) got << r.value(0).toInt();
            QList<int> want;
            for (int i = 0; i < kRows; ++i) want << i;
            qInfo("the lock held 2000 ms: the window's longest turn %lld ms, lines of the wait %d, rows %lld", static_cast<long long>(longest),
                  waitLines, static_cast<long long>(got.size()));
            QCOMPARE(got, want);
            QCOMPARE(waitLines, 1);
            QVERIFY2(longest < 300, "the window's thread waited for the lock");
            holder.close();
        }
        QSqlDatabase::removeDatabase(holderName);
        db.close();
    }
};

QTEST_GUILESS_MAIN(TstDbSyncs)
#include "tst_db_syncs.moc"
