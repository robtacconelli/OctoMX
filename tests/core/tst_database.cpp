// SPDX-License-Identifier: GPL-3.0-or-later
#include <QtTest/QtTest>

#include "core/dao.h"
#include "core/database.h"
#include "mx/services.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTimer>

#include <time.h>
#include <QtSql/QSqlQuery>

using namespace mx;

namespace {
QByteArray h(char c, int n) { return QByteArray(n, c); }
}

class TestDatabase : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    QString path() const { return m_dir.filePath(QStringLiteral("octomx.db")); }

private slots:
    void migrations()
    {
        Database db;
        QString err;
        QVERIFY2(db.open(path(), &err), qPrintable(err));
        QCOMPARE(db.schemaVersion(), Database::latestSchemaVersion());
        QSqlQuery q(db.db());
        QVERIFY(q.exec(QStringLiteral("PRAGMA journal_mode")) && q.next());
        QCOMPARE(q.value(0).toString().toLower(), QStringLiteral("wal"));
        QVERIFY(q.exec(QStringLiteral("PRAGMA foreign_keys")) && q.next());
        QCOMPARE(q.value(0).toInt(), 1);
        for (const char *t : {"downloads", "download_sources", "shared_folders", "library_excluded", "library_files",
                              "hash_links", "hotlist", "ignore_list", "search_history", "chat_favourites", "kv", "stats"}) {
            QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM %1").arg(QLatin1String(t))));
        }
        db.close();
        // reopening an up-to-date database is a no-op
        Database again;
        QVERIFY(again.open(path()));
        QCOMPARE(again.schemaVersion(), Database::latestSchemaVersion());
    }

    // [hashkeep-618] (the review of round 2) the first migration that ALTERs a table of existing profiles (v1 -> v2: the library's UTC
    // offset columns). When it cannot run now (the file read-only: a profile on a medium mounted read-only, rights
    // taken away; another program holding a write lock for longer than the busy timeout: a database browser, a backup
    // tool, an antivirus on Windows; a full disk), the profile must not be taken for a damaged one: today open() sets
    // it aside as .bad and, the .bak being v1 too, starts a NEW database (every hash, download and setting of the
    // library gone: the whole library read again)
    void migrationRefusedKeepsTheProfile_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addRow("v1 file read-only") << 0;
        QTest::addRow("v1 file write-locked by another program") << 1;
        QTest::addRow("v1 file in WAL, another program writing for longer than the busy timeout") << 2;
    }
    void migrationRefusedKeepsTheProfile()
    {
        QFETCH(int, kind);
        QTemporaryDir dir;
        const QString p = dir.filePath(QStringLiteral("octomx.db"));
        LibraryRecord r;
        r.path = QStringLiteral("/share/Sample Show.mkv");
        r.size = 1000;
        r.mtimeMs = 42;
        r.hashes.ed2k = h('1', 16);
        {
            Database db;
            QVERIFY(db.open(p));
            LibraryDao(&db).store(r);
            db.flush();
            db.close();
        }
        QFile::remove(p + QStringLiteral(".bak"));   // a profile whose last good copy is of v1 too: none here
        {   // back to a profile of version 1 (6.17)
            QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("rev-v1"));
            raw.setDatabaseName(p);
            QVERIFY(raw.open());
            QSqlQuery q(raw);
            QVERIFY(q.exec(QStringLiteral("ALTER TABLE library_files DROP COLUMN utc_offset_at")));
            QVERIFY(q.exec(QStringLiteral("ALTER TABLE library_files DROP COLUMN utc_offset")));
            QVERIFY(q.exec(QStringLiteral("PRAGMA user_version=1")));
            if (kind != 2) q.exec(QStringLiteral("PRAGMA journal_mode=DELETE"));
            q.finish();
            raw.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("rev-v1"));
        QSqlDatabase lock;
        if (kind == 0) {
            QVERIFY(QFile::setPermissions(p, QFile::ReadOwner | QFile::ReadGroup | QFile::ReadOther));
        } else {
            lock = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("rev-lock"));
            lock.setDatabaseName(p);
            QVERIFY(lock.open());
            QVERIFY(QSqlQuery(lock).exec(kind == 1 ? QStringLiteral("BEGIN EXCLUSIVE") : QStringLiteral("BEGIN IMMEDIATE")));
        }
        auto bytes = [&] {
            QFile f(p);
            return f.open(QIODevice::ReadOnly) ? QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha1) : QByteArray();
        };
        const QByteArray before = bytes();
        const QStringList filesBefore = QDir(dir.path()).entryList(QDir::Files);
        bool ok = false;
        QElapsedTimer took;
        took.start();
        {
            // round 4: a session that cannot write would store nothing: the open fails in every kind (a read-only file:
            // the migration step and the one write of the open; a lock: after the retries), nothing set aside
            Database db;
            QString err;
            ok = db.open(p, &err);
            qInfo("open: %s (%s), recovered: %d, %lld ms", ok ? "yes" : "no", qPrintable(err), int(db.recovered()),
                  took.elapsed());
            QCOMPARE(db.recovered(), Database::NotNeeded);
            QVERIFY(!ok);
            if (kind != 0) QVERIFY(took.elapsed() >= Database::kBusyRetryMs);
        }
        if (kind != 0) {
            QSqlQuery(lock).exec(QStringLiteral("ROLLBACK"));
            lock.close();
            lock = QSqlDatabase();
            QSqlDatabase::removeDatabase(QStringLiteral("rev-lock"));
        }
        QCOMPARE(bytes(), before);
        if (kind == 0) QCOMPARE(QDir(dir.path()).entryList(QDir::Files), filesBefore);   // no -wal, -shm left beside it
        QFile::setPermissions(p, QFile::ReadOwner | QFile::WriteOwner);
        const bool setAside = QFileInfo::exists(p + QStringLiteral(".bad"));
        QVERIFY(!setAside);
        Database later;   // the next start, the obstacle gone: the hashes are there, and schema 2
        QVERIFY(later.open(p));
        QVERIFY(LibraryDao(&later).lookup(r.path, r.size, r.mtimeMs, nullptr));
        QCOMPARE(later.schemaVersion(), Database::latestSchemaVersion());
        QVERIFY(later.libraryOffsets());
    }

    // [hashkeep-618] (the review of round 3) a profile whose database file is read-only (rights taken away, a copy from a read-only medium)
    // in a folder that can be written: SQLite opens it (WAL: -wal and -shm are made beside it) and reads it, and every
    // write fails. The start's look (main.cpp: "never run with empty lists, never read files without storing them")
    // must stop the program: here it passes, the program runs, stores nothing (every start reads the whole library
    // again, downloads and choices are lost at the end). Schema 2 and schema 1 (whose migration is "left for later")
    void readOnlyProfileStopsTheStart_data()
    {
        QTest::addColumn<bool>("v1");
        QTest::addRow("schema 2, read-only file") << false;
        QTest::addRow("schema 1, read-only file") << true;
    }
    void readOnlyProfileStopsTheStart()
    {
        QFETCH(bool, v1);
        QTemporaryDir dir;
        const QString p = dir.filePath(QStringLiteral("octomx.db"));
        {
            Database db;
            QVERIFY(db.open(p));
            LibraryRecord r;
            r.path = QStringLiteral("/share/Sample Show.mkv");
            r.size = 1000;
            r.mtimeMs = 42;
            r.hashes.ed2k = h('3', 16);
            LibraryDao(&db).store(r);
            db.flush();
            db.close();
        }
        if (v1) {
            QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("ro-v1"));
            raw.setDatabaseName(p);
            QVERIFY(raw.open());
            QSqlQuery q(raw);
            QVERIFY(q.exec(QStringLiteral("ALTER TABLE library_files DROP COLUMN utc_offset_at")));
            QVERIFY(q.exec(QStringLiteral("ALTER TABLE library_files DROP COLUMN utc_offset")));
            QVERIFY(q.exec(QStringLiteral("PRAGMA user_version=1")));
            q.finish();
            raw.close();
            QSqlDatabase::removeDatabase(QStringLiteral("ro-v1"));
        }
        const QStringList filesBefore = QDir(dir.path()).entryList(QDir::Files);
        QByteArray before;
        {
            QFile f(p);
            QVERIFY(f.open(QIODevice::ReadOnly));
            before = QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha1);
        }
        QVERIFY(QFile::setPermissions(p, QFile::ReadOwner | QFile::ReadGroup | QFile::ReadOther));
        QString reason;
        const QString said = mx::databaseCannotOpen(dir.path(), &reason);
        bool writes = false, opened = false;
        {
            Database db;
            if ((opened = db.open(p, nullptr, 0))) {
                QSqlQuery q(db.db());
                writes = q.exec(QStringLiteral("INSERT OR REPLACE INTO kv (ns, key, value, updated) VALUES ('t', 't', 'x', 1)"));
                qInfo("opened read-only profile; a write: %s", writes ? "ok" : qPrintable(q.lastError().text()));
            }
        }
        QFile::setPermissions(p, QFile::ReadOwner | QFile::WriteOwner);
        qInfo("start's look said: '%s' (%s)", qPrintable(said), qPrintable(reason));
        QVERIFY(!QFileInfo::exists(p + QStringLiteral(".bad")));
        QCOMPARE(said, QDir::toNativeSeparators(p));
        QVERIFY(!opened);   // nor a second open (the core's)
        QVERIFY(!writes);
        {
            QFile f(p);
            QVERIFY(f.open(QIODevice::ReadOnly));
            QCOMPARE(QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha1), before);
        }
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files), filesBefore);   // no -wal, -shm left beside it
        Database later;   // writable again: it opens, schema 2, its row there
        QVERIFY(later.open(p, nullptr, 0));
        QCOMPARE(later.schemaVersion(), Database::latestSchemaVersion());
        QVERIFY(LibraryDao(&later).lookup(QStringLiteral("/share/Sample Show.mkv"), 1000, 42, nullptr));
    }

    // [hashkeep-618] round 6: the empty -wal a clean stop leaves (6.17 does) beside a database made read-only: SQLite gives
    // it the database's mode. Refused; the user makes the database writable as the message says: the FIRST start after
    // that opens. A read-only -wal that holds bytes is never touched: refused, its bytes as they were
    void readOnlyEmptyLogAfterwards()
    {
        QTemporaryDir dir;
        const QString p = dir.filePath(QStringLiteral("octomx.db")), wal = p + QStringLiteral("-wal");
        {
            Database db;
            QVERIFY(db.open(p));
            KvStore(&db).put(QStringLiteral("t"), QStringLiteral("k"), QByteArray("v"));
            db.flush();
            db.close();
        }
        if (!QFileInfo::exists(wal)) {   // as 6.17's clean stop leaves it
            QFile f(wal);
            QVERIFY(f.open(QIODevice::WriteOnly));
        }
        QCOMPARE(QFileInfo(wal).size(), 0);
        const QFile::Permissions rw = QFile::ReadOwner | QFile::WriteOwner, ro = QFile::ReadOwner | QFile::ReadGroup | QFile::ReadOther;
        QVERIFY(QFile::setPermissions(p, ro));
        QCOMPARE(mx::databaseCannotOpen(dir.path()), QDir::toNativeSeparators(p));
        qInfo("the empty -wal after the refused start: %s", QFileInfo(wal).isWritable() ? "writable" : "read-only");
        QVERIFY(QFile::setPermissions(p, rw));
        QVERIFY(QFile::setPermissions(wal, ro));   // what SQLite does (whether it did above or not)
        QCOMPARE(mx::databaseCannotOpen(dir.path()), QString());   // the first start after the user's change
        {
            Database db;
            QVERIFY(db.open(p, nullptr, 0));
            QCOMPARE(KvStore(&db).get(QStringLiteral("t"), QStringLiteral("k")), QByteArray("v"));
            QVERIFY(KvStore(&db).put(QStringLiteral("t"), QStringLiteral("k2"), QByteArray("w")));
            db.close();
        }
        // a read-only -wal with bytes in it: not touched
        QFile::remove(p + QStringLiteral("-shm"));
        {
            QFile f(wal);
            QVERIFY(QFile::setPermissions(wal, rw) || !f.exists());
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(4096, 'W'));
        }
        QVERIFY(QFile::setPermissions(wal, ro));
        QCOMPARE(mx::databaseCannotOpen(dir.path()), QDir::toNativeSeparators(p));
        QCOMPARE(QFileInfo(wal).size(), 4096);
        QVERIFY(!QFileInfo(wal).isWritable());
        QVERIFY(!QFileInfo::exists(p + QStringLiteral(".bad")));
        QFile::setPermissions(wal, rw);
    }

    // [hashkeep-618] (the review of round 3) what is damage and what is not: a file of garbage (NOTADB) is set aside (a new database); a
    // directory where the file should be (CANTOPEN) and an empty file (a valid empty database in SQLite) are not
    void damageOrNot()
    {
        {
            QTemporaryDir dir;
            const QString p = dir.filePath(QStringLiteral("octomx.db"));
            QFile f(p);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(8192, 'G'));
            f.close();
            Database db;
            QVERIFY(db.open(p, nullptr, 0));
            QVERIFY(QFileInfo::exists(p + QStringLiteral(".bad")));
            QCOMPARE(db.recovered(), Database::Fresh);
        }
        {
            QTemporaryDir dir;
            const QString p = dir.filePath(QStringLiteral("octomx.db"));
            QVERIFY(QDir().mkpath(p));
            QString reason;
            QCOMPARE(mx::databaseCannotOpen(dir.path(), &reason), QDir::toNativeSeparators(p));
            QVERIFY(!QFileInfo::exists(p + QStringLiteral(".bad")));
            QVERIFY(QFileInfo(p).isDir());
        }
        {
            QTemporaryDir dir;
            const QString p = dir.filePath(QStringLiteral("octomx.db"));
            QFile f(p);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.close();
            Database db;
            QVERIFY(db.open(p, nullptr, 0));
            QCOMPARE(db.recovered(), Database::NotNeeded);
            QCOMPARE(db.schemaVersion(), Database::latestSchemaVersion());
        }
    }

    // [hashkeep-618] round 4 (the review of round 3): the core's open right after the start's look in the same process
    // does not run quick_check again (one full read of the file at a start); a later open does, and so does one after
    // the file changed since the look. The look writes no .bak, the core's close exactly one
    void lookCheckedOnce()
    {
        QTemporaryDir dir;
        const QString p = dir.filePath(QStringLiteral("octomx.db"));
        {
            Database db;
            QVERIFY(db.open(p));
            KvStore(&db).put(QStringLiteral("t"), QStringLiteral("k"), QByteArray("v"));
            db.flush();
            db.close();
        }
        QFile::remove(p + QStringLiteral(".bak"));
        QCOMPARE(mx::databaseCannotOpen(dir.path()), QString());
        QVERIFY(!QFileInfo::exists(p + QStringLiteral(".bak")));
        int n = Database::quickChecksForTest();
        {
            Database db;
            QVERIFY(db.open(p));
            QCOMPARE(Database::quickChecksForTest(), n);   // skipped
            QCOMPARE(KvStore(&db).get(QStringLiteral("t"), QStringLiteral("k")), QByteArray("v"));
            db.close();
        }
        QVERIFY(QFileInfo::exists(p + QStringLiteral(".bak")));
        {
            Database db;
            QVERIFY(db.open(p));
            QCOMPARE(Database::quickChecksForTest(), n + 1);   // a later open: checked
        }
        QCOMPARE(mx::databaseCannotOpen(dir.path()), QString());
        n = Database::quickChecksForTest();
        {   // changed after the look (another program, a copy put back): checked
            QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("look-chg"));
            raw.setDatabaseName(p);
            QVERIFY(raw.open());
            QVERIFY(QSqlQuery(raw).exec(QStringLiteral("INSERT OR REPLACE INTO kv (ns, key, value, updated) VALUES ('t', 'x', 'y', 1)")));
            raw.close();
            raw = QSqlDatabase();
            QSqlDatabase::removeDatabase(QStringLiteral("look-chg"));
        }
        Database db;
        QVERIFY(db.open(p));
        QCOMPARE(Database::quickChecksForTest(), n + 1);
    }

    // [hashkeep-618] round 3: the start's look at the database (main.cpp, before the core is made). Held by another
    // program for longer than the retries: "cannot open" within about 35 s, the file's bytes as they were, nothing set
    // aside, no new database; a healthy one: nothing said, no copy written by the look
    void startStopsOnALockedDatabase()
    {
        QTemporaryDir dir;
        const QString p = dir.filePath(QStringLiteral("octomx.db"));
        LibraryRecord r;
        r.path = QStringLiteral("/share/Sample Show.mkv");
        r.size = 1000;
        r.mtimeMs = 42;
        r.hashes.ed2k = h('2', 16);
        {
            Database db;
            QVERIFY(db.open(p));
            LibraryDao(&db).store(r);
            db.flush();
            QSqlQuery(db.db()).exec(QStringLiteral("PRAGMA journal_mode=DELETE"));   // a lock that keeps readers out
            db.close();
        }
        QFile::remove(p + QStringLiteral(".bak"));
        QVERIFY(mx::databaseCannotOpen(dir.path()).isEmpty());   // healthy: opens
        QVERIFY(!QFileInfo::exists(p + QStringLiteral(".bak")));
        auto bytes = [&] {
            QFile f(p);
            return f.open(QIODevice::ReadOnly) ? QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha1) : QByteArray();
        };
        {
            QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("start-mode"));
            raw.setDatabaseName(p);
            QVERIFY(raw.open());
            QSqlQuery(raw).exec(QStringLiteral("PRAGMA journal_mode=DELETE"));
            raw.close();
        }
        QSqlDatabase::removeDatabase(QStringLiteral("start-mode"));
        const QByteArray before = bytes();
        QVERIFY(!before.isEmpty());
        const QStringList filesBefore = QDir(dir.path()).entryList(QDir::Files);
        QSqlDatabase lock = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), QStringLiteral("start-lock"));
        lock.setDatabaseName(p);
        QVERIFY(lock.open());
        QVERIFY(QSqlQuery(lock).exec(QStringLiteral("BEGIN EXCLUSIVE")));
        QElapsedTimer t;
        t.start();
        QString reason;
        const QString said = mx::databaseCannotOpen(dir.path(), &reason);
        const qint64 took = t.elapsed();
        QSqlQuery(lock).exec(QStringLiteral("ROLLBACK"));
        lock.close();
        lock = QSqlDatabase();
        QSqlDatabase::removeDatabase(QStringLiteral("start-lock"));
        qInfo("said: %s (%s) after %lld ms", qPrintable(said), qPrintable(reason), took);
        QCOMPARE(said, QDir::toNativeSeparators(p));
        QVERIFY(!reason.isEmpty());
        // [mac-618] one try is three statements that each wait SQLite's busy timeout (5 s), and SQLite counts the sleeps it
        // asked for, not the clock: 15 s a try on Linux, 23 and 28 s on the x86_64 and arm64 Mac runners, whose sleeps are
        // late (46.6 and 57.1 s in all). A try that starts just under kBusyRetryMs is the last
#ifdef Q_OS_MACOS
        const int lastTryMs = 40000;
#else
        const int lastTryMs = 10000;
#endif
        QVERIFY2(took >= Database::kBusyRetryMs && took < Database::kBusyRetryMs + lastTryMs, qPrintable(QStringLiteral("%1 ms").arg(took)));
        QCOMPARE(bytes(), before);
        QVERIFY(!QFileInfo::exists(p + QStringLiteral(".bad")));
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files), filesBefore);
        Database later;   // the lock gone: the same database, its rows
        QVERIFY(later.open(p));
        QCOMPARE(later.recovered(), Database::NotNeeded);
        QVERIFY(LibraryDao(&later).lookup(r.path, r.size, r.mtimeMs, nullptr));
    }

    // [freeze-611] the timer's flush of many deferred rows runs in slices of about 8 ms, each in a transaction of its
    // own, in their order; the event loop runs between them (one batch of 5,004 rows held the main thread 75 to 84 ms
    // of processor time, more with its commit on a busy disk); flush() still runs all of it at once
    void deferredWritesInSlices()
    {
        Database db;
        QVERIFY(db.open(m_dir.filePath(QStringLiteral("slices.db"))));   // a database of its own: the others count rows
        DownloadsDao dao(&db);
        const int rows = 4000;
        QVERIFY(db.transaction([&](QSqlDatabase &) {
            for (int i = 0; i < rows; ++i) {
                DownloadRecord r;
                r.id = QStringLiteral("s%1").arg(i);
                r.name = QStringLiteral("Meadow Sample %1.bin").arg(i);
                r.size = 1000 + i;
                if (!dao.upsert(r)) return false;
            }
            return true;
        }));
        for (int round = 0; round < 3; ++round)   // three updates of every row: the last one wins
            for (int i = 0; i < rows; ++i) {
                dao.updateProgress(QStringLiteral("s%1").arg(i), 4, qint64(round) * 100 + i, QStringLiteral("Downloading"));
                dao.setEngineState(QStringLiteral("s%1").arg(i), QByteArray(512, char('a' + round)));
            }
        // processor time of this thread between two turns of the event loop (a wait for the disk is not counted: the
        // test's disk may be busy)
        const auto cpuMs = [] {
            timespec ts{};
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
            return qint64(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
        };
        QElapsedTimer all;
        const qint64 cpu0 = cpuMs();
        int ticks = 0;
        qint64 longest = 0, last = cpu0;
        QTimer tick;
        connect(&tick, &QTimer::timeout, this, [&] {
            const qint64 now = cpuMs();
            longest = qMax(longest, now - last);
            last = now;
            ++ticks;
        });
        all.start();
        tick.start(0);
        DownloadRecord g;
        while (all.elapsed() < 60000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
            if (dao.get(QStringLiteral("s%1").arg(rows - 1), &g) && g.done == 200 + rows - 1) break;
        }
        tick.stop();
        longest = qMax(longest, cpuMs() - last);   // the last gap: the turn that ran the last slice
        QVERIFY2(g.done == 200 + rows - 1, "the queued writes were not all run");
        qInfo("24,000 deferred writes in %lld ms (%lld ms of processor time), at most %lld ms of it between two turns of the event loop (%d turns)",
              all.elapsed(), cpuMs() - cpu0, longest, ticks);
#ifdef Q_OS_MACOS
        constexpr qint64 limit = 150;   // an Intel Mac runner took 56 ms once; the strict limit holds the same code elsewhere
#else
        constexpr qint64 limit = 40;
#endif
        QVERIFY2(longest < limit, qPrintable(QStringLiteral("%1 ms of processor time without a turn of the event loop").arg(longest)));
        for (int i = 0; i < rows; i += 397) {
            QVERIFY(dao.get(QStringLiteral("s%1").arg(i), &g));
            QCOMPARE(g.done, 200 + i);
            QCOMPARE(g.engineState, QByteArray(512, 'c'));
        }
        // flush(): everything at once
        for (int i = 0; i < rows; ++i) dao.updateProgress(QStringLiteral("s%1").arg(i), 5, 9, QStringLiteral("Paused"));
        db.flush();
        QVERIFY(dao.get(QStringLiteral("s%1").arg(rows - 1), &g));
        QCOMPARE(g.done, 9);
    }

    // [freeze-611] while the window says a menu is open, the timer's writes wait, each queue at most 10 s; flush() does not
    // [i77-618] the main connection never copies the write-ahead log into the database (that copy and its fsyncs ran in a
    // commit on the window's thread each time the log passed 1,000 pages): the log grows over 12 commits of 1 MB, and the
    // copy made by checkpointNow() on its own thread takes all of it
    void walIsCopiedOffTheWindowsThread()
    {
        const QString file = m_dir.filePath(QStringLiteral("wal.db"));
        Database db;
        QVERIFY(db.open(file));
        {
            QSqlQuery q(db.db());
            QVERIFY(q.exec(QStringLiteral("PRAGMA wal_autocheckpoint")) && q.next());
            QCOMPARE(q.value(0).toInt(), 0);
        }
        for (int c = 0; c < 12; ++c) {
            for (int i = 0; i < 8; ++i)
                db.deferWrite([c, i](QSqlDatabase &d) {
                    QSqlQuery q(d);
                    q.prepare(QStringLiteral("INSERT OR REPLACE INTO kv (ns, key, value, updated) VALUES ('walrow', ?, ?, 0)"));
                    q.addBindValue(QStringLiteral("k%1-%2").arg(c).arg(i));
                    q.addBindValue(QByteArray(128 * 1024, char('a' + (c + i) % 26)));
                    q.exec();
                });
            db.flush();   // one commit
        }
        const qint64 wal = QFileInfo(file + QStringLiteral("-wal")).size();
        qInfo("write-ahead log after 12 commits of 1 MB: %lld bytes", static_cast<long long>(wal));
        QVERIFY2(wal > 9 * 1024 * 1024, "the main connection copied the log into the database (in a commit)");
        const int before = db.checkpointsDone();
        db.checkpointNow();
        QVERIFY(QTest::qWaitFor([&] { return db.checkpointsDone() > before; }, 30000));
        {
            QSqlDatabase other = Database::openThreadConnection(file, QStringLiteral("walrow-look"));
            QVERIFY(other.isOpen());
            QSqlQuery q(other);
            QVERIFY(q.exec(QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)")) && q.next());
            qInfo("pages in the log %d, copied %d", q.value(1).toInt(), q.value(2).toInt());
            QVERIFY(q.value(1).toInt() > 2500);
            QCOMPARE(q.value(2).toInt(), q.value(1).toInt());
            QVERIFY(q.exec(QStringLiteral("SELECT COUNT(*) FROM kv WHERE ns='walrow'")) && q.next());
            QCOMPARE(q.value(0).toInt(), 96);
        }
        Database::closeThreadConnection(QStringLiteral("walrow-look"));
        db.close();
    }

    void deferredWritesWaitForAnOpenMenu()
    {
        Database db;
        QVERIFY(db.open(m_dir.filePath(QStringLiteral("menu.db"))));
        DownloadsDao dao(&db);
        DownloadRecord r;
        r.id = QStringLiteral("m1");
        r.name = QStringLiteral("Harbor Lights.bin");
        r.size = 1000;
        QVERIFY(dao.upsert(r));
        bool menuOpen = true;
        db.setWaitWhile([&] { return menuOpen; });
        DownloadRecord g;
        const auto done = [&] { return dao.get(QStringLiteral("m1"), &g) ? g.done : -1; };
        dao.updateProgress(QStringLiteral("m1"), 4, 11, QStringLiteral("Downloading"));
        QTest::qWait(1500);
        QCOMPARE(done(), qint64(0));   // waits while the menu is open
        menuOpen = false;
        QTRY_COMPARE_WITH_TIMEOUT(done(), qint64(11), 1000);   // and runs once it is closed
        // a menu that stays open: at most 10 s
        menuOpen = true;
        QElapsedTimer t;
        t.start();
        dao.updateProgress(QStringLiteral("m1"), 4, 22, QStringLiteral("Downloading"));
        QTRY_COMPARE_WITH_TIMEOUT(done(), qint64(22), 20000);
        qInfo("written %lld ms after it was queued, the menu open all the time", t.elapsed());
        QVERIFY2(t.elapsed() >= Database::kWaitMaxMs, qPrintable(QString::number(t.elapsed())));
        // the next queue waits again; flush() does not wait
        dao.updateProgress(QStringLiteral("m1"), 4, 33, QStringLiteral("Downloading"));
        QTest::qWait(1000);
        QCOMPARE(done(), qint64(22));
        db.flush();
        QCOMPARE(done(), qint64(33));
    }

    void downloads()
    {
        Database db;
        QVERIFY(db.open(path()));
        DownloadsDao dao(&db);
        DownloadRecord r;
        r.id = QStringLiteral("d1");
        r.name = QStringLiteral("ubuntu.iso");
        r.size = 123456789;
        r.hashes.ed2k = h('e', 16);
        r.hashes.btih = h('b', 20);
        r.hashes.btFileIndex = 2;
        r.state = 4;
        r.wantedFiles = {0, 2, 5};
        r.isBundle = true;
        r.files = {BundleFile{QStringLiteral("a/b.txt"), 10, 0}, BundleFile{QStringLiteral("c.iso"), 20, 1}};
        r.engineState = QByteArray("\x00\x01state", 7);
        r.added = QDateTime::fromMSecsSinceEpoch(1700000000000);
        QVERIFY(dao.upsert(r));

        DownloadRecord g;
        QVERIFY(dao.get(QStringLiteral("d1"), &g));
        QCOMPARE(g.name, r.name);
        QCOMPARE(g.size, r.size);
        QCOMPARE(g.hashes.ed2k, r.hashes.ed2k);
        QCOMPARE(g.hashes.btFileIndex, 2);
        QCOMPARE(g.wantedFiles, r.wantedFiles);
        QCOMPARE(g.files.size(), 2);
        QCOMPARE(g.files.at(0).path, QStringLiteral("a/b.txt"));
        QCOMPARE(g.engineState, r.engineState);
        QCOMPARE(g.added, r.added);

        // deferred progress update becomes visible after flush
        dao.updateProgress(QStringLiteral("d1"), 7, 5000, QStringLiteral("Verifying..."));
        db.flush();
        QVERIFY(dao.get(QStringLiteral("d1"), &g));
        QCOMPARE(g.state, 7);
        QCOMPARE(g.done, 5000);
        dao.setEngineState(QStringLiteral("d1"), QByteArray("new"));
        db.flush();
        QVERIFY(dao.get(QStringLiteral("d1"), &g));
        QCOMPARE(g.engineState, QByteArray("new"));

        // lookup by any hash
        FileHashes q;
        q.ed2k = h('e', 16);
        QVERIFY(dao.findByHashes(q, &g));
        QCOMPARE(g.id, QStringLiteral("d1"));
        q.ed2k = h('x', 16);
        QVERIFY(!dao.findByHashes(q, nullptr));

        // sources + cascade
        SearchSource s1;
        s1.net = Net::ED2K;
        s1.user.id = QStringLiteral("1.2.3.4:4662");
        s1.user.name = QStringLiteral("peer");
        s1.uri = QStringLiteral("ed2k://x");
        s1.connection = QStringLiteral("DSL");
        s1.extra.insert(QStringLiteral("k"), 5);
        SearchSource s2;
        s2.net = Net::BitTorrent;
        s2.uri = QStringLiteral("magnet:?xt=urn:btih:abc");
        QVERIFY(dao.addSources(QStringLiteral("d1"), {s1, s2}));
        QVERIFY(dao.addSources(QStringLiteral("d1"), {s1}));     // refresh, no duplicate
        QList<SourceRecord> src = dao.sources(QStringLiteral("d1"));
        QCOMPARE(src.size(), 2);
        QCOMPARE(src.at(0).source.connection, QStringLiteral("DSL"));
        QCOMPARE(src.at(0).source.extra.value(QStringLiteral("k")).toInt(), 5);
        QCOMPARE(src.at(0).source.user.name, QStringLiteral("peer"));
        QVERIFY(dao.remove(QStringLiteral("d1")));
        QCOMPARE(dao.sources(QStringLiteral("d1")).size(), 0);  // ON DELETE CASCADE
        QCOMPARE(dao.all().size(), 0);
    }

    void libraryCache()
    {
        Database db;
        QVERIFY(db.open(path()));
        LibraryDao dao(&db);
        QVERIFY(dao.addFolder(QStringLiteral("/music"), true));
        QVERIFY(dao.addFolder(QStringLiteral("/video"), false));
        QCOMPARE(dao.folders().size(), 2);
        QVERIFY(dao.removeFolder(QStringLiteral("/video")));
        QCOMPARE(dao.folders().size(), 1);
        QVERIFY(dao.setExcluded(QStringLiteral("/music/secret.mp3"), true));
        QCOMPARE(dao.excluded(), QStringList{QStringLiteral("/music/secret.mp3")});

        LibraryRecord r;
        r.path = QStringLiteral("/music/a.mp3");
        r.size = 1000;
        r.mtimeMs = 42;
        r.hashes.ed2k = h('1', 16);
        r.hashes.sha1 = h('2', 20);
        r.ed2kParts = {h('a', 16), h('b', 16)};
        r.aichParts = {h('c', 20)};
        r.durationSec = 215;
        dao.store(r);
        db.flush();
        LibraryRecord g;
        QVERIFY(dao.lookup(r.path, 1000, 42, &g));
        QCOMPARE(g.hashes.sha1, r.hashes.sha1);
        QCOMPARE(g.ed2kParts, r.ed2kParts);
        QCOMPARE(g.aichParts, r.aichParts);
        QCOMPARE(g.durationSec, 215);
        QVERIFY(!dao.lookup(r.path, 1000, 43, nullptr));   // mtime changed → miss
        dao.addUpload(r.path, 500);
        db.flush();
        QVERIFY(dao.lookup(r.path, 1000, 42, &g));
        QCOMPARE(g.uploaded, 500);
        QCOMPARE(g.requests, 1);
        dao.store(r);   // re-hash keeps statistics
        db.flush();
        QVERIFY(dao.lookup(r.path, 1000, 42, &g));
        QCOMPARE(g.uploaded, 500);

        // worker-thread connection sees the data
        QHash<QString, LibraryRecord> all;
        QThread *t = QThread::create([&] {
            const QString conn = QStringLiteral("test-worker");
            Database::openThreadConnection(path(), conn);
            all = LibraryDao::loadAll(conn);
            Database::closeThreadConnection(conn);
        });
        t->start();
        QVERIFY(t->wait(5000));
        delete t;
        QCOMPARE(all.size(), 1);
        QCOMPARE(all.value(r.path).hashes.ed2k, r.hashes.ed2k);

        dao.removeFiles({r.path});
        db.flush();
        QVERIFY(!dao.lookup(r.path, 1000, 42, nullptr));
    }

    void hashLinks()
    {
        Database db;
        QVERIFY(db.open(path()));
        HashLinksDao dao(&db);
        FileHashes a;
        a.ed2k = h('e', 16);
        a.sha1 = h('s', 20);
        dao.upsert(a, 5000, QStringLiteral("file.bin"), QStringLiteral("library"));
        FileHashes b;
        b.btih = h('b', 20);
        b.btFileIndex = 0;
        b.tth = h('t', 24);
        dao.upsert(b, 5000, QString(), QStringLiteral("overlay"));
        QCOMPARE(dao.count(), 2);
        // a third observation linking both rows merges them into one
        FileHashes c;
        c.sha1 = h('s', 20);
        c.tth = h('t', 24);
        const HashLinkRecord m = dao.upsert(c, 5000, QString(), QStringLiteral("overlay"));
        QCOMPARE(dao.count(), 1);
        QCOMPARE(m.hashes.ed2k, a.ed2k);
        QCOMPARE(m.hashes.btih, b.btih);
        QCOMPARE(m.name, QStringLiteral("file.bin"));
        // lookup by any single hash
        FileHashes q;
        q.btih = h('b', 20);
        q.btFileIndex = 0;
        const FileHashes all = dao.expand(q, 5000);
        QCOMPARE(all.ed2k, a.ed2k);
        QCOMPARE(all.sha1, a.sha1);
        QCOMPARE(all.tth, b.tth);
        // size mismatch / conflicting hashes are not linked
        QVERIFY(dao.find(q, 4000).isEmpty());
        FileHashes conflict;
        conflict.ed2k = h('e', 16);
        conflict.sha1 = h('z', 20);
        QVERIFY(dao.find(conflict).isEmpty());
    }

    void userLists()
    {
        Database db;
        QVERIFY(db.open(path()));
        UserListsDao dao(&db);
        HotlistEntry e;
        e.user.net = Net::Overlay;
        e.user.id = QStringLiteral("peer1");
        e.user.name = QStringLiteral("Quill233_25471");
        QVERIFY(dao.addHotlist(e));
        e.note = QStringLiteral("good stuff");
        e.files = 1234;
        QVERIFY(dao.updateHotlist(e));
        QList<HotlistEntry> hl = dao.hotlist();
        QCOMPARE(hl.size(), 1);
        QCOMPARE(hl.at(0).note, QStringLiteral("good stuff"));
        QCOMPARE(hl.at(0).files, 1234);
        QVERIFY(dao.removeHotlist(e.user));
        QCOMPARE(dao.hotlist().size(), 0);

        QVERIFY(dao.setIgnored(e.user, true));
        QCOMPARE(dao.ignored().size(), 1);
        QCOMPARE(dao.ignored().at(0).name, e.user.name);
        QVERIFY(dao.setIgnored(e.user, false));
        QCOMPARE(dao.ignored().size(), 0);

        QVERIFY(dao.setFavouriteRoom(QStringLiteral("OctoMX Lobby"), true));
        QVERIFY(dao.setFavouriteRoom(QStringLiteral("Music"), true));
        QCOMPARE(dao.favouriteRooms().size(), 2);
        QVERIFY(dao.setFavouriteRoom(QStringLiteral("Music"), false));
        QCOMPARE(dao.favouriteRooms(), QStringList{QStringLiteral("OctoMX Lobby")});

        for (int i = 0; i < 10; ++i) {
            QVERIFY(dao.addSearchHistory(QStringLiteral("query %1").arg(i), 5));
            QTest::qWait(2);
        }
        QStringList hist = dao.searchHistory();
        QCOMPARE(hist.size(), 5);
        QCOMPARE(hist.first(), QStringLiteral("query 9"));
        dao.addSearchHistory(QStringLiteral("query 6"), 5);  // moves to the top, no duplicate
        hist = dao.searchHistory();
        QCOMPARE(hist.first(), QStringLiteral("query 6"));
        QCOMPARE(hist.size(), 5);
        QVERIFY(dao.clearSearchHistory());
        QCOMPARE(dao.searchHistory().size(), 0);
    }

    void kvAndStats()
    {
        Database db;
        QVERIFY(db.open(path()));
        KvStore kv(&db);
        QVERIFY(kv.put(QStringLiteral("ed2k"), QStringLiteral("servers"), QByteArray("server.met bytes")));
        QCOMPARE(kv.get(QStringLiteral("ed2k"), QStringLiteral("servers")), QByteArray("server.met bytes"));
        QCOMPARE(kv.get(QStringLiteral("ed2k"), QStringLiteral("none"), "def"), QByteArray("def"));
        QCOMPARE(kv.keys(QStringLiteral("ed2k")), QStringList{QStringLiteral("servers")});
        QVERIFY(kv.remove(QStringLiteral("ed2k"), QStringLiteral("servers")));
        QCOMPARE(kv.keys(QStringLiteral("ed2k")).size(), 0);

        StatsDao st(&db);
        QVERIFY(st.set(QStringLiteral("up"), 100));
        st.add(QStringLiteral("up"), 50);
        st.add(QStringLiteral("down"), 7);
        db.flush();
        QCOMPARE(st.get(QStringLiteral("up")), 150);
        QCOMPARE(st.get(QStringLiteral("down")), 7);
        QCOMPARE(st.get(QStringLiteral("none")), 0);
    }

    void closeFlushesDeferredWrites()
    {
        {
            Database db;
            QVERIFY(db.open(path()));
            StatsDao(&db).add(QStringLiteral("flushOnClose"), 3);
        } // destructor → close → flush
        Database db;
        QVERIFY(db.open(path()));
        QCOMPARE(StatsDao(&db).get(QStringLiteral("flushOnClose")), 3);
    }
};

QTEST_GUILESS_MAIN(TestDatabase)
#include "tst_database.moc"
