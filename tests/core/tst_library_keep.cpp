// SPDX-License-Identifier: GPL-3.0-or-later
// [hashkeep-618] issues 63, 64, 73: a file of the library that was hashed is not read again when only the system changed
// what it says of it (a time zone or daylight-saving step on a file system with local times, a coarser or finer time, a
// drive mounted at another place, a file moved inside the shares). A file whose size changed, or whose time changed other
// than the way its whole shared folder's times moved (core/hash_keep.h rule 3), is read again in full.
// Every row counts the files READ again (Library::hashRuns: whole readings), never a time.
#include <QtTest/QtTest>

#include "core/dao.h"
#include "core/database.h"
#include "core/hash_keep.h"
#include "core/library.h"
#include "mx/background.h"
#include "mx/hash_gate.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "mxhash/multi_hasher.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QRandomGenerator>
#include <QtCore/QTemporaryDir>
#include <QtTest/QSignalSpy>

#include <atomic>
#include <memory>
#include <thread>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#endif

using namespace mx;

namespace {

constexpr qint64 kPart = 9728000;

QByteArray randomBytes(qint64 n, quint32 seed)
{
    QByteArray b(n, Qt::Uninitialized);
    QRandomGenerator g(seed);
    g.fillRange(reinterpret_cast<quint32 *>(b.data()), int(n / 4));
    for (qint64 i = n / 4 * 4; i < n; ++i) b[i] = char(g.generate());
    return b;
}

bool writeFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

// a file's modification time in nanoseconds since the epoch (milliseconds times a million where the system gives no more)
qint64 mtimeNs(const QString &path)
{
#ifdef Q_OS_WIN
    return QFileInfo(path).lastModified().toMSecsSinceEpoch() * 1000000;
#else
    struct stat st;
    if (::stat(QFile::encodeName(path).constData(), &st) != 0) return -1;
#ifdef Q_OS_MACOS
    return qint64(st.st_mtimespec.tv_sec) * 1000000000 + st.st_mtimespec.tv_nsec;
#else
    return qint64(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
#endif
#endif
}

bool setMtimeNs(const QString &path, qint64 ns)
{
#ifdef Q_OS_WIN
    // FILETIME: 100 ns steps since 1601
    const quint64 t = quint64(ns / 100) + 116444736000000000ULL;
    FILETIME ft;
    ft.dwLowDateTime = DWORD(t & 0xFFFFFFFF);
    ft.dwHighDateTime = DWORD(t >> 32);
    const HANDLE h = CreateFileW(reinterpret_cast<const wchar_t *>(QDir::toNativeSeparators(path).utf16()), FILE_WRITE_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = SetFileTime(h, nullptr, nullptr, &ft);
    CloseHandle(h);
    return ok;
#else
    const struct timespec ts[2] = {{time_t(ns / 1000000000), long(ns % 1000000000)}, {time_t(ns / 1000000000), long(ns % 1000000000)}};
    return ::utimensat(AT_FDCWD, QFile::encodeName(path).constData(), ts, 0) == 0;
#endif
}

// changes bytes in place: the size stays, the time is the system's (now)
bool patch(const QString &path, qint64 at, const QByteArray &bytes)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadWrite) || !f.seek(at)) return false;
    return f.write(bytes) == bytes.size();
}

QByteArray sha1Of(const QString &path)
{
    QFile f(path);
    QCryptographicHash h(QCryptographicHash::Sha1);
    return f.open(QIODevice::ReadOnly) && h.addData(&f) ? h.result() : QByteArray();
}

// the library on a folder of its own, started and stopped on the same profile (a restart)
struct Keep {
    QTemporaryDir dir;
    Database db;
    SimpleSettings settings;
    std::unique_ptr<Library> lib;
    QString root;   // where the shares are made
    // the files of one shared folder: small ones (one eD2k part or less) and big ones (2, 3 and 5 parts)
    QStringList names{QStringLiteral("Sample Song 01.ogg"), QStringLiteral("Sample Song 02.ogg"),
                      QStringLiteral("notes/Sample Text.txt"), QStringLiteral("Sample Show 01.mkv"),
                      QStringLiteral("Sample Show 02.mkv"), QStringLiteral("films/Sample Film.mkv")};
    QList<qint64> sizes{300000, 200000, 50000, 12000000, 25000000, 45000000};
    qint64 baseNs = 0;   // the files' time: three days ago, an odd second, nanoseconds that a coarser system drops
    // [hashkeep-618] round 2: what the library is told of the shared folders' volume and of the UTC offset (seams)
    QString fsType = QStringLiteral("ext4");
    QString volumeId = QStringLiteral("uuid:0a1b2c3d-0000-4000-8000-000000000001");
    bool remote = false;
    int offsetS = 3600;
    hashkeep::System system = hashkeep::System::Windows;   // round 3: the system that reads the volume (a step: Windows)

    bool open()
    {
        if (!dir.isValid() || !db.open(dir.filePath(QStringLiteral("octomx.db")))) return false;
        root = dir.filePath(QStringLiteral("disks"));
        settings.setValue(keys::library::WatchFolders, false);
        settings.setValue(keys::library::RescanIntervalMin, 0);
        settings.setValue(keys::transfers::ShareCompleted, false);
        settings.setValue(keys::transfers::IncomingDir, dir.filePath(QStringLiteral("incoming")));
        baseNs = ((QDateTime::currentSecsSinceEpoch() - 3 * 86400) | 1) * qint64(1000000000) + 123456789;
        return true;
    }
    QString share(const QString &name = QStringLiteral("share")) const { return root + QLatin1Char('/') + name; }
    bool make(const QString &folder, int seed = 1)
    {
        for (int i = 0; i < names.size(); ++i) {
            const QString p = folder + QLatin1Char('/') + names.at(i);
            if (!writeFile(p, randomBytes(sizes.at(i), quint32(seed * 100 + i))) || !setMtimeNs(p, baseNs + i * qint64(7000000000)))
                return false;
        }
        return true;
    }
    QStringList files(const QString &folder) const
    {
        QStringList out;
        for (const QString &n : names) out << folder + QLatin1Char('/') + n;
        return out;
    }
    bool up(const QStringList &add = {}, const QStringList &remove = {})
    {
        make();
        lib->start();
        for (const QString &r : remove) lib->removeFolder(r);
        for (const QString &a : add) lib->addFolder(a, true);
        return lib->waitIdle(120000);
    }
    void make()
    {
        lib = std::make_unique<Library>(&settings, &db);
        lib->setVolumeProbeForTest([this](const QString &) { return hashkeep::Volume{fsType, volumeId, remote, system}; });
        lib->setUtcOffsetForTest([this] { return offsetS; });
    }
    void down()
    {
        if (!lib) return;
        lib->stop();
        lib.reset();
    }
    bool rescan()
    {
        lib->rescan();
        return lib->waitIdle(120000);
    }
    int reads() const { return lib->hashRuns(); }
    // every one of `paths` offered with the hashes of what is on the disk now
    QString offeredRight(const QStringList &paths) const
    {
        for (const QString &p : paths) {
            SharedFile f;
            if (!lib->sharedFileAt(QFileInfo(p).absoluteFilePath(), &f)) return QStringLiteral("not listed: ") + p;
            if (!f.hashed) return QStringLiteral("not hashed: ") + p;
            if (f.hashes.sha1 != sha1Of(p)) return QStringLiteral("wrong hashes: ") + p;
            bool inList = false;
            for (const SharedFile &s : lib->sharedFiles()) inList = inList || s.path == f.path;
            if (!inList) return QStringLiteral("not offered: ") + p;
        }
        return QString();
    }
};

void row(const char *name, int readAgain, int of)
{
    qInfo("ROW %s: read again %d of %d", name, readAgain, of);
}

} // namespace

class TestLibraryKeep : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        qputenv("MX_TEST_MINUTE_MS", "1000");   // [hashkeep-618] "still changing" for 2 such minutes: 2 s
        qunsetenv("MX_TEST_NEW_FILE_MS");       // a new file waits 1/6 of such a minute
    }

    // R1: started again, nothing changed
    void r1Restart()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        QCOMPARE(k.reads(), 6);
        k.down();
        QVERIFY(k.up());
        row("R1 restart", k.reads(), 6);
        QCOMPARE(k.reads(), 0);
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
    }

    // R2: the drive (folder) is away at the start and comes back in the session; R3: away for a whole session, back at
    // the next start. Three kinds of "away": the shared folder itself is not there; it is there but empty (a mount point
    // whose drive is not mounted); a drive mounted below a shared folder that stays
    void r2r3Away_data()
    {
        QTest::addColumn<int>("kind");
        QTest::addColumn<bool>("nextStart");
        const char *kinds[] = {"folder not there", "empty mount point", "below the share"};
        for (int kind = 0; kind < 3; ++kind) {
            QTest::addRow("R2 %s", kinds[kind]) << kind << false;
            QTest::addRow("R3 %s", kinds[kind]) << kind << true;
        }
    }
    void r2r3Away()
    {
        QFETCH(int, kind);
        QFETCH(bool, nextStart);
        Keep k;
        QVERIFY(k.open());
        const QString share = k.share();
        const QString disk = kind == 2 ? share + QStringLiteral("/disk2") : share;
        const QString aside = k.root + QStringLiteral("/aside");
        QVERIFY(k.make(disk));
        if (kind == 2) QVERIFY(writeFile(share + QStringLiteral("/stays.txt"), randomBytes(5000, 9)));
        QVERIFY(k.up({share}));
        const int all = k.reads();
        k.down();
        QVERIFY(QDir().rename(disk, aside));
        if (kind == 1) QVERIFY(QDir().mkpath(disk));
        QVERIFY(k.up());
        int reads = k.reads();
        if (nextStart) {
            QVERIFY(k.rescan());
            reads += k.reads();
            k.down();
        }
        if (kind == 1) QVERIFY(QDir().rmdir(disk));
        QVERIFY(QDir().rename(aside, disk));
        if (nextStart) QVERIFY(k.up());
        else QVERIFY(k.rescan());
        reads += k.reads();
        QVERIFY(k.rescan());
        reads = qMax(reads, k.reads());
        row(QTest::currentDataTag(), reads, all);
        QCOMPARE(reads, 0);
        QCOMPARE(k.offeredRight(k.files(disk)), QString());
    }

    // R4: the same files under another path
    void r4OtherPath_data()
    {
        QTest::addColumn<int>("how");
        QTest::addRow("R4 mount point renamed, old folder kept") << 0;
        QTest::addRow("R4 mount point renamed, old folder removed") << 1;
#ifndef Q_OS_WIN
        QTest::addRow("R4 second path through a linked parent") << 2;
#endif
        QTest::addRow("R4 drive letter changed (moved by rename)") << 3;
    }
    void r4OtherPath()
    {
        QFETCH(int, how);
        Keep k;
        QVERIFY(k.open());
        QString before = k.share(QStringLiteral("Drive D/Videos")), after = k.share(QStringLiteral("Drive E/Videos"));
        if (how == 0 || how == 1) {
            before = k.share(QStringLiteral("media/user/Data/Videos"));
            after = k.share(QStringLiteral("media/user/Data1/Videos"));
        } else if (how == 2) {
            before = k.share(QStringLiteral("mnt/data/Videos"));
            after = k.share(QStringLiteral("run/media/data/Videos"));
        }
        QVERIFY(k.make(before));
        QVERIFY(k.up({before}));
        const int all = k.reads();
        k.down();
        if (how == 0 || how == 1) {
            QVERIFY(QDir().rename(k.share(QStringLiteral("media/user/Data")), k.share(QStringLiteral("media/user/Data1"))));
        } else if (how == 2) {
            QVERIFY(QDir().mkpath(k.share(QStringLiteral("run/media"))));
            QVERIFY(QFile::link(k.share(QStringLiteral("mnt/data")), k.share(QStringLiteral("run/media/data"))));
        } else {
            QVERIFY(QDir().mkpath(after));
            for (const QString &n : k.names) {
                QVERIFY(QDir().mkpath(QFileInfo(after + QLatin1Char('/') + n).absolutePath()));
                QVERIFY(QFile::rename(before + QLatin1Char('/') + n, after + QLatin1Char('/') + n));
            }
        }
        QVERIFY(k.up({after}, how == 0 ? QStringList() : QStringList{before}));
        row(QTest::currentDataTag(), k.reads(), all);
        QCOMPARE(k.reads(), 0);
        QCOMPARE(k.offeredRight(k.files(after)), QString());
    }

    // R5: every file's time shifted by the same whole step (a time zone or daylight saving on a file system that keeps
    // local times: FAT, exFAT). Taken without a reading only on such a local file system and when the step is exactly
    // the change of the UTC offset since the records were taken; otherwise every file read
    void r5Shift_data()
    {
        QTest::addColumn<qint64>("shiftMin");
        QTest::addColumn<QString>("type");
        QTest::addColumn<bool>("remote");
        QTest::addColumn<int>("system");   // 0 Windows, 1 Linux, 2 macOS
        QTest::addColumn<int>("offsetBefore");
        QTest::addColumn<int>("offsetAfter");
        QTest::addColumn<int>("reads");
        // a FAT time is local time, read as UTC = local - the offset of the moment: the offset grows, the times go back
        const QString fat = QStringLiteral("FAT32");
        QTest::addRow("R5 summer time on FAT: times -1 h") << qint64(-60) << fat << false << 0 << 3600 << 7200 << 0;
        QTest::addRow("R5 winter time on FAT: times +1 h") << qint64(60) << fat << false << 0 << 7200 << 3600 << 0;
        QTest::addRow("R5 a zone 30 min less: times +30 min") << qint64(30) << QStringLiteral("FAT") << false << 0 << 36000 << 34200 << 0;
        QTest::addRow("R5 another zone (+5 h 45 min): times -5 h 45 min") << qint64(-(5 * 60 + 45)) << fat << false << 0 << 0 << 20700 << 0;
        QTest::addRow("R5 summer time on exFAT (its times carry their offset)") << qint64(-60) << QStringLiteral("exFAT") << false << 0 << 3600 << 7200 << 6;
        QTest::addRow("R5 summer time on NTFS") << qint64(-60) << QStringLiteral("NTFS") << false << 0 << 3600 << 7200 << 6;
        QTest::addRow("R5 summer time on a network drive named FAT") << qint64(-60) << fat << true << 0 << 3600 << 7200 << 6;
        QTest::addRow("R5 summer time on vfat, Linux (the kernel's zone)") << qint64(-60) << QStringLiteral("vfat") << false << 1 << 3600 << 7200 << 6;
        QTest::addRow("R5 summer time on FAT32, Linux") << qint64(-60) << fat << false << 1 << 3600 << 7200 << 6;
        QTest::addRow("R5 summer time on msdos, macOS") << qint64(-60) << QStringLiteral("msdos") << false << 2 << 3600 << 7200 << 6;
        QTest::addRow("R5 summer time on ext4, Linux") << qint64(-60) << QStringLiteral("ext4") << false << 1 << 3600 << 7200 << 6;
        QTest::addRow("R5 -1 h on FAT, offset unchanged") << qint64(-60) << fat << false << 0 << 3600 << 3600 << 6;
        QTest::addRow("R5 +1 h on FAT as the offset grows (no system's)") << qint64(60) << fat << false << 0 << 3600 << 7200 << 6;
        QTest::addRow("R5 -2 h on FAT, offsets explain 1 h") << qint64(-120) << fat << false << 0 << 3600 << 7200 << 6;
    }
    void r5Shift()
    {
        QFETCH(qint64, shiftMin);
        QFETCH(QString, type);
        QFETCH(bool, remote);
        QFETCH(int, system);
        QFETCH(int, offsetBefore);
        QFETCH(int, offsetAfter);
        QFETCH(int, reads);
        Keep k;
        QVERIFY(k.open());
        k.fsType = type;
        k.remote = remote;
        k.system = system == 0 ? hashkeep::System::Windows : system == 1 ? hashkeep::System::Linux : hashkeep::System::Mac;
        k.offsetS = offsetBefore;
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        const int all = k.reads();
        k.down();
        for (const QString &p : k.files(k.share())) QVERIFY(setMtimeNs(p, mtimeNs(p) + shiftMin * 60 * qint64(1000000000)));
        k.offsetS = offsetAfter;
        QVERIFY(k.up());
        QVERIFY(k.rescan());
        row(QTest::currentDataTag(), k.reads(), all);
        QCOMPARE(k.reads(), reads);
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
        k.down();
        LibraryDao dao(&k.db);   // the record has the new time
        for (const QString &p : k.files(k.share()))
            QVERIFY2(dao.lookup(QFileInfo(p).absoluteFilePath(), QFileInfo(p).size(), QFileInfo(p).lastModified().toMSecsSinceEpoch(), nullptr), qPrintable(p));
        QVERIFY(k.up());   // nothing at the next start either
        QCOMPARE(k.reads(), 0);
    }

    // R5b: one file alone whose time moved by exactly one hour (no other file of its folder did): no system's step (a
    // time zone moves every file of the volume): read in full
    void r5bLoneShift()
    {
        Keep k;
        QVERIFY(k.open());
        k.fsType = QStringLiteral("FAT32");   // even on FAT, with offsets that would explain it
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        const QString p = k.files(k.share()).at(5);
        QVERIFY(setMtimeNs(p, mtimeNs(p) - 3600 * qint64(1000000000)));
        k.offsetS += 3600;
        QVERIFY(k.up());
        row("R5b one file alone -1 h", k.reads(), 1);
        QCOMPARE(k.reads(), 1);
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
    }

    // R6: the times coarser: whole seconds (a copy that rounds, another driver), even seconds (FAT), nanoseconds zeroed
    // (one driver keeps them, the other not); and the shift of R5 with FAT's even seconds at once. Taken without a
    // reading only when the folder's volume is not the one of the last complete scan (another disk, the same disk under
    // another driver); on the same volume a cut time is a write that put the time back: read
    void r6Truncate_data()
    {
        QTest::addColumn<int>("how");
        QTest::addColumn<int>("volume");   // 0 the same, 1 another identity, 2 another file system type (driver), 3 an
                                           // identity that is not a stable one (a device number), 4 a device
                                           // number before and another one now, 5 a device number before and the
                                           // UUID now (round 5: Linux without its /dev/disk/by-uuid link, then with)
        QTest::addColumn<int>("reads");
        QTest::addRow("R6 whole seconds, another disk") << 0 << 1 << 0;
        QTest::addRow("R6 whole seconds, another driver") << 0 << 2 << 0;
        QTest::addRow("R6 whole seconds, the same volume") << 0 << 0 << 6;
        QTest::addRow("R6 whole seconds, identity not stable") << 0 << 3 << 6;
        QTest::addRow("R6 whole seconds, another device number") << 0 << 4 << 6;
        QTest::addRow("R6 whole seconds, a device number then the UUID") << 0 << 5 << 6;
        QTest::addRow("R6 even seconds (FAT), another disk") << 1 << 1 << 0;
        QTest::addRow("R6 below the millisecond zeroed, the same volume") << 2 << 0 << 0;
        QTest::addRow("R6 even seconds and -1 h, another disk (FAT)") << 3 << 1 << 0;
        QTest::addRow("R6 rounded up to the next second, another disk") << 4 << 1 << 0;
        QTest::addRow("R6 rounded up to the next second, the same volume") << 4 << 0 << 6;
    }
    void r6Truncate()
    {
        QFETCH(int, how);
        QFETCH(int, volume);
        QFETCH(int, reads);
        Keep k;
        QVERIFY(k.open());
        if (how == 3) k.fsType = QStringLiteral("FAT32");
        const QString uuid = k.volumeId;
        if (volume == 4 || volume == 5) k.volumeId = QStringLiteral("fsid:803");
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        const int all = k.reads();
        k.down();
        constexpr qint64 s = 1000000000;
        for (const QString &p : k.files(k.share())) {
            const qint64 t = mtimeNs(p);
            qint64 n = t;
            if (how == 0) n = t / s * s;
            else if (how == 1 || how == 3) n = t / (2 * s) * (2 * s);
            else if (how == 2) n = t / 1000000 * 1000000;   // what is below the millisecond (100 ns against 1 ms)
            else n = (t / s + 1) * s;
            if (how == 3) n -= 3600 * s;
            QVERIFY(setMtimeNs(p, n));
        }
        if (how == 3) k.offsetS += 3600;   // the offset grew by 1 h: FAT times 1 h back
        if (volume == 1) k.volumeId = QStringLiteral("uuid:0a1b2c3d-0000-4000-8000-000000000002");
        else if (volume == 2) k.fsType = QStringLiteral("ntfs3");
        else if (volume == 3) k.volumeId = QStringLiteral("fsid:803");
        else if (volume == 4) k.volumeId = QStringLiteral("fsid:804");
        else if (volume == 5) k.volumeId = uuid;
        QVERIFY(k.up());
        QVERIFY(k.rescan());
        row(QTest::currentDataTag(), k.reads(), all);
        QCOMPARE(k.reads(), reads);
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
    }

    // The update from 6.17: its records have no UTC offset and its shared folders no volume note. The first step and
    // the first cut are read (as 6.17 would have); the offsets and notes are there after that, and the next ones taken
    void r6bFromOlderProfile()
    {
        Keep k;
        QVERIFY(k.open());
        k.fsType = QStringLiteral("FAT32");
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        auto asIn617 = [&] {
            k.db.exec(QStringLiteral("UPDATE library_files SET utc_offset=NULL, utc_offset_at=NULL"));
            k.db.exec(QStringLiteral("DELETE FROM kv WHERE ns='hashkeepVolume'"));
        };
        auto shiftAll = [&](qint64 bySec) {
            for (const QString &p : k.files(k.share())) QVERIFY(setMtimeNs(p, mtimeNs(p) + bySec * qint64(1000000000)));
        };
        constexpr qint64 s = 1000000000;
        asIn617();
        shiftAll(-3600);   // summer time
        k.offsetS += 3600;
        QVERIFY(k.up());
        row("R6b step, records of 6.17", k.reads(), 6);
        QCOMPARE(k.reads(), 6);
        k.down();
        shiftAll(3600);   // winter time: the records have their offsets now
        k.offsetS -= 3600;
        QVERIFY(k.up());
        row("R6b step again", k.reads(), 6);
        QCOMPARE(k.reads(), 0);
        k.down();
        asIn617();
        for (const QString &p : k.files(k.share())) QVERIFY(setMtimeNs(p, mtimeNs(p) / s * s));
        k.volumeId = QStringLiteral("uuid:0a1b2c3d-0000-4000-8000-000000000002");   // copied to another disk
        QVERIFY(k.up());
        row("R6b cut, no volume note (6.17)", k.reads(), 6);
        QCOMPARE(k.reads(), 6);
        k.down();
        for (const QString &p : k.files(k.share())) QVERIFY(setMtimeNs(p, mtimeNs(p) / (2 * s) * (2 * s)));
        k.volumeId = QStringLiteral("uuid:0a1b2c3d-0000-4000-8000-000000000003");   // and to a third one
        QVERIFY(k.up());
        row("R6b cut again", k.reads(), 6);
        QCOMPARE(k.reads(), 0);
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
        // the folder's volume note goes with the folder
        const QString key = QDir::cleanPath(QFileInfo(k.share()).absoluteFilePath());
        QVERIFY(!KvStore(&k.db).get(QStringLiteral("hashkeepVolume"), key).isEmpty());
        k.lib->removeFolder(k.share());
        QVERIFY(k.lib->waitIdle(30000));
        QVERIFY(KvStore(&k.db).get(QStringLiteral("hashkeepVolume"), key).isEmpty());
    }

    // R7: a file really changed in place with the same size: the first bytes, the last 128 bytes (a tag editor), one
    // block in the middle. Its time is the edit's (an hour ago: changed while OctoMX was closed). Read again, the new
    // hashes offered
    void r7RealChange_data()
    {
        QTest::addColumn<int>("file");
        QTest::addColumn<int>("where");
        const char *wheres[] = {"first bytes", "last 128 bytes", "middle block"};
        for (int file : {0, 3, 4})
            for (int where = 0; where < 3; ++where)
                QTest::addRow("R7 %s, %s", file == 0 ? "small" : file == 3 ? "2 parts" : "3 parts", wheres[where]) << file << where;
    }
    void r7RealChange()
    {
        QFETCH(int, file);
        QFETCH(int, where);
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        const QString p = k.files(k.share()).at(file);
        const qint64 size = QFileInfo(p).size();
        const qint64 at = where == 0 ? 0 : where == 1 ? size - 128 : size / 2;
        QVERIFY(patch(p, at, QByteArray(128, 'T')));
        QVERIFY(setMtimeNs(p, (QDateTime::currentSecsSinceEpoch() - 3600) * qint64(1000000000)));
        QVERIFY(k.up());
        row(QTest::currentDataTag(), k.reads(), 1);
        QCOMPARE(k.reads(), 1);
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
    }

    // R8: another program downloads into the shared folder: the file has its whole size from the first moment, its
    // content and time change every few seconds, then it is finished. It ends with the right hashes, and it is not read
    // at every look on the way
    void r8Downloading()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        const int first = k.reads();
        const QString p = k.share() + QStringLiteral("/Incoming Film.mkv");
        const qint64 size = 3 * kPart + 1234567;
        const QByteArray content = randomBytes(size, 4242);
        QVERIFY(writeFile(p, QByteArray(size, '\0')));   // preallocated
        QVERIFY(k.rescan());                            // a new file: hashed as it is now (zeros)
        const int afterNew = k.reads() - first;
        int looks = 0;
        for (qint64 at = 0; at < size; at += size / 6 + 1, ++looks) {
            QVERIFY(patch(p, at, content.mid(at, size / 6 + 1)));
            QVERIFY(k.rescan());
            QTest::qWait(300);
        }
        QVERIFY(patch(p, 0, content));   // finished
        QVERIFY(k.rescan());
        QTest::qWait(2500);              // still for "two minutes"
        QVERIFY(k.rescan());
        QTRY_VERIFY_WITH_TIMEOUT(k.offeredRight({p}).isEmpty(), 30000);
        const int reads = k.reads() - first - afterNew;
        qInfo("R8: %d looks while it was written, %d whole readings after the first one", looks, reads);
        row("R8 written by another program", reads, 1);
        QVERIFY2(reads <= 1, qPrintable(QStringLiteral("%1 readings").arg(reads)));
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
    }

    // R8b: a 5-part file another program downloads, hashed at a state B where parts 1, 3 and 5 are final and 2 and 4
    // not yet (zeros, or what the space held before; the writer stalled longer than the still time); the writer finishes
    // while OctoMX is stopped (state C, the same size). At the start it is read in full and ends with C's hashes. B: just
    // written, or its time days old
    void r8bStalledDownload_data()
    {
        QTest::addColumn<bool>("old");
        QTest::addColumn<bool>("zeros");   // the parts not written yet: zeros, or what the space held before
        QTest::addRow("R8b B just written") << false << true;
        QTest::addRow("R8b B just written, old data") << false << false;
        QTest::addRow("R8b B days old") << true << true;
    }
    void r8bStalledDownload()
    {
        QFETCH(bool, old);
        QFETCH(bool, zeros);
        Keep k;
        QVERIFY(k.open());
        const QString p = k.share() + QStringLiteral("/Downloading Film.mkv");
        const qint64 size = 45000000;   // 5 parts
        const QByteArray c = randomBytes(size, 8080);
        QByteArray b = c;
        for (int part : {1, 3}) b.replace(part * kPart, kPart, zeros ? QByteArray(kPart, '\0') : randomBytes(kPart, quint32(9090 + part)));
        QVERIFY(writeFile(p, b));
        if (old) QVERIFY(setMtimeNs(p, k.baseNs));
        else QVERIFY(setMtimeNs(p, (QDateTime::currentSecsSinceEpoch() - 600) * qint64(1000000000)));   // stalled 10 min
        QVERIFY(k.up({k.share()}));
        QCOMPARE(k.reads(), 1);
        k.down();
        QVERIFY(writeFile(p, c));   // finished
        QVERIFY(setMtimeNs(p, (QDateTime::currentSecsSinceEpoch() - 300) * qint64(1000000000)));
        QVERIFY(k.up());
        row(QTest::currentDataTag(), k.reads(), 1);
        QCOMPARE(k.reads(), 1);
        QCOMPARE(k.offeredRight({p}), QString());
    }

    // R8c: a file that another program rewrites in place while OctoMX runs: a middle part at one look, another at the
    // next. Hidden while it changes, read once in full when it is still
    void r8cRewrittenWhileRunning()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        const int first = k.reads();
        const QString p = k.files(k.share()).at(5);   // 5 parts
        QVERIFY(patch(p, 1 * kPart + 1000, randomBytes(4096, 1)));
        QVERIFY(k.rescan());
        QVERIFY(!k.offeredRight({p}).isEmpty());   // not offered under its old hashes while it changes
        QTest::qWait(600);
        QVERIFY(patch(p, 3 * kPart + 1000, randomBytes(4096, 2)));
        QVERIFY(k.rescan());
        QTest::qWait(2500);   // still for "two minutes"
        QVERIFY(k.rescan());
        QTRY_VERIFY_WITH_TIMEOUT(k.offeredRight({p}).isEmpty(), 30000);
        row("R8c rewritten while running", k.reads() - first, 1);
        QCOMPARE(k.reads() - first, 1);
    }

    // [hashkeep-618] a new file written a moment ago (still being copied in) waits until it has been still for 10 s
    // (here 1/6 of the shortened minute) before it is read
    void newFileWaits()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        const int first = k.reads();
        const QString p = k.share() + QStringLiteral("/Just Copied.ogg");
        QVERIFY(writeFile(p, randomBytes(100000, 31)));
        QSignalSpy listed(k.lib.get(), &Library::scanListed);
        k.lib->rescan();
        QTRY_VERIFY_WITH_TIMEOUT(listed.count() > 0, 30000);
        QCOMPARE(k.reads(), first);   // listed, not read yet
        QVERIFY(k.lib->waitIdle(30000));
        QCOMPARE(k.reads(), first + 1);
        QCOMPARE(k.offeredRight({p}), QString());
    }

    // [hashkeep-618] round 2: a new file written again while it waits (a copy that goes on after a pause) waits again
    // from its new time: not read on the first time's wait (here 3 s), read once when it has been still that long
    void newFileWrittenAgainWaits()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        qputenv("MX_TEST_NEW_FILE_MS", "3000");
        const auto restore = qScopeGuard([] { qunsetenv("MX_TEST_NEW_FILE_MS"); });
        const int first = k.reads();
        const QString p = k.share() + QStringLiteral("/Being Copied.ogg");
        QVERIFY(writeFile(p, randomBytes(100000, 32)));
        QElapsedTimer t;
        t.start();
        QSignalSpy listed(k.lib.get(), &Library::scanListed);
        k.lib->rescan();
        QTRY_VERIFY_WITH_TIMEOUT(listed.count() > 0, 30000);
        QTest::qWait(int(qMax<qint64>(0, 1500 - t.elapsed())));
        QVERIFY(patch(p, 5000, randomBytes(4096, 33)));   // written again 1.5 s after the first write
        QTest::qWait(int(qMax<qint64>(0, 3800 - t.elapsed())));
        const int onFirstWait = k.reads() - first;
        QVERIFY(k.lib->waitIdle(30000));
        qInfo("read on the first time's wait: %d; read in the end: %d", onFirstWait, k.reads() - first);
        QCOMPARE(onFirstWait, 0);
        QCOMPARE(k.reads() - first, 1);
        QCOMPARE(k.offeredRight({p}), QString());
    }

    // [hashkeep-618] a recorded file whose time changed (an hour ago: changed while OctoMX was closed) is not offered
    // from the scan on until its reading ends (slowed here: 10 MB/s), and is offline for the networks meanwhile (what
    // they keep for it stays); in the Shared Files page's list as not hashed (Show > Only Files Waiting To Be Hashed)
    void hiddenUntilRead()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        const QString p = k.files(k.share()).at(4);   // 3 parts
        QVERIFY(patch(p, QFileInfo(p).size() - 128, QByteArray(128, 'T')));
        QVERIFY(setMtimeNs(p, (QDateTime::currentSecsSinceEpoch() - 3600) * qint64(1000000000)));
        k.settings.setValue(keys::library::HashLimit, 10);
        k.make();
        k.lib->start();
        const QString fp = QFileInfo(p).absoluteFilePath();
        auto offered = [&] {
            for (const SharedFile &f : k.lib->sharedFiles())
                if (f.path == fp) return true;
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(k.lib->hashingNow() > 0, 30000);
        QTest::qWait(200);
        QVERIFY2(k.lib->hashingNow() > 0, "the reading ended before the row could look (slower limit needed)");
        QVERIFY(!offered());
        QVERIFY(k.lib->offlineFiles().contains(fp));
        int waitingInList = 0;
        for (const SharedFile &f : k.lib->files())
            if (f.path == fp && !f.hashed) ++waitingInList;
        QCOMPARE(waitingInList, 1);
        QVERIFY(k.lib->waitIdle(120000));
        QCOMPARE(k.offeredRight({p}), QString());
        QVERIFY(!k.lib->offlineFiles().contains(fp));
    }

    // [hashkeep-618] round 4: a file hidden until it is read, moved by OctoMX meanwhile (renamePaths: a download's folder
    // renamed, issue 77's replay at a start): hidden and offline under its new name, read there, then offered
    void hiddenRenamedWhileWaiting()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        const QString a = k.files(k.share()).at(4), b = k.files(k.share()).at(5);   // b: films/Sample Film.mkv
        for (const QString &p : {a, b}) {
            QVERIFY(patch(p, QFileInfo(p).size() - 128, QByteArray(128, 'R')));
            QVERIFY(setMtimeNs(p, (QDateTime::currentSecsSinceEpoch() - 3600) * qint64(1000000000)));
        }
        k.settings.setValue(keys::library::HashLimit, 10);
        k.make();
        k.lib->start();
        QTRY_VERIFY_WITH_TIMEOUT(k.lib->hashingNow() > 0, 30000);
        const QString oldDir = QFileInfo(k.share() + QStringLiteral("/films")).absoluteFilePath();
        const QString newDir = QFileInfo(k.share()).absoluteFilePath() + QStringLiteral("/movies");
        const QString oldB = QFileInfo(b).absoluteFilePath(), newB = newDir + QStringLiteral("/Sample Film.mkv");
        QVERIFY(k.lib->offlineFiles().contains(oldB));
        QVERIFY(QDir().rename(oldDir, newDir));
        k.lib->renamePaths(oldDir, newDir);
        const QStringList off = k.lib->offlineFiles();
        QVERIFY2(off.contains(newB), "not offline under its new name");
        QVERIFY(!off.contains(oldB));
        for (const SharedFile &f : k.lib->sharedFiles()) QVERIFY2(f.path != newB, "offered before it was read");
        QVERIFY(k.lib->waitIdle(180000));
        QCOMPARE(k.offeredRight({a, newB}), QString());
        QVERIFY(!k.lib->offlineFiles().contains(newB));
    }

    // R9: replaced by another file of the same name and size with an older time (restored from a backup)
    void r9Restored_data()
    {
        QTest::addColumn<int>("file");
        QTest::addRow("R9 small") << 0;
        QTest::addRow("R9 3 parts") << 4;
        QTest::addRow("R9 5 parts") << 5;
    }
    void r9Restored()
    {
        QFETCH(int, file);
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        const QString p = k.files(k.share()).at(file);
        const qint64 t = mtimeNs(p);
        QVERIFY(writeFile(p, randomBytes(QFileInfo(p).size(), 777)));
        QVERIFY(setMtimeNs(p, t - 30 * 86400 * qint64(1000000000)));
        QVERIFY(k.up());
        row(QTest::currentDataTag(), k.reads(), 1);
        QCOMPARE(k.reads(), 1);
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
    }

    // R10: a file whose size changed
    void r10SizeChanged()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        const QString p = k.files(k.share()).at(4);
        const qint64 t = mtimeNs(p);
        {
            QFile f(p);
            QVERIFY(f.open(QIODevice::Append));
            QCOMPARE(f.write("x"), qint64(1));
        }
        QVERIFY(setMtimeNs(p, t));   // even with the time it had
        QVERIFY(k.up());
        row("R10 size changed", k.reads(), 1);
        QCOMPARE(k.reads(), 1);
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
    }

    // R11: renamed or moved inside the shares (the time kept, as a rename keeps it)
    void r11Moved_data()
    {
        QTest::addColumn<int>("how");
        QTest::addRow("R11 renamed in its folder") << 0;
        QTest::addRow("R11 moved to another folder") << 1;
        QTest::addRow("R11 moved to another shared folder") << 2;
        QTest::addRow("R11 moved while OctoMX runs") << 3;
    }
    void r11Moved()
    {
        QFETCH(int, how);
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        const QString other = k.share(QStringLiteral("other"));
        QVERIFY(QDir().mkpath(other));
        QVERIFY(k.up({k.share(), other}));
        const int first = how == 3 ? k.reads() : 0;
        if (how != 3) k.down();
        QStringList now = k.files(k.share());
        QStringList targets;
        for (int i : {0, 4, 5}) {
            const QString from = now.at(i);
            const QString name = QFileInfo(from).fileName();
            const QString to = how == 0 ? QFileInfo(from).absolutePath() + QStringLiteral("/Renamed ") + name
                               : how == 2 ? other + QLatin1Char('/') + name
                                          : k.share() + QStringLiteral("/moved/") + name;
            QVERIFY(QDir().mkpath(QFileInfo(to).absolutePath()));
            QVERIFY(QFile::rename(from, to));
            now[i] = to;
            targets << to;
        }
        if (how == 3) QVERIFY(k.rescan());
        else QVERIFY(k.up());
        row(QTest::currentDataTag(), k.reads() - first, 3);
        QCOMPARE(k.reads() - first, 0);
        QCOMPARE(k.offeredRight(now), QString());
    }

    // R12: 200 files touched (time set to now, content the same) by a backup or sync tool or a virus scanner, and the
    // big files of the set with them
    void r12Touched()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QStringList many;
        for (int i = 0; i < 200; ++i) {
            const QString p = k.share() + QStringLiteral("/many/Sample %1.txt").arg(i, 3, 10, QLatin1Char('0'));
            QVERIFY(writeFile(p, randomBytes(4000 + i, quint32(5000 + i))));
            QVERIFY(setMtimeNs(p, k.baseNs));
            many << p;
        }
        QVERIFY(k.up({k.share()}));
        const int all = k.reads();
        const qint64 now = QDateTime::currentSecsSinceEpoch() * qint64(1000000000);
        for (const QString &p : many + k.files(k.share())) QVERIFY(setMtimeNs(p, now));
        QVERIFY(k.rescan());
        // while they wait to be still: not offered, but offline for the networks (a torrent made of one is kept)
        QVERIFY(k.lib->offlineFiles().contains(QFileInfo(k.files(k.share()).at(5)).absoluteFilePath()));
        // round 2: and in the Shared Files page's list as not hashed (Show > Only Files Waiting To Be Hashed)
        int waitingInList = 0;
        for (const SharedFile &f : k.lib->files())
            if (!f.hashed && f.path == QFileInfo(k.files(k.share()).at(5)).absoluteFilePath()) ++waitingInList;
        QCOMPARE(waitingInList, 1);
        QTest::qWait(2500);   // still for "two minutes"
        QVERIFY(k.rescan());
        QTRY_VERIFY_WITH_TIMEOUT(k.offeredRight(many + k.files(k.share())).isEmpty(), 30000);
        const int again = k.reads() - all;
        row("R12 touched (all files)", again, all);
        // a time set to now by another program is no system's: every file read again, as before 6.18
        QCOMPARE(again, 206);
        QCOMPARE(k.offeredRight(many + k.files(k.share())), QString());
    }

    // [hashkeep-618] round 2: the readings of files whose time changed are background reading like any other
    // (HashGate::setReaders, the default of library/hashThreads: 1). A long reader of the networks (an ed3k tree, a
    // torrent of a library seed: a `last` job) reads blocks the whole time; the library reads its three big files again
    // meanwhile. Never a file of the library open while the long reader reads a block (it gives its place up and waits:
    // it has to, at least once), every place given back at the end; the three files not offered while they wait and are
    // read (offline for the networks)
    void oneReaderBesideRereads()
    {
        Keep k;
        QVERIFY(k.open());
        k.settings.setValue(keys::library::HashThreads, 1);
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        const int all = k.reads();
        const QStringList big = k.files(k.share()).mid(3);
        QStringList bigAbs;
        for (const QString &p : big) {
            QVERIFY(setMtimeNs(p, mtimeNs(p) + qint64(3607) * 1000000000));   // an hour and 7 s: no system did that
            bigAbs << QFileInfo(p).absoluteFilePath();
        }
        QTest::qWait(2500);   // and still for "two minutes"
        const std::shared_ptr<HashGate> gate = k.lib->hashGate();
        const QString root = QFileInfo(k.root).absoluteFilePath();
        std::atomic<bool> stop{false};
        std::atomic<int> besides{0}, blocks{0}, stood{0};
        std::thread reader([&] {
            for (int file = 0; !stop; ++file) {
                HashGate::Job job(true);
                gate->onFile(job, k.dir.filePath(QStringLiteral("elsewhere/tree %1.bin").arg(file)));
                for (int b = 0; b < 20 && !stop; ++b) {
                    if (gate->mustWait(job)) {   // its file closed while it waits
                        ++stood;
                        if (!gate->wait(job)) break;
                    }
                    QElapsedTimer t;   // a block of 5 ms: a file of the library open at any moment of it?
                    t.start();
                    while (t.elapsed() < 5)
                        if (background::openUnder(root) > 0) ++besides;
                    ++blocks;
                    gate->pace(job, 1024 * 1024, 5000, 0);
                }
                gate->fileDone(job);
            }
        });
        QTRY_VERIFY_WITH_TIMEOUT(blocks.load() >= 10, 10000);   // it reads before the library begins
        QHash<QString, qint64> newTime;   // a changed file offered under its old record: offered with its old time
        for (const QString &p : bigAbs) newTime.insert(p, QFileInfo(p).lastModified().toMSecsSinceEpoch());
        int offeredMeanwhile = 0, notOffline = 0;   // samples while the scan and the readings run
        QTimer look;
        connect(&look, &QTimer::timeout, this, [&] {
            if (k.lib->hashingNow() == 0) return;
            const QStringList offline = k.lib->offlineFiles();
            for (const SharedFile &f : k.lib->sharedFiles())
                if (newTime.contains(f.path) && f.mtime.toMSecsSinceEpoch() != newTime.value(f.path)) ++offeredMeanwhile;
            for (const QString &p : bigAbs)
                if (!offline.contains(p)) {
                    SharedFile f;
                    if (!k.lib->sharedFileAt(p, &f) || !f.hashed) ++notOffline;
                }
        });
        look.start(1);
        const bool idle = k.rescan();
        look.stop();
        const int blocksAtEnd = blocks.load();
        QTRY_VERIFY_WITH_TIMEOUT(blocks.load() >= blocksAtEnd + 10, 10000);   // and reads on after it
        stop = true;
        reader.join();
        qInfo("full reads %d, long reader: %d blocks, stood still %d times, %d moments beside a library file; %d samples "
              "of a changed file offered under its old record, %d neither offered nor offline", k.reads() - all, blocks.load(), stood.load(),
              besides.load(), offeredMeanwhile, notOffline);
        QVERIFY(idle);
        QCOMPARE(k.reads() - all, 3);
        QCOMPARE(besides.load(), 0);
        QVERIFY(stood.load() > 0);
        QCOMPARE(gate->readersNow(), 0);
        QCOMPARE(offeredMeanwhile, 0);
        QCOMPARE(notOffline, 0);
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
    }

    // [hashkeep-618] round 2: a download that finishes into a shared folder (the engine's requestHash, or addHashed with
    // the hashes of its own last pass) is offered at once, with the 10 s wait for new files in force: its time is
    // seconds old when the library first sees it, and neither path waits for it to be still or hides it. A rescan in
    // that time does not take it out either
    void finishedDownloadAtOnce()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        qputenv("MX_TEST_NEW_FILE_MS", "10000");
        const auto restore = qScopeGuard([] { qunsetenv("MX_TEST_NEW_FILE_MS"); });
        const int first = k.reads();
        const QString read = k.share() + QStringLiteral("/Finished Song.ogg");      // the library reads it
        const QString given = k.share() + QStringLiteral("/Finished Show.mkv");     // the engine gives its hashes
        QVERIFY(writeFile(read, randomBytes(400000, 41)));
        const QByteArray givenData = randomBytes(15000000, 42);
        QVERIFY(writeFile(given, givenData));
        hash::MultiHasher h(hash::MultiHasher::Default);
        h.update(givenData.constData(), givenData.size());
        h.finish();
        QElapsedTimer t;
        t.start();
        k.lib->requestHash(read);
        k.lib->addHashed(given, h.hashes(), h.ed2kPartHashes(), h.aichPartHashes());
        QTRY_VERIFY_WITH_TIMEOUT(k.offeredRight({read, given}).isEmpty(), 9000);
        const qint64 offeredMs = t.elapsed();
        QVERIFY(k.lib->waitIdle(9000));
        const int readsThen = k.reads() - first;
        // a rescan while their time is seconds old: still offered, not read again
        bool hiddenMeanwhile = false;
        QTimer look;
        connect(&look, &QTimer::timeout, this, [&] { hiddenMeanwhile = hiddenMeanwhile || !k.offeredRight({read, given}).isEmpty(); });
        look.start(1);
        k.lib->rescan();
        const bool idle = k.lib->waitIdle(9000);
        look.stop();
        qInfo("offered after %lld ms, %d read (of 2), hidden during the rescan: %s", offeredMs, readsThen,
              hiddenMeanwhile ? "yes" : "no");
        QVERIFY(idle);
        QVERIFY(offeredMs < 5000);
        QCOMPARE(readsThen, 1);
        QVERIFY(!hiddenMeanwhile);
        QCOMPARE(k.reads() - first, 1);
        QCOMPARE(k.offeredRight({read, given}), QString());
    }
    // [hashkeeprev-618] the independent review's rows (taken by hand, adapted to the rule of round 2): each one is a file
    // whose CONTENT changed with the same size: it must end offered under the hashes of what is on the disk

    // REV1: a download of another program (a torrent client: the file has its whole size from the start, sparse) stalled
    // for days with pieces missing that are SMALLER than an eD2k part (4 MiB holes of zeros in parts 2 and 4: no part is
    // all zeros), or with parts holding what the space held before. OctoMX reads it days after its last write. The
    // download then finishes (the same size), while OctoMX is stopped or in one write while it runs: read in full
    void rev1StalledDaysThenFinished_data()
    {
        QTest::addColumn<int>("missing");   // 0: 4 MiB holes of zeros, 1: old data
        QTest::addColumn<bool>("running");
        QTest::addRow("REV1 holes under a part, finished while stopped") << 0 << false;
        QTest::addRow("REV1 old data, finished while stopped") << 1 << false;
        QTest::addRow("REV1 holes under a part, finished while running") << 0 << true;
    }
    void rev1StalledDaysThenFinished()
    {
        QFETCH(int, missing);
        QFETCH(bool, running);
        Keep k;
        QVERIFY(k.open());
        const QString p = k.share() + QStringLiteral("/Downloading Film.mkv");
        const qint64 size = 45000000;   // 5 parts
        const QByteArray c = randomBytes(size, 8080);
        QByteArray b = c;
        for (int part : {1, 3})
            b.replace(part * kPart, missing == 0 ? 4 * 1024 * 1024 : kPart,
                      missing == 0 ? QByteArray(4 * 1024 * 1024, '\0') : randomBytes(kPart, quint32(9090 + part)));
        QVERIFY(writeFile(p, b));
        QVERIFY(setMtimeNs(p, k.baseNs));   // stalled three days ago
        QVERIFY(k.up({k.share()}));
        QCOMPARE(k.reads(), 1);
        int reads = 0;
        if (running) {
            const int first = k.reads();
            QVERIFY(writeFile(p, c));   // the last pieces, in one write
            QVERIFY(k.rescan());
            QTest::qWait(2500);         // still for "two minutes"
            QVERIFY(k.rescan());
            QVERIFY(k.lib->waitIdle(60000));
            reads = k.reads() - first;
        } else {
            k.down();
            QVERIFY(writeFile(p, c));   // finished
            QVERIFY(setMtimeNs(p, (QDateTime::currentSecsSinceEpoch() - 300) * qint64(1000000000)));
            QVERIFY(k.up());
            reads = k.reads();
        }
        row(QTest::currentDataTag(), reads, 1);
        QCOMPARE(reads, 1);
        QCOMPARE(k.offeredRight({p}), QString());
    }

    // REV2: two files of one shared folder rewritten with the same size whose new times are their old ones plus a whole
    // number of quarter hours (+24 h: stamped at a release time; +1 h: written together twice). The four other files of
    // the folder kept their times: no system's step (here even on FAT with the offsets that would explain it). Both read
    void rev2QuorumOfRealChanges_data()
    {
        QTest::addColumn<QList<int>>("changed");
        QTest::addColumn<qint64>("stepMin");
        QTest::addRow("REV2 two songs, +24 h (stamped at a release time)") << QList<int>{0, 1} << qint64(24 * 60);
        QTest::addRow("REV2 two shows, +1 h (written together twice)") << QList<int>{3, 4} << qint64(60);
        QTest::addRow("REV2 three files +1 h, three kept their time") << QList<int>{3, 4, 5} << qint64(60);
    }
    void rev2QuorumOfRealChanges()
    {
        QFETCH(QList<int>, changed);
        QFETCH(qint64, stepMin);
        Keep k;
        QVERIFY(k.open());
        k.fsType = QStringLiteral("FAT32");
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        const QStringList all = k.files(k.share());
        for (int i : changed) {
            const QString p = all.at(i);
            const qint64 t = mtimeNs(p);
            QVERIFY(writeFile(p, randomBytes(QFileInfo(p).size(), quint32(4400 + i))));   // new content, same size
            QVERIFY(setMtimeNs(p, t + stepMin * 60 * qint64(1000000000)));
        }
        k.offsetS -= int(stepMin * 60);   // offsets that would explain the step
        QVERIFY(k.up());
        row(QTest::currentDataTag(), k.reads(), int(changed.size()));
        QCOMPARE(k.reads(), int(changed.size()));
        QCOMPARE(k.offeredRight(all), QString());
    }

    // REV3: a file edited in place with the same size (a tag editor writing into the tag's padding) by a tool that puts
    // the file's time back afterwards through an interface of whole seconds: the time comes back up to 999 ms off. Read
    void rev3EditedTimeRestoredToTheSecond_data()
    {
        QTest::addColumn<int>("file");
        QTest::addRow("REV3 small") << 0;
        QTest::addRow("REV3 5 parts") << 5;
    }
    void rev3EditedTimeRestoredToTheSecond()
    {
        QFETCH(int, file);
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        const QString p = k.files(k.share()).at(file);
        const qint64 t = mtimeNs(p);
        QVERIFY(patch(p, 10, QByteArray(64, 'T')));   // the tag
        constexpr qint64 s = 1000000000;
        QVERIFY(setMtimeNs(p, t / s * s));            // put back, to the second
        QVERIFY(k.up());
        row(QTest::currentDataTag(), k.reads(), 1);
        QCOMPARE(k.reads(), 1);
        QCOMPARE(k.offeredRight({p}), QString());
    }

    // REV4: a file changed (its time an hour ago) while OctoMX runs, with background reading paused (library/hashPaused):
    // not offered from the scan on while its reading waits, offline for the networks
    void rev4ChangedWhileReadingWaits()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        const QString p = k.files(k.share()).at(5);
        QVERIFY(patch(p, 1000, randomBytes(4096, 77)));
        QVERIFY(setMtimeNs(p, (QDateTime::currentSecsSinceEpoch() - 3600) * qint64(1000000000)));
        k.settings.setValue(keys::library::HashPaused, true);
        QSignalSpy listed(k.lib.get(), &Library::scanListed);
        k.lib->rescan();
        QTRY_VERIFY_WITH_TIMEOUT(listed.count() > 0, 30000);
        QTest::qWait(1000);
        const QString why = k.offeredRight({p});
        qInfo("REV4 while its reading waits: %s", why.isEmpty() ? "offered" : qPrintable(why));
        QVERIFY2(why.startsWith(QLatin1String("not ")), qPrintable(why));
        QVERIFY(k.lib->offlineFiles().contains(QFileInfo(p).absoluteFilePath()));
        k.settings.setValue(keys::library::HashPaused, false);
        QVERIFY(k.lib->waitIdle(120000));
        QCOMPARE(k.offeredRight({p}), QString());
    }

    // REV5: a 5-part file changed ONCE in a middle part, its time an hour ago: read in full; the next start has nothing
    void rev5OneMiddleEdit()
    {
        Keep k;
        QVERIFY(k.open());
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        const QString p = k.files(k.share()).at(5);
        QVERIFY(patch(p, 2 * kPart + 1000, randomBytes(4096, 55)));   // the third part (index 2)
        QVERIFY(setMtimeNs(p, (QDateTime::currentSecsSinceEpoch() - 3600) * qint64(1000000000)));
        QVERIFY(k.up());
        row("REV5 one middle edit", k.reads(), 1);
        QCOMPARE(k.reads(), 1);
        QCOMPARE(k.offeredRight({p}), QString());
        k.down();
        QVERIFY(k.up());
        QCOMPARE(k.reads(), 0);
        QCOMPARE(k.offeredRight({p}), QString());
    }

    // REV9 (the review of round 2): a FAT time is local time, read as UTC = local - the offset of the moment. Summer
    // time (the offset grows by 1 h) moves every time 1 h back; six files rewritten with +1 h as the offset grows is no
    // system's: read
    void rev9FatDstSign_data()
    {
        QTest::addColumn<qint64>("shiftMin");
        QTest::addColumn<int>("offsetAfter");
        QTest::addColumn<int>("reads");
        QTest::addRow("REV9 summer time on FAT: times -1 h, taken") << qint64(-60) << 7200 << 0;
        QTest::addRow("REV9 winter time on FAT: times +1 h, taken") << qint64(60) << 0 << 0;
        QTest::addRow("REV9 six files rewritten, +1 h as the offset grows: read") << qint64(60) << 7200 << 6;
    }
    void rev9FatDstSign()
    {
        QFETCH(qint64, shiftMin);
        QFETCH(int, offsetAfter);
        QFETCH(int, reads);
        Keep k;
        QVERIFY(k.open());
        k.fsType = QStringLiteral("FAT32");
        k.offsetS = 3600;
        QVERIFY(k.make(k.share()));
        QVERIFY(k.up({k.share()}));
        k.down();
        int i = 0;
        for (const QString &p : k.files(k.share())) {
            const qint64 t = mtimeNs(p);
            if (reads == 6) QVERIFY(writeFile(p, randomBytes(QFileInfo(p).size(), quint32(990 + i++))));   // rewritten
            QVERIFY(setMtimeNs(p, t + shiftMin * 60 * qint64(1000000000)));
        }
        k.offsetS = offsetAfter;
        QVERIFY(k.up());
        row(QTest::currentDataTag(), k.reads(), 6);
        QCOMPARE(k.reads(), reads);
        QCOMPARE(k.offeredRight(k.files(k.share())), QString());
    }

    // REV7: a shared folder of 3 fixed-size files a periodic job rewrites together (round-robin databases, snapshots, a
    // ring log): between two scans every file moved by the same multiple of the period. On ext4 a step is never the
    // system's; on FAT (times of even seconds: the step is exact there) the UTC offset did not change. Read
    void rev7PeriodicJobFolder_data()
    {
        QTest::addColumn<qint64>("stepMin");
        QTest::addColumn<bool>("fat");
        QTest::addRow("REV7 3 rrd files, +15 min") << qint64(15) << false;
        QTest::addRow("REV7 3 rrd files, +1 h") << qint64(60) << false;
        QTest::addRow("REV7 3 rrd files on FAT, +15 min exactly") << qint64(15) << true;
        QTest::addRow("REV7 3 rrd files on FAT, +1 h exactly") << qint64(60) << true;
    }
    void rev7PeriodicJobFolder()
    {
        QFETCH(qint64, stepMin);
        QFETCH(bool, fat);
        Keep k;
        QVERIFY(k.open());
        if (fat) k.fsType = QStringLiteral("FAT32");
        const QString share = k.share(QStringLiteral("stats"));
        QStringList files;
        constexpr qint64 ms = 1000000, s = 1000000000;
        auto at = [&](int i, qint64 t) { return fat ? t / (2 * s) * (2 * s) + i * 2 * s : t + i * 120 * ms; };
        for (int i = 0; i < 3; ++i) {
            const QString p = share + QStringLiteral("/Sample Host %1.rrd").arg(i + 1);
            QVERIFY(writeFile(p, randomBytes(300000, quint32(600 + i))));
            QVERIFY(setMtimeNs(p, at(i, k.baseNs)));   // one run
            files << p;
        }
        QVERIFY(k.up({share}));
        QCOMPARE(k.reads(), 3);
        k.down();
        for (int i = 0; i < 3; ++i) {   // the next run that a scan sees
            QVERIFY(writeFile(files.at(i), randomBytes(300000, quint32(700 + i))));
            QVERIFY(setMtimeNs(files.at(i), fat ? at(i, k.baseNs) + stepMin * 60 * s : k.baseNs + stepMin * 60000 * ms + i * 150 * ms + 400 * ms));
        }
        QVERIFY(k.up());
        row(QTest::currentDataTag(), k.reads(), 3);
        QCOMPARE(k.reads(), 3);
        QCOMPARE(k.offeredRight(files), QString());
    }

    // REV8: a whole shared music folder retagged in place (same sizes) by a tag editor that puts the times back through
    // a whole-second interface: "cut to whole seconds" explains the whole folder, but the volume is the same as at the
    // last scan: a cut time there is a write. Read, as in 6.17
    void rev8FolderRetaggedTimesKept()
    {
        Keep k;
        QVERIFY(k.open());
        const QString share = k.share(QStringLiteral("music"));
        QStringList files;
        for (int i = 0; i < 4; ++i) {
            const QString p = share + QStringLiteral("/Sample Song %1.ogg").arg(i + 1);
            QVERIFY(writeFile(p, randomBytes(400000 + i * 1000, quint32(800 + i))));
            QVERIFY(setMtimeNs(p, k.baseNs + i * qint64(86400) * 1000000000 / 7 + i * 77777777));
            files << p;
        }
        QVERIFY(k.up({share}));
        QCOMPARE(k.reads(), 4);
        k.down();
        constexpr qint64 s = 1000000000;
        for (const QString &p : files) {
            const qint64 t = mtimeNs(p);
            QVERIFY(patch(p, 20, QByteArray(32, 'R')));   // the new tag
            QVERIFY(setMtimeNs(p, t / s * s));
        }
        QVERIFY(k.up());
        row("REV8 a folder retagged, times put back to the second", k.reads(), 4);
        QCOMPARE(k.reads(), 4);
        QCOMPARE(k.offeredRight(files), QString());
    }

    // R13: moves with another time. A FAT drive whose letter changed (the files moved by rename) while summer time began:
    // the folder's quorum and the offsets explain the new times, nothing read. A file moved and rewritten with the same
    // size (another time, no system's): read. A library copied to another disk without its times: read once
    void r13MovedOtherTime_data()
    {
        QTest::addColumn<int>("how");
        QTest::addColumn<int>("reads");
        QTest::addRow("R13 FAT drive letter changed and -1 h (summer time)") << 0 << 0;
        QTest::addRow("R13 moved and rewritten, same size") << 1 << 1;
        QTest::addRow("R13 copied without its times") << 2 << 6;
    }
    void r13MovedOtherTime()
    {
        QFETCH(int, how);
        QFETCH(int, reads);
        Keep k;
        QVERIFY(k.open());
        if (how == 0) k.fsType = QStringLiteral("FAT32");
        const QString before = k.share(QStringLiteral("Drive D/Videos")), after = k.share(QStringLiteral("Drive E/Videos"));
        QVERIFY(k.make(before));
        QVERIFY(k.up({before}));
        k.down();
        QVERIFY(QDir().mkpath(after));
        constexpr qint64 s = 1000000000;
        const qint64 copiedAt = (QDateTime::currentSecsSinceEpoch() - 600) * s;
        for (int i = 0; i < k.names.size(); ++i) {
            const QString from = before + QLatin1Char('/') + k.names.at(i), to = after + QLatin1Char('/') + k.names.at(i);
            QVERIFY(QDir().mkpath(QFileInfo(to).absolutePath()));
            const qint64 t = mtimeNs(from);
            if (how == 2) {
                QVERIFY(QFile::copy(from, to));
                QVERIFY(setMtimeNs(to, copiedAt + i * s));
                continue;
            }
            QVERIFY(QFile::rename(from, to));
            if (how == 0) QVERIFY(setMtimeNs(to, t - 3600 * s));
            else if (i == 4) {
                QVERIFY(writeFile(to, randomBytes(QFileInfo(to).size(), 6060)));
                QVERIFY(setMtimeNs(to, copiedAt));
            }
        }
        if (how == 0) k.offsetS += 3600;
        QVERIFY(k.up({after}, {before}));
        row(QTest::currentDataTag(), k.reads(), 6);
        QCOMPARE(k.reads(), reads);
        QCOMPARE(k.offeredRight(k.files(after)), QString());
    }
};

QTEST_MAIN(TestLibraryKeep)
#include "tst_library_keep.moc"
