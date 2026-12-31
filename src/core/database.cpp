// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/database.h"
#include "core/log.h"
#include "mx/durable_file.h"
#include "mx/log_text.h"

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QElapsedTimer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QMutex>
#include <QtCore/QThread>
#include <QtCore/QUuid>
#include <QtSql/QSqlError>

namespace mx {

namespace {

// Versioned migrations: index i upgrades user_version i → i+1. Never edit a released step; append.
const QList<QStringList> &migrations()
{
    static const QList<QStringList> m = {
        // ---- v1
        {
            QStringLiteral(
                "CREATE TABLE downloads ("
                " id TEXT PRIMARY KEY, name TEXT NOT NULL DEFAULT '', size INTEGER NOT NULL DEFAULT 0,"
                " hashes TEXT NOT NULL DEFAULT '{}', btih BLOB, ed2k BLOB, sha1 BLOB,"
                " state INTEGER NOT NULL DEFAULT 0, status_text TEXT, error_text TEXT,"
                " save_dir TEXT, save_path TEXT, uri TEXT, wanted TEXT, priority INTEGER NOT NULL DEFAULT 0,"
                " is_bundle INTEGER NOT NULL DEFAULT 0, files TEXT, done INTEGER NOT NULL DEFAULT 0,"
                " uploaded INTEGER NOT NULL DEFAULT 0,"
                " added INTEGER, completed INTEGER, engine_state BLOB, sort_order INTEGER NOT NULL DEFAULT 0)"),
            QStringLiteral("CREATE INDEX downloads_btih ON downloads(btih)"),
            QStringLiteral("CREATE INDEX downloads_ed2k ON downloads(ed2k)"),
            QStringLiteral("CREATE INDEX downloads_sha1 ON downloads(sha1)"),
            QStringLiteral(
                "CREATE TABLE download_sources ("
                " id INTEGER PRIMARY KEY AUTOINCREMENT,"
                " download_id TEXT NOT NULL REFERENCES downloads(id) ON DELETE CASCADE,"
                " net INTEGER NOT NULL, uri TEXT NOT NULL DEFAULT '', user_id TEXT NOT NULL DEFAULT '',"
                " user_name TEXT, address TEXT, extra TEXT, added INTEGER, last_seen INTEGER,"
                " failures INTEGER NOT NULL DEFAULT 0,"
                " UNIQUE(download_id, net, uri, user_id))"),
            QStringLiteral("CREATE INDEX download_sources_dl ON download_sources(download_id)"),
            QStringLiteral("CREATE TABLE shared_folders (path TEXT PRIMARY KEY, recursive INTEGER NOT NULL DEFAULT 1,"
                           " added INTEGER)"),
            QStringLiteral("CREATE TABLE library_excluded (path TEXT PRIMARY KEY, added INTEGER)"),
            QStringLiteral(
                "CREATE TABLE library_files ("
                " path TEXT PRIMARY KEY, size INTEGER NOT NULL, mtime INTEGER NOT NULL,"
                " ed2k BLOB, aich BLOB, sha1 BLOB, tth BLOB, sha256 BLOB, md5 BLOB,"
                " ed2k_parts BLOB, aich_parts BLOB,"
                " duration INTEGER NOT NULL DEFAULT -1, bitrate INTEGER NOT NULL DEFAULT -1,"
                " samplerate INTEGER NOT NULL DEFAULT -1, hashed_at INTEGER,"
                " uploaded INTEGER NOT NULL DEFAULT 0, requests INTEGER NOT NULL DEFAULT 0)"),
            QStringLiteral("CREATE INDEX library_files_ed2k ON library_files(ed2k)"),
            QStringLiteral("CREATE INDEX library_files_sha1 ON library_files(sha1)"),
            QStringLiteral("CREATE INDEX library_files_tth ON library_files(tth)"),
            QStringLiteral("CREATE INDEX library_files_aich ON library_files(aich)"),
            QStringLiteral("CREATE INDEX library_files_sha256 ON library_files(sha256)"),
            QStringLiteral(
                "CREATE TABLE hash_links ("
                " id INTEGER PRIMARY KEY AUTOINCREMENT, size INTEGER NOT NULL DEFAULT -1, name TEXT,"
                " btih BLOB, bt_index INTEGER NOT NULL DEFAULT -1, bt_root BLOB, ed2k BLOB, aich BLOB,"
                " sha1 BLOB, tth BLOB, sha256 BLOB, md5 BLOB, origin TEXT, updated INTEGER)"),
            QStringLiteral("CREATE INDEX hash_links_btih ON hash_links(btih)"),
            QStringLiteral("CREATE INDEX hash_links_ed2k ON hash_links(ed2k)"),
            QStringLiteral("CREATE INDEX hash_links_sha1 ON hash_links(sha1)"),
            QStringLiteral("CREATE INDEX hash_links_tth ON hash_links(tth)"),
            QStringLiteral("CREATE INDEX hash_links_aich ON hash_links(aich)"),
            QStringLiteral("CREATE INDEX hash_links_sha256 ON hash_links(sha256)"),
            QStringLiteral("CREATE INDEX hash_links_md5 ON hash_links(md5)"),
            QStringLiteral("CREATE INDEX hash_links_bt_root ON hash_links(bt_root)"),
            QStringLiteral(
                "CREATE TABLE hotlist (ukey TEXT PRIMARY KEY, net INTEGER NOT NULL, user_id TEXT NOT NULL,"
                " name TEXT, address TEXT, note TEXT, files INTEGER NOT NULL DEFAULT 0, connection TEXT,"
                " last_seen INTEGER, added INTEGER, sort_order INTEGER NOT NULL DEFAULT 0)"),
            QStringLiteral(
                "CREATE TABLE ignore_list (ukey TEXT PRIMARY KEY, net INTEGER NOT NULL, user_id TEXT NOT NULL,"
                " name TEXT, address TEXT, added INTEGER)"),
            QStringLiteral("CREATE TABLE search_history (text TEXT PRIMARY KEY, last_used INTEGER NOT NULL,"
                           " uses INTEGER NOT NULL DEFAULT 1)"),
            QStringLiteral("CREATE TABLE chat_favourites (room TEXT PRIMARY KEY, added INTEGER,"
                           " sort_order INTEGER NOT NULL DEFAULT 0)"),
            QStringLiteral("CREATE TABLE kv (ns TEXT NOT NULL, key TEXT NOT NULL, value BLOB, updated INTEGER,"
                           " PRIMARY KEY(ns, key))"),
            QStringLiteral("CREATE TABLE stats (key TEXT PRIMARY KEY, value INTEGER NOT NULL DEFAULT 0)"),
        },
        // ---- v2 [hashkeep-618] the UTC offset (seconds) when a hash cache row was read, and the hashed_at it belongs to
        // (a row an older build stores again keeps its old offset with another hashed_at: not known then)
        {
            QStringLiteral("ALTER TABLE library_files ADD COLUMN utc_offset INTEGER"),
            QStringLiteral("ALTER TABLE library_files ADD COLUMN utc_offset_at INTEGER"),
        },
    };
    return m;
}

constexpr int kBusyTimeoutMs = 5000;

void applyPragmas(QSqlDatabase &db)
{
    QSqlQuery q(db);
    q.exec(QStringLiteral("PRAGMA journal_mode=WAL"));
    q.exec(QStringLiteral("PRAGMA synchronous=NORMAL"));
    q.exec(QStringLiteral("PRAGMA foreign_keys=ON"));
    q.exec(QStringLiteral("PRAGMA busy_timeout=%1").arg(kBusyTimeoutMs));
    q.exec(QStringLiteral("PRAGMA temp_store=MEMORY"));
}

} // namespace

Database::Database(QObject *parent)
    : QObject(parent)
{
    m_flushTimer.setSingleShot(true);
    m_flushTimer.setInterval(200);
    connect(&m_flushTimer, &QTimer::timeout, this, &Database::onFlushTimer);   // [freeze-611] in slices
    // [audit-611] an hour: a kill loses nothing by it (the next start adds the wall clock's difference, at most 7 days),
    // and the main thread is not to wait for the disk every minute
    m_clockTimer.setInterval(3600 * 1000);
    // [freeze-611] queued like the other deferred writes: it waits while a menu is open
    connect(&m_clockTimer, &QTimer::timeout, this, [this] { deferWrite([this](QSqlDatabase &) { saveClock(); }); });
    m_checkpointPool.setMaxThreadCount(1);   // [i77-618]
    m_checkpointTimer.setInterval(kCheckpointMs);
    connect(&m_checkpointTimer, &QTimer::timeout, this, &Database::checkpointNow);
}

Database::~Database()
{
    close();
}

int Database::latestSchemaVersion()
{
    return migrations().size();
}

namespace {
// [hashkeep-618] review of round 3: a file the start's look checked, as the look left it: the core's open in the same
// process does not read the whole file again (on a cold disk a second full read at every start)
QMutex g_checkedLock;
QHash<QString, QByteArray> g_checked;
int g_quickChecks = 0;
QByteArray fileStamp(const QString &path)
{
    const QFileInfo f(path), w(path + QStringLiteral("-wal"));
    if (!f.exists()) return QByteArray();
    return QByteArray::number(f.size()) + ' ' + QByteArray::number(f.lastModified().toMSecsSinceEpoch()) + ' '
           + QByteArray::number(w.exists() ? w.size() : -1);
}
QString stampKey(const QString &path) { return QFileInfo(path).absoluteFilePath(); }
}   // namespace

bool Database::open(const QString &path, QString *error, int busyRetryMs)
{
    close();
    m_recovered = NotNeeded;
    QString why;
    QElapsedTimer tried;
    tried.start();
    const bool walBefore = QFileInfo::exists(path + QStringLiteral("-wal")), shmBefore = QFileInfo::exists(path + QStringLiteral("-shm"));
    bool lookChecked = false;   // [hashkeep-618] the start's look checked it in this process, and it is as the look left it
    {
        QMutexLocker l(&g_checkedLock);
        const QByteArray was = g_checked.take(stampKey(path));   // once: a later open checks again
        lookChecked = !was.isEmpty() && was == fileStamp(path);
    }
    bool logsMadeWritable = false;
    for (;;) {
        m_failure = Failure::None;
        m_failureCode = 0;
        if (openOnce(path, &why) && healthy(&why, lookChecked)) return true;
        closeConnection(false);
        // [hashkeep-618] round 6: read-only while the file itself can be written: SQLite gives an EMPTY -wal beside a
        // read-only database that file's mode (0444), so the start after the user made the database writable again,
        // as the message asked, was refused once more. An empty -wal (no writes in it) and the -shm (an index SQLite
        // makes again from the -wal) are made writable and the open is tried once more; a -wal with bytes is never
        // touched (it may hold the last writes): then the open fails as before
        if (!logsMadeWritable && m_failure == Failure::Other && (m_failureCode & 0xff) == 8 && QFileInfo(path).isWritable()) {
            logsMadeWritable = true;
            const QFileInfo wal(path + QStringLiteral("-wal")), shm(path + QStringLiteral("-shm"));
            if (!wal.exists() || wal.size() == 0) {
                bool changed = false;
                for (const QFileInfo &f : {wal, shm})
                    if (f.exists() && !f.isWritable())
                        changed |= QFile::setPermissions(f.filePath(), f.permissions() | QFile::WriteOwner | QFile::WriteUser);
                if (changed) {
                    qCWarning(lcDb) << "the database's log files were read-only and hold nothing: made writable, trying again";
                    continue;
                }
            }
        }
        // [hashkeep-618] held by another program (a backup, a virus scanner, a database browser): again, for a while
        if (m_failure != Failure::Busy || tried.elapsed() >= busyRetryMs) break;
        qCWarning(lcDb) << "the database" << userText(path) << "is locked by another program (" << why << "): trying again";
        QThread::msleep(1000);
    }
    if (m_failure != Failure::Damage) {
        // [hashkeep-618] not damaged: it cannot be opened now. Left as it is, never set aside for a new one (that would
        // hide every hash, download and choice it holds): the next start tries again
        qCCritical(lcDb) << "the database" << userText(path) << "cannot be opened now (" << why
                         << "); it is left as it is and tried again at the next start";
        // [hashkeep-618] round 4: the log files SQLite made in this open beside it, when they hold nothing (a read-only
        // file: no write went through). Not after a lock: another program's connection may use them
        const QString wal = path + QStringLiteral("-wal"), shm = path + QStringLiteral("-shm");
        if (m_failure == Failure::Other && !walBefore && QFileInfo::exists(wal) && QFileInfo(wal).size() == 0) QFile::remove(wal);
        if (m_failure == Failure::Other && !shmBefore && !walBefore && !QFileInfo::exists(wal)) QFile::remove(shm);
        if (error) *error = why;
        return false;
    }
    // [safe-1] damaged: kept aside for a look, the last good copy comes back (the model: the settings
    // file's .bak); a copy that fails too gives way to a new database
    const QString bad = path + QStringLiteral(".bad"), bak = path + QStringLiteral(".bak");
    qCCritical(lcDb) << "the database" << userText(path) << "is damaged (" << why << "): kept as" << userText(bad);
    for (const QString &x : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm")}) {
        QFile::remove(bad + x);
        QFile::rename(path + x, bad + x);
    }
    if (QFileInfo::exists(bak) && QFile::copy(bak, path)) {
        QString why2;
        if (openOnce(path, &why2) && healthy(&why2)) {
            m_recovered = FromBackup;
            qCWarning(lcDb) << "the database was restored from its last good copy" << userText(bak);
            return true;
        }
        closeConnection(false);
        qCCritical(lcDb) << "the last good copy is damaged too (" << why2 << "): starting with a new database";
        QFile::remove(path);
    }
    m_recovered = Fresh;
    const bool ok = openOnce(path, error);
    if (ok) qCWarning(lcDb) << "started a new database" << userText(path);
    return ok;
}

int Database::quickChecksForTest()
{
    QMutexLocker l(&g_checkedLock);
    return g_quickChecks;
}

void Database::closeWithoutCopy()
{
    const QString p = m_path;
    const bool checked = m_checked && !p.isEmpty();
    closeConnection(false);
    if (!checked) return;
    QMutexLocker l(&g_checkedLock);
    g_checked.insert(stampKey(p), fileStamp(p));
}

// [safe-1] PRAGMA quick_check: the pages and the structure, quick enough for every start
bool Database::healthy(QString *why, bool lookChecked)
{
    m_checked = false;
    if (lookChecked) {
        qCInfo(lcDb) << "quick_check passed at the start's look, the file as it left it: not run again";
        return m_checked = true;
    }
    {
        QMutexLocker l(&g_checkedLock);
        ++g_quickChecks;
    }
    QSqlQuery q(db());
    if (!q.exec(QStringLiteral("PRAGMA quick_check")) || !q.next()) {
        *why = q.lastError().text();
        failed(q.lastError());   // [hashkeep-618] damage only if SQLite says so (a lock is not)
        return false;
    }
    const QString r = q.value(0).toString();
    if (r == QLatin1String("ok")) return m_checked = true;
    *why = r.left(200);
    failedDamage();
    return false;
}

// [hashkeep-618] SQLite's primary result code: 11 SQLITE_CORRUPT and 26 SQLITE_NOTADB are damage, and the extended
// SQLITE_IOERR_CORRUPTFS (10 | 33 << 8: the file system says the file is damaged); 5 SQLITE_BUSY and 6 SQLITE_LOCKED
// another program's lock; anything else (8 READONLY, 13 FULL, 10 IOERR, 14 CANTOPEN, ...) neither
constexpr int kIoErrCorruptFs = 10 | (33 << 8);
void Database::failed(const QSqlError &e)
{
    bool ok = false;
    const int full = e.nativeErrorCode().toInt(&ok), code = full & 0xff;
    m_failureCode = ok ? full : 0;
    if (!ok) m_failure = Failure::Other;
    else if (code == 11 || code == 26 || full == kIoErrCorruptFs) m_failure = Failure::Damage;
    else if (code == 5 || code == 6) m_failure = Failure::Busy;
    else m_failure = Failure::Other;
}

bool Database::openOnce(const QString &path, QString *error)
{
    closeConnection(false);
    m_path = path;
    m_conn = QStringLiteral("mxdb-main-") + QUuid::createUuid().toString(QUuid::WithoutBraces);
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_conn);
    db.setDatabaseName(path);
    if (!db.open()) {
        failed(db.lastError());   // [hashkeep-618]
        if (error) *error = db.lastError().text();
        qCWarning(lcDb) << "cannot open" << userText(path) << db.lastError().text();
        db = QSqlDatabase();
        QSqlDatabase::removeDatabase(m_conn);
        m_conn.clear();
        return false;
    }
    applyPragmas(db);
    QSqlQuery(db).exec(QStringLiteral("PRAGMA wal_autocheckpoint=0"));   // [i77-618] checkpointNow(), on its own thread
    if (!migrate(error)) {
        db = QSqlDatabase();   // [hashkeep-618] not in use any more when the connection goes
        closeConnection(false);
        return false;
    }
    {   // [hashkeep-618] the columns of schema 2 (there after the migration; the dao asks all the same)
        QSqlQuery c(db);
        m_libraryOffsets = false;
        if (c.exec(QStringLiteral("PRAGMA table_info(library_files)")))
            while (c.next())
                if (c.value(1).toString() == QLatin1String("utc_offset_at")) m_libraryOffsets = true;
    }
    // [audit-611] tables beside the numbered schema: an older version opens the file as before and never reads them
    QSqlQuery(db).exec(QStringLiteral("CREATE TABLE IF NOT EXISTS library_unshared (path TEXT PRIMARY KEY, since INTEGER NOT NULL, root TEXT)"));
    {   // [audit-611] the clock of the profile goes on from where it was (mx/profile_clock.h)
        QSqlQuery c(db);
        c.prepare(QStringLiteral("SELECT value FROM kv WHERE ns='profileClock' AND key='clock'"));
        m_clock = ProfileClock();
        m_clock.start(c.exec() && c.next() ? c.value(0).toByteArray() : QByteArray());
        c.finish();
        // [hashkeep-618] round 4: the one write of every open, checked. A file SQLite opens read-only (its rights, a
        // medium mounted so) reads and checks well and refuses every write: a session on it would store nothing
        QSqlError we;
        if (!writeClock(&we)) {
            failed(we);
            if (error) *error = QStringLiteral("cannot write: %1").arg(we.text());
            qCWarning(lcDb) << "the database cannot be written:" << we.text();
            c = QSqlQuery();
            db = QSqlDatabase();
            closeConnection(false);
            return false;
        }
        m_clockTimer.start();
    }
    m_checkpointTimer.start();
    qCInfo(lcDb) << "opened" << userText(path) << "schema version" << schemaVersion();
    emit opened();
    return true;
}

bool Database::isOpen() const
{
    return !m_conn.isEmpty() && QSqlDatabase::database(m_conn, false).isOpen();
}

void Database::close()
{
    closeConnection(true);
}

void Database::saveClock()
{
    writeClock(nullptr);
}

bool Database::writeClock(QSqlError *error)
{
    if (m_conn.isEmpty()) return false;
    QSqlDatabase db = QSqlDatabase::database(m_conn, false);
    if (!db.isOpen()) return false;
    QSqlQuery q(db);
    q.prepare(QStringLiteral("INSERT OR REPLACE INTO kv (ns, key, value, updated) VALUES ('profileClock', 'clock', ?, ?)"));
    q.addBindValue(m_clock.saved());
    q.addBindValue(QDateTime::currentMSecsSinceEpoch());
    if (q.exec()) return true;
    if (error) *error = q.lastError();
    return false;
}

void Database::closeConnection(bool backup)
{
    m_checked = false;
    if (m_conn.isEmpty()) return;
    m_clockTimer.stop();
    m_checkpointTimer.stop();
    m_checkpointPool.waitForDone();   // [i77-618] the copy it makes now (at most one)
    m_checkpointRunning = false;
    if (backup) saveClock();   // [audit-611] (a damaged file being set aside: not written to)
    if (backup) flush();
    if (backup && !m_pending.isEmpty()) {   // [dblock-618] the write lock was held by another connection all the time flush() waited
        qCWarning(lcDb) << m_pending.size() << "deferred writes are not written: the database's write lock was not free";
        m_pending.clear();
        m_flushTimer.stop();
        m_lockWaitSince.invalidate();
    }
    {
        QSqlDatabase db = QSqlDatabase::database(m_conn, false);
        if (db.isOpen()) {
            if (backup) {
                QSqlQuery(db).exec(QStringLiteral("PRAGMA wal_checkpoint(TRUNCATE)"));
                // [safe-1] the last good copy (a consistent snapshot, synced, then put in place)
                const QString bak = m_path + QStringLiteral(".bak"), tmp = bak + QStringLiteral(".new");
                QFile::remove(tmp);
                QSqlQuery v(db);
                v.prepare(QStringLiteral("VACUUM INTO ?"));
                v.addBindValue(tmp);
                if (v.exec() && durable::syncPath(tmp)) {
                    QFile::remove(bak);
                    QFile::rename(tmp, bak);
                    durable::syncDir(QFileInfo(bak).absolutePath());
                } else {
                    qCWarning(lcDb) << "cannot write the database copy" << userText(tmp) << v.lastError().text();
                    QFile::remove(tmp);
                }
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(m_conn);
    m_conn.clear();
}

QSqlDatabase Database::db() const
{
    return QSqlDatabase::database(m_conn, false);
}

int Database::schemaVersion() const
{
    QSqlQuery q(db());
    if (q.exec(QStringLiteral("PRAGMA user_version")) && q.next()) return q.value(0).toInt();
    return -1;
}

bool Database::migrate(QString *error)
{
    QSqlDatabase d = db();
    int have = -1;
    {
        QSqlQuery q(d);
        if (q.exec(QStringLiteral("PRAGMA user_version")) && q.next()) have = q.value(0).toInt();
        else failed(q.lastError());   // [hashkeep-618] damage, a lock, or neither
        if (have < 0) {   // [safe-1] not readable: not a database, or a damaged one
            if (error) *error = QStringLiteral("cannot read the schema version: %1").arg(q.lastError().text());
            return false;
        }
    }
    const auto &steps = migrations();
    // [hashkeep-618] a step that cannot run now (a read-only file, a full disk, another program's write lock after the
    // retries) fails the open by what SQLite says (failed()): damage sets the file aside, anything else leaves it as it
    // is and the start says it cannot open its database (a session that cannot write would store nothing). The step is
    // one transaction with its version: nothing of it stays
    if (have > steps.size()) {
        qCWarning(lcDb) << "database schema" << have << "is newer than this build (" << steps.size()
                        << "); continuing read/write with known tables";
        return true;
    }
    for (int v = have; v < steps.size(); ++v) {
        if (!d.transaction()) {
            const QSqlError e = d.lastError();
            failed(e);
            if (error) *error = e.text();
            return false;
        }
        QSqlQuery q(d);
        for (const QString &sql : steps.at(v)) {
            if (!q.exec(sql)) {
                const QSqlError e = q.lastError();
                d.rollback();
                failed(e);
                if (error) *error = QStringLiteral("migration %1: %2 (%3)").arg(v + 1).arg(e.text(), sql);
                qCWarning(lcDb) << "migration failed" << v + 1 << e.text() << sql;
                return false;
            }
        }
        if (!q.exec(QStringLiteral("PRAGMA user_version=%1").arg(v + 1)) || !d.commit()) {
            const QSqlError e = q.lastError().type() != QSqlError::NoError ? q.lastError() : d.lastError();
            d.rollback();
            failed(e);
            if (error) *error = e.text();
            return false;
        }
        qCInfo(lcDb) << "migrated database to version" << v + 1;
    }
    return true;
}

bool Database::transaction(const std::function<bool(QSqlDatabase &)> &fn)
{
    QSqlDatabase d = db();
    if (!d.isOpen()) return false;
    if (!d.transaction()) return false;
    if (fn(d)) return d.commit();
    d.rollback();
    return false;
}

void Database::deferWrite(const std::function<void(QSqlDatabase &)> &fn)
{
    m_pending.append(fn);
    if (!m_flushTimer.isActive()) m_flushTimer.start(200);
}

void Database::flush()
{
    flushSome(-1);
}

// [freeze-611] The timer runs the queued writes in slices of about kSliceMs of the main thread's time, one
// transaction each, the rest in the next turn of the event loop (in their order): one batch of 5,004 rows held
// the main thread 75 to 84 ms of processor time, and its commit waited for a busy disk on top (0.7 to 22 s here,
// measured). flush() (a reader that needs them, close()) runs everything that is queued at once, as before.
void Database::onFlushTimer()
{
    if (m_waitWhile && !m_pending.isEmpty() && m_waitWhile()) {
        if (!m_waitingSince.isValid()) m_waitingSince.start();
        if (m_waitingSince.elapsed() < kWaitMaxMs) {
            m_flushTimer.start(100);   // looks again
            return;
        }
    }
    if (m_waitingSince.isValid() && !m_waitLogged) {
        m_waitLogged = true;
        qCInfo(lcDb) << m_pending.size() << "deferred writes waited" << m_waitingSince.elapsed() << "ms for an open menu";
    }
    flushSome(kSliceMs);
}

void Database::flushSome(int sliceMs)
{
    m_flushTimer.stop();
    if (m_pending.isEmpty()) return;
    QSqlDatabase d = db();
    if (!d.isOpen()) {
        m_pending.clear();
        return;
    }
    QElapsedTimer clock;
    clock.start();
    qsizetype n = 0;
    // [dblock-618] the write lock first (BEGIN IMMEDIATE): held by another connection, nothing runs and the queue waits
    // for the next turn. Was a deferred BEGIN: each statement waited 5 s for the lock on the window's thread and was
    // lost. The timer's slice waits 50 ms for it at most, flush() as long as any write (a reader needs the rows, the quit)
    bool tx = false;
    {
        struct Patience {   // the connection's busy timeout for the BEGIN only, put back however the slice goes on
            QSqlDatabase &db;
            const bool shorter;
            ~Patience() { if (shorter) QSqlQuery(db).exec(QStringLiteral("PRAGMA busy_timeout=%1").arg(kBusyTimeoutMs)); }
        } patience{d, sliceMs >= 0};
        if (patience.shorter) QSqlQuery(d).exec(QStringLiteral("PRAGMA busy_timeout=%1").arg(kBeginWaitMs));
        QSqlQuery begin(d);
        tx = begin.exec(QStringLiteral("BEGIN IMMEDIATE"));
        if (!tx && (begin.lastError().nativeErrorCode().toInt() & 0xff) == 5) {   // SQLITE_BUSY
            if (!m_lockWaitSince.isValid()) {
                m_lockWaitSince.start();
                qCInfo(lcDb) << m_pending.size() << "deferred writes wait: another connection holds the database's write lock";
            }
            m_flushTimer.start(kLockRetryMs);
            return;
        }
    }
    if (m_lockWaitSince.isValid()) {
        qCInfo(lcDb) << "the deferred writes could begin after" << m_lockWaitSince.elapsed() << "ms";
        m_lockWaitSince.invalidate();
    }
    while (n < m_pending.size()) {
        const auto fn = m_pending.at(n);   // a copy: a statement may queue another write meanwhile
        fn(d);
        ++n;
        if (sliceMs >= 0 && clock.elapsed() >= sliceMs) break;
    }
    // what ran is taken off the queue before the commit: a write queued by a statement meanwhile stays behind it
    m_pending.erase(m_pending.begin(), m_pending.begin() + n);
    if (tx) {
        QSqlQuery end(d);
        if (!end.exec(QStringLiteral("COMMIT"))) {
            qCWarning(lcDb) << "deferred commit failed" << end.lastError().text();
            QSqlQuery(d).exec(QStringLiteral("ROLLBACK"));
        }
    }
    if (!m_pending.isEmpty() && !m_flushTimer.isActive()) m_flushTimer.start(0);   // the rest in the next turn
    if (m_pending.isEmpty()) {   // [freeze-611] the next queue may wait again
        m_waitingSince.invalidate();
        m_waitLogged = false;
    }
}

// [i77-618] see kCheckpointMs. One at a time; one that takes long (a busy disk) is said, with the window free meanwhile
void Database::checkpointNow()
{
    if (m_checkpointRunning || m_conn.isEmpty() || m_path.isEmpty()) return;
    m_checkpointRunning = true;
    const QString path = m_path, name = m_conn + QStringLiteral("-checkpoint");
    m_checkpointPool.start([this, path, name] {
        QElapsedTimer clock;
        clock.start();
        int pages = -1;
        {
            QSqlDatabase c = openThreadConnection(path, name);
            if (c.isOpen()) {
                QSqlQuery q(c);
                if (q.exec(QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)")) && q.next()) pages = q.value(2).toInt();
            }
        }
        closeThreadConnection(name);
        const qint64 ms = clock.elapsed();
        if (ms >= 2000)
            qCInfo(lcDb) << "the database's log was copied into it on a thread of its own:" << pages << "pages in" << ms << "ms";
        QMetaObject::invokeMethod(this, [this] {
            m_checkpointRunning = false;
            ++m_checkpointsDone;
        }, Qt::QueuedConnection);
    });
}

QSqlQuery Database::exec(const QString &sql, const QVariantList &binds, bool *ok) const
{
    QSqlQuery q(db());
    bool r = q.prepare(sql);
    if (r) {
        for (const QVariant &b : binds) q.addBindValue(b);
        r = q.exec();
    }
    if (!r) qCWarning(lcDb) << "query failed:" << q.lastError().text() << sql;
    if (ok) *ok = r;
    return q;
}

QSqlDatabase Database::openThreadConnection(const QString &dbPath, const QString &connectionName)
{
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    db.setDatabaseName(dbPath);
    if (!db.open()) {
        qCWarning(lcDb) << "thread connection failed" << db.lastError().text();
        return QSqlDatabase();
    }
    applyPragmas(db);
    return db;
}

void Database::closeThreadConnection(const QString &connectionName)
{
    {
        QSqlDatabase db = QSqlDatabase::database(connectionName, false);
        if (db.isOpen()) db.close();
    }
    QSqlDatabase::removeDatabase(connectionName);
}

} // namespace mx
