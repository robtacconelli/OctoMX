// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX core: SQLite database <profile>/octomx.db (winmx.db in a legacy profile; QtSql, WAL, foreign keys, migrations).
//
// Threading model: the Database object and its main connection live on the main thread; every
// DAO (core/dao.h) uses that connection. Statements are small and indexed (WAL, synchronous=NORMAL),
// so they take well under a millisecond. Frequent writes (download progress, statistics, hash
// results) go through deferWrite(): they are queued and executed ~200 ms later, [freeze-611] in slices of about
// 8 ms of the main thread, one transaction each, in their order (all at once on flush()/close()). Worker threads that need to READ (e.g. the library
// scanner looking up the hash cache) open their own connection with openThreadConnection().
#pragma once

#include <QtCore/QElapsedTimer>
#include <QtCore/QList>
#include <QtCore/QObject>
#include <QtCore/QThreadPool>
#include <QtCore/QTimer>
#include <QtSql/QSqlDatabase>
#include <QtSql/QSqlError>
#include <QtSql/QSqlQuery>

#include "mx/profile_clock.h"

#include <functional>

namespace mx {

class Database : public QObject {
    Q_OBJECT
public:
    explicit Database(QObject *parent = nullptr);
    static constexpr int kBusyRetryMs = 30000;                  // [hashkeep-618] how long open() tries a locked file
    ~Database() override;

    // creates + migrates. [safe-1] A damaged file (a torn write, a disk that lied, the file is not a
    // database) is kept aside as <path>.bad and the last good copy (<path>.bak, written by every
    // close()) is taken instead, else a new database: recovered() says what happened.
    // [hashkeep-618] Only damage does that (SQLite says corrupt or not a database, or quick_check finds faults). A file
    // another program holds locked is tried again for about 30 s; one that cannot be read or written now (read-only,
    // the disk full, an I/O error: a migration step or the one write of the open fails) is left as it is: open()
    // returns false, the start says so (main.cpp, databaseCannotOpen) and the next start tries again
    bool open(const QString &path, QString *error = nullptr, int busyRetryMs = kBusyRetryMs);
    void close();                                               // flushes deferred writes; [safe-1] refreshes <path>.bak
    // [hashkeep-618] after a look only (the start's, databaseCannotOpen): no .bak. When its quick_check passed, the next
    // open of the same file in this process skips it if the file is as the look left it (size, time, the -wal's size)
    void closeWithoutCopy();
    static int quickChecksForTest();
    enum Recovery { NotNeeded = 0, FromBackup = 1, Fresh = 2 };
    Recovery recovered() const { return m_recovered; }
    bool isOpen() const;
    QString path() const { return m_path; }
    QSqlDatabase db() const;                                    // main-thread connection

    int schemaVersion() const;                                  // PRAGMA user_version
    static int latestSchemaVersion();
    // [hashkeep-618] library_files has utc_offset and utc_offset_at (schema 2: always after an open that succeeded; the
    // dao asks all the same)
    bool libraryOffsets() const { return m_libraryOffsets; }

    // Run fn inside a transaction (commit if it returns true, roll back otherwise).
    bool transaction(const std::function<bool(QSqlDatabase &)> &fn);
    // Queue a write; the queued writes run 200 ms later, in slices (see above).
    void deferWrite(const std::function<void(QSqlDatabase &)> &fn);
    void flush();                                               // run queued writes now (all of them)
    static constexpr int kSliceMs = 8;                          // [freeze-611] a slice of the timer's flush
    // [freeze-611] While busy() says so, the timer's slices wait, each queue at most kWaitMaxMs: the window sets it to
    // "a menu or popup is open" (on X11 an open menu holds the pointer and keyboard of the whole desktop, so a wait for
    // the disk then freezes every program). flush() and close() do not wait.
    void setWaitWhile(std::function<bool()> busy) { m_waitWhile = std::move(busy); }
    static constexpr int kWaitMaxMs = 10000;
    // [dblock-618] how long the timer's slice waits for the write lock (BEGIN IMMEDIATE), and the next try
    static constexpr int kBeginWaitMs = 50;
    static constexpr int kLockRetryMs = 200;
    // [i77-618] the main connection never copies the write-ahead log into the database file (wal_autocheckpoint 0):
    // that copy and its two fsyncs ran inside a commit on the window's thread each time the log passed 1,000 pages, and
    // waited for the disk there. A connection of its own does it on a thread of its own every kCheckpointMs (PASSIVE: it
    // never waits for a reader or a writer, and a crash during it loses nothing); the close copies the rest, as before
    static constexpr int kCheckpointMs = 30000;
    void checkpointNow();                                       // tests: one now, not waited for
    int checkpointsDone() const { return m_checkpointsDone; }   // tests
    // [audit-611] the clock of this profile (mx/profile_clock.h): kept in kv "profileClock", written every hour and
    // at the close
    const ProfileClock &clock() const { return m_clock; }
    void saveClock();

    // Prepare + bind positional values + exec on the main connection. Logs failures.
    QSqlQuery exec(const QString &sql, const QVariantList &binds = {}, bool *ok = nullptr) const;

    // A separate connection for the calling (worker) thread. Close it with closeThreadConnection()
    // before the thread ends. Returns an invalid QSqlDatabase on failure.
    static QSqlDatabase openThreadConnection(const QString &dbPath, const QString &connectionName);
    static void closeThreadConnection(const QString &connectionName);

signals:
    void opened();

private:
    bool migrate(QString *error);
    bool openOnce(const QString &path, QString *error);   // [safe-1]
    bool healthy(QString *why, bool lookChecked = false);
    enum class Failure { None, Damage, Busy, Other };   // [hashkeep-618] what the last failed step of openOnce was
    void failed(const QSqlError &e);
    void failedDamage() { m_failure = Failure::Damage; }
    bool m_checked = false;   // [hashkeep-618] quick_check passed (or was skipped) on this connection
    bool writeClock(QSqlError *error);   // [hashkeep-618] saveClock(), with its result
    void closeConnection(bool backup);
    void flushSome(int sliceMs);   // [freeze-611] < 0: everything
    void onFlushTimer();           // [freeze-611]
    Recovery m_recovered = NotNeeded;
    Failure m_failure = Failure::None;   // [hashkeep-618]
    int m_failureCode = 0;               // [hashkeep-618] SQLite's code of that failure (extended), 0 when not known
    bool m_libraryOffsets = false;       // [hashkeep-618]
    QString m_path;
    QString m_conn;
    QList<std::function<void(QSqlDatabase &)>> m_pending;
    QTimer m_flushTimer;
    std::function<bool()> m_waitWhile;   // [freeze-611]
    QElapsedTimer m_waitingSince;
    bool m_waitLogged = false;
    QElapsedTimer m_lockWaitSince;   // [dblock-618] since the queue could not begin (invalid: it could)
    ProfileClock m_clock;        // [audit-611]
    QTimer m_clockTimer;
    QTimer m_checkpointTimer;    // [i77-618]
    QThreadPool m_checkpointPool;
    bool m_checkpointRunning = false;
    int m_checkpointsDone = 0;
};

} // namespace mx
