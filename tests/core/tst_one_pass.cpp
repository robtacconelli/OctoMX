// SPDX-License-Identifier: GPL-3.0-or-later
// [onepass-618] One read per shared file (mx/file_pass.h, core/one_pass.h): the library's own read computes what the
// networks want beyond the hashes and hands it over at once; a library hashed before (6.17) or a network switched on
// later costs ONE catch-up read per file for all networks together, and never another. Every read of a shared file
// is counted by the background reader's tally (mx/background.h).
#include <QtTest/QSignalSpy>
#include <QtTest/QtTest>

#include "core/database.h"
#include "core/library.h"
#include "core/one_pass.h"
#include "mx/background.h"
#include "mx/file_pass.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"
#include "mxhash/blake3.h"
#include "mxhash/bt_pieces.h"
#include "mxhash/multi_hasher.h"

#include <QtCore/QMutex>
#include <QtCore/QRandomGenerator>
#include <QtCore/QTemporaryDir>

#include <ctime>

using namespace mx;

namespace {
constexpr qint64 KiB = 1024;
constexpr int Both = FilePass::BtPieces | FilePass::Ed3kValues;

QByteArray randomBytes(qint64 n, quint32 seed)
{
    QByteArray b(n, Qt::Uninitialized);
    QRandomGenerator g(seed);
    for (qint64 i = 0; i < n; ++i) b[i] = char(g.generate() & 0xff);
    return b;
}

void writeFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write(data), qint64(data.size()));
    f.flush();
    QVERIFY(f.setFileTime(QDateTime::currentDateTime().addDays(-10), QFileDevice::FileModificationTime));
}

// Bytes every background::Reader read, by the path it opened
struct Tally {
    QMutex mutex;
    QHash<QString, qint64> bytes;
    Tally()
    {
        background::setReadTally([this](const QString &path, qint64, qint64 n) {
            QMutexLocker l(&mutex);
            bytes[QDir::cleanPath(path)] += n;
        });
    }
    ~Tally() { background::setReadTally({}); }
    qint64 of(const QString &path)
    {
        QMutexLocker l(&mutex);
        return bytes.value(QDir::cleanPath(path));
    }
    qint64 total()
    {
        QMutexLocker l(&mutex);
        qint64 t = 0;
        for (qint64 v : std::as_const(bytes)) t += v;
        return t;
    }
    void clear()
    {
        QMutexLocker l(&mutex);
        bytes.clear();
    }
};

// What a network does with passes, as the BitTorrent and ed3k plugins do: it keeps what it made by CONTENT (size +
// SHA-1, as ed3k's roots.txt), and with each list asks the library for what it still lacks of a file, once
struct Sink {
    int wants = Both;
    QHash<QByteArray, int> have;          // content key -> kinds made
    QHash<QString, int> waiting;          // asked, not yet answered
    QList<FilePass> passes;
    int asks = 0, answers = 0, failed = 0;
    Library *lib = nullptr;
    static QByteArray keyOf(qint64 size, const FileHashes &h) { return QByteArray::number(size) + '-' + h.sha1.toHex(); }
    void take(const FilePass &p)
    {
        FilePass mine = p;
        mine.kinds &= wants;
        if (!mine.kinds && !(mine.asked & wants)) return;
        passes << mine;
        if (mine.kinds) have[keyOf(p.size, p.hashes)] |= mine.kinds;
        if (waiting.contains(p.path)) {
            ++answers;
            if (p.asked & wants) ++failed;
            waiting.remove(p.path);
        }
    }
    void list(const QList<SharedFile> &files)
    {
        for (const SharedFile &f : files) {
            const int need = wants & ~have.value(keyOf(f.size, f.hashes));
            if (!need || waiting.contains(f.path)) continue;
            if (lib->askFilePass(f, need)) {
                ++asks;
                waiting.insert(f.path, need);
            }
        }
    }
};

struct Lib {
    QTemporaryDir *dir;
    SimpleSettings settings;
    Database db;
    std::unique_ptr<Library> lib;
    QString share;
    Sink *sink;

    Lib(QTemporaryDir *d, Sink *s, bool pushOff = false) : dir(d), sink(s)
    {
        share = QDir::cleanPath(dir->path()) + QStringLiteral("/Share");
        QDir().mkpath(share);
        settings.setValue(keys::library::WatchFolders, false);
        settings.setValue(keys::transfers::ShareCompleted, false);
        db.open(dir->filePath(QStringLiteral("octomx.db")));
        lib = std::make_unique<Library>(&settings, &db);
        sink->lib = lib.get();
        lib->setPassWants([s](const QString &) { return s->wants; });
        if (!pushOff)
            QObject::connect(lib.get(), &Library::filePassed, lib.get(), [s](const FilePass &p) { s->take(p); });
        else   // the mutant: what the library's own read gave is not handed over (asks are still answered)
            QObject::connect(lib.get(), &Library::filePassed, lib.get(), [s](const FilePass &p) { if (p.catchUp) s->take(p); });
        QObject::connect(lib.get(), &Library::sharedFilesUpdated, lib.get(), [s](const QList<SharedFile> &f) { s->list(f); });
    }
    ~Lib()
    {
        if (lib) lib->stop();
        lib.reset();
        db.close();
    }
    void start()
    {
        lib->addFolder(share, true);
        lib->start();
    }
    // the library has read and listed everything, the catch-up is done, and the sink has had a list after it
    bool settle(int files, int timeoutMs = 60000)
    {
        return QTest::qWaitFor([&] {
            return lib->fileCount() == files && !lib->isScanning() && lib->sharedFiles().size() == files
                && lib->onePass()->idle() && sink->waiting.isEmpty();
        }, timeoutMs) && (QTest::qWait(2600), lib->onePass()->idle() && sink->waiting.isEmpty());
    }
};

struct Files {
    QStringList paths;
    QList<QByteArray> data;
};

Files makeFiles(const QString &share)
{
    // 1 byte; one ed3k block; just above (two blocks, the second 1 byte); a 32 KiB piece size with a short last piece
    const QList<qint64> sizes{1, 256 * KiB, 256 * KiB + 1, 3 * 1024 * KiB + 7, 2684355 + 1};
    Files fs;
    for (int i = 0; i < sizes.size(); ++i) {
        fs.paths << share + QStringLiteral("/f%1.bin").arg(i);
        fs.data << randomBytes(sizes[i], quint32(100 + i));
        writeFile(fs.paths.last(), fs.data.last());
    }
    return fs;
}
} // namespace

class TestOnePass : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { qputenv("MX_GATE_PRESSURE", "0"); }

    // A new file with both networks wanting more: read ONCE, and the pass carries exactly what a reader of its own
    // would compute (pieces at libtorrent's automatic size, ed3k's root and block values)
    void newFileIsReadOnce()
    {
        QTemporaryDir dir;
        Sink sink;
        Tally tally;
        Lib l(&dir, &sink);
        const Files fs = makeFiles(l.share);
        l.start();
        QVERIFY(l.settle(int(fs.paths.size())));
        QCOMPARE(sink.asks, 0);                                   // nothing was missing: the pass came with the read
        QCOMPARE(l.lib->onePass()->reads(), 0);
        for (int i = 0; i < fs.paths.size(); ++i) {
            QCOMPARE(tally.of(fs.paths[i]), qint64(fs.data[i].size()));   // one read, whole
            const FilePass *p = nullptr;
            for (const FilePass &x : std::as_const(sink.passes))
                if (x.path == fs.paths[i]) p = &x;
            QVERIFY(p);
            QCOMPARE(p->kinds, Both);
            QCOMPARE(p->size, qint64(fs.data[i].size()));
            QVERIFY(!p->catchUp);
            QCOMPARE(p->mtimeMs, QFileInfo(fs.paths[i]).lastModified().toMSecsSinceEpoch());
            QCOMPARE(p->canonPath, QFileInfo(fs.paths[i]).canonicalFilePath());
            const qint64 pl = hash::btAutoPieceLength(p->size);
            QCOMPARE(p->pieceLength, pl);
            hash::MultiHasher ref(hash::MultiHasher::BtPieces | hash::MultiHasher::Sha1, pl);
            ref.update(fs.data[i]);
            ref.finish();
            QCOMPARE(p->pieces, ref.btPieces());
            QCOMPARE(p->hashes.sha1, ref.hashes().sha1);
            QCOMPARE(p->ed3kRoot, hash::Blake3::hash(fs.data[i]));
            QByteArray values;
            if (fs.data[i].size() > 256 * KiB)
                for (qint64 at = 0; at < fs.data[i].size(); at += 256 * KiB)
                    values += hash::Blake3::subtreeCv(QByteArrayView(fs.data[i]).sliced(at, qMin<qint64>(256 * KiB, fs.data[i].size() - at)),
                                                      quint64(at / 1024));
            QCOMPARE(p->blockValues, values);
        }
    }

    // The mutant of the row above: without the hand-over, every file is read a second time (by the catch-up here; by a
    // network's own reader before 6.18)
    void withoutThePushAFileIsReadTwice()
    {
        QTemporaryDir dir;
        Sink sink;
        Tally tally;
        Lib l(&dir, &sink, true);
        const Files fs = makeFiles(l.share);
        l.start();
        QVERIFY(l.settle(int(fs.paths.size())));
        QCOMPARE(sink.asks, int(fs.paths.size()));
        for (int i = 0; i < fs.paths.size(); ++i) QCOMPARE(tally.of(fs.paths[i]), 2 * qint64(fs.data[i].size()));
    }

    // Nobody wants more than the hashes: no pass, and nothing else computed
    void nobodyWantsMore()
    {
        QTemporaryDir dir;
        Sink sink;
        sink.wants = 0;
        Tally tally;
        Lib l(&dir, &sink);
        const Files fs = makeFiles(l.share);
        l.start();
        QVERIFY(l.settle(int(fs.paths.size())));
        QCOMPARE(sink.passes.size(), 0);
        QCOMPARE(sink.asks, 0);
        for (int i = 0; i < fs.paths.size(); ++i) QCOMPARE(tally.of(fs.paths[i]), qint64(fs.data[i].size()));
    }

    // A library hashed by 6.17 (hashes in the database, no tree, no torrent): read exactly once more per file by the
    // catch-up, for both networks in that one read; and never again at the next start
    void oldLibraryIsCaughtUpOnce()
    {
        QTemporaryDir dir;
        Sink sink;
        Tally tally;
        Files fs;
        {
            sink.wants = 0;   // "6.17": nothing beyond the hashes
            Lib l(&dir, &sink);
            fs = makeFiles(l.share);
            l.start();
            QVERIFY(l.settle(int(fs.paths.size())));
        }
        QCOMPARE(tally.total(), qint64(2684356 + 3 * 1024 * KiB + 7 + 256 * KiB + 1 + 256 * KiB + 1));
        tally.clear();
        sink.wants = Both;
        {
            Lib l(&dir, &sink);
            QTest::ignoreMessage(QtInfoMsg, QRegularExpression(QStringLiteral("catch-up read of shared files for torrents and ed3k trees: 5 files read once.*0 failed")));
            l.start();
            QVERIFY(l.settle(int(fs.paths.size())));
            QCOMPARE(sink.asks, int(fs.paths.size()));            // one ask per file, both kinds in it
            QCOMPARE(sink.answers, int(fs.paths.size()));
            QCOMPARE(sink.failed, 0);
            QCOMPARE(l.lib->onePass()->reads(), int(fs.paths.size()));
            for (int i = 0; i < fs.paths.size(); ++i) QCOMPARE(tally.of(fs.paths[i]), qint64(fs.data[i].size()));
            for (const SharedFile &f : l.lib->sharedFiles()) QCOMPARE(sink.have.value(Sink::keyOf(f.size, f.hashes)), Both);
        }
        tally.clear();
        sink.asks = 0;
        {
            Lib l(&dir, &sink);
            l.start();
            QVERIFY(l.settle(int(fs.paths.size())));
            QCOMPARE(sink.asks, 0);
            QCOMPARE(tally.total(), qint64(0));                   // never again
        }
    }

    // A network switched on later: one read of the files it concerns, with only what it lacks
    void featureSwitchedOnLater()
    {
        QTemporaryDir dir;
        Sink sink;
        sink.wants = FilePass::Ed3kValues;
        Tally tally;
        Lib l(&dir, &sink);
        const Files fs = makeFiles(l.share);
        l.start();
        QVERIFY(l.settle(int(fs.paths.size())));
        QCOMPARE(sink.asks, 0);
        tally.clear();
        sink.wants = Both;               // bt/seedLibrary switched on
        l.lib->rescan();
        QTest::qWait(100);
        QVERIFY(l.settle(int(fs.paths.size())));
        QCOMPARE(sink.asks, int(fs.paths.size()));
        for (int i = 0; i < fs.paths.size(); ++i) QCOMPARE(tally.of(fs.paths[i]), qint64(fs.data[i].size()));
        for (const FilePass &p : std::as_const(sink.passes))
            if (p.catchUp) QCOMPARE(p.kinds, Both);   // every kind wanted, in the one read (no I/O more)
        tally.clear();
        sink.asks = 0;
        l.lib->rescan();
        QTest::qWait(100);
        QVERIFY(l.settle(int(fs.paths.size())));
        QCOMPARE(sink.asks, 0);
        QCOMPARE(tally.total(), qint64(0));
    }

    // Two networks that ask for the same file one after the other: one read
    void twoAsksOneRead()
    {
        QTemporaryDir dir;
        Sink sink;
        sink.wants = 0;
        Tally tally;
        Lib l(&dir, &sink);
        const Files fs = makeFiles(l.share);
        l.start();
        QVERIFY(l.settle(int(fs.paths.size())));
        tally.clear();
        sink.wants = Both;
        SharedFile f;
        QVERIFY(l.lib->sharedFileAt(fs.paths[3], &f));
        QSignalSpy spy(l.lib.get(), &Library::filePassed);
        QVERIFY(l.lib->askFilePass(f, FilePass::BtPieces));
        QVERIFY(l.lib->askFilePass(f, FilePass::Ed3kValues));
        QVERIFY(QTest::qWaitFor([&] { return spy.size() == 1 && l.lib->onePass()->idle(); }, 30000));
        QTest::qWait(200);
        QCOMPARE(spy.size(), 1);
        const FilePass p = spy.at(0).at(0).value<FilePass>();
        QCOMPARE(p.kinds, Both);
        QCOMPARE(p.asked, 0);
        QCOMPARE(tally.of(fs.paths[3]), qint64(fs.data[3].size()));
    }

    // A file changed after the library read it (size and time looked at before and after, as today): the catch-up gives
    // nothing for it and says so (the network asks again with its next list); a file the library does not share: no
    void changedFileAndRefusals()
    {
        QTemporaryDir dir;
        Sink sink;
        sink.wants = 0;
        Tally tally;
        Lib l(&dir, &sink);
        const Files fs = makeFiles(l.share);
        l.start();
        QVERIFY(l.settle(int(fs.paths.size())));
        sink.wants = Both;
        SharedFile f;
        QVERIFY(l.lib->sharedFileAt(fs.paths[4], &f));
        QSignalSpy spy(l.lib.get(), &Library::filePassed);
        QVERIFY(l.lib->askFilePass(f, Both));
        {   // its time changes before the catch-up reads it (the scan has not seen it yet)
            QFile x(fs.paths[4]);
            QVERIFY(x.open(QIODevice::ReadWrite));
            QVERIFY(x.setFileTime(QDateTime::currentDateTime().addDays(-1), QFileDevice::FileModificationTime));
        }
        tally.clear();
        QVERIFY(QTest::qWaitFor([&] { return spy.size() == 1; }, 30000));
        const FilePass p = spy.at(0).at(0).value<FilePass>();
        QCOMPARE(p.kinds, 0);
        QCOMPARE(p.asked, Both);
        QVERIFY(p.pieces.isEmpty() && p.blockValues.isEmpty());
        QCOMPARE(tally.of(fs.paths[4]), qint64(0));
        // not a file of the library; a folder switched off for the asking network (deny bit)
        SharedFile other = f;
        other.path = QDir::cleanPath(dir.path()) + QStringLiteral("/elsewhere.bin");
        QVERIFY(!l.lib->askFilePass(other, Both));
        l.lib->setFolderNet({l.share}, Net::BitTorrent, false);
        QVERIFY(!l.lib->askFilePassFor(f, FilePass::BtPieces, FolderNets::bit(Net::BitTorrent)));
    }

    // The figure, not a check (MX_ONEPASS_BENCH=1): the CPU time of the library's pass over a generated file of 1 GiB
    // with nothing beyond the hashes (as 6.17) and with both kinds, and the time of the reads that 6.17 added for them
    // (a torrent's pieces, ed3k's tree: each a read of its own)
    void benchCpu()
    {
        if (qEnvironmentVariableIntValue("MX_ONEPASS_BENCH") != 1) QSKIP("MX_ONEPASS_BENCH=1 for the figures");
        const auto cpuMs = [] { return double(std::clock()) * 1000 / CLOCKS_PER_SEC; };   // the process's CPU (POSIX)
        QTemporaryDir dir;
        const QString path = QDir::cleanPath(dir.path()) + QStringLiteral("/Share/big.bin");
        QDir().mkpath(QFileInfo(path).absolutePath());
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly));
            QByteArray block = randomBytes(1 << 20, 7);
            for (int i = 0; i < 1024; ++i) {
                block[0] = char(i);
                QCOMPARE(f.write(block), qint64(block.size()));
            }
        }
        QFile(path).setFileTime(QDateTime::currentDateTime().addDays(-10), QFileDevice::FileModificationTime);
        for (const int wants : {0, Both, 0, Both}) {
            QTemporaryDir db;
            Sink sink;
            sink.wants = wants;
            SimpleSettings settings;
            settings.setValue(keys::library::WatchFolders, false);
            settings.setValue(keys::transfers::ShareCompleted, false);
            Database d;
            d.open(db.filePath(QStringLiteral("octomx.db")));
            Library lib(&settings, &d);
            lib.setPassWants([wants](const QString &) { return wants; });
            const double c0 = cpuMs();
            QElapsedTimer wall;
            wall.start();
            lib.addFolder(QFileInfo(path).absolutePath(), true);
            lib.start();
            QVERIFY(QTest::qWaitFor([&] { return lib.fileCount() == 1 && !lib.isScanning() && lib.sharedFiles().size() == 1; }, 600000));
            qInfo("library pass over 1 GiB, %s: %.0f ms CPU, %lld ms wall", wants ? "with pieces and ed3k values" : "hashes only (6.17)",
                  cpuMs() - c0, qint64(wall.elapsed()));
            lib.stop();
            d.close();
        }
        // what 6.17 spent on top: a read for the pieces (SHA-1 per piece) and a read for the tree (BLAKE3 per 256 KiB)
        for (const int k : {int(hash::MultiHasher::BtPieces), int(hash::MultiHasher::Ed3kBlocks)}) {
            const double c0 = cpuMs();
            QElapsedTimer wall;
            wall.start();
            hash::MultiHasher h(k, hash::btAutoPieceLength(1LL << 30));
            QVERIFY(hash::MultiHasher::hashFile(path, h));
            qInfo("6.17's extra read for %s: %.0f ms CPU, %lld ms wall", k == hash::MultiHasher::BtPieces ? "the torrent" : "the ed3k tree",
                  cpuMs() - c0, qint64(wall.elapsed()));
        }
    }
};

QTEST_GUILESS_MAIN(TestOnePass)
#include "tst_one_pass.moc"
