// SPDX-License-Identifier: GPL-3.0-or-later
// [onepass-618] One read per shared file (docs/designs/one-pass-hashing.md), ed3k's side: the BLAKE3 values of a file
// come from the library's read (mx/file_pass.h). A file without its tree is asked of the library and not read here
// while the library says it reads it; the tree file and roots line made from a pass are the bytes the own reader
// makes; a file whose tree is kept (moved, its time adopted, a pass again) is neither asked nor read.
#include <QtTest/QtTest>

#include "ed3k_test_util.h"
#include "mx/background.h"
#include "mxhash/multi_hasher.h"

using namespace mx;
using namespace mx::ed3k;

namespace {

// a library that answers askFilePass as told and records the asks
class AskLibrary : public FakeLibrary {
public:
    bool answer = true;
    QList<SharedFile> asks;
    QList<int> kinds;
    bool askFilePass(const SharedFile &f, int k) override
    {
        asks << f;
        kinds << k;
        return answer;
    }
};

QByteArray content(qint64 n, quint32 seed)
{
    QByteArray d(int(n), Qt::Uninitialized);
    QRandomGenerator g{seed};
    for (char &c : d) c = char(g.generate());
    return d;
}

// what the library's read gives for f: MultiHasher with Ed3kBlocks over its content
FilePass passOf(const SharedFile &f, const QByteArray &d)
{
    hash::MultiHasher m(hash::MultiHasher::Ed3kBlocks);
    for (qint64 at = 0; at < d.size(); at += 2 * 1024 * 1024) m.update(d.constData() + at, qMin<qint64>(2 * 1024 * 1024, d.size() - at));
    m.finish();
    FilePass p;
    p.path = f.path;
    p.size = f.size;
    p.mtimeMs = 1;
    p.hashes = f.hashes;
    p.kinds = FilePass::Ed3kValues;
    p.ed3kRoot = m.ed3kRoot();
    p.blockValues = m.ed3kBlockValues();
    return p;
}

QByteArray fileBytes(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}
QByteArray rootsTxt(const QString &dir) { return fileBytes(QDir(dir).filePath(QStringLiteral("roots.txt"))); }
QByteArray treeOf(const QString &dir, const QByteArray &root)
{
    return fileBytes(QDir(dir).filePath(QStringLiteral("trees/") + QString::fromLatin1(root.toHex())));
}
QStringList treeNames(const QString &dir) { return QDir(QDir(dir).filePath(QStringLiteral("trees"))).entryList(QDir::Files); }

// every block a background::Reader reads while it lives
struct Tally {
    std::shared_ptr<std::atomic<int>> n = std::make_shared<std::atomic<int>>(0);
    Tally()
    {
        background::setReadTally([n = n](const QString &, qint64, qint64) { ++*n; });
    }
    ~Tally() { background::setReadTally({}); }
    int reads() const { return *n; }
};

} // namespace

class TestEd3kOnePass : public QObject {
    Q_OBJECT

private slots:
    void init()
    {
        ShareIndex::s_reads = 0;
        ShareIndex::s_diskReads = 0;
    }

    // mxhash's root over the values (MultiHasher Ed3kBlocks) is ed3k::HashTree's, for every shape up to 9 blocks and a
    // short last block
    void rootIsTheTreeRoot()
    {
        for (int blocks = 2; blocks <= 9; ++blocks)
            for (const qint64 extra : {qint64(0), qint64(-1), qint64(-kBlock + 1)}) {
                const QByteArray d = content(blocks * kBlock + extra, quint32(blocks * 7 + 1));
                hash::MultiHasher m(hash::MultiHasher::Ed3kBlocks);
                m.update(d);
                m.finish();
                QCOMPARE(HashTree(m.ed3kBlockValues()).root(), m.ed3kRoot());
                QCOMPARE(HashTree(m.ed3kBlockValues()).blocks(), blockCount(d.size()));
            }
    }

    // the tree file and roots line made from a pass are the bytes today's reader makes
    void passWritesWhatTheReaderWrites_data()
    {
        QTest::addColumn<qint64>("size");
        QTest::newRow("under 1 block") << kBlock - 5;
        QTest::newRow("1 block") << kBlock;
        QTest::newRow("2 blocks") << 2 * kBlock;
        QTest::newRow("5 blocks + 1234") << 5 * kBlock + 1234;
    }
    void passWritesWhatTheReaderWrites()
    {
        QFETCH(qint64, size);
        const QByteArray d = content(size, quint32(size));
        // today's reader: the library will not read it (askFilePass false)
        QTemporaryDir readDir;
        AskLibrary readLib;
        readLib.answer = false;
        const SharedFile f = readLib.add(QStringLiteral("f.bin"), d);
        QByteArray readRoot;
        {
            ShareIndex idx(&readLib, readDir.path());
            idx.setFiles({f});
            QCOMPARE(readLib.asks.size(), 1);                   // asked, refused: read here
            QTRY_COMPARE_WITH_TIMEOUT(idx.waiting(), 0, 60000);
            readRoot = idx.rootOf(f);
            QVERIFY(!readRoot.isEmpty());
            QVERIFY(ShareIndex::s_reads > 0);
            QCOMPARE(idx.hashedFiles(), 1);
        }
        // the library reads it: asked once, not read here, waiting until the pass comes
        ShareIndex::s_reads = 0;
        QTemporaryDir passDir;
        AskLibrary passLib;
        const SharedFile g = passLib.add(QStringLiteral("f.bin"), d);
        Tally tally;
        ShareIndex idx(&passLib, passDir.path());
        QSignalSpy changed(&idx, &ShareIndex::changed);
        idx.setFiles({g});
        QCOMPARE(passLib.asks.size(), 1);
        QCOMPARE(passLib.asks.first().path, g.path);
        QCOMPARE(passLib.kinds.first(), int(FilePass::Ed3kValues));
        QCOMPARE(idx.waiting(), 1);
        QVERIFY(idx.waitsForTree(g));
        QVERIFY(idx.rootOf(g).isEmpty());
        QTest::qWait(300);
        QCOMPARE(ShareIndex::s_reads.load(), 0);
        QCOMPARE(ShareIndex::s_diskReads.load(), 0);
        QCOMPARE(tally.reads(), 0);
        // a second list asks no more while the pass is on its way
        idx.setFiles({g});
        QCOMPARE(passLib.asks.size(), 1);
        QCOMPARE(idx.waiting(), 1);
        changed.clear();
        idx.takePass(passOf(g, d));
        QCOMPARE(idx.rootOf(g), readRoot);
        QCOMPARE(idx.waiting(), 0);
        QVERIFY(!idx.waitsForTree(g));
        QCOMPARE(changed.size(), 1);                            // the last one waiting: at once
        QCOMPARE(idx.hashedFiles(), 1);
        QCOMPARE(rootsTxt(passDir.path()), rootsTxt(readDir.path()));
        QCOMPARE(treeNames(passDir.path()), treeNames(readDir.path()));
        QCOMPARE(treeOf(passDir.path(), readRoot), treeOf(readDir.path(), readRoot));
        QCOMPARE(treeOf(passDir.path(), readRoot).isEmpty(), size <= kBlock);
        if (size > kBlock) QVERIFY(idx.tree(readRoot));       // served from the tree written
        QCOMPARE(ShareIndex::s_reads.load(), 0);
        QCOMPARE(tally.reads(), 0);
        // kept over a restart: neither asked nor read
        ShareIndex again(&passLib, passDir.path());
        again.setFiles({g});
        QCOMPARE(passLib.asks.size(), 1);
        QCOMPARE(again.rootOf(g), readRoot);
        QCOMPARE(again.waiting(), 0);
    }

    // the library's own pass of a new file, before the list that names it: written the same way, so the list neither
    // asks nor reads; moved (another path, the same content) it keeps its tree
    void passNotAsked()
    {
        const QByteArray d = content(3 * kBlock + 99, 5);
        QTemporaryDir dir;
        AskLibrary lib;
        const SharedFile f = lib.add(QStringLiteral("new.bin"), d);
        ShareIndex idx(&lib, dir.path());
        idx.takePass(passOf(f, d));
        QVERIFY(idx.rootOf(f).isEmpty());                      // not listed yet: not shared
        QCOMPARE(QString::fromLatin1(rootsTxt(dir.path())).count(QLatin1Char('\n')), 1);
        idx.setFiles({f});
        QVERIFY(lib.asks.isEmpty());
        QVERIFY(!idx.rootOf(f).isEmpty());
        QCOMPARE(idx.waiting(), 0);
        SharedFile moved = f;
        moved.path = QStringLiteral("/elsewhere/new.bin");
        idx.setFiles({moved});
        QVERIFY(lib.asks.isEmpty());
        QCOMPARE(idx.rootOf(moved), idx.rootOf(f));
        QCOMPARE(ShareIndex::s_reads.load(), 0);
    }

    // a pass not asked for a file that waits for the own reader (the library said no before, then read it after all):
    // that file is not read
    void passForAQueuedFile()
    {
        QTemporaryDir dir;
        AskLibrary lib;
        lib.answer = false;
        const QByteArray d1 = content(2 * kBlock + 5, 11), d2 = content(2 * kBlock + 7, 12);
        lib.hangAt = 0;                                         // the reader's first file holds its first block 3 s
        const SharedFile a = lib.add(QStringLiteral("a.bin"), d1), b = lib.add(QStringLiteral("b.bin"), d2);
        ShareIndex idx(&lib, dir.path());
        idx.setFiles({a, b});
        QCOMPARE(lib.asks.size(), 2);
        QCOMPARE(idx.waiting(), 2);                             // a read, b queued
        idx.takePass(passOf(b, d2));
        QVERIFY(!idx.rootOf(b).isEmpty());
        QVERIFY(!idx.waitsForTree(b));
        lib.hangAt = -1;
        QTRY_COMPARE_WITH_TIMEOUT(idx.waiting(), 0, 60000);
        QVERIFY(!idx.rootOf(a).isEmpty());
        QCOMPARE(ShareIndex::s_reads.load(), 3);                // a's three blocks only
        QCOMPARE(QString::fromLatin1(rootsTxt(dir.path())).count(QLatin1Char('\n')), 2);
    }

    // the library's read failed (pass.asked, no values): no longer waiting, nothing written, asked again with the next
    // list; a pass of other content than the list's (the file changed meanwhile) is kept by its content, and the
    // list's file is asked again at once
    void passFailedOrChanged()
    {
        QTemporaryDir dir;
        AskLibrary lib;
        const QByteArray d = content(2 * kBlock + 1, 21), d2 = content(2 * kBlock + 1, 22);
        const SharedFile f = lib.add(QStringLiteral("f.bin"), d);
        ShareIndex idx(&lib, dir.path());
        idx.setFiles({f});
        QCOMPARE(lib.asks.size(), 1);
        FilePass failed;
        failed.path = f.path;
        failed.size = f.size;
        failed.hashes = f.hashes;
        failed.asked = FilePass::Ed3kValues;
        failed.catchUp = true;
        idx.takePass(failed);
        QCOMPARE(idx.waiting(), 0);
        QVERIFY(!idx.waitsForTree(f));
        QVERIFY(idx.rootOf(f).isEmpty());
        QVERIFY(rootsTxt(dir.path()).isEmpty());
        QVERIFY(treeNames(dir.path()).isEmpty());
        QCOMPARE(lib.asks.size(), 1);
        QCOMPARE(ShareIndex::s_reads.load(), 0);
        idx.setFiles({f});
        QCOMPARE(lib.asks.size(), 2);
        QCOMPARE(idx.waiting(), 1);
        // the file changed: the new list has other content at the same path, the pass comes for the old content
        SharedFile changed = lib.add(QStringLiteral("f.bin"), d2);
        idx.setFiles({changed});
        QCOMPARE(lib.asks.size(), 2);                           // one ask a path until its pass comes
        idx.takePass(passOf(f, d));
        QCOMPARE(lib.asks.size(), 3);                           // asked again at once, for the new content
        QCOMPARE(lib.asks.last().hashes.sha1, changed.hashes.sha1);
        QVERIFY(idx.waitsForTree(changed));
        QCOMPARE(QString::fromLatin1(rootsTxt(dir.path())).count(QLatin1Char('\n')), 1);   // the old content's line
        idx.takePass(passOf(changed, d2));
        QVERIFY(!idx.rootOf(changed).isEmpty());
        QCOMPARE(idx.waiting(), 0);
        QCOMPARE(ShareIndex::s_reads.load(), 0);
    }

    // values that do not make a key or a tree of the size are not written
    void passNotTaken()
    {
        QTemporaryDir dir;
        AskLibrary lib;
        const QByteArray d = content(3 * kBlock, 31);
        const SharedFile f = lib.add(QStringLiteral("f.bin"), d);
        ShareIndex idx(&lib, dir.path());
        FilePass noKey = passOf(f, d);
        noKey.hashes = {};
        FilePass cut = passOf(f, d);
        cut.blockValues.chop(32);
        FilePass wrongRoot = passOf(f, d);
        wrongRoot.ed3kRoot[0] = char(wrongRoot.ed3kRoot[0] ^ 1);
        FilePass otherSize = passOf(f, d);
        otherSize.size = 5 * kBlock;
        FilePass notOurs = passOf(f, d);
        notOurs.kinds = FilePass::BtPieces;
        for (const FilePass &p : {noKey, cut, wrongRoot, otherSize, notOurs}) idx.takePass(p);
        QVERIFY(rootsTxt(dir.path()).isEmpty());
        QVERIFY(treeNames(dir.path()).isEmpty());
        QCOMPARE(idx.hashedFiles(), 0);
    }

    // a pass for a file whose tree and roots line are there: nothing written again
    void passForAKeptTree()
    {
        QTemporaryDir dir;
        AskLibrary lib;
        const QByteArray d = content(4 * kBlock + 3, 41);
        const SharedFile f = lib.add(QStringLiteral("f.bin"), d);
        const QByteArray root = knownTree(dir.path(), lib, f);
        const QByteArray lines = rootsTxt(dir.path());
        const QFileInfo before(QDir(dir.path()).filePath(QStringLiteral("trees/") + QString::fromLatin1(root.toHex())));
        const QDateTime written = before.lastModified();
        QTest::qWait(20);
        ShareIndex idx(&lib, dir.path());
        idx.setFiles({f});
        QVERIFY(lib.asks.isEmpty());
        QCOMPARE(idx.rootOf(f), root);
        idx.takePass(passOf(f, d));
        QCOMPARE(rootsTxt(dir.path()), lines);                 // no second line
        QCOMPARE(QFileInfo(before.absoluteFilePath()).lastModified(), written);
        QCOMPARE(idx.hashedFiles(), 0);
        QCOMPARE(idx.rootOf(f), root);
    }

    // the coordinator's row: a file whose tree and roots line exist, listed at a new path (moved) and with a new time
    // (adopted): no ask, no read, served with its root
    void movedOrTouchedNotAskedNotRead()
    {
        QTemporaryDir dir;
        AskLibrary lib;
        const QByteArray d = content(3 * kBlock + 17, 51);
        SharedFile f = lib.add(QStringLiteral("f.bin"), d);
        f.mtime = QDateTime::fromMSecsSinceEpoch(1700000000000);
        const QByteArray root = knownTree(dir.path(), lib, f);
        Tally tally;
        ShareIndex idx(&lib, dir.path());
        SharedFile moved = f, touched = f;
        moved.path = QStringLiteral("/other/place/f.bin");
        touched.mtime = f.mtime.addSecs(3600);
        for (const SharedFile &l : {moved, touched}) {
            idx.setFiles({l});
            QCOMPARE(idx.rootOf(l), root);
            QCOMPARE(idx.waiting(), 0);
            QVERIFY(idx.find(root));
            QCOMPARE(idx.find(root)->file.path, l.path);
            QVERIFY(idx.tree(root));
        }
        QTest::qWait(300);
        QVERIFY(lib.asks.isEmpty());
        QCOMPARE(ShareIndex::s_reads.load(), 0);
        QCOMPARE(ShareIndex::s_diskReads.load(), 0);
        QCOMPARE(tally.reads(), 0);
        QCOMPARE(QString::fromLatin1(rootsTxt(dir.path())).count(QLatin1Char('\n')), 1);
    }

    // the plugin: wants the values while it runs, and hands a pass to its index
    void pluginTakesPasses()
    {
        User u;
        auto *sink = dynamic_cast<FilePassSink *>(u.p.get());
        QVERIFY(sink);
        QCOMPARE(sink->filePassWants(), 0);                     // not running
        u.p->start();
        QTRY_VERIFY_WITH_TIMEOUT(u.p->share(), 10000);
        QCOMPARE(sink->filePassWants(), int(FilePass::Ed3kValues));
        const QByteArray d = content(2 * kBlock + 9, 61);
        const SharedFile f = u.lib.add(QStringLiteral("p.bin"), d);
        u.p->setSharedFiles({f});
        QCOMPARE(u.p->share()->waiting(), 1);                  // FakeLibrary: no library reads, the own reader
        sink->takeFilePass(passOf(f, d));
        QVERIFY(!u.p->share()->rootOf(f).isEmpty());
        u.p->stop();
        QCOMPARE(sink->filePassWants(), 0);
    }
};

QTEST_GUILESS_MAIN(TestEd3kOnePass)
#include "tst_ed3k_onepass.moc"
