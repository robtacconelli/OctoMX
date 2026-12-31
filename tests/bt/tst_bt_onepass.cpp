// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX: [onepass-618] one read per shared file (docs/designs/one-pass-hashing.md), the BitTorrent side: a library
// seed made of the pieces the library's read gives (FilePassSink) is the torrent a read here makes, and no file is read
// here for it; a file the library did not read is asked of it (askFilePass) instead of read; a moved file keeps its
// torrent by its content key.
#include "bt_test_util.h"
#include "bt_plugin_impl.h"

#include "mx/background.h"
#include "mx/file_pass.h"
#include "mxhash/bt_pieces.h"
#include "mxhash/multi_hasher.h"

#include <QtCore/QDateTime>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QMutex>

#include <libtorrent/bdecode.hpp>
#include <libtorrent/entry.hpp>

using namespace bttest;

namespace {

// what every background::Reader read, by the real path of the file
QMutex g_tallyLock;
QHash<QString, qint64> g_tally;
qint64 readBytes(const QString &path)
{
    const QString c = QFileInfo(path).canonicalFilePath();
    QMutexLocker l(&g_tallyLock);
    return g_tally.value(c);
}

qint64 totalRead()
{
    QMutexLocker l(&g_tallyLock);
    qint64 n = 0;
    for (const qint64 b : std::as_const(g_tally))
        n += b;
    return n;
}

QString canon(const QString &p)
{
    const QString c = QFileInfo(p).canonicalFilePath();
    return c.isEmpty() ? QDir::cleanPath(QFileInfo(p).absoluteFilePath()) : c;
}

// the library as the plugin sees it: asked for one read of a file (askFilePass); answer: what it says
class PassLibrary : public mx::LibraryAccess {
public:
    bool answer = true;
    QStringList asked;
    QList<mx::SharedFile> sharedFiles() const override { return {}; }
    bool findByHash(const mx::FileHashes &, mx::SharedFile *) const override { return false; }
    QByteArray read(const mx::FileHashes &, qint64, qint64) override { return {}; }
    QList<QByteArray> ed2kPartHashes(const mx::FileHashes &) const override { return {}; }
    bool askFilePass(const mx::SharedFile &f, int kinds) override
    {
        asked << f.path;
        return answer && (kinds & mx::FilePass::BtPieces);
    }
    int askedFor(const QString &path) const { return int(asked.count(path)); }
};

mx::bt::BtPlugin *impl(const Node &n) { return static_cast<mx::bt::BtPlugin *>(n.plugin.get()); }
mx::FilePassSink *sinkOf(const Node &n) { return dynamic_cast<mx::FilePassSink *>(n.plugin.get()); }
mx::bt::BtPlugin::Counts countsOf(const Node &n) { return impl(n)->counts(); }

// what the library's read gives: its SHA-1 and the pieces of the file's torrent, by libtorrent's own piece size
mx::FilePass passOf(const QString &path)
{
    mx::FilePass p;
    const QFileInfo fi(path);
    p.path = fi.absoluteFilePath();
    p.canonPath = fi.canonicalFilePath();
    p.size = fi.size();
    p.mtimeMs = fi.lastModified().toMSecsSinceEpoch();
    const qint64 len = mx::hash::btAutoPieceLength(p.size);
    mx::hash::MultiHasher h(mx::hash::MultiHasher::Sha1 | mx::hash::MultiHasher::BtPieces, len);
    QString err;
    if (!mx::hash::MultiHasher::hashFile(p.path, h, nullptr, {}, &err)) {
        qWarning("hashing %s failed: %s", qPrintable(path), qPrintable(err));
        return p;
    }
    p.hashes = h.hashes();
    p.kinds = mx::FilePass::BtPieces;
    p.pieceLength = len;
    p.pieces = h.btPieces();
    return p;
}

// the library's list entry of a file now: size, time and (withHashes) its SHA-1
mx::SharedFile listed(const QString &path, bool withHashes)
{
    const QFileInfo fi(path);
    mx::SharedFile s;
    s.path = fi.absoluteFilePath();
    s.name = fi.fileName();
    s.size = fi.size();
    s.mtime = fi.lastModified();
    if (withHashes) {
        s.hashes.sha1 = QByteArray::fromHex(sha1File(path));
        s.hashed = true;
    }
    return s;
}

// a file of `size` bytes that takes little room: holes, with bytes of its own at the start and at the end
bool makeSparse(const QString &path, qint64 size, quint32 seed)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || !f.resize(size))
        return false;
    QRandomGenerator g(seed);
    const qint64 n = qMin<qint64>(size, 65536);
    QByteArray b(int(n), Qt::Uninitialized);
    for (char &c : b)
        c = char(g.generate());
    if (f.write(b) != n || !f.seek(size - n) || f.write(b) != n)
        return false;
    return true;
}

QByteArray readAll(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

QByteArray torrentFileOf(const Node &n, const QString &id)
{
    return readAll(n.profile + QStringLiteral("/bt/torrents/") + id + QStringLiteral(".torrent"));
}

QString recordKeyOf(const Node &n, const QString &id)
{
    return QJsonDocument::fromJson(readAll(n.profile + QStringLiteral("/bt/torrents/") + id + QStringLiteral(".json")))
        .object().value(QStringLiteral("contentKey")).toString();
}

// a .torrent without its "creation date" (the only thing two makings of one torrent may differ in)
QByteArray withoutDate(const QByteArray &torrent)
{
    lt::error_code ec;
    const lt::bdecode_node node = lt::bdecode(lt::span<char const>(torrent.constData(), torrent.size()), ec);
    if (ec)
        return QByteArray();
    lt::entry e;
    e = node;
    e.dict().erase("creation date");
    std::vector<char> v;
    lt::bencode(std::back_inserter(v), e);
    return QByteArray(v.data(), int(v.size()));
}

QString keyOf(const QString &path)
{
    return QString::number(QFileInfo(path).size()) + QLatin1Char('-') + QString::fromLatin1(sha1File(path));
}

} // namespace

class TstBtOnePass : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void cleanupTestCase();
    void pieceLengthIsLibtorrents();
    void pushedTorrentIsTheReadOne();
    void pushedSeedReadsNothingAndSeeds();
    void askedNotReadAndReadWhenRefused();
    void pushBeforeTheList();
    void privateFilePushMakesNoTorrent();
    void movedFileKeepsItsTorrent();
    void seedOfBeforeGetsItsKey();
    void reviewOddNamesAndBigFileAreLibtorrents();   // [onepassrev-618]
    void reviewManyPushesBeforeTheList();            // [onepassrev-618]
    void reviewMovedOntoAPrivateFile();              // [onepassrev-618]
    void review2MadeAheadEndsWithALaterList();       // [onepassrev-618] round 2
    void review2SeedLibraryOffMakesNothing();        // [onepassrev-618] round 2
    void awayFileKeepsItsTorrent();                  // [onepass-618] r3
    void seedNotRestoredAsksTheLibrary();            // [onepass-618] r3
};

void TstBtOnePass::initTestCase()
{
    mx::background::setReadTally([](const QString &path, qint64, qint64 bytes) {
        const QString c = QFileInfo(path).canonicalFilePath();
        QMutexLocker l(&g_tallyLock);
        g_tally[c] += bytes;
    });
}

void TstBtOnePass::cleanupTestCase()
{
    mx::background::setReadTally({});
}

// (a) hash::btAutoPieceLength is libtorrent's choice, on both sides of every step of its table
void TstBtOnePass::pieceLengthIsLibtorrents()
{
    const QList<qint64> steps{2684355LL, 10737418LL, 42949673LL, 171798692LL, 687194767LL, 2748779069LL,
                              10995116278LL, 43980465111LL, 175921860444LL, 703687441777LL};
    QList<qint64> sizes{1, 2, 16384, 16385, 1000000};
    for (const qint64 s : steps)
        sizes << s - 1 << s << s + 1;
    sizes << 2 * 703687441777LL;
    for (const qint64 size : std::as_const(sizes)) {
        std::vector<lt::create_file_entry> files;
        files.emplace_back("f.bin", size);
        const lt::create_torrent ct(std::move(files), 0, lt::create_torrent::v1_only);
        QVERIFY2(mx::hash::btAutoPieceLength(size) == ct.piece_length(),
                 qPrintable(QStringLiteral("size %1: %2, libtorrent %3").arg(QString::number(size),
                     QString::number(mx::hash::btAutoPieceLength(size)), QString::number(ct.piece_length()))));
    }
}

// (b) a torrent made of the pieces the library gives is the one a read here makes: the same info-hash, the same
// .torrent but for its "creation date"; on both sides of the steps of the piece size; a file of 0 bytes makes none
void TstBtOnePass::pushedTorrentIsTheReadOne()
{
    const QString root = freshDir(QStringLiteral("onepass-same"));
    const QList<qint64> sizes{1, 2684355, 2684356, 10737418, 10737419, 42949673, 42949674, 171798692, 171798693,
                              687194767, 687194768};
    QStringList files;
    for (int i = 0; i < sizes.size(); ++i) {
        const QString p = QStringLiteral("%1/lib/file-%2.bin").arg(root).arg(i, 2, 10, QLatin1Char('0'));
        QVERIFY(makeSparse(p, sizes.at(i), 500 + quint32(i)));
        files << QFileInfo(p).absoluteFilePath();
    }
    const QString empty = root + QStringLiteral("/lib/empty.bin");
    {
        QFile f(empty);
        QVERIFY(f.open(QIODevice::WriteOnly));
    }
    QList<mx::SharedFile> list;
    for (const QString &p : std::as_const(files))
        list << listed(p, false);
    list << listed(empty, false);

    Node a(root + QStringLiteral("/a"));   // no library: today's read
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    a.plugin->setSharedFiles(list);

    PassLibrary lib;
    Node b(root + QStringLiteral("/b"));
    b.library = &lib;
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    b.create();
    QVERIFY(b.start());
    QCOMPARE(sinkOf(b)->filePassWants(), int(mx::FilePass::BtPieces));
    b.plugin->setSharedFiles(list);
    QVERIFY2(QTest::qWaitFor([&] { return lib.asked.size() == files.size(); }, 30000), qPrintable(QString::number(lib.asked.size())));
    for (const QString &p : std::as_const(files))
        sinkOf(b)->takeFilePass(passOf(p));
    sinkOf(b)->takeFilePass(passOf(empty));

    QVERIFY2(QTest::qWaitFor([&] { return a.seeded.size() == files.size(); }, 240000), qPrintable(QString::number(a.seeded.size())));
    QVERIFY2(QTest::qWaitFor([&] { return b.seeded.size() == files.size(); }, 30000), qPrintable(QString::number(b.seeded.size())));
    for (int i = 0; i < files.size(); ++i) {
        const QString c = canon(files.at(i));
        const QString ida = a.seeded.value(c), idb = b.seeded.value(c);
        QVERIFY2(!ida.isEmpty() && ida == idb, qPrintable(QStringLiteral("size %1: read %2, given %3").arg(QString::number(sizes.at(i)), ida, idb)));
        QVERIFY(QTest::qWaitFor([&] { return !torrentFileOf(a, ida).isEmpty() && !torrentFileOf(b, idb).isEmpty(); }, 10000));
        const QByteArray ta = withoutDate(torrentFileOf(a, ida)), tb = withoutDate(torrentFileOf(b, idb));
        QVERIFY(!ta.isEmpty());
        QVERIFY2(ta == tb, qPrintable(QStringLiteral("size %1: the .torrent differs").arg(sizes.at(i))));
    }
    QVERIFY(!b.seeded.contains(canon(empty)));
    QCOMPARE(b.be->torrents().size(), files.size());
    const mx::bt::BtPlugin::Counts cb = countsOf(b);
    qInfo("given: %d asked, %d made of given pieces, %d read; the reading side read %d", cb.seedAsks, cb.seedPushed, cb.seedHashes, countsOf(a).seedHashes);
    QCOMPARE(cb.seedHashes, 0);
    QCOMPARE(cb.seedPushed, int(files.size()));
    QCOMPARE(cb.seedAsks, int(files.size()));
    for (const QString &p : std::as_const(files))
        QCOMPARE(readBytes(p), QFileInfo(p).size());   // read once: by the reading side only
}

// (c) after a push the torrent seeds (a peer downloads the file whole) and nothing read the file here: no Reader, and
// libtorrent did not check it (seed mode)
void TstBtOnePass::pushedSeedReadsNothingAndSeeds()
{
    const QString root = freshDir(QStringLiteral("onepass-seeds"));
    const QString f = root + QStringLiteral("/lib/given.bin");
    makeFile(f, 3000001, 77);
    PassLibrary lib;
    Node b(root + QStringLiteral("/b"));
    b.library = &lib;
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    b.create();
    QVERIFY(b.start());
    b.plugin->setSharedFiles({listed(f, true)});
    QVERIFY(QTest::qWaitFor([&] { return lib.askedFor(QFileInfo(f).absoluteFilePath()) == 1; }, 30000));
    sinkOf(b)->takeFilePass(passOf(f));
    QString id;
    QVERIFY(QTest::qWaitFor([&] {
        id = b.seeded.value(canon(f));
        return !id.isEmpty() && b.snap(id).finished && b.snap(id).hasMetadata;
    }, 30000));
    // before any peer: libtorrent took it as it is (seed mode), it did not check the file
    QVERIFY2(impl(b)->seedModeForTests(id), "libtorrent checked the file of a torrent made of given pieces");
    QCOMPARE(b.snap(id).seededPath, canon(f));
    QVERIFY(QTest::qWaitFor([&] { return recordKeyOf(b, id) == keyOf(f); }, 10000));   // the content key, in its record
    QCOMPARE(impl(b)->seedKeyForTests(id), keyOf(f));

    Node d(root + QStringLiteral("/d"));
    d.create();
    QVERIFY(d.start());
    QString err;
    const QByteArray torrent = torrentFileOf(b, id);
    QCOMPARE(d.be->addTorrent(QString(), torrent, root + QStringLiteral("/down"), false, {}, &err), id);
    d.ctl->addPeer(id, b.endpoint());
    QVERIFY2(QTest::qWaitFor([&] { return d.snap(id).finished; }, 60000), qPrintable(d.snap(id).statusText));
    QCOMPARE(sha1File(root + QStringLiteral("/down/given.bin")), sha1File(f));
    qInfo("bytes read by a background reader of the seeded file: %lld", static_cast<long long>(readBytes(f)));
    QCOMPARE(readBytes(f), qint64(0));
    QCOMPARE(countsOf(b).seedHashes, 0);
    QCOMPARE(countsOf(b).seedPushed, 1);
    QCOMPARE(lib.askedFor(QFileInfo(f).absoluteFilePath()), 1);
}

// (d) a library that says it reads the file: asked once (also over several lists), nothing read here; a read of it
// that failed asks again with the next list. A library that says no: read here, as before
void TstBtOnePass::askedNotReadAndReadWhenRefused()
{
    const QString root = freshDir(QStringLiteral("onepass-ask"));
    const QString f = root + QStringLiteral("/lib/asked.bin");
    makeFile(f, 200001, 91);
    const QString fp = QFileInfo(f).absoluteFilePath();
    {
        PassLibrary lib;
        Node b(root + QStringLiteral("/b"));
        b.library = &lib;
        b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        b.create();
        QVERIFY(b.start());
        b.plugin->setSharedFiles({listed(f, true)});
        QVERIFY(QTest::qWaitFor([&] { return lib.askedFor(fp) == 1; }, 30000));
        b.plugin->setSharedFiles({listed(f, true)});
        b.plugin->setSharedFiles({listed(f, true)});
        QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 3; }, 30000));
        QCOMPARE(lib.askedFor(fp), 1);   // waiting for the library: not asked again
        mx::FilePass failed;
        failed.path = fp;
        failed.canonPath = canon(f);
        failed.asked = mx::FilePass::BtPieces;   // the read failed: no pieces
        sinkOf(b)->takeFilePass(failed);
        b.plugin->setSharedFiles({listed(f, true)});
        QVERIFY(QTest::qWaitFor([&] { return lib.askedFor(fp) == 2; }, 30000));
        sinkOf(b)->takeFilePass(passOf(f));
        QVERIFY(QTest::qWaitFor([&] { return b.seeded.contains(canon(f)); }, 30000));
        QCOMPARE(countsOf(b).seedHashes, 0);
        QCOMPARE(countsOf(b).seedAsks, 2);
        QCOMPARE(readBytes(f), qint64(0));
        b.plugin->stop();
    }
    {
        PassLibrary lib;
        lib.answer = false;
        Node c(root + QStringLiteral("/c"));
        c.library = &lib;
        c.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        c.create();
        QVERIFY(c.start());
        c.plugin->setSharedFiles({listed(f, true)});
        QVERIFY(QTest::qWaitFor([&] { return c.seeded.contains(canon(f)); }, 30000));
        QCOMPARE(lib.askedFor(fp), 1);
        QCOMPARE(countsOf(c).seedHashes, 1);
        QCOMPARE(countsOf(c).seedAsks, 0);
        QCOMPARE(readBytes(f), QFileInfo(f).size());   // today's read
        c.plugin->stop();
    }
}

// a push that comes before the plugin's first list: kept, and the list's file is seeded with it, not asked nor read.
// r2: a push after the first list makes its torrent at once (the library shares the file now); one that no list names
// ends after a few lists
void TstBtOnePass::pushBeforeTheList()
{
    const QString root = freshDir(QStringLiteral("onepass-early"));
    const QString f = root + QStringLiteral("/lib/early.bin");
    const QString g = root + QStringLiteral("/lib/never-listed.bin");
    makeFile(f, 300001, 93);
    makeFile(g, 300002, 94);
    PassLibrary lib;
    Node b(root + QStringLiteral("/b"));
    b.library = &lib;
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    b.create();
    QVERIFY(b.start());
    sinkOf(b)->takeFilePass(passOf(f));   // no list yet
    QCOMPARE(impl(b)->pushedKeptForTests(), 1);
    QVERIFY(b.seeded.isEmpty());
    sinkOf(b)->takeListNumber(1);   // r3: numbered as NetworkManager does (Library::listsMade())
    b.plugin->setSharedFiles({});
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 1; }, 30000));
    mx::FilePass pg = passOf(g);
    pg.listsBefore = 2;   // the library made list 2 before this read was handed over; it comes after it
    sinkOf(b)->takeFilePass(pg);   // after a list: its torrent at once
    QCOMPARE(impl(b)->pushedKeptForTests(), 1);
    QVERIFY(QTest::qWaitFor([&] { return b.seeded.contains(canon(g)); }, 30000));
    QCOMPARE(lib.askedFor(QFileInfo(g).absoluteFilePath()), 0);
    QCOMPARE(readBytes(g), qint64(0));
    sinkOf(b)->takeListNumber(2);
    b.plugin->setSharedFiles({listed(f, true)});
    QVERIFY(QTest::qWaitFor([&] { return b.seeded.contains(canon(f)); }, 30000));
    QCOMPARE(lib.askedFor(QFileInfo(f).absoluteFilePath()), 0);
    QCOMPARE(countsOf(b).seedHashes, 0);
    QCOMPARE(countsOf(b).seedPushed, 2);
    QCOMPARE(readBytes(f), qint64(0));
    QVERIFY(b.seeded.contains(canon(g)));   // a list made before its read does not end it
    QCOMPARE(b.be->torrents().size(), 2);
    QVERIFY(sinkOf(b)->takeListNumber(3));   // the first list made after it: given even when the same as the last
    b.plugin->setSharedFiles({listed(f, true)});
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 3; }, 30000));
    QCOMPARE(impl(b)->pushedKeptForTests(), 0);
    QVERIFY(QTest::qWaitFor([&] { return b.be->torrents().size() == 1; }, 30000));   // never listed: ended by that list
    QVERIFY(!sinkOf(b)->takeListNumber(4));
    QCOMPARE(lib.askedFor(QFileInfo(g).absoluteFilePath()), 0);
}

// (e) a file of a private torrent (its row removed, its file kept and shared): the pieces the library gives make no
// torrent of OctoMX of it
void TstBtOnePass::privateFilePushMakesNoTorrent()
{
    const QString root = freshDir(QStringLiteral("onepass-private"));
    const QString save = root + QStringLiteral("/d");
    const QString file = save + QStringLiteral("/closed-club.bin");
    makeFile(file, 70001, 411);
    lt::create_torrent ct(mxtest::torrentFiles(QDir::toNativeSeparators(file).toStdString()), 16384, lt::create_torrent::v1_only);
    ct.set_priv(true);
    lt::set_piece_hashes(ct, QDir::toNativeSeparators(save).toStdString());
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), ct.generate());
    const QByteArray torrent(out.data(), int(out.size()));
    const QString pid = infoHashOf(torrent);
    PassLibrary lib;
    Node a(root + QStringLiteral("/a"));
    a.library = &lib;
    a.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    a.create();
    QVERIFY(a.start());
    QString err;
    QCOMPARE(a.be->addTorrent(QString(), torrent, save, false, {}, &err), pid);
    QVERIFY(QTest::qWaitFor([&] { return a.snap(pid).finished && a.snap(pid).hasMetadata; }, 60000));
    a.be->removeTorrent(pid, false);   // the row removed, the file kept: noted as a private torrent's
    QVERIFY(QTest::qWaitFor([&] { return !a.be->torrents().contains(pid); }, 15000));
    QTest::qWait(500);
    const QString control = root + QStringLiteral("/lib/control.bin");
    makeFile(control, 40011, 12);
    a.plugin->setSharedFiles({listed(file, true), listed(control, true)});
    QVERIFY(QTest::qWaitFor([&] { return lib.askedFor(QFileInfo(control).absoluteFilePath()) == 1; }, 30000));
    QCOMPARE(lib.askedFor(QFileInfo(file).absoluteFilePath()), 0);
    sinkOf(a)->takeFilePass(passOf(file));   // unasked: the library's own pass
    sinkOf(a)->takeFilePass(passOf(control));
    QVERIFY(QTest::qWaitFor([&] { return a.seeded.contains(canon(control)); }, 30000));
    QTest::qWait(300);
    QVERIFY2(!a.seeded.contains(canon(file)), "a private torrent's file was made a public torrent of OctoMX");
    QCOMPARE(countsOf(a).seedPushed, 1);
    QCOMPARE(a.be->torrents().size(), 1);
}

// (f) the library judges a file the same without reading it: the same content at a new place under its name (moved),
// or a new time: no ask, no read, the same torrent (also after a restart: the key is in the seed's record)
void TstBtOnePass::movedFileKeepsItsTorrent()
{
    const QString root = freshDir(QStringLiteral("onepass-moved"));
    const QString f1 = root + QStringLiteral("/one/season-01.bin");
    const QString f2 = root + QStringLiteral("/two/season-01.bin");
    const QString f3 = root + QStringLiteral("/three/season-01.bin");
    QDir().mkpath(root + QStringLiteral("/two"));
    QDir().mkpath(root + QStringLiteral("/three"));
    makeFile(f1, 2000003, 101);
    const QString prof = root + QStringLiteral("/b");
    PassLibrary lib;
    QString id;
    {
        Node b(prof);
        b.library = &lib;
        b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        b.create();
        QVERIFY(b.start());
        b.plugin->setSharedFiles({listed(f1, true)});
        QVERIFY(QTest::qWaitFor([&] { return lib.asked.size() == 1; }, 30000));
        sinkOf(b)->takeFilePass(passOf(f1));
        QVERIFY(QTest::qWaitFor([&] { id = b.seeded.value(canon(f1)); return !id.isEmpty() && b.snap(id).finished; }, 30000));
        QVERIFY(QTest::qWaitFor([&] { return recordKeyOf(b, id) == keyOf(f1); }, 10000));

        // a new time, the same content (the library adopted the time)
        {
            QFile t(f1);
            QVERIFY(t.open(QIODevice::ReadWrite));
            QVERIFY(t.setFileTime(QDateTime::currentDateTime().addSecs(-7200), QFileDevice::FileModificationTime));
        }
        const int lists = countsOf(b).listsApplied;
        b.plugin->setSharedFiles({listed(f1, true)});
        QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied > lists; }, 30000));
        QTest::qWait(500);
        QCOMPARE(lib.asked.size(), 1);
        QCOMPARE(b.be->torrents(), QStringList{id});
        QCOMPARE(b.snap(id).seededPath, canon(f1));

        // moved within the shares under its name
        QVERIFY(QFile::rename(f1, f2));
        b.plugin->setSharedFiles({listed(f2, true)});
        QVERIFY2(QTest::qWaitFor([&] { return b.snap(id).seededPath == canon(f2) && b.snap(id).finished; }, 30000),
                 qPrintable(b.snap(id).seededPath));
        QTest::qWait(500);
        QCOMPARE(b.be->torrents(), QStringList{id});
        QCOMPARE(lib.asked.size(), 1);
        QCOMPARE(countsOf(b).seedMoved, 1);
        QCOMPARE(countsOf(b).seedHashes, 0);
        QVERIFY(QTest::qWaitFor([&] { return recordKeyOf(b, id) == keyOf(f2); }, 10000));   // its record goes along
        b.plugin->stop();
    }
    {
        Node b(prof);   // after a restart: the key from the record
        b.library = &lib;
        b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        b.create();
        QVERIFY(b.start());
        QVERIFY(QTest::qWaitFor([&] { return b.snap(id).hasMetadata; }, 30000));
        QCOMPARE(impl(b)->seedKeyForTests(id), keyOf(f2));
        QVERIFY(QFile::rename(f2, f3));
        b.plugin->setSharedFiles({listed(f3, true)});
        QVERIFY2(QTest::qWaitFor([&] { return b.snap(id).seededPath == canon(f3) && b.snap(id).finished; }, 30000),
                 qPrintable(b.snap(id).seededPath));
        QTest::qWait(500);
        QCOMPARE(b.be->torrents(), QStringList{id});
        QCOMPARE(lib.asked.size(), 1);
        QCOMPARE(countsOf(b).seedHashes, 0);
        b.plugin->stop();
    }
    QCOMPARE(readBytes(f3), qint64(0));
}

// a seed made before the content keys (6.17: read here, the list without hashes) gets the key when its file is listed
// at its place with the size and time its torrent was made with; then a move keeps its torrent without a read
void TstBtOnePass::seedOfBeforeGetsItsKey()
{
    const QString root = freshDir(QStringLiteral("onepass-adopt"));
    const QString f1 = root + QStringLiteral("/one/episode.bin");
    const QString f2 = root + QStringLiteral("/two/episode.bin");
    QDir().mkpath(root + QStringLiteral("/two"));
    makeFile(f1, 1000003, 103);
    PassLibrary lib;
    lib.answer = false;
    Node b(root + QStringLiteral("/b"));
    b.library = &lib;
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    b.create();
    QVERIFY(b.start());
    b.plugin->setSharedFiles({listed(f1, false)});
    QString id;
    QVERIFY(QTest::qWaitFor([&] { id = b.seeded.value(canon(f1)); return !id.isEmpty() && b.snap(id).hasMetadata; }, 30000));
    QCOMPARE(impl(b)->seedKeyForTests(id), QString());
    QCOMPARE(countsOf(b).seedHashes, 1);
    const qint64 readBefore = totalRead();
    b.plugin->setSharedFiles({listed(f1, true)});
    QVERIFY(QTest::qWaitFor([&] { return impl(b)->seedKeyForTests(id) == keyOf(f1); }, 30000));
    QVERIFY(QTest::qWaitFor([&] { return recordKeyOf(b, id) == keyOf(f1); }, 10000));
    QVERIFY(QFile::rename(f1, f2));
    b.plugin->setSharedFiles({listed(f2, true)});
    QVERIFY2(QTest::qWaitFor([&] { return b.snap(id).seededPath == canon(f2); }, 30000), qPrintable(b.snap(id).seededPath));
    QTest::qWait(500);
    QCOMPARE(b.be->torrents(), QStringList{id});
    QCOMPARE(countsOf(b).seedHashes, 1);
    QCOMPARE(readBytes(f2), qint64(0));
    QCOMPARE(totalRead(), readBefore);   // nothing more read
    b.plugin->stop();
}

// [onepassrev-618] review. The torrent made of given pieces against one made by libtorrent alone (its create_torrent
// for the same name and size, its own set_piece_hashes reading the file; not OctoMX's reading code): names with odd
// characters (a trailing space, a leading dot, two dots, non-ASCII, a tab, a name of 240 characters), an executable file,
// and a sparse file above 2^31 bytes past the 512 KiB step (1 MiB pieces). The same info-hash, and seeded at its place
void TstBtOnePass::reviewOddNamesAndBigFileAreLibtorrents()
{
    const QString root = freshDir(QStringLiteral("onepass-odd"));
    const QString lib = root + QStringLiteral("/lib");
    QStringList names{QStringLiteral("Sample Show "), QStringLiteral(".Sample Show.bin"), QStringLiteral("Sample Show..bin"),
                      QString::fromUtf8("S\xc3\xa4mple Sh\xc3\xb6w \xe2\x80\x93 \xe7\xac\xac" "1\xe8\xa9\xb1.bin"),
                      QStringLiteral("Sample\tShow.bin"), QStringLiteral("Sample Show (run).sh"),
                      QStringLiteral("Sample Show ") + QString(228, QLatin1Char('x'))};
    QList<qint64> sizes{70001, 300007, 16384, 2684356, 5000, 123457, 40000};
#ifdef Q_OS_WIN
    names.removeAt(4);   // a tab is not allowed in a Windows file name
    sizes.removeAt(4);
#endif
    const QString big = QStringLiteral("Sample Show big.bin");
    names << big;
    sizes << 2748779070LL;
    QStringList files;
    for (int i = 0; i < names.size(); ++i) {
        const QString p = lib + QLatin1Char('/') + names.at(i);
        if (sizes.at(i) > 100 * 1024 * 1024)
            QVERIFY(makeSparse(p, sizes.at(i), 900 + quint32(i)));
        else
            makeFile(p, sizes.at(i), 900 + quint32(i));
        QCOMPARE(QFileInfo(p).size(), sizes.at(i));
        files << QFileInfo(p).absoluteFilePath();
    }
    QVERIFY(QFile::setPermissions(lib + QStringLiteral("/Sample Show (run).sh"),
                                  QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    // libtorrent alone: the info-hash of each
    QHash<QString, QString> want;
    for (const QString &p : std::as_const(files)) {
        std::vector<lt::create_file_entry> fe;
        fe.emplace_back(QFileInfo(p).fileName().toStdString(), QFileInfo(p).size());
        lt::create_torrent ct(std::move(fe), 0, lt::create_torrent::v1_only);
        lt::error_code ec;
        lt::set_piece_hashes(ct, QFileInfo(p).absolutePath().toStdString(), ec);
        QVERIFY2(!ec, ec.message().c_str());
        std::vector<char> out;
        lt::bencode(std::back_inserter(out), ct.generate());
        want.insert(canon(p), infoHashOf(QByteArray(out.data(), int(out.size()))));
    }
    QList<mx::SharedFile> list;
    for (const QString &p : std::as_const(files))
        list << listed(p, false);
    PassLibrary pl;
    Node b(root + QStringLiteral("/b"));
    b.library = &pl;
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    b.create();
    QVERIFY(b.start());
    b.plugin->setSharedFiles(list);
    QVERIFY2(QTest::qWaitFor([&] { return pl.asked.size() == files.size(); }, 30000), qPrintable(QString::number(pl.asked.size())));
    for (const QString &p : std::as_const(files))
        sinkOf(b)->takeFilePass(passOf(p));
    QVERIFY2(QTest::qWaitFor([&] { return b.seeded.size() == files.size(); }, 60000), qPrintable(QString::number(b.seeded.size())));
    for (const QString &p : std::as_const(files)) {
        const QString id = b.seeded.value(canon(p));
        QVERIFY2(id == want.value(canon(p)), qPrintable(QStringLiteral("%1: given pieces %2, libtorrent %3")
                                                            .arg(QFileInfo(p).fileName(), id, want.value(canon(p)))));
    }
    QCOMPARE(countsOf(b).seedHashes, 0);
    QCOMPARE(countsOf(b).seedPushed, int(files.size()));
    b.plugin->stop();
}

// [onepassrev-618] review. The library hands a pass over as soon as it has read the file; the list that names the file
// comes later (only hashed files are listed; the next list after 2 s at the soonest, after 100 times the cost of the
// last one, up to 300 s, Library::pushIntervalMs). BitTorrent kept at most 512 such passes: of 600 files read between
// two lists, 88 were asked of the library again when the list named them, i.e. read a second time. r2: each pass makes
// its torrent at once, none is asked again
void TstBtOnePass::reviewManyPushesBeforeTheList()
{
    const QString root = freshDir(QStringLiteral("onepass-many"));
    const int n = 600;
    QStringList files;
    QList<mx::FilePass> passes;
    for (int i = 0; i < n; ++i) {
        const QString p = root + QStringLiteral("/lib/Sample Show %1.bin").arg(i, 3, 10, QLatin1Char('0'));
        makeFile(p, 2000 + i, 3000 + quint32(i));
        files << QFileInfo(p).absoluteFilePath();
        passes << passOf(p);
    }
    PassLibrary pl;
    Node b(root + QStringLiteral("/b"));
    b.library = &pl;
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    b.create();
    QVERIFY(b.start());
    b.plugin->setSharedFiles({});   // the list before these files were read
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 1; }, 30000));
    for (const mx::FilePass &p : std::as_const(passes))
        sinkOf(b)->takeFilePass(p);   // the library's own pass of each, unasked
    QList<mx::SharedFile> list;
    for (const QString &p : std::as_const(files))
        list << listed(p, true);
    b.plugin->setSharedFiles(list);
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 2; }, 30000));
    QTest::qWait(500);
    qInfo("%d passes before the list: %d torrents made of them, %d files asked of the library again (a second read)", n,
          countsOf(b).seedPushed, countsOf(b).seedAsks);
    QCOMPARE(countsOf(b).seedAsks, 0);
    b.plugin->stop();
}

// [onepassrev-618] review. A library seed whose file left its place, and the same content under the same name listed
// elsewhere, but that file came from a PRIVATE torrent (its row removed, the file kept and noted): the content key must
// not carry the public torrent onto it (keySeeds notes it as a copy; the "offered" rule of applyList must win)
void TstBtOnePass::reviewMovedOntoAPrivateFile()
{
    const QString root = freshDir(QStringLiteral("onepass-moved-private"));
    const QString f1 = root + QStringLiteral("/one/Sample Show.bin");
    const QString save = root + QStringLiteral("/d");
    const QString f2 = save + QStringLiteral("/Sample Show.bin");
    makeFile(f1, 900001, 4242);
    QDir().mkpath(save);
    QVERIFY(QFile::copy(f1, f2));
    PassLibrary pl;
    Node b(root + QStringLiteral("/b"));
    b.library = &pl;
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    b.create();
    QVERIFY(b.start());
    b.plugin->setSharedFiles({listed(f1, true)});
    QVERIFY(QTest::qWaitFor([&] { return pl.asked.size() == 1; }, 30000));
    sinkOf(b)->takeFilePass(passOf(f1));
    QString id;
    QVERIFY(QTest::qWaitFor([&] { id = b.seeded.value(canon(f1)); return !id.isEmpty() && b.snap(id).finished; }, 30000));
    QVERIFY(QTest::qWaitFor([&] { return impl(b)->seedKeyForTests(id) == keyOf(f1); }, 10000));
    // the same bytes and name, downloaded with a private torrent; its row removed, its file kept
    lt::create_torrent ct(mxtest::torrentFiles(QDir::toNativeSeparators(f2).toStdString()), 16384, lt::create_torrent::v1_only);
    ct.set_priv(true);
    lt::set_piece_hashes(ct, QDir::toNativeSeparators(save).toStdString());
    std::vector<char> out;
    lt::bencode(std::back_inserter(out), ct.generate());
    const QByteArray torrent(out.data(), int(out.size()));
    const QString pid = infoHashOf(torrent);
    QString err;
    QCOMPARE(b.be->addTorrent(QString(), torrent, save, false, {}, &err), pid);
    QVERIFY(QTest::qWaitFor([&] { return b.snap(pid).finished && b.snap(pid).hasMetadata; }, 60000));
    b.be->removeTorrent(pid, false);
    QVERIFY(QTest::qWaitFor([&] { return !b.be->torrents().contains(pid); }, 15000));
    QTest::qWait(500);
    // the library seed's own file goes; the private one is listed
    QVERIFY(QFile::remove(f1));
    const int lists = countsOf(b).listsApplied;
    b.plugin->setSharedFiles({listed(f2, true)});
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied > lists; }, 30000));
    QTest::qWait(1500);
    for (const QString &t : b.be->torrents())
        QVERIFY2(b.snap(t).seededPath != canon(f2), qPrintable(QStringLiteral("%1 seeds the private torrent's file").arg(t)));
    QVERIFY2(!b.be->torrents().contains(id), "the public library seed went on from the private torrent's file");
    QCOMPARE(pl.askedFor(QFileInfo(f2).absoluteFilePath()), 0);
    b.plugin->stop();
}

// [onepassrev-618] round 2. A torrent made at once of the library's pass for a file no list has named (takeFilePass,
// m_madeAhead) outlived the next 3 lists that did not name it (r2), and with no further list it stayed. That is right for a
// list built BEFORE the read (in flight to the plugin), wrong for one built AFTER it (r3: lists and passes are numbered): the user removed the file's shared folder
// while the library read the file (Library::removeFolder only starts a scan; the entry stays, and onHashed hands the pass
// over, until that scan ends and its list without the file is pushed). Here: the first list, the pass, then ONE list
// without the file (as the scan's removal list) and no more lists: the file must not be offered
void TstBtOnePass::review2MadeAheadEndsWithALaterList()
{
    const QString root = freshDir(QStringLiteral("onepass-ahead"));
    const QString y = root + QStringLiteral("/lib/Sample Show stays.bin");
    const QString x = root + QStringLiteral("/gone/Sample Show removed.bin");
    makeFile(y, 50001, 61);
    makeFile(x, 50002, 62);
    PassLibrary pl;
    Node b(root + QStringLiteral("/b"));
    b.library = &pl;
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    b.create();
    QVERIFY(b.start());
    b.plugin->setSharedFiles({listed(y, true)});
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 1 && pl.askedFor(QFileInfo(y).absoluteFilePath()) == 1; }, 30000));
    sinkOf(b)->takeFilePass(passOf(y));
    sinkOf(b)->takeFilePass(passOf(x));   // the library's own pass of x, read while its folder was being removed
    QString id;
    QVERIFY(QTest::qWaitFor([&] { id = b.seeded.value(canon(x)); return !id.isEmpty() && b.be->torrents().contains(id); }, 30000));
    b.plugin->setSharedFiles({listed(y, true)});   // the list after the removal: x is not shared
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 2; }, 30000));
    QTest::qWait(3000);   // and no list after it (nothing else changes in the library)
    QVERIFY2(!b.be->torrents().contains(id), "a file no longer shared is still offered on BitTorrent");
    b.plugin->stop();
}

// [onepassrev-618] round 2. Library seeding off (the default): the plugin wants nothing of a pass, and one handed to it all
// the same (a sink that does not mask) makes no torrent and keeps nothing, before or after the first list
void TstBtOnePass::review2SeedLibraryOffMakesNothing()
{
    const QString root = freshDir(QStringLiteral("onepass-off"));
    const QString f = root + QStringLiteral("/lib/Sample Show off.bin");
    const QString g = root + QStringLiteral("/lib/Sample Show off 2.bin");
    makeFile(f, 70003, 63);
    makeFile(g, 70004, 64);
    PassLibrary pl;
    Node b(root + QStringLiteral("/b"));
    b.library = &pl;
    b.create();
    QVERIFY(b.start());
    QCOMPARE(sinkOf(b)->filePassWants(), 0);
    sinkOf(b)->takeFilePass(passOf(f));   // before the first list
    QCOMPARE(impl(b)->pushedKeptForTests(), 0);
    b.plugin->setSharedFiles({listed(f, true)});
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 1; }, 30000));
    sinkOf(b)->takeFilePass(passOf(g));   // after it
    QTest::qWait(1000);
    QCOMPARE(impl(b)->pushedKeptForTests(), 0);
    QCOMPARE(b.be->torrents().size(), 0);
    QCOMPARE(countsOf(b).seedPushed, 0);
    QCOMPARE(pl.asked.size(), 0);
    b.plugin->stop();
}


// [onepass-618] r3 (issue 73's rule): a torrent made at once of the library's read whose file goes away (its drive): the
// lists without it while it is offline HOLD it, also after the few lists a torrent made at once is protected for;
// neither "content changed" nor "no longer shared". Back with the same hashes: the same torrent, nothing asked or read
void TstBtOnePass::awayFileKeepsItsTorrent()
{
    const QString root = freshDir(QStringLiteral("onepass-away"));
    const QString f = root + QStringLiteral("/drive/away.bin");
    const QString other = root + QStringLiteral("/lib/other.bin");
    makeFile(f, 300011, 731);
    makeFile(other, 20011, 732);
    PassLibrary lib;
    Node b(root + QStringLiteral("/b"));
    b.library = &lib;
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    b.create();
    QVERIFY(b.start());
    b.plugin->setSharedFiles({listed(other, true)});
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 1; }, 30000));
    sinkOf(b)->takeFilePass(passOf(f));   // made at once (no list names it yet)
    QVERIFY(QTest::qWaitFor([&] { return b.seeded.contains(canon(f)); }, 30000));
    const QString id = b.seeded.value(canon(f));
    const QString fa = QFileInfo(f).absoluteFilePath();
    impl(b)->setOfflineFiles({fa});   // its drive is away: out of the lists, offline
    const int lists0 = countsOf(b).listsApplied;
    for (int i = 1; i <= 6; ++i) {   // more lists than a torrent made at once was ever protected for
        b.plugin->setSharedFiles({listed(other, true)});
        QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= lists0 + i; }, 30000));
    }
    QTest::qWait(300);
    QVERIFY2(b.be->torrents().contains(id), "the torrent of a file whose drive is away ended");
    impl(b)->setOfflineFiles({});   // back, the same bytes
    b.plugin->setSharedFiles({listed(other, true), listed(f, true)});
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= lists0 + 7; }, 30000));
    QTest::qWait(500);
    QVERIFY(b.be->torrents().contains(id));
    QCOMPARE(b.seeded.value(canon(f)), id);
    QCOMPARE(lib.askedFor(fa), 0);
    QCOMPARE(countsOf(b).seedHashes, 0);
    QCOMPARE(readBytes(f), qint64(0));
    b.plugin->stop();
}

// [onepass-618] r3: a library seed whose record does not come back at a start (its .torrent and resume damaged): its file, listed,
// is asked of the library (one read there for every network), not read here
void TstBtOnePass::seedNotRestoredAsksTheLibrary()
{
    const QString root = freshDir(QStringLiteral("onepass-notrestored"));
    const QString prof = root + QStringLiteral("/b");
    const QString f = root + QStringLiteral("/lib/kept.bin");
    makeFile(f, 200021, 741);
    QString id;
    {
        PassLibrary lib;
        Node b(prof);
        b.library = &lib;
        b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
        b.create();
        QVERIFY(b.start());
        b.plugin->setSharedFiles({});
        QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 1; }, 30000));
        sinkOf(b)->takeFilePass(passOf(f));
        QVERIFY(QTest::qWaitFor([&] { return b.seeded.contains(canon(f)); }, 30000));
        id = b.seeded.value(canon(f));
        b.plugin->setSharedFiles({listed(f, true)});
        QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 2; }, 30000));
        QTest::qWait(500);
        b.plugin->stop();
    }
    for (const char *ext : {".torrent", ".fastresume"}) {   // both damaged: nothing to make it of
        QFile t(prof + QStringLiteral("/bt/torrents/") + id + QLatin1String(ext));
        QVERIFY2(t.exists(), qPrintable(t.fileName()));
        QVERIFY(t.open(QIODevice::WriteOnly | QIODevice::Truncate));
        t.write("damaged");
    }
    PassLibrary lib;
    Node b(prof);
    b.library = &lib;
    b.settings.setValue(QString(mx::keys::bt::SeedLibrary), true);
    qputenv("MX_TEST_LIBRARY_BATCH_DELAY_MS", "1500");   // the list is taken before the seeds of before come
    const auto undelay = qScopeGuard([] { qunsetenv("MX_TEST_LIBRARY_BATCH_DELAY_MS"); });
    b.create();
    QVERIFY(b.start());
    b.plugin->setSharedFiles({listed(f, true)});
    QVERIFY(QTest::qWaitFor([&] { return countsOf(b).listsApplied >= 1; }, 30000));
    QCOMPARE(lib.askedFor(QFileInfo(f).absoluteFilePath()), 0);   // its seed of before is known: nothing asked yet
    QVERIFY(QTest::qWaitFor([&] { return lib.askedFor(QFileInfo(f).absoluteFilePath()) >= 1; }, 30000));
    QTest::qWait(1000);
    qInfo("not restored: asked of the library %d times, read here %d times", lib.askedFor(QFileInfo(f).absoluteFilePath()),
          countsOf(b).seedHashes);
    QCOMPARE(countsOf(b).seedHashes, 0);
    QCOMPARE(readBytes(f), qint64(0));
    b.plugin->stop();
}

QTEST_MAIN(TstBtOnePass)
#include "tst_bt_onepass.moc"
