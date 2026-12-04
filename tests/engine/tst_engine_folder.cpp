// SPDX-License-Identifier: GPL-3.0-or-later
// OctoMX engine tests [ui-l]:
// * a download started with a folder of its own ends there, for every kind (other networks, torrents, a file
//   that is in the list already), and a restart keeps the folder;
// * TransferService::fileTraffic: what was uploaded of a file on all networks together, every byte once,
//   the same on its download row and its upload rows, kept over a restart.
#include <QtTest/QtTest>

#include "engine_env.h"

using namespace mx;
using namespace mx::etest;

namespace {
TransferInfo upload(const QString &id, Net net, const FileHashes &h, qint64 size, qint64 done, int rate = 0,
                    TransferState st = TransferState::Transferring)
{
    TransferInfo t;
    t.id = id;
    t.name = QStringLiteral("Big Buck Bunny.bin");
    t.size = size;
    t.done = done;
    t.rateUpBps = rate;
    t.state = st;
    t.hashes = h;
    t.networks = {net};
    return t;
}
QString rowId(Net net, const QString &id) { return QStringLiteral("up:") + netShortName(net) + QLatin1Char(':') + id; }
} // namespace

class TstEngineFolder : public QObject {
    Q_OBJECT
private:
    QString finished(Env &env, TestPlugin *p, const QString &name, const QByteArray &data, const QString &dir = QString())
    {
        SourceConfig c;
        c.data = data;
        DownloadRequest r;
        r.name = name;
        r.size = data.size();
        r.hashes = hashesOf(data, 3);
        r.sources = {p->addSource(QStringLiteral("fake://") + name, c, QStringLiteral("carl"))};
        r.saveDir = dir;
        const QString id = env.engine->download(r);
        return env.waitDone(id, 20000) ? id : QString();
    }

private slots:
    void initTestCase() { registerMetaTypes(); }

    void fileFromTheOtherNetworks()
    {
        Env env(QStringLiteral("f-file"));
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
        env.engineUp();
        const QByteArray data = randomBytes(300 * 1000, 41);
        const QString dir = env.root + QStringLiteral("/My Videos");
        QDir().mkpath(dir);
        const QString id = finished(env, ed, QStringLiteral("bunny.mkv"), data, dir);
        QVERIFY(!id.isEmpty());
        QCOMPARE(env.info(id).savePath, dir + QStringLiteral("/bunny.mkv"));
        QCOMPARE(readFile(dir + QStringLiteral("/bunny.mkv")), data);
        // started again with another folder: it is here already, that is said, nothing moves
        QSignalSpy notice(env.engine.get(), &TransferService::downloadNotice);
        DownloadRequest r;
        r.name = QStringLiteral("bunny.mkv");
        r.hashes = hashesOf(data, 3);
        r.saveDir = env.root;
        QCOMPARE(env.engine->download(r), id);
        QCOMPARE(notice.size(), 1);
        QVERIFY(notice.first().at(1).toString().contains(QStringLiteral("is here already")));
    }

    // the folder of a running download that is started again with another one; it survives a restart
    void runningDownloadTakesTheNewFolder()
    {
        Env env(QStringLiteral("f-join"));
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
        env.engineUp();
        const QByteArray data = randomBytes(800 * 1000, 42);
        SourceConfig c;
        c.data = data;
        c.bytesPerSec = 200 * 1000;
        DownloadRequest r;
        r.name = QStringLiteral("ubuntu.iso");
        r.size = data.size();
        r.hashes = hashesOf(data, 3);
        r.sources = {ed->addSource(QStringLiteral("fake://u"), c, QStringLiteral("carl"))};
        const QString id = env.engine->download(r);
        QVERIFY(env.waitState(id, TransferState::Transferring, 5000));
        const QString dir = env.root + QStringLiteral("/isos");
        r.saveDir = dir;
        QCOMPARE(env.engine->download(r), id);
        env.engineDown(true);
        env.engineUp();
        QVERIFY(env.waitDone(id, 20000));
        QCOMPARE(env.info(id).savePath, dir + QStringLiteral("/ubuntu.iso"));
        QCOMPARE(readFile(dir + QStringLiteral("/ubuntu.iso")), data);
    }

    void torrentsByLink()
    {
        FakeTorrentBackend be;
        Env env(QStringLiteral("f-torrent"));
        const QByteArray data = randomBytes(400 * 1000, 43);
        const QString tid = be.makeTorrent(QStringLiteral("debian.iso"), {{QStringLiteral("debian.iso"), data}}, 64 * 1024);
        be.known[tid].peerPiecesPerTick = 2;
        env.engineUp(&be);
        const QString dir = env.root + QStringLiteral("/isos");
        const QString id = env.engine->downloadUri(QStringLiteral("magnet:?xt=urn:btih:%1&dn=debian.iso").arg(tid), dir);
        QTRY_COMPARE_WITH_TIMEOUT(be.snapshot(tid).savePath, dir, 5000);
        QVERIFY(QTest::qWaitFor([&] { return be.snapshot(tid).finished; }, 10000));
        QTRY_VERIFY(env.info(id).savePath.startsWith(dir));
    }

    // a file sent over eD2k, Gnutella and as a torrent: the sum, once, on every row of it
    void everyByteIsCountedOnce()
    {
        FakeTorrentBackend be;
        Env env(QStringLiteral("u-once"));
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges | NetworkPlugin::CanServe);
        auto *gn = env.addPlugin(Net::Gnutella, NetworkPlugin::CanServe);
        auto *bt = env.addPlugin(Net::BitTorrent, 0);
        for (TestPlugin *p : {ed, gn, bt})
            env.uploads->attach(p);
        env.engineUp(&be);
        const QByteArray data = randomBytes(100 * 1000, 44);
        const QString id = finished(env, ed, QStringLiteral("bunny.mkv"), data);
        QVERIFY(!id.isEmpty());
        // the finished file is also seeded as a torrent (bt/seedLibrary)
        const QString tid = be.makeTorrent(QStringLiteral("bunny.mkv"), {{QStringLiteral("bunny.mkv"), data}}, 32 * 1024);
        QString err;
        be.addTorrent(QStringLiteral("magnet:?xt=urn:btih:") + tid, {}, env.root + QStringLiteral("/incoming"), false, {}, &err);
        QTRY_VERIFY(be.active.value(tid).metadata);
        be.active[tid].uploaded = 50000;
        be.active[tid].uploadedSession = 20000;
        be.active[tid].upBps = 300;

        const FileHashes ed2k = hashesOf(data, 2), sha1 = hashesOf(data, 1);
        ed->emitUpload(upload(QStringLiteral("a"), Net::ED2K, ed2k, data.size(), 10000, 100));
        ed->emitUpload(upload(QStringLiteral("a"), Net::ED2K, ed2k, data.size(), 30000, 100));
        gn->emitUpload(upload(QStringLiteral("b"), Net::Gnutella, sha1, data.size(), 5000, 20));
        FileHashes btih;
        btih.btih = QByteArray::fromHex(tid.toLatin1());
        bt->emitUpload(upload(QStringLiteral("c"), Net::BitTorrent, btih, data.size(), 20000, 300));

        auto t = env.engine->fileTraffic();
        FileTraffic v = t.value(id);
        QCOMPARE(v.size, qint64(data.size()));
        QCOMPARE(v.uploadedTotal, qint64(30000 + 5000 + 50000));   // the torrent's peer row is part of its 50000
        QCOMPARE(v.uploadedSession, qint64(30000 + 5000 + 20000));
        QCOMPARE(v.rateUpBps, 420);
        for (const QString &row : {rowId(Net::ED2K, QStringLiteral("a")), rowId(Net::Gnutella, QStringLiteral("b")),
                                   rowId(Net::BitTorrent, QStringLiteral("c"))})
            QCOMPARE(t.value(row).uploadedTotal, v.uploadedTotal);

        // the end of an upload: its last report takes back what never left; another upload of the same
        // user begins at 0 again
        gn->emitUpload(upload(QStringLiteral("b"), Net::Gnutella, sha1, data.size(), 4000, 0, TransferState::Completed));
        gn->emitUploadFinished(QStringLiteral("b"));
        ed->emitUploadFinished(QStringLiteral("a"));
        ed->emitUpload(upload(QStringLiteral("a2"), Net::ED2K, ed2k, data.size(), 1000));
        v = env.engine->fileTraffic().value(id);
        QCOMPARE(v.uploadedTotal, qint64(30000 + 4000 + 1000 + 50000));
        QCOMPARE(v.rateUpBps, 300);

        // the torrent goes (the file left the shares): its count stays, and goes on when it comes back
        emit be.events->torrentChanged(tid);
        be.removeTorrent(tid, false);
        QTRY_VERIFY(env.engine->fileTraffic().value(id).uploadedTotal < 85000);
        be.addTorrent(QStringLiteral("magnet:?xt=urn:btih:") + tid, {}, env.root + QStringLiteral("/incoming"), false, {}, &err);
        QTRY_VERIFY(be.active.value(tid).metadata);
        be.active[tid].uploaded = be.active[tid].uploadedSession = 7;
        QCOMPARE(env.engine->fileTraffic().value(id).uploadedTotal, qint64(85007));

        // a restart keeps the totals and starts the session anew; what ends after the engine's shutdown
        // (the networks stop last) counts too
        env.engine->shutdown();
        ed->emitUpload(upload(QStringLiteral("a2"), Net::ED2K, ed2k, data.size(), 1500));
        env.engineDown(false);
        env.engineUp(&be);
        be.active[tid].uploadedSession = 0;
        v = env.engine->fileTraffic().value(id);
        QCOMPARE(v.uploadedTotal, qint64(85507));
        QCOMPARE(v.uploadedSession, qint64(0));
    }

    // [lt-1] a shared file seeded as a torrent: switched off and on, or renamed (then it is another
    // torrent), what it uploaded stays with the file and counts once
    void seededFileKeepsItsCount()
    {
        FakeTorrentBackend be;
        Env env(QStringLiteral("u-seed"), true);
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanFetchRanges);
        env.settings.setValue(QString(keys::transfers::ShareCompleted), true);
        env.engineUp(&be);
        const QByteArray data = randomBytes(100 * 1000, 47);
        const QString id = finished(env, ed, QStringLiteral("bunny.mkv"), data);
        QVERIFY(!id.isEmpty());
        const QString path = env.info(id).savePath;
        SharedFile f;
        QTRY_VERIFY_WITH_TIMEOUT(env.library->findByHash(hashesOf(data, 2), &f), 20000);
        const auto seed = [&](const QString &name, qint64 sent, qint64 session) {
            const QString tid = be.makeTorrent(name, {{name, data}}, 32 * 1024);
            QString err;
            be.addTorrent(QStringLiteral("magnet:?xt=urn:btih:") + tid, {}, QFileInfo(path).absolutePath(), false, {}, &err);
            if (!QTest::qWaitFor([&] { return be.active.value(tid).metadata; }, 5000)) return QString();
            const QString now = QFileInfo(path).absolutePath() + QLatin1Char('/') + name;   // where the file lies now
            if (now != path) {
                QFile::rename(path, now);
                env.library->rescan();
                SharedFile g;
                if (!QTest::qWaitFor([&] { return env.library->findByHash(hashesOf(data, 2), &g) && g.path == now; }, 20000)) return QString();
            }
            be.active[tid].seededPath = now;
            be.active[tid].uploaded = sent;
            be.active[tid].uploadedSession = session;
            QMetaObject::invokeMethod(env.engine.get(), "onSeedReady", Q_ARG(QString, now), Q_ARG(QString, tid));
            emit be.events->torrentChanged(tid);
            return tid;
        };
        const auto total = [&] { return env.engine->fileTraffic().value(id).uploadedTotal; };
        const QString first = seed(QStringLiteral("bunny.mkv"), 50000, 20000);
        QCOMPARE(total(), qint64(50000));
        be.removeTorrent(first, false);
        QTest::qWait(300);
        QCOMPARE(total(), qint64(50000));
        QCOMPARE(env.engine->fileTraffic().value(id).uploadedSession, qint64(20000));
        QCOMPARE(seed(QStringLiteral("bunny.mkv"), 5, 5), first);   // on again
        QCOMPARE(total(), qint64(50005));
        be.removeTorrent(first, false);
        QTest::qWait(300);
        QCOMPARE(total(), qint64(50005));
        const QString second = seed(QStringLiteral("renamed.mkv"), 7, 7);
        QVERIFY(!second.isEmpty() && second != first);
        QCOMPARE(total(), qint64(50012));
    }

    // one file of a folder torrent sent over another network: it counts for the folder, its own row shows its own
    void filesOfAFolder()
    {
        FakeTorrentBackend be;
        Env env(QStringLiteral("u-folder"), true);
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanServe);
        env.uploads->attach(ed);
        env.settings.setValue(QString(keys::transfers::ShareCompleted), true);
        const QByteArray a = randomBytes(90 * 1000, 45), b = randomBytes(50 * 1000, 46);
        const QString tid = be.makeTorrent(QStringLiteral("Isos"), {{QStringLiteral("a.iso"), a}, {QStringLiteral("b.iso"), b}}, 32 * 1024);
        env.engineUp(&be);
        DownloadRequest r;
        r.uri = QStringLiteral("magnet:?xt=urn:btih:") + tid;
        const QString id = env.engine->download(r);
        be.known[tid].peerPiecesPerTick = 4;
        QTRY_VERIFY(be.active.value(tid).metadata);
        be.active[tid].peerPiecesPerTick = 4;
        QTRY_VERIFY_WITH_TIMEOUT(env.info(id).state == TransferState::Completed || env.info(id).state == TransferState::Seeding, 20000);
        const QString dir = env.info(id).savePath;
        QVERIFY2(QFileInfo(dir).isDir(), qPrintable(dir));
        SharedFile f;
        QTRY_VERIFY_WITH_TIMEOUT(env.library->findByHash(hashesOf(a, 2), &f), 20000);
        be.active[tid].uploaded = 1000;
        ed->emitUpload(upload(QStringLiteral("x"), Net::ED2K, hashesOf(a, 2), a.size(), 45000));
        const auto t = env.engine->fileTraffic();
        QCOMPARE(t.value(id).uploadedTotal, qint64(46000));
        QCOMPARE(t.value(rowId(Net::ED2K, QStringLiteral("x"))).uploadedTotal, qint64(45000));
        QCOMPARE(t.value(rowId(Net::ED2K, QStringLiteral("x"))).size, qint64(a.size()));
    }

    // what the library counted before this version is taken over, once
    void theLibrarysCountIsTakenOver()
    {
        Env env(QStringLiteral("u-import"));
        const QByteArray data = randomBytes(10 * 1000, 47);
        const FileHashes h = hashesOf(data, 2);
        env.db->exec(QStringLiteral("INSERT INTO library_files (path,size,mtime,ed2k,uploaded) VALUES (?,?,1,?,?)"),
                     {QStringLiteral("/shared/bunny.mkv"), data.size(), h.ed2k, 12345});
        auto *ed = env.addPlugin(Net::ED2K, NetworkPlugin::CanServe);
        env.uploads->attach(ed);
        for (int start = 0; start < 2; ++start) {
            env.engineUp();
            ed->emitUpload(upload(QStringLiteral("q%1").arg(start), Net::ED2K, h, data.size(), 0));
            const FileTraffic v = env.engine->fileTraffic().value(rowId(Net::ED2K, QStringLiteral("q%1").arg(start)));
            QCOMPARE(v.uploadedTotal, qint64(12345));
            QCOMPARE(v.uploadedSession, qint64(0));
            env.engineDown(true);
        }
    }
};

QTEST_GUILESS_MAIN(TstEngineFolder)
#include "tst_engine_folder.moc"
