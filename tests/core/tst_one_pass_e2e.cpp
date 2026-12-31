// SPDX-License-Identifier: GPL-3.0-or-later
// [onepass-618] One read per shared file, end to end: the real library, the real BitTorrent plugin (library seeds on)
// and ed3k's real tree index, wired as the core wires them (core/real_core.cpp). Every block a background reader reads
// is counted (mx/background.h). With ed3k on and library seeding on, a new file is read exactly ONCE; a library hashed
// by 6.17 (hashes, no tree, no torrent) is read exactly once more by the catch-up and never again; the torrents are the
// same torrents (info-hashes) as those made by reading. The "6.17" world: no pass wanted, no ask taken (each network's
// own reader), for the figure of the bytes read before and after.
#include <QtTest/QtTest>

#include "bt_test_util.h"
#include "core/database.h"
#include "core/library.h"
#include "core/net_library.h"
#include "core/one_pass.h"
#include "bt_plugin_impl.h"
#include "ed3k_share.h"
#include "mx/background.h"
#include "mx/file_pass.h"
#include "mx/settings_keys.h"
#include "mx/simple_settings.h"

#include <QtCore/QMutex>
#include <QtCore/QSemaphore>
#include <QtCore/QTimer>
#include <QtCore/QTemporaryDir>

#include <atomic>
#include <thread>

#if defined(Q_OS_LINUX)
#include <fcntl.h>
#include <unistd.h>
#endif

using namespace mx;

namespace {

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

// [onepassrev-618] bytes this process made the storage read (/proc/self/io read_bytes: also libtorrent's reads, mapped
// or not, which the tally of background::Reader does not see); -1: not known here
qint64 diskReadBytes()
{
    QFile f(QStringLiteral("/proc/self/io"));
    if (!f.open(QIODevice::ReadOnly)) return -1;
    for (const QByteArray &l : f.readAll().split('\n'))
        if (l.startsWith("read_bytes: ")) return l.mid(12).trimmed().toLongLong();
    return -1;
}

// [onepassrev-618] the file's pages out of the page cache, so a read of it later reaches the storage (counted above)
void dropCache(const QString &path)
{
#if defined(Q_OS_LINUX)
    QFile f(path);
    if (f.open(QIODevice::ReadOnly)) {
        ::fdatasync(f.handle());
        ::posix_fadvise(f.handle(), 0, 0, POSIX_FADV_DONTNEED);
    }
#else
    Q_UNUSED(path)
#endif
}

// a network's view of the library as 6.17 had it: nothing is asked of the library, the network reads itself
class OldView : public NetLibrary {
public:
    using NetLibrary::NetLibrary;
    bool askFilePass(const SharedFile &, int) override { return false; }
};

// [onereader-618] a network's view that reads the files with `own` in their path itself (the library's answer "no", as
// 6.17) and asks the library for the others
class SomeOwnView : public NetLibrary {
public:
    SomeOwnView(Library *lib, Net net, QString own) : NetLibrary(lib, net), m_own(std::move(own)) {}
    bool askFilePass(const SharedFile &f, int kinds) override
    {
        return f.path.contains(m_own) ? false : NetLibrary::askFilePass(f, kinds);
    }
private:
    QString m_own;
};

void writeFile(const QString &path, qint64 size, quint32 seed)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QRandomGenerator g(seed);
    QByteArray b(size, Qt::Uninitialized);
    for (qint64 i = 0; i < size; ++i) b[i] = char(g.generate() & 0xff);
    QCOMPARE(f.write(b), size);
    f.flush();
    QVERIFY(f.setFileTime(QDateTime::currentDateTime().addDays(-10), QFileDevice::FileModificationTime));
}

// The library and its two networks in one profile (dir): `onePass` as 6.18, else as 6.17; `plugins` false: the library
// alone (a library hashed while neither network was on)
struct World {
    QString root, share;
    SimpleSettings settings;
    Database db;
    std::unique_ptr<Library> lib;
    std::unique_ptr<NetLibrary> btView, edView;
    std::unique_ptr<bttest::Node> bt;
    std::unique_ptr<ed3k::ShareIndex> index;
    FilePassSink *btSink = nullptr;
    int listCostMs = 0;   // [onepassrev-618] what a list costs the main thread (a big library, many networks): the
                          // library pushes its list again after 100 times that (Library::pushIntervalMs)

    // someOwn: BitTorrent reads the files named "bt-own" itself, ed3k those named "ed-own" (SomeOwnView)
    World(const QString &dir, bool onePass, bool plugins = true, bool someOwn = false)
        : root(dir), share(dir + QStringLiteral("/Share"))
    {
        QDir().mkpath(share);
        settings.setValue(keys::library::WatchFolders, false);
        settings.setValue(keys::transfers::ShareCompleted, false);
        db.open(dir + QStringLiteral("/octomx.db"));
        lib = std::make_unique<Library>(&settings, &db);
        if (!plugins) return;
        if (onePass && someOwn) {
            btView = std::make_unique<SomeOwnView>(lib.get(), Net::BitTorrent, QStringLiteral("/bt-own"));
            edView = std::make_unique<SomeOwnView>(lib.get(), Net::Ed3k, QStringLiteral("/ed-own"));
        } else if (onePass) {
            btView = std::make_unique<NetLibrary>(lib.get(), Net::BitTorrent);
            edView = std::make_unique<NetLibrary>(lib.get(), Net::Ed3k);
        } else {
            btView = std::make_unique<OldView>(lib.get(), Net::BitTorrent);
            edView = std::make_unique<OldView>(lib.get(), Net::Ed3k);
        }
        bt = std::make_unique<bttest::Node>(dir + QStringLiteral("/profile"));
        bt->library = btView.get();
        bt->create();
        bt->settings.setValue(QString(keys::bt::SeedLibrary), true);
        btSink = dynamic_cast<FilePassSink *>(bt->plugin.get());
        index = std::make_unique<ed3k::ShareIndex>(edView.get(), dir + QStringLiteral("/profile/ed3k"));
        if (onePass) {   // as core/real_core.cpp
            lib->setPassWants([this](const QString &) { return (btSink ? btSink->filePassWants() : 0) | FilePass::Ed3kValues; });
            QObject::connect(lib.get(), &Library::filePassed, lib.get(), [this](const FilePass &p) {
                if (btSink) {
                    FilePass mine = p;
                    mine.kinds &= btSink->filePassWants();
                    if (mine.kinds || mine.asked) btSink->takeFilePass(mine);
                }
                FilePass mine = p;
                mine.kinds &= FilePass::Ed3kValues;
                if (mine.kinds || mine.asked) index->takePass(mine);
            });
        }
        QObject::connect(lib.get(), &Library::sharedFilesUpdated, lib.get(), [this](const QList<SharedFile> &files) {
            if (listCostMs) QThread::msleep(ulong(listCostMs));
            if (btSink) btSink->takeListNumber(lib->listsMade());   // as NetworkManager (RealCore) does
            bt->plugin->setSharedFiles(files);
            index->setFiles(files);
        });
    }
    ~World()
    {
        if (lib) lib->stop();
        index.reset();
        bt.reset();
        lib.reset();
        db.close();
    }
    bool start()
    {
        if (bt && !bt->start()) return false;
        lib->addFolder(share, true);
        lib->start();
        return true;
    }
    // everything read, listed, seeded and every tree made
    bool settle(int files, int timeoutMs = 120000)
    {
        const auto done = [&] {
            if (lib->fileCount() != files || lib->isScanning() || lib->sharedFiles().size() != files || !lib->onePass()->idle())
                return false;
            if (!bt) return true;
            // a seed restored at a start says nothing (seedReady): the torrents the plugin has
            return (bt->seeded.size() == files || bt->be->torrents().size() == files) && index->waiting() == 0
                && index->files().size() == files;
        };
        return QTest::qWaitFor(done, timeoutMs) && (QTest::qWait(2600), done());
    }
    QHash<QString, QString> ids() const   // file name -> info-hash of its library seed
    {
        QHash<QString, QString> out;
        for (auto it = bt->seeded.cbegin(); it != bt->seeded.cend(); ++it) out.insert(QFileInfo(it.key()).fileName(), it.value());
        return out;
    }
};

QList<qint64> sizesOf(int n)
{
    QList<qint64> s{1, 256 * 1024, 256 * 1024 + 1, 3 * 1024 * 1024 + 7};
    QRandomGenerator g(4242);
    while (s.size() < n) s << 16 * 1024 + qint64(g.bounded(2 * 1024 * 1024));
    return s.mid(0, n);
}

qint64 makeShare(const QString &share, int n)
{
    qint64 total = 0;
    const QList<qint64> sizes = sizesOf(n);
    for (int i = 0; i < n; ++i) {
        writeFile(share + QStringLiteral("/file%1.bin").arg(i, 3, 10, QLatin1Char('0')), sizes[i], quint32(7000 + i));
        total += sizes[i];
    }
    return total;
}

} // namespace

class TestOnePassE2e : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        qputenv("MX_GATE_PRESSURE", "0");
        qputenv("MX_TEST_MINUTE_MS", "1000");   // [hashkeep-618] a file whose time changed is read when still for 2 s
    }

    // With ed3k on and library seeding on, a new file is read exactly once: the torrent and the tree come from that read
    void newFilesAreReadOnce()
    {
        QTemporaryDir dir;
        Tally tally;
        World w(QDir::cleanPath(dir.path()), true);
        const int n = 6;
        makeShare(w.share, n);
        const int disk0 = ed3k::ShareIndex::s_diskReads.load();
        QVERIFY(w.start());
        QVERIFY(w.settle(n));
        for (const SharedFile &f : w.lib->sharedFiles()) QCOMPARE(tally.of(f.path), f.size);   // (a second read: 2 x size)
        QCOMPARE(w.lib->onePass()->askCount(), 0);
        QCOMPARE(w.lib->onePass()->reads(), 0);
        QCOMPARE(ed3k::ShareIndex::s_diskReads.load(), disk0);   // ed3k's own reader read nothing
    }

    // A library hashed by 6.17 (hashes, no tree, no torrent): exactly one read more per file, by the catch-up for both
    // networks, and never again (also not at the next start)
    void oldLibraryIsCaughtUpOnceAndNeverAgain()
    {
        QTemporaryDir dir;
        const QString d = QDir::cleanPath(dir.path());
        Tally tally;
        const int n = 8;
        qint64 total = 0;
        {
            World w(d, true, false);
            total = makeShare(w.share, n);
            QVERIFY(w.start());
            QVERIFY(w.settle(n));
        }
        QCOMPARE(tally.total(), total);
        tally.clear();
        {
            World w(d, true);
            QVERIFY(w.start());
            QVERIFY(w.settle(n));
            QCOMPARE(w.lib->onePass()->reads(), n);
            for (const SharedFile &f : w.lib->sharedFiles()) QCOMPARE(tally.of(f.path), f.size);
        }
        tally.clear();
        {
            World w(d, true);
            QVERIFY(w.start());
            QVERIFY(w.settle(n));
            QCOMPARE(w.lib->onePass()->askCount(), 0);
            QCOMPARE(tally.total(), qint64(0));
            QCOMPARE(w.bt->be->torrents().size(), n);
        }
    }

    // Library seeding switched on later: the files are read once more (the trees are there: only the pieces are
    // wanted by a network that lacks them), and never again
    void seedingSwitchedOnLater()
    {
        QTemporaryDir dir;
        Tally tally;
        World w(QDir::cleanPath(dir.path()), true);
        w.bt->settings.setValue(QString(keys::bt::SeedLibrary), false);
        const int n = 6;
        const qint64 total = makeShare(w.share, n);
        QVERIFY(w.start());
        QVERIFY(QTest::qWaitFor([&] {
            return w.lib->sharedFiles().size() == n && !w.lib->isScanning() && w.index->waiting() == 0 && w.index->files().size() == n;
        }, 60000));
        QTest::qWait(2600);
        QCOMPARE(tally.total(), total);       // the library's read gave the trees
        QCOMPARE(w.bt->seeded.size(), 0);
        tally.clear();
        w.bt->settings.setValue(QString(keys::bt::SeedLibrary), true);
        QVERIFY(w.settle(n));
        QCOMPARE(w.lib->onePass()->reads(), n);
        for (const SharedFile &f : w.lib->sharedFiles()) QCOMPARE(tally.of(f.path), f.size);
        tally.clear();
        w.lib->rescan();
        QTest::qWait(3000);
        QVERIFY(w.settle(n));
        QCOMPARE(tally.total(), qint64(0));
    }

    // [hashkeep-618] A file whose time changed (no system explains it) is hidden and read again by the library. Back with
    // the SAME hashes: BitTorrent keeps its torrent (the same info-hash) and ed3k its tree, nothing read for them (the
    // content key, size + SHA-1, is the same as BitTorrent's "back changed" rule). Back with OTHER hashes (same size, other
    // bytes): its old torrent ends, and that one read of the library makes the new torrent and the new tree
    void timeChangedReadAgainOnce()
    {
        QTemporaryDir dir;
        const QString d = QDir::cleanPath(dir.path());
        Tally tally;
        World w(d, true);
        w.settings.setValue(keys::library::HashThreads, 1);
        const int n = 6;
        makeShare(w.share, n);
        QVERIFY(w.start());
        QVERIFY(w.settle(n));
        const QHash<QString, QString> ids0 = w.ids();
        QCOMPARE(ids0.size(), n);
        const int disk0 = ed3k::ShareIndex::s_diskReads.load();
        // same bytes, a new time (an hour and 7 s: no system did that)
        const QString same = w.share + QStringLiteral("/file003.bin"), other = w.share + QStringLiteral("/file001.bin");
        const qint64 sameSize = QFileInfo(same).size(), otherSize = QFileInfo(other).size();
        {
            QFile f(same);
            QVERIFY(f.open(QIODevice::ReadWrite));
            QVERIFY(f.setFileTime(QFileInfo(same).lastModified().addSecs(3607), QFileDevice::FileModificationTime));
        }
        // other bytes of the same size, a new time
        const QDateTime otherWas = QFileInfo(other).lastModified();
        writeFile(other, otherSize, 99001);
        {
            QFile f(other);
            QVERIFY(f.open(QIODevice::ReadWrite));
            QVERIFY(f.setFileTime(otherWas.addSecs(3607), QFileDevice::FileModificationTime));
        }
        QTest::qWait(2500);   // still for "two minutes"
        tally.clear();
        // never a pass handed for a file while it is hidden: count the passes and look whether their file is offered
        int passesWhileHidden = 0;
        QObject::connect(w.lib.get(), &Library::filePassed, w.lib.get(), [&](const FilePass &p) {
            SharedFile f;
            if (!p.path.isEmpty() && w.lib->offlineFiles().contains(p.path) && !(w.lib->sharedFileAt(p.path, &f) && f.hashed))
                ++passesWhileHidden;
        });
        w.lib->rescan();
        QVERIFY(QTest::qWaitFor([&] { return tally.of(same) >= sameSize && tally.of(other) >= otherSize; }, 60000));
        QVERIFY(w.settle(n));
        const QHash<QString, QString> ids1 = w.ids();
        qInfo("read again: %lld bytes (the two files %lld), catch-up reads %d, ed3k's own disk reads %d",
              tally.total(), sameSize + otherSize, w.lib->onePass()->reads(), ed3k::ShareIndex::s_diskReads.load() - disk0);
        QCOMPARE(tally.of(same), sameSize);     // the library's read only
        QCOMPARE(tally.of(other), otherSize);   // the library's read only: it made the new torrent and the new tree
        QCOMPARE(tally.total(), sameSize + otherSize);
        QCOMPARE(w.lib->onePass()->reads(), 0);
        QCOMPARE(ed3k::ShareIndex::s_diskReads.load(), disk0);
        QCOMPARE(passesWhileHidden, 0);
        QCOMPARE(ids1.value(QStringLiteral("file003.bin")), ids0.value(QStringLiteral("file003.bin")));   // the same torrent
        QVERIFY(ids1.value(QStringLiteral("file001.bin")) != ids0.value(QStringLiteral("file001.bin")));   // a new one
        QVERIFY(!ids1.value(QStringLiteral("file001.bin")).isEmpty());
        QCOMPARE(w.bt->be->torrents().size(), n);   // the old one of file001 ended
        for (const QString &name : ids0.keys())
            if (name != QLatin1String("file001.bin")) QCOMPARE(ids1.value(name), ids0.value(name));
        QCOMPARE(w.index->files().size(), n);
    }

    // [onereader-618] The catch-up under ONE reader (library/hashThreads 1, HashGate::setReaders): never two files of the
    // share open at once, every file read once, every place given back
    void catchUpUnderOneReader()
    {
        QTemporaryDir dir;
        const QString d = QDir::cleanPath(dir.path());
        const int n = 8;
        {
            World w(d, true, false);
            makeShare(w.share, n);
            QVERIFY(w.start());
            QVERIFY(w.settle(n));
        }
        Tally tally;
        World w(d, true);
        w.settings.setValue(keys::library::HashThreads, 1);
        const QString root = QFileInfo(w.share).absoluteFilePath();
        int most = 0, samples = 0;
        QTimer look;
        QObject::connect(&look, &QTimer::timeout, w.lib.get(), [&] {
            most = qMax(most, background::openUnder(root));
            ++samples;
        });
        look.start(1);
        QVERIFY(w.start());
        QVERIFY(w.settle(n));
        look.stop();
        qInfo("catch-up of %d files under one reader: at most %d open at once (%d samples)", n, most, samples);
        QCOMPARE(w.lib->onePass()->reads(), n);
        QVERIFY(most <= 1);
        for (const SharedFile &f : w.lib->sharedFiles()) QCOMPARE(tally.of(f.path), f.size);
        QCOMPARE(w.lib->hashGate()->readersNow(), 0);
    }

    // [onereader-618] ONE background reader by default (library/hashThreads 1): the library's own pass (new files), the
    // catch-up (files of 6.17 for both networks), BitTorrent's own reader (files it reads itself) and ed3k's own reader
    // (the same) all have files to read at the same start: never two files of the share open at once (looked at all the
    // time by a thread), and every reader's place given back at the end
    void allFourReadersOneAtATime()
    {
        QTemporaryDir dir;
        const QString d = QDir::cleanPath(dir.path());
        QStringList old, btOwn, edOwn, fresh;
        {
            World w(d, true, false);   // 6.17: hashed, no torrent, no tree
            for (int i = 0; i < 3; ++i) {
                old << w.share + QStringLiteral("/old-%1.bin").arg(i);
                btOwn << w.share + QStringLiteral("/bt-own-%1.bin").arg(i);
                edOwn << w.share + QStringLiteral("/ed-own-%1.bin").arg(i);
            }
            int seed = 800;
            for (const QStringList *l : {&old, &btOwn, &edOwn})
                for (const QString &p : *l) {
                    writeFile(p, 900 * 1024 + seed, quint32(seed));
                    ++seed;
                }
            QVERIFY(w.start());
            QVERIFY(w.settle(9));
        }
        Tally tally;
        World w(d, true, true, true);
        w.settings.setValue(keys::library::HashThreads, 1);
        w.settings.setValue(keys::library::HashLimit, 8);   // r3: 8 MB/s, every file open a while: two at once are seen
        for (int i = 0; i < 3; ++i) {   // new: read by the library's own pass
            fresh << w.share + QStringLiteral("/new-%1.bin").arg(i);
            writeFile(fresh.last(), 1100 * 1024 + i, quint32(900 + i));
        }
        const int disk0 = ed3k::ShareIndex::s_diskReads.load();
        const QString root = QFileInfo(w.share).absoluteFilePath();
        std::atomic<bool> stop{false};
        std::atomic<int> most{0}, samples{0};
        std::thread looker([&] {
            while (!stop) {
                const int now = background::openUnder(root);
                int m = most.load();
                while (now > m && !most.compare_exchange_weak(m, now)) {}
                ++samples;
            }
        });
        QVERIFY(w.start());
        const bool settled = w.settle(12, 240000);
        stop = true;
        looker.join();
        const auto sum = [&](const QStringList &l) { qint64 t = 0; for (const QString &p : l) t += tally.of(p); return t; };
        const auto sizes = [](const QStringList &l) { qint64 t = 0; for (const QString &p : l) t += QFileInfo(p).size(); return t; };
        qInfo("one reader: at most %d files open at once (%d samples); catch-up reads %d, ed3k's own disk reads %d; read: new "
              "%lld of %lld, old %lld of %lld, bt-own %lld of %lld, ed-own %lld of %lld", most.load(), samples.load(),
              w.lib->onePass()->reads(), ed3k::ShareIndex::s_diskReads.load() - disk0, sum(fresh), sizes(fresh), sum(old),
              sizes(old), sum(btOwn), sizes(btOwn), sum(edOwn), sizes(edOwn));
        QVERIFY(settled);
        QCOMPARE(most.load(), 1);
        // all four were there: the library's pass read the new files once (its pass made their torrents and trees), the
        // catch-up read every 6.17 file once, BitTorrent read its own files once more and ed3k its own
        QCOMPARE(sum(fresh), sizes(fresh));
        QCOMPARE(sum(old), sizes(old));
        QCOMPARE(sum(btOwn), 2 * sizes(btOwn));   // the catch-up for ed3k, BitTorrent's own reader
        QCOMPARE(sum(edOwn), 2 * sizes(edOwn));   // the catch-up for BitTorrent, ed3k's own reader
        QVERIFY(ed3k::ShareIndex::s_diskReads.load() - disk0 >= edOwn.size());
        QCOMPARE(w.lib->onePass()->reads(), old.size() + btOwn.size() + edOwn.size());
        QCOMPARE(w.lib->hashGate()->readersNow(), 0);
    }

    // [i77c-618] A network that asks before the hash cache is taken in (the start): the ask waits for the cache and is
    // served by the catch-up, never answered "not shared"
    void askBeforeTheCacheWaits()
    {
        QTemporaryDir dir;
        const QString d = QDir::cleanPath(dir.path());
        const int n = 4;
        SharedFile early;
        {
            World w(d, true, false);
            makeShare(w.share, n);
            QVERIFY(w.start());
            QVERIFY(w.settle(n));
            early = w.lib->sharedFiles().first();
        }
        Tally tally;
        World w(d, true);
        QList<FilePass> passes;
        QObject::connect(w.lib.get(), &Library::filePassed, w.lib.get(), [&](const FilePass &p) {
            if (p.path == early.path) passes << p;
        });
        QVERIFY(w.start());
        QVERIFY(!w.lib->cacheLoaded());   // (taken in with a turn of the event loop)
        QVERIFY(w.edView->askFilePass(early, FilePass::Ed3kValues));
        QVERIFY(w.settle(n));
        QVERIFY(!passes.isEmpty());
        QVERIFY(passes.first().kinds & FilePass::Ed3kValues);
        QCOMPARE(passes.first().ed3kRoot.size(), 32);
        for (const SharedFile &f : w.lib->sharedFiles()) QCOMPARE(tally.of(f.path), f.size);
        QCOMPARE(w.lib->onePass()->reads(), n);
    }

    // [onepass-618] r3 (review 2, MEDIUM): the user removes a shared folder while the library reads a file of it (the entry
    // stays until the scan ends): the read's hashes and pieces go to no network: no torrent made (none kept waiting either),
    // no ed3k tree; the other files as always
    void folderRemovedWhileItsFileIsRead()
    {
        QTemporaryDir dir;
        const QString d = QDir::cleanPath(dir.path());
        const int n = 3;
        World w(d, true);
        makeShare(w.share, n);
        const QString gone = d + QStringLiteral("/gone");
        const QString x = gone + QStringLiteral("/removed while read.bin");
        writeFile(x, 3 * 1024 * 1024 + 7, 7701);   // (xSize)
        const qint64 xSize = 3 * 1024 * 1024 + 7;
        QSemaphore atX, goOn;
        std::atomic<bool> held{false};
        std::atomic<qint64> xRead{0};
        background::setReadTally([&](const QString &path, qint64, qint64 got) {
            if (QDir::cleanPath(path) != x) return;
            if (!held.exchange(true)) {
                atX.release();
                goOn.tryAcquire(1, 20000);
            }
            xRead += got;
        });
        const auto untally = qScopeGuard([] { background::setReadTally({}); });
        int xWithKinds = 0;
        QObject::connect(w.lib.get(), &Library::filePassed, w.lib.get(), [&](const FilePass &p) {
            if (QDir::cleanPath(p.path) == x && p.kinds) ++xWithKinds;
        });
        QVERIFY(w.start());
        w.lib->addFolder(gone, true);
        QVERIFY2(QTest::qWaitFor([&] { return atX.tryAcquire(); }, 60000), "the library did not read the file");
        // the read ends and its result waits for this thread; the folder is removed before that result is taken (the scan
        // that drops the entry ends after it): the race the review found, made sure
        goOn.release();
        QElapsedTimer t;
        t.start();
        while (xRead.load() < xSize && t.elapsed() < 30000) QThread::msleep(5);
        QThread::msleep(500);
        QCOMPARE(xRead.load(), xSize);
        w.lib->removeFolder(gone);
        QVERIFY(w.settle(n));
        QTest::qWait(1000);
        const QString cx = QFileInfo(x).canonicalFilePath();
        qInfo("folder removed during the read: passes with values for it %d, torrents %lld, waiting %d", xWithKinds,
              qint64(w.bt->be->torrents().size()), static_cast<bt::BtPlugin *>(w.bt->plugin.get())->pushedKeptForTests());
        QCOMPARE(xWithKinds, 0);
        QVERIFY(!w.bt->seeded.contains(cx) && !w.bt->seeded.contains(x));
        QCOMPARE(int(w.bt->be->torrents().size()), n);
        QCOMPARE(static_cast<bt::BtPlugin *>(w.bt->plugin.get())->pushedKeptForTests(), 0);
        QCOMPARE(int(w.index->files().size()), n);
        for (const SharedFile &f : w.lib->sharedFiles()) QVERIFY(f.path != x);
    }

    // [onepass-618] r3: an ask held for the cache (the start) for a file renamed in OctoMX during the load (takeCache's
    // replay moves its entry): answered for the old path as not done, nothing read or offered with it there; the file is
    // read once under its new name (the networks ask for it from the list)
    void askBeforeTheCacheForAFileRenamedMeanwhile()
    {
        QTemporaryDir dir;
        const QString d = QDir::cleanPath(dir.path());
        const int n = 3;
        SharedFile early;
        {
            World w(d, true, false);
            makeShare(w.share, n);
            QVERIFY(w.start());
            QVERIFY(w.settle(n));
            for (const SharedFile &f : w.lib->sharedFiles())
                if (f.size > 1) early = f;
        }
        QVERIFY(!early.path.isEmpty());
        const QString renamed = QFileInfo(early.path).absolutePath() + QStringLiteral("/renamed in octomx.bin");
        QVERIFY(QFile::rename(early.path, renamed));
        Tally tally;
        World w(d, true);
        int oldWithKinds = 0, oldAnswered = 0, newWithKinds = 0;
        QObject::connect(w.lib.get(), &Library::filePassed, w.lib.get(), [&](const FilePass &p) {
            if (p.path == early.path) {
                ++oldAnswered;
                if (p.kinds) ++oldWithKinds;
            } else if (p.path == renamed && p.kinds) {
                ++newWithKinds;
            }
        });
        QVERIFY(w.start());
        QVERIFY(!w.lib->cacheLoaded());
        w.lib->renamePaths(early.path, renamed);   // OctoMX renamed it (the disk first) during the load
        QVERIFY(w.edView->askFilePass(early, FilePass::Ed3kValues));
        QVERIFY(w.settle(n));
        qInfo("renamed during the load: old path answered %d times (%d with values), new path %d passes, read %lld of %lld "
              "there, catch-up reads %d", oldAnswered, oldWithKinds, newWithKinds, tally.of(renamed), early.size,
              w.lib->onePass()->reads());
        QCOMPARE(oldWithKinds, 0);
        QCOMPARE(tally.of(early.path), qint64(0));
        QCOMPARE(tally.of(renamed), early.size);
        QVERIFY(newWithKinds >= 1);
        QCOMPARE(w.lib->onePass()->reads(), n);
        bool listedNew = false;
        for (const SharedFile &f : w.lib->sharedFiles()) {
            QVERIFY(f.path != early.path);
            listedNew = listedNew || f.path == renamed;
        }
        QVERIFY(listedNew);
    }

    // The figure: the bytes read for a library of 200 files with both networks on, as 6.17 and as 6.18; and the
    // torrents are the same torrents
    void twoHundredFilesBeforeAndAfter()
    {
        const int n = 200;
        QHash<QString, QString> idsBefore, idsAfter;
        qint64 total = 0, before = 0, after = 0;
        {
            QTemporaryDir dir;
            Tally tally;
            World w(QDir::cleanPath(dir.path()), false);
            total = makeShare(w.share, n);
            QVERIFY(w.start());
            QVERIFY(w.settle(n, 600000));
            before = tally.total();
            idsBefore = w.ids();
        }
        {
            QTemporaryDir dir;
            Tally tally;
            World w(QDir::cleanPath(dir.path()), true);
            makeShare(w.share, n);
            QVERIFY(w.start());
            QVERIFY(w.settle(n, 600000));
            after = tally.total();
            idsAfter = w.ids();
        }
        qInfo("200 shared files, %lld bytes, ed3k and library seeds on: read %lld bytes as 6.17 (%.2f times), %lld bytes as "
              "6.18 (%.2f times)", total, before, double(before) / double(total), after, double(after) / double(total));
        QCOMPARE(before, 3 * total);
        QCOMPARE(after, total);
        QCOMPARE(idsAfter.size(), n);
        QCOMPARE(idsAfter, idsBefore);   // byte for byte the same info-hashes: existing seeds are not made again
    }

    // ---- [onepassrev-618] review rows

    // A restart with nothing changed reads nothing: a few hundred files, library seeds and ed3k on, started three times
    // (the first start reads each file once; the two restarts read 0 bytes, ask nothing, keep every torrent and tree)
    void reviewRestartReadsNothing()
    {
        QTemporaryDir dir;
        const QString d = QDir::cleanPath(dir.path());
        Tally tally;
        const int n = 300;
        qint64 total = 0;
        QStringList ids0;
        {
            World w(d, true);
            for (int i = 0; i < n; ++i) {
                const qint64 size = 1 + qint64((i * 7919) % (400 * 1024));
                writeFile(w.share + QStringLiteral("/Sample Show %1.bin").arg(i, 3, 10, QLatin1Char('0')), size, quint32(9000 + i));
                total += size;
            }
            QVERIFY(w.start());
            QVERIFY(w.settle(n, 600000));
            ids0 = w.bt->be->torrents();
            ids0.sort();
            QCOMPARE(ids0.size(), n);
        }
        QCOMPARE(tally.total(), total);
        bool storageCounted = false;   // the storage's count works here: a file out of the cache, read, is counted
        {
            const QString probe = d + QStringLiteral("/probe.bin");
            writeFile(probe, 4 * 1024 * 1024, 1);
            dropCache(probe);
            const qint64 r0 = diskReadBytes();
            QFile f(probe);
            QVERIFY(f.open(QIODevice::ReadOnly));
            const qint64 got = f.readAll().size();
            storageCounted = r0 >= 0 && diskReadBytes() - r0 >= got / 2;
            qInfo("the storage's count of this process: %s", storageCounted ? "works" : "does not count here (not checked)");
            f.close();
            QFile::remove(probe);
        }
        for (int round = 0; round < 2; ++round) {
            tally.clear();
            for (const QFileInfo &fi : QDir(d + QStringLiteral("/Share")).entryInfoList(QDir::Files)) dropCache(fi.filePath());
            const qint64 disk0 = diskReadBytes();
            World w(d, true);
            QVERIFY(w.start());
            QVERIFY(w.settle(n, 600000));
            QTest::qWait(3000);
            const qint64 disk = disk0 < 0 ? -1 : diskReadBytes() - disk0;
            qInfo("restart %d: %lld bytes read from the storage by the whole process (the shared files: %lld bytes)", round + 1,
                  disk, total);
            if (storageCounted) QVERIFY2(disk < total / 4, "the shared files were read again outside background::Reader");
            QStringList ids = w.bt->be->torrents();
            ids.sort();
            QCOMPARE(ids, ids0);
            QCOMPARE(w.lib->onePass()->reads(), 0);
            QCOMPARE(w.lib->onePass()->askCount(), 0);
            QCOMPARE(tally.total(), qint64(0));
        }
    }

    // A profile of 6.17 with its library seeds (made by reading) and its ed3k trees, started as 6.18: nothing read (no
    // catch-up: the torrents and trees are there), the same info-hashes (no second torrent of a file), each seed gets its
    // content key from the list (no read), and the next start reads nothing either
    void reviewSixSeventeenSeedsKeptWithoutARead()
    {
        QTemporaryDir dir;
        const QString d = QDir::cleanPath(dir.path());
        Tally tally;
        const int n = 40;
        QStringList ids0;
        {
            World w(d, false);
            makeShare(w.share, n);
            QVERIFY(w.start());
            QVERIFY(w.settle(n, 300000));
            ids0 = w.bt->be->torrents();
            ids0.sort();
            QCOMPARE(ids0.size(), n);
        }
        for (int round = 0; round < 2; ++round) {
            tally.clear();
            World w(d, true);
            QVERIFY(w.start());
            QVERIFY(w.settle(n, 300000));
            QTest::qWait(3000);
            QStringList ids = w.bt->be->torrents();
            ids.sort();
            QCOMPARE(ids, ids0);
            auto *bt = static_cast<bt::BtPlugin *>(w.bt->plugin.get());
            int keyed = 0;
            for (const QString &id : std::as_const(ids)) keyed += bt->seedKeyForTests(id).isEmpty() ? 0 : 1;
            QCOMPARE(keyed, n);
            QCOMPARE(w.lib->onePass()->reads(), 0);
            QCOMPARE(tally.total(), qint64(0));
        }
    }

    // A first pass over many small files: the library hands each pass over as soon as the file is read, but BitTorrent
    // takes a pass for a file only once a list names it; until then it keeps at most 512 (bt_file_pass.cpp
    // keepPushed). More files read between two lists (the list comes every 2 s at the soonest, up to every 300 s for a big
    // library) than that: the passes kept longest are dropped, and those files are read AGAIN by the catch-up when the
    // list names them (askLibrary)
    // The catch-up paused by the user (Pause Hashing) in the middle, then let go: nothing read while paused, and every file
    // read exactly once all the same (the read goes on from where it stood). Then a quit in the middle of the catch-up:
    // the next start reads only what was not done (at most the one file cut short is read again)
    void reviewCatchUpPausedAndQuit()
    {
        QTemporaryDir dir;
        const QString d = QDir::cleanPath(dir.path());
        Tally tally;
        const int n = 8;
        {
            World w(d, true, false);
            for (int i = 0; i < n; ++i)
                writeFile(w.share + QStringLiteral("/Sample Show %1.bin").arg(i), 5 * 1024 * 1024 + i, quint32(500 + i));
            QVERIFY(w.start());
            QVERIFY(w.settle(n));
        }
        // paused and let go
        {
            tally.clear();
            World w(d, true);
            w.settings.setValue(keys::library::HashLimit, 8);   // 8 MB/s: a file takes a while
            QVERIFY(w.start());
            QVERIFY(QTest::qWaitFor([&] { return w.lib->onePass()->reads() >= 2; }, 120000));
            w.settings.setValue(keys::library::HashPaused, true);
            QTest::qWait(1500);
            const qint64 at = tally.total();
            QTest::qWait(3000);
            QCOMPARE(tally.total(), at);   // nothing read while paused
            w.settings.setValue(keys::library::HashPaused, false);
            w.settings.setValue(keys::library::HashLimit, 0);
            QVERIFY(w.settle(n));
            QCOMPARE(w.lib->onePass()->reads(), n);
            for (const SharedFile &f : w.lib->sharedFiles()) QCOMPARE(tally.of(f.path), f.size);
        }
        // a fresh profile of 6.17 again, then a quit in the middle of the catch-up
        QDir(d + QStringLiteral("/profile")).removeRecursively();
        tally.clear();
        QSet<QString> doneFirst;
        {
            World w(d, true);
            w.settings.setValue(keys::library::HashLimit, 8);
            QVERIFY(w.start());
            QVERIFY(QTest::qWaitFor([&] { return w.lib->onePass()->reads() >= 4; }, 120000));
            for (auto it = w.bt->seeded.cbegin(); it != w.bt->seeded.cend(); ++it) doneFirst << QFileInfo(it.key()).fileName();
        }   // the program ends here
        QVERIFY(!doneFirst.isEmpty());
        {
            World w(d, true);
            QVERIFY(w.start());
            QVERIFY(w.settle(n));
            int over = 0;
            for (const SharedFile &f : w.lib->sharedFiles()) {
                const qint64 t = tally.of(f.path);
                if (doneFirst.contains(QFileInfo(f.path).fileName()))
                    QVERIFY2(t == f.size, qPrintable(QStringLiteral("%1 read %2 of %3").arg(f.path, QString::number(t), QString::number(f.size))));
                QVERIFY(t >= f.size && t <= 2 * f.size);
                over += t > f.size ? 1 : 0;
            }
            qInfo("quit in the catch-up: %lld files done before, %d read again in part", qint64(doneFirst.size()), over);
            QVERIFY(over <= 1);
        }
    }

    // [onepassrev-618] review: 1,500 new files with a list that costs 400 ms (the next list after 40 s): 792 were read twice
    // (BitTorrent kept at most 512 passes for the list). r2: every file read once
    void reviewManySmallNewFilesReadOnce()
    {
        QTemporaryDir dir;
        Tally tally;
        World w(QDir::cleanPath(dir.path()), true);
        w.listCostMs = 400;   // the next list after 40 s (a list of ~48,000 files costs about that, or more)
        const int n = 1500;
        for (int i = 0; i < n; ++i)
            writeFile(w.share + QStringLiteral("/Sample Show %1.bin").arg(i, 4, 10, QLatin1Char('0')), 1000 + i, quint32(11000 + i));
        QVERIFY(w.start());
        QVERIFY(w.settle(n, 900000));
        qint64 twice = 0;
        for (const SharedFile &f : w.lib->sharedFiles()) twice += tally.of(f.path) > f.size ? 1 : 0;
        qInfo("%d new files: %lld read more than once; catch-up reads %d, asks %d", n, twice, w.lib->onePass()->reads(),
              w.lib->onePass()->askCount());
        QCOMPARE(w.lib->onePass()->reads(), 0);
        QCOMPARE(twice, qint64(0));
    }
};

QTEST_GUILESS_MAIN(TestOnePassE2e)
#include "tst_one_pass_e2e.moc"
