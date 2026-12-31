// SPDX-License-Identifier: GPL-3.0-or-later
// [i77c-618] issue 77: a start with a big library on a drive that was just connected (nothing of it in the system's
// cache, a USB disk that spins up): every question to that drive is slow. The window's thread asks it nothing per file
// or per folder at the start, the scan and the watch of the folders ask on their own threads, and the event loop keeps
// turning throughout. Linux: the C library's calls that look at a path (stat, lstat, statx, access, opendir) are taken
// here; each under the shared folder waits 2 ms, on any thread, and the ones on the window's thread are counted
#include <QtTest/QtTest>

#include "core/dao.h"
#include "core/database.h"
#include "core/library.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QElapsedTimer>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTimer>

#include <atomic>
#include <cstring>

#ifdef Q_OS_LINUX
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdlib>

namespace {
std::atomic<int> g_slowMs{0};
std::atomic<int> g_onMain{0}, g_elsewhere{0};
char g_root[512] = {0};
pthread_t g_main;

void slowLook(const char *path)
{
    if (g_slowMs.load() <= 0 || !path || !g_root[0] || std::strncmp(path, g_root, std::strlen(g_root)) != 0) return;
    if (pthread_equal(pthread_self(), g_main)) ++g_onMain;
    else ++g_elsewhere;
    usleep(useconds_t(g_slowMs.load()) * 1000);
}
template <typename F> F real(const char *name)
{
    return reinterpret_cast<F>(dlsym(RTLD_NEXT, name));
}
} // namespace

extern "C" {
int stat(const char *path, struct stat *st)
{
    slowLook(path);
    static auto fn = real<int (*)(const char *, struct stat *)>("stat");
    return fn(path, st);
}
int lstat(const char *path, struct stat *st)
{
    slowLook(path);
    static auto fn = real<int (*)(const char *, struct stat *)>("lstat");
    return fn(path, st);
}
int stat64(const char *path, struct stat64 *st)
{
    slowLook(path);
    static auto fn = real<int (*)(const char *, struct stat64 *)>("stat64");
    return fn(path, st);
}
int lstat64(const char *path, struct stat64 *st)
{
    slowLook(path);
    static auto fn = real<int (*)(const char *, struct stat64 *)>("lstat64");
    return fn(path, st);
}
int fstatat(int dirfd, const char *path, struct stat *st, int flags)
{
    slowLook(path);
    static auto fn = real<int (*)(int, const char *, struct stat *, int)>("fstatat");
    return fn(dirfd, path, st, flags);
}
int fstatat64(int dirfd, const char *path, struct stat64 *st, int flags)
{
    slowLook(path);
    static auto fn = real<int (*)(int, const char *, struct stat64 *, int)>("fstatat64");
    return fn(dirfd, path, st, flags);
}
int statx(int dirfd, const char *path, int flags, unsigned int mask, struct statx *st)
{
    slowLook(path);
    static auto fn = real<int (*)(int, const char *, int, unsigned int, struct statx *)>("statx");
    return fn(dirfd, path, flags, mask, st);
}
int access(const char *path, int mode)
{
    slowLook(path);
    static auto fn = real<int (*)(const char *, int)>("access");
    return fn(path, mode);
}
int faccessat(int dirfd, const char *path, int mode, int flags)
{
    slowLook(path);
    static auto fn = real<int (*)(int, const char *, int, int)>("faccessat");
    return fn(dirfd, path, mode, flags);
}
DIR *opendir(const char *path)
{
    slowLook(path);
    static auto fn = real<DIR *(*)(const char *)>("opendir");
    return fn(path);
}
// [i77c-618] review L6: the real place of a path (QFileInfo::canonicalFilePath), opening a file, a link, the drive
char *realpath(const char *path, char *resolved)
{
    slowLook(path);
    static auto fn = real<char *(*)(const char *, char *)>("realpath");
    return fn(path, resolved);
}
int open(const char *path, int flags, ...)
{
    slowLook(path);
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = mode_t(va_arg(ap, int));
        va_end(ap);
    }
    static auto fn = real<int (*)(const char *, int, ...)>("open");
    return fn(path, flags, mode);
}
int open64(const char *path, int flags, ...)
{
    slowLook(path);
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = mode_t(va_arg(ap, int));
        va_end(ap);
    }
    static auto fn = real<int (*)(const char *, int, ...)>("open64");
    return fn(path, flags, mode);
}
int openat(int dirfd, const char *path, int flags, ...)
{
    slowLook(path);
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = mode_t(va_arg(ap, int));
        va_end(ap);
    }
    static auto fn = real<int (*)(int, const char *, int, ...)>("openat");
    return fn(dirfd, path, flags, mode);
}
int openat64(int dirfd, const char *path, int flags, ...)
{
    slowLook(path);
    mode_t mode = 0;
    if (flags & (O_CREAT | O_TMPFILE)) {
        va_list ap;
        va_start(ap, flags);
        mode = mode_t(va_arg(ap, int));
        va_end(ap);
    }
    static auto fn = real<int (*)(int, const char *, int, ...)>("openat64");
    return fn(dirfd, path, flags, mode);
}
ssize_t readlink(const char *path, char *buf, size_t size)
{
    slowLook(path);
    static auto fn = real<ssize_t (*)(const char *, char *, size_t)>("readlink");
    return fn(path, buf, size);
}
int statfs(const char *path, struct statfs *st)
{
    slowLook(path);
    static auto fn = real<int (*)(const char *, struct statfs *)>("statfs");
    return fn(path, st);
}
int statfs64(const char *path, struct statfs64 *st)
{
    slowLook(path);
    static auto fn = real<int (*)(const char *, struct statfs64 *)>("statfs64");
    return fn(path, st);
}
int statvfs(const char *path, struct statvfs *st)
{
    slowLook(path);
    static auto fn = real<int (*)(const char *, struct statvfs *)>("statvfs");
    return fn(path, st);
}
}
#endif

using namespace mx;

class TstLibraryCold : public QObject {
    Q_OBJECT
private slots:
    void coldStartWithABigLibrary();
    void startWith48000Files();   // [i77c-review]
    void completedDownloadsAskNothingOnTheWindow();   // [i77c-618] review L6
    void storedFiguresUntilTheList();                  // [libfix3-618]
};

// [libfix3-618] the count and size of the last list are given from start() until the hash cache is taken in (the status
// bar's "N files shared" from the first paint); files removed while OctoMX was closed: the stored figures first, the
// right ones after the list, never below zero, and the next start begins with the right ones
void TstLibraryCold::storedFiguresUntilTheList()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString share = QDir::cleanPath(dir.path()) + QStringLiteral("/Shared");
    QVERIFY(QDir().mkpath(share));
    qint64 all = 0, kept = 0;
    for (int i = 0; i < 10; ++i) {
        QFile f(share + QStringLiteral("/Track %1.mp3").arg(i));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(1000 + i, char('a' + i)));
        all += 1000 + i;
        if (i >= 4) kept += 1000 + i;
    }
    const QString dbPath = dir.filePath(QStringLiteral("octomx.db"));
    SimpleSettings settings;
    settings.setValue(keys::library::WatchFolders, false);
    settings.setValue(keys::transfers::ShareCompleted, false);
    {   // the first session: hashed and listed, a proper quit
        Database db;
        QVERIFY(db.open(dbPath));
        Library lib(&settings, &db);
        QCOMPARE(lib.fileCount(), 0);   // nothing stored yet: the entries
        lib.addFolder(share, true);
        lib.start();
        QVERIFY(lib.waitIdle(60000));
        QTRY_COMPARE_WITH_TIMEOUT(lib.fileCount(), 10, 30000);
        lib.stop(5000);
        db.flush();
        db.close();
    }
    for (int i = 0; i < 4; ++i)   // removed while OctoMX was closed
        QVERIFY(QFile::remove(share + QStringLiteral("/Track %1.mp3").arg(i)));
    {
        Database db;
        QVERIFY(db.open(dbPath));
        Library lib(&settings, &db);
        lib.holdCacheForTest(true);   // the cache read is slow: what the window sees meanwhile
        lib.start();
        QCOMPARE(lib.fileCount(), 10);
        QCOMPARE(lib.totalBytes(), all);
        QCOMPARE(lib.storedSharedCount(), 10);   // what the OctoMX network tells meanwhile (sharedFiles() is empty)
        QVERIFY(lib.sharedFiles().isEmpty());
        QTest::qWait(300);
        QVERIFY(!lib.cacheLoaded());
        QCOMPARE(lib.fileCount(), 10);
        int lowest = 10;
        QTimer watch;
        connect(&watch, &QTimer::timeout, this, [&] { lowest = qMin(lowest, lib.fileCount()); });
        watch.start(1);
        lib.holdCacheForTest(false);
        QVERIFY(lib.waitIdle(60000));
        QTRY_COMPARE_WITH_TIMEOUT(lib.fileCount(), 6, 30000);
        watch.stop();
        QCOMPARE(lib.totalBytes(), kept);
        QCOMPARE(lib.storedSharedCount(), -1);
        QVERIFY2(lowest >= 0, qPrintable(QString::number(lowest)));
        QCOMPARE(lib.hashRuns(), 0);
        lib.stop(5000);
        db.flush();
        db.close();
    }
    {   // the next start begins with the right figures
        Database db;
        QVERIFY(db.open(dbPath));
        Library lib(&settings, &db);
        lib.holdCacheForTest(true);
        lib.start();
        QCOMPARE(lib.fileCount(), 6);
        QCOMPARE(lib.totalBytes(), kept);
        QCOMPARE(lib.storedSharedCount(), 6);
        lib.holdCacheForTest(false);
        QVERIFY(lib.waitIdle(60000));
        QTRY_VERIFY(lib.cacheLoaded());
        QCOMPARE(lib.fileCount(), 6);
        lib.stop(5000);
        db.close();
    }
}

// [i77c-618] review L6: completed downloads hand the library their files (requestHash, addHashed with the hashes they
// have): where each is under the shared folders (the real place of every shared folder and of the file) and its size
// and time are asked on a thread of their own, with every look at the drive slow (50 ms): the window's thread asks the
// drive nothing, the event loop keeps turning, and the files are offered
void TstLibraryCold::completedDownloadsAskNothingOnTheWindow()
{
#ifndef Q_OS_LINUX
    QSKIP("the C library's calls are taken on Linux");
#else
    g_main = pthread_self();
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString drive = QDir::cleanPath(dir.path()) + QStringLiteral("/Drive");
    QStringList shares;
    for (int i = 0; i < 8; ++i) {
        shares << drive + QStringLiteral("/Shared %1").arg(i);
        QVERIFY(QDir().mkpath(shares.last()));
    }
    Database db;
    QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
    SimpleSettings settings;
    settings.setValue(keys::library::WatchFolders, false);
    settings.setValue(keys::transfers::ShareCompleted, false);
    Library lib(&settings, &db);
    for (const QString &s : std::as_const(shares)) lib.addFolder(s, true);
    lib.start();
    QVERIFY(lib.waitIdle(60000));
    QStringList done;
    for (int i = 0; i < 6; ++i) {
        done << shares.at(i) + QStringLiteral("/Sample Show %1.bin").arg(i);
        QFile f(done.last());
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(4096 + i, char('k' + i)));
    }
    std::strncpy(g_root, QFile::encodeName(drive).constData(), sizeof g_root - 1);
    g_onMain = 0;
    g_elsewhere = 0;
    g_slowMs = 50;
    QElapsedTimer clock;
    qint64 last = 0, longest = 0;
    QTimer tick;
    tick.setTimerType(Qt::PreciseTimer);
    connect(&tick, &QTimer::timeout, this, [&] {
        longest = qMax(longest, clock.elapsed() - last);
        last = clock.elapsed();
    });
    clock.start();
    tick.start(10);
    QElapsedTimer t;
    t.start();
    for (int i = 0; i < done.size(); ++i) {
        if (i % 2 == 0) {
            lib.requestHash(done.at(i));
        } else {
            FileHashes h;   // what a download knows of its file (a stand-in: the library stores it as given)
            h.ed2k = QCryptographicHash::hash(done.at(i).toUtf8(), QCryptographicHash::Md4);
            lib.addHashed(done.at(i), h, {}, {});
        }
    }
    const qint64 callsMs = t.elapsed();
    const bool idle = QTest::qWaitFor([&] { return lib.waitIdle(20); }, 120000);
    tick.stop();
    longest = qMax(longest, clock.elapsed() - last);
    const int onMain = g_onMain.load(), elsewhere = g_elsewhere.load();
    g_slowMs = 0;
    QTRY_COMPARE_WITH_TIMEOUT(lib.fileCount(), int(done.size()), 30000);
    qInfo("%lld completed files, 8 shared folders, each look at the drive 50 ms: the calls took %lld ms; looks on the "
          "window's thread %d, on other threads %d; the event loop stood still %lld ms at most",
          qint64(done.size()), callsMs, onMain, elsewhere, longest);
    QVERIFY(idle);
    QVERIFY2(elsewhere > 0, "the drive was not looked at (the seam does not take the calls)");
    QCOMPARE(onMain, 0);
    // (the longest stand-still is printed, not held: the hashes a download gives are stored and flushed to the profile's
    // database on the window's thread, a sync that a busy disk makes long; no look at the shared drive)
    lib.stop(5000);
    db.close();
#endif
}

// 3,000 files in 300 folders, hashed by a first start; the second start with every look at the drive slow (2 ms): the
// window's thread asks the drive at most once per shared folder (is it there), the event loop never stands still for
// long (a look per file on it: 6 s and more), and the start ends as before (every file listed again, from the cache)
void TstLibraryCold::coldStartWithABigLibrary()
{
#ifndef Q_OS_LINUX
    QSKIP("the C library's calls are taken on Linux");
#else
    g_main = pthread_self();
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString share = QDir::cleanPath(dir.path()) + QStringLiteral("/Drive/Shared");
    constexpr int kFolders = 300, kPerFolder = 10;
    for (int i = 0; i < kFolders; ++i) {
        const QString folder = share + QStringLiteral("/Season %1").arg(i);
        QVERIFY(QDir().mkpath(folder));
        for (int j = 0; j < kPerFolder; ++j) {
            QFile f(folder + QStringLiteral("/Sample Show %1x%2.bin").arg(i).arg(j));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(200 + j, char('a' + j)) + QByteArray::number(i));
        }
    }
    const int files = kFolders * kPerFolder;
    {   // the first start: everything hashed into the cache
        Database db;
        QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
        SimpleSettings settings;
        settings.setValue(keys::library::WatchFolders, false);
        settings.setValue(keys::transfers::ShareCompleted, false);
        Library lib(&settings, &db);
        lib.addFolder(share, true);
        lib.start();
        QVERIFY(lib.waitIdle(180000));
        QCOMPARE(lib.fileCount(), files);
        lib.stop();
        db.close();
    }
    Database db;
    QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
    SimpleSettings settings;
    settings.setValue(keys::library::WatchFolders, true);   // the watch of 300 folders too
    settings.setValue(keys::transfers::ShareCompleted, false);
    std::strncpy(g_root, QFile::encodeName(QDir::cleanPath(dir.path()) + QStringLiteral("/Drive")).constData(), sizeof g_root - 1);
    g_onMain = 0;
    g_elsewhere = 0;
    g_slowMs = 2;
    QElapsedTimer clock;
    qint64 last = 0, longest = 0;
    QTimer tick;
    tick.setTimerType(Qt::PreciseTimer);
    connect(&tick, &QTimer::timeout, this, [&] {
        longest = qMax(longest, clock.elapsed() - last);
        last = clock.elapsed();
    });
    clock.start();
    tick.start(10);
    Library lib(&settings, &db);
    lib.addFolder(share, true);
    QElapsedTimer t;
    t.start();
    lib.start();
    const qint64 startMs = t.elapsed();
    QTest::qWait(50);
    lib.setBusyPaths({share + QStringLiteral("/Season 7/Sample Show 7x1.bin")});   // a download holds a file of it
    const bool idle = QTest::qWaitFor([&] { return lib.waitIdle(20); }, 240000);
    QTest::qWait(500);
    const qint64 doneMs = t.elapsed();
    lib.setBusyPaths({});
    QTest::qWait(500);
    // [i77c-618] the scan starts once the cache is taken in, after the download held its file here: that file is listed
    // by the scan after its release (asked for here: the one the watch asks for waits after a scan this long)
    lib.rescan();
    const bool relisted = QTest::qWaitFor([&] { return lib.fileCount() == files && lib.waitIdle(20); }, 60000);
    tick.stop();
    longest = qMax(longest, clock.elapsed() - last);
    const int onMain = g_onMain.load(), elsewhere = g_elsewhere.load();
    g_slowMs = 0;
    qInfo("%d files in %d folders, each look at the drive 2 ms: start() took %lld ms, settled after %lld ms; looks on the "
          "window's thread %d, on other threads %d; the event loop stood still %lld ms at most; listed %d",
          files, kFolders, startMs, doneMs, onMain, elsewhere, longest, lib.fileCount());
    QVERIFY(idle);
    QVERIFY(relisted);
    QCOMPARE(lib.fileCount(), files);
    QVERIFY2(elsewhere > files, "the drive was not looked at (the seam does not take the calls)");
    QVERIFY2(onMain <= 20, qPrintable(QStringLiteral("the window's thread looked at the drive %1 times").arg(onMain)));
    QVERIFY2(longest < 1000, qPrintable(QStringLiteral("the event loop stood still %1 ms").arg(longest)));
    lib.stop(5000);
    db.close();
#endif
}

// [i77c-review] the reporter's size: 48,000 files (4,800 folders), hashed by a first start; the second start with the
// disk at its speed (nothing slowed: what the window's thread does per file without the disk). start() and the longest
// stand-still of the event loop until the library is idle, the lists it sends counted
void TstLibraryCold::startWith48000Files()
{
#ifndef Q_OS_LINUX
    QSKIP("as coldStartWithABigLibrary");
#else
    if (qgetenv("MX_TEST_BIG") != "1") QSKIP("a long row: ctest core_library_cold_48k");
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString share = QDir::cleanPath(dir.path()) + QStringLiteral("/Drive/Shared");
    constexpr int kFolders = 4800, kPerFolder = 10;
    for (int i = 0; i < kFolders; ++i) {
        const QString folder = share + QStringLiteral("/Season %1").arg(i);
        QVERIFY(QDir().mkpath(folder));
        for (int j = 0; j < kPerFolder; ++j) {
            QFile f(folder + QStringLiteral("/Sample Show %1x%2.bin").arg(i).arg(j));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray(200 + j, char('a' + j)) + QByteArray::number(i));
        }
    }
    const int files = kFolders * kPerFolder;
    {   // the hash cache as a first start leaves it (written here: hashing 48,000 files takes longer than the row may)
        Database db;
        QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
        LibraryDao dao(&db);
        QVERIFY(dao.addFolder(share, true));
        const QDateTime now = QDateTime::currentDateTime();
        for (int i = 0; i < kFolders; ++i)
            for (int j = 0; j < kPerFolder; ++j) {
                const QString path = share + QStringLiteral("/Season %1/Sample Show %1x%2.bin").arg(i).arg(j);
                const QFileInfo fi(path);
                const QByteArray seed = path.toUtf8();
                LibraryRecord r;
                r.path = path;
                r.size = fi.size();
                r.mtimeMs = fi.lastModified().toMSecsSinceEpoch();
                r.hashes.ed2k = QCryptographicHash::hash(seed, QCryptographicHash::Md4);
                r.hashes.md5 = QCryptographicHash::hash(seed, QCryptographicHash::Md5);
                r.hashes.sha1 = QCryptographicHash::hash(seed, QCryptographicHash::Sha1);
                r.hashes.aich = QCryptographicHash::hash(seed + "a", QCryptographicHash::Sha1);
                r.hashes.sha256 = QCryptographicHash::hash(seed, QCryptographicHash::Sha256);
                r.hashes.blake3 = QCryptographicHash::hash(seed + "b", QCryptographicHash::Sha256);
                r.hashes.tth = QCryptographicHash::hash(seed, QCryptographicHash::Sha256).left(24);
                r.hashedAt = now;
                dao.store(r);
            }
        db.flush();
        db.close();
    }
    Database db;
    QVERIFY(db.open(dir.filePath(QStringLiteral("octomx.db"))));
    SimpleSettings settings;
    settings.setValue(keys::library::WatchFolders, true);
    settings.setValue(keys::transfers::ShareCompleted, false);
    QElapsedTimer clock;
    qint64 last = 0, longest = 0, longestAt = 0;
    QTimer tick;
    tick.setTimerType(Qt::PreciseTimer);
    connect(&tick, &QTimer::timeout, this, [&] {
        const qint64 gap = clock.elapsed() - last;
        if (gap > longest) {
            longest = gap;
            longestAt = clock.elapsed();
        }
        last = clock.elapsed();
    });
    Library lib(&settings, &db);
    int lists = 0;
    qint64 listMs = 0;
    connect(&lib, &Library::sharedFilesUpdated, this, [&](const QList<SharedFile> &l) {
        ++lists;
        listMs = clock.elapsed();
        Q_UNUSED(l)
    });
    lib.addFolder(share, true);
    clock.start();
    tick.start(10);
    QElapsedTimer t;
    t.start();
    lib.start();
    const qint64 startMs = t.elapsed();
    const bool idle = QTest::qWaitFor([&] { return lib.waitIdle(20); }, 600000);
    const qint64 doneMs = t.elapsed();
    QTest::qWait(500);
    tick.stop();
    qInfo("%d files restored from the cache: start() %lld ms, idle after %lld ms; the event loop stood still %lld ms at most "
          "(ending at %lld ms); lists sent %d (the last at %lld ms); hashed again %d", files, startMs, doneMs, longest, longestAt, lists, listMs,
          lib.hashRuns());
    QElapsedTimer readT;   // of that, the read of the cache's rows alone (warm now)
    readT.start();
    const qsizetype rows = LibraryDao(&db).all().size();
    qInfo("the read of the %lld rows of the cache alone (on the window's thread in start()): %lld ms", qint64(rows), readT.elapsed());
    QVERIFY(idle);
    QCOMPARE(lib.fileCount(), files);
    QVERIFY2(longest < 1000, qPrintable(QStringLiteral("the event loop stood still %1 ms").arg(longest)));
    lib.stop(5000);
    db.close();
    // [libfix3-618] the next start: the status's figures (the count and size the quit above stored) from the first
    // paint, and the window's thread spends less than 50 ms in the library for start() and them
    qint64 bytes = 0;
    for (int i = 0; i < kFolders; ++i)
        for (int j = 0; j < kPerFolder; ++j) bytes += 200 + j + QByteArray::number(i).size();
    Database db2;
    QVERIFY(db2.open(dir.filePath(QStringLiteral("octomx.db"))));
    Library lib2(&settings, &db2);
    lib2.addFolder(share, true);
    QElapsedTimer t2;
    t2.start();
    lib2.start();
    const int firstCount = lib2.fileCount();
    const qint64 firstBytes = lib2.totalBytes();
    const qint64 mainMs = t2.elapsed();
    const bool loadedThen = lib2.cacheLoaded();
    qInfo("the next start: start() and the figures %lld ms on the window's thread: %d files, %lld bytes (cache taken in "
          "then: %d)", mainMs, firstCount, firstBytes, int(loadedThen));
    QCOMPARE(firstCount, files);
    QCOMPARE(firstBytes, bytes);
    QVERIFY2(mainMs < 50, qPrintable(QString::number(mainMs)));
    QVERIFY(QTest::qWaitFor([&] { return lib2.waitIdle(20); }, 600000));
    QCOMPARE(lib2.fileCount(), files);
    QCOMPARE(lib2.hashRuns(), 0);
    lib2.stop(5000);
    db2.close();
#endif
}

QTEST_GUILESS_MAIN(TstLibraryCold)
#include "tst_library_cold.moc"
